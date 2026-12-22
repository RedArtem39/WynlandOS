#!/usr/bin/env python3
"""WynlandOS - /var/lib/leaf/base: the packages the system image comes with.

leaf installs Ubuntu packages; the ones whose files the image already has
(staged by tools/stage_*.sh from .deb caches, or copied from the build
host's own libraries) must count as installed, or every install would
drag in a second libc. This lists them as "name version":
  - every .deb in the staging caches (~/.cache/wynland-*/debs),
  - the host package of every host file a manifest ships (dpkg -S).

usage: tools/leaf_base.py OUT MANIFEST...
"""
import glob
import re
import os
import subprocess
import sys

args = sys.argv[1:]
complete_path = None
if "--complete" in args:              # --complete FILE: manifest lines for what the image lacks
    i = args.index("--complete")
    complete_path = args[i + 1]
    del args[i:i + 2]
out_path, manifests = args[0], args[1:]
complete = []
pkgs = {}
provides = {}      # their Provides fields: leaf meets virtual dependencies with them

# what the image really has: its paths, and the names of its libraries
# (they land in /lib64, /lib, /usr/lib/... -- matched by name)
shipped, shipped_names = set(), set()
for m in manifests:
    for line in open(m):
        f = line.split()
        if len(f) >= 2 and f[0] in ("F", "Fo", "S"):
            shipped.add(f[1])
            shipped_names.add(os.path.basename(f[1]))

def ships(deb):
    """a cached .deb counts only if its libraries are in the image: the
    caches also hold packages a stage downloaded and did not ship (mpv's
    libcdio19t64 was listed as the system's while libcdio.so.19 was not
    there, so leaf never installed it)"""
    r = subprocess.run(["dpkg-deb", "-c", deb], capture_output=True, text=True)
    libs, other = [], []
    for line in r.stdout.splitlines():
        p = line.split()[-1] if line and line[0] in "-l" else ""
        if " -> " in line:
            p = line.split(" -> ")[0].split()[-1]
        p = p.lstrip(".")
        # (what the image never needs: docs, and systemd's units -- pipewire
        # itself is only those, its programs are pipewire-bin's)
        if not p or p.endswith("/") or p.startswith(("/usr/share/doc", "/usr/share/man", "/usr/share/lintian", "/usr/share/bug", "/usr/share/info",
                                                     "/usr/lib/systemd", "/lib/systemd", "/usr/lib/sysusers.d", "/usr/lib/tmpfiles.d", "/usr/share/apport")):
            continue
        (libs if re.search(r"\.so(\.|$)", os.path.basename(p)) else other).append(p)
    if not libs and not other:
        return True                     # (a metapackage, nothing of its own)
    counted = (any(os.path.basename(p) in shipped_names for p in libs) or
               any(p in shipped or p.replace("/usr/bin/", "/bin/") in shipped for p in other))
    if counted and complete_path is not None:
        finish(deb, r.stdout)
    return counted


def finish(deb, listing):
    """A package the image has only part of: the libraries in the main
    directory it lacks, from the stage's own copy (--complete). Counted as
    the system's, leaf never installs it -- libgstreamer-plugins-extra1.0-0
    came without libgstplay-1.0.so.0, and gnome-text-editor did not start."""
    root = os.path.join(deb.split("/debs/")[0], "root")
    files, alias = [], {}
    for line in listing.splitlines():
        if not line:
            continue
        if line[0] == "l" and " -> " in line:
            link = line.split(" -> ")[0].split()[-1].lstrip(".")
            target = os.path.normpath(os.path.join(os.path.dirname(link), line.split(" -> ")[1].strip()))
            alias.setdefault(target, set()).add(os.path.basename(link))
        elif line[0] == "-":
            files.append(line.split()[-1].lstrip("."))
    for p in files:
        if os.path.dirname(p) != "/usr/lib/x86_64-linux-gnu" or not re.search(r"\.so\.\d", os.path.basename(p)):
            continue
        names = {os.path.basename(p)} | alias.get(p, set())
        if names & shipped_names or not os.path.isfile(root + p):
            continue
        so = min((x for x in names if re.search(r"\.so\.\d+$", x)), key=len, default=os.path.basename(p))
        complete.append(f"F /lib64/{so} {root}{p}")
        complete.append(f"S /usr/lib/x86_64-linux-gnu/{so} /lib64/{so}")
        shipped_names.add(so)


for deb in glob.glob(os.path.expanduser("~/.cache/wynland-*/debs/*.deb")):
    r = subprocess.run(["dpkg-deb", "-f", deb, "Package", "Version", "Provides"], capture_output=True, text=True)
    f = dict(l.split(": ", 1) for l in r.stdout.splitlines() if ": " in l)
    if "Package" in f and ships(deb):
        pkgs[f["Package"]] = f.get("Version", "0")
        if f.get("Provides"):
            provides[f["Package"]] = f["Provides"]

host_files = set()
for m in manifests:
    for line in open(m):
        f = line.split()
        if len(f) >= 3 and f[0] in ("F", "Fo") and f[2].startswith("/usr/"):
            host_files.add(f[2])
            # a library is named by its soname symlink in dpkg's database
            host_files.add(os.path.realpath(f[2]))

if host_files:
    r = subprocess.run(["dpkg", "-S", *sorted(host_files)], capture_output=True, text=True)
    names = set()
    for line in r.stdout.splitlines():
        owner = line.split(": ", 1)[0]
        for n in owner.split(", "):
            names.add(n.split(":")[0])
    if names:
        q = subprocess.run(["dpkg-query", "-W", "-f", "${Package} ${Version}\t${Provides}\n", *sorted(names)],
                           capture_output=True, text=True)
        for line in q.stdout.splitlines():
            nv, _, prov = line.partition("\t")
            n, v = nv.split()
            if n not in pkgs:
                pkgs[n] = v
                if prov.strip():
                    provides[n] = prov.strip()

# Ubuntu packages the image stands in for with its own files: base-files
# is the system's identity (/etc/os-release, /etc/issue, ...) -- WynlandOS's.
# Installed as a dependency (bash pre-depends on it) it made the system
# say "ubuntu". Counted as installed, at the host's version (the same
# release), so no dependency asks for it again.
# The same for what the system does its own way: accounts (apps/accounts;
# passwd's and base-passwd's scripts rewrite /etc/passwd and /etc/shadow),
# dpkg and the systemd helpers (leaf's shims, which these would overwrite),
# and systemd itself, which is not the init here (evince pulled in all of
# them through gnupg -> dirmngr -> adduser).
OWN = ["base-files", "base-passwd", "passwd", "adduser", "login.defs", "dpkg",
       "init-system-helpers", "systemd", "systemd-sysv"]
# (and what only ties the session bus and logins to systemd: units and a PAM
# module. The session bus is wynrc's; leaf takes any version of these as met)
pkgs["libpam-systemd"] = pkgs["dbus-user-session"] = "0"
provides["libpam-systemd"] = "default-logind, logind"
provides["dbus-user-session"] = "default-dbus-session-bus, dbus-session-bus"
q = subprocess.run(["dpkg-query", "-W", "-f", "${Package} ${Version}\n", *OWN], capture_output=True, text=True)
for line in q.stdout.splitlines():
    n, v = line.split()
    pkgs[n] = v

if complete_path is not None:
    with open(complete_path, "w") as f:
        f.write("".join(l + "\n" for l in complete))
    print(f"  LEAF       {len(complete) // 2} libraries completed (packages the image had only part of)")

with open(out_path, "w") as f:
    for n in sorted(pkgs):
        f.write(f"{n} {pkgs[n]}" + (f"\t{provides[n]}" if n in provides else "") + "\n")
print(f"  LEAF       {len(pkgs)} packages come with the image")
