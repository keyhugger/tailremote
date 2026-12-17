#!/usr/bin/env bash
# End-to-end test for tailremote-pve against real QEMU VMs and the real web viewer.
#
#   pve/tests/e2e/run.sh <path-to-tailremote-pve> [work-dir]
#
# Needs: qemu-system-x86_64, python3, node with the `playwright` package and its Chromium,
# and apt-get (Debian/Ubuntu) to fetch a guest kernel + static busybox once (cached in work-dir).
#
# Scenario A - Proxmox discovery: two SeaBIOS VMs in a fake /var/run/qemu-server layout with
#   password-protected VNC sockets (exactly how Proxmox starts VMs). The agent attaches through
#   QMP add_client; the viewer must decode 720x400 video and Esc must open the boot menu.
#   A third VM also runs QEMU's D-Bus display (`-display dbus,p2p=yes`, as added with
#   `qm set --args`): discovery must pick D-Bus for it and VNC for the others. Two more VMs have
#   no graphical display (`vga: serial0`, and one whose config doesn't say so): they must be
#   reported as such quickly and kept out of the viewer.
# Scenario B - explicit --vm: a Linux/busybox guest. Typed commands (physical-keyboard Shift
#   events and touch-style modifier flags) must reach the guest shell, sustained motion is
#   measured, and a VM reset must be followed through 1024x768 -> 720x400 -> 1024x768.
# Scenario C - tier 1: the Linux guest on virtio-gpu with the D-Bus display. Typing must work
#   through QEMU's Keyboard interface, a 60 Hz guest animation must reach the browser at
#   >= MIN_FPS_DBUS, and a resize request must change the guest resolution and the stream.
#   The VM also has an HDA sound card on `-audiodev dbus` and a qemu-vdagent clipboard channel:
#   a 440 Hz tone played in the guest must be heard in the browser, and text must be copied both
#   ways between the browser's clipboard and the guest's (minimal) vdagent.
set -euo pipefail

AGENT=$(realpath "${1:?usage: run.sh <tailremote-pve> [work-dir]}")
WORK=$(realpath -m "${2:-${TMPDIR:-/tmp}/tailremote-pve-e2e}")
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
RUN="$WORK/qemu-server"
GUEST="$WORK/guest"
OUT="$WORK/out"
PORT_A=${PORT_A:-17444}
PORT_B=${PORT_B:-17445}
PORT_C=${PORT_C:-17446}
MIN_FPS_DBUS=${MIN_FPS_DBUS:-40}
mkdir -p "$RUN/conf" "$GUEST" "$OUT"
# Every incremental (damage-limited) frame copy and conversion is checked against a full one.
export TR_DAMAGE_VERIFY=1

pids=()
cleanup() {
  for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done
  for f in "$RUN"/*.pid; do [ -f "$f" ] && kill "$(cat "$f")" 2>/dev/null || true; done
}
trap cleanup EXIT

# ---- guest image (cached) ----
KERNEL=$(ls "$GUEST"/root/boot/vmlinuz-* 2>/dev/null | head -1 || true)
if [ -z "$KERNEL" ]; then
  echo "[e2e] fetching guest kernel + busybox"
  KVER=$(apt-cache search --names-only '^linux-image-[0-9.]+-[0-9]+-generic$' | awk '{print $1}' | sort -V | tail -1)
  (cd "$GUEST" && apt-get download "$KVER" busybox-static >/dev/null)
  for deb in "$GUEST"/*.deb; do dpkg-deb -x "$deb" "$GUEST/root"; done
  KERNEL=$(ls "$GUEST"/root/boot/vmlinuz-* | head -1)
fi
if [ ! -f "$GUEST/initramfs.gz" ]; then
  I="$GUEST/initramfs"
  mkdir -p "$I/bin" "$I/proc" "$I/sys" "$I/dev"
  cp "$GUEST/root/usr/bin/busybox" "$I/bin/busybox"
  cat > "$I/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
{ clear; echo "tailremote-pve test guest: Linux $(uname -r)"; echo "framebuffer: $(cat /sys/class/graphics/fb0/virtual_size)"; echo; } >/dev/tty1
echo "guest-ready" >/dev/ttyS0
exec setsid -c sh -i </dev/tty1 >/dev/tty1 2>&1
EOF
  chmod +x "$I/init"
  python3 "$HERE/mkcpio.py" "$I" "$GUEST/initramfs.gz"
fi

# Tier 1 guest: same kernel + virtio-gpu and HDA sound modules, a 60 Hz DRM animator, a tone
# player and a minimal vdagent (built against spice-protocol's headers, fetched once).
if [ ! -f "$GUEST/initramfs-vgpu.gz" ]; then
  KVER=$(basename "$KERNEL" | sed 's/^vmlinuz-//')
  MODDIR="$GUEST/modules"
  if [ ! -d "$MODDIR/root" ]; then
    mkdir -p "$MODDIR"
    (cd "$MODDIR" && apt-get download "linux-modules-$KVER" >/dev/null)
    dpkg-deb -x "$MODDIR"/linux-modules-*.deb "$MODDIR/root"
  fi
  V="$GUEST/initramfs-vgpu"
  rm -rf "$V"; cp -r "$GUEST/initramfs" "$V"; mkdir -p "$V/lib/modules"
  for m in virtio_dma_buf virtio-gpu; do
    zstd -qdc "$(find "$MODDIR/root" -name "$m.ko.zst" | head -1)" > "$V/lib/modules/$m.ko"
  done
  SND="soundcore snd snd-timer snd-pcm snd-hda-core snd-hwdep snd-hda-codec snd-intel-sdw-acpi snd-intel-dspcfg snd-hda-intel snd-hda-codec-generic"
  mkdir -p "$V/lib/modules/snd"
  for m in $SND; do
    zstd -qdc "$(find "$MODDIR/root" -name "$m.ko.zst" | head -1)" > "$V/lib/modules/snd/$m.ko"
  done
  SPICE="$GUEST/spice-protocol"
  if [ ! -d "$SPICE/root" ]; then
    mkdir -p "$SPICE"
    (cd "$SPICE" && apt-get download libspice-protocol-dev >/dev/null)
    dpkg-deb -x "$SPICE"/libspice-protocol-dev_*.deb "$SPICE/root"
  fi
  gcc -static -O2 "$HERE/guest/fbanim.c" -o "$V/bin/fbanim"
  gcc -static -O2 "$HERE/guest/tone.c" -o "$V/bin/tone" -lm
  gcc -static -O2 -I"$SPICE/root/usr/include/spice-1" "$HERE/guest/vdfake.c" -o "$V/bin/vdfake"
  cat > "$V/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
insmod /lib/modules/virtio_dma_buf.ko; insmod /lib/modules/virtio-gpu.ko
for i in 1 2 3 4 5 6 7 8 9 10; do [ -e /sys/class/graphics/fb0 ] && break; sleep 0.5; done
{ clear; echo "tailremote-pve test guest: Linux $(uname -r)"; echo "framebuffer: $(cat /sys/class/graphics/fb0/virtual_size)"; echo; } >/dev/tty1
for m in SNDMODS; do a=; [ "$m" = snd-hda-intel ] && a=single_cmd=1; insmod "/lib/modules/snd/$m.ko" $a 2>/dev/null; done
# Emulated HDA codec probing can time out under TCG: reload the controller until a PCM shows up.
for i in 1 2 3; do [ -e /dev/snd/pcmC0D0p ] && break; rmmod snd_hda_intel 2>/dev/null; sleep 1; insmod /lib/modules/snd/snd-hda-intel.ko single_cmd=1 2>/dev/null; sleep 2; done
echo "guest-ready" >/dev/ttyS0
exec setsid -c sh -i </dev/tty1 >/dev/tty1 2>&1
EOF
  sed -i "s|SNDMODS|$SND|" "$V/init"
  python3 "$HERE/mkcpio.py" "$V" "$GUEST/initramfs-vgpu.gz"
fi

# ---- VMs, started the way Proxmox starts them (VNC on a password-protected unix socket) ----
rm -f "$RUN"/*.vnc "$RUN"/*.qmp "$RUN"/*.pid "$RUN"/serial-*.log
qemu_common=(-nodefaults -machine pc -vga std -device qemu-xhci -device usb-tablet -daemonize)
for id in 101 102; do
  qemu-system-x86_64 "${qemu_common[@]}" -m 128 -boot menu=on,splash-time=60000 -name "vm$id" \
    -vnc "unix:$RUN/$id.vnc,password=on" -qmp "unix:$RUN/$id.qmp,server=on,wait=off" -pidfile "$RUN/$id.pid"
done
qemu-system-x86_64 "${qemu_common[@]}" -m 128 -boot menu=on,splash-time=60000 -name vm104 \
  -vnc "unix:$RUN/104.vnc,password=on" -qmp "unix:$RUN/104.qmp,server=on,wait=off" -pidfile "$RUN/104.pid" \
  -display dbus,p2p=yes
printf 'name: bios-test\nmemory: 128\n[snapshot]\nname: not-this-one\n' > "$RUN/conf/101.conf"
printf 'name: second-vm\n' > "$RUN/conf/102.conf"
printf 'name: dbus-bios\nargs: -display dbus,p2p=yes\n' > "$RUN/conf/104.conf"
# Display-less VMs, started like qemu-server does for `vga: serial0` (no VNC server).
for id in 105 106; do
  qemu-system-x86_64 -nodefaults -machine pc -m 64 -vga none -display none -daemonize -name "vm$id" \
    -chardev "socket,id=s0,path=$RUN/$id.serial0,server=on,wait=off" -serial chardev:s0 \
    -qmp "unix:$RUN/$id.qmp,server=on,wait=off" -pidfile "$RUN/$id.pid"
done
printf 'name: serial-only\nvga: serial0\nserial0: socket\n' > "$RUN/conf/105.conf"
printf 'name: undeclared-headless\n' > "$RUN/conf/106.conf"
touch "$RUN/103.qmp"; echo 999999 > "$RUN/103.pid"   # stale: VM not running, must not be listed

LDIR="$WORK/linux-guest"; mkdir -p "$LDIR"; : > "$LDIR/serial.log"
qemu-system-x86_64 "${qemu_common[@]}" -cpu max -smp 2 -m 384 -name linux-guest \
  -kernel "$KERNEL" -initrd "$GUEST/initramfs.gz" -append "vga=0x318 console=ttyS0 quiet" \
  -serial "file:$LDIR/serial.log" -vnc "unix:$LDIR/110.vnc,password=on" \
  -qmp "unix:$LDIR/110.qmp,server=on,wait=off" -pidfile "$LDIR/110.pid"
pids+=("$(cat "$LDIR/110.pid")")

CDIR="$WORK/vgpu-guest"; mkdir -p "$CDIR"; : > "$CDIR/serial.log"
qemu-system-x86_64 -nodefaults -machine pc -vga none -device virtio-vga -device qemu-xhci -device usb-tablet \
  -daemonize -cpu max -smp 2 -m 512 -name vgpu-guest \
  -kernel "$KERNEL" -initrd "$GUEST/initramfs-vgpu.gz" -append "console=ttyS0 quiet" \
  -serial "file:$CDIR/serial.log" -vnc "unix:$CDIR/120.vnc,password=on" \
  -qmp "unix:$CDIR/120.qmp,server=on,wait=off" -pidfile "$CDIR/120.pid" \
  -audiodev dbus,id=snd0 -device intel-hda -device hda-duplex,audiodev=snd0,mixer=off \
  -chardev qemu-vdagent,id=vdagent,name=vdagent,clipboard=on -device virtio-serial-pci \
  -device virtserialport,chardev=vdagent,name=com.redhat.spice.0 \
  -display dbus,p2p=yes,audiodev=snd0
pids+=("$(cat "$CDIR/120.pid")")

# ---- CLI checks ----
sleep 2
"$AGENT" list --run-dir "$RUN" --conf-dir "$RUN/conf" 2>&1 | tee "$OUT/list.txt"
grep -q 'vm-101 .*720x400 .*vnc .*bios-test (101)' "$OUT/list.txt"
grep -q 'vm-102 .*vnc .*second-vm (102)' "$OUT/list.txt"
grep -q 'vm-104 .*dbus .*dbus-bios (104)' "$OUT/list.txt"
grep -q 'vm-105 .*no display .*\[vga: serial0\]' "$OUT/list.txt"
grep -q 'vm-106 .*no display' "$OUT/list.txt"
! grep -q 'probe vm-10[56]' "$OUT/list.txt"
"$AGENT" snapshot 105 "$OUT/vm105.ppm" --run-dir "$RUN" --conf-dir "$RUN/conf" > "$OUT/snap105.txt" 2>&1 && exit 1
grep -q 'no graphical display' "$OUT/snap105.txt"
! grep -q 'vm-103' "$OUT/list.txt"
"$AGENT" snapshot 101 "$OUT/vm101.ppm" --run-dir "$RUN" --conf-dir "$RUN/conf"

# ---- Scenario A: Proxmox discovery + SeaBIOS ----
TOKEN_A=e2e-a-$RANDOM$RANDOM$RANDOM
"$AGENT" serve --port "$PORT_A" --token "$TOKEN_A" --web-dir "$REPO/web" \
  --run-dir "$RUN" --conf-dir "$RUN/conf" > "$OUT/agent-a.log" 2>&1 &
pids+=($!)
sleep 2
node "$HERE/viewer_e2e.mjs" bios "http://127.0.0.1:$PORT_A/?token=$TOKEN_A" "$OUT"
# The viewer only lists VMs that have something to show.
curl -s -c "$OUT/cj" -H 'Content-Type: application/json' -d "{\"token\":\"$TOKEN_A\"}" \
  "http://127.0.0.1:$PORT_A/api/auth" -o /dev/null
curl -s -b "$OUT/cj" "http://127.0.0.1:$PORT_A/api/status" > "$OUT/status-a.json"
grep -q '"vm-104"' "$OUT/status-a.json"
! grep -q '"vm-10[56]"' "$OUT/status-a.json"

# ---- Scenario B: explicit --vm + Linux guest ----
for _ in $(seq 1 60); do grep -q guest-ready "$LDIR/serial.log" && break; sleep 2; done
grep -q guest-ready "$LDIR/serial.log" || { echo "[e2e] linux guest did not boot"; exit 1; }
TOKEN_B=e2e-b-$RANDOM$RANDOM$RANDOM
"$AGENT" serve --port "$PORT_B" --token "$TOKEN_B" --web-dir "$REPO/web" --no-proxmox \
  --vm "id=110,name=linux-guest,qmp=$LDIR/110.qmp" > "$OUT/agent-b.log" 2>&1 &
pids+=($!)
sleep 2
node "$HERE/viewer_e2e.mjs" linux "http://127.0.0.1:$PORT_B/?token=$TOKEN_B" "$OUT" \
  --serial "$LDIR/serial.log" --qmp "$LDIR/110.qmp"

# ---- Scenario C: tier 1, D-Bus display + virtio-gpu ----
for _ in $(seq 1 60); do grep -q guest-ready "$CDIR/serial.log" && break; sleep 2; done
grep -q guest-ready "$CDIR/serial.log" || { echo "[e2e] virtio-gpu guest did not boot"; exit 1; }
TOKEN_C=e2e-c-$RANDOM$RANDOM$RANDOM
"$AGENT" serve --port "$PORT_C" --token "$TOKEN_C" --web-dir "$REPO/web" --no-proxmox \
  --vm "id=120,name=vgpu-guest,qmp=$CDIR/120.qmp,dbus=on" > "$OUT/agent-c.log" 2>&1 &
pids+=($!)
sleep 2
node "$HERE/viewer_e2e.mjs" linux "http://127.0.0.1:$PORT_C/?token=$TOKEN_C" "$OUT/tier1" \
  --serial "$CDIR/serial.log" --expect any --anim 8 --min-fps "$MIN_FPS_DBUS" --resize 1000x600 \
  --audio --clipboard
grep -q 'connected via QEMU D-Bus display.*audio, clipboard' "$OUT/agent-c.log"

if grep -q 'damage mismatch' "$OUT"/agent-*.log; then
  echo "[e2e] incremental frames differ from full frames:"; grep -h 'damage mismatch' "$OUT"/agent-*.log | head; exit 1
fi
if grep -qE 'ERROR: AddressSanitizer|runtime error:' "$OUT"/agent-*.log; then
  echo "[e2e] sanitizer reports in agent logs"; exit 1
fi
echo "[e2e] all scenarios passed (artifacts in $OUT)"
