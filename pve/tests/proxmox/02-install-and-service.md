# 02 — Install or upgrade the package and start the agent

**Changes anything:** installs `tailremote-pve` 0.3.3 and (re)starts its service.
**Needs OK:** restarting the service closes any open viewer sessions.

## Why

Checks that the package installs cleanly with Proxmox's own Debian archive, keeps an existing
configuration on upgrade, and starts with the expected encoder. It also turns on frame
verification for tests 05–09.

## Steps

1. Pick the package for the node's Debian release (test 01, `VERSION_CODENAME`):
   `bookworm` = Proxmox VE 8, `trixie` = Proxmox VE 9. The `.deb` files aren't in git: ask
   the user where they saved them (`tailremote-pve_0.3.3~git…-1~bookworm_amd64.deb` /
   `…~trixie_amd64.deb`, with `SHA256SUMS.txt`). Check the checksum, then copy (on the
   workstation, in that folder):

   ```bash
   sha256sum -c SHA256SUMS.txt --ignore-missing
   ```

   ```bash
   scp tailremote-pve_0.3.3~*~bookworm_amd64.deb NODE:/root/
   ```

   (Alternatively, build them from this clone on a Debian machine of the same release with
   `pve/packaging/build-deb.sh`.)

2. On the node, install (also upgrades an older version in place):

   ```bash
   apt install -y /root/tailremote-pve_0.3.3~*_amd64.deb
   ```

   Record the full output. A fresh install prints `tailremote-pve installed (not started)`.

3. Check the configuration file without revealing the token:

   ```bash
   stat -c '%a %U:%G %n' /etc/default/tailremote-pve; grep -c -- '--token ' /etc/default/tailremote-pve
   ```

   ```bash
   grep -v -- '--token' /etc/default/tailremote-pve
   ```

   Expected: mode `600 root:root`, one token line. On an upgrade the user's existing
   arguments (e.g. `--listen`, `--port`) must still be there.

4. Turn on frame verification for the following tests. With it, the agent checks every
   partially updated frame against a full one and logs `damage mismatch` on any difference.
   It costs extra CPU; test 10 turns it off again.

   ```bash
   grep -q '^TR_DAMAGE_VERIFY=' /etc/default/tailremote-pve || echo 'TR_DAMAGE_VERIFY=1' >> /etc/default/tailremote-pve
   ```

5. **Needs OK.** Start (or restart) the service:

   ```bash
   systemctl enable tailremote-pve && systemctl restart tailremote-pve && sleep 2 && systemctl is-active tailremote-pve
   ```

6. Check version and startup log:

   ```bash
   tailremote-pve --version
   ```

   ```bash
   journalctl -u tailremote-pve -b --no-pager -n 30 | sed -E 's/(--token |token=)[^ "&]+/\1REDACTED/g'
   ```

## Expected

- `active`; version `0.3.3~git…`.
- The log shows `tailremote-pve 0.3.3 running`, an `Encoder:` line (`x264` on a node without
  a GPU; NVENC/VA-API if one is usable), a `Listening:` line, and `VMs: N streamable`.
- No errors.

## Record

Install output, the redacted log, and which encoder was picked.

## If it fails

```bash
systemctl status tailremote-pve --no-pager -l | sed -E 's/(--token |token=)[^ "&]+/\1REDACTED/g'
```

```bash
apt-cache policy libx264-164 libx264-155 libglib2.0-0 libglib2.0-0t64 2>/dev/null | grep -E '^[a-z]|Installed'
```
