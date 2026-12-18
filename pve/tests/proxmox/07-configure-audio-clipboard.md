# 07 — Configure audio and clipboard on the test VM

**Changes anything:** yes. It changes `DBUS_VM`'s config and stops/starts that VM.
**Needs OK:** the user must agree to the config change and to a full stop/start of `DBUS_VM`
(the guest shuts down; save open work first).

## Why

Clipboard and audio use QEMU's own D-Bus interfaces:
- **Clipboard:** QEMU's vdagent channel, which Proxmox adds with `clipboard=vnc`, plus a SPICE
  vdagent inside Windows (part of the virtio-win guest tools).
- **Audio:** a sound card on QEMU's D-Bus audio backend. Proxmox's `audio0` option can't
  select that backend, so it goes into `args`.

## Steps

1. Back up the current config (on the node):

   ```bash
   cp /etc/pve/qemu-server/DBUS_VM.conf /root/DBUS_VM.conf.before-tailremote-test && qm config DBUS_VM | grep -E '^(machine|vga|args|audio0|agent|ostype):'
   ```

2. Choose the HDA controller: `ich9-intel-hda` if `machine` contains `q35`, otherwise
   `intel-hda`. Below, `HDA` stands for that choice.

3. Check `args`. If it contains anything besides `-display dbus,p2p=yes`, keep those parts:
   put them in front of the new value in step 5, and ask the user if unsure.

4. **Needs OK.** Clipboard channel, and remove a Proxmox-managed sound card if any (otherwise
   the VM gets two):

   ```bash
   qm set DBUS_VM --vga virtio,clipboard=vnc --delete audio0
   ```

   If `vga` currently names another adapter (e.g. `qxl`, `std`), tell the user first:
   switching to `virtio` needs the virtio-win GPU driver in Windows.

5. **Needs OK.** Sound card on the D-Bus backend, together with the D-Bus display:

   ```bash
   qm set DBUS_VM --args '-audiodev dbus,id=snd0 -device HDA,id=snd -device hda-duplex,audiodev=snd0,mixer=off -display dbus,p2p=yes,audiodev=snd0'
   ```

6. **Needs OK.** Full stop and start (a reboot inside Windows doesn't apply QEMU changes).
   Prefer a clean shutdown:

   ```bash
   qm shutdown DBUS_VM --timeout 180 && qm start DBUS_VM
   ```

7. Check QEMU's command line and the agent's connection (wait until Windows has booted, then
   open the viewer once):

   ```bash
   qm showcmd DBUS_VM --pretty | grep -E 'audiodev|hda|vdagent|virtserialport|display'
   ```

   ```bash
   journalctl -u tailremote-pve --since '-10min' --no-pager | grep -E 'vm-DBUS_VM.*connected|\[qdbus\]' | tail -5
   ```

8. **[HUMAN]** Ask the user to check inside Windows:
   - "In Device Manager, is there a 'High Definition Audio Device' without a warning icon?"
   - "Is the SPICE agent installed? In services.msc, is 'Spice Agent' (or 'spice-agent')
     running? If not, install the virtio-win guest tools (virtio-win-guest-tools.exe from the
     virtio-win ISO) and reboot Windows."

## Expected

- `showcmd` shows `-audiodev dbus,id=snd0`, the HDA device, `hda-duplex`, a `qemu-vdagent`
  chardev with `clipboard=on` plus `virtserialport ... com.redhat.spice.0`, and
  `-display dbus,p2p=yes,audiodev=snd0`.
- The agent log shows `connected via QEMU D-Bus display (...), audio, clipboard`.
- Windows has the HDA device and a running SPICE agent.

## Record

All outputs and the user's answers. If the VM didn't start, record `qm start`'s error verbatim.

## If it fails

To roll back at once (**Needs OK**, restarts the VM):

```bash
qm shutdown DBUS_VM --timeout 180; cp /root/DBUS_VM.conf.before-tailremote-test /etc/pve/qemu-server/DBUS_VM.conf && qm start DBUS_VM
```
