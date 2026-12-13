#!/usr/bin/env python3
"""Checks every Radiance engine folder without a GPU: engine.json matches the files, and radiance_embed.dll
loads from its own folder with the embed ABI the provider needs and all five exports. Each folder is
checked in its own process, since Windows reuses an already loaded DLL of the same name.
  python check_radiance_engines.py PROVIDERS_DIR [EMBED_ABI]      exit 1 when any folder fails"""
import ctypes, hashlib, json, os, pathlib, subprocess, sys
root = pathlib.Path(sys.argv[1]).resolve(); want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
if not root.name.startswith("radiance"):
    codes = [subprocess.run([sys.executable, __file__, str(f), str(want)]).returncode
             for f in sorted(p for p in root.glob("radiance*") if p.is_dir())]
    sys.exit(1 if not codes or any(codes) else 0)
EXPORTS = ("radiance_embed_abi", "radiance_embed_open", "radiance_embed_request", "radiance_embed_serving", "radiance_embed_close")
bad = 0
for folder in [root]:
    try:
        manifest = json.loads((folder / "engine.json").read_text(encoding="utf-8-sig"))
        if "bin/radiance_embed.dll" not in manifest["files"]: raise ValueError("engine.json does not list bin/radiance_embed.dll")
        for name, digest in manifest["files"].items():
            with open(folder / name, "rb") as f:
                if hashlib.file_digest(f, "sha256").hexdigest() != digest: raise ValueError(f"{name} does not match engine.json")
        os.add_dll_directory(str(folder / "bin"))
        dll = ctypes.WinDLL(str(folder / "bin" / "radiance_embed.dll"))
        missing = [e for e in EXPORTS if not hasattr(dll, e)]
        if missing: raise ValueError(f"missing exports {missing}")
        dll.radiance_embed_abi.restype = ctypes.c_uint
        abi = dll.radiance_embed_abi()
        if abi != want or manifest["embed_abi"] != want: raise ValueError(f"embed ABI {abi} (engine.json {manifest['embed_abi']}), provider needs {want}")
        print(f"ok   {folder.name}: radiance {manifest['version']} ({manifest['based_on']}, {manifest['commit']}), ABI {abi}, {len(manifest['files'])} files")
    except Exception as error:
        bad += 1; print(f"FAIL {folder.name}: {error}")
sys.exit(1 if bad else 0)
