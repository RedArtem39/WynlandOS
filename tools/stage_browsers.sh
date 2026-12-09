#!/bin/bash
# WynlandOS - the browsers in the image: Chromium (xtradeb) and Firefox
# (Mozilla's APT repository), installed at build time by leaf itself
# (LEAF_ROOT: into a staging root, against the image's own base list and
# leaf's sources), so a live stick has them without `leaf install` -- and
# persistd never carries their ~1 GB (apps/persist: what came with the
# image is not saved; restoring it at boot broke the system).
#
# build/browsers_manifest.txt lists every file, directory and link leaf
# put there, plus leaf's installed.json with those packages marked
# "image": true.
#
# usage: tools/stage_browsers.sh <leaf_base.txt>   (repo root, inside WSL)
set -euo pipefail
cd "$(dirname "$0")/.."
REPO=$PWD
BASE=${1:?the image base list (build/leaf_base.txt)}
CACHE=${BROWSERS_CACHE:-$HOME/.cache/wynland-browsers}
ROOT=$CACHE/root
OUT=$REPO/build
MAN=$OUT/browsers_manifest.txt
PKGS="chromium firefox ibus grim slurp wf-recorder xdg-desktop-portal xdg-desktop-portal-wlr xdg-desktop-portal-gtk"
# (ibus: the input method GTK programs talk to; zerp2 starts it. grim, slurp,
# wf-recorder: screenshots and recordings over Zerp's wlr-screencopy; the
# portals: the same for browsers and OBS, and GTK's file chooser)

# the image's base changes what leaf would pull in: stage again then
SUM=$( (cat "$BASE" apps/leaf/leaf apps/leaf/shims/sources; echo "$PKGS") | md5sum | cut -d' ' -f1)
if [ -f "$CACHE/.done" ] && [ "$(cat "$CACHE/.done")" = "$SUM" ] && [ -f "$MAN" ]; then
    echo "  BROWSERS   (staged: $(grep -c '^F ' "$MAN") files)"
    exit 0
fi
rm -rf "$ROOT"
mkdir -p "$ROOT/etc/leaf/keys" "$ROOT/var/lib/leaf" "$ROOT/var/cache/leaf"
cp apps/leaf/shims/sources "$ROOT/etc/leaf/sources"
cp apps/leaf/keys/*.gpg "$ROOT/etc/leaf/keys/"
cp "$BASE" "$ROOT/var/lib/leaf/base"
# ibus's Python side (ibus-setup, its GObject bindings) wants a gir1.2-atk
# pinned to an atk newer than the image's: counted as there for this
# install only -- ibus-daemon (C) and its GTK modules do not use them
printf '%s 99\n' gir1.2-gtk-3.0 python3-gi >> "$ROOT/var/lib/leaf/base"
export LEAF_ROOT=$ROOT
echo "  BROWSERS   leaf update + install $PKGS (into $ROOT)"
python3 apps/leaf/leaf update > "$CACHE/leaf.log" 2>&1 || { tail -20 "$CACHE/leaf.log"; exit 1; }
# (ibus wants its own two Python ones at exactly its version: the index's)
IBUS_V=$(python3 apps/leaf/leaf show ibus 2>/dev/null | awk '$1 == "ibus" { print $2; exit }')
[ -n "$IBUS_V" ] || { echo "  BROWSERS   no ibus version in leaf's index"; exit 1; }
printf '%s %s\n' gir1.2-ibus-1.0 "$IBUS_V" python3-ibus-1.0 "$IBUS_V" >> "$ROOT/var/lib/leaf/base"
python3 apps/leaf/leaf install $PKGS >> "$CACHE/leaf.log" 2>&1 || { tail -20 "$CACHE/leaf.log"; exit 1; }

# leaf's record: the packages are the image's ("image": persistd skips them)
python3 - "$ROOT/var/lib/leaf/installed.json" <<'PY'
import json, sys
p = sys.argv[1]
db = json.load(open(p))
for rec in db.values():
    rec["image"] = True
json.dump(db, open(p, "w"), indent=1)
PY

# the manifest: what leaf put there (its index and its downloads stay out)
python3 - "$ROOT" "$MAN" <<'PY'
import os, stat, sys
root, man = sys.argv[1], sys.argv[2]
skip = ("/etc/leaf", "/var/lib/leaf/lists", "/var/cache/leaf", "/var/lib/leaf/base")
out = []
for d, dirs, files in os.walk(root):
    rel = d[len(root):] or "/"
    dirs.sort()
    if rel.startswith(skip):
        dirs[:] = []
        continue
    if rel != "/":
        out.append("D %s" % rel)
    for x in dirs:
        p = os.path.join(d, x)
        if os.path.islink(p):
            out.append("S %s %s" % (os.path.join(rel, x), os.readlink(p)))
    for x in sorted(files):
        p = os.path.join(d, x)
        r = os.path.join(rel, x)
        if r.startswith(skip):
            continue
        # (the manifest splits on spaces: such a name cannot be listed --
        # OpenAL's "Default HRTF.mhr", wf-recorder's, is only 3D sound data)
        if any(c.isspace() for c in r):
            print("  BROWSERS   left out (a space in the name): %s" % r)
            continue
        if os.path.islink(p):
            out.append("S %s %s" % (r, os.readlink(p)))
            continue
        out.append("F %s %s" % (r, p))
        m = os.lstat(p).st_mode
        if m & 0o7000:                    # (setuid: the builder sets the rest)
            out.append("P %s 0 %o" % (r, stat.S_IFREG | (m & 0o7777)))
open(man, "w").write("\n".join(out) + "\n")
print("  BROWSERS   %d files, %d links" % (sum(l.startswith("F ") for l in out), sum(l.startswith("S ") for l in out)))
PY
echo "$SUM" > "$CACHE/.done"
