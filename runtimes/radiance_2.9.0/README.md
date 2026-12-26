# Radiance 2.9.0 runtime

The source of the native Radiance engine lives in its own private repository, not here:

| | |
|---|---|
| Repository | https://github.com/davidtaylor6130/InferDeck-Radiance (branch `inferdeck/brilliance-0.4.5`) |
| Commit InferDeck uses | `ac41617a` |
| Made from | [Brilliance](https://github.com/adamczhang/Brilliance) 0.4.5 (`6481d945`), the Windows port of [Radiance](https://codeberg.org/StillDeadcode/radiance) 2.9.0 (`acd90986`) |
| Licence | Apache-2.0 |
| Our additions | three commits: `win/embed/` (`radiance_embed.dll`, the in-process C ABI) with three small edits to `win/cmake` and `win/compat`, the plugin loader checking host exports in `radiance_embed.dll` instead of the exe, and buffers reserved at start so that serving takes no new pinned memory |

It is separate because it has its own toolchain (ROCm 10.2, about 2,400 files and the
full upstream history) and its own release cycle. It is not a submodule, because a
private submodule would break public clones and CI.

## What is in this repository

- `libs/radiance_wrapper/`: the InferDeck side. `vendor/radiance_embed.h` is a copy of the
  engine's `win/embed/embed.h`; the two must match.
- `libs/provider/runtimes/radiance_provider.cpp`: the provider DLL.
- `scripts/New-RadianceEngine.ps1`: packages an engine folder and writes its `engine.json`.
- `scripts/radiance_prefix_hit_check.py`: checks that a prefix-cache hit answers like a cold run.
- `docs/radiance.md`: configuration, the model file and measured results.

## Build the engine

In a checkout of the repository above, at the commit in the table:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File win\setup.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File win\build.ps1 -Flavor hip -GpuTargets gfx1201
```

Then package it as a new engine folder. The script copies the files that the template folder
has and writes `engine.json`:

```powershell
scripts\New-RadianceEngine.ps1 -Out <stage>\radiance-2.9.0-ac41617a -BuildRoot <checkout>\build-win\hip `
    -Template C:\InferDeck\providers\radiance\engines\radiance-2.5.0-9fb19d4c -Version 2.9.0 -BasedOn "Brilliance 0.4.5" -Commit ac41617a
```

All four kernel libraries (`libr4d`, `libgeneric`, `libavx`, `libref`) are required.

## Engine folders and rollback

Each engine build is its own folder under `providers\radiance\engines\`, named
`radiance-<version>-<commit>`, and is never changed after it is made. A model picks one by
folder name with `artifacts.engine`. To roll back, point that line at the previous folder and
restart the gateway. Keep the previous folder
and the `.rad` file it used. The gateway loads one Radiance engine per process.

`engine.json` lists the SHA-256 of every file in the folder and the embed ABI it was built
for. The provider refuses a folder whose files or ABI do not match, and logs
`radiance engine <version> (<based on>, <commit>) loaded from <folder>`. It also refuses a
file in the folder that `engine.json` does not list. A folder without `engine.json` still
loads, with a warning, so engine folders made before manifests keep working.

The manifest catches partial copies, corrupted files and the wrong build in a folder. It is
not tamper protection: `engine.json` sits in the same folder, so anyone who can change the
DLLs can change it too. Only Administrators and SYSTEM may write to `C:\InferDeck`.

## Move to a new engine version

1. Rebase our commits onto the new Brilliance release in the engine repository and push it.
2. Keep `win/embed/embed.h` unchanged. Only add to it, as new exports the provider looks up
   with `GetProcAddress`. Bump `RADIANCE_EMBED_ABI` only for a breaking change, and then keep
   the provider accepting the previous ABI for one release so rollback still works. Copy the
   header over `libs/radiance_wrapper/vendor/radiance_embed.h`.
3. Add a `runtimes/radiance_<version>/README.md` with the new commit and remove this one.
4. Package the new folder and keep the old one. Run the checks in `docs/radiance.md` and
   `scripts/radiance_prefix_hit_check.py` on the GPU before deploying.
