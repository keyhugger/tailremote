/*
 * VM registry for tailremote-pve.
 *
 * Every VM is exposed to the (unchanged) TailRemote host/viewer as a "display" whose id is
 * "vm-<id>". VMs come from:
 *   - Proxmox auto-discovery: running VMs with a QMP socket in /var/run/qemu-server/<vmid>.qmp
 *     (names from /etc/pve/qemu-server/<vmid>.conf), attached via QMP add_client (no password);
 *   - explicit --vm specs for plain QEMU/libvirt or testing.
 *
 * Each VM is reached through QEMU's D-Bus display when the VM has one (`-display dbus,p2p=yes`,
 * tier 1: pushed frames, guest cursor, resize) and through its VNC server otherwise (tier 0).
 * One live connection per VM is shared (refcounted) by every capture and input user of that VM
 * and reconnected automatically while in use (guest reboot, QEMU restart).
 */
#pragma once

#include "rfb.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_VM_ID_PREFIX "vm-"

typedef struct {
    bool proxmox_scan;          /* scan run_dir for Proxmox VMs */
    const char *run_dir;        /* default /var/run/qemu-server */
    const char *conf_dir;       /* default /etc/pve/qemu-server */
} tr_vm_options_t;

typedef struct {
    char id[64];                /* display id, "vm-<id>" */
    char name[128];
    uint32_t width;
    uint32_t height;
    bool size_known;
    bool connected;
    bool resizable;             /* D-Bus display: guest resolution can be requested */
    char transport[8];          /* "dbus", "vnc" or "" before the first connection */
    bool no_display;            /* nothing to stream: no graphical console (e.g. vga: serial0) */
    char note[64];              /* why, for no_display */
} tr_vm_info_t;

typedef struct tr_vm_conn tr_vm_conn_t;

int tr_vm_init(const tr_vm_options_t *opts);
void tr_vm_shutdown(void);

/*
 * Add a VM from a spec string, comma-separated key=value:
 *   id=<id>           required; display id becomes "vm-<id>"
 *   name=<label>      optional display name
 *   qmp=<path>        QMP socket: D-Bus display and/or VNC via add_client (no password)
 *   vnc=unix:<path>   connect to a VNC unix socket directly (preferred over qmp= for VNC)
 *   vnc=<host>:<port> connect to a VNC TCP endpoint directly
 *   password=<pw>     VNC password for direct connections
 *   dbus=auto|on|off  use QEMU's D-Bus display: auto (default) falls back to VNC
 * Returns 0 or -1 (err filled).
 */
int tr_vm_add_spec(const char *spec, char *err, size_t err_cap);

/* List currently available VMs (probes sizes of idle VMs, cached). Returns count. */
int tr_vm_list(tr_vm_info_t *out, int max_out);

/* Acquire the shared live connection for a display id (NULL if unknown). Never blocks on I/O. */
tr_vm_conn_t *tr_vm_acquire(const char *display_id);
void tr_vm_release(tr_vm_conn_t *conn);

/* Wait until the update sequence differs from last_seq or timeout_ms passes.
 * Returns the current sequence. */
uint64_t tr_vm_wait_update(tr_vm_conn_t *conn, uint64_t last_seq, int timeout_ms);

/* Copy the current picture as XRGB8888. *cursor_drawn reports whether the guest pointer was
 * blended in (D-Bus hardware cursor). With a view (NULL for a plain full copy), only rows
 * changed since the last copy through it are copied into *dst, which must still hold that copy;
 * the view reports the changed rows (damage.h). Returns 0 when there is no picture yet. */
uint64_t tr_vm_copy_frame(tr_vm_conn_t *conn, uint8_t **dst, size_t *cap, uint32_t *w, uint32_t *h,
                          bool *cursor_drawn, tr_damage_view_t *view);

/* Current geometry (0x0 when disconnected). */
void tr_vm_size(tr_vm_conn_t *conn, uint32_t *w, uint32_t *h);

/* Input, forwarded to the live connection (dropped while reconnecting). */
int tr_vm_pointer(tr_vm_conn_t *conn, uint16_t x, uint16_t y, uint8_t mask);
int tr_vm_key(tr_vm_conn_t *conn, uint32_t keysym, uint32_t xt_code, bool down);

/* Ask the guest to change resolution (D-Bus display only; -1 otherwise). */
int tr_vm_request_size(tr_vm_conn_t *conn, uint32_t width, uint32_t height);

/* Guest audio (D-Bus display with -audiodev dbus): interleaved stereo float at 48 kHz, delivered on
 * the VM's D-Bus thread. Subscriptions survive reconnects; after unsubscribe returns the
 * callback is not running and will not be called again. */
typedef void (*tr_vm_pcm_cb)(const float *pcm, size_t frames, void *userdata);
int tr_vm_audio_subscribe(tr_vm_conn_t *conn, tr_vm_pcm_cb cb, void *userdata);
void tr_vm_audio_unsubscribe(tr_vm_conn_t *conn, tr_vm_pcm_cb cb, void *userdata);

/* Text clipboard (D-Bus display + guest vdagent). get returns malloc'd text or NULL. */
char *tr_vm_clipboard_get(tr_vm_conn_t *conn);
int tr_vm_clipboard_set(tr_vm_conn_t *conn, const char *text, size_t len);
bool tr_vm_has_clipboard(tr_vm_conn_t *conn);

/* Called (on a VM's D-Bus thread) whenever a guest copies text. */
typedef void (*tr_vm_clipboard_listener)(const char *display_id, const char *text, void *userdata);
void tr_vm_set_clipboard_listener(tr_vm_clipboard_listener fn, void *userdata);

/* One-off frame grab for the CLI (`snapshot`). transport receives e.g. "dbus (name)". */
int tr_vm_snapshot(const char *display_id, uint8_t **dst, size_t *cap, uint32_t *w, uint32_t *h,
                   char *transport, size_t transport_cap, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
