#!/usr/bin/env python3
"""Collects the system of the app in a folder of its own: bundle.py OUT PROGRAM PLAY ENGINES LICENCES"""
import glob, os, re, shutil, subprocess, sys
out, program, play, engines, licences = sys.argv[1:6]
def put(path, target):
    os.makedirs(os.path.dirname(out + target), exist_ok=True)
    shutil.copyfile(path, out + target)
    os.chmod(out + target, 0o755 if ".so" in path or path in (program, play) else 0o644)
files = {program: "/usr/bin/fos-screen", play: "/usr/bin/fos-play", **{f: "/usr/lib/games/" + os.path.basename(f) for f in sorted(glob.glob(engines + "/*.so"))}}
libraries = set()
for path, target in files.items():
    put(path, target)
    names = subprocess.run(["ldd", path], capture_output=True, text=True, env={"LD_LIBRARY_PATH": "/opt/ffmpeg/lib", "PATH": os.environ["PATH"]}).stdout
    if "not found" in names: sys.exit(path + ": " + names)
    libraries |= set(re.findall(r"=> (/\S+)", names))
for path in libraries: put(path, "/usr/lib/aarch64-linux-gnu/" + os.path.basename(path))
put("/lib/ld-linux-aarch64.so.1", "/usr/lib/ld-linux-aarch64.so.1")
for name in os.listdir(licences): put(f"{licences}/{name}", "/usr/share/doc/engines/" + name)
for name in ("libc6", "libgcc-s1", "libstdc++6", "zlib1g", "libssl3t64", "libexpat1", "libopus0"): put(f"/usr/share/doc/{name}/copyright", f"/usr/share/doc/{name}/copyright")
for name in os.listdir("/opt/ffmpeg"):
    if os.path.isfile("/opt/ffmpeg/" + name): put("/opt/ffmpeg/" + name, "/usr/share/doc/ffmpeg/" + name)
shutil.copytree("/usr/share/common-licenses", out + "/usr/share/common-licenses", dirs_exist_ok=True)
for link, target in (("lib", "usr/lib"), ("bin", "usr/bin")): os.symlink(target, f"{out}/{link}")
for d in ("dev", "proc", "sys", "tmp", "run", "data", "etc"): os.makedirs(f"{out}/{d}", exist_ok=True)
open(out + "/etc/resolv.conf", "w").close()
