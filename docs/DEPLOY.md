# InferDeck Windows deployment

InferDeck deploys as one native executable (core only), its `providers\` folder with every runtime DLL, and a matched static dashboard. See [providers.md](providers.md).
The live installation is outside the repository at `C:\InferDeck`.

## Authoritative boot target

The production boot mechanism is the automatic LocalSystem NSSM service
`InferDeck`. Verify it before every activation:

```powershell
Get-CimInstance Win32_Service -Filter "Name='InferDeck'"
Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\InferDeck\Parameters'
```

Expected registry values are `Application=C:\InferDeck\inferdeck-gateway.exe`,
`AppDirectory=C:\InferDeck`, and `AppParameters=-c config\gateway.yml`.
Legacy InferDeck startup, logon, and watchdog tasks and the old
`InferDeckGateway` service are disabled. Do not deploy through them. Reconfirm
this state because boot configuration can drift independently of files.

With `-c config\gateway.yml`, startup prefers `config\gateway.active.yml` when it exists and loads successfully. Dashboard configuration edits persist in that active profile. Back up both files and update the active profile when applying settings; changing only the bootstrap file may have no effect.

## Crash recovery

The automatic startup type handles boot, not application crashes. The NSSM
`Parameters\AppExit` default must be `Restart`, with `AppRestartDelay=5000`.
Windows service recovery must also restart the service after 10, 30, and 60
seconds, reset its failure count after one day, and cover non-crash failures.
An explicit `Stop-Service InferDeck` still leaves the service stopped.

Apply or repair these settings from an elevated PowerShell session:

```powershell
.\scripts\Set-WindowsServiceRecovery.ps1
sc.exe qfailure InferDeck
sc.exe qfailureflag InferDeck
```

The repair verifies the NSSM service executable, exports its previous registry
configuration, and changes recovery settings without restarting the gateway.
After a changed restart delay, restart the service during an authorized idle
window so NSSM reloads that setting. Validate automatic restart with an isolated
NSSM test service; do not terminate production merely to test recovery.

`scripts\Install-WindowsService.ps1` installs or repairs the authoritative
service and applies the same recovery policy. Keep it beside
`Set-WindowsServiceRecovery.ps1` in a deployed installation. Use
`scripts\Start-WindowsService.ps1` to start and health-check the service; it
never launches a second gateway or stops unrelated model processes.

## Matched artifacts

Build both artifacts from one source revision:

```powershell
cmake --build build --target inferdeck-gateway --config Release --parallel
pnpm --filter dashboard build
```

Activate the executable, the DLLs beside it, the complete `providers\` directory and the complete static directory from the same build, plus `data\pricing.json` and `data\model-bundles.json` from the same source revision. Mirror `providers\` so files from an older layout do not stay behind, and keep the Radiance engine folders in `providers\radiance\engines\`. A single runtime can later be replaced on its own by swapping its `providers\<runtime>\` folder (providers.md, Recipe B). Preserve the installation's settings and validate any configuration changes before activation.

The gateway resolves `static` relative to its executable. Copy `apps\inferdeck-gateway\static\` to `C:\InferDeck\static\` with the matching executable and DLLs. Remove stale hashed bundles from the staged directory before the directory swap. `Testing/Test-PackagedGateway.ps1` verifies an isolated package's health endpoint and served dashboard bytes.

## Prove build identity

Every development and release executable reports its semantic version, full Git
revision, and dirty state:

```powershell
& .\build\bin\Release\inferdeck-gateway.exe --version
```

A release candidate must report the expected 40-character revision and
`dirty=false`. Source archives without `.git` metadata must configure with
`-DINFERDECK_BUILD_REVISION=<full-sha>`. After activation,
`GET /api/inferdeck/v1/health` must report the same `version`, `build_revision`,
and `build_dirty=false`. Stop verification if the CLI, health response, release
manifest, and intended source revision do not agree.

## Backup and activation

Explicit owner authorization is required before writing `C:\InferDeck` or
restarting the service.

1. Capture the source commit, artifact hashes, service registry values, running
   service and child PIDs, configuration revision, and live endpoint behavior.
2. Back up the active executable and the DLLs beside it, the complete
   `providers\` directory (including the Radiance engine folders), the complete
   static directory, `data\*.json`, `config\gateway.yml`, StatsDb with WAL and SHM files, managed-model
   manifests, and service registry values into one timestamped rollback set. Do not copy a live StatsDb while a writer is active; stop the writer/service or use the SQLite backup API, and include the resulting WAL/SHM files.
3. Validate staged configuration and open a copy of StatsDb with the new build.
4. Stop only the verified `InferDeck` service and confirm its NSSM parent and
   gateway child exited.
5. Replace the executable, the DLLs beside it, `data\pricing.json`,
   `data\model-bundles.json` and the complete static directory. Mirror
   `providers\`, keeping `providers\radiance\engines\`. Then apply validated
   configuration and state migrations.
6. Start `InferDeck` and verify the service PID, gateway child, executable,
   DLL and provider hashes, configuration revision, static asset hashes, and
   that `GET /api/inferdeck/v1/providers` reports every runtime installed.

An on-disk replacement is not a deployment until the restarted process and
live listener prove those exact artifacts are active.

## Secure LAN and credentials

The OpenAI bearer token authenticates only `/v1`. Rotate it through the
versioned configuration transaction, verify the new token, and prove the old
token returns 401.

The dashboard session can remember login for 30 days. Logout invalidates the session; control-token rotation requires proving the old token and old session fail.

Remote administration is separately opt-in. Enable
`control.allow_remote`, use a distinct control token with at least 32
cookie-safe ASCII characters, configure exact HTTP or HTTPS origins, and carry
traffic over an encrypted overlay because the listener has no TLS. Forwarded
headers and reverse proxies never inherit loopback authority. After rotation,
prove unauthenticated, data-token, wrong-origin, and stale-token control
requests fail. Remote dashboards exchange the control token for an HTTP-only,
same-site session cookie; loopback dashboard access remains passwordless.

## Verification and rollback

Verify the strict route manifest; official Python and JavaScript SDK clients;
Chat and Responses stream and non-stream; linked media formats; control
security; request correlation through logs, StatsDb, SSE, metrics, and the
dashboard; and the absence of Python, FFmpeg, `llama-server`, proxy, or other
runtime child processes. Verify reboot persistence through NSSM separately from
the immediate restart.

Rollback is a matched-set operation. Stop the same verified service, restore
the executable, DLLs, `providers\` directory, data files, complete static
directory, configuration, StatsDb, and manifests from one rollback set, restart, and repeat health, model, dashboard,
request, and boot-target probes. If a file is locked or a target differs, stop
and request owner direction.
