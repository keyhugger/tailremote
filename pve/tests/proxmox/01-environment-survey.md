# 01 — Environment survey

**Changes anything:** no.

## Why

The results of every later test depend on these facts. The most important is the **QEMU
version**: QEMU 9 and later (Proxmox 8.2+) send the VM's picture through shared memory, a path
that has only been tested against a simulated QEMU so far. QEMU 8 sends pixels inline over
the socket.

## Steps

On the node:

```bash
pveversion
```

```bash
kvm --version
```

```bash
kvm -display help | grep -i dbus
```

```bash
. /etc/os-release; echo "$PRETTY_NAME ($VERSION_CODENAME)"
```

```bash
lscpu | grep -E 'Model name|^CPU\(s\)|Thread|Socket'; free -h | head -2
```

```bash
grep -m1 -o -w -E 'avx512f|avx2|sse4_2' /proc/cpuinfo | sort -u | tr '\n' ' '; echo
```

```bash
lspci | grep -i -E 'vga|3d|display'
```

```bash
dpkg-query -W tailremote-pve 2>/dev/null || echo "tailremote-pve not installed"; systemctl is-active tailremote-pve
```

```bash
qm list
```

For each of `DBUS_VM`, `VNC_VM` and `NODISPLAY_VM`, record the display-related config:

```bash
for id in DBUS_VM VNC_VM NODISPLAY_VM; do echo "== $id"; qm config $id | grep -E '^(name|ostype|machine|vga|args|audio0|serial0|agent):'; done
```

## Expected

- `kvm -display help` lists `dbus`. Without it, tier 1 (D-Bus) can't work on this node:
  record it and skip tests 05–09, which need it.
- `DBUS_VM` has `-display dbus,p2p=yes` in `args`; `VNC_VM` doesn't.
- `NODISPLAY_VM` has `vga: serial0` (or `none`).

## Record

All outputs above, verbatim. Especially: QEMU version, CPU model, and whether AVX2/AVX-512
are present (the agent's colour conversion uses AVX2 when available).
