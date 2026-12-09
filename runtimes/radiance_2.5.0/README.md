# Radiance 2.5.0 runtime

The source of the native Radiance engine lives in its own private repository, not here:

| | |
|---|---|
| Repository | https://github.com/davidtaylor6130/InferDeck-Radiance (branch `main`) |
| Commit InferDeck uses | `9fb19d4ce5ba98ff5a38a4b2fb4f35c0ef82e71c` |
| Made from | [Radiance](https://codeberg.org/StillDeadcode/radiance) 2.5.0 (`e96d7d3f0`) and [Brilliance](https://github.com/adamczhang/Brilliance) 0.3.4 (`006a333`) |
| Licence | Apache-2.0 |
| Our additions | `win/embed/` (`radiance_embed.dll`, the in-process C ABI) and the Windows merge |

It is separate because it has its own toolchain (ROCm 10.2, about 2,400 files and the
full upstream history) and its own release cycle. It is not a submodule, because a
private submodule would break public clones and CI.

## What is in this repository

- `libs/radiance_wrapper/`: the InferDeck side. `vendor/radiance_embed.h` is a copy of the
  engine's `win/embed/embed.h`; the two must match.
- `libs/provider/runtimes/radiance_provider.cpp`: the provider DLL.
- `docs/radiance.md`: configuration, the model file and measured results.

## Build the engine

In a checkout of the repository above, at the commit in the table:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File win\setup.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File win\build.ps1 -Flavor hip
```

Copy the result next to `radiance.provider.dll`, in the layout shown in
`docs/radiance.md`. All four kernel libraries (`libr4d`, `libgeneric`, `libavx`,
`libref`) are required.

## Move to a new engine version

1. Merge the new upstream version in the engine repository and push it.
2. Copy `win/embed/embed.h` over `libs/radiance_wrapper/vendor/radiance_embed.h`.
3. Add a `runtimes/radiance_<version>/README.md` with the new commit and remove this one.
4. Run the checks in `docs/radiance.md` on the GPU before deploying.
