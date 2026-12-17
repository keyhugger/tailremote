/*
 * Transient QMP helper: hand QEMU one end of a socketpair as a new VNC client with
 * authentication skipped (QMP `getfd` + `add_client protocol=vnc skipauth=true`).
 *
 * This avoids touching the VM's VNC password (Proxmox rotates it for noVNC tickets) and holds
 * the QMP socket only for the few milliseconds the two commands take: Proxmox's own tooling
 * (qm, pvedaemon) needs that socket, and QEMU serves one QMP client at a time.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns a connected stream fd speaking RFB to the VM's VNC server, or -1 (err filled). */
int tr_qmp_vnc_add_client(const char *qmp_path, int timeout_ms, char *err, size_t err_cap);

/* Generic form: protocol is "vnc", "spice" or "@dbus-display" (the D-Bus display started with
 * -display dbus,p2p=yes). skipauth is only sent for vnc/spice. Returns the fd or -1.
 * *no_such_display is set when QEMU reports the protocol/display is not configured (as opposed
 * to a transient failure), so callers can fall back without retrying. */
int tr_qmp_add_client(const char *qmp_path, const char *protocol, int timeout_ms, char *err, size_t err_cap,
                      bool *no_such_display);

#ifdef __cplusplus
}
#endif
