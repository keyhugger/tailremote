#!/usr/bin/env bash
# Install-test a tailremote-pve .deb on a clean system of its target release (run as root,
# e.g. in a fresh debian:bookworm container). Exercises the package as a user would get it.
#
#   pve/packaging/test-deb.sh <tailremote-pve_*.deb>
set -euo pipefail

DEB=$(realpath "${1:?usage: test-deb.sh <deb>}")
export DEBIAN_FRONTEND=noninteractive
fail() { echo "FAIL: $*" >&2; exit 1; }
ok() { echo "ok: $*"; }

apt-get update -qq
apt-get install -y -qq --no-install-recommends curl ca-certificates >/dev/null

# 1. Dependencies resolve from the release's own archive.
LOG=$(mktemp)
apt-get install -y --no-install-recommends "$DEB" >"$LOG" 2>&1 || { cat "$LOG"; fail "apt install"; }
ok "installed with dependencies: $(dpkg-query -W -f='${Version}' tailremote-pve)"
grep -q "installed (not started)" "$LOG" || fail "install message missing"

# 2. Binary runs and finds its libraries.
tailremote-pve --version | grep -q "tailremote-pve " || fail "--version"
ok "$(tailremote-pve --version)"

# 3. Token: generated once, root-only, never printed into apt's output.
DEF=/etc/default/tailremote-pve
[ -f "$DEF" ] || fail "$DEF missing"
[ "$(stat -c '%a %U' "$DEF")" = "600 root" ] || fail "$DEF permissions: $(stat -c '%a %U' "$DEF")"
TOKEN=$(sed -n 's/^TAILREMOTE_PVE_ARGS="--token \([0-9a-f]\{48\}\)"$/\1/p' "$DEF")
[ -n "$TOKEN" ] || fail "no 48-hex token in $DEF"
! grep -q "$TOKEN" "$LOG" || fail "token leaked into install output"
ok "token generated (mode 600, not logged)"

# 4. The service's command line serves the packaged viewer and enforces the token.
#    (Containers have no systemd: start it the way the unit does, from /.)
EXEC=$(sed -n 's/^ExecStart=//p' /usr/lib/systemd/system/tailremote-pve.service)
[ "$EXEC" = '/usr/bin/tailremote-pve serve $TAILREMOTE_PVE_ARGS' ] || fail "unexpected ExecStart: $EXEC"
. "$DEF"
# shellcheck disable=SC2086 # word splitting of the args is what systemd does too
(cd / && exec /usr/bin/tailremote-pve serve $TAILREMOTE_PVE_ARGS --port 17480 --no-proxmox \
    --vm "id=probe,vnc=unix:/nonexistent" >/tmp/pve.log 2>&1) &
PID=$!
trap 'kill $PID 2>/dev/null || true' EXIT
for _ in $(seq 1 50); do curl -s -o /dev/null http://127.0.0.1:17480/ && break; sleep 0.1; done
[ "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:17480/)" = 200 ] || { cat /tmp/pve.log; fail "viewer page"; }
grep -q "/usr/share/tailremote-pve/web" /tmp/pve.log || fail "packaged web assets not used"
[ "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:17480/api/status)" = 401 ] || fail "status without token"
curl -s -c /tmp/cj -H 'Content-Type: application/json' -d "{\"token\":\"wrong-$TOKEN\"}" \
    -o /dev/null -w '%{http_code}' http://127.0.0.1:17480/api/auth | grep -q 401 || fail "wrong token accepted"
curl -s -c /tmp/cj -H 'Content-Type: application/json' -d "{\"token\":\"$TOKEN\"}" \
    -o /dev/null http://127.0.0.1:17480/api/auth
curl -s -b /tmp/cj http://127.0.0.1:17480/api/status | grep -q '"vm-probe"' || fail "status with token"
kill $PID; wait $PID 2>/dev/null || true
trap - EXIT
ok "service command line serves the viewer; token enforced"

# 5. Unit file is valid.
if command -v systemd-analyze >/dev/null; then
    systemd-analyze verify /usr/lib/systemd/system/tailremote-pve.service 2>&1 | grep -v "pve-cluster.service" \
        | grep -q . && fail "systemd-analyze verify" || true
    ok "systemd unit verifies"
fi

# 6. Reinstall keeps the token; remove keeps config; purge deletes it.
apt-get install -y -qq --reinstall "$DEB" >/dev/null 2>&1
grep -q "$TOKEN" "$DEF" || fail "token changed on reinstall"
apt-get remove -y -qq tailremote-pve >/dev/null 2>&1
[ ! -e /usr/bin/tailremote-pve ] && [ -f "$DEF" ] || fail "remove"
apt-get purge -y -qq tailremote-pve >/dev/null 2>&1
[ ! -e "$DEF" ] || fail "purge left $DEF"
ok "reinstall keeps token; remove keeps config; purge removes it"
echo "PACKAGE TEST PASSED"
