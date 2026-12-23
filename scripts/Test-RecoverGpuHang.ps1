param([string]$ScriptUnderTest = (Join-Path $PSScriptRoot 'Recover-GpuHang.ps1'))
$ErrorActionPreference = 'Stop'
$work = Join-Path ([IO.Path]::GetTempPath()) ("rgh-" + [guid]::NewGuid())
New-Item $work -ItemType Directory | Out-Null
$copy = Join-Path $work 'script.ps1'
(Get-Content $ScriptUnderTest) | Where-Object { $_ -notmatch '^#Requires' } | Set-Content $copy
$realRoot = $env:SystemRoot
$env:SystemRoot = Join-Path $work 'win'
New-Item (Join-Path $env:SystemRoot 'LiveKernelReports\WATCHDOG') -ItemType Directory -Force | Out-Null
$app = 'C:\fake\inferdeck-gateway.exe'
$nssm = 'C:\fake\nssm.exe'

function Get-Date { param([string]$Format) $d = [datetime]::Now.AddSeconds($global:skew); if ($Format) { $d.ToString($Format) } else { $d } }
function Start-Sleep { param($Seconds) $global:skew += [int]$Seconds }
function Update-FakeService { if ($global:restartAt -ge 0 -and $global:skew -ge $global:restartAt -and $global:status -eq 'Stopped') { $global:events += 'scm-restart'; $global:scmRestarts += 1; $global:status = 'Running'; $global:restartAt = -1 } }
function sc.exe {
    $global:events += "sc $($args -join ' ')"
    $global:LASTEXITCODE = 0
    if ($args[0] -eq 'stop') { $global:status = if ($global:stopsDone -gt 0) { 'Stopped' } else { 'StopPending' }; $global:stopsDone += 1 }
    if ($args[0] -eq 'qfailureflag') { if ($global:flag -ne 'missing') { "FAILURE_ACTIONS_ON_NONCRASH_FAILURES: $(if ($global:flag -eq 'on') { 'TRUE' } else { 'FALSE' })" } }
    if ($args[0] -eq 'failureflag') {
        if ($args[2] -eq '0' -and $global:failTurnOff) { $global:LASTEXITCODE = 1 }
        elseif ($args[2] -eq '1' -and $global:failRestore -gt 0) { $global:failRestore--; $global:LASTEXITCODE = 1 }
        else { $global:flag = if ($args[2] -eq '1') { 'on' } else { 'off' } }
    }
}
function Get-Service { Update-FakeService; [pscustomobject]@{ Status = $global:status } }
function Start-Service { $global:events += 'start-service'; if ($global:startFails) { throw 'cannot start' }; $global:starts += 1; $global:startedAfterOk = ($global:gpuStatus -eq 'OK'); $global:status = 'Running'; $global:restartAt = -1 }
function Get-ItemProperty {
    $p = [ordered]@{ Application = $app }
    if ($global:flag -ne 'missing') { $p.FailureActionsOnNonCrashFailures = [int]($global:flag -eq 'on') }
    [pscustomobject]$p
}
function eventcreate.exe { $global:alerts += 1; if ($global:eventFails) { throw 'no eventcreate' } }
function Get-CimInstance {
    param($ClassName, $Filter)
    if ($ClassName -eq 'Win32_Service') { return [pscustomobject]@{ ProcessId = 100; PathName = "`"$nssm`" "; StartMode = $global:startMode; State = [string]$global:status } }
    if ($global:throwOnChildQuery) { throw 'cim failed' }
    if ($Filter -match 'ParentProcessId=100') { if ($global:childAlive) { return [pscustomobject]@{ ProcessId = $global:childPid; ExecutablePath = $app } } return }
    if ($Filter -match 'ProcessId=(\d+)' -and [int]$Matches[1] -eq $global:childPid -and $global:childAlive) { return [pscustomobject]@{ ProcessId = $global:childPid; ExecutablePath = $app } }
    if ($Filter -match 'ProcessId=100') { return [pscustomobject]@{ ProcessId = 100; ExecutablePath = $nssm } }
}
function Stop-Process {
    param($Id)
    $global:events += "kill:$Id"
    if ($Id -eq 100) { $global:nssmKilled = $true; $global:status = 'Stopped' }
    if ($Id -eq $global:childPid -and $global:childAlive -and -not $global:nssmKilled) {
        if ($global:respawn -and -not $global:respawned) { $global:respawned = $true; $global:childPid = 201 }
        else { $global:childAlive = $false; if (-not $global:stubborn) { $global:status = 'Stopped'; if ($global:flag -eq 'on') { $global:restartAt = $global:skew + 10 } } }
    }
}
function Get-PnpDevice {
    if ($global:noGpu) { return }
    $s = if ($global:skew -lt $global:okAt) { 'Unknown' } else { $global:gpuStatus }
    [pscustomobject]@{ InstanceId = 'PCI\GPU0'; FriendlyName = 'Fake GPU'; Status = $s }
    if ($global:secondGpu -and -not ($global:secondGone -and $global:events -contains 'restart-device')) { [pscustomobject]@{ InstanceId = 'PCI\GPU1'; FriendlyName = 'Second GPU'; Status = 'OK' } }
    if ($global:disabledGpu) { [pscustomobject]@{ InstanceId = 'PCI\IGPU'; FriendlyName = 'Disabled iGPU'; Status = 'Error'; Problem = 'CM_PROB_DISABLED' } }
}
function Start-Process {
    if ($global:throwOnRestart) { throw 'boom' }
    $global:events += 'restart-device'
    $global:pnpElapsed = 0
    if ($global:gpuAfter) { $global:gpuStatus = $global:gpuAfter }
    if ($global:slowBy) { $global:okAt = $global:skew + $global:slowBy }
    $o = [pscustomobject]@{ Handle = 1; Id = 300; ExitCode = $global:exitCode }
    $o | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
        param($ms)
        $global:skew += $ms / 1000; $global:pnpElapsed += $ms / 1000
        if ($global:comeBack) { $global:comeBack = $false; $global:status = 'Running' }
        Update-FakeService
        if ($global:status -eq 'Running') { $global:runningDuringRestart = $true }
        -not $global:timeout -and $global:pnpElapsed -ge 30
    }
    $o
}

$failures = 0
function Invoke-Case([string]$Name, [scriptblock]$Setup, [scriptblock]$Assert) {
    $global:skew = 0; $global:events = @(); $global:starts = 0; $global:nssmKilled = $false; $global:startedAfterOk = $false; $global:flag = 'off'; $global:restartAt = -1; $global:scmRestarts = 0; $global:runningDuringRestart = $false; $global:failTurnOff = $false; $global:throwOnRestart = $false; $global:childPid = 200; $global:childAlive = $true; $global:respawn = $false; $global:respawned = $false; $global:stubborn = $false; $global:noGpu = $false; $global:failRestore = 0
    $global:alerts = 0; $global:stopsDone = 0; $global:startFails = $false; $global:throwOnChildQuery = $false; $global:okAt = -1; $global:slowBy = 0;$global:disabledGpu = $false; $global:gpuAfter = $null; $global:comeBack = $false; $global:pnpElapsed = 0
    $global:status = 'Running'; $global:startMode = 'Auto'; $global:gpuStatus = 'OK'; $global:exitCode = 0; $global:timeout = $false
    $state = Join-Path $work ([guid]::NewGuid())
    $wd = Join-Path $env:SystemRoot 'LiveKernelReports\WATCHDOG'
    Get-ChildItem $wd -ErrorAction SilentlyContinue | Remove-Item
    & $Setup $state $wd
    try { & $copy -StateDir $state 6>$null } catch { Write-Host "  threw: $_" }
    $ok = $false
    try { $ok = [bool](& $Assert $state) } catch { Write-Host "  error: $_" }
    if ($ok) { Write-Host "PASS $Name" } else { Write-Host "FAIL $Name  [$($global:events -join ', ')]"; Get-Content (Join-Path $state 'recovery.log') -ErrorAction SilentlyContinue; $script:failures++ }
}
function New-Dumps($wd) { 1..2 | ForEach-Object { New-Item (Join-Path $wd "d$_.dmp") -ItemType File -Force | Out-Null } }

Invoke-Case 'normal recovery starts service once, after adapter OK, never kills nssm' { param($s, $wd) New-Dumps $wd } {
    $global:starts -eq 1 -and $global:startedAfterOk -and -not $global:nssmKilled -and
        ($global:events.IndexOf('restart-device') -lt $global:events.IndexOf('start-service')) -and
        -not (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt'))
}
Invoke-Case 'start type is never changed' { param($s, $wd) New-Dumps $wd } {
    -not ($global:events -match 'sc config')
}
Invoke-Case 'adapter timeout leaves service stopped, marker gone, later run does not start' { param($s, $wd) New-Dumps $wd; $global:timeout = $true } {
    $m = Join-Path $args[0] 'recovery-in-progress.txt'
    if ($global:starts -ne 0 -or (Test-Path $m)) { return $false }
    $global:status = 'Stopped'
    & $copy -StateDir $args[0] 6>$null
    $global:starts -eq 0 -and -not $global:nssmKilled -and $global:alerts -eq 1 -and ((Get-Content (Join-Path $args[0] 'recovery.log')) -match 'reboot required')
}
Invoke-Case 'exit 3010 is not recovered' { param($s, $wd) New-Dumps $wd; $global:exitCode = 3010 } { $global:starts -eq 0 }
Invoke-Case 'adapter not OK afterwards is not recovered and alerts' { param($s, $wd) New-Dumps $wd; $global:gpuAfter = 'Error' } { $global:starts -eq 0 -and $global:alerts -eq 1 }
Invoke-Case 'adapter in error at the hang is still restarted' { param($s, $wd) New-Dumps $wd; $global:gpuStatus = 'Error'; $global:gpuAfter = 'OK' } {
    $global:starts -eq 1 -and ($global:events -contains 'restart-device')
}
Invoke-Case 'slow adapter: polled until OK, then started' { param($s, $wd) New-Dumps $wd; $global:slowBy = 85 } { $global:starts -eq 1 -and $global:startedAfterOk }
Invoke-Case 'disabled second adapter is ignored and not restarted' { param($s, $wd) New-Dumps $wd; $global:disabledGpu = $true } {
    $global:starts -eq 1 -and @($global:events | Where-Object { $_ -eq 'restart-device' }).Count -eq 1
}
Invoke-Case 'service restarted by something else during adapter restart is stopped again' { param($s, $wd) New-Dumps $wd; $global:comeBack = $true } {
    $i = $global:events.IndexOf('restart-device')
    $global:starts -eq 1 -and @($global:events[$i..($global:events.Count - 1)] | Where-Object { $_ -eq 'sc stop InferDeck' }).Count -ge 1
}
Invoke-Case 'failed start is logged and marker kept for retry' { param($s, $wd) New-Dumps $wd; $global:startFails = $true } {
    (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt')) -and ((Get-Content (Join-Path $args[0] 'recovery.log')) -match 'start of InferDeck failed')
}
Invoke-Case 'error before adapter restart keeps marker; next run starts once adapter OK' { param($s, $wd) New-Dumps $wd; $global:throwOnChildQuery = $true } {
    if ($global:starts -ne 0 -or -not (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt'))) { return $false }
    $global:throwOnChildQuery = $false; $global:status = 'Stopped'
    & $copy -StateDir $args[0] 6>$null
    $global:starts -eq 1
}
Invoke-Case 'stuck stop does not spend the cooldown' { param($s, $wd) New-Dumps $wd; $global:stubborn = $true } { -not (Test-Path (Join-Path $args[0] 'last-recovery.txt')) }
Invoke-Case 'leftover marker past 30 min with service stopped alerts' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).AddMinutes(-31).ToString('s'))|0"
} { $global:alerts -eq 1 -and $global:starts -eq 0 }
Invoke-Case 'interrupted marker with enabled stopped service resumes start' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).ToString('s'))|0"
} { $global:starts -eq 1 }
Invoke-Case 'owner-disabled service is left alone' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'; $global:startMode = 'Disabled'
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).ToString('s'))|0"
} { $global:starts -eq 0 -and -not (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt')) }

function Test-NoStartOnNextRun($state) {
    $global:status = 'Stopped'
    $before = $global:starts
    & $copy -StateDir $state 6>$null
    $global:starts -eq $before
}
function Test-FlagOnAfterRun { $global:flag -eq 'on' }
Invoke-Case 'flag on: no SCM restart during adapter restart, flag restored, started once' { param($s, $wd) New-Dumps $wd; $global:flag = 'on' } {
    $global:scmRestarts -eq 0 -and -not $global:runningDuringRestart -and $global:starts -eq 1 -and (Test-FlagOnAfterRun) -and
        ($global:events.IndexOf('sc failureflag InferDeck 0') -lt $global:events.IndexOf('sc stop InferDeck')) -and
        ($global:events.IndexOf('sc failureflag InferDeck 1') -lt $global:events.IndexOf('start-service')) -and
        -not $global:nssmKilled -and -not (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt'))
}
Invoke-Case 'flag on: adapter timeout restores flag and leaves service stopped' { param($s, $wd) New-Dumps $wd; $global:flag = 'on'; $global:timeout = $true } {
    $global:starts -eq 0 -and $global:scmRestarts -eq 0 -and (Test-FlagOnAfterRun)
}
Invoke-Case 'flag on: exception mid-recovery still restores flag' { param($s, $wd) New-Dumps $wd; $global:flag = 'on'; $global:throwOnRestart = $true } {
    $global:starts -eq 0 -and (Test-FlagOnAfterRun) -and ($global:events -contains 'sc failureflag InferDeck 1') -and (Test-NoStartOnNextRun $args[0])
}
Invoke-Case 'flag on: cannot turn off, service untouched' { param($s, $wd) New-Dumps $wd; $global:flag = 'on'; $global:failTurnOff = $true } {
    -not ($global:events -match 'sc stop') -and -not ($global:events -contains 'restart-device') -and $global:starts -eq 0 -and $global:status -eq 'Running'
}
Invoke-Case 'flag off or missing: never touched' { param($s, $wd) New-Dumps $wd; $global:flag = 'missing' } {
    -not ($global:events -match 'sc failureflag') -and $global:starts -eq 1
}
Invoke-Case 'interrupted run with flag left off: flag restored, service resumed' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'; $global:flag = 'off'
    Set-Content (Join-Path $s 'failure-flag-off.txt') 'off'
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).ToString('s'))|0"
} { (Test-FlagOnAfterRun) -and $global:starts -eq 1 -and -not (Test-Path (Join-Path $args[0] 'failure-flag-off.txt')) }
Invoke-Case 'interrupted run with flag left off and service disabled: flag restored, service left alone' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'; $global:flag = 'off'; $global:startMode = 'Disabled'
    Set-Content (Join-Path $s 'failure-flag-off.txt') 'off'
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).ToString('s'))|0"
} { (Test-FlagOnAfterRun) -and $global:starts -eq 0 }

Invoke-Case 'O1: error after stop is not recovered; next run does not start' { param($s, $wd) New-Dumps $wd; $global:throwOnRestart = $true } {
    $global:starts -eq 0 -and -not (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt')) -and (Test-NoStartOnNextRun $args[0])
}
Invoke-Case 'O1: leftover marker with adapter not OK is not started, retried later' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'; $global:gpuStatus = 'Error'
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).ToString('s'))|0"
} { $global:starts -eq 0 -and (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt')) }
Invoke-Case 'O1: leftover marker with no display adapter is not started' {
    param($s, $wd) New-Item $s -ItemType Directory | Out-Null; $global:status = 'Stopped'; $global:noGpu = $true
    Set-Content (Join-Path $s 'recovery-in-progress.txt') "$((Get-Date).ToString('s'))|0"
} { $global:starts -eq 0 }
Invoke-Case 'O2: respawned gateway child is killed, adapter restarted, service started' { param($s, $wd) New-Dumps $wd; $global:respawn = $true } {
    $global:starts -eq 1 -and ($global:events -contains 'restart-device') -and -not $global:nssmKilled
}
Invoke-Case 'O2: service stuck stopping leaves marker, adapter untouched, starts once Stopped' { param($s, $wd) New-Dumps $wd; $global:stubborn = $true } {
    if ($global:starts -ne 0 -or ($global:events -contains 'restart-device') -or -not (Test-Path (Join-Path $args[0] 'recovery-in-progress.txt'))) { return $false }
    $global:status = 'Stopped'
    & $copy -StateDir $args[0] 6>$null
    $global:starts -eq 1
}
Invoke-Case 'O3: failed flag restore is retried on the next run' { param($s, $wd) New-Dumps $wd; $global:flag = 'on'; $global:failRestore = 1 } {
    if ($global:flag -ne 'off' -or -not (Test-Path (Join-Path $args[0] 'failure-flag-off.txt'))) { return $false }
    & $copy -StateDir $args[0] 6>$null
    (Test-FlagOnAfterRun) -and -not (Test-Path (Join-Path $args[0] 'failure-flag-off.txt'))
}
Invoke-Case 'O4: no display adapter is not recovered' { param($s, $wd) New-Dumps $wd; $global:noGpu = $true } {
    $global:starts -eq 0 -and (Test-NoStartOnNextRun $args[0])
}
Invoke-Case 'O5: failed flag turn-off does not burn cooldown or dumps' { param($s, $wd) New-Dumps $wd; $global:flag = 'on'; $global:failTurnOff = $true } {
    if ($global:starts -ne 0 -or (Test-Path (Join-Path $args[0] 'last-recovery.txt'))) { return $false }
    $global:failTurnOff = $false
    & $copy -StateDir $args[0] 6>$null
    $global:starts -eq 1
}

Invoke-Case 'saved adapter missing after restart is not recovered' { param($s, $wd) New-Dumps $wd; $global:secondGpu = $true; $global:secondGone = $true } { $global:starts -eq 0 -and $global:alerts -eq 1 }
Invoke-Case 'failing eventcreate does not break the run' { param($s, $wd) New-Dumps $wd; $global:timeout = $true; $global:eventFails = $true } {
    $global:alerts -eq 1 -and ((Get-Content (Join-Path $args[0] 'recovery.log')) -match 'eventcreate failed')
}
Invoke-Case 'gateway child is killed when the service comes back during adapter restart' { param($s, $wd) New-Dumps $wd; $global:comeBack = $true } {
    $i = $global:events.IndexOf('restart-device')
    @($global:events[$i..($global:events.Count - 1)] | Where-Object { $_ -like 'kill:*' }).Count -ge 1 -or -not $global:childAlive
}

# The installed task must pass every setting on; the line is evaluated here without running -Install.
$ast = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $ScriptUnderTest).Path, [ref]$null, [ref]$null)
$assignment = $ast.Find({ param($node) $node -is [System.Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -eq '$action' }, $true)
$taskArguments = & {
    function New-ScheduledTaskAction { param($Execute, $Argument) $Argument }
    $script = 'C:\s\Recover-GpuHang.ps1'; $Service = 'Svc'; $WindowMinutes = 9; $Threshold = 7; $CooldownMinutes = 30; $StateDir = 'C:\my state\'
    . ([scriptblock]::Create($assignment.Extent.Text))
    $action
}
if ($taskArguments -like '*-Service Svc -WindowMinutes 9 -Threshold 7 -CooldownMinutes 30 -StateDir "C:\my state"') { Write-Host 'PASS install passes custom settings to the task' }
else { Write-Host "FAIL install passes custom settings to the task  [$taskArguments]"; $failures++ }

$env:SystemRoot = $realRoot
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
if ($failures) { Write-Host "$failures failed"; exit 1 }
Write-Host 'all passed'
