# 12 — Network and security

**Changes anything:** only if the user chooses to set `--listen` (step 4); **Needs OK** for that.

## Why

The agent serves plain HTTP with a token on the LAN. It must refuse requests without a valid
token, never write uploaded files onto the hypervisor, and be restrictable to one network.

## Steps

1. Without a token (on the workstation):

   ```bash
   curl -s -o /dev/null -w '%{http_code}\n' http://NODE_IP:PORT/api/status
   ```

2. With a wrong token (run once only: repeated failures are rate-limited):

   ```bash
   printf '{"token":"%s"}' "wrong-token" | curl -s -o /dev/null -w '%{http_code}\n' -H 'Content-Type: application/json' --data-binary @- http://NODE_IP:PORT/api/auth
   ```

3. File upload is refused, even with a valid token:

   ```bash
   printf '{"token":"%s"}' "$TOKEN" | curl -s -c /tmp/trcj -H 'Content-Type: application/json' --data-binary @- http://NODE_IP:PORT/api/auth -o /dev/null; curl -s -b /tmp/trcj -X POST --data-binary 'test' -w ' -> %{http_code}\n' http://NODE_IP:PORT/api/files/upload; rm -f /tmp/trcj
   ```

   On the node, nothing was written:

   ```bash
   ls -la /root/Downloads 2>&1 | head -3
   ```

4. Listening sockets, and optionally restricting them (on the node):

   ```bash
   ss -ltnp | grep tailremote; ss -lunp | grep tailremote
   ```

   Ask the user whether the agent should only be reachable on one interface or address (e.g.
   the management bridge `vmbr0`). If yes (**Needs OK**, restarts the agent; replace `vmbr0`
   with their choice):

   ```bash
   sed -i 's/^TAILREMOTE_PVE_ARGS="/TAILREMOTE_PVE_ARGS="--listen vmbr0 /' /etc/default/tailremote-pve && systemctl restart tailremote-pve && sleep 2 && ss -ltnp | grep tailremote
   ```

   With a viewer open, the UDP media sockets should also be bound to that address:

   ```bash
   ss -lunp | grep tailremote
   ```

5. Proxmox firewall:

   ```bash
   pve-firewall status
   ```

   If it's enabled, viewers need TCP `PORT` and UDP to the node (WebRTC media uses a random UDP
   port per session). Record whether viewing worked through it, and which rules were needed.

## Expected

- 1: `401`. 2: `401`. 3: `501`, and `/root/Downloads` doesn't exist.
- 4: TCP on `PORT`. With `--listen`, only on the chosen address, and the viewer still works
  through it.

## Record

All status codes, the `ss` output before and after, the firewall status, and whether the
user kept `--listen`.
