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
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 10) -MultipleInstances IgnoreNew
    Register-ScheduledTask -TaskName 'InferDeck GPU Hang Recovery' -Action $action -Trigger $trigger -Settings $settings -User 'SYSTEM' -RunLevel Highest -Force | Out-Null
    Write-Host "Installed scheduled task 'InferDeck GPU Hang Recovery' running $script every minute."
    return
}

New-Item $StateDir -ItemType Directory -Force | Out-Null
$log = Join-Path $StateDir 'recovery.log'
$last = Join-Path $StateDir 'last-recovery.txt'
$marker = Join-Path $StateDir 'recovery-in-progress.txt'
function Write-Log([string]$Message) { Add-Content $log "$(Get-Date -Format s) $Message" }
function Restore-FailureFlag {
    sc.exe failureflag $Service 1 | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Log "could not restore failure flag on $Service"; return }
    if (Test-Path $marker) { Set-Content $marker (@((Get-Content $marker | Select-Object -First 1) -split '\|' | Select-Object -First 2) -join '|') }
}
function Test-ServiceStopped { (Get-Service $Service -ErrorAction SilentlyContinue).Status -eq 'Stopped' }

if (Test-Path $marker) {
    $parts = @((Get-Content $marker -ErrorAction SilentlyContinue | Select-Object -First 1) -split '\|')
    if ($parts.Count -ge 3 -and $parts[2] -eq 'flag') { Restore-FailureFlag }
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
$serviceExe = if ($serviceInfo.PathName -match '^\s*"([^"]+)"') { $Matches[1] } else { ($serviceInfo.PathName.Trim() -split '\s+')[0] }
$application = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\$Service\Parameters" -ErrorAction SilentlyContinue).Application
$children = @(if ($servicePid -gt 0 -and $application) {
    Get-CimInstance Win32_Process -Filter "ParentProcessId=$servicePid" | Where-Object { $_.ExecutablePath -eq $application }
})
Set-Content $last (Get-Date -Format s)
$flagWasOn = [bool]((sc.exe qfailureflag $Service) -match 'FAILURE_ACTIONS_ON_NONCRASH_FAILURES\s*:\s*TRUE')
Set-Content $marker "$(Get-Date -Format s)|0$(if ($flagWasOn) { '|flag' })"
function Stop-IfPathMatches([int]$ProcessId, [string]$Path) {
    $current = Get-CimInstance Win32_Process -Filter "ProcessId=$ProcessId" -ErrorAction SilentlyContinue
    if ($current -and $current.ExecutablePath -eq $Path) { Stop-Process -Id $ProcessId -Force -ErrorAction SilentlyContinue }
}
$recovered = $false
try {
    $flagOff = $true
    if ($flagWasOn) {
        sc.exe failureflag $Service 0 | Out-Null
        $flagOff = $LASTEXITCODE -eq 0
        if (-not $flagOff) { Write-Log "could not turn off failure flag on $Service; $Service left running and display adapter not restarted" }
    }
    if ($flagOff) {
        sc.exe stop $Service | Out-Null
        Start-Sleep 10
        foreach ($child in $children) { Stop-IfPathMatches $child.ProcessId $application }
        $deadline = (Get-Date).AddSeconds(60)
        while (-not (Test-ServiceStopped) -and (Get-Date) -lt $deadline) { Start-Sleep 2 }
        $recovered = Test-ServiceStopped
        if (-not $recovered) { Write-Log "$Service did not stop within 60 s; display adapter not restarted" }
    }
    if ($recovered) {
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
        foreach ($gpu in Get-PnpDevice -Class Display -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\*' }) {
            if ($gpu.Status -ne 'OK') { Write-Log "$($gpu.FriendlyName) status is $($gpu.Status) after restart"; $recovered = $false }
        }
    }
} finally {
    if ($flagWasOn) { Restore-FailureFlag }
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
