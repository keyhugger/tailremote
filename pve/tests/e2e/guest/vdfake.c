/*
 * Test-guest helper: a minimal SPICE vdagent (text clipboard only), speaking the same protocol as
 * spice-vdagent / the Windows guest tools to QEMU's qemu-vdagent chardev over the
 * com.redhat.spice.0 virtio-serial port.
 *
 *   vdfake copy <text> <seconds>   guest "copies" text, answers requests for <seconds>
 *   vdfake paste <seconds>         waits for the host to offer text, prints "vdfake-paste:<text>"
 *
 * Built statically on the host against spice-protocol's vd_agent.h.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spice/vd_agent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_fd = -1;
static uint32_t g_serial; /* highest grab serial seen (QEMU discards lower guest grabs) */

static int open_port(void) {
    DIR *d = opendir("/sys/class/virtio-ports");
    if (!d) return -1;
    struct dirent *e;
    int fd = -1;
    while ((e = readdir(d)) && fd < 0) {
        char path[512], name[128] = {0};
        snprintf(path, sizeof(path), "/sys/class/virtio-ports/%s/name", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(name, sizeof(name), f) && strncmp(name, "com.redhat.spice.0", 18) == 0) {
            snprintf(path, sizeof(path), "/dev/%s", e->d_name);
            fd = open(path, O_RDWR | O_CLOEXEC);
        }
        fclose(f);
    }
    closedir(d);
    return fd;
}

static void send_msg(uint32_t type, const void *payload, uint32_t len) {
    uint8_t buf[65536];
    VDIChunkHeader ch = { .port = VDP_CLIENT_PORT, .size = (uint32_t)sizeof(VDAgentMessage) + len };
    VDAgentMessage m = { .protocol = VD_AGENT_PROTOCOL, .type = type, .opaque = 0, .size = len };
    if (sizeof(ch) + sizeof(m) + len > sizeof(buf)) return;
    memcpy(buf, &ch, sizeof(ch));
    memcpy(buf + sizeof(ch), &m, sizeof(m));
    memcpy(buf + sizeof(ch) + sizeof(m), payload, len);
    if (write(g_fd, buf, sizeof(ch) + sizeof(m) + len) < 0) perror("write");
}

static void announce(uint32_t request) {
    uint32_t caps[2] = { request, 0 };
    caps[1] = (1u << VD_AGENT_CAP_CLIPBOARD_BY_DEMAND) | (1u << VD_AGENT_CAP_CLIPBOARD_SELECTION) |
              (1u << VD_AGENT_CAP_CLIPBOARD_GRAB_SERIAL);
    send_msg(VD_AGENT_ANNOUNCE_CAPABILITIES, caps, sizeof(caps));
}

/* Read one message; returns its type (payload in buf/len), -1 on timeout or error. */
static int recv_msg(uint8_t *buf, uint32_t cap, uint32_t *len, int timeout_ms) {
    struct pollfd p = { .fd = g_fd, .events = POLLIN };
    if (poll(&p, 1, timeout_ms) <= 0) return -1;
    VDIChunkHeader ch;
    VDAgentMessage m;
    if (read(g_fd, &ch, sizeof(ch)) != (ssize_t)sizeof(ch)) return -1;
    if (read(g_fd, &m, sizeof(m)) != (ssize_t)sizeof(m)) return -1;
    if (m.size > cap) return -1;
    uint32_t got = 0;
    while (got < m.size) {
        ssize_t r = read(g_fd, buf + got, m.size - got);
        if (r <= 0) return -1;
        got += (uint32_t)r;
    }
    *len = m.size;
    if (m.type == VD_AGENT_ANNOUNCE_CAPABILITIES && m.size >= 4 && *(uint32_t *)buf) announce(0);
    return (int)m.type;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: vdfake copy <text> <s> | vdfake paste <s>\n");
        return 2;
    }
    g_fd = open_port();
    if (g_fd < 0) {
        fprintf(stderr, "vdfake: no com.redhat.spice.0 port\n");
        return 1;
    }
    announce(1);
    static uint8_t buf[60000];
    uint32_t len;
    if (strcmp(argv[1], "copy") == 0 && argc >= 4) {
        const char *text = argv[2];
        double until = now() + atof(argv[3]);
        /* selection(1)+pad(3), serial, type list */
        uint32_t grab[3] = { VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD, ++g_serial, VD_AGENT_CLIPBOARD_UTF8_TEXT };
        usleep(200000); /* let QEMU process our capabilities first */
        send_msg(VD_AGENT_CLIPBOARD_GRAB, grab, sizeof(grab));
        while (now() < until) {
            int t = recv_msg(buf, sizeof(buf), &len, 200);
            if (t == VD_AGENT_CLIPBOARD_REQUEST) {
                uint8_t reply[60000];
                uint32_t hdr[2] = { VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD, VD_AGENT_CLIPBOARD_UTF8_TEXT };
                size_t n = strlen(text);
                memcpy(reply, hdr, sizeof(hdr));
                memcpy(reply + sizeof(hdr), text, n);
                send_msg(VD_AGENT_CLIPBOARD, reply, (uint32_t)(sizeof(hdr) + n));
                printf("vdfake-copy-served\n");
                fflush(stdout);
            }
        }
        return 0;
    }
    if (strcmp(argv[1], "paste") == 0) {
        double until = now() + atof(argv[2]);
        while (now() < until) {
            int t = recv_msg(buf, sizeof(buf), &len, 200);
            if (t == VD_AGENT_CLIPBOARD_GRAB && len >= 12) {
                uint32_t serial;
                memcpy(&serial, buf + 4, 4);
                if (serial > g_serial) g_serial = serial;
                uint32_t req[2] = { VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD, VD_AGENT_CLIPBOARD_UTF8_TEXT };
                send_msg(VD_AGENT_CLIPBOARD_REQUEST, req, sizeof(req));
            } else if (t == VD_AGENT_CLIPBOARD && len >= 8) {
                printf("vdfake-paste:%.*s\n", (int)(len - 8), (const char *)buf + 8);
                return 0;
            }
        }
        printf("vdfake-paste-timeout\n");
        return 1;
    }
    return 2;
}
