#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "vm.h"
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

typedef struct vm_entry {
    char key[48];
    char display_id[64];
    char name[128];
    char qmp[256];
    char vnc[256];
    char password[64];
    bool from_scan;
    bool present;
    uint32_t w;
    uint32_t h;
    bool size_known;
    int64_t size_ms;
    struct tr_vm_conn *conn;
} vm_entry_t;

struct tr_vm_conn {
    vm_entry_t *vm;
    int refs;                 /* guarded by g_mu */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    tr_rfb_t *rfb;            /* guarded by mu */
    uint64_t seq;             /* guarded by mu */
    bool stop;                /* guarded by mu */
    pthread_t supervisor;
};

typedef struct {
    char qmp[256];
    char vnc[256];
    char password[64];
} vm_endpoint_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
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
        else {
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

static void read_pve_name(const char *vmid, char *out, size_t cap) {
    out[0] = '\0';
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.conf", g_conf_dir, vmid);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '[') break; /* snapshot sections follow the current config */
        if (strncmp(line, "name:", 5) == 0) {
            char *v = line + 5;
            while (*v == ' ' || *v == '\t') ++v;
            size_t n = strcspn(v, "\r\n");
            v[n] = '\0';
            snprintf(out, cap, "%s", v);
            break;
        }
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
        char pname[100];
        read_pve_name(found[i], pname, sizeof(pname));
        if (pname[0]) snprintf(e->name, sizeof(e->name), "%s (%s)", pname, found[i]);
        else snprintf(e->name, sizeof(e->name), "VM %s", found[i]);
        snprintf(e->qmp, sizeof(e->qmp), "%s/%s.qmp", g_run_dir, found[i]);
        e->vnc[0] = '\0';
        e->password[0] = '\0';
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

static tr_rfb_t *open_endpoint(const vm_endpoint_t *ep, int timeout_ms, char *err, size_t cap) {
    int fd = -1;
    if (ep->qmp[0]) {
        fd = tr_qmp_vnc_add_client(ep->qmp, timeout_ms, err, cap);
    } else if (strncmp(ep->vnc, "unix:", 5) == 0) {
        fd = connect_unix(ep->vnc + 5, err, cap);
    } else if (ep->vnc[0]) {
        fd = connect_tcp(ep->vnc, err, cap);
    } else {
        snprintf(err, cap, "VM has no endpoint");
    }
    if (fd < 0) return NULL;
    return tr_rfb_handshake(fd, ep->password, timeout_ms, err, cap);
}

static bool endpoint_for_locked(const vm_entry_t *e, vm_endpoint_t *ep) {
    if (!e) return false;
    snprintf(ep->qmp, sizeof(ep->qmp), "%s", e->qmp);
    snprintf(ep->vnc, sizeof(ep->vnc), "%s", e->vnc);
    snprintf(ep->password, sizeof(ep->password), "%s", e->password);
    return true;
}

tr_rfb_t *tr_vm_open_rfb(const char *display_id, char *err, size_t err_cap) {
    scan_proxmox();
    vm_endpoint_t ep;
    pthread_mutex_lock(&g_mu);
    bool ok = endpoint_for_locked(find_display_locked(display_id), &ep);
    pthread_mutex_unlock(&g_mu);
    if (!ok) {
        snprintf(err, err_cap, "unknown VM '%s'", display_id);
        return NULL;
    }
    return open_endpoint(&ep, VM_CONNECT_TIMEOUT_MS, err, err_cap);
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
        if (!e->present || e->conn) continue;
        if (e->size_known && t - e->size_ms < VM_SIZE_TTL_MS) continue;
        snprintf(probe_ids[nprobe], 64, "%s", e->display_id);
        endpoint_for_locked(e, &probe_eps[nprobe]);
        nprobe++;
    }
    pthread_mutex_unlock(&g_mu);

    for (int i = 0; i < nprobe; ++i) {
        char err[256];
        tr_rfb_t *r = open_endpoint(&probe_eps[i], VM_PROBE_TIMEOUT_MS, err, sizeof(err));
        uint32_t w = 0, h = 0;
        if (r) {
            tr_rfb_size(r, &w, &h);
            tr_rfb_destroy(r);
        } else {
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
        if (e->conn) {
            uint32_t w = 0, h = 0;
            pthread_mutex_lock(&e->conn->mu);
            if (e->conn->rfb && tr_rfb_alive(e->conn->rfb)) {
                tr_rfb_size(e->conn->rfb, &w, &h);
                o->connected = true;
            }
            pthread_mutex_unlock(&e->conn->mu);
            if (w && h) {
                o->width = e->w = w;
                o->height = e->h = h;
                o->size_known = e->size_known = true;
                e->size_ms = now_ms();
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    qsort(out, (size_t)n, sizeof(out[0]), cmp_entries);
    return n;
}

/* ---------- Shared live connections ---------- */

static void on_rfb_update(void *userdata) {
    tr_vm_conn_t *c = (tr_vm_conn_t *)userdata;
    pthread_mutex_lock(&c->mu);
    c->seq++;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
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
        tr_rfb_t *dead = NULL;
        if (c->rfb && !tr_rfb_alive(c->rfb)) {
            dead = c->rfb;
            c->rfb = NULL;
            c->seq++;
            pthread_cond_broadcast(&c->cv);
        }
        bool need = c->rfb == NULL;
        if (!need) timed_wait(&c->cv, &c->mu, 500);
        pthread_mutex_unlock(&c->mu);
        if (dead) {
            /* Destroy outside c->mu: the reader thread's final callback takes c->mu. */
            tr_rfb_destroy(dead);
            fprintf(stderr, "[vm] %s: connection lost, reconnecting\n", c->vm->display_id);
        }
        if (!need) continue;

        vm_endpoint_t ep;
        pthread_mutex_lock(&g_mu);
        endpoint_for_locked(c->vm, &ep);
        pthread_mutex_unlock(&g_mu);
        char err[256];
        tr_rfb_t *r = open_endpoint(&ep, VM_CONNECT_TIMEOUT_MS, err, sizeof(err));
        if (r && tr_rfb_start(r, on_rfb_update, c) != 0) {
            tr_rfb_destroy(r);
            r = NULL;
            snprintf(err, sizeof(err), "reader thread failed");
        }
        if (r) {
            pthread_mutex_lock(&c->mu);
            if (c->stop) {
                pthread_mutex_unlock(&c->mu);
                tr_rfb_destroy(r);
                break;
            }
            c->rfb = r;
            c->seq++;
            pthread_cond_broadcast(&c->cv);
            pthread_mutex_unlock(&c->mu);
            uint32_t w = 0, h = 0;
            tr_rfb_size(r, &w, &h);
            fprintf(stderr, "[vm] %s: connected %ux%u (%s)%s\n", c->vm->display_id, w, h,
                    tr_rfb_name(r), ep.qmp[0] ? " via QMP add_client" : "");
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
    tr_rfb_t *r = c->rfb;
    c->rfb = NULL;
    pthread_mutex_unlock(&c->mu);
    if (r) tr_rfb_destroy(r);
    return NULL;
}

tr_vm_conn_t *tr_vm_acquire(const char *display_id) {
    if (!display_id) return NULL;
    pthread_mutex_lock(&g_mu);
    vm_entry_t *e = find_display_locked(display_id);
    if (!e) {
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

uint64_t tr_vm_copy_frame(tr_vm_conn_t *c, uint8_t **dst, size_t *cap, uint32_t *w, uint32_t *h) {
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    uint64_t got = 0;
    if (c->rfb && tr_rfb_seq(c->rfb) > 0) got = tr_rfb_copy_frame(c->rfb, dst, cap, w, h);
    pthread_mutex_unlock(&c->mu);
    return got;
}

void tr_vm_size(tr_vm_conn_t *c, uint32_t *w, uint32_t *h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    if (c->rfb) tr_rfb_size(c->rfb, w, h);
    pthread_mutex_unlock(&c->mu);
}

int tr_vm_pointer(tr_vm_conn_t *c, uint16_t x, uint16_t y, uint8_t mask) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = c->rfb ? tr_rfb_pointer(c->rfb, x, y, mask) : -1;
    pthread_mutex_unlock(&c->mu);
    return rc;
}

int tr_vm_key(tr_vm_conn_t *c, uint32_t keysym, uint32_t xt_code, bool down) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int rc = c->rfb ? tr_rfb_key(c->rfb, keysym, xt_code, down) : -1;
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
