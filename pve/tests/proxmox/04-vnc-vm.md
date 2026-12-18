# 04 — VM over VNC (tier 0, no VM changes)

**Changes anything:** no.

## Why

Tier 0 works with every VM exactly as Proxmox starts it: the agent asks QEMU for a private
VNC connection through QMP, without passwords and without touching the VM's config. QEMU's VNC
server refreshes at about 30 Hz, so up to 30 fps is expected.

## Steps

1. Record the VM's config fingerprint before (on the node):

   ```bash
   qm config VNC_VM | md5sum
   ```

2. Measure with the browser probe (on the workstation, from this directory):

   ```bash
   node viewer_probe.mjs "http://NODE_IP:PORT/?token=$TOKEN" --display vm-VNC_VM --seconds 10 --shot results/04-vnc.png
   ```

3. **[HUMAN]** Open `http://NODE_IP:PORT/display/vm-VNC_VM?token=…` in a desktop browser
   (Chrome, Edge or Firefox). Ask the user:
   - "Does the VM's screen appear within about two seconds, and does it look right?"
   - "Can you type and use the mouse in the VM? Try a shifted character like `@` or `:` in a
     text field."
   - "With the viewer still open, open the VM's console in the Proxmox web UI. Do both keep
     working?"

4. Close the viewer and check the config is unchanged:

   ```bash
   qm config VNC_VM | md5sum
   ```

## Expected

- Probe: `firstFrameMs` under ~2000, `session.encoder` is `x264_h264` (or a hardware encoder),
  `agentEncodedFps` and `browserPresentedFps` up to ~30 while the screen changes (a static
  screen sends far fewer frames; that is expected).
- Typing works, including shifted characters; the mouse lands where the pointer is.
- The Proxmox console and the viewer work at the same time.
- Both fingerprints are identical.

## Record

The probe JSON, the screenshot path, the user's answers, and both fingerprints.

## If it fails

```bash
journalctl -u tailremote-pve --since '-10min' --no-pager | grep -E 'VNC_VM|\[vm\]|\[rfb\]|error' | tail -30
```
