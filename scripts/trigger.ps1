# trigger.ps1 - the "button". Run from an elevated shell.
#
# Registers a one-shot SYSTEM task, runs it, waits, removes it.
# The task exists for a few seconds; nothing stays registered afterwards.

[CmdletBinding()]
param(
    [int]$WaitSeconds = 2,
    [switch]$KeepTask
)

$ErrorActionPreference = 'Stop'

$taskName = '_WinUnlock'
$spawn    = Join-Path $PSScriptRoot 'spawn.cmd'

if (-not (Test-Path $spawn)) { throw "missing $spawn" }

# clear any stale registration first
try { Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction Stop } catch { }

$action    = New-ScheduledTaskAction -Execute $spawn
$principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
$settings  = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
                                          -ExecutionTimeLimit (New-TimeSpan -Minutes 2)

Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal `
    -Settings $settings -Force | Out-Null

Start-ScheduledTask -TaskName $taskName
Write-Host "task started, waiting ${WaitSeconds}s"
Start-Sleep -Seconds $WaitSeconds

if (-not $KeepTask) {
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
    Write-Host "task removed"
} else {
    Write-Host "task kept as $taskName"
}
