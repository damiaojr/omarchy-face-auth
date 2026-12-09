#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <security/pam_ext.h>
#include <security/pam_modules.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ---------- Minimal mock libpam shim for unit testing pam_omarchy_face.c ---------- */

struct pam_handle {
    const char *user;
    struct pam_conv conv;
    bool has_conv;
    int info_count;
    char last_info[128];
};

static int mock_conv_fn(int num_msg,
                        const struct pam_message **msg,
                        struct pam_response **resp,
                        void *appdata_ptr) {
    struct pam_handle *h = (struct pam_handle *)appdata_ptr;
    for (int i = 0; i < num_msg; ++i) {
        if (msg[i] && msg[i]->msg_style == PAM_TEXT_INFO && msg[i]->msg) {
            h->info_count++;
            snprintf(h->last_info, sizeof(h->last_info), "%s", msg[i]->msg);
        }
    }
    if (resp) {
        struct pam_response *r = (struct pam_response *)calloc((size_t)(num_msg > 0 ? num_msg : 1),
                                                               sizeof(struct pam_response));
        if (r && num_msg > 0) {
            r[0].resp = strdup("ack");
            r[0].resp_retcode = 0;
        }
        *resp = r;
    }
    return PAM_SUCCESS;
}

int pam_get_user(pam_handle_t *pamh, const char **user, const char *prompt) {
    (void)prompt;
    *user = pamh->user;
    return PAM_SUCCESS;
}

int pam_get_item(const pam_handle_t *pamh, int item_type, const void **item) {
    if (item_type == PAM_CONV && pamh->has_conv) {
        *item = &pamh->conv;
        return PAM_SUCCESS;
    }
    *item = NULL;
    return PAM_BAD_ITEM;
}

void pam_syslog(const pam_handle_t *pamh, int priority, const char *fmt, ...) {
    (void)pamh;
    (void)priority;
    (void)fmt;
}

/* ---------- Mock AF_UNIX server ---------- */

typedef struct {
    int listen_fd;
    const char *reply;
    size_t reply_len;  /* if > 0, send exact reply_len bytes (supports raw NUL tests) */
    bool hang_forever;
    bool send_oversized;
    volatile int stop;
    int connections_seen;
    char last_request[256];
} mock_server_t;

static void *mock_server_thread(void *arg) {
    mock_server_t *srv = (mock_server_t *)arg;
    while (!srv->stop) {
        struct pollfd pfd = { srv->listen_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;

        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        srv->connections_seen++;

        /* Read incoming request line. */
        size_t pos = 0;
        memset(srv->last_request, 0, sizeof(srv->last_request));
        while (pos + 1 < sizeof(srv->last_request)) {
            struct pollfd rp = { cfd, POLLIN, 0 };
            if (poll(&rp, 1, 500) <= 0) break;
            char ch = 0;
            ssize_t n = recv(cfd, &ch, 1, 0);
            if (n <= 0) break;
            if (ch == '\n') break;
            srv->last_request[pos++] = ch;
        }
        srv->last_request[pos] = '\0';

        if (srv->hang_forever) {
            /* Keep socket open until server stops or client disconnects. */
            while (!srv->stop) {
                struct pollfd hp = { cfd, POLLIN, 0 };
                int hr = poll(&hp, 1, 50);
                if (hr > 0) {
                    char tmp = 0;
                    if (recv(cfd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT) == 0) break;
                }
            }
            close(cfd);
            continue;
        }

        if (srv->send_oversized) {
            size_t big_len = 17000;
            char *big = (char *)malloc(big_len + 64);
            if (big) {
                size_t off = (size_t)snprintf(big, 64, "{\"matched\":true,\"status\":\"matched\",\"pad\":\"");
                memset(big + off, 'A', big_len - off);
                big[big_len] = '"';
                big[big_len + 1] = '}';
                big[big_len + 2] = '\n';
                (void)send(cfd, big, big_len + 3, MSG_NOSIGNAL);
                free(big);
            }
            close(cfd);
            continue;
        }

        if (srv->reply) {
            size_t len = srv->reply_len > 0 ? srv->reply_len : strlen(srv->reply);
            (void)send(cfd, srv->reply, len, MSG_NOSIGNAL);
        }
        close(cfd);
    }
    return NULL;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static int g_failures = 0;

#define CHECK_EQ(a, b)                                                               \
    do {                                                                             \
        int _va = (a);                                                               \
        int _vb = (b);                                                               \
        if (_va != _vb) {                                                            \
            fprintf(stderr, "[FAIL] %s:%d CHECK_EQ(%s, %s): got %d vs %d\n",         \
                    __FILE__, __LINE__, #a, #b, _va, _vb);                           \
            g_failures++;                                                            \
        }                                                                            \
    } while (0)

#define CHECK_TRUE(cond)                                                             \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "[FAIL] %s:%d CHECK_TRUE(%s)\n",                         \
                    __FILE__, __LINE__, #cond);                                      \
            g_failures++;                                                            \
        }                                                                            \
    } while (0)

static int start_mock_server(const char *sock_path, mock_server_t *srv, pthread_t *th) {
    unlink(sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 8) != 0) {
        close(fd);
        unlink(sock_path);
        return -1;
    }
    srv->listen_fd = fd;
    srv->stop = 0;
    srv->connections_seen = 0;
    if (pthread_create(th, NULL, mock_server_thread, srv) != 0) {
        close(fd);
        unlink(sock_path);
        return -1;
    }
    return 0;
}

static void stop_mock_server(const char *sock_path, mock_server_t *srv, pthread_t th) {
    srv->stop = 1;
    pthread_join(th, NULL);
    close(srv->listen_fd);
    unlink(sock_path);
}

int main(void) {
    /* 0. Verify compiled build/pam_omarchy_face.so loads cleanly with RTLD_NOW. */
    {
        void *dl = dlopen(OMARCHY_PAM_MODULE_PATH, RTLD_NOW);
        if (!dl) {
            fprintf(stderr, "[FAIL] dlopen(%s): %s\n", OMARCHY_PAM_MODULE_PATH, dlerror());
            g_failures++;
        } else {
            CHECK_TRUE(dlsym(dl, "pam_sm_authenticate") != NULL);
            CHECK_TRUE(dlsym(dl, "pam_sm_setcred") != NULL);
            CHECK_TRUE(dlsym(dl, "pam_sm_acct_mgmt") != NULL);
            dlclose(dl);
        }
    }

    /* Setup local test socket path inside build directory. */
    (void)mkdir("test_tmp", 0700);
    char sock_path[96];
    snprintf(sock_path, sizeof(sock_path), "test_tmp/pam_%d.sock", (int)getpid());
    char sock_arg[112];
    snprintf(sock_arg, sizeof(sock_arg), "socket=%s", sock_path);

    struct pam_handle pamh;
    memset(&pamh, 0, sizeof(pamh));
    pamh.user = "alice";
    pamh.has_conv = true;
    pamh.conv.conv = mock_conv_fn;
    pamh.conv.appdata_ptr = &pamh;

    CHECK_EQ(pam_sm_setcred(&pamh, 0, 0, NULL), PAM_IGNORE);
    CHECK_EQ(pam_sm_acct_mgmt(&pamh, 0, 0, NULL), PAM_IGNORE);

    mock_server_t srv;
    memset(&srv, 0, sizeof(srv));
    pthread_t th;
    CHECK_EQ(start_mock_server(sock_path, &srv, &th), 0);

    /* 1. Matched -> PAM_SUCCESS + PAM_TEXT_INFO emitted (and skipped with quiet). */
    {
        srv.reply = "{\"ok\":true,\"matched\":true,\"status\":\"matched\",\"score\":0.78}\n";
        const char *argv1[] = { sock_arg, "debug" };
        pamh.info_count = 0;
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv1), PAM_SUCCESS);
        CHECK_EQ(pamh.info_count, 1);
        CHECK_TRUE(strcmp(pamh.last_info, "Scanning face...") == 0);
        CHECK_TRUE(strcmp(srv.last_request, "{\"cmd\":\"VERIFY\",\"user\":\"alice\"}") == 0);

        const char *argv_quiet[] = { sock_arg, "quiet" };
        pamh.info_count = 0;
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv_quiet), PAM_SUCCESS);
        CHECK_EQ(pamh.info_count, 0);
    }

    /* 2. Explicit rejections -> PAM_AUTH_ERR. */
    {
        const char *reject_replies[] = {
            "{\"ok\":false,\"matched\":false,\"status\":\"rejected\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"timeout\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"no_face\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"antispoof_low_active_ir_ratio\"}\n",
        };
        const char *argv[] = { sock_arg, "quiet" };
        for (size_t i = 0; i < sizeof(reject_replies) / sizeof(reject_replies[0]); ++i) {
            srv.reply = reject_replies[i];
            CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_AUTH_ERR);
        }
    }

    /* 3. Unavailable / disabled / lid_closed / no_templates / camera_busy / cooldown -> PAM_IGNORE. */
    {
        const char *ignore_replies[] = {
            "{\"ok\":false,\"matched\":false,\"status\":\"disabled\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"lid_closed\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"no_templates\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"camera_busy\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"strobe_unavailable\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"cooldown\"}\n",
            "{\"ok\":false,\"matched\":false,\"status\":\"cancelled\"}\n",
        };
        const char *argv[] = { sock_arg, "quiet" };
        for (size_t i = 0; i < sizeof(ignore_replies) / sizeof(ignore_replies[0]); ++i) {
            srv.reply = ignore_replies[i];
            CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);
        }
    }

    /* 4. Unreachable socket -> PAM_IGNORE in < 300 ms. */
    {
        const char *argv[] = { "socket=test_tmp/nonexistent_omarchy_face.sock", "quiet" };
        int64_t t0 = now_ms();
        int rc = pam_sm_authenticate(&pamh, 0, 2, argv);
        int64_t dt = now_ms() - t0;
        CHECK_EQ(rc, PAM_IGNORE);
        CHECK_TRUE(dt < 300);
    }

    /* 5. Hung server with timeout=500 -> PAM_IGNORE within <= 900 ms. */
    {
        srv.hang_forever = true;
        const char *argv[] = { sock_arg, "timeout=500", "quiet" };
        int64_t t0 = now_ms();
        int rc = pam_sm_authenticate(&pamh, 0, 3, argv);
        int64_t dt = now_ms() - t0;
        srv.hang_forever = false;
        CHECK_EQ(rc, PAM_IGNORE);
        CHECK_TRUE(dt >= 400 && dt <= 900);
    }

    /* 6. Crafted/spoofed, malformed, and oversized JSON -> NEVER PAM_SUCCESS. */
    {
        const char *argv[] = { sock_arg, "quiet" };

        /* Spoofed string value containing escaped "matched":true */
        srv.reply = "{\"ok\":false,\"matched\":false,\"error\":\"\\\"matched\\\":true,\\\"status\\\":\\\"matched\\\"\",\"status\":\"rejected\"}\n";
        int rc1 = pam_sm_authenticate(&pamh, 0, 2, argv);
        CHECK_TRUE(rc1 != PAM_SUCCESS);
        CHECK_EQ(rc1, PAM_AUTH_ERR);

        /* Nested object containing matched:true */
        srv.reply = "{\"nested\":{\"matched\":true,\"status\":\"matched\"},\"matched\":false,\"status\":\"rejected\"}\n";
        int rc2 = pam_sm_authenticate(&pamh, 0, 2, argv);
        CHECK_TRUE(rc2 != PAM_SUCCESS);
        CHECK_EQ(rc2, PAM_AUTH_ERR);

        /* Missing status="matched" even with matched:true */
        srv.reply = "{\"matched\":true,\"status\":\"disabled\"}\n";
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);

        /* Truncated / malformed JSON */
        srv.reply = "{\"matched\":true,\"status\":\"matched\"\n";
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);

        /* Trailing garbage */
        srv.reply = "{\"matched\":true,\"status\":\"matched\"} trailing\n";
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);

        /* Oversized (> 16 KiB) response */
        srv.send_oversized = true;
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);
        srv.send_oversized = false;

        /* Duplicate "matched" key -> rejected by parser (PAM_IGNORE, never PAM_SUCCESS) */
        srv.reply = "{\"matched\":false,\"matched\":true,\"status\":\"matched\"}\n";
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);

        /* Duplicate "status" key -> rejected by parser (PAM_IGNORE, never PAM_SUCCESS) */
        srv.reply = "{\"matched\":true,\"status\":\"rejected\",\"status\":\"matched\"}\n";
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);

        /* Deep nesting (> 32 levels) -> rejected by parser (PAM_IGNORE, never PAM_SUCCESS) */
        char deep_reply[256];
        size_t dp = (size_t)snprintf(deep_reply, sizeof(deep_reply), "{\"matched\":true,\"status\":\"matched\",\"x\":");
        for (int k = 0; k < 40; ++k) deep_reply[dp++] = '[';
        for (int k = 0; k < 40; ++k) deep_reply[dp++] = ']';
        deep_reply[dp++] = '}';
        deep_reply[dp++] = '\n';
        deep_reply[dp] = '\0';
        srv.reply = deep_reply;
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);

        /* Raw embedded NUL byte in reply -> rejected (PAM_IGNORE, never PAM_SUCCESS) */
        static const char nul_reply[] = "{\"matched\":true,\0\"status\":\"matched\"}\n";
        srv.reply = nul_reply;
        srv.reply_len = sizeof(nul_reply) - 1;
        CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);
        srv.reply_len = 0;
    }

    /* 7. Invalid usernames -> PAM_IGNORE without ever connecting. */
    {
        const char *bad_users[] = { "../root", "anansi;id", "", "BadUser", NULL };
        const char *argv[] = { sock_arg, "quiet" };
        int before = srv.connections_seen;
        for (size_t i = 0; i < sizeof(bad_users) / sizeof(bad_users[0]); ++i) {
            pamh.user = bad_users[i];
            CHECK_EQ(pam_sm_authenticate(&pamh, 0, 2, argv), PAM_IGNORE);
        }
        CHECK_EQ(srv.connections_seen, before);
    }

    stop_mock_server(sock_path, &srv, th);
    return g_failures == 0 ? 0 : 1;
}
