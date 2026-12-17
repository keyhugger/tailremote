/*
 * tailremote-pve: agentless VM streaming for Proxmox VE (phase 1, "tier 0").
 *
 * Reuses the TailRemote Linux host (HTTP API, WebRTC sessions, encoders, web viewer) and swaps
 * its Wayland capture/input for VM framebuffers read from QEMU's VNC server on the node.
 * Each running VM appears as a selectable "display" in the existing web viewer.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "host/tr_host.h"
#include "tr_json.h"
#include "tr_encoder.h"
#include "vm.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>

#ifndef TAILREMOTE_VERSION
#define TAILREMOTE_VERSION "0.0.0"
#endif

#define DEFAULT_PORT 7444

static volatile sig_atomic_t g_stop = 0;
static tr_host_t *g_host;

/* A guest copied text: tell every viewer of that VM (inline up to 200 KiB, else let it fetch). */
static void on_guest_clipboard(const char *display_id, const char *text, void *userdata) {
    (void)userdata;
    tr_host_t *host = g_host;
    if (!host) return;
    size_t len = strlen(text);
    tr_jb_t jb;
    tr_jb_init(&jb, len + 64);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "type", "clipboard-text");
    if (len <= 200u * 1024u) tr_jb_kv_str(&jb, "text", text);
    else tr_jb_kv_bool(&jb, "fetch", true);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    if (json) tr_host_send_display_message(host, display_id, json, jlen);
    free(json);
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool dir_has_index(const char *dir) {
    char p[4096];
    int n = snprintf(p, sizeof(p), "%s/index.html", dir);
    if (n <= 0 || (size_t)n >= sizeof(p)) return false;
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static const char *default_web_dir(void) {
    static const char *const candidates[] = {
        "web", "../web", "../../web",
        "/usr/share/tailremote-pve/web", "/usr/share/tailremote/web",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        if (dir_has_index(candidates[i])) return candidates[i];
    }
    return "web";
}

static void print_help(void) {
    printf(
        "tailremote-pve %s - stream any Proxmox / QEMU VM to a browser (agentless)\n\n"
        "Usage:\n"
        "  tailremote-pve [serve] [options]   Start the streaming server (LAN, token auth)\n"
        "  tailremote-pve list [options]      List VMs that can be streamed\n"
        "  tailremote-pve snapshot <vm-id> <out.ppm> [options]\n"
        "                                     Grab one frame (connectivity check)\n"
        "  tailremote-pve --version | --help\n\n"
        "Options:\n"
        "  --port <N>          HTTP/signaling port on 0.0.0.0 (default %d)\n"
        "  --token <TOKEN>     Fixed access token (default: random per start)\n"
        "  --listen <ADDR|IF>  Serve only on this IPv4 address or interface (e.g. vmbr0):\n"
        "                      HTTP, WebRTC media and the advertised address (default: all)\n"
        "  --web-dir <DIR>     Web viewer assets (default: auto-detect)\n"
        "  --no-proxmox        Do not auto-discover Proxmox VMs\n"
        "  --run-dir <DIR>     Proxmox runtime dir (default /var/run/qemu-server)\n"
        "  --conf-dir <DIR>    Proxmox VM config dir (default /etc/pve/qemu-server)\n"
        "  --vm <SPEC>         Add a VM explicitly (repeatable), e.g.\n"
        "                        id=win11,name=Windows 11,qmp=/run/vm/win11.qmp\n"
        "                        id=lab,vnc=unix:/run/vm/lab.vnc\n"
        "                        id=old,vnc=10.0.0.5:5901,password=secret\n"
        "                      dbus=auto|on|off selects QEMU's D-Bus display (default auto:\n"
        "                      used when the VM runs with -display dbus,p2p=yes, else VNC)\n\n"
        "Media is WebRTC (UDP). Allow tcp/<port> and UDP from viewers to this node.\n",
        TAILREMOTE_VERSION, DEFAULT_PORT);
}

typedef struct {
    uint16_t port;
    const char *token;
    const char *listen;
    const char *web_dir;
    tr_vm_options_t vm;
} pve_opts_t;

/* Parses shared options; returns index of first unparsed positional arg or -1 on error. */
static int parse_opts(int argc, char **argv, int start, pve_opts_t *o, const char **pos, int max_pos, int *npos) {
    *npos = 0;
    for (int i = start; i < argc; ++i) {
        const char *a = argv[i];
        bool has_val = i + 1 < argc;
        if (strcmp(a, "--port") == 0 && has_val) {
            long p = strtol(argv[++i], NULL, 10);
            if (p <= 0 || p > 65535) {
                fprintf(stderr, "Invalid --port value\n");
                return -1;
            }
            o->port = (uint16_t)p;
        } else if (strcmp(a, "--listen") == 0 && has_val) {
            o->listen = argv[++i];
        } else if (strcmp(a, "--token") == 0 && has_val) {
            o->token = argv[++i];
        } else if (strcmp(a, "--web-dir") == 0 && has_val) {
            o->web_dir = argv[++i];
        } else if (strcmp(a, "--no-proxmox") == 0) {
            o->vm.proxmox_scan = false;
        } else if (strcmp(a, "--run-dir") == 0 && has_val) {
            o->vm.run_dir = argv[++i];
        } else if (strcmp(a, "--conf-dir") == 0 && has_val) {
            o->vm.conf_dir = argv[++i];
        } else if (strcmp(a, "--vm") == 0 && has_val) {
            char err[256];
            if (tr_vm_add_spec(argv[++i], err, sizeof(err)) != 0) {
                fprintf(stderr, "%s\n", err);
                return -1;
            }
        } else if (a[0] == '-' && a[1] == '-') {
            fprintf(stderr, "Unknown or incomplete option: %s\n", a);
            return -1;
        } else if (*npos < max_pos) {
            pos[(*npos)++] = a;
        } else {
            fprintf(stderr, "Unexpected argument: %s\n", a);
            return -1;
        }
    }
    return 0;
}

static int cmd_list(void) {
    tr_vm_info_t vms[64];
    int n = tr_vm_list(vms, 64);
    if (n == 0) {
        printf("No VMs found. On Proxmox run as root; elsewhere pass --vm.\n");
        return 1;
    }
    printf("%-14s %-11s %-6s %s\n", "ID", "SIZE", "VIA", "NAME");
    for (int i = 0; i < n; ++i) {
        char size[32];
        if (vms[i].no_display) snprintf(size, sizeof(size), "no display");
        else if (vms[i].size_known) snprintf(size, sizeof(size), "%ux%u", vms[i].width, vms[i].height);
        else snprintf(size, sizeof(size), "unreachable");
        char note[80] = "";
        if (vms[i].no_display) snprintf(note, sizeof(note), "  [%s]", vms[i].note);
        printf("%-14s %-11s %-6s %s%s\n", vms[i].id, size,
               vms[i].transport[0] && !vms[i].no_display ? vms[i].transport : "-", vms[i].name, note);
    }
    return 0;
}

static int cmd_snapshot(const char *id, const char *out_path) {
    char display_id[80];
    if (strncmp(id, TR_VM_ID_PREFIX, strlen(TR_VM_ID_PREFIX)) == 0) snprintf(display_id, sizeof(display_id), "%s", id);
    else snprintf(display_id, sizeof(display_id), TR_VM_ID_PREFIX "%s", id);
    char err[256], transport[160];
    uint8_t *buf = NULL;
    size_t cap = 0;
    uint32_t w = 0, h = 0;
    if (tr_vm_snapshot(display_id, &buf, &cap, &w, &h, transport, sizeof(transport), err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: %s\n", display_id, err);
        free(buf);
        return 1;
    }
    int rc = 1;
    FILE *f = fopen(out_path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        for (size_t i = 0; i < (size_t)w * h; ++i) {
            uint8_t px[3] = { buf[i * 4 + 2], buf[i * 4 + 1], buf[i * 4] };
            fwrite(px, 1, 3, f);
        }
        rc = fclose(f) == 0 ? 0 : 1;
        printf("%s: %ux%u via %s -> %s\n", display_id, w, h, transport, out_path);
    } else {
        perror(out_path);
    }
    free(buf);
    return rc;
}

/*
 * --listen: an IPv4 address (must be local, or 0.0.0.0) or an interface name, resolved to the
 * interface's first IPv4 address. Refuses anything that would silently serve somewhere else.
 */
static int resolve_listen(const char *spec, char *out, size_t cap) {
    if (!spec || !spec[0]) {
        out[0] = '\0';
        return 0;
    }
    struct in_addr want;
    bool is_ip = inet_pton(AF_INET, spec, &want) == 1;
    if (!is_ip && strchr(spec, ':')) {
        fprintf(stderr, "--listen %s: IPv6 is not supported yet; use an IPv4 address or interface\n", spec);
        return -1;
    }
    if (is_ip && want.s_addr == htonl(INADDR_ANY)) {
        out[0] = '\0'; /* all interfaces */
        return 0;
    }
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0) {
        perror("getifaddrs");
        return -1;
    }
    bool found = false, iface_exists = false;
    for (struct ifaddrs *i = ifs; i && !found; i = i->ifa_next) {
        if (!is_ip && strcmp(i->ifa_name, spec) == 0) iface_exists = true;
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        const struct in_addr *a = &((const struct sockaddr_in *)i->ifa_addr)->sin_addr;
        if (is_ip ? a->s_addr == want.s_addr : strcmp(i->ifa_name, spec) == 0) {
            inet_ntop(AF_INET, a, out, (socklen_t)cap);
            found = true;
        }
    }
    freeifaddrs(ifs);
    if (!found) {
        if (is_ip) fprintf(stderr, "--listen %s: not an address of this host\n", spec);
        else if (iface_exists) fprintf(stderr, "--listen %s: interface has no IPv4 address\n", spec);
        else fprintf(stderr, "--listen %s: no such interface or IPv4 address\n", spec);
        return -1;
    }
    return 0;
}

static int cmd_serve(const pve_opts_t *o) {
    char listen_ip[INET_ADDRSTRLEN] = "";
    if (resolve_listen(o->listen, listen_ip, sizeof(listen_ip)) != 0) return 2;
    tr_host_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = o->port;
    cfg.web_dir = o->web_dir;
    cfg.direct_mode = true; /* LAN listener with token auth; no Tailscale */
    cfg.direct_token = o->token;
    cfg.bind_addr = listen_ip[0] ? listen_ip : NULL;
    cfg.no_serve = true;

    tr_encoder_probe_t probe;
    tr_encoder_probe(&probe);

    tr_host_t *host = tr_host_create(&cfg);
    if (!host) {
        fprintf(stderr, "Failed to create host\n");
        return 1;
    }
    g_host = host;
    tr_vm_set_clipboard_listener(on_guest_clipboard, NULL);
    if (tr_host_start(host) != 0) {
        fprintf(stderr, "Failed to start HTTP server on %s:%u\n", listen_ip[0] ? listen_ip : "0.0.0.0",
                (unsigned)cfg.port);
        tr_vm_set_clipboard_listener(NULL, NULL);
        g_host = NULL;
        tr_host_destroy(host);
        return 1;
    }

    tr_vm_info_t vms[64];
    int n = tr_vm_list(vms, 64);
    printf("tailremote-pve %s running\n", TAILREMOTE_VERSION);
    printf("  Viewer URL: %s\n", tr_host_url(host));
    printf("  Listening:  %s, port %u (HTTP + WebRTC media)\n", listen_ip[0] ? listen_ip : "all interfaces",
           (unsigned)cfg.port);
    if (o->listen && listen_ip[0] && strcmp(o->listen, listen_ip) != 0) {
        printf("              (%s resolved to %s at start; restart if its address changes)\n", o->listen, listen_ip);
    }
    printf("  Token:      %s\n", tr_host_direct_token(host));
    printf("  Encoder:    %s (H.264 %s, HEVC %s)\n", probe.backend, probe.h264 ? "yes" : "no",
           probe.hevc ? "yes" : "no");
    printf("  Web assets: %s\n", cfg.web_dir);
    int streamable = 0, headless = 0;
    for (int i = 0; i < n; ++i) vms[i].no_display ? headless++ : streamable++;
    printf("  VMs:        %d streamable", streamable);
    if (headless) printf(", %d without a graphical display (not listed in the viewer)", headless);
    printf("\n");
    for (int i = 0; i < n; ++i) {
        if (vms[i].no_display) continue;
        printf("    %-12s %ux%u  %-4s  %s\n", vms[i].id, vms[i].width, vms[i].height,
               vms[i].transport[0] ? vms[i].transport : "-", vms[i].name);
    }
    if (strcmp(probe.backend, "none") == 0) {
        printf("  WARNING: no video encoder available (install libx264 or a VA-API/NVENC driver)\n");
    }
    printf("Press Ctrl+C to stop.\n");
    fflush(stdout);

    struct timespec ts = { .tv_sec = 0, .tv_nsec = 200000000L };
    while (!g_stop) nanosleep(&ts, NULL);

    printf("\nShutting down...\n");
    tr_vm_set_clipboard_listener(NULL, NULL);
    g_host = NULL;
    tr_host_destroy(host);
    tr_vm_shutdown();
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    setvbuf(stderr, NULL, _IOLBF, 0);

    const char *cmd = "serve";
    int first = 1;
    if (argc > 1 && argv[1][0] != '-') {
        cmd = argv[1];
        first = 2;
    }
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0 || strcmp(cmd, "help") == 0)) {
        print_help();
        return 0;
    }
    if (argc > 1 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
        printf("tailremote-pve %s\n", TAILREMOTE_VERSION);
        return 0;
    }

    pve_opts_t o;
    memset(&o, 0, sizeof(o));
    o.port = DEFAULT_PORT;
    o.web_dir = default_web_dir();
    o.vm.proxmox_scan = true;
    tr_vm_init(NULL); /* defaults first so --vm specs can register */
    const char *pos[2] = { NULL, NULL };
    int npos = 0;
    if (parse_opts(argc, argv, first, &o, pos, 2, &npos) != 0) return 2;
    tr_vm_init(&o.vm);

    if (strcmp(cmd, "serve") == 0) return cmd_serve(&o);
    if (strcmp(cmd, "list") == 0) return cmd_list();
    if (strcmp(cmd, "snapshot") == 0) {
        if (npos != 2) {
            fprintf(stderr, "usage: tailremote-pve snapshot <vm-id> <out.ppm>\n");
            return 2;
        }
        return cmd_snapshot(pos[0], pos[1]);
    }
    fprintf(stderr, "Unknown command '%s' (try --help)\n", cmd);
    return 2;
}
