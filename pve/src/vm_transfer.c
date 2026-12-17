/*
 * File transfer is disabled on the hypervisor agent; text clipboard goes to the viewed VM.
 *
 * The desktop host saves dropped/uploaded files into $HOME/Downloads and stages clipboard
 * files locally. On a Proxmox node that would write viewer-supplied files onto the hypervisor's
 * filesystem without them ever reaching the VM, so these endpoints are replaced (at link time,
 * in place of linux/src/host/tr_host_transfer.c) with refusals that never read the request body.
 * Moving files into guests needs a guest channel (qemu-guest-agent / vdagent) - a later phase.
 */
#include "host/tr_host_internal.h"
#include "vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void refuse(tailhttp_conn_t *conn) {
    tailhttp_send_error(conn, 501, "File transfer to VMs is not available yet.",
                        "unsupported", false);
}

void tr_host_handle_drop_target(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    (void)host;
    (void)req;
    refuse(conn);
}

/*
 * Text clipboard of the VM the requesting viewer is looking at. The viewer names its session in
 * the X-TailRemote-Session header (the host has one clipboard per VM, not one per machine).
 * GET returns the guest's copied text; POST {text} / {html,text} makes text available to paste in
 * the guest. Needs the D-Bus display plus a guest vdagent (see README).
 */
static bool session_display(tr_host_t *host, const tailhttp_req_t *req, char *out, size_t cap) {
    char owner[64];
    tr_host_get_caller_ip(host, req, false, owner, sizeof(owner));
    const char *sid = tailhttp_header(req, "X-TailRemote-Session");
    int matches = 0;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (!s || strcmp(s->owner, owner) != 0) continue;
        if (sid && sid[0]) {
            if (strcmp(s->id, sid) == 0) {
                snprintf(out, cap, "%s", s->display_id);
                matches = 1;
                break;
            }
        } else if (atomic_load(&s->connected)) {
            /* Older viewers send no header: unambiguous only with a single live session. */
            snprintf(out, cap, "%s", s->display_id);
            matches++;
        }
    }
    pthread_mutex_unlock(&host->mu);
    return matches == 1;
}

void tr_host_handle_clipboard(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char display_id[64];
    if (!session_display(host, req, display_id, sizeof(display_id))) {
        tailhttp_send_error(conn, 409, "No active session to take the clipboard from.", "no-session", false);
        return;
    }
    tr_vm_conn_t *vm = tr_vm_acquire(display_id);
    if (!vm || !tr_vm_has_clipboard(vm)) {
        if (vm) tr_vm_release(vm);
        tailhttp_send_error(conn, 501,
                            "Clipboard for this VM needs the D-Bus display with clipboard=vnc and a guest agent.",
                            "unsupported", false);
        return;
    }
    if (strcmp(req->method, "GET") == 0) {
        char *text = tr_vm_clipboard_get(vm);
        tr_vm_release(vm);
        tr_jb_t jb;
        tr_jb_init(&jb, (text ? strlen(text) : 0) + 32);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "text", text ? text : "");
        tr_jb_obj_end(&jb);
        free(text);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }
    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    const tr_jv_t *jtext = tr_jv_get(body, "text");
    if (!tr_jv_is_obj(body) || !tr_jv_is_str(jtext)) {
        /* Files and images cannot be handed to a guest without a guest-side transfer channel. */
        tr_json_free(body);
        tr_vm_release(vm);
        tailhttp_send_error(conn, 501, "Only text can be pasted into VMs.", "unsupported", false);
        return;
    }
    const char *text = tr_jv_str(jtext, "");
    int rc = tr_vm_clipboard_set(vm, text, strlen(text));
    tr_json_free(body);
    tr_vm_release(vm);
    if (rc != 0) {
        tailhttp_send_error(conn, 400, "Clipboard write failed.", NULL, false);
        return;
    }
    tailhttp_send_json(conn, 200, "{}", 2, NULL);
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
