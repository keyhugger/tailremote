# Minimal newc cpio writer (no cpio binary needed) for the e2e test guest initramfs.
import os, sys, gzip, stat
root, out = sys.argv[1], sys.argv[2]
buf = bytearray(); ino = 1
def add(name, st, data=b'', rdev=(0, 0)):
    global ino
    hdr = "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X" % (
        ino, st, 0, 0, 1, 0, len(data), 0, 0, rdev[0], rdev[1], len(name) + 1, 0)
    ino += 1
    buf.extend(hdr.encode() + name.encode() + b'\0')
    while len(buf) % 4: buf.append(0)
    buf.extend(data)
    while len(buf) % 4: buf.append(0)
for d, dirs, files in os.walk(root):
    rel = os.path.relpath(d, root)
    if rel != '.': add(rel, stat.S_IFDIR | 0o755)
    for f in files:
        p = os.path.join(d, f); r = os.path.relpath(p, root)
        add(r, stat.S_IFREG | (0o755 if os.access(p, os.X_OK) else 0o644), open(p, 'rb').read())
add('dev/console', stat.S_IFCHR | 0o600, rdev=(5, 1))
add('TRAILER!!!', 0)
open(out, 'wb').write(gzip.compress(bytes(buf), 1))
