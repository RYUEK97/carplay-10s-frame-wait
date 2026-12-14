#!/bin/sh
# Builds the ARM binary and the release zips.
#   dist/local.carplay.wait10s.zip                NEMESIS package
#   dist/CarPlay-10s-Frame-Wait-<ver>-USB.zip     copy its contents to the root of a FAT32 USB stick
#
# Needs: python3, and zig as a cross compiler (pip install ziglang).
set -e
cd "$(dirname "$0")"

VER=$(sed -n 's/^package-version=//p' package/NEMESIS.data)
ZIG="${ZIG:-python3 -m ziglang}"

mkdir -p package/bin dist
$ZIG cc -target arm-linux-musleabi -mcpu=cortex_a7 -Os -static -s \
    -Wno-format-truncation -o package/bin/cpprobe src/cpprobe.c

python3 - "$VER" <<'EOF'
import os, re, sys, zipfile

ver = sys.argv[1]
data = open("package/NEMESIS.data", encoding="utf-8").read()
for key, limit in (("short-desc", 64), ("detailed-desc", 256)):
    m = re.search(r'^' + key + r'="?(.*?)"?$', data, re.M)
    if m and len(m.group(1)) > limit:
        sys.exit(f"{key} is {len(m.group(1))} characters (NEMESIS refuses over {limit})")

def add(z, path, arc, mode):
    zi = zipfile.ZipInfo(arc, date_time=(2026, 12, 14, 12, 0, 0))
    zi.external_attr = (0o100000 | mode) << 16
    zi.compress_type = zipfile.ZIP_DEFLATED
    z.writestr(zi, open(path, "rb").read())

pkg = "dist/local.carplay.wait10s.zip"
with zipfile.ZipFile(pkg, "w") as z:
    for root in ("package", "src"):
        for d, _, files in sorted(os.walk(root)):
            for f in sorted(files):
                p = os.path.join(d, f)
                arc = os.path.relpath(p, "package") if root == "package" else p
                exe = arc.startswith(("bin/", "svc/", "scripts/"))
                add(z, p, arc, 0o755 if exe else 0o644)

usb = f"dist/CarPlay-10s-Frame-Wait-{ver}-USB.zip"
with zipfile.ZipFile(usb, "w") as z:
    add(z, "usb/NEMESIS.data", "NEMESIS.data", 0o644)
    add(z, "usb/README-KO.txt", "README-KO.txt", 0o644)
    add(z, pkg, "packages/local.carplay.wait10s.zip", 0o644)
print("built", pkg, "and", usb)
EOF
