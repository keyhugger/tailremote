/*
 * File transfer is disabled on the hypervisor agent.
 *
 * The desktop host saves dropped/uploaded files into $HOME/Downloads and stages clipboard
 * files locally. On a Proxmox node that would write viewer-supplied files onto the hypervisor's
 * filesystem without them ever reaching the VM, so these endpoints are replaced (at link time,
 * in place of linux/src/host/tr_host_transfer.c) with refusals that never read the request body.
 * Moving files into guests needs a guest channel (qemu-guest-agent / vdagent) - a later phase.
 */
#include "host/tr_host_internal.h"

static void refuse(tailhttp_conn_t *conn) {
    tailhttp_send_error(conn, 501, "File and clipboard transfer is not available for VMs yet.",
                        "unsupported", false);
}

void tr_host_handle_drop_target(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    (void)host;
    (void)req;
    refuse(conn);
}

void tr_host_handle_clipboard(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    (void)host;
    (void)req;
    refuse(conn);
}

void tr_host_handle_upload(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    (void)host;
    (void)req;
    refuse(conn);
}

/* No local staging directories on the node. */
tr_transfer_t *tr_transfer_create(void) {
    return NULL;
}

void tr_transfer_destroy(tr_transfer_t *t) {
    (void)t;
}
