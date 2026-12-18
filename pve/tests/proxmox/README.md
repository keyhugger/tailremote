# tailremote-pve field tests on a real Proxmox node

Instructions for an agent (or a person) testing `tailremote-pve` 0.3.3 or later on a real
Proxmox VE node. Everything here was verified only against QEMU 8.2 test VMs in CI. These tests cover
what that couldn't: real Proxmox, real QEMU 9/10, real Windows guests, real networks.

Work through the files in order. Each one says what it tests, which commands to run and where,
what counts as a pass, and what to record.

| # | File | Changes anything? |
|---|---|---|
| 01 | [01-environment-survey.md](01-environment-survey.md) | no |
| 02 | [02-install-and-service.md](02-install-and-service.md) | installs the package, (re)starts the agent service |
| 03 | [03-discovery.md](03-discovery.md) | no |
| 04 | [04-vnc-vm.md](04-vnc-vm.md) | no |
| 05 | [05-dbus-video.md](05-dbus-video.md) | no (guest resolution, through the viewer) |
| 06 | [06-picture-correctness.md](06-picture-correctness.md) | no |
| 07 | [07-configure-audio-clipboard.md](07-configure-audio-clipboard.md) | **changes one VM's config and restarts that VM** |
| 08 | [08-audio.md](08-audio.md) | no |
| 09 | [09-clipboard.md](09-clipboard.md) | no |
| 10 | [10-cpu-usage.md](10-cpu-usage.md) | restarts the agent service |
| 11 | [11-resilience.md](11-resilience.md) | **resets and restarts the test VM**, restarts the agent |
| 12 | [12-network-and-security.md](12-network-and-security.md) | may change the agent's listen address |
| 13 | [13-cleanup.md](13-cleanup.md) | reverts test settings |

## Rules for the testing agent

This runs on a **production hypervisor**. Other people's VMs may be running on it.

1. **Confirm with the user before every step marked "Needs OK"**: say exactly what will happen
   (e.g. "this stops VM 251 `win10-vdi1` for about a minute") and wait for a yes. A yes covers
   that one step only.
2. Run only the commands given here, plus read-only diagnostics (`journalctl`, `qm config`,
   `cat`, `ss`, `ps`). Never run `apt upgrade`. Never change, stop or restart VMs other than
   the test VM, and never edit files under `/etc/pve` other than the test VM's config, and
   only in test 07.
3. **The agent's token grants console access to every VM on the node.** Never print it,
   paste it into the report, or put it in a command line other people can see in `ps`. The
   commands below read it into a shell variable. Redact `--token …` and `token=…` in
   anything you copy into the report.
4. Steps marked **[HUMAN]** need someone looking at the screen or using the guest. Ask the user
   the exact question given, and record the answer verbatim. If you can drive a real
   browser yourself, do it, but still ask the user to confirm what they see in the guest.
5. If a step fails, run that file's "If it fails" diagnostics, record them, and go on with
   the next test unless the failure blocks it.
6. Don't commit or push anything. Write the report to `results/` (ignored by git).

## Placeholders

Agree on these values with the user first and substitute them everywhere:

| Placeholder | Meaning | Example |
|---|---|---|
| `NODE` | SSH target for the Proxmox node, as root | `root@elektra` |
| `NODE_IP` | Address the browser uses to reach the node | `192.168.1.10` |
| `PORT` | Agent port | `7444` (default) |
| `DBUS_VM` | VM id with the D-Bus display (Windows desktop) | `251` (`win10-vdi1`) |
| `VNC_VM` | A running VM *without* the D-Bus display | `106` |
| `NODISPLAY_VM` | A running VM with `vga: serial0` | `212` |

Commands are marked **on the node** (run via `ssh NODE`, or in a root shell there) or **on
the workstation** (the machine with this git clone and a browser).

## Workstation setup (once)

The browser probe (`viewer_probe.mjs`) opens the real web viewer in Chromium and reports what
the browser actually received: first-frame time, decoded size, presented fps, the agent's
encoded fps, the encoder, and optionally the audio level/frequency and a screenshot. It needs
Node 18+.

On the workstation, from this directory:

```bash
npm init -y >/dev/null && npm install playwright && npx playwright install chromium
```

Read the token into a variable (never echo it):

```bash
TOKEN=$(ssh NODE "sed -n 's/.*--token \([^ \"]*\).*/\1/p' /etc/default/tailremote-pve")
```

```bash
[ -n "$TOKEN" ] && echo "token loaded (${#TOKEN} chars)"
```

The viewer URL is then `http://NODE_IP:PORT/?token=$TOKEN`. A specific VM opens at
`http://NODE_IP:PORT/display/vm-<id>?token=$TOKEN`.

## Report

Create `results/report-YYYYMMDD.md` from this template and fill it as you go:

```markdown
# tailremote-pve field test report

- Date:
- Node: (hostname, CPU model, cores, RAM, GPU yes/no)
- Proxmox VE: (pveversion)   QEMU: (kvm --version)   Debian codename:
- Package: (dpkg-query -W tailremote-pve)
- Viewer: (browser + version, OS, how connected: LAN / VPN / SSH tunnel)

| Test | Result | Key numbers / notes |
|---|---|---|
| 01 Environment | | |
| 02 Install | | |
| 03 Discovery | | |
| 04 VNC VM | | |
| 05 D-Bus video | | |
| 06 Picture correctness | | |
| 07 Configure audio/clipboard | | |
| 08 Audio | | |
| 09 Clipboard | | |
| 10 CPU usage | | |
| 11 Resilience | | |
| 12 Network/security | | |
| 13 Cleanup | | |

Result: PASS, FAIL, PARTIAL or SKIPPED (say why).

## 01 Environment
(commands, trimmed outputs, observations, [HUMAN] answers)
...
```

At the end, also attach the agent log for the test period:

```bash
ssh NODE "journalctl -u tailremote-pve --since '-3h' --no-pager" | sed -E 's/(--token |token=)[^ \"&]+/\1REDACTED/g' > results/agent-journal.txt
```
