# tailremote-pve — agentless VM streaming for Proxmox VE

`tailremote-pve` runs on a Proxmox node and streams **any running VM** to a browser:
BIOS/UEFI screens, OS installers, Windows, Linux, BSD, recovery consoles. Nothing is
installed in the guest. It reads each VM's display at the hypervisor and sends it to the
**unchanged TailRemote web viewer** as hardware or software H.264 over WebRTC. Every VM shows
up as a selectable display in the viewer.

It reaches each VM in one of two ways, chosen automatically per VM
(see [`docs/design/fork-architecture.md`](../docs/design/fork-architecture.md)):

| | Tier 0: VNC | Tier 1: QEMU D-Bus display |
|---|---|---|
| VM changes | none: every VM as Proxmox starts it | `-display dbus,p2p=yes` (one `qm set`, VM restart) |
| Frame rate | ≤ 30 fps (QEMU's 30 ms VNC refresh) | 60 fps measured (pushed as the guest flushes, virtio-gpu) |
| Resize to the viewer ("Match size") | no | yes (virtio-gpu guests) |
| Guest hardware cursor | not shown | drawn into the stream; viewer hides its own |
| Input | VNC + QEMU scancode extension | QEMU Keyboard/Mouse interfaces (absolute or relative) |
| Clipboard (text, both ways) | no | yes, with `clipboard=vnc` and a vdagent in the guest |
| Audio (guest → viewer) | no | yes, with a sound card on `-audiodev dbus` |

```
 Browser (web/ viewer) ──WebRTC (H.264, DataChannel input)──┐
        │ HTTP: page, /api/offer, token auth                │
        ▼                                                   │
 tailremote-pve (on the node)                               │
   TailRemote Linux host code, reused as-is:                │
   HTTP API · sessions · TailRTC · NVENC / VA-API / x264 ───┘
   + VM backend (this directory):
     vm_capture.c / vm_input.c   frames + input for each VM "display"
     vm.c                        discovery, per-VM transport choice, shared reconnecting connections
     qdbus.c                     tier 1: QEMU D-Bus display client (GLib)
     rfb.c                       tier 0: VNC client
     qmp.c                       transient QMP add_client (no passwords touched)
        │ local unix sockets only (never sent over the network)
        ▼
 QEMU (Proxmox qemu-server) for each VM
```

## How it attaches to a VM

Proxmox starts every VM with `-vnc unix:/var/run/qemu-server/<vmid>.vnc,password=on` and a
QMP socket at `/var/run/qemu-server/<vmid>.qmp`. The agent never uses or changes the VNC
password, because Proxmox rotates it for its own noVNC console tickets. For each connection it:

1. connects to the VM's QMP socket for a few milliseconds,
2. passes QEMU one end of a socketpair (`getfd`) and calls `add_client` with protocol
   `@dbus-display` (tier 1) or, if the VM has no D-Bus display, `vnc` with `skipauth=true`,
3. disconnects from QMP, since Proxmox's own tools need that socket and QEMU serves one QMP
   client at a time,
4. speaks D-Bus or RFB over its end of the socketpair.

On the D-Bus path, a second socketpair is handed to QEMU with `Console.RegisterListener`;
QEMU then calls the agent's Listener object with scanouts (shared memory on QEMU ≥ 9, inline
pixel data on QEMU 7/8), damage updates, and cursor image/position.

The Proxmox web console (noVNC/SPICE) keeps working next to it. VMs are discovered from running
PID files; names come from `/etc/pve/qemu-server/<vmid>.conf`.

## Install (package)

Download the `.deb` for your Proxmox release from the CI run's artifacts
(`tailremote-pve-bookworm` for Proxmox VE 8, `tailremote-pve-trixie` for Proxmox VE 9),
copy it to the node, then:

```bash
apt install ./tailremote-pve_*.deb
```

```bash
tailremote-pve list
```

```bash
systemctl enable --now tailremote-pve
```

apt pulls the few libraries it needs (x264, plus GLib and OpenSSL, which Proxmox already has)
from the Debian repositories the node already uses; no build tools land on the hypervisor.
The package:
- installs `/usr/bin/tailremote-pve`, the web viewer, a man page and a systemd service;
- generates an access token in `/etc/default/tailremote-pve` (root-only), where the viewer URL
  is `http://<node>:7444/?token=<token>`;
- does **not** start the service on install, because it grants console access to every VM.

Upgrades keep the token and restart a running service. `apt purge tailremote-pve` removes
the token file too.

To build the package yourself, run `pve/packaging/build-deb.sh` on (or in a container of) the
target release; `pve/packaging/test-deb.sh` install-tests it on a clean system.

## Build

On the Proxmox node (Debian 12/13 based), or any Debian/Ubuntu box:

```bash
apt install build-essential cmake pkg-config libssl-dev libx264-dev libglib2.0-dev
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

The result is one ~0.4 MB binary that depends on libc, GLib/GIO, OpenSSL 3 and libx264, all of
which a Proxmox node already has or gets from Debian. With a usable Intel/AMD iGPU (VA-API) or
NVIDIA GPU (NVENC) on the node, the existing hardware encoders are picked first, and HEVC
becomes available. x264 is the fallback for GPU-less nodes.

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

`list` shows each VM's size and transport (`dbus` or `vnc`). VMs without a graphical display
(`vga: serial0` / `vga: none`, common for server VMs) are shown as `no display` and are not
offered in the viewer; use Proxmox's serial console (xterm.js) for those. `serve` prints a viewer URL such
as `http://<node-ip>:7444/?token=...`. Open it in a browser on the same network and switch
between VMs with the viewer's display switcher. On tier-1 VMs, the viewer's display panel offers
**Match size**, which sets the guest resolution to the browser window.

As a service:

```bash
echo 'TAILREMOTE_PVE_ARGS="--token <long-random-token>"' > /etc/default/tailremote-pve
```

```bash
systemctl enable --now tailremote-pve
```

**Choosing the network:** by default the agent serves on all interfaces. On a node with several
bridges, pin it to the management network with `--listen`, using an interface or one of the node's
IPv4 addresses:

```bash
tailremote-pve serve --listen vmbr0
```

This pins everything to that one address: the HTTP listener, the WebRTC media (UDP) socket, and
the address advertised to browsers. An interface name is resolved when the service starts, so
restart it if that interface's address changes. IPv6 is not supported for `--listen` yet.

Options: `--port` (default 7444), `--listen`, `--token`, `--web-dir`, `--no-proxmox`,
`--run-dir`, `--conf-dir`, and repeatable `--vm` for plain QEMU/libvirt hosts or extra
endpoints:

```bash
tailremote-pve serve --no-proxmox \
  --vm 'id=win11,name=Windows 11,qmp=/run/vms/win11.qmp' \
  --vm 'id=lab,vnc=unix:/run/vms/lab.vnc' \
  --vm 'id=old,vnc=10.0.0.5:5901,password=secret,dbus=off'
```

`dbus=auto` (default) uses the D-Bus display when the VM has one and falls back to VNC;
`dbus=on` requires it; `dbus=off` always uses VNC.

**Firewall:** viewers need `tcp/7444` (page + signaling) and UDP to the node (WebRTC media on
ephemeral ports).

## Enabling tier 1 on a Proxmox VM

```bash
kvm -display help | grep dbus
```

If that prints `dbus`, Proxmox's QEMU build includes the D-Bus display. Its build flags suggest
it should, but this has not been confirmed on a Proxmox node yet. Then, per VM:

```bash
qm set <vmid> --vga virtio --args '-display dbus,p2p=yes'
```

```bash
qm stop <vmid> && qm start <vmid>
```

```bash
qm showcmd <vmid> --pretty | grep -E 'display|vnc'
```

A full stop/start is needed: a reboot inside the guest doesn't restart QEMU. `--vga virtio`
(virtio-gpu) gives 60 fps and Match size. Linux has the driver built in; Windows guests need the
virtio-win GPU driver (`viogpudo`). Other display adapters also work over D-Bus but are
still scanned by QEMU at ~33 Hz and can't be resized. If the VM already has `args`, append to
them. Don't use `gl=on`/virgl displays yet: DMA-BUF scanouts are tier 2. VMs without the
setting keep working over VNC.

## Clipboard and audio (tier 1)

Both use QEMU's own D-Bus interfaces, on the same connection as the display. The agent log says
what each VM offers: `connected via QEMU D-Bus display (...), audio, clipboard`.

**Clipboard (text).** QEMU's clipboard needs its vdagent channel, which Proxmox (8.1+) adds
with `clipboard=vnc`, and a SPICE vdagent in the guest: `spice-vdagent` on Linux, the
virtio-win guest tools (which include it) on Windows.

```bash
qm set <vmid> --vga virtio,clipboard=vnc
```

In the viewer, Ctrl+V sends the browser's clipboard to the VM and then the keystroke, and text
copied in the VM is sent to the browser (written to the clipboard directly, or offered with a
**Copy** button when the browser doesn't allow that). Only text is exchanged; pasting files or
images into a VM is refused.

**Audio.** Proxmox's `audio0` option only offers the SPICE and `none` backends, so add the
sound card with QEMU's D-Bus backend through `args`, together with the display (replace any
`audio0` entry so the VM doesn't get two sound cards):

```bash
qm set <vmid> --delete audio0
```

```bash
qm set <vmid> --args '-audiodev dbus,id=snd0 -device intel-hda,id=snd -device hda-duplex,audiodev=snd0,mixer=off -display dbus,p2p=yes,audiodev=snd0'
```

On q35 machines use `ich9-intel-hda` instead of `intel-hda`. Restart the VM (`qm stop` and
`qm start`). Windows and Linux have HDA drivers built in. The agent converts the guest's
format to 48 kHz stereo and sends it to each viewer as Opus (128 kbps), the same audio track
the desktop host uses; it only encodes while a viewer is watching that VM. Microphone input
isn't supported.

## USB

Not supported. Forwarding a client's USB device to a VM needs a native client: browsers only
expose WebUSB, which hides exactly the device classes people want to forward (keyboards, mice,
storage, smart cards, webcams). Keyboard and mouse already reach the VM as input, and USB
passthrough of devices plugged into the node stays a Proxmox setting (`qm set --usbN`).

## Security model

- **LAN only.** Signaling is plain HTTP plus a bearer token, the same as TailRemote's
  Direct Network mode. Keep the port on a management network or VPN; `--listen` keeps it off
  the other networks. TLS, real users and
  remote access come with the broker (phase 2).
- **Root on the hypervisor.** The token grants console access to every VM on the node,
  including keyboard input. Treat it like Proxmox root credentials.
- **No file transfer.** The desktop host's upload/drop endpoints would write viewer-supplied
  files onto the node's filesystem, so the agent refuses them (`501`) without reading the body
  (`src/vm_transfer.c`). The clipboard endpoint accepts text only, keeps it in memory and hands
  it to the VM the viewer's session is watching (from the `X-TailRemote-Session` header, checked
  against the caller's address).
- **Untrusted sizes from QEMU are bounded.** RFB rects must lie inside the framebuffer, and
  D-Bus shared-memory scanouts are only mapped when the fd really holds them (a short map would
  otherwise crash the agent).
- **No upstream updates.** The desktop host's update check against the upstream project is
  stubbed out.

## What works, measured

Tested against QEMU 8.2 VMs started the way Proxmox's qemu-server starts them
(password-protected VNC unix socket, QMP socket, PID files, `/etc/pve`-style configs; tier-1 VMs
also with `-display dbus,p2p=yes`) and viewed in Chromium through the real web viewer.
Everything below is automated in `tests/e2e/run.sh`. **Not yet run on an actual Proxmox node.**

| Check | Result |
|---|---|
| Discovery: running VMs listed with config names and transport (vnc/dbus); stale sockets ignored | pass |
| First decoded frame after opening the viewer URL | ~0.6 s |
| SeaBIOS: Esc pressed in the browser opens the boot menu (pre-OS input) | pass |
| Linux guest, VNC and D-Bus: typed shell command with shifted symbols runs correctly (physical-keyboard Shift events and touch-keyboard modifier flags) | pass |
| VM reset mid-session (VNC): stream follows 1024×768 → 720×400 → 1024×768 | pass |
| Tier 1, guest animating at 60 Hz (DRM, dirty rects), same VM | **D-Bus 59.3 fps encoded / 56–59 fps presented; VNC 30 fps** |
| Tier 1, resize request: guest (virtio-gpu) switches resolution, stream follows | pass |
| Tier 1 clipboard: browser → VM (Ctrl+V) and VM → browser, through a vdagent in the guest | pass |
| Tier 1 audio: 440 Hz tone played in the guest (HDA), measured in the browser with WebAudio | 441 Hz, −23 dB |
| Agent CPU, x264, Release build, 60 Hz guest animation (160×120 box, 1280×800 D-Bus source, stream scaled to the viewer) | **~0.27 core** (0.3.2) vs ~0.33 core converting whole frames, ~0.6 core in 0.2.x; ~3 % static |
| ASan/UBSan across unit + e2e runs | clean |

Software encoder cost on synthetic desktop content (`build-pve/bench_pve_x264`, 4 vCPU Xeon @
2.3 GHz with AVX2, CPU time across all encoder threads, including RGB → YUV conversion):

| Stream | Preset | Cores at 30 fps | Cores at 60 fps | Bitrate at 30 fps |
|---|---|---|---|---|
| 1280×800 | superfast | 0.11 | 0.22 | ~3 Mbps |
| 1920×1080 → 1280×720 (scaled) | superfast | 0.12 | 0.23 | ~3 Mbps |
| 1920×1080 | superfast (ultrafast at 60) | 0.19 | 0.33 | ~5 Mbps |
| 2560×1440 | ultrafast | 0.33 | 0.71 | ~9 Mbps |

That is 25–57 % less than 0.2.x. The RGB → YUV conversion and scaler use SSE2, or AVX2 when the
CPU has it (chosen at run time, bit-identical to the scalar code). The auto-picked superfast
preset runs with whole-pixel motion refinement (`subme=0`), which costs nothing visible on
desktop content and about 2 dB PSNR on high-bitrate video playing in the guest; set
`TR_X264_OPTS=subme=1` to get it back. Each encoder logs its settings and SIMD paths when it
starts (`[x264] ... RGB->YUV: avx2`).

**Only changed rows are copied and converted.** Both VM sources record which framebuffer rows
each update touched (VNC rects, D-Bus `Update`/`UpdateMap`, cursor moves). The capture copies
only rows changed since its previous frame and tells the encoder, which keeps its YUV picture
and reconverts only the rows that depend on them, including through the scaler. QEMU 8
presents virtio-gpu frames as a full `Scanout` every time; the agent diffs those against the
current picture and reuses its buffer. The result is bit-identical to converting whole frames:
unit tests check this exhaustively, and the e2e suite runs with `TR_DAMAGE_VERIFY=1`, which
checks every incremental copy and conversion against a full one. A 125-row change on a 1080p
frame converts in 0.05 ms instead of 0.74 ms. `TR_PVE_NO_DAMAGE=1` turns this off.

Profiled on that animation, what remains is about one third x264 and most of the rest QEMU 8's
inline transport: every frame's pixels are read off the D-Bus socket and copied by GLib. QEMU ≥ 9
(Proxmox 8.2+) shares the picture through memory instead, which removes that part.

Run the benchmark on your own node to size it. Override the preset with `TR_X264_PRESET`, the
thread count with `TR_X264_THREADS`, other x264 options with `TR_X264_OPTS` and the conversion
path with `TR_YUV_IMPL` (see the man page).

### Not yet verified

- **QEMU ≥ 9 shared-memory scanouts.** Proxmox 8.2+ and 9 ship QEMU 9/10, and those use
  `Listener.Unix.Map`. This path is implemented and covered by a fake-QEMU unit test that
  follows QEMU's protocol, but it has only run against real QEMU 8.2, which uses the inline path.
- **Guest hardware cursors** in real guests: the compositing is unit-tested, but the test
  guests use text consoles without a pointer.
- **GUI guests (Windows/GNOME) under KVM.** The tests use emulated (TCG) Linux guests.
- **The real spice-vdagent / Windows guest tools.** The clipboard tests use a minimal vdagent
  (`tests/e2e/guest/vdfake.c`) speaking the same protocol.
- **Clipboard over plain HTTP from another machine.** Browsers only allow clipboard access
  from secure contexts (HTTPS or localhost). The viewer then falls back to the paste event and a
  Copy button; the automated tests run on localhost.

## Limits

- **Tier 0 (VNC):** ≤ 30 fps; no resize; no guest hardware cursor; up to one refresh interval
  (≤ 30 ms) of extra latency.
- **Tier 1 (D-Bus):** needs a VM restart with the extra args. 60 fps and resize need
  virtio-gpu. No DMA-BUF zero-copy (`gl=on`) yet.
- **Tier 0 (VNC):** no audio and no clipboard.
- **Both:** no USB forwarding, no microphone. Live migration drops the session; reconnect after
  the VM lands on the other node.

## Changes to shared code

`tailremote-pve` builds the Linux host sources from `../linux` and replaces only the platform
seams at link time: capture, input, audio, desktop integrations, file transfer, update check.
Shared files changed, each also usable by the desktop host:

- `linux/src/encoder/tr_encoder_x264.c` (new) and `tr_encoder.c`: optional libx264 fallback
  backend (`TAILREMOTE_HAS_X264`), used only when NVENC/VA-API cannot open.
- `linux/src/host/tr_capture_fit.h`, `tr_host_offer.c`, `tr_host_sessions.c`: session fps is
  capped to what the display can refresh (`tr_capture_fit_fps_cap`). Desktops at ≥ 45 Hz are
  unaffected; the existing `test_capture_fit` covers the rule.
- `linux/include/tr_capture.h`, `tr_host_media.c`, `tr_host_status.c`, `tr_host_sessions.c`:
  - frames can report whether the pointer is drawn into them, and the host tells the viewer to
    hide or show its local pointer;
  - displays can be `resizable` without being virtual: the viewer gets **Match size**, and
    `/mode` calls `tr_capture_set_display_size`, which the Wayland capture leaves unsupported.
- `linux/include/tr_audio.h`, `tr_audio_pipewire.c`, `tr_host_media.c`, `tr_host_sessions.c`:
  audio can follow the session's display (`tr_audio_create_for_display`,
  `tr_audio_set_display`); the desktop host ignores the display and captures as before.
- `linux/include/tr_capture.h`, `linux/src/encoder/tr_encoder_x264.c`, `tr_rgb2yuv.{c,h}`,
  `linux/src/host/tr_host_media.c`: frames can carry an optional changed-row range
  (`damage_valid`, `damage_y0/y1`); the x264 backend then reconverts only the affected picture
  rows, and the host drops the hint after a frame that never reached the encoder. Other
  captures leave it zeroed and other encoders ignore it.
- `linux/src/host/tr_host.c`, `tr_host.h`: `tr_host_send_display_message` sends a DataChannel
  message to the sessions watching one display (used for VM → viewer clipboard text).
- `web/transfer-clipboard.js`: clipboard requests carry the session id
  (`X-TailRemote-Session`) so a host with one clipboard per display can pick the right one.

## Tests

```bash
ctest --test-dir build-pve
```

```bash
pve/tests/e2e/run.sh build-pve/tailremote-pve
```

**Unit tests:**
- RFB protocol against a scripted server: QEMU's pseudo-rect-only updates, CopyRect overlap,
  resize, cut-text, VNC auth with an independent DES vector, oversized rects.
- D-Bus display client against a scripted fake QEMU (`test_qdbus.c`): shared-memory and inline
  scanouts, pixel formats, short-map rejection, cursor compositing, Keyboard/Mouse/SetUIInfo
  calls, absolute→relative mouse switch, Disable, connection loss, clipboard and audio. Every
  frame copy goes through the incremental (changed rows only) path and is compared with a full
  copy.
- The RGB → YUV converter and scaler: every SIMD path bit-exact against the original scalar
  code, and changed-rows-only updates against full conversions.
- The keymap and the x264 backend.

**End-to-end suite** (three scenarios: Proxmox discovery + SeaBIOS, Linux over VNC, Linux over
D-Bus on virtio-gpu with a 60 Hz animation, resize, audio and clipboard). Agents run with
`TR_DAMAGE_VERIFY=1`, so a stale row anywhere fails the run. It needs:
- `qemu-system-x86_64`, `zstd`, `gcc` with static libc, and Node with Playwright's Chromium;
- `apt-get` to fetch a guest kernel, its modules and busybox once.

CI runs both: `.github/workflows/ci-checks.yml`, jobs `build-pve` (Debian bookworm) and
`pve-e2e`.

**Field tests on a real Proxmox node:** step-by-step test cases in
[`tests/proxmox/`](tests/proxmox/README.md), written so an agent or a person can run them,
with a browser probe (`viewer_probe.mjs`) for objective numbers.
