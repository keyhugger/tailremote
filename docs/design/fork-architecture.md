# Fork Architecture Proposal: Broker, Native Viewer, Agentless Proxmox Streaming

Status: phase 1 (agentless Proxmox streaming, tiers 0 and 1) implemented in
[`pve/`](../../pve/README.md); tier 2 and phases 2–5 are still proposals.
Scope: how to turn this fork of TailRemote into (a) a self-hosted, VPN-independent
remote desktop with its own web UI + signaling broker, (b) an optional native "fat"
viewer, and (c) agentless streaming of any Proxmox VM from the hypervisor side.

---

## 1. What the project is today

TailRemote is a **per-machine, in-guest host agent**. Every streamed machine runs
its own small native host that captures, encodes, serves the web viewer, and does
WebRTC signaling itself. There is no central server.

| Layer | Implementation | Notes for this fork |
|---|---|---|
| Capture | ScreenCaptureKit (macOS), DXGI/GDI (Windows), wlr-screencopy/Hyprland (Linux) | All in-guest. `linux/include/tr_capture.h` already abstracts frames as DMA-BUF **or** SHM (`tr_frame_t`). |
| Encode | VideoToolbox, NVENC/AMF/QSV/MF, NVENC/VA-API on Linux (`linux/src/encoder/`) | Linux encoders take `tr_frame_t` (DMA-BUF zero-copy or SHM upload). **Hardware only on Linux**, no software fallback. |
| Transport | `tailrtc/`: pure-C11 **send-only** WebRTC (ICE/STUN, DTLS-SRTP, RTP H.264/HEVC, NACK/RTX, TWCC+GCC, SCTP DataChannel) | Excellent and reusable. Host candidates only (`typ host`, `tailrtc/src/sdp_answer.c`), controlled ICE agent, no STUN-srflx gathering, no TURN client. Optional `tailscale_only` CIDR filter (`tailrtc/src/tailrtc_transport.c`). |
| Signaling | Viewer `POST /api/offer` to the **host itself** (`web/session.js:674`, `linux/src/host/tr_host_http.c:544`) | One HTTP round trip with a full (non-trickle) offer/answer. Browser uses `iceServers: []` (`web/session.js:367`). |
| Web UI | `web/` static app served by each host's own `TailHTTP` server | Viewer UI is good and reusable; no multi-host management. |
| Network / TLS / identity | Tailscale: `tailscale status --json` for peers, `tailscale serve` for HTTPS cert on `:7443`, tailnet as auth boundary (`linux/src/tr_tailscale.c`). Alternative "Direct Network" mode with a bearer token on a LAN port. | Tailscale coupling: ~130 refs in `linux/`, ~280 in `windows/`, ~310 in `macos/`, 37 in `tailrtc/`, **0 in `web/`**. Direct mode proves the core runs without Tailscale. |

Key observations:

1. **Tailscale provides three things**, and all three need replacing, not just one:
   reachability (WireGuard mesh / NAT traversal), a TLS certificate for a secure
   browser context, and authentication (tailnet membership = authorization).
2. **The web viewer itself is Tailscale-agnostic.** All coupling lives in the hosts
   and the `tailscale_only` filter in TailRTC.
3. **The Linux host is the right base for a Proxmox daemon.** Capture, encoder and
   input are clean C seams (`tr_capture.h`, `tr_encoder.h`, `tr_input.h`); a new
   frame source only has to produce `tr_frame_t`.
4. **TailRTC already answers ICE checks from any address** when `tailscale_only=0`.
   A viewer that offers a TURN-relay candidate will therefore work *without engine
   changes* as long as the TURN server can reach the host's host-candidates (see §3.3).
5. Upstream auto-closes external PRs and calls itself clean-room, so this will be a
   permanent fork. Keep the reused parts (`tailrtc/`, `linux/src/encoder/`,
   `shared/`, `web/`) as untouched as practical so upstream improvements can still be
   pulled in.

---

## 2. Target architecture

```
                     ┌───────────────────────── Broker (one binary, self-hosted) ─────────────────────────┐
 Browser viewer ───► │ HTTPS + ACME │ Web UI (inventory, launch) │ Signaling WS │ AuthN/Z │ TURN (UDP/TCP/TLS) │
 Native viewer  ───► └──────┬────────────────────────┬──────────────────────────────┬──────────────┬───────┘
                            │ Proxmox API (inventory,│ outbound WS from agents      │ media relay  │
                            │ realms, VM.Console ACL)│ (no inbound port on agents)  │ (only if no  │
                            ▼                        ▼                              ▼  direct path)│
             ┌──────────── Proxmox node ──────────────────────────┐   ┌──── In-guest agents ────┐
             │ pve-agent (C, systemd)                             │   │ existing macOS/Win/Linux│
             │  per session: QEMU display source → encoder →      │   │ hosts, Tailscale code   │
             │  TailRTC; input/cursor/clipboard/audio/USB back    │   │ replaced by broker link │
             │  to QEMU                                           │   │ (GPU-passthrough VMs,   │
             │       ▲ D-Bus display (p2p) / VNC unix socket      │   │  bare metal)            │
             │  QEMU/KVM VMs (any guest OS, BIOS → desktop)       │   └─────────────────────────┘
             └────────────────────────────────────────────────────┘
```

Media is always **direct UDP when reachable**, otherwise **relayed through the
broker's TURN**. The broker never decodes or re-encodes media.

---

## 3. (a) Replace Tailscale with a self-hosted broker

### 3.1 Responsibilities

| Concern | Today (Tailscale) | Broker replacement |
|---|---|---|
| TLS / secure context | `tailscale serve` cert for `*.ts.net` | Broker terminates TLS with ACME (Let's Encrypt / own CA). Viewer UI is served **by the broker**, not by each host. |
| Identity / authZ | Tailnet membership | Local users, OIDC, **and Proxmox realms** (PAM/PVE/LDAP/AD/OpenID via `/access/ticket`). Per-VM authorization via Proxmox `VM.Console` permission. Broker issues short-lived signed session tokens (Ed25519) that agents verify offline. |
| Discovery / inventory | `tailscale status --json` peers | Agents register over an outbound WebSocket (agent key enrolled once). Proxmox VMs come from `/cluster/resources?type=vm`. |
| Signaling | `POST /api/offer` to host | Viewer ↔ broker WS ↔ agent WS. Keep the existing offer/answer JSON payload; the broker only routes. |
| NAT traversal | WireGuard + DERP | ICE with STUN + **TURN embedded in the broker** (time-limited REST credentials). |

### 3.2 Implementation choice

Write the broker in **Go** as a single static binary: `autocert` for ACME,
`pion/turn` for an embedded TURN server, mature OIDC libraries, easy LXC/Docker
deployment on Proxmox itself. The "0.5 MB" ethos matters for agents installed
everywhere, not for the one server component.

### 3.3 The TURN placement trick (no TailRTC changes for Proxmox)

TailRTC is a controlled ICE agent with host candidates only. If the broker's TURN
server sits where it can reach the node's addresses (same cluster network, or a
DMZ with a route), then:

1. Browser gathers a `relay` candidate from the broker's TURN (UDP 3478 or TLS 443).
2. TailRTC's answer lists the node's host candidates; the browser creates a TURN
   permission for them.
3. TailRTC's checks to the relay address and the browser's relayed checks meet, and
   media flows browser ⇄ TURN ⇄ node.

**Security requirement:** restrict the TURN relay to agent/node subnets
(`allowed-peer-ip` / deny everything else). Otherwise the TURN server becomes an
open proxy into the LAN.

For **in-guest agents behind someone else's NAT** (the original home-desktop use
case) this trick does not work. TailRTC needs a small **TURN client** (RFC 8656
Allocate/Refresh/CreatePermission/ChannelBind) to publish its own relay candidate.
That's phase 3, bounded work inside `tailrtc_transport.c`.

### 3.4 Code changes

- `tailrtc/`: replace `tailscale_only` with a generic **allowed-CIDR list**
  (Tailscale ranges become one preset); later add a TURN client and trickle ICE.
- `web/`: replace `api('/api/offer')` with broker-WS signaling; take `iceServers`
  from the broker; add an inventory/launch page. Viewer UI and input stay.
- Hosts: compile out `tr_tailscale.*` (and the Win/mac equivalents) behind a build
  flag; add a broker-link module (WS client + token verification). Keep Direct
  Network mode as the "no broker, LAN only" fallback.

---

## 4. (c) Agentless streaming of any Proxmox VM

Interpretation: capture happens **in the virtualization layer on the Proxmox node,
outside the guest**, so every guest is streamable (BIOS/UEFI setup, installers,
Windows, Linux, BSD, DOS, recovery consoles) with no software in the guest.

### 4.1 Don't write a SPICE driver; attach to QEMU's display directly

SPICE is a *wire protocol*. The SPICE server is linked into QEMU (`libspice-server`),
so replacing it means maintaining a patched `pve-qemu-kvm`. A SPICE→WebRTC bridge
(spice-gtk client on the node) works, but it pays SPICE's image compression
(QUIC/LZ/GLZ/MJPEG) only to decode it again locally. It's strictly worse than the
options below.

Note the bridge-vs-noVNC distinction. noVNC is slow because **RFB is the
codec on the wire to the browser**. A node-local process that *reads* the
framebuffer over a unix socket and sends **HEVC/H.264 over WebRTC with GCC**
has nothing to do with that. The local read costs CPU and about one frame of
latency, not wire efficiency. So a local bridge is fine; RFB/SPICE to the viewer
is not.

### 4.2 Frame-source tiers

| Tier | Source | VM changes | Frames | Input | Extras |
|---|---|---|---|---|---|
| **0 (MVP, works for every VM today)** | Proxmox's existing per-VM VNC socket `/var/run/qemu-server/<vmid>.vnc`, read locally (RFB raw encoding over unix socket) | none (password via QMP `set_password`) | SHM, 16×16 damage | RFB key/pointer | none |
| **1 (recommended)** | **QEMU D-Bus display** (`-display dbus,p2p=yes`), connection handed over by QMP `add_client protocol=@dbus-display` | add display arg (VM `args:` or hookscript), restart VM | `Listener.Unix.Map` (shared memory + `UpdateMap` damage) or `ScanoutDMABUF` | `Display1.Keyboard` (qnum), `Display1.Mouse` (abs w/ usb-tablet, or relative), `MultiTouch` | `CursorDefine`/`MouseSet` (client-side cursor), `SetUIInfo` (resize to viewer, virtio-gpu), `Clipboard` (needs `qemu-vdagent` chardev + guest vdagent), `Audio`, `Chardev` (USB redirection) |
| **2 (max perf)** | D-Bus display with `virtio-gpu-gl` (virgl) or vfio mdev / SR-IOV display | GPU-backed display device | **DMA-BUF → zero-copy VA-API/NVENC** (the existing Linux encoder path) | as tier 1 | as tier 1 |
| Agent mode | existing in-guest host | install agent | — | — | needed for full GPU passthrough VMs, where the host never sees the framebuffer |

Interface reference: QEMU `ui/dbus-display1.xml` (`org.qemu.Display1.*`). Prior art
worth reading: `qemu-display` / `qemu-rdp` (Rust, an RDP server for the same D-Bus
display). That's the architecture proposed here, with RDP in place of WebRTC.

### 4.3 Verified / to verify for Proxmox

- `pve-qemu` configure (`debian/rules`) has `--enable-opengl`, `--enable-spice`,
  `--enable-virglrenderer`, `--enable-usb-redir`. It neither enables nor disables
  `dbus_display`. QEMU's meson auto-enables it when glib ≥ 2.64 and
  `gdbus-codegen` are present; both are pve-qemu build deps (`libglib2.0-dev`).
  **Likely compiled in; confirm on a node with `kvm -display help`.**
- `--audio-drv-list="alsa"`: whether `-audiodev dbus` is usable needs checking.
  Fallback: SPICE audio channel, or skip audio in tier 0.
- **QMP socket gotcha:** `/var/run/qemu-server/<vmid>.qmp` accepts one client at a
  time and Proxmox (`pvedaemon`, `qmeventd`) depends on it. The agent must connect
  briefly (`getfd` + `add_client`) and disconnect, never hold it open.
- Check that `-display dbus` coexists with Proxmox's own `-vnc unix:` and SPICE
  setup, so the Proxmox console keeps working next to ours.
- Live migration moves the VM to another node: the session drops, and the broker
  reconnects the viewer via the new node's agent.

### 4.4 `pve-agent` design (reuse, not rewrite)

New C daemon built from the Linux host's parts, minus Wayland/Hyprland/PipeWire:

- `source_qemu_dbus.c` / `source_vnc.c`, both produce `tr_frame_t`.
- Encoder: `linux/src/encoder/` as is (VA-API on Intel/AMD iGPU, NVENC). **Add a
  software H.264 fallback** (done: x264), because many Proxmox nodes have no usable GPU.
  Measured in phase 1: ~0.34 cores per 1080p30 stream and ~0.13 per 1024×768 stream on
  desktop-like content (the earlier estimate of 1–2 cores assumed 60 fps and heavy motion).
  Consumer NVIDIA cards limit concurrent NVENC sessions.
- Input: web sends DOM `code` → existing DOM→evdev map (`tr_input_keymap`) →
  evdev→qnum (keycodemapdb table) → `Display1.Keyboard.Press/Release`.
- Transport: TailRTC unchanged; signaling via broker link.
- One worker per active VM session; idle VMs cost nothing.
- Packaging: Debian `.deb` for PVE 8/9, systemd unit, enrollment command
  `pve-agent enroll <broker-url> <token>`.

Recommended guest display: `virtio-vga` (resize via `SetUIInfo`, Linux in-tree driver,
Windows `viogpudo` from virtio-win) plus `tablet: 1` for absolute mouse. `std` VGA
works for everything but has no dynamic resize.

---

## 5. (b) Native "fat" viewer

### 5.1 What it actually buys

Browsers already hardware-decode HEVC/H.264, and TailRTC already negotiates
`playout-delay` 0, so **decode performance is not the main gain**. The real wins:

- Lower presentation latency: own jitter policy (decode-on-arrival), mailbox /
  low-latency swapchain, no browser compositor.
- **Keyboard grab** (Win key, Alt+Tab, Ctrl+Alt+Del sequence), **relative mouse**
  that maps to QEMU `RelMotion`.
- **USB redirection** (usbredir over a DataChannel → agent → `Display1.Chardev` →
  QEMU `usb-redir`). This is a major Proxmox integration win that browsers can't do.
- Multi-monitor: one window per QEMU console/head.
- Unrestricted clipboard/files, mic input (`AudioInListener`), later 4:4:4/HDR.
- `remotevm://` URL handler, so the broker UI's "Open in native viewer" works like
  Proxmox's `.vv` files for `remote-viewer`.

### 5.2 Stack

**C++17: libdatachannel** (ICE/DTLS/SRTP/SCTP; MPL-2.0, AGPL-compatible) +
**FFmpeg** hwaccel decode (VA-API, D3D11VA, VideoToolbox, NVDEC) + **SDL3**
(window, input grab, audio, GPU rendering). Moonlight-qt is a good reference for
a latency-tuned renderer.

Must-do so TailRTC's congestion control and repair keep working (libdatachannel
does not provide these on the receive side):

- browser-shaped offer: BUNDLE, rtcp-mux, H.264/H.265 fmtp, `playout-delay` and
  **transport-cc** extmaps, DataChannel m-line;
- receive pipeline: reorder buffer, **NACK** generation, **PLI** on loss,
  **TWCC feedback** generation. Without TWCC feedback, TailRTC's GCC runs blind.

Alternative: embed libwebrtc (complete receive side, ~12 MB+). That works, but it
brings back the browser's jitter-buffer behavior, which undercuts the reason for a
native client.

---

## 6. Phased plan

| Phase | Deliverable | Size (rough) |
|---|---|---|
| 0 | Fork hygiene: rename/rebrand, build flag to compile out Tailscale, allowed-CIDR in TailRTC, CI green | S |
| 1 | **pve-agent tier 0** (VNC socket source + SW/VA-API encode + TailRTC) driven by Direct-mode signaling on a LAN. Proves agentless streaming end to end. **Done**, see below | M |
| 2 | **Broker v1**: ACME, Proxmox-realm login + `VM.Console` check, inventory UI, WS signaling, embedded TURN with peer-IP restriction; web viewer switched to broker signaling | M–L |
| 3 | **pve-agent tier 1/2**: D-Bus display source, cursor channel, resize (**done**, see below), clipboard, audio; DMA-BUF zero-copy with virgl/mdev | M–L |
| 4 | Existing macOS/Windows/Linux hosts as broker-linked agents; TailRTC TURN client + trickle ICE for NATed agents | M |
| 5 | Native viewer (libdatachannel + FFmpeg + SDL3) with keyboard grab, relative mouse, USB redirection, multi-head | L |

Phase 1 comes before the broker on purpose: it removes the biggest technical risk
(frame acquisition + encode on a GPU-less node) with the least code.

### Phase 1 outcome

- `tailremote-pve` (`pve/`) reuses the Linux host's HTTP API, sessions, TailRTC and encoders
  **unchanged**. Only the platform seams (capture, input, audio, desktop integrations, file
  transfer) are swapped at link time. The web viewer is untouched; each VM is a "display".
- VMs are attached via transient QMP `add_client skipauth` on Proxmox's existing VNC
  sockets: no VM config change, no restart, no interference with Proxmox's noVNC console.
- Verified against QEMU VMs set up like qemu-server's (not yet on a real Proxmox node):
  pre-OS input (SeaBIOS boot menu), typed shell commands in a Linux guest, resolution changes
  across a VM reset, ~0.6 s to first frame, ≤ 27 % of one core per 1024×768 stream in motion.
- Learned on the way: QEMU's VNC refresh caps tier 0 near 30 fps, so the host now caps session
  fps to the display's refresh. That keeps browser H.264 level limits from forcing a downscale.
  File transfer is disabled on the node, since it would write onto the hypervisor's disk.
- Next for the agent: tier 1 (D-Bus display) for 60 fps, audio, clipboard and resize.

### Tier 1 outcome

- `pve/src/qdbus.c` implements the D-Bus display client. QEMU is the D-Bus server on both
  sockets (verified in QEMU's `ui/dbus-console.c`), and the agent registers its Listener before
  message processing starts. Each VM picks its transport automatically: D-Bus when QEMU reports
  the display, VNC otherwise.
- Measured on one VM with a 60 Hz guest animation: **D-Bus 59 fps vs VNC 30 fps** delivered
  to the browser. QEMU itself delivered exactly 60 updates/s over D-Bus.
- The measurement exposed a pacing bug in the agent that also capped VNC at ~22 fps; both are
  now at their source rate.
- Guest resize works through the viewer's existing **Match size** flow (`Console.SetUIInfo`,
  virtio-gpu), via a new optional `resizable` display seam in the host.
- The guest hardware cursor is composited, and the viewer is told to hide its local pointer.
- Open: QEMU ≥ 9 shared-memory scanouts are covered only by a fake-QEMU test; audio,
  clipboard and DMA-BUF (tier 2) are not done yet.

### Clipboard and audio outcome

- Both ride on the tier 1 connection: QEMU's `Clipboard` peer interface (backed by the guest's
  SPICE vdagent through Proxmox's `clipboard=vnc` channel) and `Audio.RegisterOutListener`
  (needs `-audiodev dbus`, which Proxmox's `audio0` can't select, so it goes in `args`).
- QEMU calls back into the client's Clipboard object while handling `Register`, so the agent
  registers asynchronously; a blocking call deadlocks until timeout. The fake-QEMU test models
  this.
- Guest PCM in any QEMU format/rate is converted to 48 kHz stereo and Opus-encoded per viewer
  session, reusing the desktop host's audio track. The host's audio seam now follows the
  session's display, so switching VMs switches audio.
- Clipboard text is exchanged with the viewer's existing protocol: `/api/clipboard` for
  viewer → VM (now tagged with the session id) and the `clipboard-text` DataChannel message for
  VM → viewer. Files stay refused.
- Verified end to end in Chromium against QEMU 8.2: text both ways through a minimal vdagent
  in the guest, and a 440 Hz guest tone measured at 441 Hz in the browser.
- USB forwarding is left to the native client (§5): WebUSB can't claim HID, storage or smart
  card devices.

---

## 7. Risks and open questions

1. `-display dbus` availability and coexistence on stock Proxmox (see §4.3). If it's
   missing, the fallback is tier 0 or shipping a rebuilt `pve-qemu-kvm`, which is a
   permanent maintenance cost.
2. Encode capacity on nodes: GPU-less nodes cap concurrent sessions by CPU.
3. TURN as an attack surface: needs strict peer-IP allowlists, short credential
   TTLs, and rate limits.
4. Live migration and HA failover break sessions; needs reconnect UX.
5. Native client effort is dominated by the receive pipeline (NACK/PLI/TWCC), not
   by decoding.

## 8. License / fork notes

- AGPL-3.0 allows this fork. Under **AGPL §13** the broker and agents, if modified
  and offered to users over a network, must offer their corresponding source.
- Rebrand the fork. "TailRemote" is upstream's project name, and the "Tail" prefix
  points at Tailscale, which this fork removes. `SKILL.md`, the update checker
  (`linux/src/host/tr_update.c` and equivalents) and release URLs point at upstream
  and must be retargeted.
- Dependencies proposed here are AGPL-compatible: pion (MIT), libdatachannel
  (MPL-2.0), FFmpeg (LGPL build), SDL3 (zlib), openh264 (BSD-2) / x264 (GPLv2+).
