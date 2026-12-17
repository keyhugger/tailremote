#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Map a DOM KeyboardEvent.code (as sent by web/input.js) to:
 *   xt     - QEMU "qnum" / XT scancode as used by the QEMU Extended Key Event
 *            (E0-prefixed keys encoded as 0x80 | code). Layout independent.
 *   keysym - X11 keysym for the unshifted key, used only as a fallback for VNC servers
 *            without the QEMU extension.
 * Returns false for unknown codes.
 */
bool tr_pve_keymap_lookup(const char *dom_code, uint32_t *xt, uint32_t *keysym);
