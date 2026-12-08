// Copyright (C) 2018-2019, Cloudflare, Inc.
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
#include <unistd.h>

#include <fcntl.h>
#include <errno.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>

#include <ev.h>
#include <uthash.h>

#include <quiche.h>

#define LOCAL_CONN_ID_LEN 16

#define MAX_DATAGRAM_SIZE 1200
#define MAX_BODY (128 * 1024)
#define MAX_ITEMS 100

// Team: TODO - add names, student IDs, and individual contributions before submission.

struct request {
    int64_t stream_id;
    char method[8];
    char path[64];
    char user[32];
    char content_type[32];
    uint8_t *body;
    size_t body_len;
    bool too_large;
    struct request *next;
};

struct response {
    int64_t stream_id;
    uint8_t *body;
    size_t len;
    size_t offset;
    struct response *next;
};

struct item {
    int id;
    char kind[8];
    char user[32];
    char content_type[32];
    uint8_t *body;
    size_t body_len;
};

static struct item items[MAX_ITEMS];
static size_t item_count = 0;
static int next_id = 1;

#define MAX_TOKEN_LEN \
    sizeof("quiche") - 1 + \
    sizeof(struct sockaddr_storage) + \
    QUICHE_MAX_CONN_ID_LEN

struct connections {
    int sock;

    struct sockaddr *local_addr;
    socklen_t local_addr_len;

    struct conn_io *h;
};

struct conn_io {
    ev_timer timer;

    int sock;

    uint8_t cid[LOCAL_CONN_ID_LEN];

    quiche_conn *conn;
    quiche_h3_conn *http3;

    struct request *requests;
    struct response *responses;

    struct sockaddr_storage peer_addr;
    socklen_t peer_addr_len;

    UT_hash_handle hh;
};

static quiche_config *config = NULL;

static quiche_h3_config *http3_config = NULL;

static struct connections *conns = NULL;

static void timeout_cb(EV_P_ ev_timer *w, int revents);

static void flush_egress(struct ev_loop *loop, struct conn_io *conn_io) {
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
                              (struct sockaddr *) &conn_io->peer_addr,
                              conn_io->peer_addr_len);
        if (sent != written) {
            perror("failed to send");
            return;
        }

    }

    double t = quiche_conn_timeout_as_nanos(conn_io->conn) / 1e9f;
    conn_io->timer.repeat = t;
    ev_timer_again(loop, &conn_io->timer);
}

static void mint_token(const uint8_t *dcid, size_t dcid_len,
                       struct sockaddr_storage *addr, socklen_t addr_len,
                       uint8_t *token, size_t *token_len) {
    // shortcut: this example retry token is forgeable; replace before public deployment.
    memcpy(token, "quiche", sizeof("quiche") - 1);
    memcpy(token + sizeof("quiche") - 1, addr, addr_len);
    memcpy(token + sizeof("quiche") - 1 + addr_len, dcid, dcid_len);

    *token_len = sizeof("quiche") - 1 + addr_len + dcid_len;
}

static bool validate_token(const uint8_t *token, size_t token_len,
                           struct sockaddr_storage *addr, socklen_t addr_len,
                           uint8_t *odcid, size_t *odcid_len) {
    if ((token_len < sizeof("quiche") - 1) ||
         memcmp(token, "quiche", sizeof("quiche") - 1)) {
        return false;
    }

    token += sizeof("quiche") - 1;
    token_len -= sizeof("quiche") - 1;

    if ((token_len < addr_len) || memcmp(token, addr, addr_len)) {
        return false;
    }

    token += addr_len;
    token_len -= addr_len;

    if (*odcid_len < token_len) {
        return false;
    }

    memcpy(odcid, token, token_len);
    *odcid_len = token_len;

    return true;
}

static uint8_t *gen_cid(uint8_t *cid, size_t cid_len) {
    int rng = open("/dev/urandom", O_RDONLY);
    if (rng < 0) {
        perror("failed to open /dev/urandom");
        return NULL;
    }

    ssize_t rand_len = read(rng, cid, cid_len);
    close(rng);
    if (rand_len != (ssize_t) cid_len) {
        perror("failed to create connection ID");
        return NULL;
    }

    return cid;
}

static struct conn_io *create_conn(uint8_t *scid, size_t scid_len,
                                   uint8_t *odcid, size_t odcid_len,
                                   struct sockaddr *local_addr,
                                   socklen_t local_addr_len,
                                   struct sockaddr_storage *peer_addr,
                                   socklen_t peer_addr_len)
{
    struct conn_io *conn_io = calloc(1, sizeof(*conn_io));
    if (conn_io == NULL) {
        fprintf(stderr, "failed to allocate connection IO\n");
        return NULL;
    }

    if (scid_len != LOCAL_CONN_ID_LEN) {
        fprintf(stderr, "failed, scid length too short\n");
    }

    memcpy(conn_io->cid, scid, LOCAL_CONN_ID_LEN);

    quiche_conn *conn = quiche_accept(conn_io->cid, LOCAL_CONN_ID_LEN,
                                      odcid, odcid_len,
                                      local_addr,
                                      local_addr_len,
                                      (struct sockaddr *) peer_addr,
                                      peer_addr_len,
                                      config);

    if (conn == NULL) {
        fprintf(stderr, "failed to create connection\n");
        free(conn_io);
        return NULL;
    }

    conn_io->sock = conns->sock;
    conn_io->conn = conn;

    memcpy(&conn_io->peer_addr, peer_addr, peer_addr_len);
    conn_io->peer_addr_len = peer_addr_len;

    ev_init(&conn_io->timer, timeout_cb);
    conn_io->timer.data = conn_io;

    HASH_ADD(hh, conns->h, cid, LOCAL_CONN_ID_LEN, conn_io);


    return conn_io;
}

static int for_each_header(uint8_t *name, size_t name_len,
                           uint8_t *value, size_t value_len,
                           void *argp) {
    struct request *req = argp;
    char *dest = NULL;
    size_t cap = 0;
    if (name_len == 7 && memcmp(name, ":method", 7) == 0) {
        dest = req->method; cap = sizeof(req->method);
    } else if (name_len == 5 && memcmp(name, ":path", 5) == 0) {
        dest = req->path; cap = sizeof(req->path);
    } else if (name_len == 6 && memcmp(name, "x-user", 6) == 0) {
        dest = req->user; cap = sizeof(req->user);
    } else if (name_len == 12 && memcmp(name, "content-type", 12) == 0) {
        dest = req->content_type; cap = sizeof(req->content_type);
    }
    if (dest != NULL && value_len < cap) {
        memcpy(dest, value, value_len);
        dest[value_len] = '\0';
    }

    return 0;
}

static struct request *find_request(struct conn_io *conn_io, int64_t stream_id) {
    for (struct request *r = conn_io->requests; r != NULL; r = r->next) {
        if (r->stream_id == stream_id) return r;
    }
    return NULL;
}

static void remove_request(struct conn_io *conn_io, int64_t stream_id) {
    struct request **p = &conn_io->requests;
    while (*p != NULL) {
        if ((*p)->stream_id == stream_id) {
            struct request *old = *p;
            *p = old->next;
            free(old->body);
            free(old);
            return;
        }
        p = &(*p)->next;
    }
}

static void send_pending_responses(struct conn_io *conn_io) {
    struct response **p = &conn_io->responses;
    while (*p != NULL) {
        struct response *r = *p;
        while (r->offset < r->len) {
            size_t chunk = r->len - r->offset;
            if (chunk > 4096) chunk = 4096;
            ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                            r->stream_id, r->body + r->offset,
                                            chunk, false);
            if (n > 0) r->offset += (size_t) n;
            if (n <= 0 || (size_t) n < chunk) break;
        }
        if (r->offset == r->len) {
            ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                            r->stream_id, NULL, 0, true);
            if (n == 0) {
                *p = r->next;
                free(r->body);
                free(r);
                continue;
            }
        }
        p = &r->next;
    }
}

static void reply(struct conn_io *conn_io, int64_t stream_id,
                  const char *status, const char *content_type,
                  const uint8_t *body, size_t body_len) {
    char length[24];
    snprintf(length, sizeof(length), "%zu", body_len);
    quiche_h3_header headers[] = {
        { (uint8_t *) ":status", 7, (uint8_t *) status, strlen(status) },
        { (uint8_t *) "content-type", 12, (uint8_t *) content_type, strlen(content_type) },
        { (uint8_t *) "content-length", 14, (uint8_t *) length, strlen(length) },
    };
    if (quiche_h3_send_response(conn_io->http3, conn_io->conn, stream_id,
                                headers, 3, body_len == 0) < 0) return;
    if (body_len != 0) {
        struct response *r = calloc(1, sizeof(*r));
        if (r == NULL) return;
        r->body = malloc(body_len);
        if (r->body == NULL) { free(r); return; }
        memcpy(r->body, body, body_len);
        r->len = body_len;
        r->stream_id = stream_id;
        r->next = conn_io->responses;
        conn_io->responses = r;
        send_pending_responses(conn_io);
    }
}

static bool valid_user(const char *user) {
    size_t n = strlen(user);
    if (n == 0 || n > 20) return false;
    for (size_t i = 0; i < n; i++) {
        if (!((user[i] >= 'a' && user[i] <= 'z') ||
              (user[i] >= 'A' && user[i] <= 'Z') ||
              (user[i] >= '0' && user[i] <= '9') || user[i] == '_')) return false;
    }
    return true;
}

static void handle_request(struct conn_io *conn_io, struct request *req) {
    if (req->too_large) {
        reply(conn_io, req->stream_id, "413", "text/plain", (uint8_t *) "too large\n", 10);
        return;
    }
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/events") == 0) {
        char output[65536];
        size_t used = 0;
        for (size_t i = 0; i < item_count; i++) {
            struct item *it = &items[i];
            int n = snprintf(output + used, sizeof(output) - used, "%d | %s | %s | ",
                             it->id, it->user, it->kind);
            if (n < 0 || (size_t) n >= sizeof(output) - used) break;
            used += (size_t) n;
            if (strcmp(it->kind, "text") == 0) {
                for (size_t j = 0; j < it->body_len && used + 2 < sizeof(output); j++) {
                    char c = (char) it->body[j];
                    output[used++] = (c == '\n' || c == '\r') ? ' ' : c;
                }
            } else {
                n = snprintf(output + used, sizeof(output) - used, "download: /file/%d", it->id);
                if (n < 0 || (size_t) n >= sizeof(output) - used) break;
                used += (size_t) n;
            }
            if (used + 1 >= sizeof(output)) break;
            output[used++] = '\n';
        }
        reply(conn_io, req->stream_id, "200", "text/plain; charset=utf-8",
              (uint8_t *) output, used);
        return;
    }
    int file_id;
    int consumed = 0;
    if (strcmp(req->method, "GET") == 0 &&
        sscanf(req->path, "/file/%d%n", &file_id, &consumed) == 1 &&
        file_id > 0 && req->path[consumed] == '\0') {
        for (size_t i = 0; i < item_count; i++) {
            if (items[i].id == file_id && strcmp(items[i].kind, "text") != 0) {
                reply(conn_io, req->stream_id, "200", items[i].content_type,
                      items[i].body, items[i].body_len);
                return;
            }
        }
        reply(conn_io, req->stream_id, "404", "text/plain", (uint8_t *) "not found\n", 10);
        return;
    }
    bool text = strcmp(req->path, "/message") == 0;
    bool photo = strcmp(req->path, "/photo") == 0;
    bool voice = strcmp(req->path, "/voice") == 0;
    if (strcmp(req->method, "POST") != 0 || !(text || photo || voice)) {
        reply(conn_io, req->stream_id, "404", "text/plain", (uint8_t *) "not found\n", 10);
        return;
    }
    if (!valid_user(req->user) || req->body_len == 0 ||
        (text && req->body_len > 1024) ||
        (photo && strcmp(req->content_type, "image/jpeg") != 0 && strcmp(req->content_type, "image/png") != 0) ||
        (voice && strcmp(req->content_type, "audio/ogg") != 0 && strcmp(req->content_type, "audio/wav") != 0)) {
        reply(conn_io, req->stream_id, "400", "text/plain", (uint8_t *) "bad request\n", 12);
        return;
    }
    if (item_count == MAX_ITEMS) {
        free(items[0].body);
        memmove(items, items + 1, (MAX_ITEMS - 1) * sizeof(items[0]));
        item_count--;
    }
    struct item *it = &items[item_count++];
    it->id = next_id++;
    snprintf(it->kind, sizeof(it->kind), "%s", text ? "text" : (photo ? "photo" : "voice"));
    snprintf(it->user, sizeof(it->user), "%s", req->user);
    snprintf(it->content_type, sizeof(it->content_type), "%s", req->content_type);
    it->body = req->body;
    it->body_len = req->body_len;
    req->body = NULL;
    char response[32];
    int n = snprintf(response, sizeof(response), "id %d\n", it->id);
    reply(conn_io, req->stream_id, "201", "text/plain", (uint8_t *) response, (size_t) n);
}

static void recv_cb(EV_P_ ev_io *w, int revents) {
    (void) w;
    (void) revents;
    struct conn_io *tmp, *conn_io = NULL;

    static uint8_t buf[65535];
    static uint8_t out[MAX_DATAGRAM_SIZE];

    while (1) {
        struct sockaddr_storage peer_addr;
        socklen_t peer_addr_len = sizeof(peer_addr);
        memset(&peer_addr, 0, peer_addr_len);

        ssize_t read = recvfrom(conns->sock, buf, sizeof(buf), 0,
                                (struct sockaddr *) &peer_addr,
                                &peer_addr_len);

        if (read < 0) {
            if ((errno == EWOULDBLOCK) || (errno == EAGAIN)) {
                break;
            }

            perror("failed to read");
            return;
        }

        uint8_t type;
        uint32_t version;

        uint8_t scid[QUICHE_MAX_CONN_ID_LEN];
        size_t scid_len = sizeof(scid);

        uint8_t dcid[QUICHE_MAX_CONN_ID_LEN];
        size_t dcid_len = sizeof(dcid);

        uint8_t odcid[QUICHE_MAX_CONN_ID_LEN];
        size_t odcid_len = sizeof(odcid);

        uint8_t token[MAX_TOKEN_LEN];
        size_t token_len = sizeof(token);

        int rc = quiche_header_info(buf, read, LOCAL_CONN_ID_LEN, &version,
                                    &type, scid, &scid_len, dcid, &dcid_len,
                                    token, &token_len);
        if (rc < 0) {
            fprintf(stderr, "failed to parse header: %d\n", rc);
            continue;
        }

        HASH_FIND(hh, conns->h, dcid, dcid_len, conn_io);

        if (conn_io == NULL) {
            if (!quiche_version_is_supported(version)) {

                ssize_t written = quiche_negotiate_version(scid, scid_len,
                                                           dcid, dcid_len,
                                                           out, sizeof(out));

                if (written < 0) {
                    fprintf(stderr, "failed to create vneg packet: %zd\n",
                            written);
                    continue;
                }

                ssize_t sent = sendto(conns->sock, out, written, 0,
                                      (struct sockaddr *) &peer_addr,
                                      peer_addr_len);
                if (sent != written) {
                    perror("failed to send");
                    continue;
                }

                continue;
            }

            if (token_len == 0) {

                mint_token(dcid, dcid_len, &peer_addr, peer_addr_len,
                           token, &token_len);

                uint8_t new_cid[LOCAL_CONN_ID_LEN];

                if (gen_cid(new_cid, LOCAL_CONN_ID_LEN) == NULL) {
                    continue;
                }

                ssize_t written = quiche_retry(scid, scid_len,
                                               dcid, dcid_len,
                                               new_cid, LOCAL_CONN_ID_LEN,
                                               token, token_len,
                                               version, out, sizeof(out));

                if (written < 0) {
                    fprintf(stderr, "failed to create retry packet: %zd\n",
                            written);
                    continue;
                }

                ssize_t sent = sendto(conns->sock, out, written, 0,
                                      (struct sockaddr *) &peer_addr,
                                      peer_addr_len);
                if (sent != written) {
                    perror("failed to send");
                    continue;
                }

                continue;
            }


            if (!validate_token(token, token_len, &peer_addr, peer_addr_len,
                               odcid, &odcid_len)) {
                fprintf(stderr, "invalid address validation token\n");
                continue;
            }

            conn_io = create_conn(dcid, dcid_len, odcid, odcid_len,
                                  conns->local_addr, conns->local_addr_len,
                                  &peer_addr, peer_addr_len);

            if (conn_io == NULL) {
                continue;
            }
        }

        quiche_recv_info recv_info = {
            (struct sockaddr *)&peer_addr,
            peer_addr_len,

            conns->local_addr,
            conns->local_addr_len,
        };

        ssize_t done = quiche_conn_recv(conn_io->conn, buf, read, &recv_info);

        if (done < 0) {
            fprintf(stderr, "failed to process packet: %zd\n", done);
            continue;
        }


        if (quiche_conn_is_established(conn_io->conn)) {
            quiche_h3_event *ev;

            if (conn_io->http3 == NULL) {
                conn_io->http3 = quiche_h3_conn_new_with_transport(conn_io->conn,
                                                                   http3_config);
                if (conn_io->http3 == NULL) {
                    fprintf(stderr, "failed to create HTTP/3 connection\n");
                    continue;
                }
            }

            while (1) {
                int64_t s = quiche_h3_conn_poll(conn_io->http3,
                                                conn_io->conn,
                                                &ev);

                if (s < 0) {
                    break;
                }

                switch (quiche_h3_event_type(ev)) {
                    case QUICHE_H3_EVENT_HEADERS: {
                        if (find_request(conn_io, s) != NULL) break;
                        struct request *req = calloc(1, sizeof(*req));
                        if (req == NULL) break;
                        req->stream_id = s;
                        req->next = conn_io->requests;
                        conn_io->requests = req;
                        quiche_h3_event_for_each_header(ev, for_each_header, req);
                        break;
                    }

                    case QUICHE_H3_EVENT_DATA: {
                        struct request *req = find_request(conn_io, s);
                        if (req == NULL) break;
                        uint8_t chunk[4096];
                        ssize_t n;
                        while ((n = quiche_h3_recv_body(conn_io->http3, conn_io->conn,
                                                         s, chunk, sizeof(chunk))) > 0) {
                            if (req->too_large) continue;
                            if (req->body_len + (size_t) n > MAX_BODY) {
                                req->too_large = true;
                                free(req->body);
                                req->body = NULL;
                                req->body_len = 0;
                                continue;
                            }
                            uint8_t *next = realloc(req->body, req->body_len + (size_t) n);
                            if (next == NULL) {
                                req->too_large = true;
                                free(req->body);
                                req->body = NULL;
                                req->body_len = 0;
                                continue;
                            }
                            req->body = next;
                            memcpy(req->body + req->body_len, chunk, (size_t) n);
                            req->body_len += (size_t) n;
                        }
                        break;
                    }

                    case QUICHE_H3_EVENT_FINISHED: {
                        struct request *req = find_request(conn_io, s);
                        if (req != NULL) {
                            handle_request(conn_io, req);
                            remove_request(conn_io, s);
                        }
                        break;
                    }

                    case QUICHE_H3_EVENT_RESET:
                        remove_request(conn_io, s);
                        break;

                    case QUICHE_H3_EVENT_PRIORITY_UPDATE:
                        break;

                    case QUICHE_H3_EVENT_GOAWAY: {
                        break;
                    }
                }

                quiche_h3_event_free(ev);
            }
            send_pending_responses(conn_io);
        }
    }

    HASH_ITER(hh, conns->h, conn_io, tmp) {
        flush_egress(loop, conn_io);

        if (quiche_conn_is_closed(conn_io->conn)) {
            quiche_stats stats;
            quiche_path_stats path_stats;

            quiche_conn_stats(conn_io->conn, &stats);
            quiche_conn_path_stats(conn_io->conn, 0, &path_stats);

            fprintf(stderr, "connection closed, recv=%zu sent=%zu lost=%zu rtt=%" PRIu64 "ns cwnd=%zu\n",
                    stats.recv, stats.sent, stats.lost, path_stats.rtt, path_stats.cwnd);

            HASH_DELETE(hh, conns->h, conn_io);

            ev_timer_stop(loop, &conn_io->timer);

            while (conn_io->requests != NULL)
                remove_request(conn_io, conn_io->requests->stream_id);
            while (conn_io->responses != NULL) {
                struct response *r = conn_io->responses;
                conn_io->responses = r->next;
                free(r->body);
                free(r);
            }
            quiche_h3_conn_free(conn_io->http3);
            quiche_conn_free(conn_io->conn);
            free(conn_io);
        }
    }
}

static void timeout_cb(EV_P_ ev_timer *w, int revents) {
    (void) revents;
    struct conn_io *conn_io = w->data;
    quiche_conn_on_timeout(conn_io->conn);
    if (conn_io->http3 != NULL) send_pending_responses(conn_io);


    flush_egress(loop, conn_io);

    if (quiche_conn_is_closed(conn_io->conn)) {
        quiche_stats stats;
        quiche_path_stats path_stats;

        quiche_conn_stats(conn_io->conn, &stats);
        quiche_conn_path_stats(conn_io->conn, 0, &path_stats);

        fprintf(stderr, "connection closed, recv=%zu sent=%zu lost=%zu rtt=%" PRIu64 "ns cwnd=%zu\n",
                stats.recv, stats.sent, stats.lost, path_stats.rtt, path_stats.cwnd);

        HASH_DELETE(hh, conns->h, conn_io);

        ev_timer_stop(loop, &conn_io->timer);
        while (conn_io->requests != NULL)
            remove_request(conn_io, conn_io->requests->stream_id);
        while (conn_io->responses != NULL) {
            struct response *r = conn_io->responses;
            conn_io->responses = r->next;
            free(r->body);
            free(r);
        }
        quiche_h3_conn_free(conn_io->http3);
        quiche_conn_free(conn_io->conn);
        free(conn_io);

        return;
    }
}

int main(int argc, char *argv[]) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <bind-address> <udp-port>\n", argv[0]);
        return 2;
    }
    const char *host = argv[1];
    const char *port = argv[2];

    const struct addrinfo hints = {
        .ai_family = PF_UNSPEC,
        .ai_socktype = SOCK_DGRAM,
        .ai_protocol = IPPROTO_UDP
    };

    struct addrinfo *local;
    if (getaddrinfo(host, port, &hints, &local) != 0) {
        perror("failed to resolve host");
        return -1;
    }

    int sock = socket(local->ai_family, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("failed to create socket");
        return -1;
    }

    if (fcntl(sock, F_SETFL, O_NONBLOCK) != 0) {
        perror("failed to make socket non-blocking");
        return -1;
    }

    if (bind(sock, local->ai_addr, local->ai_addrlen) < 0) {
        perror("failed to connect socket");
        return -1;
    }

    config = quiche_config_new(QUICHE_PROTOCOL_VERSION);
    if (config == NULL) {
        fprintf(stderr, "failed to create config\n");
        return -1;
    }

    const char *cert_file = getenv("H3_CERT_FILE");
    const char *key_file = getenv("H3_KEY_FILE");
    if (quiche_config_load_cert_chain_from_pem_file(config,
            cert_file != NULL ? cert_file : "./cert.crt") != 0 ||
        quiche_config_load_priv_key_from_pem_file(config,
            key_file != NULL ? key_file : "./cert.key") != 0) {
        fprintf(stderr, "run 'make cert' before starting the server\n");
        return 1;
    }

    quiche_config_set_application_protos(config,
        (uint8_t *) QUICHE_H3_APPLICATION_PROTOCOL,
        sizeof(QUICHE_H3_APPLICATION_PROTOCOL) - 1);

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
    quiche_config_set_cc_algorithm(config, QUICHE_CC_RENO);

    http3_config = quiche_h3_config_new();
    if (http3_config == NULL) {
        fprintf(stderr, "failed to create HTTP/3 config\n");
        return -1;
    }

    struct connections c;
    c.sock = sock;
    c.h = NULL;
    c.local_addr = local->ai_addr;
    c.local_addr_len = local->ai_addrlen;

    conns = &c;

    ev_io watcher;

    struct ev_loop *loop = ev_default_loop(0);

    ev_io_init(&watcher, recv_cb, sock, EV_READ);
    ev_io_start(loop, &watcher);
    watcher.data = &c;

    ev_loop(loop, 0);

    freeaddrinfo(local);

    quiche_h3_config_free(http3_config);

    quiche_config_free(config);

    return 0;
}
