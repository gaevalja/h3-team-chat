// Copyright (C) 2019, Cloudflare, Inc.
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
//
//     * Redistributions in binary form must reproduce the above copyright
//       notice, this list of conditions and the following disclaimer in the
//       documentation and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
// IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
// THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
// PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
// LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
// NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
// SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// 팀원: 김원준 (22011679) - server.c 소켓 프로그래밍 담당
// 팀원: 김성주 (22011743) - client.c 소켓 프로그래밍 담당
// Linux/WSL 클라이언트: UDP 소켓은 직접 다루고 QUIC/TLS/HTTP/3 처리는 quiche에 맡긴다.
// 요청 하나마다 새 QUIC 연결을 만들며, chat 모드는 2초마다 /events를 다시 읽는다.
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <netdb.h>
#include <quiche.h>

#include "file_name.h"

#define CID_LEN 16
#define UDP_SIZE 1200
#define FILE_CHUNK 16384
#define MAX_MEDIA (128 * 1024)
#define MAX_FILE_BYTES (16ULL * 1024 * 1024 * 1024)

// HTTP 요청 하나의 송신·수신 상태다. 파일은 chunk 버퍼만 사용하므로 크기와 무관하게
// 파일 전체를 메모리에 올리지 않는다. output_created는 실패 시 부분 파일 정리에 쓴다.
struct request {
    const char *method;
    const char *path;
    const char *type;
    const char *user;
    const uint8_t *body;
    size_t body_len;
    size_t body_sent;
    FILE *upload;
    char file_name_hex[H3_FILE_NAME_HEX_MAX + 1];
    uint64_t upload_size;
    uint64_t upload_sent;
    uint8_t chunk[FILE_CHUNK];
    size_t chunk_len;
    size_t chunk_sent;
    const char *output_path;
    char suggested_name[H3_FILE_NAME_MAX + 1];
    bool auto_name;
    FILE *output;
    FILE *display;
    uint64_t received;
    uint64_t expected;
    bool have_length;
    bool output_created;
    bool fin_sent;
    bool finished;
    bool failed;
    bool progress;
    int status;
    int64_t stream;
    double started;
    double last_progress;
};

// UDP 주소와 quiche 객체를 한 요청 동안 묶어 관리한다.
struct connection {
    int fd;
    const char *host;
    struct sockaddr_storage local;
    socklen_t local_len;
    struct sockaddr_storage peer;
    socklen_t peer_len;
    quiche_config *config;
    quiche_conn *quic;
    quiche_h3_conn *h3;
};

static bool chat_session = false;
static uint16_t chat_port = 0;

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static void show_progress(struct request *req, bool upload, bool final) {
    // 매 패킷마다 출력하지 않고 0.2초 간격으로 갱신해 터미널 출력량을 제한한다.
    if (!req->progress) return;
    double now = now_seconds();
    if (!final && now - req->last_progress < 0.2) return;
    req->last_progress = now;
    uint64_t done = upload ? req->upload_sent : req->received;
    uint64_t total = upload ? req->upload_size : req->expected;
    if (!final && done == total) return;
    double elapsed = now - req->started;
    double speed = elapsed > 0 ? (double) done / elapsed / 1048576.0 : 0;
    fprintf(stderr, "\r%s: %" PRIu64 "/%" PRIu64 " bytes (%.1f%%), %.2f MiB/s%s",
            upload ? "upload" : "download", done, total,
            total ? 100.0 * (double) done / (double) total : 100.0, speed,
            final ? "\n" : "");
    fflush(stderr);
}

static int open_udp(struct connection *c, const char *port) {
    // MagicDNS 이름을 UDP 주소로 바꾸고 소켓을 서버 주소에 connect()한다.
    // UDP connect는 TCP 연결이 아니라 기본 송신 대상과 수신 가능한 상대를 고정한다.
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM,
                             .ai_protocol = IPPROTO_UDP};
    struct addrinfo *list = NULL;
    int code = getaddrinfo(c->host, port, &hints, &list);
    if (code != 0) {
        fprintf(stderr, "resolve %s: %s\n", c->host, gai_strerror(code));
        return -1;
    }
    c->fd = -1;
    for (struct addrinfo *p = list; p != NULL; p = p->ai_next) {
        int fd = socket(p->ai_family, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0) continue;
        if (chat_session && chat_port != 0) {
            // WSL 중계가 주기적인 새 QUIC 연결을 같은 클라이언트로 인식하게 UDP 포트를 재사용한다.
            struct sockaddr_storage local = {0};
            socklen_t local_len;
            if (p->ai_family == AF_INET) {
                struct sockaddr_in *addr = (struct sockaddr_in *) &local;
                addr->sin_family = AF_INET;
                addr->sin_port = chat_port;
                local_len = sizeof(*addr);
            } else if (p->ai_family == AF_INET6) {
                struct sockaddr_in6 *addr = (struct sockaddr_in6 *) &local;
                addr->sin6_family = AF_INET6;
                addr->sin6_port = chat_port;
                local_len = sizeof(*addr);
            } else { close(fd); continue; }
            if (bind(fd, (struct sockaddr *) &local, local_len) != 0) {
                close(fd);
                continue;
            }
        }
        // connect 후 getsockname으로 실제 로컬 주소를 얻어 QUIC의 경로 정보에 넣는다.
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            c->fd = fd;
            memcpy(&c->peer, p->ai_addr, p->ai_addrlen);
            c->peer_len = p->ai_addrlen;
            c->local_len = sizeof(c->local);
            if (getsockname(fd, (struct sockaddr *) &c->local, &c->local_len) == 0) {
                if (chat_session && chat_port == 0)
                    chat_port = p->ai_family == AF_INET ?
                        ((struct sockaddr_in *) &c->local)->sin_port :
                        ((struct sockaddr_in6 *) &c->local)->sin6_port;
                break;
            }
            close(fd);
            c->fd = -1;
        } else {
            close(fd);
        }
    }
    freeaddrinfo(list);
    if (c->fd < 0) perror("UDP connect");
    return c->fd < 0 ? -1 : 0;
}

static int make_connection(struct connection *c, const char *port) {
    // 초대 파일의 공개 인증서를 신뢰 기준으로 로드하고 서버 인증서를 검증한다.
    // 임의의 자체 서명 인증서를 받아들이지 않기 때문에 초대 파일을 잘못 바꾸면 실패한다.
    if (open_udp(c, port) != 0) return -1;
    c->config = quiche_config_new(QUICHE_PROTOCOL_VERSION);
    if (!c->config) return -1;
    if (quiche_config_set_application_protos(c->config,
            (const uint8_t *) QUICHE_H3_APPLICATION_PROTOCOL,
            sizeof(QUICHE_H3_APPLICATION_PROTOCOL) - 1) != 0) return -1;
    const char *cert = getenv("H3_CERT_FILE");
    if (quiche_config_load_verify_locations_from_file(c->config,
            cert ? cert : "./cert.crt") != 0) {
        fprintf(stderr, "server certificate could not be loaded\n");
        return -1;
    }
    quiche_config_verify_peer(c->config, true);
    quiche_config_set_max_idle_timeout(c->config, 30000);
    quiche_config_set_max_recv_udp_payload_size(c->config, UDP_SIZE);
    quiche_config_set_max_send_udp_payload_size(c->config, UDP_SIZE);
    quiche_config_set_initial_max_data(c->config, 10000000);
    quiche_config_set_initial_max_stream_data_bidi_local(c->config, 1000000);
    quiche_config_set_initial_max_stream_data_bidi_remote(c->config, 1000000);
    quiche_config_set_initial_max_stream_data_uni(c->config, 1000000);
    quiche_config_set_initial_max_streams_bidi(c->config, 100);
    quiche_config_set_initial_max_streams_uni(c->config, 100);
    quiche_config_set_disable_active_migration(c->config, true);
    if (getenv("SSLKEYLOGFILE")) quiche_config_log_keys(c->config);

    // QUIC 연결 ID는 서버가 여러 클라이언트의 UDP 패킷을 구분할 때 사용한다.
    uint8_t cid[CID_LEN];
    int random_fd = open("/dev/urandom", O_RDONLY);
    if (random_fd < 0 || read(random_fd, cid, sizeof(cid)) != sizeof(cid)) {
        perror("connection ID random source");
        if (random_fd >= 0) close(random_fd);
        return -1;
    }
    close(random_fd);
    c->quic = quiche_connect(c->host, cid, sizeof(cid),
                             (struct sockaddr *) &c->local, c->local_len,
                             (struct sockaddr *) &c->peer, c->peer_len, c->config);
    if (!c->quic) fprintf(stderr, "could not create QUIC connection\n");
    return c->quic ? 0 : -1;
}

static int flush_packets(struct connection *c) {
    // quiche가 암호화·패킷화한 바이트를 꺼내 실제 UDP send()로 전송한다.
    uint8_t packet[UDP_SIZE];
    quiche_send_info info;
    for (;;) {
        ssize_t n = quiche_conn_send(c->quic, packet, sizeof(packet), &info);
        if (n == QUICHE_ERR_DONE) return 0;
        if (n < 0) { fprintf(stderr, "QUIC packet error: %zd\n", n); return -1; }
        ssize_t sent;
        do { sent = send(c->fd, packet, (size_t) n, 0); } while (sent < 0 && errno == EINTR);
        if (sent != n) { perror("UDP send"); return -1; }
    }
}

static int receive_packets(struct connection *c) {
    // 소켓에 쌓인 UDP 데이터그램을 읽어 quiche의 ACK·복호화·손실 상태에 반영한다.
    uint8_t packet[65535];
    for (;;) {
        ssize_t n = recv(c->fd, packet, sizeof(packet), MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n < 0) { perror("UDP recv"); return -1; }
        quiche_recv_info info = {
            (struct sockaddr *) &c->peer, c->peer_len,
            (struct sockaddr *) &c->local, c->local_len,
        };
        ssize_t accepted = quiche_conn_recv(c->quic, packet, (size_t) n, &info);
        if (accepted < 0) {
            fprintf(stderr, "QUIC packet rejected: %zd\n", accepted);
            // 손상된 데이터그램 하나 때문에 정상 QUIC 연결 전체를 끊지 않는다.
        }
    }
}

static int response_header(uint8_t *name, size_t name_len, uint8_t *value,
                           size_t value_len, void *arg) {
    // 서버 응답에서 상태 코드와 Content-Length를 추출한다.
    // 이름을 자동 지정할 때만 x-file-name을 복호화하며 안전하지 않은 이름은 버린다.
    struct request *req = arg;
    if (name_len == 7 && memcmp(name, ":status", 7) == 0 && value_len == 3 &&
        value[0] >= '0' && value[0] <= '9' &&
        value[1] >= '0' && value[1] <= '9' && value[2] >= '0' && value[2] <= '9') {
        req->status = (value[0] - '0') * 100 + (value[1] - '0') * 10 + value[2] - '0';
    } else if (name_len == 14 && memcmp(name, "content-length", 14) == 0 &&
               value_len > 0 && value_len < 21) {
        uint64_t parsed = 0;
        for (size_t i = 0; i < value_len; i++) {
            if (value[i] < '0' || value[i] > '9' ||
                parsed > (UINT64_MAX - (value[i] - '0')) / 10) return -1;
            parsed = parsed * 10 + (value[i] - '0');
        }
        req->expected = parsed;
        req->have_length = true;
    } else if (req->auto_name && name_len == 11 &&
               memcmp(name, "x-file-name", 11) == 0 &&
               value_len <= H3_FILE_NAME_HEX_MAX) {
        h3_file_name_decode((const char *) value, value_len, req->suggested_name);
    }
    return 0;
}

static int start_request(struct connection *c, struct request *req) {
    // QUIC 핸드셰이크 후 h3 ALPN을 확인하고 HTTP/3 스트림을 연다.
    // 파일 이름은 헤더에 16진수로 넣어 한글 이름과 공백을 손실 없이 전달한다.
    const uint8_t *alpn;
    size_t alpn_len;
    quiche_conn_application_proto(c->quic, &alpn, &alpn_len);
    if (alpn_len != 2 || memcmp(alpn, "h3", 2) != 0) {
        fprintf(stderr, "server did not negotiate HTTP/3\n");
        return -1;
    }
    quiche_h3_config *h3_config = quiche_h3_config_new();
    if (!h3_config) return -1;
    c->h3 = quiche_h3_conn_new_with_transport(c->quic, h3_config);
    quiche_h3_config_free(h3_config);
    if (!c->h3) return -1;

    char length[32];
    uint64_t size = req->upload ? req->upload_size : req->body_len;
    snprintf(length, sizeof(length), "%" PRIu64, size);
    quiche_h3_header headers[] = {
        {(uint8_t *) ":method", 7, (uint8_t *) req->method, strlen(req->method)},
        {(uint8_t *) ":scheme", 7, (uint8_t *) "https", 5},
        {(uint8_t *) ":authority", 10, (uint8_t *) c->host, strlen(c->host)},
        {(uint8_t *) ":path", 5, (uint8_t *) req->path, strlen(req->path)},
        {(uint8_t *) "user-agent", 10, (uint8_t *) "h3-team-chat", 12},
        {(uint8_t *) "x-user", 6, (uint8_t *) req->user, strlen(req->user)},
        {(uint8_t *) "content-type", 12, (uint8_t *) req->type, strlen(req->type)},
        {(uint8_t *) "content-length", 14, (uint8_t *) length, strlen(length)},
        {(uint8_t *) "x-client-id", 11, NULL, 0},
        {(uint8_t *) "x-file-name", 11, NULL, 0},
    };
    const char *client_id = getenv("H3_CLIENT_ID");
    size_t header_count = 8;
    if (client_id && *client_id) {
        headers[8].value = (uint8_t *) client_id;
        headers[8].value_len = strlen(client_id);
        header_count++;
    }
    if (req->upload && req->file_name_hex[0]) {
        headers[header_count] = (quiche_h3_header) {
            (uint8_t *) "x-file-name", 11,
            (uint8_t *) req->file_name_hex, strlen(req->file_name_hex)
        };
        header_count++;
    }
    bool body = req->upload != NULL || req->body_len != 0;
    req->stream = quiche_h3_send_request(c->h3, c->quic, headers,
                                          header_count, !body);
    if (req->stream < 0) {
        fprintf(stderr, "could not send HTTP/3 request: %" PRId64 "\n", req->stream);
        return -1;
    }
    req->fin_sent = !body;
    return 0;
}

static int send_body(struct connection *c, struct request *req) {
    // 일반 파일은 16KiB씩 읽고, quiche가 일부만 받으면 chunk_sent부터 다시 보낸다.
    // QUIC 흐름 제어로 지금 보낼 수 없으면 다음 이벤트 루프에서 재시도한다.
    if (!c->h3 || req->fin_sent) return 0;
    for (;;) {
        const uint8_t *data;
        size_t available;
        if (req->upload) {
            if (req->chunk_sent == req->chunk_len && req->upload_sent < req->upload_size) {
                size_t amount = req->upload_size - req->upload_sent > FILE_CHUNK ?
                                FILE_CHUNK : (size_t) (req->upload_size - req->upload_sent);
                req->chunk_len = fread(req->chunk, 1, amount, req->upload);
                req->chunk_sent = 0;
                if (req->chunk_len != amount) {
                    fprintf(stderr, "input file changed or could not be read\n");
                    return -1;
                }
            }
            data = req->chunk + req->chunk_sent;
            available = req->chunk_len - req->chunk_sent;
        } else {
            data = req->body + req->body_sent;
            available = req->body_len - req->body_sent;
        }
        if (available == 0) {
            // 마지막 바이트를 보낸 뒤 FIN을 보내 이 요청 본문의 끝을 알린다.
            ssize_t n = quiche_h3_send_body(c->h3, c->quic, req->stream, NULL, 0, true);
            if (n == 0) { req->fin_sent = true; return 0; }
            if (n == QUICHE_H3_ERR_DONE) return 0;
            fprintf(stderr, "HTTP/3 FIN error: %zd\n", n);
            return -1;
        }
        ssize_t n = quiche_h3_send_body(c->h3, c->quic, req->stream, data, available, false);
        if (n > 0) {
            if (req->upload) {
                req->chunk_sent += (size_t) n;
                req->upload_sent += (size_t) n;
                show_progress(req, true, false);
            } else req->body_sent += (size_t) n;
            continue;
        }
        if (n == QUICHE_H3_ERR_DONE) return 0;
        fprintf(stderr, "HTTP/3 body error: %zd\n", n);
        return -1;
    }
}

static int process_events(struct connection *c, struct request *req) {
    // HEADERS에서 저장 경로를 확정하고 DATA를 파일 또는 화면에 쓴다.
    // FINISHED에서는 수신 바이트 수와 Content-Length가 같은지 확인한다.
    quiche_h3_event *event;
    int64_t stream;
    while ((stream = quiche_h3_conn_poll(c->h3, c->quic, &event)) >= 0) {
        if (stream != req->stream) { quiche_h3_event_free(event); continue; }
        int type = quiche_h3_event_type(event);
        if (type == QUICHE_H3_EVENT_HEADERS) {
            if (quiche_h3_event_for_each_header(event, response_header, req) != 0 ||
                req->status == 0 || !req->have_length) req->failed = true;
            if (req->auto_name && req->suggested_name[0])
                req->output_path = req->suggested_name;
            if (!req->failed && req->output_path && req->status == 200) {
                // O_EXCL로 기존 파일을 덮어쓰지 않는다. 서버가 보낸 이름도 검증을 통과해야 한다.
                int fd = open(req->output_path, O_CREAT | O_EXCL | O_WRONLY, 0600);
                if (fd < 0) { perror("open output"); req->failed = true; }
                else {
                    req->output = fdopen(fd, "wb");
                    if (!req->output) { close(fd); unlink(req->output_path); req->failed = true; }
                    else req->output_created = true;
                }
                if (!req->failed) req->started = now_seconds();
            }
        } else if (type == QUICHE_H3_EVENT_DATA) {
            uint8_t buf[65535];
            ssize_t n;
            while ((n = quiche_h3_recv_body(c->h3, c->quic, stream, buf, sizeof(buf))) > 0) {
                FILE *dest = req->output ? req->output : req->display;
                if (!dest || fwrite(buf, 1, (size_t) n, dest) != (size_t) n) {
                    perror("write response"); req->failed = true; break;
                }
                req->received += (size_t) n;
                if (req->output) show_progress(req, false, false);
            }
            if (n < 0 && n != QUICHE_H3_ERR_DONE) req->failed = true;
        } else if (type == QUICHE_H3_EVENT_FINISHED) {
            req->finished = true;
            if (!req->have_length || req->received != req->expected) {
                fprintf(stderr, "incomplete response: expected %" PRIu64 ", got %" PRIu64 " bytes\n",
                        req->expected, req->received);
                req->failed = true;
            }
        } else if (type == QUICHE_H3_EVENT_RESET || type == QUICHE_H3_EVENT_GOAWAY) {
            fprintf(stderr, "HTTP/3 request reset or connection draining\n");
            req->failed = true;
        }
        quiche_h3_event_free(event);
        if (req->failed || req->finished) break;
    }
    return req->failed ? -1 : 0;
}

static void print_stats(struct connection *c, struct request *req) {
    // 전송 완료 시 QUIC 손실·RTT·혼잡 윈도우를 보여 네트워크 상태를 설명할 수 있게 한다.
    if (!c->quic || (!req->progress && !getenv("H3_STATS"))) return;
    quiche_stats stats;
    quiche_path_stats path;
    quiche_conn_stats(c->quic, &stats);
    if (quiche_conn_path_stats(c->quic, 0, &path) != 0) return;
    fprintf(stderr, "QUIC: sent=%zu recv=%zu lost=%zu packets; RTT=%.1f ms; cwnd=%zu bytes; wire=%" PRIu64 "/%" PRIu64 " bytes; retransmitted=%" PRIu64 " bytes\n",
            stats.sent, stats.recv, stats.lost, path.rtt / 1e6, path.cwnd,
            path.sent_bytes, path.recv_bytes, path.stream_retrans_bytes);
}

static int perform(const char *host, const char *port, struct request *req) {
    // 하나의 요청을 끝낼 때까지 QUIC 타이머, UDP 수신, HTTP/3 이벤트를 순서대로 처리한다.
    // poll()의 대기 시간은 quiche 타임아웃에 맞춰 재전송 기회를 놓치지 않게 한다.
    struct connection c = {.fd = -1, .host = host};
    req->stream = -1;
    req->started = now_seconds();
    int result = 1;
    if (make_connection(&c, port) != 0) goto done;
    for (;;) {
        if (quiche_conn_is_closed(c.quic)) {
            fprintf(stderr, "QUIC connection closed before response completed\n");
            break;
        }
        if (quiche_conn_is_established(c.quic) && !c.h3 && start_request(&c, req) != 0) break;
        if (send_body(&c, req) != 0) break;
        if (c.h3 && process_events(&c, req) != 0) break;
        if (flush_packets(&c) != 0) break;
        if (req->finished) {
            result = req->status >= 200 && req->status < 300 ? 0 : 1;
            break;
        }
        uint64_t nanos = quiche_conn_timeout_as_nanos(c.quic);
        int timeout = nanos == UINT64_MAX ? 30000 :
                      nanos / 1000000 > 30000 ? 30000 : (int) ((nanos + 999999) / 1000000);
        struct pollfd pfd = {.fd = c.fd, .events = POLLIN};
        int ready = poll(&pfd, 1, timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { perror("poll UDP"); break; }
        if (ready == 0) quiche_conn_on_timeout(c.quic);
        else if (pfd.revents & POLLIN) {
            if (receive_packets(&c) != 0) break;
        } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "UDP socket error\n"); break;
        }
    }
done:
    // 실패했을 때 부분 다운로드 파일만 지운다. 이미 있던 파일은 O_EXCL 덕분에 건드리지 않는다.
    if (req->output && fclose(req->output) != 0) result = 1;
    req->output = NULL;
    if (req->output_created) {
        if (result != 0) unlink(req->output_path);
        show_progress(req, false, true);
    } else if (req->upload && req->progress) show_progress(req, true, true);
    print_stats(&c, req);
    if (c.h3) quiche_h3_conn_free(c.h3);
    if (c.quic) quiche_conn_free(c.quic);
    if (c.config) quiche_config_free(c.config);
    if (c.fd >= 0) close(c.fd);
    return result;
}

static bool valid_user(const char *name) {
    size_t n = strlen(name);
    if (n < 1 || n > 20) return false;
    for (size_t i = 0; i < n; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') ||
              (name[i] >= 'A' && name[i] <= 'Z') ||
              (name[i] >= '0' && name[i] <= '9') || name[i] == '_')) return false;
    return true;
}

static bool valid_id(const char *id, bool *blob) {
    size_t n = strlen(id);
    *blob = n == 32;
    if (n == 0 || n > 32) return false;
    for (size_t i = 0; i < n; i++)
        if (!((id[i] >= '0' && id[i] <= '9') ||
              (*blob && id[i] >= 'a' && id[i] <= 'f'))) return false;
    return true;
}

static int refresh_chat(const char *host, const char *port, const char *user,
                        unsigned long *last_id, char *last_online, size_t online_cap) {
    // /events 전체를 받아 새 이벤트 ID와 바뀐 온라인 목록만 출력한다.
    // 서버는 최근 기록만 보관하므로 클라이언트가 중복 표시를 직접 막는다.
    char *events = NULL;
    size_t length = 0;
    FILE *capture = open_memstream(&events, &length);
    if (!capture) return -1;
    struct request req = {.method="GET", .path="/events", .type="text/plain",
                          .user=user, .display=capture};
    int result = perform(host, port, &req);
    if (fclose(capture) != 0) result = 1;
    int shown = 0;
    if (result == 0 && events) {
        unsigned long maximum = 0;
        for (char *line = events; *line;) {
            char *after;
            unsigned long id = strtoul(line, &after, 10);
            if (after != line && strncmp(after, " | ", 3) == 0 && id > maximum)
                maximum = id;
            line = strchr(line, '\n');
            if (!line) break;
            line++;
        }
        // 서버 재시작으로 이벤트 ID가 1부터 다시 시작하면 클라이언트 기준도 초기화한다.
        if (maximum < *last_id) *last_id = 0;
        for (char *line = events; *line;) {
            char *end = strchr(line, '\n');
            if (end) *end = '\0';
            if (strncmp(line, "online: ", 8) == 0 && strcmp(line, last_online) != 0) {
                printf("[%s]\n", line);
                snprintf(last_online, online_cap, "%s", line);
                shown++;
            }
            char *after;
            unsigned long id = strtoul(line, &after, 10);
            if (after != line && strncmp(after, " | ", 3) == 0) {
                if (id > *last_id) { printf("%s\n", line); shown++; }
            }
            if (!end) break;
            line = end + 1;
        }
        *last_id = maximum;
        fflush(stdout);
    }
    free(events);
    return result == 0 ? shown : -1;
}

static int chat(const char *self, const char *host, const char *port, const char *user) {
    // 실행할 때마다 임시 ID를 생성해 닉네임과 함께 /join한다. ID는 인증 수단이 아니다.
    // /events 조회가 접속 유지 신호이므로 채팅 루프는 약 2초마다 계속 조회한다.
    uint8_t random_id[16];
    int random_fd = open("/dev/urandom", O_RDONLY);
    if (random_fd < 0) return 1;
    size_t read_total = 0;
    while (read_total < sizeof(random_id)) {
        ssize_t n = read(random_fd, random_id + read_total, sizeof(random_id) - read_total);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(random_fd); return 1; }
        read_total += (size_t) n;
    }
    close(random_fd);
    char client_id[33] = {0};
    for (size_t i = 0; i < sizeof(random_id); i++)
        snprintf(client_id + i * 2, 3, "%02x", random_id[i]);
    if (setenv("H3_CLIENT_ID", client_id, 1) != 0) return 1;
    chat_session = true;
    struct request entered = {.method="POST", .path="/join", .type="text/plain",
                              .user=user, .display=stdout};
    if (perform(host, port, &entered) != 0) return 1;

    unsigned long last_id = 0;
    char last_online[1024] = {0};
    char *line = NULL;
    size_t cap = 0;
    int result = 0;
    pid_t transfer_pid = 0;
    const char *transfer_action = NULL;
    setvbuf(stdin, NULL, _IONBF, 0);
    puts("Chat mode: type a message, /file <path>, /get <id> [output], /list, /help, or /quit. New events appear every 2 seconds.");
    if (refresh_chat(host, port, user, &last_id, last_online, sizeof(last_online)) < 0) {
        result = 1;
        goto done;
    }
    fputs("> ", stdout); fflush(stdout);
    for (;;) {
        // 파일 전송 자식 프로세스의 종료를 비차단으로 확인해 채팅 입력을 계속 받는다.
        if (transfer_pid > 0) {
            int status;
            pid_t done = waitpid(transfer_pid, &status, WNOHANG);
            if (done > 0) {
                printf("\n[file %s %s]\n", transfer_action,
                       WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "complete" : "failed");
                transfer_pid = 0;
                fputs("> ", stdout); fflush(stdout);
            } else if (done < 0 && errno != EINTR) {
                perror("waitpid");
                transfer_pid = 0;
            }
        }
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
        int n = poll(&pfd, 1, 2000);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { perror("poll input"); result = 1; break; }
        if (n == 0) {
            // 입력이 없어도 /events를 호출해야 서버의 15초 접속 만료를 피할 수 있다.
            int shown = refresh_chat(host, port, user, &last_id,
                                     last_online, sizeof(last_online));
            if (shown < 0) fprintf(stderr, "refresh failed\n");
            if (shown > 0) { fputs("> ", stdout); fflush(stdout); }
            continue;
        }
        if (!(pfd.revents & (POLLIN | POLLHUP))) continue;
        ssize_t count = getline(&line, &cap, stdin);
        if (count < 0) break;
        if (count && line[count-1] == '\n') line[--count] = '\0';
        if (count && line[count-1] == '\r') line[--count] = '\0';
        if (!strcmp(line, "/quit")) break;
        if (!strcmp(line, "/help")) { puts("/file <path> uploads; /get <id> [output] downloads; /list refreshes; /quit exits; other text sends a message."); }
        else if (!strcmp(line, "/list")) {
            refresh_chat(host, port, user, &last_id, last_online, sizeof(last_online));
        }
        else if (strncmp(line, "/file ", 6) == 0 || strncmp(line, "/get ", 5) == 0) {
            // /get의 저장 이름은 생략할 수 있다. 생략하면 응답 헤더의 원래 이름을 쓴다.
            bool download = line[1] == 'g';
            char *id_or_path = line + (download ? 5 : 6);
            char *output = download ? strchr(id_or_path, ' ') : NULL;
            if (output) {
                *output++ = '\0';
                while (*output == ' ') output++;
            }
            bool blob;
            if (!*id_or_path || (download && !valid_id(id_or_path, &blob)))
                fprintf(stderr, "usage: /%s %s\n", download ? "get" : "file",
                        download ? "<id> [output]" : "<path>");
            else if (transfer_pid > 0) fprintf(stderr, "file transfer already in progress\n");
            else {
                // 큰 파일 전송 중에도 부모 채팅 루프가 접속 상태를 갱신한다.
                transfer_pid = fork();
                if (transfer_pid == 0) {
                    if (download && output && *output)
                        execl(self, self, host, port, user, "get", id_or_path, output, (char *) NULL);
                    else if (download)
                        execl(self, self, host, port, user, "get", id_or_path, (char *) NULL);
                    else
                        execl(self, self, host, port, user, "file", id_or_path, (char *) NULL);
                    perror("start file transfer");
                    _exit(127);
                }
                if (transfer_pid < 0) { perror("fork file transfer"); transfer_pid = 0; }
                else {
                    transfer_action = download ? "download" : "upload";
                    printf("[file %s started]\n", transfer_action);
                }
            }
        }
        else if (!strcmp(line, "/file") || !strcmp(line, "/get")) {
            fprintf(stderr, "usage: /file <path> or /get <id> [output]\n");
        }
        else if (count > 1024) { fprintf(stderr, "message must be at most 1024 bytes\n"); }
        else if (count > 0) {
            struct request req = {.method="POST", .path="/message", .type="text/plain",
                                  .user=user, .body=(uint8_t *) line, .body_len=(size_t) count,
                                  .display=stdout};
            if (perform(host, port, &req) == 0)
                refresh_chat(host, port, user, &last_id,
                             last_online, sizeof(last_online));
        }
        fputs("> ", stdout); fflush(stdout);
    }
done:
    // 채팅 종료 중 진행 중인 전송은 멈춘 뒤 /leave를 보내 즉시 퇴장 표시한다.
    if (transfer_pid > 0) {
        kill(transfer_pid, SIGTERM);
        while (waitpid(transfer_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    free(line);
    struct request left = {.method="POST", .path="/leave", .type="text/plain",
                           .user=user, .display=stdout};
    if (perform(host, port, &left) != 0) result = 1;
    chat_session = false;
    return result;
}

int main(int argc, char **argv) {
    // 셸 명령을 HTTP 메서드·경로·본문으로 변환하는 진입점이다.
    // chat만 계속 실행되고 나머지는 요청 한 번을 처리한 뒤 종료한다.
    if (argc < 5 || !valid_user(argc >= 4 ? argv[3] : "")) {
        fprintf(stderr, "usage: %s <host> <port> <user> list | send <text> | photo <jpg/png> | voice <ogg/wav> | file <path> | get <id> [output] | chat | enter | leave\n", argv[0]);
        return 2;
    }
    struct request req = {.method="GET", .path="/events", .type="text/plain",
                          .user=argv[3], .display=stdout};
    char path[64];
    char default_output[40];
    uint8_t *media = NULL;
    int code = 2;
    if (!strcmp(argv[4], "chat") && argc == 5) return chat(argv[0], argv[1], argv[2], argv[3]);
    if (!strcmp(argv[4], "list") && argc == 5) {
    } else if ((!strcmp(argv[4], "enter") || !strcmp(argv[4], "leave")) && argc == 5) {
        req.method = "POST";
        req.path = !strcmp(argv[4], "enter") ? "/join" : "/leave";
    } else if (!strcmp(argv[4], "send") && argc == 6) {
        req.method = "POST"; req.path = "/message";
        req.body = (uint8_t *) argv[5]; req.body_len = strlen(argv[5]);
        if (req.body_len < 1 || req.body_len > 1024) {
            fprintf(stderr, "message must be 1-1024 bytes\n"); return 2;
        }
    } else if (!strcmp(argv[4], "file") && argc == 6) {
        // basename만 서버에 보낸다. 로컬 전체 경로는 다른 사용자에게 노출하지 않는다.
        req.method = "POST"; req.path = "/blob"; req.type = "application/octet-stream";
        req.upload = fopen(argv[5], "rb");
        struct stat st;
        if (!req.upload || fstat(fileno(req.upload), &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t) st.st_size > MAX_FILE_BYTES) {
            fprintf(stderr, "file must be regular and at most 16 GiB\n");
            if (req.upload) fclose(req.upload);
            return 2;
        }
        req.upload_size = (uint64_t) st.st_size;
        const char *name = strrchr(argv[5], '/');
        name = name ? name + 1 : argv[5];
        if (!h3_file_name_encode(name, req.file_name_hex)) {
            fprintf(stderr, "invalid file name\n");
            fclose(req.upload);
            return 2;
        }
        req.progress = true;
    } else if ((!strcmp(argv[4], "photo") || !strcmp(argv[4], "voice")) && argc == 6) {
        bool photo = !strcmp(argv[4], "photo");
        const char *dot = strrchr(argv[5], '.');
        if (!dot || (photo && strcmp(dot, ".jpg") && strcmp(dot, ".png")) ||
            (!photo && strcmp(dot, ".ogg") && strcmp(dot, ".wav"))) {
            fprintf(stderr, "supported formats: .jpg .png .ogg .wav\n"); return 2;
        }
        req.method = "POST"; req.path = photo ? "/photo" : "/voice";
        req.type = photo ? (!strcmp(dot, ".png") ? "image/png" : "image/jpeg") :
                           (!strcmp(dot, ".ogg") ? "audio/ogg" : "audio/wav");
        FILE *input = fopen(argv[5], "rb");
        if (!input) { perror("open input"); return 1; }
        media = malloc(MAX_MEDIA + 1);
        if (!media) { fclose(input); return 1; }
        req.body_len = fread(media, 1, MAX_MEDIA + 1, input);
        fclose(input);
        if (!req.body_len || req.body_len > MAX_MEDIA) {
            fprintf(stderr, "file must be between 1 and %d bytes\n", MAX_MEDIA);
            free(media); return 2;
        }
        req.body = media;
    } else if (!strcmp(argv[4], "get") && (argc == 6 || argc == 7)) {
        // 저장 이름을 지정하지 않으면 우선 ID.bin으로 준비하고, 서버가 안전한 원래
        // 이름을 보내면 HEADERS 처리 시 그 이름으로 바꾼다.
        bool blob;
        if (!valid_id(argv[5], &blob)) { fprintf(stderr, "invalid file ID\n"); return 2; }
        snprintf(path, sizeof(path), blob ? "/blob/%s" : "/file/%s", argv[5]);
        req.path = path; req.progress = true;
        if (argc == 7) req.output_path = argv[6];
        else {
            snprintf(default_output, sizeof(default_output), "%s.bin", argv[5]);
            req.output_path = default_output;
            req.auto_name = true;
        }
    } else {
        fprintf(stderr, "invalid command\n"); return 2;
    }
    code = perform(argv[1], argv[2], &req);
    if (req.upload) fclose(req.upload);
    free(media);
    return code;
}
