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
# Scenario B - explicit --vm: a Linux/busybox guest. Typed commands (physical-keyboard Shift
#   events and touch-style modifier flags) must reach the guest shell, sustained motion is
#   measured, and a VM reset must be followed through 1024x768 -> 720x400 -> 1024x768.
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
mkdir -p "$RUN/conf" "$GUEST" "$OUT"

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

# ---- VMs, started the way Proxmox starts them (VNC on a password-protected unix socket) ----
rm -f "$RUN"/*.vnc "$RUN"/*.qmp "$RUN"/*.pid "$RUN"/serial-*.log
qemu_common=(-nodefaults -machine pc -vga std -device qemu-xhci -device usb-tablet -daemonize)
for id in 101 102; do
  qemu-system-x86_64 "${qemu_common[@]}" -m 128 -boot menu=on,splash-time=60000 -name "vm$id" \
    -vnc "unix:$RUN/$id.vnc,password=on" -qmp "unix:$RUN/$id.qmp,server=on,wait=off" -pidfile "$RUN/$id.pid"
done
printf 'name: bios-test\nmemory: 128\n[snapshot]\nname: not-this-one\n' > "$RUN/conf/101.conf"
printf 'name: second-vm\n' > "$RUN/conf/102.conf"
touch "$RUN/103.qmp"; echo 999999 > "$RUN/103.pid"   # stale: VM not running, must not be listed

LDIR="$WORK/linux-guest"; mkdir -p "$LDIR"; : > "$LDIR/serial.log"
qemu-system-x86_64 "${qemu_common[@]}" -cpu max -smp 2 -m 384 -name linux-guest \
  -kernel "$KERNEL" -initrd "$GUEST/initramfs.gz" -append "vga=0x318 console=ttyS0 quiet" \
  -serial "file:$LDIR/serial.log" -vnc "unix:$LDIR/110.vnc,password=on" \
  -qmp "unix:$LDIR/110.qmp,server=on,wait=off" -pidfile "$LDIR/110.pid"
pids+=("$(cat "$LDIR/110.pid")")

# ---- CLI checks ----
sleep 2
"$AGENT" list --run-dir "$RUN" --conf-dir "$RUN/conf" | tee "$OUT/list.txt"
grep -q 'vm-101 .*720x400 .*bios-test (101)' "$OUT/list.txt"
grep -q 'vm-102 .*second-vm (102)' "$OUT/list.txt"
! grep -q 'vm-103' "$OUT/list.txt"
"$AGENT" snapshot 101 "$OUT/vm101.ppm" --run-dir "$RUN" --conf-dir "$RUN/conf"

# ---- Scenario A: Proxmox discovery + SeaBIOS ----
TOKEN_A=e2e-a-$RANDOM$RANDOM$RANDOM
"$AGENT" serve --port "$PORT_A" --token "$TOKEN_A" --web-dir "$REPO/web" \
  --run-dir "$RUN" --conf-dir "$RUN/conf" > "$OUT/agent-a.log" 2>&1 &
pids+=($!)
sleep 2
node "$HERE/viewer_e2e.mjs" bios "http://127.0.0.1:$PORT_A/?token=$TOKEN_A" "$OUT"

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

if grep -qE 'ERROR: AddressSanitizer|runtime error:' "$OUT"/agent-*.log; then
  echo "[e2e] sanitizer reports in agent logs"; exit 1
fi
echo "[e2e] all scenarios passed (artifacts in $OUT)"
