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

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fcntl.h>
#include <errno.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>

#include <ev.h>

#include <quiche.h>

#define LOCAL_CONN_ID_LEN 16

#define MAX_DATAGRAM_SIZE 1200
#define MAX_BODY (128 * 1024)
#define MAX_FILE_BYTES (16ULL * 1024 * 1024 * 1024)
#define FILE_CHUNK 16384

// Team: TODO - 제출 전 팀원 이름·학번·실제 담당 작업을 기입하세요.
// Linux/WSL 클라이언트: UDP 데이터그램을 직접 주고받고 HTTP/3는 quiche로 처리한다.

static const char *method = "GET";
static const char *path = "/events";
static const char *user = NULL;
static const char *content_type = "text/plain";
static uint8_t *request_body = NULL;
static size_t request_len = 0;
static size_t request_offset = 0;
static int64_t request_stream = -1;
static bool owns_request_body = false;
static FILE *upload_file = NULL;
static uint64_t upload_size = 0;
static uint64_t upload_sent = 0;
static uint8_t upload_chunk[FILE_CHUNK];
static size_t upload_chunk_len = 0;
static size_t upload_chunk_offset = 0;
static bool upload_fin_sent = false;
static bool upload_failed = false;
static FILE *output_file = NULL;
static const char *output_path = NULL;
static bool output_created = false;
static int response_status = 0;
static long long expected_length = -1;
static size_t received_length = 0;

struct conn_io {
    ev_timer timer;

    const char *host;

    int sock;

    struct sockaddr_storage local_addr;
    socklen_t local_addr_len;

    quiche_conn *conn;

    quiche_h3_conn *http3;
};

static void flush_egress(struct ev_loop *loop, struct conn_io *conn_io) {
    // quiche가 만든 QUIC 패킷을 UDP로 보내고 다음 타이머를 등록한다.
    static uint8_t out[MAX_DATAGRAM_SIZE];

    quiche_send_info send_info;

    while (1) {
        ssize_t written = quiche_conn_send(conn_io->conn, out, sizeof(out),
                                           &send_info);

        if (written == QUICHE_ERR_DONE) {
            break;
        }

        if (written < 0) {
            fprintf(stderr, "failed to create packet: %zd\n", written);
            return;
        }

        ssize_t sent = sendto(conn_io->sock, out, written, 0,
                              (struct sockaddr *) &send_info.to,
                              send_info.to_len);

        if (sent != written) {
            perror("failed to send");
            return;
        }

    }

    double t = quiche_conn_timeout_as_nanos(conn_io->conn) / 1e9f;
    conn_io->timer.repeat = t;
    ev_timer_again(loop, &conn_io->timer);
}

static int for_each_header(uint8_t *name, size_t name_len,
                           uint8_t *value, size_t value_len,
                           void *argp) {
    (void) argp;
    if (name_len == 7 && memcmp(name, ":status", 7) == 0 && value_len == 3) {
        response_status = (value[0] - '0') * 100 +
                          (value[1] - '0') * 10 + value[2] - '0';
    } else if (name_len == 14 && memcmp(name, "content-length", 14) == 0 &&
               value_len > 0 && value_len < 20) {
        char size_text[20];
        memcpy(size_text, value, value_len);
        size_text[value_len] = '\0';
        char *end;
        long long parsed = strtoll(size_text, &end, 10);
        if (*end == '\0' && parsed >= 0) expected_length = parsed;
    }

    return 0;
}

static void send_pending_body(struct conn_io *conn_io) {
    // 흐름 제어로 일부만 써질 수 있어 남은 요청 본문을 다음 기회에 이어 보낸다.
    if (upload_file != NULL) {
        if (request_stream < 0 || upload_fin_sent || upload_failed) return;
        for (;;) {
            if (upload_chunk_offset == upload_chunk_len) {
                if (upload_sent == upload_size) {
                    ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                                    request_stream, NULL, 0, true);
                    if (n == 0) upload_fin_sent = true;
                    else if (n != QUICHE_H3_ERR_DONE) upload_failed = true;
                    return;
                }
                size_t want = upload_size - upload_sent > FILE_CHUNK ?
                              FILE_CHUNK : (size_t) (upload_size - upload_sent);
                upload_chunk_len = fread(upload_chunk, 1, want, upload_file);
                upload_chunk_offset = 0;
                if (upload_chunk_len != want) {
                    fprintf(stderr, "input file changed or could not be read\n");
                    upload_failed = true;
                    return;
                }
            }
            ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                            request_stream, upload_chunk + upload_chunk_offset,
                                            upload_chunk_len - upload_chunk_offset, false);
            if (n > 0) {
                upload_chunk_offset += (size_t) n;
                upload_sent += (size_t) n;
                continue;
            }
            if (n != QUICHE_H3_ERR_DONE) upload_failed = true;
            return;
        }
    }
    if (request_stream < 0 || request_offset == request_len) return;
    ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                    request_stream, request_body + request_offset,
                                    request_len - request_offset, true);
    if (n > 0) request_offset += (size_t) n;
    else if (n != QUICHE_H3_ERR_DONE)
        fprintf(stderr, "failed to send request body: %zd\n", n);
}

static void recv_cb(EV_P_ ev_io *w, int revents) {
    (void) revents;
    static bool req_sent = false;

    struct conn_io *conn_io = w->data;

    static uint8_t buf[65535];

    while (1) {
        struct sockaddr_storage peer_addr;
        socklen_t peer_addr_len = sizeof(peer_addr);
        memset(&peer_addr, 0, peer_addr_len);

        ssize_t read = recvfrom(conn_io->sock, buf, sizeof(buf), 0,
                                (struct sockaddr *) &peer_addr,
                                &peer_addr_len);

        if (read < 0) {
            if ((errno == EWOULDBLOCK) || (errno == EAGAIN)) {
                break;
            }

            perror("failed to read");
            return;
        }

        quiche_recv_info recv_info = {
            (struct sockaddr *) &peer_addr,
            peer_addr_len,

            (struct sockaddr *) &conn_io->local_addr,
            conn_io->local_addr_len,
        };

        // 받은 UDP 데이터그램을 QUIC 연결에 전달한다.
        ssize_t done = quiche_conn_recv(conn_io->conn, buf, read, &recv_info);

        if (done < 0) {
            fprintf(stderr, "failed to process packet: %zd\n", done);
            continue;
        }

    }

    if (quiche_conn_is_closed(conn_io->conn)) {
        ev_break(EV_A_ EVBREAK_ONE);
        return;
    }

    if (quiche_conn_is_established(conn_io->conn) && !req_sent) {
        // TLS 협상에서 HTTP/3(h3)가 선택된 뒤 요청 스트림을 연다.
        const uint8_t *app_proto;
        size_t app_proto_len;

        quiche_conn_application_proto(conn_io->conn, &app_proto, &app_proto_len);
        if (app_proto_len != 2 || memcmp(app_proto, "h3", 2) != 0) {
            fprintf(stderr, "server did not negotiate HTTP/3\n");
            ev_break(EV_A_ EVBREAK_ONE);
            return;
        }

        quiche_h3_config *config = quiche_h3_config_new();
        if (config == NULL) {
            fprintf(stderr, "failed to create HTTP/3 config\n");
            return;
        }

        conn_io->http3 = quiche_h3_conn_new_with_transport(conn_io->conn, config);
        if (conn_io->http3 == NULL) {
            fprintf(stderr, "failed to create HTTP/3 connection\n");
            return;
        }

        quiche_h3_config_free(config);

        char upload_length[32];
        snprintf(upload_length, sizeof(upload_length), "%" PRIu64, upload_size);
        quiche_h3_header headers[] = {
            {
                .name = (const uint8_t *) ":method",
                .name_len = sizeof(":method") - 1,

                .value = (const uint8_t *) method,
                .value_len = strlen(method),
            },

            {
                .name = (const uint8_t *) ":scheme",
                .name_len = sizeof(":scheme") - 1,

                .value = (const uint8_t *) "https",
                .value_len = sizeof("https") - 1,
            },

            {
                .name = (const uint8_t *) ":authority",
                .name_len = sizeof(":authority") - 1,

                .value = (const uint8_t *) conn_io->host,
                .value_len = strlen(conn_io->host),
            },

            {
                .name = (const uint8_t *) ":path",
                .name_len = sizeof(":path") - 1,

                .value = (const uint8_t *) path,
                .value_len = strlen(path),
            },

            {
                .name = (const uint8_t *) "user-agent",
                .name_len = sizeof("user-agent") - 1,

                .value = (const uint8_t *) "h3-team-chat",
                .value_len = sizeof("h3-team-chat") - 1,
            },
            { .name = (uint8_t *) "x-user", .name_len = 6,
              .value = (uint8_t *) user, .value_len = strlen(user) },
            { .name = (uint8_t *) "content-type", .name_len = 12,
              .value = (uint8_t *) content_type, .value_len = strlen(content_type) },
            { .name = (uint8_t *) "content-length", .name_len = 14,
              .value = (uint8_t *) upload_length, .value_len = strlen(upload_length) },
        };

        int64_t stream_id = quiche_h3_send_request(conn_io->http3,
                                                   conn_io->conn,
                                                   headers, upload_file != NULL ? 8 : 7,
                                                   request_len == 0 && upload_file == NULL);
        if (stream_id < 0) {
            fprintf(stderr, "failed to open HTTP/3 request: %" PRId64 "\n", stream_id);
            ev_break(EV_A_ EVBREAK_ONE);
            return;
        }
        request_stream = stream_id;
        send_pending_body(conn_io);
        if (upload_failed) { ev_break(EV_A_ EVBREAK_ONE); return; }

        req_sent = true;
    }

    if (quiche_conn_is_established(conn_io->conn)) {
        quiche_h3_event *ev;

        while (1) {
            int64_t s = quiche_h3_conn_poll(conn_io->http3,
                                            conn_io->conn,
                                            &ev);

            if (s < 0) {
                break;
            }

            switch (quiche_h3_event_type(ev)) {
                case QUICHE_H3_EVENT_HEADERS: {
                    int rc = quiche_h3_event_for_each_header(ev, for_each_header,
                                                             NULL);

                    if (rc != 0) {
                        fprintf(stderr, "failed to process headers");
                    }

                    if (output_path != NULL && response_status == 200 && output_file == NULL) {
                        if (expected_length < 0) {
                            fprintf(stderr, "missing Content-Length\n");
                            response_status = 0;
                            ev_break(EV_A_ EVBREAK_ONE);
                            return;
                        }
                        int fd = open(output_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
                        if (fd < 0 || (output_file = fdopen(fd, "wb")) == NULL) {
                            perror("open output");
                            if (fd >= 0) close(fd);
                            response_status = 0;
                            ev_break(EV_A_ EVBREAK_ONE);
                            return;
                        }
                        output_created = true;
                    }

                    break;
                }

                case QUICHE_H3_EVENT_DATA: {
                    // 파일 다운로드면 새 파일에, 목록·응답이면 표준 출력에 쓴다.
                    for (;;) {
                        ssize_t len = quiche_h3_recv_body(conn_io->http3,
                                                          conn_io->conn, s,
                                                          buf, sizeof(buf));

                        if (len <= 0) {
                            break;
                        }

                        FILE *dest = output_file != NULL ? output_file : stdout;
                        if (fwrite(buf, 1, (size_t) len, dest) != (size_t) len) {
                            perror("failed to write response");
                            response_status = 0;
                            ev_break(EV_A_ EVBREAK_ONE);
                            return;
                        }
                        received_length += (size_t) len;
                    }

                    break;
                }

                case QUICHE_H3_EVENT_FINISHED:
                    // 선언된 Content-Length와 실제 수신량이 같은지 확인한다.
                    if (expected_length >= 0 &&
                        received_length != (size_t) expected_length) {
                        fprintf(stderr, "incomplete response: expected %lld, got %zu bytes\n",
                                expected_length, received_length);
                        response_status = 0;
                    }
                    ev_break(EV_A_ EVBREAK_ONE);
                    break;

                case QUICHE_H3_EVENT_RESET:
                    fprintf(stderr, "request was reset\n");

                    ev_break(EV_A_ EVBREAK_ONE);
                    break;

                case QUICHE_H3_EVENT_PRIORITY_UPDATE:
                    break;

                case QUICHE_H3_EVENT_GOAWAY: {
                    fprintf(stderr, "got GOAWAY\n");
                    break;
                }
            }

            quiche_h3_event_free(ev);
        }
    }

    send_pending_body(conn_io);
    if (upload_failed) { ev_break(EV_A_ EVBREAK_ONE); return; }
    flush_egress(loop, conn_io);
}

static void timeout_cb(EV_P_ ev_timer *w, int revents) {
    (void) revents;
    struct conn_io *conn_io = w->data;
    quiche_conn_on_timeout(conn_io->conn);

    send_pending_body(conn_io);
    if (upload_failed) { ev_break(EV_A_ EVBREAK_ONE); return; }
    flush_egress(loop, conn_io);

    if (quiche_conn_is_closed(conn_io->conn)) {
        quiche_stats stats;
        quiche_path_stats path_stats;

        quiche_conn_stats(conn_io->conn, &stats);
        quiche_conn_path_stats(conn_io->conn, 0, &path_stats);

        fprintf(stderr, "connection closed, recv=%zu sent=%zu lost=%zu rtt=%" PRIu64 "ns\n",
                stats.recv, stats.sent, stats.lost, path_stats.rtt);

        ev_break(EV_A_ EVBREAK_ONE);
        return;
    }
}

int main(int argc, char *argv[]) {
    // CLI 명령을 HTTP 메서드·경로·본문으로 변환한다.
    if (argc < 5) {
        fprintf(stderr, "usage: %s <host> <port> <user> list | send <text> | photo <jpg/png> | voice <ogg/wav> | file <path> | get <id> <output>\n", argv[0]);
        return 2;
    }
    user = argv[3];
    if (strcmp(argv[4], "send") == 0 && argc == 6) {
        method = "POST";
        path = "/message";
        request_body = (uint8_t *) argv[5];
        request_len = strlen(argv[5]);
    } else if (strcmp(argv[4], "file") == 0 && argc == 6) {
        method = "POST";
        path = "/blob";
        content_type = "application/octet-stream";
        upload_file = fopen(argv[5], "rb");
        struct stat file_stat;
        if (upload_file == NULL || fstat(fileno(upload_file), &file_stat) != 0 ||
            !S_ISREG(file_stat.st_mode) || file_stat.st_size < 0 ||
            (uint64_t) file_stat.st_size > MAX_FILE_BYTES) {
            fprintf(stderr, "file must be regular and at most 16 GiB\n");
            if (upload_file != NULL) fclose(upload_file);
            return 2;
        }
        upload_size = (uint64_t) file_stat.st_size;
    } else if ((strcmp(argv[4], "photo") == 0 || strcmp(argv[4], "voice") == 0) && argc == 6) {
        bool photo = strcmp(argv[4], "photo") == 0;
        method = "POST";
        path = photo ? "/photo" : "/voice";
        const char *dot = strrchr(argv[5], '.');
        if (dot == NULL ||
            (photo && strcmp(dot, ".jpg") != 0 && strcmp(dot, ".png") != 0) ||
            (!photo && strcmp(dot, ".ogg") != 0 && strcmp(dot, ".wav") != 0)) {
            fprintf(stderr, "supported formats: .jpg .png .ogg .wav\n");
            return 2;
        }
        content_type = photo ? (strcmp(dot, ".png") == 0 ? "image/png" : "image/jpeg") :
                               (strcmp(dot, ".ogg") == 0 ? "audio/ogg" : "audio/wav");
        FILE *input = fopen(argv[5], "rb");
        if (input == NULL) { perror("open input"); return 1; }
        request_body = malloc(MAX_BODY + 1);
        if (request_body == NULL) return 1;
        owns_request_body = true;
        request_len = fread(request_body, 1, MAX_BODY + 1, input);
        fclose(input);
        if (request_len == 0 || request_len > MAX_BODY) {
            fprintf(stderr, "file must be between 1 and %d bytes\n", MAX_BODY);
            return 2;
        }
    } else if (strcmp(argv[4], "get") == 0 && argc == 7) {
        static char file_path[64];
        size_t id_len = strlen(argv[5]);
        bool blob = id_len == 32;
        bool numeric = id_len > 0 && id_len < 32;
        for (size_t i = 0; i < id_len; i++) {
            char c = argv[5][i];
            if (!((c >= '0' && c <= '9') || (blob && c >= 'a' && c <= 'f'))) blob = false;
            if (!(c >= '0' && c <= '9')) numeric = false;
        }
        if (!blob && !numeric) { fprintf(stderr, "invalid file ID\n"); return 2; }
        snprintf(file_path, sizeof(file_path), blob ? "/blob/%s" : "/file/%s", argv[5]);
        path = file_path;
        output_path = argv[6];
    } else if (!(strcmp(argv[4], "list") == 0 && argc == 5)) {
        fprintf(stderr, "invalid command\n");
        return 2;
    }
    const char *host = argv[1];
    const char *port = argv[2];

    const struct addrinfo hints = {
        .ai_family = PF_UNSPEC,
        .ai_socktype = SOCK_DGRAM,
        .ai_protocol = IPPROTO_UDP
    };


    struct addrinfo *peer;
    if (getaddrinfo(host, port, &hints, &peer) != 0) {
        perror("failed to resolve host");
        return -1;
    }

    // 서버 주소로 보낼 비차단 UDP 소켓을 만든다.
    int sock = socket(peer->ai_family, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("failed to create socket");
        return -1;
    }

    if (fcntl(sock, F_SETFL, O_NONBLOCK) != 0) {
        perror("failed to make socket non-blocking");
        return -1;
    }

    quiche_config *config = quiche_config_new(QUICHE_PROTOCOL_VERSION);
    if (config == NULL) {
        fprintf(stderr, "failed to create config\n");
        return -1;
    }

    quiche_config_set_application_protos(config,
        (uint8_t *) QUICHE_H3_APPLICATION_PROTOCOL,
        sizeof(QUICHE_H3_APPLICATION_PROTOCOL) - 1);

    const char *cert_file = getenv("H3_CERT_FILE");
    // 초대 파일에서 추출한 인증서(또는 cert.crt)를 신뢰 기준으로 서버를 검증한다.
    if (quiche_config_load_verify_locations_from_file(config,
            cert_file != NULL ? cert_file : "./cert.crt") != 0) {
        fprintf(stderr, "server certificate could not be loaded\n");
        return 1;
    }
    quiche_config_verify_peer(config, true);

    quiche_config_set_max_idle_timeout(config, 30000);
    quiche_config_set_max_recv_udp_payload_size(config, MAX_DATAGRAM_SIZE);
    quiche_config_set_max_send_udp_payload_size(config, MAX_DATAGRAM_SIZE);
    quiche_config_set_initial_max_data(config, 10000000);
    quiche_config_set_initial_max_stream_data_bidi_local(config, 1000000);
    quiche_config_set_initial_max_stream_data_bidi_remote(config, 1000000);
    quiche_config_set_initial_max_stream_data_uni(config, 1000000);
    quiche_config_set_initial_max_streams_bidi(config, 100);
    quiche_config_set_initial_max_streams_uni(config, 100);
    quiche_config_set_disable_active_migration(config, true);

    if (getenv("SSLKEYLOGFILE")) {
      quiche_config_log_keys(config);
    }

    uint8_t scid[LOCAL_CONN_ID_LEN];
    int rng = open("/dev/urandom", O_RDONLY);
    if (rng < 0) {
        perror("failed to open /dev/urandom");
        return -1;
    }

    ssize_t rand_len = read(rng, &scid, sizeof(scid));
    if (rand_len < 0) {
        perror("failed to create connection ID");
        return -1;
    }

    struct conn_io *conn_io = malloc(sizeof(*conn_io));
    if (conn_io == NULL) {
        fprintf(stderr, "failed to allocate connection IO\n");
        return -1;
    }

    conn_io->local_addr_len = sizeof(conn_io->local_addr);
    if (getsockname(sock, (struct sockaddr *)&conn_io->local_addr,
                    &conn_io->local_addr_len) != 0)
    {
        perror("failed to get local address of socket");
        return -1;
    };

    quiche_conn *conn = quiche_connect(host, (const uint8_t *) scid, sizeof(scid),
                                       (struct sockaddr *) &conn_io->local_addr,
                                       conn_io->local_addr_len,
                                       peer->ai_addr, peer->ai_addrlen, config);

    if (conn == NULL) {
        fprintf(stderr, "failed to create connection\n");
        return -1;
    }

    conn_io->sock = sock;
    conn_io->conn = conn;
    conn_io->host = host;

    ev_io watcher;

    struct ev_loop *loop = ev_default_loop(0);

    ev_io_init(&watcher, recv_cb, conn_io->sock, EV_READ);
    ev_io_start(loop, &watcher);
    watcher.data = conn_io;

    ev_init(&conn_io->timer, timeout_cb);
    conn_io->timer.data = conn_io;

    flush_egress(loop, conn_io);

    ev_loop(loop, 0);

    freeaddrinfo(peer);

    quiche_h3_conn_free(conn_io->http3);

    quiche_conn_free(conn);

    quiche_config_free(config);

    if (output_file != NULL && fclose(output_file) != 0) response_status = 0;
    if (output_created && !(response_status >= 200 && response_status < 300))
        unlink(output_path);
    if (upload_file != NULL) fclose(upload_file);
    if (owns_request_body) free(request_body);

    return response_status >= 200 && response_status < 300 ? 0 : 1;
}
