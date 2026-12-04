param(
  [string]$ProcessName = 'msedge',
  [string]$TitleLike = '',
  [string]$Out = 'C:\tmp\window.png'
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class WinShot {
  public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc cb, IntPtr lp);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr hWnd, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern int GetClassName(IntPtr hWnd, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hWnd, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
  public static List<IntPtr> H = new List<IntPtr>();
  public static bool Cb(IntPtr h, IntPtr l) { H.Add(h); return true; }
  public static List<IntPtr> All() { H.Clear(); EnumWindows(new EnumWindowsProc(Cb), IntPtr.Zero); return H; }
}
"@

# Must be DPI-aware BEFORE GetWindowRect, otherwise the rect is the scaled
# logical size and PrintWindow only captures the top-left part of the window.
[WinShot]::SetProcessDPIAware() | Out-Null

$pids = @(Get-Process -Name $ProcessName -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
if (-not $pids) { Write-Output "no process: $ProcessName"; exit 1 }

$hit = $null
$bestArea = 0
foreach ($h in [WinShot]::All()) {
  $wpid = 0
  [WinShot]::GetWindowThreadProcessId($h, [ref]$wpid) | Out-Null
  if (-not ($pids -contains [int]$wpid)) { continue }
  if (-not [WinShot]::IsWindowVisible($h)) { continue }
  $sb = New-Object System.Text.StringBuilder 512
  [WinShot]::GetWindowText($h, $sb, 512) | Out-Null
  $title = $sb.ToString()
  if ($TitleLike -and $title -notmatch $TitleLike) { continue }
  $r = New-Object WinShot+RECT
  [WinShot]::GetWindowRect($h, [ref]$r) | Out-Null
  $area = ($r.Right - $r.Left) * ($r.Bottom - $r.Top)
  if ($area -le 0) { continue }
  # No TitleLike: pick the largest window so popups/bubbles never win.
  if (-not $hit -or $area -gt $bestArea) {
    $hit = [pscustomobject]@{ Handle = $h; Pid = $wpid; Title = $title; R = $r }
    $bestArea = $area
  }
}

if (-not $hit) { Write-Output "no matching window: $ProcessName / $TitleLike"; exit 2 }

$w = $hit.R.Right - $hit.R.Left
$ht = $hit.R.Bottom - $hit.R.Top
$bmp = New-Object System.Drawing.Bitmap $w, $ht
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
# 2 = PW_RENDERFULLCONTENT: required for Chromium/Electron windows, otherwise black.
$ok = [WinShot]::PrintWindow($hit.Handle, $hdc, 2)
$g.ReleaseHdc($hdc)
$g.Dispose()
$dir = Split-Path -Parent $Out
if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()

Write-Output ("saved={0} printWindow={1} pid={2} size={3}x{4} title={5}" -f $Out, $ok, $hit.Pid, $w, $ht, $hit.Title)
