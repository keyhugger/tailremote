# 09 — Clipboard between the browser and the VM

**Changes anything:** no. Needs test 07 and the SPICE agent running in Windows.

## Why

Text copied in the VM should reach the user's clipboard, and Ctrl+V in the viewer should paste
the user's clipboard into the VM. Browsers only allow pages to use the clipboard directly in a
**secure context** (HTTPS or `localhost`). Over plain `http://NODE_IP` the viewer falls back
to the browser's paste event and a **Copy** button. Only text is exchanged; files are refused
and never written to the node.

## Steps

Do part A twice, (1) over `http://NODE_IP:PORT/…` and (2) through an SSH tunnel as
`localhost`. For (2), on the workstation:

```bash
ssh -N -L 7444:127.0.0.1:PORT NODE
```

then use `http://localhost:7444/display/vm-DBUS_VM?token=…`. If the agent runs with `--listen`
on a specific address, tunnel to that address instead of `127.0.0.1`.

**A. [HUMAN] Text both ways.** Ask the user, with the viewer focused on `DBUS_VM`:
1. "In Windows, open Notepad, type `guest-to-browser äöü €`, select it and press Ctrl+C. Then
   paste into an editor on your own computer. Did it arrive exactly? Did a **Copy** button
   appear in the viewer instead?"
2. "On your own computer, copy `browser-to-guest Grüße 你好 🚀`. Click into the viewer, click
   into Notepad in Windows and press Ctrl+V. Did exactly that text appear?"
3. "Copy a large text locally (a few pages) and paste it into Notepad the same way. Complete,
   and how long did it take?"

**B. [HUMAN] Files are refused.** Ask: "Copy a file on your own computer (in Explorer or
Finder), then press Ctrl+V in the viewer. What message did you see?" Then check nothing was
written on the node:

```bash
ls -la /root/Downloads 2>&1 | head -3; journalctl -u tailremote-pve --since '-10min' --no-pager | grep -i clipboard | tail -5
```

## Expected

- A1/A2 work over both URLs. Over plain HTTP, A1 may show a **Copy** button that completes
  the copy when clicked; A2 should still work through the paste event. Record exactly what
  happened in each mode.
- Non-ASCII text survives unchanged both ways; large text arrives complete.
- B: a message like "Only text can be pasted into VMs."; `/root/Downloads` doesn't exist
  (or is unchanged).

## Record

The user's answers for each mode, which browser and OS, and the log lines.

## If it fails

- No `clipboard` in the agent's connection line: test 07's `clipboard=vnc` isn't active.
- Clipboard listed but nothing arrives in Windows: the SPICE agent isn't running in the guest.
- From the workstation's browser devtools (Network tab), the status code of `/api/clipboard`
  requests: 409 means the agent couldn't match the request to a viewer session; 501 means no
  clipboard channel.
