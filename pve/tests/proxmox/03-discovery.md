# 03 — VM discovery

**Changes anything:** no.

## Why

The agent finds running VMs through Proxmox's QMP sockets and configs, picks a transport per VM
(D-Bus or VNC), and must keep display-less VMs out of the viewer.

## Steps

On the node:

```bash
time tailremote-pve list
```

```bash
qm list | awk 'NR==1 || $3=="running"'
```

Take one snapshot over each transport (writes a small image to `/tmp`, removed afterwards):

```bash
tailremote-pve snapshot VNC_VM /tmp/trtest-vnc.ppm && head -c 20 /tmp/trtest-vnc.ppm | head -2
```

```bash
tailremote-pve snapshot DBUS_VM /tmp/trtest-dbus.ppm && head -c 20 /tmp/trtest-dbus.ppm | head -2
```

```bash
tailremote-pve snapshot NODISPLAY_VM /tmp/trtest-none.ppm; echo "exit code $?"
```

```bash
rm -f /tmp/trtest-*.ppm
```

Check what the viewer is offered, on the workstation (uses `$TOKEN` from the README):

```bash
printf '{"token":"%s"}' "$TOKEN" | curl -s -c /tmp/trcj -H 'Content-Type: application/json' --data-binary @- http://NODE_IP:PORT/api/auth -o /dev/null -w '%{http_code}\n'
```

```bash
curl -s -b /tmp/trcj http://NODE_IP:PORT/api/status | python3 -c 'import json,sys; d=json.load(sys.stdin); [print(x["id"], x["pixelWidth"], x["pixelHeight"], x["refreshRate"], x.get("name"), "fixed-size" if "modes" in x else "resizable") for x in d["displays"]]'; rm -f /tmp/trcj
```

## Expected

- `list` finishes in a few seconds. Every **running** VM appears once; stopped VMs don't.
- `DBUS_VM` shows transport `dbus`; `VNC_VM` shows `vnc`; `NODISPLAY_VM` shows
  `no display [vga: serial0]`. No `probe … no RFB greeting` errors.
- Snapshots: `P6` and the VM's resolution. The display-less VM fails quickly with
  `no graphical display (…); use the Proxmox serial console` and a non-zero exit code.
- `/api/auth` returns 200; `/api/status` lists the streamable VMs only. `DBUS_VM` is
  `resizable` with refresh 60; VNC VMs are `fixed-size` with refresh 30.

## Record

The `list` output and timing, the snapshot lines, and the display list.

## If it fails

```bash
ls -la /var/run/qemu-server/ | head -30
```

```bash
journalctl -u tailremote-pve --since '-10min' --no-pager | grep -E '\[vm\]|\[qdbus\]|error' | tail -30
```
