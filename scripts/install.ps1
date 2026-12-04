[CmdletBinding()]
param([switch]$Uninstall)

$ErrorActionPreference = 'Stop'
$name = '_WinUnlock'
$cmd  = Join-Path $PSScriptRoot 'spawn.cmd'

try { Unregister-ScheduledTask -TaskName $name -Confirm:$false -ErrorAction Stop } catch { }

if ($Uninstall) { 'removed'; exit 0 }

if (-not (Test-Path $cmd)) { Write-Error "missing $cmd"; exit 2 }

$action    = New-ScheduledTaskAction -Execute $cmd
$principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
$settings  = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries `
                                          -DontStopIfGoingOnBatteries `
                                          -ExecutionTimeLimit (New-TimeSpan -Minutes 2)

# 无触发器：只供按需启动
Register-ScheduledTask -TaskName $name -Action $action -Principal $principal `
    -Settings $settings -Force | Out-Null

# 默认 ACL 只允许管理员启动，放开给已认证用户，免提权触发
$sddl = 'D:(A;;FA;;;BA)(A;;FA;;;SY)(A;;GRGX;;;AU)'
try {
    $svc = New-Object -ComObject Schedule.Service
    $svc.Connect()
    $svc.GetFolder('\').GetTask($name).SetSecurityDescriptor($sddl, 0)
} catch {
    Write-Output "sddl: $($_.Exception.Message)"
    exit 4
}

'installed'
