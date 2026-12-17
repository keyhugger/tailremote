# tailremote-pve — agentless VM streaming for Proxmox VE (phase 1)

`tailremote-pve` runs on a Proxmox node and streams **any running VM** to a browser:
BIOS/UEFI screens, OS installers, Windows, Linux, BSD, recovery consoles. Nothing is
installed in the guest. It reads each VM's display at the hypervisor and sends it to the
**unchanged TailRemote web viewer** as hardware or software H.264 over WebRTC. Every VM shows
up as a selectable display in the viewer.

This is **tier 0** of the plan in [`docs/design/fork-architecture.md`](../docs/design/fork-architecture.md):
it works with every VM as Proxmox already starts it, with no VM config changes and no restart.

```
 Browser (web/ viewer) ──WebRTC (H.264, DataChannel input)──┐
        │ HTTP: page, /api/offer, token auth                │
        ▼                                                   │
 tailremote-pve (on the node)                               │
   TailRemote Linux host code, reused as-is:                │
   HTTP API · sessions · TailRTC · NVENC / VA-API / x264 ───┘
   + VM backend (this directory):
     vm_capture.c  frames from the VM's VNC framebuffer
     vm_input.c    pointer + QEMU extended key events (scancodes)
     vm.c / qmp.c  Proxmox discovery, QMP add_client, shared reconnecting connections
        │ unix socket, RFB raw encoding (local, never sent over the network)
        ▼
 QEMU (Proxmox qemu-server) VNC server for each VM
```

## How it attaches to a VM

Proxmox starts every VM with `-vnc unix:/var/run/qemu-server/<vmid>.vnc,password=on` and a
QMP socket at `/var/run/qemu-server/<vmid>.qmp`. The agent never uses or changes the VNC
password, because Proxmox rotates it for its own noVNC console tickets. Instead it:

1. connects to the VM's QMP socket for a few milliseconds,
2. passes QEMU one end of a socketpair (`getfd`) and calls
   `add_client protocol=vnc skipauth=true`,
3. disconnects from QMP, since Proxmox's own tools need that socket and QEMU serves one QMP
   client at a time,
4. speaks RFB over its end of the socketpair: 32-bit XRGB raw/CopyRect updates, plus QEMU's
   Extended Key Event for layout-independent scancode input.

The Proxmox web console (noVNC) keeps working next to it. VMs are discovered from running PID
files; names come from `/etc/pve/qemu-server/<vmid>.conf`.

## Build

On the Proxmox node (Debian 12/13 based), or any Debian/Ubuntu box:

```bash
apt install build-essential cmake pkg-config libssl-dev libx264-dev
```

```bash
cmake -S pve -B build-pve -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build build-pve -j
```

```bash
ctest --test-dir build-pve
```

```bash
cmake --install build-pve --prefix /usr
```

The result is one ~0.4 MB binary that depends on libc, OpenSSL 3 and libx264. With a usable
Intel/AMD iGPU (VA-API) or NVIDIA GPU (NVENC) on the node, the existing hardware encoders are
picked first, and HEVC becomes available. x264 is the fallback for GPU-less nodes.

## Use

Run as root, because the QMP sockets are root-only:

```bash
tailremote-pve list
```

```bash
tailremote-pve snapshot 100 /tmp/vm100.ppm
```

```bash
tailremote-pve serve --token "$(openssl rand -hex 24)"
```

`serve` prints a viewer URL such as `http://<node-ip>:7444/?token=...`. Open it in a browser
on the same network and switch between VMs with the viewer's display switcher.

As a service:

```bash
echo 'TAILREMOTE_PVE_ARGS="--token <long-random-token>"' > /etc/default/tailremote-pve
```

```bash
systemctl enable --now tailremote-pve
```

Options: `--port` (default 7444), `--token`, `--web-dir`, `--no-proxmox`, `--run-dir`,
`--conf-dir`, and repeatable `--vm` for plain QEMU/libvirt hosts or extra endpoints:

```bash
tailremote-pve serve --no-proxmox \
  --vm 'id=win11,name=Windows 11,qmp=/run/vms/win11.qmp' \
  --vm 'id=lab,vnc=unix:/run/vms/lab.vnc' \
  --vm 'id=old,vnc=10.0.0.5:5901,password=secret'
```

**Firewall:** viewers need `tcp/7444` (page + signaling) and UDP to the node (WebRTC media on
ephemeral ports).

## Security model (phase 1)

- **LAN only.** Signaling is plain HTTP plus a bearer token, the same as TailRemote's
  Direct Network mode. Keep the port on a management network or VPN. TLS, real users and
  remote access come with the broker (phase 2).
- **Root on the hypervisor.** The token grants console access to every VM on the node,
  including keyboard input. Treat it like Proxmox root credentials.
- **No file transfer.** The desktop host's upload/clipboard/drop endpoints would write
  viewer-supplied files onto the node's filesystem, so the agent refuses them (`501`) without
  reading the body (`src/vm_transfer.c`).
- **No upstream updates.** The desktop host's update check against the upstream project is
  stubbed out.

## What works, measured

Tested against QEMU 8.2 VMs started the way Proxmox's qemu-server starts them
(password-protected VNC unix socket, QMP socket, PID files, `/etc/pve`-style configs) and
viewed in Chromium through the real web viewer. Everything below is automated in
`tests/e2e/run.sh`. **Not yet run on an actual Proxmox node.**

| Check | Result |
|---|---|
| Discovery: running VMs listed with config names; stale sockets ignored | pass |
| First decoded frame after opening the viewer URL | ~0.6 s |
| SeaBIOS: Esc pressed in the browser opens the boot menu (pre-OS input) | pass |
| Linux guest: typed shell command with shifted symbols runs correctly (physical-keyboard Shift events and touch-keyboard modifier flags) | pass |
| VM reset mid-session: stream follows 1024×768 → 720×400 → 1024×768 | pass |
| Sustained motion (guest scrolling, TCG-emulated) | ~24 fps presented = fps encoded (no drops) |
| Agent CPU, 1024×768 scrolling at ~25 fps, x264 | ≤ 27 % of one core (≈ 3 % on a static screen) |
| ASan/UBSan across unit + e2e runs | clean |

Software encoder cost on desktop-like content (`build-pve/bench_pve_x264`, 4 vCPU Xeon @ 2.3 GHz,
CPU time across all encoder threads):

| Stream | Preset | Cores at 30 fps | Bitrate |
|---|---|---|---|
| 1024×768 | superfast | 0.13 | ~3 Mbps |
| 1280×720 | superfast | 0.14 | ~4 Mbps |
| 1920×1080 | superfast | 0.34 | ~5 Mbps |
| 2560×1440 | ultrafast | 0.46 | ~9 Mbps |

Run the benchmark on your own node to size it. Override the preset with `TR_X264_PRESET` and
the thread count with `TR_X264_THREADS`.

## Limits of tier 0 (by design)

- **~30 fps maximum.** QEMU's VNC server refreshes every 30 ms. Sessions are capped to the
  30 fps tier: this keeps the stream at native resolution within browser H.264 levels and
  gives x264 the right per-frame bit budget. 60 fps needs the D-Bus display (tier 1).
- **Extra copy and latency.** Pixels cross a unix socket and are copied once before encoding,
  adding up to one VNC refresh interval (≤ 30 ms) of latency.
- **No audio, no clipboard, no "match my screen" resize.** These need the QEMU D-Bus display
  or guest agents (tier 1).
- **Cursor.** The viewer draws its own pointer. std-VGA guests also draw theirs into the
  framebuffer. Guests with a hardware cursor (e.g. virtio-gpu) may not show theirs in the
  stream; this is not yet tested.
- **Live migration** drops the session; reconnect after the VM lands on the other node.

## Changes to shared code

`tailremote-pve` builds the Linux host sources from `../linux` and replaces only the platform
seams at link time: capture, input, audio, desktop integrations, file transfer, update check.
Shared files changed, each also useful to the desktop host:

- `linux/src/encoder/tr_encoder_x264.c` (new) and `tr_encoder.c`: optional libx264 fallback
  backend (`TAILREMOTE_HAS_X264`), used only when NVENC/VA-API cannot open.
- `linux/src/host/tr_capture_fit.h`, `tr_host_offer.c`, `tr_host_sessions.c`: session fps is
  capped to what the display can refresh (`tr_capture_fit_fps_cap`). Desktops at ≥ 45 Hz are
  unaffected; the existing `test_capture_fit` covers the rule.

## Tests

```bash
ctest --test-dir build-pve
```

```bash
pve/tests/e2e/run.sh build-pve/tailremote-pve
```

The unit tests cover the RFB protocol against a scripted server (QEMU's pseudo-rect-only
updates, CopyRect overlap, resize, cut-text, VNC auth with an independent DES vector,
oversized rects), the keymap, and the x264 backend. The end-to-end suite needs
`qemu-system-x86_64`, Node with Playwright's Chromium, and `apt-get` to fetch a guest kernel
and busybox once. CI runs both (`.github/workflows/ci-checks.yml`, jobs `build-pve` on Debian
bookworm and `pve-e2e`).
