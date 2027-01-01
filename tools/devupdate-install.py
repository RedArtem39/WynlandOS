#!/usr/bin/python3
# test-wyn up [off]: Zerp, the shell and Iskra from the developer's machine (tools/devupdate.py)
import json, os, re, subprocess, sys, tarfile, urllib.request
NAME, DB = "wynland-update", "/var/lib/leaf/installed.json"
def load():
    try: return json.load(open(DB))
    except (OSError, ValueError): return {}
def store(db):
    os.makedirs(os.path.dirname(DB), exist_ok=True)
    with open(DB + ".new", "w") as f: json.dump(db, f)
    os.replace(DB + ".new", DB)
def keep():
    r = subprocess.run(["/usr/bin/persist", "save"], capture_output=True, text=True)
    print("на флешку:", (r.stdout + r.stderr).strip() or "код %d" % r.returncode)
    return r.returncode == 0
if sys.argv[1:] == ["off"]:
    db = load()
    if not db.pop(NAME, None): sys.exit("обновления и не было")
    store(db); keep()
    print("Убрано: после перезагрузки будут программы из образа."); sys.exit()
cfg = open("/etc/wynland/boot.cfg").read()
m = re.search(r"^netlog=([0-9.]+):", cfg, re.M)
url = "http://%s:8765/update.tar.gz" % (m.group(1) if m else "192.168.0.239")
tar = "/tmp/update.tar.gz"
if subprocess.run(["stick", "get", "update.tar.gz", tar], capture_output=True).returncode == 0:
    print("(с флешки)")
else:
    urllib.request.urlretrieve(url, tar)
files, dirs, made = [], [], []
with tarfile.open(tar) as t:                    # (read to its end first: a cut download changes nothing)
    ms = t.getmembers()
    ver = t.extractfile("UPDATE").read().decode()
    try:
        for i in ms:
            if i.name == "UPDATE": continue
            dest = "/" + i.name
            d = os.path.dirname(dest); new = []
            while not os.path.isdir(d): new.append(d); d = os.path.dirname(d)
            for d in reversed(new): os.mkdir(d); os.chmod(d, 0o755); dirs.append(d)
            with open(dest + ".up-new", "wb") as f: f.write(t.extractfile(i).read())
            made.append(dest + ".up-new")
            os.chmod(dest + ".up-new", i.mode); os.utime(dest + ".up-new", (i.mtime, i.mtime))
            files.append(dest)
    except Exception:
        for p in made: os.unlink(p)
        raise
for f in files: os.replace(f + ".up-new", f)    # (all are here: now they take their places)
db = load()
dirs = sorted(set(dirs) | set(db.get(NAME, {}).get("dirs", [])))
db[NAME] = {"version": ver, "files": files, "dirs": dirs, "provides": [], "provides_v": {}, "depends": "",
            "summary": "Zerp, the shell and Iskra from the developer's machine", "postrm": "", "prerm": "", "auto": False}
store(db)
print("поставлено файлов: %d" % len(files))
ok = keep()
print("Готово: выйди из сеанса и войди снова." if ok else "Стоит до перезагрузки: на флешку НЕ сохранилось.")
sys.exit(0 if ok else 1)
