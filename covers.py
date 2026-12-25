#!/usr/bin/env python3
"""Lists the pictures of https://github.com/libretro-thumbnails for covers.txt: covers.py WORK > covers.txt

Only names go into the app. The pictures stay where they are, and FOS TV fetches the few that a viewer has games for.
Lines: "@ID REPOSITORY COMMIT", then "KINDS NAME" or, for another name of a picture, "KINDS NAME TARGET" (b: box, s: scene), by tabs.
"""
import collections, os, subprocess, sys
work = sys.argv[1]
systems = {"nes": "Nintendo_-_Nintendo_Entertainment_System", "snes": "Nintendo_-_Super_Nintendo_Entertainment_System", "gb": "Nintendo_-_Game_Boy", "gbc": "Nintendo_-_Game_Boy_Color",
           "gba": "Nintendo_-_Game_Boy_Advance", "sms": "Sega_-_Master_System_-_Mark_III", "gg": "Sega_-_Game_Gear", "md": "Sega_-_Mega_Drive_-_Genesis", "ps1": "Sony_-_PlayStation"}
kinds = {"Named_Boxarts": "b", "Named_Snaps": "s"}
for system, repository in systems.items():
    place = f"{work}/{repository}"
    git = lambda *a, **k: subprocess.run(["git", "-C", place, *a], check=True, capture_output=True, **k).stdout
    if not os.path.isdir(place):
        subprocess.run(["git", "clone", "-q", "--bare", "--depth", "1", "--filter=blob:none", f"https://github.com/libretro-thumbnails/{repository}", place], check=True)
    files, links = {}, []
    for entry in git("ls-tree", "-r", "-z", "HEAD").decode("utf-8", "replace").split("\0"):
        if not entry: continue
        facts, path = entry.split("\t", 1)
        mode, _, blob = facts.split()
        folder, _, name = path.partition("/")
        if folder not in kinds or not name.endswith(".png") or "/" in name or "\ufffd" in name or any(ord(c) < 32 for c in name): continue
        if mode == "120000": links.append((folder, name[:-4], blob))
        else: files[folder, name[:-4]] = None
    if links:
        blobs = "\n".join(sorted({l[2] for l in links})) + "\n"
        git("-c", "fetch.negotiationAlgorithm=noop", "fetch", "-q", "origin", "--no-tags", "--no-write-fetch-head", "--filter=blob:none", "--stdin", input=blobs.encode())
        out, texts, at = git("cat-file", "--batch", input=blobs.encode()), {}, 0
        while at < len(out):
            end = out.index(b"\n", at)
            blob, _, size = out[at:end].decode().split()
            texts[blob] = out[end + 1:end + 1 + int(size)].decode("utf-8", "replace").strip()
            at = end + 2 + int(size)
        targets = {(f, n): texts[b][:-4] for f, n, b in links if texts[b].endswith(".png") and "/" not in texts[b]}
        for (folder, name), target in targets.items():
            for _ in range(5):
                if (folder, target) in targets: target = targets[folder, target]
            if (folder, target) in files and files[folder, target] is None and (folder, name) not in files: files[folder, name] = target
    lines = collections.defaultdict(str)
    for (folder, name), target in files.items(): lines[name, target or ""] += kinds[folder]
    print(f"@{system}\t{repository}\t{git('rev-parse', 'HEAD').decode().strip()}")
    for (name, target), which in sorted(lines.items()): print(which, name, *([target] if target else []), sep="\t")
