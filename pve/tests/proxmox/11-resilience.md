# 11 — Resilience: reboots, resets, restarts, several viewers

**Changes anything:** reboots and resets `DBUS_VM`, restarts the agent.
**Needs OK** for each disruptive step (they're marked).

## Why

VMs reboot, get reset, are stopped and started. The agent restarts. Several people can watch
the same VM. The stream should follow all of this without the agent needing a restart.

## Steps

For each step, the user keeps the viewer open on `DBUS_VM` in a desktop browser.
**[HUMAN]** After each step, ask: "Did the picture come back by itself? How long did it take?
Did you have to reload the page?"

1. **Needs OK.** Reboot from inside Windows (Start → Restart). The viewer should show the
   firmware/boot screens and the login screen.

2. **Needs OK.** Hard reset from the node:

   ```bash
   qm reset DBUS_VM
   ```

3. **Needs OK.** Full stop and start (the VM is off for a while):

   ```bash
   qm shutdown DBUS_VM --timeout 180 && sleep 20 && qm start DBUS_VM
   ```

4. **Needs OK.** Restart the agent while the viewer is open:

   ```bash
   systemctl restart tailremote-pve
   ```

5. Two viewers on the same VM: the user opens a second browser (or a second machine) on
   `DBUS_VM`. Ask: "Do both show live video? Does input from either reach the VM?" Measure
   the agent's CPU with `agentcpu` from test 10 while the user drags a window.

6. Switching VMs: in the viewer's display menu, switch between `vm-VNC_VM` and `vm-DBUS_VM`
   a few times. Ask: "Does each switch show the right VM within a couple of seconds? Does
   the sound only play for the Windows VM?"

7. Proxmox console in parallel: the user opens `DBUS_VM`'s console in the Proxmox web UI
   while the viewer is open. Ask: "Do both work at the same time?" (With the D-Bus display,
   Proxmox's noVNC console still uses QEMU's VNC server.)

8. Optional, only in a cluster, and only if the user wants it (**Needs OK**): live-migrate
   `DBUS_VM` to another node. Expected: the session ends. The VM can be viewed again only
   through an agent on the target node.

After all steps (on the node):

```bash
journalctl -u tailremote-pve --since '-60min' --no-pager | grep -E '\[vm\]|error|crash|abort' | tail -40
```

```bash
systemctl show tailremote-pve -p NRestarts -p ActiveEnterTimestamp
```

## Expected

- Steps 1–3: the picture returns by itself within a few seconds of QEMU showing something.
  The log shows `connection lost, reconnecting` and then `connected via ...` again.
- Step 4: the viewer reconnects by itself, or after one reload.
- Steps 5–7 work. `NRestarts=0`: the agent never crashed (step 4's restart doesn't count
  as one).

## Record

The user's answers for each step with timings, the log lines, and `NRestarts`.
