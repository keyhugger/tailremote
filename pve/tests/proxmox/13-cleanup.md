# 13 — Cleanup and final report

**Changes anything:** reverts the test settings. **Needs OK** for each change.

## Steps

1. **Needs OK.** Remove the test-only settings and restart the agent:

   ```bash
   sed -i '/^TR_DAMAGE_VERIFY=/d;/^TR_PVE_NO_DAMAGE=/d' /etc/default/tailremote-pve && systemctl restart tailremote-pve && systemctl is-active tailremote-pve
   ```

   ```bash
   grep -v -- '--token' /etc/default/tailremote-pve
   ```

2. Ask the user whether `DBUS_VM` should keep audio and clipboard (recommended if they
   worked) or go back to its previous config. To restore (**Needs OK**, restarts the VM):

   ```bash
   qm shutdown DBUS_VM --timeout 180; cp /root/DBUS_VM.conf.before-tailremote-test /etc/pve/qemu-server/DBUS_VM.conf && qm start DBUS_VM
   ```

   Tell the user the backup stays at `/root/DBUS_VM.conf.before-tailremote-test`.

3. Ask whether to delete the copied package file:

   ```bash
   rm -i /root/tailremote-pve_0.3.3~*_amd64.deb
   ```

4. Save the redacted agent journal into the report folder (README, "Report"), finish
   `results/report-YYYYMMDD.md`, and give the user its path. Check the report and journal
   contain no token:

   ```bash
   grep -n -i -E 'token=[0-9a-f]{16}|--token [0-9a-f]{16}' results/* || echo "no tokens found"
   ```
