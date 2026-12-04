<#
  windows-permissions - 锁定 / 解锁 / 状态 / 截屏

  status [-Quiet] [-Json]      当前锁定状态；退出码 0=已解锁 1=已锁定
  lock                          立刻锁屏
  unlock [-TimeoutSec N]        一键解锁
  wait   [-TimeoutSec N]        等待已解锁
  shot   [-Monitor N] [-Process P] [-TitleLike T] [-Out path]
                                默认整屏（主显示器）；给 -Process 才抓窗口
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0, Mandatory = $true)]
    [ValidateSet('status', 'lock', 'unlock', 'wait', 'shot', 'secret', 'install', 'uninstall', 'fastunlock', 'help')]
    [string]$Command,

    [Parameter(Position = 1)][string]$Value,
    [string]$Out,
    [string]$Process,
    [string]$TitleLike,
    [int]$Monitor = -1,
    [int]$TimeoutSec = 15,
    [switch]$Quiet,
    [switch]$Json
)

$ErrorActionPreference = 'Stop'

$Root    = $PSScriptRoot
$Exe     = Join-Path $Root 'unlock.exe'
$Trigger = Join-Path $Root 'trigger.ps1'
$Capture = Join-Path $PSScriptRoot 'capture-window.ps1'

if (-not (Test-Path $Exe)) { Write-Error "missing $Exe"; exit 2 }

function Get-LockState {
    $state = 'UNKNOWN'
    foreach ($line in (& $Exe status)) {
        if ($line -match '^lock state\s*=\s*(\w+)') { $state = $Matches[1] }
    }
    $state
}

function Start-Elevated([string]$File) {
    Start-Process powershell -Verb RunAs -ArgumentList @(
        '-NoProfile', '-WindowStyle', 'Hidden',
        '-ExecutionPolicy', 'Bypass', '-File', $File
    ) | Out-Null
}

function Invoke-Installer([bool]$Uninstall) {
    $inst = Join-Path $Root 'install.ps1'
    $a = @('-NoProfile', '-WindowStyle', 'Hidden', '-ExecutionPolicy', 'Bypass', '-File', $inst)
    if ($Uninstall) { $a += '-Uninstall' }
    $p = Start-Process powershell -Verb RunAs -ArgumentList $a -Wait -PassThru
    return [bool]($p -and $p.ExitCode -eq 0)
}

function Wait-Unlocked([int]$Seconds) {
    $deadline = (Get-Date).AddSeconds($Seconds)
    while ((Get-Date) -lt $deadline) {
        if ((Get-LockState) -eq 'UNLOCKED') { return $true }
        Start-Sleep -Milliseconds 250
    }
    return $false
}

function Get-ForegroundProcess {
    if (-not ('WinPerm.Fg' -as [type])) {
        Add-Type -Namespace WinPerm -Name Fg -MemberDefinition @'
[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
'@
    }
    $h = [WinPerm.Fg]::GetForegroundWindow()
    if ($h -eq [IntPtr]::Zero) { return $null }
    $procId = 0
    [void][WinPerm.Fg]::GetWindowThreadProcessId($h, [ref]$procId)
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    if ($p) { return $p.ProcessName }
    return $null
}

switch ($Command) {

    'help' {
        Get-Help $PSCommandPath -Detailed
        exit 0
    }

    'install' {
        if (Invoke-Installer $false) { 'installed'; exit 0 } else { 'FAILED'; exit 1 }
    }
    'uninstall' {
        if (Invoke-Installer $true) { 'removed'; exit 0 } else { 'FAILED'; exit 1 }
    }
    'fastunlock' {
        # 没装就装一次，然后直接用常驻任务解锁
        $ready = $false
        try { $null = & schtasks /run /tn _WinUnlock 2>&1; $ready = ($LASTEXITCODE -eq 0) } catch { $ready = $false }
        if (-not $ready) {
            if (-not (Invoke-Installer $false)) { 'FAILED: install'; exit 1 }
            try { $null = & schtasks /run /tn _WinUnlock 2>&1 } catch { }
        }
        $ok = Wait-Unlocked $TimeoutSec
        if ($Quiet) { if ($ok) { exit 0 } else { exit 1 } }
        if ($ok) { 'UNLOCKED'; exit 0 } else { 'FAILED: still locked'; exit 1 }
    }

    'secret' {
        if (-not $Value) {
            Write-Error 'usage: windows-permissions.cmd secret <pin>'
            exit 1
        }
        & $Exe setsecret $Value | Out-Null
        if ($LASTEXITCODE -ne 0) { 'FAILED'; exit 1 }

        $bin = Join-Path $Root 'secret.bin'
        if (-not (Test-Path $bin)) { 'FAILED'; exit 1 }

        # The plaintext copy is the thing this command exists to get rid of.
        $txt = Join-Path $Root 'secret.txt'
        if (Test-Path $txt) { Remove-Item $txt -Force -ErrorAction SilentlyContinue }

        'stored'
        exit 0
    }

    'status' {
        $state = Get-LockState
        $unlocked = ($state -eq 'UNLOCKED')
        if ($Quiet) { if ($unlocked) { exit 0 } else { exit 1 } }
        if ($Json) {
            [pscustomobject]@{ state = $state; locked = (-not $unlocked) } |
                ConvertTo-Json -Compress
        } else {
            $state
        }
        if ($unlocked) { exit 0 } else { exit 1 }
    }

    'lock' {
        if (-not ('WinPerm.Native' -as [type])) {
            Add-Type -Namespace WinPerm -Name Native -MemberDefinition @'
[DllImport("user32.dll", SetLastError = true)]
public static extern bool LockWorkStation();
'@
        }
        [void][WinPerm.Native]::LockWorkStation()
        Start-Sleep -Milliseconds 800
        $state = Get-LockState
        if ($Quiet) { if ($state -eq 'LOCKED') { exit 0 } else { exit 1 } }
        $state
        if ($state -eq 'LOCKED') { exit 0 } else { exit 1 }
    }

    'unlock' {
        # 装过任务就直接启动它，免去每次提权和注册。
        # 任务不存在时 schtasks 会往 stderr 输出，Stop 偏好下会抛异常，用 try 吃掉。
        $rc = 1
        try { $null = & schtasks /run /tn _WinUnlock 2>&1; $rc = $LASTEXITCODE } catch { $rc = 1 }
        if ($rc -ne 0) { Start-Elevated $Trigger }
        $ok = Wait-Unlocked $TimeoutSec
        if ($Quiet) { if ($ok) { exit 0 } else { exit 1 } }
        if ($ok) { 'UNLOCKED'; exit 0 } else { 'FAILED: still locked'; exit 1 }
    }

    'wait' {
        $ok = Wait-Unlocked $TimeoutSec
        if ($Quiet) { if ($ok) { exit 0 } else { exit 1 } }
        if ($ok) { 'UNLOCKED'; exit 0 } else { 'TIMEOUT'; exit 1 }
    }

    'shot' {
        if (-not $Out) {
            $Out = Join-Path $env:TEMP ("wp-{0}.png" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
        }

        if (-not $Process) {
            # DPI-aware first, otherwise monitor bounds are reported in the
            # scaled coordinate space and the capture comes back too small.
            if (-not ('WinPerm.Dpi' -as [type])) {
                Add-Type -Namespace WinPerm -Name Dpi -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
'@
            }
            [void][WinPerm.Dpi]::SetProcessDPIAware()

            # 默认每块显示器各存一张；-Monitor N 只抓那一块。
            Add-Type -AssemblyName System.Windows.Forms, System.Drawing

            $all = [System.Windows.Forms.Screen]::AllScreens
            if ($all.Count -eq 0) { Write-Error "no display"; exit 2 }

            function Save-Screen($r, $path) {
                $bmp = New-Object System.Drawing.Bitmap $r.Width, $r.Height
                $g = [System.Drawing.Graphics]::FromImage($bmp)
                $g.CopyFromScreen($r.Left, $r.Top, 0, 0, $bmp.Size)
                $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
                $g.Dispose(); $bmp.Dispose()
            }

            if ($Monitor -ge 0) {
                if ($Monitor -ge $all.Count) { Write-Error "no monitor $Monitor"; exit 2 }
                $b = $all[$Monitor].Bounds
                Save-Screen $b $Out
                "$Out ($($b.Width) x $($b.Height))"
            } elseif ($all.Count -eq 1) {
                $b = $all[0].Bounds
                Save-Screen $b $Out
                "$Out ($($b.Width) x $($b.Height))"
            } else {
                $dir = [System.IO.Path]::GetDirectoryName($Out)
                $stem = [System.IO.Path]::GetFileNameWithoutExtension($Out)
                $ext = [System.IO.Path]::GetExtension($Out)
                $i = 0
                foreach ($s in $all) {
                    $i++
                    $pth = Join-Path $dir ("$stem-$i$ext")
                    Save-Screen $s.Bounds $pth
                    "$pth ($($s.Bounds.Width) x $($s.Bounds.Height))"
                }
            }
            exit 0
        }

        $proc = $Process
        if (-not $proc) { $proc = Get-ForegroundProcess }
        if (-not $proc) { Write-Error 'no foreground window; pass -Process'; exit 1 }

        if (-not (Test-Path $Capture)) { Write-Error "missing $Capture"; exit 2 }

        # Window capture via PrintWindow: the window renders itself into a DC,
        # so the lock screen covering it makes no difference. An empty
        # -TitleLike is parsed as a missing argument, so it is only appended
        # when set.
        $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $Capture,
                     '-ProcessName', $proc, '-Out', $Out)
        if ($TitleLike) { $argList += @('-TitleLike', $TitleLike) }

        & powershell @argList | Out-Host

        if (Test-Path $Out) { $Out; exit 0 } else { exit 1 }
    }
}
