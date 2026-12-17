/*
 * VM registry for tailremote-pve.
 *
 * Every VM is exposed to the (unchanged) TailRemote host/viewer as a "display" whose id is
 * "vm-<id>". VMs come from:
 *   - Proxmox auto-discovery: running VMs with a QMP socket in /var/run/qemu-server/<vmid>.qmp
 *     (names from /etc/pve/qemu-server/<vmid>.conf), attached via QMP add_client (no password);
 *   - explicit --vm specs for plain QEMU/libvirt or testing.
 *
 * One live RFB connection per VM is shared (refcounted) by every capture and input user of
 * that VM and reconnected automatically while in use (guest reboot, QEMU restart).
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
} tr_vm_info_t;

typedef struct tr_vm_conn tr_vm_conn_t;

int tr_vm_init(const tr_vm_options_t *opts);
void tr_vm_shutdown(void);

/*
 * Add a VM from a spec string, comma-separated key=value:
 *   id=<id>           required; display id becomes "vm-<id>"
 *   name=<label>      optional display name
 *   qmp=<path>        attach via QMP add_client (skipauth)  -- preferred
 *   vnc=unix:<path>   connect to a VNC unix socket directly
 *   vnc=<host>:<port> connect to a VNC TCP endpoint directly
 *   password=<pw>     VNC password for direct connections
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

/* Copy the current framebuffer (see tr_rfb_copy_frame). Returns 0 when not connected yet. */
uint64_t tr_vm_copy_frame(tr_vm_conn_t *conn, uint8_t **dst, size_t *cap, uint32_t *w, uint32_t *h);

/* Current geometry (0x0 when disconnected). */
void tr_vm_size(tr_vm_conn_t *conn, uint32_t *w, uint32_t *h);

/* Input, forwarded to the live connection (dropped while reconnecting). */
int tr_vm_pointer(tr_vm_conn_t *conn, uint16_t x, uint16_t y, uint8_t mask);
int tr_vm_key(tr_vm_conn_t *conn, uint32_t keysym, uint32_t xt_code, bool down);

/* Open a one-off connection to a VM by display id (for CLI probing). Caller destroys. */
tr_rfb_t *tr_vm_open_rfb(const char *display_id, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
