#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define PAM_SM_AUTH
#define PAM_SM_ACCOUNT
#include <security/pam_ext.h>
#include <security/pam_modules.h>

#define OMARCHY_DEFAULT_SOCKET "/run/omarchy-face/faced.sock"
#define OMARCHY_DEFAULT_TIMEOUT_MS 4500
#define OMARCHY_MIN_TIMEOUT_MS 500
#define OMARCHY_MAX_TIMEOUT_MS 15000
#define OMARCHY_CONNECT_TIMEOUT_MS 250
#define OMARCHY_MAX_RESP_BYTES 16384
#define OMARCHY_MAX_JSON_DEPTH 32

typedef struct {
    char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int timeout_ms;
    bool debug;
    bool quiet;
} module_config_t;

static bool is_valid_username(const char *user) {
    if (!user || user[0] == '\0') {
        return false;
    }
    unsigned char c0 = (unsigned char)user[0];
    if (!((c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
        return false;
    }
    size_t len = 1;
    for (; user[len] != '\0'; ++len) {
        if (len >= 32) {
            return false;
        }
        unsigned char c = (unsigned char)user[len];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') ||
                  c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static void parse_argv(int argc, const char **argv, module_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s", OMARCHY_DEFAULT_SOCKET);
    cfg->timeout_ms = OMARCHY_DEFAULT_TIMEOUT_MS;
    cfg->debug = false;
    cfg->quiet = false;

    for (int i = 0; i < argc; ++i) {
        if (!argv[i]) {
            continue;
        }
        if (strcmp(argv[i], "debug") == 0) {
            cfg->debug = true;
        } else if (strcmp(argv[i], "quiet") == 0) {
            cfg->quiet = true;
        } else if (strncmp(argv[i], "socket=", 7) == 0) {
            const char *val = argv[i] + 7;
            size_t len = strlen(val);
            if (len > 0 && len < sizeof(cfg->socket_path)) {
                memcpy(cfg->socket_path, val, len + 1);
            }
        } else if (strncmp(argv[i], "timeout=", 8) == 0) {
            const char *val = argv[i] + 8;
            if (*val != '\0') {
                char *end = NULL;
                errno = 0;
                long parsed = strtol(val, &end, 10);
                if (errno == 0 && end && *end == '\0') {
                    if (parsed < OMARCHY_MIN_TIMEOUT_MS) {
                        parsed = OMARCHY_MIN_TIMEOUT_MS;
                    } else if (parsed > OMARCHY_MAX_TIMEOUT_MS) {
                        parsed = OMARCHY_MAX_TIMEOUT_MS;
                    }
                    cfg->timeout_ms = (int)parsed;
                }
            }
        }
    }
}

static void emit_info_message(pam_handle_t *pamh, const char *text) {
    const void *conv_item = NULL;
    if (pam_get_item(pamh, PAM_CONV, &conv_item) != PAM_SUCCESS || !conv_item) {
        return;
    }
    const struct pam_conv *conv = (const struct pam_conv *)conv_item;
    if (!conv->conv) {
        return;
    }
    struct pam_message msg;
    msg.msg_style = PAM_TEXT_INFO;
    msg.msg = text;
    const struct pam_message *msgs[1] = { &msg };
    struct pam_response *resp = NULL;
    (void)conv->conv(1, msgs, &resp, conv->appdata_ptr);
    if (resp) {
        if (resp[0].resp) {
            free(resp[0].resp);
        }
        free(resp);
    }
}

/* ---------- Minimal strict RFC 8259 JSON parser (top-level matched & status) ---------- */

typedef struct {
    const char *buf;
    size_t len;
    size_t pos;
} json_cursor_t;

typedef struct {
    bool has_matched;
    bool matched;
    bool has_status;
    char status[64];
} verify_reply_t;

static void json_skip_ws(json_cursor_t *c) {
    while (c->pos < c->len) {
        char ch = c->buf[c->pos];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->pos++;
        } else {
            break;
        }
    }
}

static bool is_hex_digit(char ch) {
    return (ch >= '0' && ch <= '9') ||
           (ch >= 'a' && ch <= 'f') ||
           (ch >= 'A' && ch <= 'F');
}

/* Parses a JSON string literal. If out != NULL, writes decoded bytes up to out_cap-1.
 * If out_overflow != NULL, sets *out_overflow = true when decoded string didn't fit. */
static bool json_parse_string(json_cursor_t *c, char *out, size_t out_cap, bool *out_overflow) {
    if (c->pos >= c->len || c->buf[c->pos] != '"') {
        return false;
    }
    c->pos++;
    size_t out_len = 0;
    if (out_overflow) {
        *out_overflow = false;
    }

    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->buf[c->pos++];
        if (ch == '"') {
            if (out && out_cap > 0) {
                out[out_len] = '\0';
            }
            return true;
        }
        if (ch < 0x20u) {
            return false;
        }
        char decoded = (char)ch;
        if (ch == '\\') {
            if (c->pos >= c->len) {
                return false;
            }
            char esc = c->buf[c->pos++];
            switch (esc) {
                case '"':  decoded = '"'; break;
                case '\\': decoded = '\\'; break;
                case '/':  decoded = '/'; break;
                case 'b':  decoded = '\b'; break;
                case 'f':  decoded = '\f'; break;
                case 'n':  decoded = '\n'; break;
                case 'r':  decoded = '\r'; break;
                case 't':  decoded = '\t'; break;
                case 'u':
                    if (c->pos + 4 > c->len) {
                        return false;
                    }
                    for (int k = 0; k < 4; ++k) {
                        if (!is_hex_digit(c->buf[c->pos + (size_t)k])) {
                            return false;
                        }
                    }
                    c->pos += 4;
                    decoded = '?';
                    break;
                default:
                    return false;
            }
        }
        if (out && out_cap > 0) {
            if (out_len + 1 < out_cap) {
                out[out_len++] = decoded;
            } else if (out_overflow) {
                *out_overflow = true;
            }
        }
    }
    return false;
}

static bool json_skip_literal(json_cursor_t *c, const char *lit) {
    size_t n = strlen(lit);
    if (c->pos + n > c->len || memcmp(c->buf + c->pos, lit, n) != 0) {
        return false;
    }
    c->pos += n;
    return true;
}

static bool json_skip_number(json_cursor_t *c) {
    if (c->pos < c->len && c->buf[c->pos] == '-') {
        c->pos++;
    }
    if (c->pos >= c->len) {
        return false;
    }
    if (c->buf[c->pos] == '0') {
        c->pos++;
    } else if (c->buf[c->pos] >= '1' && c->buf[c->pos] <= '9') {
        while (c->pos < c->len && c->buf[c->pos] >= '0' && c->buf[c->pos] <= '9') {
            c->pos++;
        }
    } else {
        return false;
    }
    if (c->pos < c->len && c->buf[c->pos] == '.') {
        c->pos++;
        if (c->pos >= c->len || c->buf[c->pos] < '0' || c->buf[c->pos] > '9') {
            return false;
        }
        while (c->pos < c->len && c->buf[c->pos] >= '0' && c->buf[c->pos] <= '9') {
            c->pos++;
        }
    }
    if (c->pos < c->len && (c->buf[c->pos] == 'e' || c->buf[c->pos] == 'E')) {
        c->pos++;
        if (c->pos < c->len && (c->buf[c->pos] == '+' || c->buf[c->pos] == '-')) {
            c->pos++;
        }
        if (c->pos >= c->len || c->buf[c->pos] < '0' || c->buf[c->pos] > '9') {
            return false;
        }
        while (c->pos < c->len && c->buf[c->pos] >= '0' && c->buf[c->pos] <= '9') {
            c->pos++;
        }
    }
    return true;
}

static bool json_skip_value(json_cursor_t *c, int depth);

static bool json_skip_array(json_cursor_t *c, int depth) {
    if (depth > OMARCHY_MAX_JSON_DEPTH || c->pos >= c->len || c->buf[c->pos] != '[') {
        return false;
    }
    c->pos++;
    json_skip_ws(c);
    if (c->pos < c->len && c->buf[c->pos] == ']') {
        c->pos++;
        return true;
    }
    for (;;) {
        if (!json_skip_value(c, depth + 1)) {
            return false;
        }
        json_skip_ws(c);
        if (c->pos >= c->len) {
            return false;
        }
        if (c->buf[c->pos] == ']') {
            c->pos++;
            return true;
        }
        if (c->buf[c->pos] != ',') {
            return false;
        }
        c->pos++;
    }
}

static bool json_skip_object(json_cursor_t *c, int depth) {
    if (depth > OMARCHY_MAX_JSON_DEPTH || c->pos >= c->len || c->buf[c->pos] != '{') {
        return false;
    }
    c->pos++;
    json_skip_ws(c);
    if (c->pos < c->len && c->buf[c->pos] == '}') {
        c->pos++;
        return true;
    }
    for (;;) {
        json_skip_ws(c);
        if (!json_parse_string(c, NULL, 0, NULL)) {
            return false;
        }
        json_skip_ws(c);
        if (c->pos >= c->len || c->buf[c->pos] != ':') {
            return false;
        }
        c->pos++;
        if (!json_skip_value(c, depth + 1)) {
            return false;
        }
        json_skip_ws(c);
        if (c->pos >= c->len) {
            return false;
        }
        if (c->buf[c->pos] == '}') {
            c->pos++;
            return true;
        }
        if (c->buf[c->pos] != ',') {
            return false;
        }
        c->pos++;
    }
}

static bool json_skip_value(json_cursor_t *c, int depth) {
    if (depth > OMARCHY_MAX_JSON_DEPTH) {
        return false;
    }
    json_skip_ws(c);
    if (c->pos >= c->len) {
        return false;
    }
    char ch = c->buf[c->pos];
    if (ch == '"') return json_parse_string(c, NULL, 0, NULL);
    if (ch == '{') return json_skip_object(c, depth + 1);
    if (ch == '[') return json_skip_array(c, depth + 1);
    if (ch == 't') return json_skip_literal(c, "true");
    if (ch == 'f') return json_skip_literal(c, "false");
    if (ch == 'n') return json_skip_literal(c, "null");
    if (ch == '-' || (ch >= '0' && ch <= '9')) return json_skip_number(c);
    return false;
}

static bool parse_verify_reply(const char *buf, size_t len, verify_reply_t *out) {
    memset(out, 0, sizeof(*out));
    json_cursor_t c = { buf, len, 0 };
    json_skip_ws(&c);
    if (c.pos >= c.len || c.buf[c.pos] != '{') {
        return false;
    }
    c.pos++;
    json_skip_ws(&c);
    if (c.pos < c.len && c.buf[c.pos] == '}') {
        c.pos++;
        json_skip_ws(&c);
        return c.pos == c.len;
    }

    bool seen_matched = false;
    bool seen_status = false;

    for (;;) {
        json_skip_ws(&c);
        char key[32];
        bool key_overflow = false;
        if (!json_parse_string(&c, key, sizeof(key), &key_overflow)) {
            return false;
        }
        json_skip_ws(&c);
        if (c.pos >= c.len || c.buf[c.pos] != ':') {
            return false;
        }
        c.pos++;
        json_skip_ws(&c);

        if (!key_overflow && strcmp(key, "matched") == 0) {
            if (seen_matched) {
                return false;
            }
            seen_matched = true;
            if (c.pos < c.len && c.buf[c.pos] == 't' && json_skip_literal(&c, "true")) {
                out->has_matched = true;
                out->matched = true;
            } else if (c.pos < c.len && c.buf[c.pos] == 'f' && json_skip_literal(&c, "false")) {
                out->has_matched = true;
                out->matched = false;
            } else {
                /* Non-boolean "matched" value: skip safely without setting matched. */
                if (!json_skip_value(&c, 1)) {
                    return false;
                }
                out->has_matched = false;
                out->matched = false;
            }
        } else if (!key_overflow && strcmp(key, "status") == 0) {
            if (seen_status) {
                return false;
            }
            seen_status = true;
            if (c.pos < c.len && c.buf[c.pos] == '"') {
                bool st_overflow = false;
                if (!json_parse_string(&c, out->status, sizeof(out->status), &st_overflow)) {
                    return false;
                }
                out->has_status = !st_overflow;
            } else {
                if (!json_skip_value(&c, 1)) {
                    return false;
                }
                out->has_status = false;
            }
        } else {
            if (!json_skip_value(&c, 1)) {
                return false;
            }
        }

        json_skip_ws(&c);
        if (c.pos >= c.len) {
            return false;
        }
        if (c.buf[c.pos] == '}') {
            c.pos++;
            break;
        }
        if (c.buf[c.pos] != ',') {
            return false;
        }
        c.pos++;
    }

    json_skip_ws(&c);
    return c.pos == c.len;
}

/* ---------- Non-blocking AF_UNIX client ---------- */

static int connect_nonblocking(const char *socket_path, int timeout_ms) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(socket_path);
    if (path_len == 0 || path_len >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, socket_path, path_len + 1);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) {
        return fd;
    }
    if (errno != EINPROGRESS && errno != EAGAIN) {
        close(fd);
        return -1;
    }

    int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            close(fd);
            return -1;
        }
        struct pollfd pfd = { fd, POLLOUT, 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (pr == 0) {
            close(fd);
            return -1;
        }
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
            close(fd);
            return -1;
        }
        return fd;
    }
}

static bool send_all_deadline(int fd, const char *data, size_t len, int64_t deadline_ms) {
    size_t sent = 0;
    while (sent < len) {
        int64_t rem = deadline_ms - monotonic_ms();
        if (rem <= 0) {
            return false;
        }
        struct pollfd pfd = { fd, POLLOUT, 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) {
            return false;
        }
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool recv_line_deadline(int fd, char *buf, size_t max_bytes, size_t *out_len, int64_t deadline_ms) {
    size_t used = 0;
    for (;;) {
        int64_t rem = deadline_ms - monotonic_ms();
        if (rem <= 0) {
            return false;
        }
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) {
            return false;
        }

        char ch = 0;
        ssize_t n = recv(fd, &ch, 1, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) {
            if (used > 0) {
                buf[used] = '\0';
                *out_len = used;
                return true;
            }
            return false;
        }
        if (ch == '\0') {
            return false;
        }
        if (ch == '\n') {
            if (used > 0 && buf[used - 1] == '\r') {
                used--;
            }
            buf[used] = '\0';
            *out_len = used;
            return true;
        }
        if (used >= max_bytes) {
            return false;
        }
        buf[used++] = ch;
    }
}

/* ---------- PAM entry points ---------- */

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    module_config_t cfg;
    parse_argv(argc, argv, &cfg);

    const char *user = NULL;
    if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !is_valid_username(user)) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: invalid or missing username, ignoring");
        }
        return PAM_IGNORE;
    }

    int fd = connect_nonblocking(cfg.socket_path, OMARCHY_CONNECT_TIMEOUT_MS);
    if (fd < 0) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: daemon unreachable at %s, ignoring",
                       cfg.socket_path);
        }
        return PAM_IGNORE;
    }

    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred_len != sizeof(cred) ||
        cred.uid == (uid_t)-1) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: failed to verify daemon SO_PEERCRED, ignoring");
        }
        close(fd);
        return PAM_IGNORE;
    }
    bool is_default_sock = (strcmp(cfg.socket_path, OMARCHY_DEFAULT_SOCKET) == 0);
    bool peer_trusted = is_default_sock ? (cred.uid == 0)
                                        : (cred.uid == 0 || cred.uid == geteuid());
    if (!peer_trusted) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_WARNING, "pam_omarchy_face: untrusted daemon uid %u at %s, ignoring",
                       (unsigned int)cred.uid, cfg.socket_path);
        }
        close(fd);
        return PAM_IGNORE;
    }

    if (!cfg.quiet && (flags & PAM_SILENT) == 0) {
        emit_info_message(pamh, "Scanning face...");
    }

    char req[128];
    int req_len = snprintf(req, sizeof(req), "{\"cmd\":\"VERIFY\",\"user\":\"%s\"}\n", user);
    if (req_len <= 0 || (size_t)req_len >= sizeof(req)) {
        close(fd);
        return PAM_IGNORE;
    }

    int64_t deadline = monotonic_ms() + cfg.timeout_ms;
    /* Keep socket open (do NOT call shutdown(SHUT_WR)) while waiting for daemon response. */
    if (!send_all_deadline(fd, req, (size_t)req_len, deadline)) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: failed sending request, ignoring");
        }
        close(fd);
        return PAM_IGNORE;
    }

    char *resp_buf = (char *)malloc(OMARCHY_MAX_RESP_BYTES + 1);
    if (!resp_buf) {
        close(fd);
        return PAM_IGNORE;
    }

    size_t resp_len = 0;
    bool got_reply = recv_line_deadline(fd, resp_buf, OMARCHY_MAX_RESP_BYTES, &resp_len, deadline);
    close(fd);

    if (!got_reply) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: daemon reply timeout/overflow/eof, ignoring");
        }
        free(resp_buf);
        return PAM_IGNORE;
    }

    verify_reply_t reply;
    bool parsed = parse_verify_reply(resp_buf, resp_len, &reply);
    free(resp_buf);

    if (!parsed) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: malformed JSON reply, ignoring");
        }
        return PAM_IGNORE;
    }

    if (reply.has_matched && reply.matched &&
        reply.has_status && strcmp(reply.status, "matched") == 0) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: matched user %s", user);
        }
        return PAM_SUCCESS;
    }

    if (reply.has_status &&
        (strcmp(reply.status, "rejected") == 0 ||
         strcmp(reply.status, "timeout") == 0 ||
         strcmp(reply.status, "no_face") == 0 ||
         strncmp(reply.status, "antispoof_", 10) == 0)) {
        if (cfg.debug) {
            pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: auth failed (%s) for user %s",
                       reply.status, user);
        }
        return PAM_AUTH_ERR;
    }

    if (cfg.debug) {
        pam_syslog(pamh, LOG_DEBUG, "pam_omarchy_face: unavailable/ignored (%s) for user %s",
                   reply.has_status ? reply.status : "unknown", user);
    }
    return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    (void)pamh;
    (void)flags;
    (void)argc;
    (void)argv;
    return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_acct_mgmt(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    (void)pamh;
    (void)flags;
    (void)argc;
    (void)argv;
    return PAM_IGNORE;
}
