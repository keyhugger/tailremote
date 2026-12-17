/*
 * Transient QMP helper: hand QEMU one end of a socketpair as a new VNC client with
 * authentication skipped (QMP `getfd` + `add_client protocol=vnc skipauth=true`).
 *
 * This avoids touching the VM's VNC password (Proxmox rotates it for noVNC tickets) and holds
 * the QMP socket only for the few milliseconds the two commands take: Proxmox's own tooling
 * (qm, pvedaemon) needs that socket, and QEMU serves one QMP client at a time.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns a connected stream fd speaking RFB to the VM's VNC server, or -1 (err filled). */
int tr_qmp_vnc_add_client(const char *qmp_path, int timeout_ms, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
