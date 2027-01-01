# Release reproducibility

`VERSION` is the authoritative product version. CMake reads it before
`project()`, native binaries receive it through `INFERDECK_VERSION`, the
dashboard reads it during the Vite build, and release metadata reads the same
file. Package metadata must match it at a release commit. The gateway embeds the
full source revision and dirty state at build time. `--version` and
`GET /api/inferdeck/v1/health` expose that identity. A clean release must report
`dirty=false`; a source archive without `.git` metadata must pass the full SHA
through `INFERDECK_BUILD_REVISION` during CMake configuration.

The Windows release environment is pinned to:

- GitHub's `windows-2025` runner image;
- Vulkan SDK `1.4.309.0`, downloaded from LunarG by a versioned URL and checked
  against SHA-256
  `48b132169b64fe65cdb0f20970195335a65354e73f1ea5373032c2a8bbad4297`;
- vcpkg baseline `77df67cfff9c12ccfdb52284e07c87c75092f723`;
- llama.cpp submodule `7b923e60af99239b876f33c192b736623ab573cf` (upstream
  v1.2.0, 2026-12-16), which downloads its own shader compiler sources during
  the build and checks them against SHA-256 values in the submodule;
- Vulkan-Headers submodule `015e25c3c91b70eb1a754d36fb14c4ba6ad9b0b9`;
- stable-diffusion.cpp submodule `01c463a223203f374f70b2a0aa83c1301cdbcaae`,
  built against llama.cpp's ggml (`SD_USE_UPSTREAM_GGML=ON`);
- acestep.cpp submodule `dea01b490beb0a58dfd6d4b8d37bfb8392236176`;
- sherpa-onnx `v2.0.4` Windows shared runtime archive, SHA-256
  `02b6a651f12fbddab0264a5cacc91a99507e591e0407de3c3a136495797bb838`,
  plus its pinned C API header, SHA-256
  `584fab7e0a2e5efc2655fcf181f5949bf2fb506fbec0994c042cdf57b3ed277b`;
- immutable commit SHAs for every GitHub Action.

`VULKAN_SDK` or `INFERDECK_VULKAN_SDK_ROOT` must identify the exact pinned SDK
directory. Configuration fails when the directory name or required headers,
import library, or shader compiler do not match. There is no developer-machine
fallback.

Update dependencies in a dedicated pull request. Change the vcpkg baseline and
submodule gitlinks explicitly, run the complete clean verification matrix, and
record upstream revisions and compatibility results in the pull request. Do not
track a branch, `latest`, or an unverified installer.

Publishing a GitHub release for the tag `v<VERSION>` starts the release workflow;
pushing a tag starts nothing, and a manual run only builds. Publish it with "Set
as a pre-release" on. The workflow attaches the files and then makes it the
latest release, so nobody is offered a release without files. The title and notes
stay as they were published. If the build fails for a reason outside the code, run
it again. If the code needs a fix, delete the release and its tag, then publish it
again from the fixed commit: a second run builds the old commit.

The release workflow emits `DEPENDENCIES.json`, `SBOM.spdx.json`,
`release-manifest.json`, and `SHA256SUMS.txt`. The dependency manifest records
locked-input hashes, exact installed vcpkg versions, and submodule commits. The
SPDX 2.3 document records resolved vcpkg packages, submodule commits, and the
dashboard's resolved production dependency closure. The notice collector reads
that JavaScript closure from `pnpm --filter dashboard list --prod --depth
Infinity --json`; it does not infer packages from pnpm's storage layout.

`THIRD_PARTY_NOTICES/` contains direct license, notice, and copyright files
found for those components and for explicitly provisioned native runtimes.
`THIRD_PARTY_NOTICES.json` lists every inspected component and reports missing
notice artifacts. Pinned sherpa-onnx and ONNX Runtime notices are included under `licenses/`,
with upstream URLs and SHA-256 hashes in `licenses/sources.json`. This remains
a partial dependency inventory, not a complete transitive licensing audit. A missing local notice
remains `NOASSERTION` in SPDX and requires separate licensing review. The
release manifest hashes every packaged file, and `SHA256SUMS.txt` hashes the
final archive.

Builds are expected to differ in PE timestamps and debug metadata until the
native toolchain supports deterministic linking for the complete vendored
graph. Compare release manifests and explain every differing hash. Functional
equivalence requires identical version, source commit, dependency manifest,
submodule revisions, dashboard assets, tests, and API contract results.

Signing is conditional on release credentials. When no signing certificate is
available, the workflow publishes checksummed but explicitly unsigned
artifacts. A signed release must verify the executable signature before the
files are attached, and attach a detached signature for the release manifest.
