#include "keymap.h"

#include <stddef.h>
#include <string.h>

typedef struct {
    const char *code;
    uint16_t xt;
    uint32_t keysym;
} key_entry_t;

/* DOM code -> XT (QEMU qnum) + fallback X11 keysym. Values follow QEMU's keycodemapdb. */
static const key_entry_t k_keys[] = {
    { "Escape", 0x01, 0xff1b },
    { "Minus", 0x0c, '-' },
    { "Equal", 0x0d, '=' },
    { "Backspace", 0x0e, 0xff08 },
    { "Tab", 0x0f, 0xff09 },
    { "BracketLeft", 0x1a, '[' },
    { "BracketRight", 0x1b, ']' },
    { "Enter", 0x1c, 0xff0d },
    { "ControlLeft", 0x1d, 0xffe3 },
    { "Semicolon", 0x27, ';' },
    { "Quote", 0x28, '\'' },
    { "Backquote", 0x29, '`' },
    { "ShiftLeft", 0x2a, 0xffe1 },
    { "Backslash", 0x2b, '\\' },
    { "Comma", 0x33, ',' },
    { "Period", 0x34, '.' },
    { "Slash", 0x35, '/' },
    { "ShiftRight", 0x36, 0xffe2 },
    { "NumpadMultiply", 0x37, 0xffaa },
    { "AltLeft", 0x38, 0xffe9 },
    { "Space", 0x39, ' ' },
    { "CapsLock", 0x3a, 0xffe5 },
    { "F1", 0x3b, 0xffbe }, { "F2", 0x3c, 0xffbf }, { "F3", 0x3d, 0xffc0 },
    { "F4", 0x3e, 0xffc1 }, { "F5", 0x3f, 0xffc2 }, { "F6", 0x40, 0xffc3 },
    { "F7", 0x41, 0xffc4 }, { "F8", 0x42, 0xffc5 }, { "F9", 0x43, 0xffc6 },
    { "F10", 0x44, 0xffc7 },
    { "NumLock", 0x45, 0xff7f },
    { "ScrollLock", 0x46, 0xff14 },
    { "Numpad7", 0x47, 0xffb7 }, { "Numpad8", 0x48, 0xffb8 }, { "Numpad9", 0x49, 0xffb9 },
    { "NumpadSubtract", 0x4a, 0xffad },
    { "Numpad4", 0x4b, 0xffb4 }, { "Numpad5", 0x4c, 0xffb5 }, { "Numpad6", 0x4d, 0xffb6 },
    { "NumpadAdd", 0x4e, 0xffab },
    { "Numpad1", 0x4f, 0xffb1 }, { "Numpad2", 0x50, 0xffb2 }, { "Numpad3", 0x51, 0xffb3 },
    { "Numpad0", 0x52, 0xffb0 },
    { "NumpadDecimal", 0x53, 0xffae },
    { "IntlBackslash", 0x56, '<' },
    { "F11", 0x57, 0xffc8 },
    { "F12", 0x58, 0xffc9 },
    { "NumpadEqual", 0x59, 0xffbd },
    { "F13", 0x64, 0xffca }, { "F14", 0x65, 0xffcb }, { "F15", 0x66, 0xffcc },
    { "F16", 0x67, 0xffcd }, { "F17", 0x68, 0xffce }, { "F18", 0x69, 0xffcf },
    { "F19", 0x6a, 0xffd0 }, { "F20", 0x6b, 0xffd1 }, { "F21", 0x6c, 0xffd2 },
    { "F22", 0x6d, 0xffd3 }, { "F23", 0x6e, 0xffd4 }, { "F24", 0x76, 0xffd5 },
    { "KanaMode", 0x70, 0xff2d },
    { "IntlRo", 0x73, 0 },
    { "Convert", 0x79, 0xff23 },
    { "NonConvert", 0x7b, 0xff22 },
    { "IntlYen", 0x7d, 0 },
    { "NumpadComma", 0x7e, 0xffac },
    { "Lang2", 0xf1, 0 },
    { "Lang1", 0xf2, 0 },
    /* E0-prefixed keys */
    { "MediaTrackPrevious", 0x90, 0 },
    { "MediaTrackNext", 0x99, 0 },
    { "NumpadEnter", 0x9c, 0xff8d },
    { "ControlRight", 0x9d, 0xffe4 },
    { "AudioVolumeMute", 0xa0, 0 },
    { "LaunchApp2", 0xa1, 0 },
    { "MediaPlayPause", 0xa2, 0 },
    { "MediaStop", 0xa4, 0 },
    { "AudioVolumeDown", 0xae, 0 },
    { "AudioVolumeUp", 0xb0, 0 },
    { "BrowserHome", 0xb2, 0 },
    { "NumpadDivide", 0xb5, 0xffaf },
    { "PrintScreen", 0xb7, 0xff61 },
    { "AltRight", 0xb8, 0xffea },
    { "Pause", 0xc6, 0xff13 },
    { "Home", 0xc7, 0xff50 },
    { "ArrowUp", 0xc8, 0xff52 },
    { "PageUp", 0xc9, 0xff55 },
    { "ArrowLeft", 0xcb, 0xff51 },
    { "ArrowRight", 0xcd, 0xff53 },
    { "End", 0xcf, 0xff57 },
    { "ArrowDown", 0xd0, 0xff54 },
    { "PageDown", 0xd1, 0xff56 },
    { "Insert", 0xd2, 0xff63 },
    { "Delete", 0xd3, 0xffff },
    { "MetaLeft", 0xdb, 0xffeb },
    { "OSLeft", 0xdb, 0xffeb },
    { "MetaRight", 0xdc, 0xffec },
    { "OSRight", 0xdc, 0xffec },
    { "ContextMenu", 0xdd, 0xff67 },
    { "Power", 0xde, 0 },
    { "Sleep", 0xdf, 0 },
    { "WakeUp", 0xe3, 0 },
    { "BrowserSearch", 0xe5, 0 },
    { "BrowserFavorites", 0xe6, 0 },
    { "BrowserRefresh", 0xe7, 0 },
    { "BrowserStop", 0xe8, 0 },
    { "BrowserForward", 0xe9, 0 },
    { "BrowserBack", 0xea, 0 },
    { "LaunchApp1", 0xeb, 0 },
    { "LaunchMail", 0xec, 0 },
    { "MediaSelect", 0xed, 0 },
};

bool tr_pve_keymap_lookup(const char *code, uint32_t *xt, uint32_t *keysym) {
    if (!code || !code[0]) return false;
    uint32_t x = 0, k = 0;
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        /* QWERTY rows: Q..P = 0x10.., A..L = 0x1e.., Z..M = 0x2c.. */
        static const uint8_t k_letters[26] = {
            0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
            0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c,
        };
        x = k_letters[code[3] - 'A'];
        k = (uint32_t)('a' + (code[3] - 'A'));
    } else if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        x = code[5] == '0' ? 0x0b : (uint32_t)(0x02 + (code[5] - '1'));
        k = (uint32_t)code[5];
    } else {
        for (size_t i = 0; i < sizeof(k_keys) / sizeof(k_keys[0]); ++i) {
            if (strcmp(k_keys[i].code, code) == 0) {
                x = k_keys[i].xt;
                k = k_keys[i].keysym;
                break;
            }
        }
    }
    if (x == 0) return false;
    if (xt) *xt = x;
    if (keysym) *keysym = k;
    return true;
}
