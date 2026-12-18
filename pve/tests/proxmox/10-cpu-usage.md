# 10 — CPU usage on the node

**Changes anything:** restarts the agent service (twice). **Needs OK** for each restart.

## Why

The node has no GPU, so the agent encodes video in software (x264). This measures what one
viewer costs in typical situations. It also compares the changed-region path (since 0.3.2) with
whole-frame processing (`TR_PVE_NO_DAMAGE=1`) on real Windows content.

## Steps

1. **Needs OK.** Turn verification off (it adds CPU) and restart:

   ```bash
   sed -i '/^TR_DAMAGE_VERIFY=/d;/^TR_PVE_NO_DAMAGE=/d' /etc/default/tailremote-pve && systemctl restart tailremote-pve
   ```

2. Define a 30-second CPU meter for the agent process (on the node; paste once per shell):

   ```bash
   agentcpu() { P=$(pidof tailremote-pve); T=$(getconf CLK_TCK); a=$(awk '{print $14+$15}' /proc/$P/stat); sleep 30; b=$(awk '{print $14+$15}' /proc/$P/stat); awk -v d=$((b-a)) -v t=$T 'BEGIN{printf "agent CPU: %.1f%% of one core\n", d*100/t/30}'; }
   ```

3. **[HUMAN]** The user opens the viewer on `DBUS_VM` in their normal desktop browser, at the
   window size they would normally use (note it, and whether **Match my screen** is on). For
   each scenario, tell the user what to do, wait 5 seconds, then run `agentcpu`:

   | # | Scenario | User does |
   |---|---|---|
   | a | No viewer | closes all viewer tabs |
   | b | Idle desktop | viewer open, hands off |
   | c | Typing | types continuously in Notepad |
   | d | Window drag | drags a window around without stopping |
   | e | Video | plays a video full screen in the guest |

   During d and e, also read what the user's session is streaming (on the workstation):

   ```bash
   printf '{"token":"%s"}' "$TOKEN" | curl -s -c /tmp/trcj -H 'Content-Type: application/json' --data-binary @- http://NODE_IP:PORT/api/auth -o /dev/null; curl -s -b /tmp/trcj http://NODE_IP:PORT/api/status | python3 -c 'import json,sys; [print(s.get("width"),"x",s.get("height"),"fps",s.get("fps"),s.get("encoder"),"frames",s.get("framesEncoded")) for s in json.load(sys.stdin).get("sessions",[])]'; rm -f /tmp/trcj
   ```

4. Record the encoder settings the agent chose:

   ```bash
   journalctl -u tailremote-pve --since '-15min' --no-pager | grep '\[x264\]' | tail -3
   ```

5. **Needs OK.** Comparison without the changed-region path:

   ```bash
   echo 'TR_PVE_NO_DAMAGE=1' >> /etc/default/tailremote-pve && systemctl restart tailremote-pve
   ```

   Repeat scenarios c, d and e (the user reopens the viewer after the restart).

6. **Needs OK.** Back to normal:

   ```bash
   sed -i '/^TR_PVE_NO_DAMAGE=/d' /etc/default/tailremote-pve && systemctl restart tailremote-pve
   ```

## Expected

Rough guide for a 1080p-class stream on a recent server CPU: a few % idle, ~10–25 % of one
core while typing, ~20–50 % for window drags and full-screen video. The changed-region path
should be lower than `TR_PVE_NO_DAMAGE=1` for c and d; video changes most of the screen, so
expect about the same for e. Numbers depend heavily on the CPU and stream size: the point is
to measure, not to match.

## Record

A table: scenario × (CPU %, stream size, fps) for both modes, the `[x264]` lines, the browser
window size, and the CPU model from test 01.
