#!/bin/bash
# WynlandOS - stage the base userland: GNU coreutils, fish and friends.
#
# Ubuntu's prebuilt packages (glibc, like Qt): the .debs below are fetched
# with `apt-get download` into a cache and unpacked there, then
# build/base_manifest.txt lists
#   - every file of them except docs, man pages and translations
#     (gnu-coreutils' "gnuls" etc. under their plain names),
#   - their symlinks, plus /bin -> usr/bin and /bin/sh -> dash,
#   - the ldd closure of the binaries, minus what the other manifests ship.
#
# usage: tools/stage_base.sh            (from the repo root, inside WSL)
set -euo pipefail
cd "$(dirname "$0")/.."
REPO=$PWD
CACHE=${BASE_CACHE:-$HOME/.cache/wynland-base}
ROOT=$CACHE/root
OUT=$REPO/build
MAN=$OUT/base_manifest.txt

PKGS="gnu-coreutils fish fish-common dash grep sed mawk less findutils tar gzip
 xz-utils bzip2 diffutils debianutils ncurses-base ncurses-bin bsdextrautils
 file libmagic1t64 libmagic-mgc procps psmisc util-linux hostname
 python3 python3-minimal python3.14 python3.14-minimal libpython3.14-minimal libpython3.14
 libpython3.14-stdlib libpython3-stdlib python3-pip python3-wheel
 python3-packaging python3-setuptools python3-venv python3.14-venv
 python3-pip-whl python3-setuptools-whl tzdata netbase media-types
 gpgv ubuntu-keyring
 foot libfcft4t64 libutf8proc3 xkb-data ncurses-term libc-bin
 xwayland xserver-common x11-xkb-utils xterm xbitmaps libxfont2 libfontenc1 libxcvt0
 libxkbfile1 libxaw7 libxmu6 libxft2 libxpm4 libutempter0 libei1 liboeffis1
 bubblewrap
 glycin-loaders
 fastfetch libyyjson0
 man-db groff-base libpipeline1 libgdbm6t64 libuchardet0 libseccomp2
 w3m libgc1 libgpm2
 nano curl libcurl4t64 cmake cmake-data pkgconf pkgconf-bin libpkgconf3
 vulkan-tools
 dbus-daemon dbus-bin dbus-session-bus-common dbus-system-bus-common libexpat1"

# 1. fetch + unpack (each package into its own dir: we ship packages, not
#    whatever else the host would have)
mkdir -p "$CACHE/debs" "$ROOT"
for p in $PKGS; do
    if ! ls "$CACHE/debs/${p}_"*.deb >/dev/null 2>&1; then
        (cd "$CACHE/debs" && apt-get download "$p" >/dev/null 2>&1) || echo "  BASE       (no package $p)"
    fi
done
stamp=$(ls "$CACHE"/debs/*.deb | md5sum | cut -c1-8)
if [ "$(cat "$CACHE/.unpacked" 2>/dev/null)" != "$stamp" ]; then
    rm -rf "$ROOT"; mkdir -p "$ROOT"
    for d in "$CACHE"/debs/*.deb; do dpkg-deb -x "$d" "$ROOT"; done
    echo "$stamp" > "$CACHE/.unpacked"
fi
echo "  BASE       $(ls "$CACHE"/debs/*.deb | wc -l) packages from $CACHE"

# Python's bytecode, made here by the host's Python 3.14 (the same
# version): unchecked-hash .pycs, as the image's files do not keep the
# mtimes a timestamp .pyc is checked against
PYDIRS="$ROOT/usr/lib/python3.14 $ROOT/usr/lib/python3/dist-packages"
if [ "$(cat "$CACHE/.pyc" 2>/dev/null)" != "$stamp" ]; then
    python3.14 -m compileall -q -j0 --invalidation-mode unchecked-hash -s "$ROOT" -p / $PYDIRS >/dev/null 2>&1 || true
    echo "$stamp" > "$CACHE/.pyc"
fi

skip() {
    case "$1" in
        # fish's own manual: `help` (HTML, read with w3m) and `CMD --help` (man pages)
        /usr/share/doc/fish|/usr/share/doc/fish/*) return 1 ;;
        /usr/share/doc/*|/usr/share/man/*|/usr/share/locale/*|/usr/share/info/*) return 0 ;;
        /usr/share/lintian/*|/usr/share/bug/*|/usr/share/menu/*|/usr/share/doc-base/*) return 0 ;;
        /usr/share/fish/tools/*|/usr/share/applications/*) return 0 ;;
        /usr/share/pixmaps/*|/usr/share/icons/*|/etc/init.d/*|/etc/cron*|/usr/lib/systemd/*) return 0 ;;
        /usr/lib/x86_64-linux-gnu/*.so*) return 0 ;;   # libraries go by soname below
        /usr/sbin/ldconfig) return 0 ;;                  # leaf's shim instead (libc-bin's would rebuild ld.so.cache)
        /lib/systemd/*|/usr/share/bash-completion/*|/usr/share/zsh/*) return 0 ;;
        # Debian's "use apt, not pip" marker: there is no apt here
        /usr/lib/python3*/EXTERNALLY-MANAGED) return 0 ;;
    esac
    return 1
}
# gnu-coreutils names its tools gnuls, gnu[ ...: ship them as ls, [ ...
plain() {
    case "$1" in
        /usr/bin/gnu*|/usr/sbin/gnu*) local d=${1%/*}; echo "$d/${1#$d/gnu}" ;;
        *) echo "$1" ;;
    esac
}

dirs=$(mktemp); files=$(mktemp); links=$(mktemp)
for d in "$CACHE"/debs/*.deb; do
    dpkg-deb -c "$d" | while read -r mode _ _ _ _ path rest; do
        path=${path#.}
        [ -z "$path" ] || [ "$path" = / ] && continue
        path=${path%/}
        skip "$path" && continue
        # ncurses-term: only foot's own entries (TERM=foot), not 3000 others
        case "$d" in */ncurses-term_*) case "$path" in /usr/share/terminfo|/usr/share/terminfo/f|/usr/share/terminfo/f/foot*) ;; *) continue ;; esac ;; esac
        case "$mode" in
            d*) echo "$path" >> "$dirs" ;;
            l*) echo "$(plain "$path") ${rest#-> }" >> "$links" ;;
            -*) if [ -z "$rest" ]; then echo "$path" >> "$files"; fi ;;   # (a name with spaces: not expressible in a manifest)
        esac
    done
done

# python3.14 itself is not PIE (linked at 0x400000, where the kernel's
# identity map is): a PIE main() over libpython3.14.so stands in for it
gcc -O2 -fPIE -pie -o "$OUT/python3.14" tools/python_launcher.c     "$ROOT/usr/lib/x86_64-linux-gnu/libpython3.14.so.1.0" -Wl,-rpath-link,"$ROOT/usr/lib/x86_64-linux-gnu"

# accounts (apps/accounts): ary, su, useradd/userdel/passwd, the login
# manager -- yescrypt passwords through libcrypt, as Ubuntu
# (the setuid ones find their libraries by themselves, in /lib64: the loader
# takes no LD_LIBRARY_PATH from the caller of such a program)
SETUID="-Wl,-rpath,/lib64"
gcc -O2 -Wall -o "$OUT/ary" apps/ary/ary.c apps/accounts/accounts.c -lcrypt $SETUID
gcc -O2 -Wall -o "$OUT/su" apps/ary/su.c apps/accounts/accounts.c -lcrypt $SETUID
gcc -O2 -Wall -o "$OUT/acct-tools" apps/accounts/tools.c apps/accounts/accounts.c -lcrypt $SETUID
gcc -O2 -Wall -o "$OUT/chkpwd" apps/accounts/chkpwd.c apps/accounts/accounts.c -lcrypt $SETUID
# reboot, poweroff, halt (apps/power)
gcc -O2 -Wall -o "$OUT/power" apps/power/power.c
# insmod, rmmod, lsmod (apps/modtools): kernel modules (kernel/module.c)
gcc -O2 -Wall -o "$OUT/modtools" apps/modtools/modtools.c
gcc -O2 -Wall -o "$OUT/wynlogin" apps/accounts/wynlogin.c apps/accounts/accounts.c -lcrypt
# bluez-stub: a STAND-IN for BlueZ (no Bluetooth here), apps/bluez-stub
gcc -O2 -Wall -o "$OUT/bluez-stub" apps/bluez-stub/bluez-stub.c $(pkg-config --cflags --libs dbus-1)
# wifid: WPA2 for the Wi-Fi card (/dev/wifi, drivers/net/iwx.c), keys with libcrypto
gcc -O2 -Wall -o "$OUT/wifid" apps/wifid/wifid.c -lcrypto
gcc -O2 -Wall -o "$OUT/wifi" apps/wifid/wifi.c

# the .pycs made above are in no package
find $PYDIRS -type d -name __pycache__ | sed "s|^$ROOT||" >> "$dirs"
find $PYDIRS -name '*.pyc' | sed "s|^$ROOT||" >> "$files"

BINS=""
{
    echo "# generated by tools/stage_base.sh -- do not edit"
    # usrmerge: /bin is usr/bin. /sbin, /lib and /lib64 are real dirs here
    echo "S /bin usr/bin"
    for d in $(sort -u "$dirs"); do
        case "$d" in /bin|/bin/*|/sbin|/lib|/lib64) continue ;; esac
        [ "$d" != /usr/share/doc ] && skip "$d/x" && continue
        echo "D $d"
    done
    sort -u "$files" | while read -r f; do
        if [ "$f" = /usr/bin/python3.14 ]; then echo "F $f $OUT/python3.14"; continue; fi
        if [ "$f" = /usr/bin/su ]; then continue; fi    # (util-linux's wants PAM: ours, below)
        echo "F $(plain "$f") $ROOT$f"
    done
    sort -u "$links" | while read -r l t; do
        case "$l" in /bin|/bin/*|/usr/lib/x86_64-linux-gnu/*.so*) continue ;; esac
        echo "S $l $t"
    done
    grep -q '^/usr/bin/sh ' "$links" || echo "S /usr/bin/sh dash"
    grep -q '^/usr/bin/which ' "$links" || echo "S /usr/bin/which which.debianutils"
    grep -q '^/usr/bin/awk ' "$links" || echo "S /usr/bin/awk mawk"
    # OpenSSL's own directory (Python's ssl looks there): the CA bundle
    echo "D /usr/lib/ssl"
    echo "S /usr/lib/ssl/certs /etc/ssl/certs"
    echo "S /usr/lib/ssl/cert.pem /etc/ssl/certs/ca-certificates.crt"
} > "$MAN"

# one line per path; drop dirs the other manifests make
OTHER="ext2_manifest.txt"
for m in qt6 gst wpe; do [ -f "$OUT/${m}_manifest.txt" ] && OTHER="$OTHER $OUT/${m}_manifest.txt"; done
python3 - "$MAN" $OTHER <<'EOF'
import sys
man, others = sys.argv[1], sys.argv[2:]
have = set()
for o in others:
    for line in open(o):
        p = line.split()
        if len(p) >= 2 and p[0] == "D": have.add(p[1])
lines = open(man).read().splitlines()
out, seen = [], set()
for l in lines:
    p = l.split()
    if p and p[0] in ("D", "F", "S"):
        if p[1] in seen or (p[0] == "D" and p[1] in have): continue
        seen.add(p[1])
    out.append(l)
open(man, "w").write("\n".join(out) + "\n")
EOF

# 2. libraries: the ldd closure of every ELF shipped, by soname into /lib64
ELFS=$(awk '$1=="F" {print $3}' "$MAN" | while read -r f; do
    if head -c4 "$f" | grep -q ELF; then echo "$f"; fi; done)
for f in $ELFS; do
    LD_LIBRARY_PATH="$ROOT/usr/lib/x86_64-linux-gnu" ldd "$f" 2>/dev/null | awk '/=>/ && $3 ~ /^\// {print $1, $3}' || true
done | sort -u | while read -r soname path; do
    if awk -v want="/lib64/$soname" '($1=="F"||$1=="Fo") && $2==want {found=1} END {exit !found}' $OTHER; then continue; fi
    echo "F /lib64/$soname $(readlink -f "$path")"
done | sort -u >> "$MAN"

missing=$(for f in $ELFS; do LD_LIBRARY_PATH="$ROOT/usr/lib/x86_64-linux-gnu" ldd "$f" 2>/dev/null | grep 'not found' || true; done | sort -u)
if [ -n "$missing" ]; then echo "  BASE       WARNING: unresolved:"; echo "$missing"; fi

# 3. config + the autotest check (rootfs/etc/wynrc/services/shtest)
{
    echo "F /etc/fish/conf.d/wynland.fish $REPO/rootfs/etc/fish/conf.d/wynland.fish"
    echo "F /shtest.elf $OUT/shtest.elf"
    echo "F /etc/wynrc/services/shtest $REPO/rootfs/etc/wynrc/services/shtest"
    echo "F /nltest.elf $OUT/nltest.elf"
    echo "F /etc/wynrc/services/nltest $REPO/rootfs/etc/wynrc/services/nltest"
} >> "$MAN"
grep -q '^D /etc/fish$' "$MAN" || echo "D /etc/fish" >> "$MAN"
grep -q '^D /etc/fish/conf.d$' "$MAN" || echo "D /etc/fish/conf.d" >> "$MAN"

# 4. leaf, the package manager (apps/leaf): the program, where it gets
#    packages, what the image already has, and stand-ins for the dpkg and
#    systemd helpers Debian's maintainer scripts call
# (/var/lib/leaf/base: written by the Makefile from the whole image's manifest)
L=$REPO/apps/leaf
{
    for d in /root /etc/leaf /var/lib /var/lib/leaf /var/cache/leaf; do
        grep -q "^D $d\$" "$MAN" $OTHER || echo "D $d"
    done
    echo "P /root 0 40700"
    # accounts: the files (shadow root's only), the programs (ary, su
    # and passwd setuid root), the login manager, the greeter's home
    for f in passwd group shells; do echo "F /etc/$f $REPO/rootfs/etc/$f"; done
    echo "F /etc/shadow $REPO/rootfs/etc/shadow"
    echo "P /etc/shadow 0 100600"
    echo "F /usr/bin/ary $OUT/ary"
    echo "P /usr/bin/ary 0 104755"
    echo "F /usr/bin/su $OUT/su"
    echo "P /usr/bin/su 0 104755"
    echo "F /usr/bin/passwd $OUT/acct-tools"
    echo "P /usr/bin/passwd 0 104755"
    echo "F /usr/sbin/useradd $OUT/acct-tools"
    echo "F /usr/sbin/userdel $OUT/acct-tools"
    for t in reboot poweroff halt; do echo "F /usr/sbin/$t $OUT/power"; done
    for t in insmod rmmod lsmod; do echo "F /usr/sbin/$t $OUT/modtools"; done
    # the example module (modules/hello.c, `make modules`): shtest loads it
    echo "D /usr/lib/modules"
    for k in "$OUT"/devhost/*.ko; do [ -f "$k" ] && [ "$(basename "$k")" != nvidia.ko ] && echo "F /usr/lib/modules/$(basename "$k") $k"; done
    echo "F /usr/sbin/wynlogin $OUT/wynlogin"
    echo "D /usr/lib/wynland"
    echo "F /usr/lib/wynland/mktestuser $REPO/rootfs/usr/lib/wynland/mktestuser"
    echo "F /usr/lib/wynland/mkliveuser $REPO/rootfs/usr/lib/wynland/mkliveuser"
    echo "F /usr/lib/wynland/dbus-system $REPO/rootfs/usr/lib/wynland/dbus-system"
    # the caches dpkg's triggers keep (rootfs/usr/lib/wynland/update-caches;
    # leaf and the "caches" service run it), and the host's tools for them
    echo "F /usr/lib/wynland/nvidia-up $REPO/rootfs/usr/lib/wynland/nvidia-up"
    echo "F /usr/lib/wynland/update-caches $REPO/rootfs/usr/lib/wynland/update-caches"
    echo "D /usr/lib/x86_64-linux-gnu/glib-2.0"
    echo "D /usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0"
    for t in glib-2.0/glib-compile-schemas glib-2.0/gio-querymodules gdk-pixbuf-2.0/gdk-pixbuf-query-loaders; do
        [ -x "/usr/lib/x86_64-linux-gnu/$t" ] && echo "F /usr/lib/x86_64-linux-gnu/$t /usr/lib/x86_64-linux-gnu/$t"
    done
    echo "S /usr/bin/glib-compile-schemas /usr/lib/x86_64-linux-gnu/glib-2.0/glib-compile-schemas"
    echo "F /usr/lib/wynland/bluez-stub $OUT/bluez-stub"
    echo "F /usr/lib/wynland/wifid $OUT/wifid"
    echo "F /usr/bin/wifi $OUT/wifi"
    # a live stick's things kept from boot to boot (apps/persist)
    echo "F /usr/lib/wynland/persistd $REPO/apps/persist/persistd"
    echo "S /usr/bin/persist /usr/lib/wynland/persistd"
    # lock screens check the user's own password with it (unix_chkpwd)
    echo "F /usr/lib/wynland/chkpwd $OUT/chkpwd"
    echo "P /usr/lib/wynland/chkpwd 0 104755"
    echo "D /etc/dbus-1"
    echo "D /etc/dbus-1/system.d"
    echo "F /etc/dbus-1/system.d/wynland-bluez-stub.conf $REPO/rootfs/etc/dbus-1/system.d/wynland-bluez-stub.conf"
    for s in wynlogin nvidia testuser liveuser xvdemouser dbus bluez-stub wifid persist persistd caches timezone; do echo "F /etc/wynrc/services/$s $REPO/rootfs/etc/wynrc/services/$s"; done
    echo "D /var/log"          # (postinst scripts write logs there: fontconfig)
    echo "D /var/lib/greeter"
    echo "P /var/lib/greeter 990 40755"
    # each account's look on the login screen (xvlet's settings write it,
    # the login screen reads it): anyone writes, only their own (sticky)
    # an empty directory nobody writes: where chroot() into a /proc/PID
    # directory leads (kernel/sandbox.c -- Chromium's sandbox)
    echo "D /var/empty"
    echo "P /var/empty 0 40555"
    echo "D /var/lib/wynlogin"
    echo "D /var/lib/wynlogin/looks"
    echo "P /var/lib/wynlogin/looks 0 41777"
    echo "F /usr/bin/leaf $L/leaf"
    echo "F /etc/leaf/sources $L/shims/sources"
    # the W^X level (kernel/elf.c): wxlevel, its setting kept by persistd
    echo "F /usr/bin/wxlevel $REPO/apps/wx/wxlevel"
    # the time zone the clock is shown in (its choice kept by persistd)
    echo "F /usr/bin/timezone $REPO/rootfs/usr/bin/timezone"
    echo "P /usr/bin/timezone 0 100755"
    echo "P /usr/bin/wxlevel 0 100755"
    echo "D /var/lib/wynland"
    # Chromium's flags for Wayland (/usr/bin/chromium reads /etc/chromium.d)
    echo "D /etc/chromium.d"
    echo "F /etc/chromium.d/wynland $L/etc/chromium.wynland"
    # the other sources' keys (Mozilla's, the Chromium PPA's)
    echo "D /etc/leaf/keys"
    for k in "$L"/keys/*.gpg; do
        echo "F /etc/leaf/keys/$(basename "$k") $k"
    done
    echo "F /var/lib/leaf/base $OUT/leaf_base.txt"
    echo "F /usr/bin/dpkg $L/shims/dpkg"
    echo "F /usr/bin/update-alternatives $L/shims/update-alternatives"
    echo "F /usr/bin/dpkg-trigger $L/shims/dpkg-trigger"     # (a queue leaf runs the "triggered" postinsts from)
    for n in deb-systemd-helper deb-systemd-invoke systemctl invoke-rc.d update-rc.d dpkg-maintscript-helper; do
        echo "F /usr/bin/$n $L/shims/noop"
    done
    echo "F /usr/sbin/ldconfig $L/shims/noop"
    # X11 programs through Xwayland (rootfs/usr/bin/xrun)
    echo "F /usr/bin/xrun $REPO/rootfs/usr/bin/xrun"
    echo "D /tmp/.X11-unix"
    echo "P /tmp/.X11-unix 0 41777"
} >> "$MAN"

rm -f "$dirs" "$files" "$links"
echo "  BASE       $(grep -c '^F' "$MAN") files, $(grep -c '^S' "$MAN") links in $MAN"
