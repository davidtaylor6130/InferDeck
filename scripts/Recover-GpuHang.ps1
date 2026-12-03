#Requires -RunAsAdministrator
param(
    [switch]$Install,
    [string]$Service = 'InferDeck',
    [int]$WindowMinutes = 5,
    [int]$Threshold = 2,
    [int]$CooldownMinutes = 120,
    [string]$StateDir = (Join-Path $env:ProgramData 'InferDeck\gpu-hang-recovery')
)
$ErrorActionPreference = 'Stop'

if ($Install) {
    $script = Join-Path $StateDir 'Recover-GpuHang.ps1'
    New-Item $StateDir -ItemType Directory -Force | Out-Null
    icacls $StateDir /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "icacls failed on $StateDir" }
    $owner = (Get-Acl $StateDir).GetOwner([System.Security.Principal.SecurityIdentifier]).Value
    if ($owner -notin @('S-1-5-18', 'S-1-5-32-544')) {
        throw "$StateDir is owned by $owner; refusing to install a SYSTEM task script from it"
    }
    Copy-Item $PSCommandPath $script -Force
    $action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument "-NoProfile -ExecutionPolicy Bypass -File `"$script`" -Service $Service"
    $trigger = New-ScheduledTaskTrigger -Once -At (Get-Date) -RepetitionInterval (New-TimeSpan -Minutes 1)
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 20) -MultipleInstances IgnoreNew
    Register-ScheduledTask -TaskName 'InferDeck GPU Hang Recovery' -Action $action -Trigger $trigger -Settings $settings -User 'SYSTEM' -RunLevel Highest -Force | Out-Null
    Write-Host "Installed scheduled task 'InferDeck GPU Hang Recovery' running $script every minute."
    return
}

New-Item $StateDir -ItemType Directory -Force | Out-Null
$log = Join-Path $StateDir 'recovery.log'
$last = Join-Path $StateDir 'last-recovery.txt'
$marker = Join-Path $StateDir 'recovery-in-progress.txt'
function Write-Log([string]$Message) { Add-Content $log "$(Get-Date -Format s) $Message" }
$flagOff = Join-Path $StateDir 'failure-flag-off.txt'
function Restore-FailureFlag {
    sc.exe failureflag $Service 1 | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Log "could not restore failure flag on $Service"; return }
    Remove-Item $flagOff -Force -ErrorAction SilentlyContinue
}
function Test-ServiceStopped { (Get-Service $Service -ErrorAction SilentlyContinue).Status -eq 'Stopped' }
function Test-AdaptersOk {
    $gpus = @(Get-PnpDevice -Class Display -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\*' })
    if (-not $gpus.Count) { Write-Log 'no display adapter found' }
    $bad = @($gpus | Where-Object { $_.Status -ne 'OK' })
    foreach ($gpu in $bad) { Write-Log "$($gpu.FriendlyName) status is $($gpu.Status)" }
    ($gpus.Count -gt 0) -and ($bad.Count -eq 0)
}

if (Test-Path $flagOff) { Restore-FailureFlag }

if (Test-Path $marker) {
    $parts = @((Get-Content $marker -ErrorAction SilentlyContinue | Select-Object -First 1) -split '\|')
    $started = [datetime]::MinValue
    $attempts = 0
    if (-not ($parts.Count -ge 2 -and [datetime]::TryParse($parts[0], [ref]$started) -and [int]::TryParse($parts[1], [ref]$attempts))) { $started = [datetime]::MinValue; $attempts = 0 }
    $pending = Get-CimInstance Win32_Service -Filter "Name='$Service'"
    if (-not $pending -or $pending.StartMode -eq 'Disabled') {
        Write-Log "recovery marker removed: $Service is missing or disabled"
        Remove-Item $marker -Force -ErrorAction SilentlyContinue
    } elseif (((Get-Date) - $started).TotalMinutes -gt 30) {
        Write-Log "recovery marker removed: older than 30 min"
        Remove-Item $marker -Force -ErrorAction SilentlyContinue
    } elseif ($pending.State -eq 'Running') {
        Remove-Item $marker -Force -ErrorAction SilentlyContinue
    } elseif ($attempts -ge 3) {
        Write-Log "recovery marker removed: $Service still not running after $attempts resume attempts"
        Remove-Item $marker -Force -ErrorAction SilentlyContinue
    } elseif ($pending.State -eq 'Stopped' -and -not (Test-AdaptersOk)) {
        Write-Log "interrupted recovery found but the display adapter is not OK; $Service not started. Reboot required"
        Remove-Item $marker -Force -ErrorAction SilentlyContinue
    } elseif ($pending.State -eq 'Stopped') {
        Set-Content $marker "$($started.ToString('s'))|$($attempts + 1)"
        Start-Service $Service -ErrorAction SilentlyContinue
        $resumed = (Get-Service $Service).Status
        Write-Log "interrupted recovery found; resume attempt $($attempts + 1) started $Service, state=$resumed"
        if ($resumed -eq 'Running') { Remove-Item $marker -Force -ErrorAction SilentlyContinue }
    }
}

$since = (Get-Date).AddMinutes(-$WindowMinutes)
$processed = Join-Path $StateDir 'processed-dumps.txt'
$seen = @(if (Test-Path $processed) { Get-Content $processed })
$hangs = @(Get-ChildItem (Join-Path $env:SystemRoot 'LiveKernelReports\WATCHDOG') -Filter *.dmp -File -ErrorAction SilentlyContinue |
    Where-Object { $_.LastWriteTime -gt $since -and $seen -notcontains $_.Name })
if ($hangs.Count -lt $Threshold) { return }

Add-Content $processed $hangs.Name

$recent = (Test-Path $last) -and ((Get-Date) - (Get-Item $last).LastWriteTime).TotalMinutes -lt $CooldownMinutes
if ($recent) {
    Write-Log "$($hangs.Count) GPU watchdog reports but a recovery ran within $CooldownMinutes min; taking no action"
    return
}
$svc = Get-Service $Service -ErrorAction SilentlyContinue
if (-not $svc -or $svc.Status -ne 'Running') {
    Write-Log "$($hangs.Count) GPU watchdog reports but $Service is not running; taking no action"
    return
}

Write-Log "$($hangs.Count) GPU watchdog reports in $WindowMinutes min; stopping $Service and restarting the display adapter"
$serviceInfo = Get-CimInstance Win32_Service -Filter "Name='$Service'"
$servicePid = [int]$serviceInfo.ProcessId
$application = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\$Service\Parameters" -ErrorAction SilentlyContinue).Application
$flagWasOn = [bool]((sc.exe qfailureflag $Service) -match 'FAILURE_ACTIONS_ON_NONCRASH_FAILURES\s*:\s*TRUE')
$recovered = $false
$stuck = $false
try {
    if ($flagWasOn) {
        Set-Content $flagOff 'off'
        sc.exe failureflag $Service 0 | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Write-Log "could not turn off failure flag on $Service; $Service left running and display adapter not restarted"
            Set-Content $processed ([string[]]$seen)
            return
        }
    }
    Set-Content $last (Get-Date -Format s)
    Set-Content $marker "$(Get-Date -Format s)|0"
    sc.exe stop $Service | Out-Null
    Start-Sleep 10
    $deadline = (Get-Date).AddSeconds(180)
    do {
        if ($servicePid -gt 0 -and $application) {
            Get-CimInstance Win32_Process -Filter "ParentProcessId=$servicePid" | Where-Object { $_.ExecutablePath -eq $application } |
                ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        }
        Start-Sleep 2
    } until ((Test-ServiceStopped) -or (Get-Date) -gt $deadline)
    $stuck = -not (Test-ServiceStopped)
    if (-not $stuck) {
        $recovered = $true
        foreach ($gpu in Get-PnpDevice -Class Display -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\*' }) {
            if (-not (Test-ServiceStopped)) { Write-Log "$Service is no longer stopped; display adapter not restarted"; $recovered = $false; break }
            $restart = Start-Process pnputil -ArgumentList '/restart-device', "`"$($gpu.InstanceId)`"" -PassThru -NoNewWindow
            $null = $restart.Handle
            if (-not $restart.WaitForExit(120000)) {
                Stop-Process -Id $restart.Id -Force -ErrorAction SilentlyContinue
                Write-Log "restart of $($gpu.FriendlyName) timed out after 120 s"
                $recovered = $false
            } else {
                Write-Log "restarted $($gpu.FriendlyName) exit=$($restart.ExitCode)"
                if ($restart.ExitCode -ne 0) { $recovered = $false }
            }
        }
        Start-Sleep 20
        $adaptersOk = Test-AdaptersOk
        $recovered = $recovered -and $adaptersOk
    }
} catch {
    Write-Log "recovery error: $_"
    $recovered = $false
    $stuck = $false
} finally {
    if ($flagWasOn) { Restore-FailureFlag }
}
if ($stuck) {
    Write-Log "$Service did not stop within 180 s; display adapter not restarted; it is started once it reaches Stopped"
    return
}
if ($recovered -and -not (Test-ServiceStopped)) { Write-Log "$Service is no longer stopped"; $recovered = $false }
if (-not $recovered) {
    Remove-Item $marker -Force -ErrorAction SilentlyContinue
    Write-Log "GPU did not recover; reboot required. $Service is not restarted by this script; automatic start applies after reboot"
    return
}
Start-Service $Service -ErrorAction SilentlyContinue
$state = (Get-Service $Service -ErrorAction SilentlyContinue).Status
Write-Log "$Service state after start: $state"
if ($state -eq 'Running') { Remove-Item $marker -Force -ErrorAction SilentlyContinue }
