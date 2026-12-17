#!/usr/bin/env bash
# Build the tailremote-pve .deb for the Debian/Ubuntu release this runs on.
#
#   pve/packaging/build-deb.sh [out-dir]
#
# Run it on (or in a container of) the target release: Proxmox VE 8 = Debian 12 bookworm,
# Proxmox VE 9 = Debian 13 trixie. Library dependencies are computed with dpkg-shlibdeps on
# that release, and the unit tests must pass before a package is produced.
#
# Build requirements:
#   apt install build-essential cmake pkg-config dpkg-dev libssl-dev libx264-dev libglib2.0-dev
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
PVE=$(cd "$HERE/.." && pwd)
REPO=$(cd "$PVE/.." && pwd)
OUT=$(realpath -m "${1:-$REPO/dist}")
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

. /etc/os-release
CODENAME=${VERSION_CODENAME:-unknown}
ARCH=$(dpkg --print-architecture)
UPSTREAM=$(sed -n 's/^  set(TAILREMOTE_VERSION "\(.*\)")$/\1/p' "$PVE/CMakeLists.txt" | head -1)
[ -n "$UPSTREAM" ] || { echo "cannot read TAILREMOTE_VERSION from pve/CMakeLists.txt" >&2; exit 1; }
# Snapshot builds from a git checkout carry the commit, e.g. 0.2.0~git20261217.1b3c450-1~bookworm.
if [ -z "${RELEASE:-}" ] && git -C "$REPO" rev-parse --short HEAD >/dev/null 2>&1; then
  UPSTREAM="$UPSTREAM~git$(git -C "$REPO" log -1 --format=%cd --date=format:%Y%m%d).$(git -C "$REPO" rev-parse --short HEAD)"
fi
VERSION="$UPSTREAM-1~$CODENAME"
PKG=tailremote-pve
DEB="$OUT/${PKG}_${VERSION}_${ARCH}.deb"
echo "[deb] building $PKG $VERSION for $PRETTY_NAME ($ARCH)"

# ---- build, test, stage ----
BUILD="$WORK/build"
STAGE="$WORK/stage"
cmake -S "$PVE" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DTAILREMOTE_VERSION="$UPSTREAM" >/dev/null
cmake --build "$BUILD" --parallel "$(nproc)"
ctest --test-dir "$BUILD" --output-on-failure
DESTDIR="$STAGE" cmake --install "$BUILD" --prefix /usr --strip >/dev/null

# Debian docs: copyright, README, changelog.
DOC="$STAGE/usr/share/doc/$PKG"
mkdir -p "$DOC"
cp "$PVE/README.md" "$DOC/README.md"
{
  echo "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/"
  echo "Upstream-Name: tailremote-pve"
  echo "Source: https://github.com/keyhugger/tailremote"
  echo
  echo "Files: *"
  echo "License: AGPL-3.0"
  echo " Fork of TailRemote (https://github.com/LewisOrton/tailremote), AGPL-3.0."
  echo " Third-party components: see THIRD_PARTY_LICENSES.md in the source tree."
  echo
  echo "License: AGPL-3.0"
  sed 's/^/ /; s/^ $/ ./' "$REPO/LICENSE"
} > "$DOC/copyright"
printf '%s (%s) %s; urgency=medium\n\n  * Snapshot build.\n\n -- tailremote-pve packagers <noreply@users.noreply.github.com>  %s\n' \
  "$PKG" "$VERSION" "$CODENAME" "$(date -R)" | gzip -9n > "$DOC/changelog.Debian.gz"

MAN="$STAGE/usr/share/man/man1"
mkdir -p "$MAN"
gzip -9n -c "$HERE/tailremote-pve.1" > "$MAN/tailremote-pve.1.gz"

# ---- dependencies from the actual binary ----
mkdir -p "$WORK/shlibs/debian"
printf 'Source: %s\n\nPackage: %s\nArchitecture: any\n' "$PKG" "$PKG" > "$WORK/shlibs/debian/control"
DEPENDS=$(cd "$WORK/shlibs" && dpkg-shlibdeps -O "$STAGE/usr/bin/tailremote-pve" 2>/dev/null | sed -n 's/^shlibs:Depends=//p')
[ -n "$DEPENDS" ] || { echo "dpkg-shlibdeps produced no dependencies" >&2; exit 1; }

# ---- control + maintainer scripts ----
mkdir -p "$STAGE/DEBIAN"
SIZE=$(du -sk --exclude=DEBIAN "$STAGE" | cut -f1)
cat > "$STAGE/DEBIAN/control" <<EOF
Package: $PKG
Version: $VERSION
Architecture: $ARCH
Maintainer: tailremote-pve packagers <noreply@users.noreply.github.com>
Installed-Size: $SIZE
Depends: $DEPENDS
Suggests: libva2, intel-media-va-driver | mesa-va-drivers
Section: admin
Priority: optional
Homepage: https://github.com/keyhugger/tailremote
Description: agentless browser streaming of Proxmox / QEMU virtual machines
 Runs on a Proxmox VE node and streams any running VM (BIOS, installers,
 any guest OS) to a web browser over WebRTC, with nothing installed in the
 guest. VMs are attached through QEMU's own display interfaces: the D-Bus
 display (60 fps, guest resize) when enabled, VNC otherwise.
 .
 The service is installed but not started: it gives console access to every
 VM on the node. See /usr/share/doc/tailremote-pve/README.md.
EOF

cat > "$STAGE/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
DEFAULTS=/etc/default/tailremote-pve
if [ "$1" = configure ]; then
    # Generated once, root-only, never printed (apt logs installer output).
    if [ ! -e "$DEFAULTS" ]; then
        umask 077
        TOKEN=$(od -An -tx1 -N24 /dev/urandom | tr -d ' \n')
        cat > "$DEFAULTS" <<EOT
# Arguments for tailremote-pve.service (see: tailremote-pve --help).
# The token grants console access to every VM on this node: keep it secret.
# Add e.g. --listen vmbr0 to serve only on the management network (see: man tailremote-pve).
TAILREMOTE_PVE_ARGS="--token $TOKEN"
EOT
        chmod 600 "$DEFAULTS"
    fi
    if [ -d /run/systemd/system ]; then
        systemctl --system daemon-reload >/dev/null || true
        # Upgrades restart a running service; fresh installs leave it stopped and disabled.
        if [ -n "$2" ]; then
            deb-systemd-invoke try-restart tailremote-pve.service >/dev/null || true
        fi
    fi
    if [ -z "$2" ]; then
        echo "tailremote-pve installed (not started)."
        echo "  Start:      systemctl enable --now tailremote-pve"
        echo "  Viewer URL: http://<this-node>:7444/?token=<token from $DEFAULTS>"
        echo "  VMs:        tailremote-pve list"
    fi
fi
exit 0
EOF

cat > "$STAGE/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] && [ -d /run/systemd/system ]; then
    deb-systemd-invoke stop tailremote-pve.service >/dev/null || true
fi
exit 0
EOF

cat > "$STAGE/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] || [ "$1" = purge ]; then
    if command -v deb-systemd-helper >/dev/null; then
        deb-systemd-helper disable tailremote-pve.service >/dev/null || true
    fi
fi
if [ "$1" = purge ]; then
    rm -f /etc/default/tailremote-pve
    if command -v deb-systemd-helper >/dev/null; then
        deb-systemd-helper purge tailremote-pve.service >/dev/null || true
    fi
fi
if [ -d /run/systemd/system ]; then
    systemctl --system daemon-reload >/dev/null || true
fi
exit 0
EOF
chmod 755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/prerm" "$STAGE/DEBIAN/postrm"

# Root-owned files with sane permissions, whoever builds.
find "$STAGE" -path "$STAGE/DEBIAN" -prune -o -type d -exec chmod 755 {} +
find "$STAGE/usr/share" -type f -exec chmod 644 {} +
chmod 644 "$STAGE/usr/lib/systemd/system/tailremote-pve.service"
(cd "$STAGE" && find usr -type f -exec md5sum {} + | sort -k2) > "$STAGE/DEBIAN/md5sums"

mkdir -p "$OUT"
dpkg-deb --root-owner-group -Zxz --build "$STAGE" "$DEB" >/dev/null
echo "[deb] $DEB"
dpkg-deb --info "$DEB" | sed -n 's/^ \(Depends\|Installed-Size\):/  \1:/p'
