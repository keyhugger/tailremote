#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "qmp.h"

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int fd;
    char buf[8192];
    size_t len;
    int64_t deadline_ms;
} qmp_conn_t;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Read one '\n'-terminated JSON line into out (NUL-terminated). */
static int read_line(qmp_conn_t *c, char *out, size_t cap) {
    for (;;) {
        char *nl = memchr(c->buf, '\n', c->len);
        if (nl) {
            size_t n = (size_t)(nl - c->buf) + 1;
            size_t copy = n - 1 < cap - 1 ? n - 1 : cap - 1;
            memcpy(out, c->buf, copy);
            out[copy] = '\0';
            memmove(c->buf, c->buf + n, c->len - n);
            c->len -= n;
            return 0;
        }
        if (c->len == sizeof(c->buf)) return -1; /* line too long */
        int64_t left = c->deadline_ms - now_ms();
        if (left <= 0) return -2;
        struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)left);
        if (pr == 0) return -2;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t r = recv(c->fd, c->buf + c->len, sizeof(c->buf) - c->len, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        c->len += (size_t)r;
    }
}

/* Wait for the command reply, skipping asynchronous {"event": ...} lines.
 * Returns 0 on success, -1 on transport failure, -3 on a QMP error reply. */
static int read_reply_line(qmp_conn_t *c, char *err, size_t err_cap, const char *what, char *out, size_t out_cap) {
    char line[8192];
    for (;;) {
        int rc = read_line(c, line, sizeof(line));
        if (rc != 0) {
            snprintf(err, err_cap, "QMP %s: %s", what, rc == -2 ? "timeout" : "connection closed");
            return -1;
        }
        if (strstr(line, "\"event\"") && !strstr(line, "\"return\"")) continue;
        if (strstr(line, "\"return\"")) {
            if (out && out_cap) snprintf(out, out_cap, "%s", line);
            return 0;
        }
        if (strstr(line, "\"error\"")) {
            const char *d = strstr(line, "\"desc\"");
            snprintf(err, err_cap, "QMP %s failed: %.200s", what, d ? d : line);
            return -3;
        }
    }
}

static int read_reply(qmp_conn_t *c, char *err, size_t err_cap, const char *what) {
    return read_reply_line(c, err, err_cap, what, NULL, 0);
}

/* QEMU accepts `add_client protocol=vnc` even when the VM has no VNC server, and then
 * silently drops the socket. Ask first, so display-less VMs fail fast and recognisably. */
static bool vnc_enabled(const char *reply) {
    return !(strstr(reply, "\"enabled\": false") || strstr(reply, "\"enabled\":false"));
}

static int send_str(int fd, const char *s, int pass_fd) {
    size_t len = strlen(s);
    struct iovec iov = { .iov_base = (void *)s, .iov_len = len };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int))];
    if (pass_fd >= 0) {
        memset(cbuf, 0, sizeof(cbuf));
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
    }
    ssize_t r;
    do {
        r = sendmsg(fd, &msg, MSG_NOSIGNAL);
    } while (r < 0 && errno == EINTR);
    if (r < 0 || (size_t)r != len) return -1;
    return 0;
}

int tr_qmp_vnc_add_client(const char *qmp_path, int timeout_ms, char *err, size_t err_cap) {
    return tr_qmp_add_client(qmp_path, "vnc", timeout_ms, err, err_cap, NULL);
}

int tr_qmp_add_client(const char *qmp_path, const char *protocol, int timeout_ms, char *err, size_t err_cap,
                      bool *no_such_display) {
    char dummy[8];
    if (no_such_display) *no_such_display = false;
    if (!err) {
        err = dummy;
        err_cap = sizeof(dummy);
    }
    err[0] = '\0';
    if (!qmp_path || !qmp_path[0]) {
        snprintf(err, err_cap, "no QMP socket path");
        return -1;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(qmp_path) >= sizeof(sa.sun_path)) {
        snprintf(err, err_cap, "QMP path too long");
        return -1;
    }
    strcpy(sa.sun_path, qmp_path);

    qmp_conn_t c;
    memset(&c, 0, sizeof(c));
    c.deadline_ms = now_ms() + (timeout_ms > 0 ? timeout_ms : 3000);
    c.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (c.fd < 0) {
        snprintf(err, err_cap, "socket: %s", strerror(errno));
        return -1;
    }
    if (connect(c.fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        snprintf(err, err_cap, "connect %s: %s", qmp_path, strerror(errno));
        close(c.fd);
        return -1;
    }

    int sv[2] = { -1, -1 };
    char line[8192];
    /* Greeting: {"QMP": {...}} */
    if (read_line(&c, line, sizeof(line)) != 0 || !strstr(line, "\"QMP\"")) {
        snprintf(err, err_cap, "QMP greeting missing (socket busy?)");
        goto fail;
    }
    if (send_str(c.fd, "{\"execute\":\"qmp_capabilities\"}\n", -1) != 0 ||
        read_reply(&c, err, err_cap, "qmp_capabilities") != 0) {
        goto fail;
    }
    if (strcmp(protocol, "vnc") == 0) {
        char reply[8192];
        if (send_str(c.fd, "{\"execute\":\"query-vnc\"}\n", -1) != 0 ||
            read_reply_line(&c, err, err_cap, "query-vnc", reply, sizeof(reply)) != 0) {
            goto fail;
        }
        if (!vnc_enabled(reply)) {
            snprintf(err, err_cap, "VM has no VNC display");
            if (no_such_display) *no_such_display = true;
            goto fail;
        }
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        snprintf(err, err_cap, "socketpair: %s", strerror(errno));
        goto fail;
    }
    if (send_str(c.fd, "{\"execute\":\"getfd\",\"arguments\":{\"fdname\":\"tailremote-pve\"}}\n", sv[1]) != 0 ||
        read_reply(&c, err, err_cap, "getfd") != 0) {
        goto fail;
    }
    char cmd[256];
    const bool auth_proto = strcmp(protocol, "vnc") == 0 || strcmp(protocol, "spice") == 0;
    snprintf(cmd, sizeof(cmd),
             "{\"execute\":\"add_client\",\"arguments\":{\"protocol\":\"%s\","
             "\"fdname\":\"tailremote-pve\"%s}}\n", protocol, auth_proto ? ",\"skipauth\":true" : "");
    if (send_str(c.fd, cmd, -1) != 0) goto fail;
    int arc = read_reply(&c, err, err_cap, "add_client");
    if (arc != 0) {
        /* QEMU answers e.g. "protocol '@dbus-display' is invalid" when that display is absent. */
        if (arc == -3 && no_such_display) *no_such_display = true;
        goto fail;
    }
    close(sv[1]);
    close(c.fd);
    return sv[0];

fail:
    if (sv[0] >= 0) close(sv[0]);
    if (sv[1] >= 0) close(sv[1]);
    close(c.fd);
    return -1;
}
