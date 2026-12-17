#include "keymap.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
static void expect(const char *code, uint32_t want_xt, uint32_t want_sym) {
    uint32_t xt = 0, sym = 0;
    bool ok = tr_pve_keymap_lookup(code, &xt, &sym);
    if (!ok || xt != want_xt || sym != want_sym) {
        fprintf(stderr, "FAIL %s: got ok=%d xt=0x%x sym=0x%x, want xt=0x%x sym=0x%x\n", code, ok, xt, sym,
                want_xt, want_sym);
        g_fail = 1;
    }
}

int main(void) {
    expect("KeyA", 0x1e, 'a');
    expect("KeyQ", 0x10, 'q');
    expect("KeyZ", 0x2c, 'z');
    expect("KeyM", 0x32, 'm');
    expect("Digit1", 0x02, '1');
    expect("Digit0", 0x0b, '0');
    expect("Escape", 0x01, 0xff1b);
    expect("Enter", 0x1c, 0xff0d);
    expect("NumpadEnter", 0x9c, 0xff8d);
    expect("ControlRight", 0x9d, 0xffe4);
    expect("AltRight", 0xb8, 0xffea);
    expect("ArrowUp", 0xc8, 0xff52);
    expect("Delete", 0xd3, 0xffff);
    expect("MetaLeft", 0xdb, 0xffeb);
    expect("F12", 0x58, 0xffc9);
    expect("IntlBackslash", 0x56, '<');
    expect("Pause", 0xc6, 0xff13);

    uint32_t xt, sym;
    if (tr_pve_keymap_lookup("NotAKey", &xt, &sym) || tr_pve_keymap_lookup("", &xt, &sym) ||
        tr_pve_keymap_lookup("KeyAA", &xt, &sym) || tr_pve_keymap_lookup(NULL, &xt, &sym)) {
        fprintf(stderr, "FAIL: unknown codes must not map\n");
        g_fail = 1;
    }

    /* All 26 letters map to distinct scancodes. */
    uint8_t seen[256] = { 0 };
    for (char c = 'A'; c <= 'Z'; ++c) {
        char code[5] = { 'K', 'e', 'y', c, 0 };
        if (!tr_pve_keymap_lookup(code, &xt, &sym) || xt > 255 || seen[xt]++) {
            fprintf(stderr, "FAIL: %s duplicate/missing\n", code);
            g_fail = 1;
        }
    }
    if (g_fail) return 1;
    printf("test_keymap: OK\n");
    return 0;
}
