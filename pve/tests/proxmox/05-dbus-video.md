# 05 — Windows VM over the D-Bus display (tier 1): video, resize, cursor

**Changes anything:** only the guest's screen resolution, through the viewer.

## Why

Tier 1 is the fast path: QEMU pushes frames as the guest draws them, up to 60 fps, the guest
can be resized to the viewer, and the guest's hardware cursor is drawn into the stream. Three
parts haven't run against real Proxmox yet:
- QEMU 9/10's **shared-memory scanouts**: the log line in step 1 says which path is in use.
- A real Windows guest's cursor.
- Resizing a real virtio-gpu Windows driver.

## Steps

1. Open a viewer once so the agent connects, then read the connection log (on the node):

   ```bash
   journalctl -u tailremote-pve --since '-10min' --no-pager | grep -E 'vm-DBUS_VM|\[qdbus\]|\[x264\]' | tail -20
   ```

2. Static desktop (on the workstation):

   ```bash
   node viewer_probe.mjs "http://NODE_IP:PORT/?token=$TOKEN" --display vm-DBUS_VM --seconds 10 --shot results/05-static.png
   ```

3. **[HUMAN]** Ask the user to drag a window around continuously in the guest (or play a
   video in the guest at full screen) and keep going for about 20 seconds. Once they start,
   run:

   ```bash
   node viewer_probe.mjs "http://NODE_IP:PORT/?token=$TOKEN" --display vm-DBUS_VM --seconds 12 --shot results/05-motion.png
   ```

4. **[HUMAN]** In a desktop browser, open `http://NODE_IP:PORT/display/vm-DBUS_VM?token=…`
   and ask:
   - "Does moving windows and scrolling look smooth? Any stutter, tearing or blur that
     doesn't clear up within a second?"
   - "Move the mouse over the VM. Do you see exactly one pointer, and does it change shape over
     text fields and window edges?"
   - "Open the display menu in the viewer's toolbar and choose **Match my screen**. Does the
     Windows resolution change to fit the browser window, and does the picture stay sharp?"
     (Windows needs the virtio-win GPU driver for this; if the option is missing or nothing
     happens, record that.)
   - "Type a sentence with shifted characters and umlauts in Notepad. Does it arrive
     correctly?"

5. After the resize, check the new size on the node:

   ```bash
   tailremote-pve list | grep vm-DBUS_VM
   ```

## Expected

- Step 1 shows `connected via QEMU D-Bus display (...)` and a `[qdbus] ... scanout` line:
  `shared-memory (QEMU >= 9)` on QEMU 9/10, `inline` on QEMU 8. It also shows an `[x264]` line
  naming the preset and `RGB->YUV: avx2` (or `sse2`).
- Static: few frames per second (the agent only sends changes plus a 4 Hz keep-alive).
- Motion: `agentEncodedFps` and `browserPresentedFps` near 60 (at least 40) while windows
  move, `session.fps` 60.
- One pointer, correct shapes; resize follows the browser; typing correct.

## Record

Step 1 log lines, both probe JSONs and screenshots, the user's answers, and the size after
resizing.

## If it fails

```bash
journalctl -u tailremote-pve --since '-15min' --no-pager | grep -E '\[vm\]|\[qdbus\]|error|failed' | tail -40
```

```bash
qm showcmd DBUS_VM --pretty | grep -E 'display|vga|virtio-gpu|qxl'
```
