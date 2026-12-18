# 06 — Picture correctness (changed-region updates)

**Changes anything:** no. Needs `TR_DAMAGE_VERIFY=1` from test 02.

## Why

Since 0.3.2 the agent copies and converts only the screen rows that changed. If a change were
ever missed, part of the picture would go stale: a window ghost, a frozen clock, cursor
trails. With `TR_DAMAGE_VERIFY=1`, the agent compares every partial update with a full one and
logs `damage mismatch` on any difference, so a single wrong row shows up in the log even if
nobody spots it on screen.

## Steps

1. Note the time, then check verification is active (on the node):

   ```bash
   date; tr '\0' '\n' < /proc/$(pidof tailremote-pve)/environ | grep '^TR_'
   ```

2. **[HUMAN]** With the viewer open on `DBUS_VM` in a desktop browser, ask the user to spend
   about five minutes on:
   - dragging and resizing windows, minimising and restoring them;
   - scrolling a long web page or document quickly, both directions;
   - playing a video in the guest, windowed and full screen;
   - moving the mouse quickly over text, the taskbar and window edges; hovering buttons;
   - opening the Start menu, Alt+Tab, Win+D;
   - locking the screen (Win+L) and logging back in;
   - choosing **Match my screen** in the viewer, then resizing the browser window.

   Then ask: "Did you see anything that didn't update: leftover window outlines, stale text,
   pointer trails, blocks of old picture?"

3. Repeat step 2 for one or two minutes on `VNC_VM` (VNC path).

4. Check the log (on the node):

   ```bash
   journalctl -u tailremote-pve --since '-20min' --no-pager | grep -c 'damage mismatch'
   ```

   ```bash
   journalctl -u tailremote-pve --since '-20min' --no-pager | grep 'damage mismatch' | head -5
   ```

## Expected

- Step 1 prints `TR_DAMAGE_VERIFY=1`. If not, the service wasn't restarted after test 02.
- Zero `damage mismatch` lines, and the user saw nothing stale.

## Record

The mismatch count (and the first lines if any), the user's answer, and roughly what they did.

## If it fails

Any mismatch is a bug: record the first 20 lines and what was happening on screen at that
moment. To tell whether the new path is to blame, the user can add `TR_PVE_NO_DAMAGE=1` to
`/etc/default/tailremote-pve` and restart the service (**Needs OK**). With it, the agent copies
whole frames. If the problem disappears, it's the changed-region path. Remove the line again
afterwards.
