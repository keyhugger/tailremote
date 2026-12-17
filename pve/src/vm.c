#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "vm.h"
#include "qdbus.h"
#include "qmp.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define VM_MAX 256
#define VM_CONNECT_TIMEOUT_MS 3000
#define VM_PROBE_TIMEOUT_MS 1500
#define VM_SIZE_TTL_MS 30000
/* After QEMU says a VM has no D-Bus display, use VNC without asking again for this long
 * (a VM restarted with -display dbus is picked up afterwards). */
#define VM_DBUS_RECHECK_MS 60000

typedef enum { VM_DBUS_AUTO = 0, VM_DBUS_ON, VM_DBUS_OFF } vm_dbus_mode_t;

/* A live picture/input source: QEMU D-Bus display (tier 1) or VNC (tier 0). */
typedef struct {
    tr_rfb_t *rfb;
    tr_qdbus_t *qd;
} vm_src_t;

typedef struct vm_entry {
    char key[48];
    char display_id[64];
    char name[128];
    char qmp[256];
    char vnc[256];
    char password[64];
    vm_dbus_mode_t dbus_mode;
    int64_t dbus_absent_ms; /* last time QEMU reported no D-Bus display (0 = never) */
    char transport[8];      /* "dbus" / "vnc" of the last successful connection */
    char no_display[48];    /* config says there is no graphical console, e.g. "vga: serial0" */
    int64_t no_display_ms;  /* last time QEMU reported neither VNC nor D-Bus display (0 = never) */
    bool from_scan;
    bool present;
    uint32_t w;
    uint32_t h;
    bool size_known;
    int64_t size_ms;
    struct tr_vm_conn *conn;
} vm_entry_t;

#define VM_MAX_AUDIO_SUBS 8

struct tr_vm_conn {
    vm_entry_t *vm;
    pthread_mutex_t audio_mu; /* guards subs; callbacks run while holding it */
    struct {
        tr_vm_pcm_cb cb;
        void *ud;
    } subs[VM_MAX_AUDIO_SUBS];
    int refs;                 /* guarded by g_mu */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    vm_src_t src;             /* guarded by mu */
    uint64_t seq;             /* guarded by mu */
    bool stop;                /* guarded by mu */
    pthread_t supervisor;
};

typedef struct {
    char key[48];
    char qmp[256];
    char vnc[256];
    char password[64];
    vm_dbus_mode_t dbus_mode;
    bool skip_dbus;
} vm_endpoint_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_vm_clipboard_listener g_clip_listener;
static void *g_clip_listener_ud;
static vm_entry_t *g_vms[VM_MAX];
static int g_count;
static tr_vm_options_t g_opts;
static char g_run_dir[256] = "/var/run/qemu-server";
static char g_conf_dir[256] = "/etc/pve/qemu-server";

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int tr_vm_init(const tr_vm_options_t *opts) {
    if (opts) g_opts = *opts;
    if (g_opts.run_dir && g_opts.run_dir[0]) snprintf(g_run_dir, sizeof(g_run_dir), "%s", g_opts.run_dir);
    if (g_opts.conf_dir && g_opts.conf_dir[0]) snprintf(g_conf_dir, sizeof(g_conf_dir), "%s", g_opts.conf_dir);
    g_opts.run_dir = g_run_dir;
    g_opts.conf_dir = g_conf_dir;
    return 0;
}

static vm_entry_t *find_key_locked(const char *key) {
    for (int i = 0; i < g_count; ++i) {
        if (strcmp(g_vms[i]->key, key) == 0) return g_vms[i];
    }
    return NULL;
}

static vm_entry_t *find_display_locked(const char *display_id) {
    for (int i = 0; i < g_count; ++i) {
        if (g_vms[i]->present && strcmp(g_vms[i]->display_id, display_id) == 0) return g_vms[i];
    }
    return NULL;
}

static vm_entry_t *new_entry_locked(const char *key) {
    if (g_count >= VM_MAX) return NULL;
    vm_entry_t *e = (vm_entry_t *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    snprintf(e->key, sizeof(e->key), "%s", key);
    snprintf(e->display_id, sizeof(e->display_id), TR_VM_ID_PREFIX "%s", key);
    g_vms[g_count++] = e;
    return e;
}

static bool valid_key(const char *k) {
    if (!k || !k[0] || strlen(k) >= 48) return false;
    for (const char *p = k; *p; ++p) {
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' && *p != '.') return false;
    }
    return true;
}

int tr_vm_add_spec(const char *spec, char *err, size_t err_cap) {
    char buf[1024];
    char id[64] = {0}, name[128] = {0}, qmp[256] = {0}, vnc[256] = {0}, pw[64] = {0};
    vm_dbus_mode_t dbus_mode = VM_DBUS_AUTO;
    if (!spec || strlen(spec) >= sizeof(buf)) {
        snprintf(err, err_cap, "invalid --vm spec");
        return -1;
    }
    snprintf(buf, sizeof(buf), "%s", spec);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) {
            snprintf(err, err_cap, "--vm: expected key=value, got '%s'", tok);
            return -1;
        }
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        if (strcmp(k, "id") == 0) snprintf(id, sizeof(id), "%s", v);
        else if (strcmp(k, "name") == 0) snprintf(name, sizeof(name), "%s", v);
        else if (strcmp(k, "qmp") == 0) snprintf(qmp, sizeof(qmp), "%s", v);
        else if (strcmp(k, "vnc") == 0) snprintf(vnc, sizeof(vnc), "%s", v);
        else if (strcmp(k, "password") == 0) snprintf(pw, sizeof(pw), "%s", v);
        else if (strcmp(k, "dbus") == 0) {
            if (strcmp(v, "auto") == 0) dbus_mode = VM_DBUS_AUTO;
            else if (strcmp(v, "on") == 0) dbus_mode = VM_DBUS_ON;
            else if (strcmp(v, "off") == 0) dbus_mode = VM_DBUS_OFF;
            else {
                snprintf(err, err_cap, "--vm: dbus= must be auto, on or off");
                return -1;
            }
        } else {
            snprintf(err, err_cap, "--vm: unknown key '%s'", k);
            return -1;
        }
    }
    if (!valid_key(id)) {
        snprintf(err, err_cap, "--vm: id= is required ([A-Za-z0-9._-], <48 chars)");
        return -1;
    }
    if (!qmp[0] && !vnc[0]) {
        snprintf(err, err_cap, "--vm %s: needs qmp= or vnc=", id);
        return -1;
    }
    if (dbus_mode == VM_DBUS_ON && !qmp[0]) {
        snprintf(err, err_cap, "--vm %s: dbus=on needs qmp= (the D-Bus display is attached via QMP)", id);
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    vm_entry_t *e = find_key_locked(id);
    if (!e) e = new_entry_locked(id);
    if (!e) {
        pthread_mutex_unlock(&g_mu);
        snprintf(err, err_cap, "too many VMs");
        return -1;
    }
    snprintf(e->name, sizeof(e->name), "%s", name[0] ? name : id);
    snprintf(e->qmp, sizeof(e->qmp), "%s", qmp);
    snprintf(e->vnc, sizeof(e->vnc), "%s", vnc);
    snprintf(e->password, sizeof(e->password), "%s", pw);
    e->dbus_mode = dbus_mode;
    e->from_scan = false;
    e->present = true;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

/* ---------- Proxmox discovery ---------- */

static bool pid_file_alive(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    long pid = 0;
    int n = fscanf(f, "%ld", &pid);
    fclose(f);
    if (n != 1 || pid <= 0) return false;
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}

/* Display type from a Proxmox `vga:` value: "serial0", "std,memory=32" or "type=none,...". */
static void pve_vga_type(const char *value, char *out, size_t cap) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", value);
    out[0] = '\0';
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (strncmp(tok, "type=", 5) == 0) {
            snprintf(out, cap, "%s", tok + 5);
            return;
        }
        if (!strchr(tok, '=') && !out[0]) snprintf(out, cap, "%s", tok);
    }
}

/* VMs with `vga: none` or `vga: serialN` have no graphical console (QEMU gets no VNC server):
 * nothing to stream. Proxmox offers their serial terminal (xterm.js) instead. */
static bool pve_vga_is_headless(const char *type) {
    if (strcmp(type, "none") == 0) return true;
    if (strncmp(type, "serial", 6) == 0 && type[6] >= '0' && type[6] <= '9') return true;
    return false;
}

static void read_pve_conf(const char *vmid, char *name, size_t name_cap, char *vga, size_t vga_cap) {
    name[0] = '\0';
    vga[0] = '\0';
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.conf", g_conf_dir, vmid);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '[') break; /* snapshot sections follow the current config */
        line[strcspn(line, "\r\n")] = '\0';
        char *v = strchr(line, ':');
        if (!v) continue;
        *v++ = '\0';
        while (*v == ' ' || *v == '\t') ++v;
        if (strcmp(line, "name") == 0) snprintf(name, name_cap, "%s", v);
        else if (strcmp(line, "vga") == 0) pve_vga_type(v, vga, vga_cap);
    }
    fclose(f);
}

static void scan_proxmox(void) {
    if (!g_opts.proxmox_scan) return;
    char found[VM_MAX][48];
    int nfound = 0;
    DIR *d = opendir(g_run_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) && nfound < VM_MAX) {
            size_t len = strlen(de->d_name);
            if (len < 5 || len > 40 || strcmp(de->d_name + len - 4, ".qmp") != 0) continue;
            char vmid[48];
            memcpy(vmid, de->d_name, len - 4);
            vmid[len - 4] = '\0';
            bool numeric = vmid[0] != '\0';
            for (const char *p = vmid; *p; ++p) numeric = numeric && isdigit((unsigned char)*p);
            if (!numeric) continue;
            char pidp[512];
            snprintf(pidp, sizeof(pidp), "%s/%s.pid", g_run_dir, vmid);
            if (!pid_file_alive(pidp)) continue;
            snprintf(found[nfound++], 48, "%s", vmid);
        }
        closedir(d);
    }
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_count; ++i) {
        if (g_vms[i]->from_scan) g_vms[i]->present = false;
    }
    for (int i = 0; i < nfound; ++i) {
        vm_entry_t *e = find_key_locked(found[i]);
        if (e && !e->from_scan) continue; /* explicit --vm spec wins */
        if (!e) e = new_entry_locked(found[i]);
        if (!e) break;
        char pname[100], vga[32];
        read_pve_conf(found[i], pname, sizeof(pname), vga, sizeof(vga));
        if (pve_vga_is_headless(vga)) snprintf(e->no_display, sizeof(e->no_display), "vga: %s", vga);
        else e->no_display[0] = '\0';
        if (pname[0]) snprintf(e->name, sizeof(e->name), "%s (%s)", pname, found[i]);
        else snprintf(e->name, sizeof(e->name), "VM %s", found[i]);
        snprintf(e->qmp, sizeof(e->qmp), "%s/%s.qmp", g_run_dir, found[i]);
        e->vnc[0] = '\0';
        e->password[0] = '\0';
        e->dbus_mode = VM_DBUS_AUTO;
        e->from_scan = true;
        e->present = true;
    }
    pthread_mutex_unlock(&g_mu);
}

/* ---------- Connecting ---------- */

static int connect_unix(const char *path, char *err, size_t cap) {
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        snprintf(err, cap, "socket path too long");
        return -1;
    }
    strcpy(sa.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        snprintf(err, cap, "connect %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_tcp(const char *hostport, char *err, size_t cap) {
    char host[200];
    snprintf(host, sizeof(host), "%s", hostport);
    char *colon = strrchr(host, ':');
    if (!colon) {
        snprintf(err, cap, "vnc=%s: expected host:port", hostport);
        return -1;
    }
    *colon = '\0';
    const char *port = colon + 1;
    char *h = host;
    if (h[0] == '[') { /* [ipv6]:port */
        ++h;
        char *rb = strchr(h, ']');
        if (rb) *rb = '\0';
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    int gai = getaddrinfo(h, port, &hints, &res);
    if (gai != 0) {
        snprintf(err, cap, "resolve %s: %s", hostport, gai_strerror(gai));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) snprintf(err, cap, "connect %s failed", hostport);
    return fd;
}

static void mark_dbus_absent(const char *key, bool absent) {
    pthread_mutex_lock(&g_mu);
    vm_entry_t *e = find_key_locked(key);
    if (e) e->dbus_absent_ms = absent ? now_ms() : 0;
    pthread_mutex_unlock(&g_mu);
}

static void mark_no_display(const char *key) {
    pthread_mutex_lock(&g_mu);
    vm_entry_t *e = find_key_locked(key);
    if (e) e->no_display_ms = now_ms();
    pthread_mutex_unlock(&g_mu);
}

/* True when the VM is known to have nothing to stream (config, or QEMU said so recently). */
static bool entry_no_display_locked(const vm_entry_t *e) {
    return e->no_display[0] || (e->no_display_ms && now_ms() - e->no_display_ms < VM_DBUS_RECHECK_MS);
}

static void note_transport(const char *key, const char *transport) {
    pthread_mutex_lock(&g_mu);
    vm_entry_t *e = find_key_locked(key);
    if (e) snprintf(e->transport, sizeof(e->transport), "%s", transport);
    pthread_mutex_unlock(&g_mu);
}

/*
 * Connect to a VM: the QEMU D-Bus display when available (and allowed), otherwise VNC.
 * on_update may be NULL (probe). The source is started (receiving frames) on success.
 * Returns 0, -1 on failure, or VM_ERR_NO_DISPLAY when QEMU has neither display to offer.
 */
#define VM_ERR_NO_DISPLAY (-2)
static int open_source(const vm_endpoint_t *ep, int timeout_ms, void (*on_update)(void *), void *ud,
                       vm_src_t *out, char *err, size_t cap) {
    memset(out, 0, sizeof(*out));
    err[0] = '\0';
    bool dbus_absent = ep->skip_dbus || ep->dbus_mode == VM_DBUS_OFF;
    if (ep->qmp[0] && ep->dbus_mode != VM_DBUS_OFF && !(ep->skip_dbus && ep->dbus_mode == VM_DBUS_AUTO)) {
        bool absent = false;
        char derr[256];
        int fd = tr_qmp_add_client(ep->qmp, "@dbus-display", timeout_ms, derr, sizeof(derr), &absent);
        if (fd >= 0) {
            out->qd = tr_qdbus_connect(fd, timeout_ms, on_update, ud, derr, sizeof(derr));
            if (out->qd) {
                mark_dbus_absent(ep->key, false);
                note_transport(ep->key, "dbus");
                return 0;
            }
        }
        if (absent) mark_dbus_absent(ep->key, true);
        dbus_absent = absent;
        if (ep->dbus_mode == VM_DBUS_ON) {
            snprintf(err, cap, "D-Bus display: %s", derr);
            return -1;
        }
        if (!absent) fprintf(stderr, "[vm] %s: D-Bus display failed (%s), using VNC\n", ep->key, derr);
    }
    int fd = -1;
    if (ep->qmp[0] && !ep->vnc[0]) {
        bool vnc_absent = false;
        fd = tr_qmp_add_client(ep->qmp, "vnc", timeout_ms, err, cap, &vnc_absent);
        if (fd < 0 && vnc_absent && dbus_absent) {
            mark_no_display(ep->key);
            snprintf(err, cap, "no graphical display (QEMU has no VNC or D-Bus display)");
            return VM_ERR_NO_DISPLAY;
        }
    } else if (strncmp(ep->vnc, "unix:", 5) == 0) {
        fd = connect_unix(ep->vnc + 5, err, cap);
    } else if (ep->vnc[0]) {
        fd = connect_tcp(ep->vnc, err, cap);
    } else {
        snprintf(err, cap, "VM has no endpoint");
    }
    if (fd < 0) return -1;
    out->rfb = tr_rfb_handshake(fd, ep->password, timeout_ms, err, cap);
    if (!out->rfb) return -1;
    if (tr_rfb_start(out->rfb, on_update, ud) != 0) {
        tr_rfb_destroy(out->rfb);
        out->rfb = NULL;
        snprintf(err, cap, "reader thread failed");
        return -1;
    }
    note_transport(ep->key, "vnc");
    return 0;
}

static void src_destroy(vm_src_t *src) {
    if (src->qd) tr_qdbus_destroy(src->qd);
    if (src->rfb) tr_rfb_destroy(src->rfb);
    memset(src, 0, sizeof(*src));
}

static bool src_present(const vm_src_t *src) {
    return src->qd || src->rfb;
}

static bool src_alive(const vm_src_t *src) {
    return src->qd ? tr_qdbus_alive(src->qd) : (src->rfb && tr_rfb_alive(src->rfb));
}

static void src_size(const vm_src_t *src, uint32_t *w, uint32_t *h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (src->qd) tr_qdbus_size(src->qd, w, h);
    else if (src->rfb) tr_rfb_size(src->rfb, w, h);
}

static uint64_t src_seq(const vm_src_t *src) {
    return src->qd ? tr_qdbus_seq(src->qd) : (src->rfb ? tr_rfb_seq(src->rfb) : 0);
}

static const char *src_name(const vm_src_t *src) {
    return src->qd ? tr_qdbus_name(src->qd) : (src->rfb ? tr_rfb_name(src->rfb) : "");
}

static const char *src_transport(const vm_src_t *src) {
    return src->qd ? "dbus" : (src->rfb ? "vnc" : "");
}

/* Wait (bounded) for the first picture; D-Bus scanouts arrive asynchronously after connect. */
static void src_wait_first_frame(const vm_src_t *src, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms && src_alive(src); waited += 20) {
        uint32_t w = 0, h = 0;
        src_size(src, &w, &h);
        if (src_seq(src) > 0 && w && h) return;
        usleep(20000);
    }
}

static bool endpoint_for_locked(const vm_entry_t *e, vm_endpoint_t *ep) {
    if (!e) return false;
    snprintf(ep->key, sizeof(ep->key), "%s", e->key);
    snprintf(ep->qmp, sizeof(ep->qmp), "%s", e->qmp);
    snprintf(ep->vnc, sizeof(ep->vnc), "%s", e->vnc);
    snprintf(ep->password, sizeof(ep->password), "%s", e->password);
    ep->dbus_mode = e->dbus_mode;
    ep->skip_dbus = e->dbus_absent_ms && now_ms() - e->dbus_absent_ms < VM_DBUS_RECHECK_MS;
    return true;
}

int tr_vm_snapshot(const char *display_id, uint8_t **dst, size_t *cap, uint32_t *w, uint32_t *h,
                   char *transport, size_t transport_cap, char *err, size_t err_cap) {
    scan_proxmox();
    vm_endpoint_t ep;
    pthread_mutex_lock(&g_mu);
    vm_entry_t *se = find_display_locked(display_id);
    bool ok = endpoint_for_locked(se, &ep);
    char headless[48] = {0};
    if (se && se->no_display[0]) snprintf(headless, sizeof(headless), "%s", se->no_display);
    pthread_mutex_unlock(&g_mu);
    if (!ok) {
        snprintf(err, err_cap, "unknown VM '%s'", display_id);
        return -1;
    }
    if (headless[0]) {
        snprintf(err, err_cap, "no graphical display (%s); use the Proxmox serial console", headless);
        return -1;
    }
    vm_src_t src;
    if (open_source(&ep, VM_CONNECT_TIMEOUT_MS, NULL, NULL, &src, err, err_cap) != 0) return -1;
    src_wait_first_frame(&src, 3000);
    uint64_t got = 0;
    if (src.qd) got = tr_qdbus_copy_frame(src.qd, dst, cap, w, h, NULL, NULL);
    else if (tr_rfb_seq(src.rfb) > 0) got = tr_rfb_copy_frame(src.rfb, dst, cap, w, h, NULL);
    if (transport) snprintf(transport, transport_cap, "%s (%s)", src_transport(&src), src_name(&src));
    src_destroy(&src);
    if (!got) {
        snprintf(err, err_cap, "no frame received");
        return -1;
    }
    return 0;
}

/* ---------- Listing ---------- */

static int cmp_entries(const void *a, const void *b) {
    const tr_vm_info_t *x = (const tr_vm_info_t *)a, *y = (const tr_vm_info_t *)b;
    const char *kx = x->id + strlen(TR_VM_ID_PREFIX), *ky = y->id + strlen(TR_VM_ID_PREFIX);
    char *ex = NULL, *ey = NULL;
    long nx = strtol(kx, &ex, 10), ny = strtol(ky, &ey, 10);
    bool numx = *kx && ex && *ex == '\0', numy = *ky && ey && *ey == '\0';
    if (numx && numy) return nx < ny ? -1 : (nx > ny);
    if (numx != numy) return numx ? -1 : 1;
    return strcmp(kx, ky);
}

int tr_vm_list(tr_vm_info_t *out, int max_out) {
    if (!out || max_out <= 0) return 0;
    scan_proxmox();

    /* Collect entries needing a size probe (idle VMs with stale/unknown size). */
    char probe_ids[VM_MAX][64];
    vm_endpoint_t probe_eps[16];
    int nprobe = 0;
    int64_t t = now_ms();
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_count && nprobe < 16; ++i) {
        vm_entry_t *e = g_vms[i];
        if (!e->present || e->conn || entry_no_display_locked(e)) continue;
        if (e->size_known && t - e->size_ms < VM_SIZE_TTL_MS) continue;
        snprintf(probe_ids[nprobe], 64, "%s", e->display_id);
        endpoint_for_locked(e, &probe_eps[nprobe]);
        nprobe++;
    }
    pthread_mutex_unlock(&g_mu);

    for (int i = 0; i < nprobe; ++i) {
        char err[256];
        vm_src_t src;
        int orc = open_source(&probe_eps[i], VM_PROBE_TIMEOUT_MS, NULL, NULL, &src, err, sizeof(err));
        bool r = orc == 0;
        uint32_t w = 0, h = 0;
        if (r) {
            src_wait_first_frame(&src, VM_PROBE_TIMEOUT_MS);
            src_size(&src, &w, &h);
            src_destroy(&src);
            r = w && h;
        } else if (orc != VM_ERR_NO_DISPLAY) {
            fprintf(stderr, "[vm] probe %s: %s\n", probe_ids[i], err);
        }
        pthread_mutex_lock(&g_mu);
        vm_entry_t *e = find_display_locked(probe_ids[i]);
        if (e) {
            e->size_ms = now_ms();
            if (r) {
                e->w = w;
                e->h = h;
                e->size_known = true;
            }
        }
        pthread_mutex_unlock(&g_mu);
    }

    int n = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_count && n < max_out; ++i) {
        vm_entry_t *e = g_vms[i];
        if (!e->present) continue;
        tr_vm_info_t *o = &out[n++];
        memset(o, 0, sizeof(*o));
        snprintf(o->id, sizeof(o->id), "%s", e->display_id);
        snprintf(o->name, sizeof(o->name), "%s", e->name);
        o->width = e->w;
        o->height = e->h;
        o->size_known = e->size_known;
        snprintf(o->transport, sizeof(o->transport), "%s", e->transport);
        if (e->conn) {
            uint32_t w = 0, h = 0;
            pthread_mutex_lock(&e->conn->mu);
            if (src_alive(&e->conn->src)) {
                src_size(&e->conn->src, &w, &h);
                o->connected = true;
                snprintf(o->transport, sizeof(o->transport), "%s", src_transport(&e->conn->src));
            }
            pthread_mutex_unlock(&e->conn->mu);
            if (w && h) {
                o->width = e->w = w;
                o->height = e->h = h;
                o->size_known = e->size_known = true;
                e->size_ms = now_ms();
            }
        }
        o->resizable = strcmp(o->transport, "dbus") == 0;
        if (entry_no_display_locked(e) && !o->connected) {
            o->no_display = true;
            snprintf(o->note, sizeof(o->note), "%s", e->no_display[0] ? e->no_display : "no VNC/D-Bus display");
        }
    }
    pthread_mutex_unlock(&g_mu);
    qsort(out, (size_t)n, sizeof(out[0]), cmp_entries);
    return n;
}

/* ---------- Shared live connections ---------- */

static void on_src_update(void *userdata) {
    tr_vm_conn_t *c = (tr_vm_conn_t *)userdata;
    pthread_mutex_lock(&c->mu);
    c->seq++;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

/* Guest audio from the source, fanned out to every subscribed session (D-Bus thread). */
static void on_src_audio(const float *pcm, size_t frames, void *userdata) {
    tr_vm_conn_t *c = (tr_vm_conn_t *)userdata;
    pthread_mutex_lock(&c->audio_mu);
    for (int i = 0; i < VM_MAX_AUDIO_SUBS; ++i) {
        if (c->subs[i].cb) c->subs[i].cb(pcm, frames, c->subs[i].ud);
    }
    pthread_mutex_unlock(&c->audio_mu);
}

/* The guest copied text: hand it to the listener (pve_main pushes it to the viewers). */
static void on_src_clipboard(void *userdata) {
    tr_vm_conn_t *c = (tr_vm_conn_t *)userdata;
    pthread_mutex_lock(&c->mu);
    char *text = c->src.qd ? tr_qdbus_clipboard_get_text(c->src.qd) : NULL;
    pthread_mutex_unlock(&c->mu);
    tr_vm_clipboard_listener fn = g_clip_listener;
    if (text && fn) fn(c->vm->display_id, text, g_clip_listener_ud);
    free(text);
}

static void timed_wait(pthread_cond_t *cv, pthread_mutex_t *mu, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(cv, mu, &ts);
}

static void *supervisor_main(void *arg) {
    tr_vm_conn_t *c = (tr_vm_conn_t *)arg;
    int backoff_ms = 250;
    bool logged = false;
    for (;;) {
        pthread_mutex_lock(&c->mu);
        if (c->stop) {
            pthread_mutex_unlock(&c->mu);
            break;
        }
        vm_src_t dead = {0};
        if (src_present(&c->src) && !src_alive(&c->src)) {
            dead = c->src;
            memset(&c->src, 0, sizeof(c->src));
            c->seq++;
            pthread_cond_broadcast(&c->cv);
        }
        bool need = !src_present(&c->src);
        if (!need) timed_wait(&c->cv, &c->mu, 500);
        pthread_mutex_unlock(&c->mu);
        if (src_present(&dead)) {
            /* Destroy outside c->mu: the source's final callback takes c->mu. */
            src_destroy(&dead);
            fprintf(stderr, "[vm] %s: connection lost, reconnecting\n", c->vm->display_id);
        }
        if (!need) continue;

        vm_endpoint_t ep;
        pthread_mutex_lock(&g_mu);
        endpoint_for_locked(c->vm, &ep);
        pthread_mutex_unlock(&g_mu);
        char err[256];
        vm_src_t src;
        if (open_source(&ep, VM_CONNECT_TIMEOUT_MS, on_src_update, c, &src, err, sizeof(err)) == 0) {
            pthread_mutex_lock(&c->mu);
            if (c->stop) {
                pthread_mutex_unlock(&c->mu);
                src_destroy(&src);
                break;
            }
            if (src.qd) {
                tr_qdbus_set_audio_sink(src.qd, on_src_audio, c);
                tr_qdbus_set_clipboard_cb(src.qd, on_src_clipboard, c);
            }
            c->src = src;
            c->seq++;
            pthread_cond_broadcast(&c->cv);
            pthread_mutex_unlock(&c->mu);
            uint32_t w = 0, h = 0;
            src_size(&src, &w, &h);
            if (src.qd) {
                fprintf(stderr, "[vm] %s: connected via QEMU D-Bus display (%s)%s%s\n", c->vm->display_id,
                        tr_qdbus_name(src.qd), tr_qdbus_has_audio(src.qd) ? ", audio" : "",
                        tr_qdbus_has_clipboard(src.qd) ? ", clipboard" : "");
            } else {
                fprintf(stderr, "[vm] %s: connected %ux%u via VNC (%s)%s\n", c->vm->display_id, w, h,
                        src_name(&src), ep.qmp[0] && !ep.vnc[0] ? ", QMP add_client" : "");
            }
            backoff_ms = 250;
            logged = false;
        } else {
            if (!logged) fprintf(stderr, "[vm] %s: %s (retrying)\n", c->vm->display_id, err);
            logged = true;
            pthread_mutex_lock(&c->mu);
            if (!c->stop) timed_wait(&c->cv, &c->mu, backoff_ms);
            pthread_mutex_unlock(&c->mu);
            if (backoff_ms < 3000) backoff_ms *= 2;
        }
    }
    pthread_mutex_lock(&c->mu);
    vm_src_t last = c->src;
    memset(&c->src, 0, sizeof(c->src));
    pthread_mutex_unlock(&c->mu);
    if (src_present(&last)) src_destroy(&last);
    return NULL;
}

tr_vm_conn_t *tr_vm_acquire(const char *display_id) {
    if (!display_id) return NULL;
    pthread_mutex_lock(&g_mu);
    vm_entry_t *e = find_display_locked(display_id);
    if (!e || (!e->conn && entry_no_display_locked(e))) {
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    if (e->conn) {
        e->conn->refs++;
        tr_vm_conn_t *c = e->conn;
        pthread_mutex_unlock(&g_mu);
        return c;
    }
    tr_vm_conn_t *c = (tr_vm_conn_t *)calloc(1, sizeof(*c));
    if (!c) {
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    c->vm = e;
    c->refs = 1;
    pthread_mutex_init(&c->mu, NULL);
    pthread_mutex_init(&c->audio_mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    if (pthread_create(&c->supervisor, NULL, supervisor_main, c) != 0) {
        pthread_mutex_destroy(&c->mu);
        pthread_cond_destroy(&c->cv);
        free(c);
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    e->conn = c;
    pthread_mutex_unlock(&g_mu);
    return c;
}

void tr_vm_release(tr_vm_conn_t *c) {
    if (!c) return;
    pthread_mutex_lock(&g_mu);
    bool last = --c->refs == 0;
    if (last && c->vm->conn == c) c->vm->conn = NULL;
    pthread_mutex_unlock(&g_mu);
    if (!last) return;
    pthread_mutex_lock(&c->mu);
    c->stop = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    pthread_join(c->supervisor, NULL);
    pthread_mutex_destroy(&c->audio_mu);
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

uint64_t tr_vm_wait_update(tr_vm_conn_t *c, uint64_t last_seq, int timeout_ms) {
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    if (c->seq == last_seq && !c->stop && timeout_ms > 0) timed_wait(&c->cv, &c->mu, timeout_ms);
    uint64_t s = c->seq;
    pthread_mutex_unlock(&c->mu);
    return s;
}

uint64_t tr_vm_copy_frame(tr_vm_conn_t *c, uint8_t **dst, size_t *cap, uint32_t *w, uint32_t *h,
                          bool *cursor_drawn, tr_damage_view_t *view) {
    if (cursor_drawn) *cursor_drawn = false;
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    uint64_t got = 0;
    if (c->src.qd) got = tr_qdbus_copy_frame(c->src.qd, dst, cap, w, h, cursor_drawn, view);
    else if (c->src.rfb && tr_rfb_seq(c->src.rfb) > 0) got = tr_rfb_copy_frame(c->src.rfb, dst, cap, w, h, view);
    pthread_mutex_unlock(&c->mu);
    return got;
}

void tr_vm_size(tr_vm_conn_t *c, uint32_t *w, uint32_t *h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    src_size(&c->src, w, h);
    pthread_mutex_unlock(&c->mu);
}

int tr_vm_pointer(tr_vm_conn_t *c, uint16_t x, uint16_t y, uint8_t mask) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = c->src.qd ? tr_qdbus_pointer(c->src.qd, x, y, mask)
                       : (c->src.rfb ? tr_rfb_pointer(c->src.rfb, x, y, mask) : -1);
    pthread_mutex_unlock(&c->mu);
    return rc;
}

int tr_vm_key(tr_vm_conn_t *c, uint32_t keysym, uint32_t xt_code, bool down) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = c->src.qd ? tr_qdbus_key(c->src.qd, xt_code, down)
                       : (c->src.rfb ? tr_rfb_key(c->src.rfb, keysym, xt_code, down) : -1);
    pthread_mutex_unlock(&c->mu);
    return rc;
}

int tr_vm_request_size(tr_vm_conn_t *c, uint32_t width, uint32_t height) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = c->src.qd ? tr_qdbus_request_size(c->src.qd, width, height) : -1;
    pthread_mutex_unlock(&c->mu);
    return rc;
}

void tr_vm_shutdown(void) {
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_count; ++i) {
        /* Live connections are owned by their users and released through tr_vm_release. */
        if (!g_vms[i]->conn) {
            free(g_vms[i]);
            g_vms[i] = NULL;
        }
    }
    int w = 0;
    for (int i = 0; i < g_count; ++i) {
        if (g_vms[i]) g_vms[w++] = g_vms[i];
    }
    g_count = w;
    pthread_mutex_unlock(&g_mu);
}

/* ---------- audio / clipboard ---------- */

int tr_vm_audio_subscribe(tr_vm_conn_t *c, tr_vm_pcm_cb cb, void *ud) {
    if (!c || !cb) return -1;
    int rc = -1;
    pthread_mutex_lock(&c->audio_mu);
    for (int i = 0; i < VM_MAX_AUDIO_SUBS && rc != 0; ++i) {
        if (!c->subs[i].cb) {
            c->subs[i].cb = cb;
            c->subs[i].ud = ud;
            rc = 0;
        }
    }
    pthread_mutex_unlock(&c->audio_mu);
    return rc;
}

void tr_vm_audio_unsubscribe(tr_vm_conn_t *c, tr_vm_pcm_cb cb, void *ud) {
    if (!c) return;
    pthread_mutex_lock(&c->audio_mu); /* after this returns, cb is never called again */
    for (int i = 0; i < VM_MAX_AUDIO_SUBS; ++i) {
        if (c->subs[i].cb == cb && c->subs[i].ud == ud) {
            c->subs[i].cb = NULL;
            c->subs[i].ud = NULL;
        }
    }
    pthread_mutex_unlock(&c->audio_mu);
}

char *tr_vm_clipboard_get(tr_vm_conn_t *c) {
    if (!c) return NULL;
    pthread_mutex_lock(&c->mu);
    char *t = c->src.qd ? tr_qdbus_clipboard_get_text(c->src.qd) : NULL;
    pthread_mutex_unlock(&c->mu);
    return t;
}

int tr_vm_clipboard_set(tr_vm_conn_t *c, const char *text, size_t len) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = c->src.qd ? tr_qdbus_clipboard_set_text(c->src.qd, text, len) : -1;
    pthread_mutex_unlock(&c->mu);
    return rc;
}

bool tr_vm_has_clipboard(tr_vm_conn_t *c) {
    if (!c) return false;
    pthread_mutex_lock(&c->mu);
    bool v = c->src.qd && tr_qdbus_has_clipboard(c->src.qd);
    pthread_mutex_unlock(&c->mu);
    return v;
}

void tr_vm_set_clipboard_listener(tr_vm_clipboard_listener fn, void *ud) {
    g_clip_listener_ud = ud;
    g_clip_listener = fn;
}
