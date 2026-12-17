/*
 * Desktop-only integrations of the Linux host that have no meaning on a hypervisor node.
 * Linked in place of Omarchy notifications/theme, sleep inhibit, Wayland drag-and-drop and the
 * upstream update checker. (VM audio lives in vm_audio.c.)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_omarchy.h"
#include "tr_wayland_dnd.h"
#include "host/tr_update.h"

#include <string.h>

int tr_omarchy_notify(const char *title, const char *body) {
    (void)title;
    (void)body;
    return -1;
}

bool tr_omarchy_read_theme(tr_omarchy_theme_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    return false;
}

void tr_sleep_inhibit_init(tr_sleep_inhibit_t *inh) {
    if (inh) {
        inh->pid = -1;
        inh->pipe_fd = -1;
    }
}
void tr_sleep_inhibit_set(tr_sleep_inhibit_t *inh, bool active) {
    (void)inh;
    (void)active;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y, const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    (void)norm_x; (void)norm_y; (void)display_id; (void)uri_list; (void)uri_len;
    return TR_WL_DND_UNAVAILABLE;
}

/* This fork does not take updates from the upstream release feed. */
bool tr_update_fetch(const char *current_version, const atomic_bool *stop_flag, tr_update_info_t *out) {
    (void)current_version;
    (void)stop_flag;
    if (out) memset(out, 0, sizeof(*out));
    return false;
}
