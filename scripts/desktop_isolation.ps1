# Paperclip 虚拟桌面 / 后台操作探针（P0 可行性验证）
#
# 目的：在真实 Windows 会话里验证两件事，并给出可复现的实验结论：
#   A) 后台操作（PostMessage 点击）不会移动鼠标、不会改变前台窗口（"静默操作"兜底路线）；
#   B) CreateDesktop 隔离桌面是否可用：能否在上面启动进程/建窗口/GDI 截图，
#      父进程（用户桌面）是否完全无感，清理后是否没有残留进程/桌面。
#
# Usage:
#   .\scripts\desktop_isolation.ps1                    # 跑全部测试，输出 PASS/FAIL + JSON 报告
#   .\scripts\desktop_isolation.ps1 -Test BackgroundClick
#   .\scripts\desktop_isolation.ps1 -Test IsolatedDesktop
#   .\scripts\desktop_isolation.ps1 -Action OpenDesktop "notepad.exe"   # 在隔离桌面跑一个程序
#   .\scripts\desktop_isolation.ps1 -Action ListDesktops
#
# 注意：测试会在当前用户桌面创建/销毁一个名为 PaperclipTest-* 的隐藏桌面，不切换用户桌面，
#       不发送任何全局输入（SendInput 未使用）。若创建桌面被安全软件拦截，会给出明确 FAIL。
param(
    [ValidateSet('All', 'BackgroundClick', 'IsolatedDesktop')]
    [string]$Test = 'All',
    [ValidateSet('Run', 'OpenDesktop', 'ListDesktops')]
    [string]$Action = 'Run',
    [string]$Command = '',
    [int]$TimeoutSec = 40,
    [switch]$KeepArtifacts
)

$ErrorActionPreference = 'Stop'
$script:Checks = New-Object System.Collections.Generic.List[object]
function Record([bool]$ok, [string]$name, [string]$detail = '') {
    $script:Checks.Add([pscustomobject]@{ ok = $ok; check = $name; detail = $detail })
    $tag = if ($ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  [${tag}] " + $name + $(if ($detail) { "   ($detail)" } else { '' }))
}
function Section([string]$t) { Write-Host ("
=== " + $t + " ===") }

Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;

public static class W32 {
    public const uint GENERIC_ALL = 0x10000000;
    public const uint CREATE_NO_WINDOW = 0x08000000;
    public const uint DFCS_BUTTONPUSH = 0x10;
    public const int WM_LBUTTONDOWN = 0x0201;
    public const int WM_LBUTTONUP = 0x0202;
    public const int WM_LBUTTONDBLCLK = 0x0203;
    public const int WM_SETFOCUS = 0x0007;
    public const int WM_SETCURSOR = 0x0020;

    [StructLayout(LayoutKind.Sequential)]
    public struct STARTUPINFOW {
        public int cb;
        public string lpReserved;
        public string lpDesktop;
        public string lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2;
        public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESS_INFORMATION {
        public IntPtr hProcess, hThread;
        public int dwProcessId, dwThreadId;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr CreateDesktopW(string lpszDesktop, IntPtr lpszDevice, IntPtr pDevmode,
        uint dwFlags, uint dwDesiredAccess, IntPtr lpsa);
    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr OpenDesktopW(string lpszDesktop, uint dwFlags, bool fInherit, uint dwDesiredAccess);
    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool CloseDesktop(IntPtr hDesktop);
    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool SwitchDesktop(IntPtr hDesktop);
    [DllImport("user32.dll")]
    public static extern IntPtr GetThreadDesktop(int dwThreadId);
    [DllImport("user32.dll")]
    public static extern bool GetCursorPos(out POINT p);
    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")]
    public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")]
    public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr FindWindowW(string lpClassName, string lpWindowName);
    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool PostMessageW(IntPtr hWnd, int msg, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")]
    public static extern IntPtr GetDC(IntPtr hWnd);
    [DllImport("user32.dll")]
    public static extern int ReleaseDC(IntPtr hWnd, IntPtr hDC);
    [DllImport("user32.dll")]
    public static extern int GetSystemMetrics(int nIndex);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool CreateProcessW(string lpApplicationName, string lpCommandLine,
        IntPtr lpProcessAttributes, IntPtr lpThreadAttributes, bool bInheritHandles,
        uint dwCreationFlags, IntPtr lpEnvironment, string lpCurrentDirectory,
        ref STARTUPINFOW lpStartupInfo, out PROCESS_INFORMATION lpProcessInformation);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool TerminateProcess(IntPtr hProcess, uint uExitCode);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint WaitForSingleObject(IntPtr hHandle, uint dwMilliseconds);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool CloseHandle(IntPtr hObject);

    // ---- GDI helpers: capture the calling thread's desktop surface ----
    [StructLayout(LayoutKind.Sequential)]
    public struct BITMAPINFOHEADER {
        public int biSize, biWidth, biHeight;
        public short biPlanes, biBitCount;
        public int biCompression, biSizeImage, biXPelsPerMeter, biYPelsPerMeter, biClrUsed, biClrImportant;
    }
    [DllImport("gdi32.dll")]
    public static extern IntPtr CreateCompatibleDC(IntPtr hdc);
    [DllImport("gdi32.dll")]
    public static extern IntPtr CreateCompatibleBitmap(IntPtr hdc, int w, int h);
    [DllImport("gdi32.dll")]
    public static extern IntPtr SelectObject(IntPtr hdc, IntPtr obj);
    [DllImport("gdi32.dll")]
    public static extern bool DeleteObject(IntPtr obj);
    [DllImport("gdi32.dll")]
    public static extern bool DeleteDC(IntPtr hdc);
    [DllImport("gdi32.dll")]
    public static extern bool BitBlt(IntPtr hdcDest, int xDest, int yDest, int w, int h,
        IntPtr hdcSrc, int xSrc, int ySrc, int rop);
    [DllImport("gdi32.dll")]
    public static extern int GetDIBits(IntPtr hdc, IntPtr hbmp, uint start, uint lines,
        byte[] bits, ref BITMAPINFOHEADER bi, uint usage);

    // Capture the desktop of the calling process (GetDC(NULL) = caller's desktop).
    // Returns non-black pixels / distinct colors / a cheap hash, without needing image files.
    public static string CaptureDesktopStats(int strideSample = 7) {
        int w = GetSystemMetrics(0), h = GetSystemMetrics(1);
        IntPtr screen = GetDC(IntPtr.Zero);
        IntPtr mem = CreateCompatibleDC(screen);
        IntPtr bmp = CreateCompatibleBitmap(screen, w, h);
        IntPtr old = SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, h, screen, 0, 0, 0x00CC0020 /*SRCCOPY*/);
        var bi = new BITMAPINFOHEADER();
        bi.biSize = Marshal.SizeOf(typeof(BITMAPINFOHEADER));
        bi.biWidth = w; bi.biHeight = -h; bi.biPlanes = 1; bi.biBitCount = 32; bi.biCompression = 0;
        byte[] pixels = new byte[w * h * 4];
        GetDIBits(mem, bmp, 0, (uint)h, pixels, ref bi, 0);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(IntPtr.Zero, screen);
        long nonBlack = 0, colored = 0;
        var colors = new HashSet<int>();
        for (int y = 0; y < h; y += strideSample) {
            for (int x = 0; x < w; x += strideSample) {
                int i = (y * w + x) * 4;
                int b = pixels[i], g = pixels[i + 1], r = pixels[i + 2];
                if (r > 8 || g > 8 || b > 8) nonBlack++;
                if (Math.Abs(r - g) > 24 || Math.Abs(g - b) > 24) colored++;
                colors.Add((r << 16) | (g << 8) | b);
            }
        }
        long samples = ((long)(w / strideSample)) * ((long)(h / strideSample));
        return string.Format("{{\"w\":{0},\"h\":{1},\"samples\":{2},\"nonBlack\":{3},\"colored\":{4},\"colors\":{5}}}",
            w, h, samples, nonBlack, colored, colors.Count);
    }

    // Launch a process on a specific window station\\desktop (lpDesktop).
    public static int StartProcessOnDesktop(string commandLine, string desktopName, string cwd) {
        var si = new STARTUPINFOW();
        si.cb = Marshal.SizeOf(typeof(STARTUPINFOW));
        si.lpDesktop = desktopName;
        PROCESS_INFORMATION pi;
        bool ok = CreateProcessW(null, commandLine, IntPtr.Zero, IntPtr.Zero, false,
            CREATE_NO_WINDOW, IntPtr.Zero, cwd, ref si, out pi);
        if (!ok) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        CloseHandle(pi.hThread);
        return pi.dwProcessId;
    }

    public static bool DesktopExists(string name) {
        IntPtr h = OpenDesktopW(name, 0, false, GENERIC_ALL);
        if (h == IntPtr.Zero) return false;
        CloseDesktop(h);
        return true;
    }

    public static string CursorAndForeground() {
        POINT p; GetCursorPos(out p);
        IntPtr fg = GetForegroundWindow();
        return string.Format("{{\"cursor\":[{0},{1}],\"foreground\":{2}}}", p.X, p.Y, fg.ToInt64());
    }
}

// Visible-but-not-activated form: proves a PostMessage click works while the user's
// foreground window / cursor stay untouched.
public class BgClickForm : Form {
    public bool Clicked = false;
    private Button btn;
    public BgClickForm() {
        this.Text = "PaperclipBgClickProbe";
        this.ShowInTaskbar = false;
        this.StartPosition = FormStartPosition.CenterScreen;
        this.Width = 320; this.Height = 200;
        btn = new Button();
        btn.Text = "probe";
        btn.Left = 80; btn.Top = 60; btn.Width = 160; btn.Height = 50;
        btn.Click += (s, e) => { Clicked = true; };
        this.Controls.Add(btn);
    }
    protected override bool ShowWithoutActivation { get { return true; } }
    public IntPtr ButtonHandle() { return btn.Handle; }
}
'@ -ReferencedAssemblies System.Windows.Forms, System.Drawing

function Get-CaptureStats {
    return ([W32]::CaptureDesktopStats(7) | ConvertFrom-Json)
}

function Test-BackgroundClick {
    Section "A) 后台点击（PostMessage，不抢鼠标/前台）"
    # 共享桌面上其它 agent 可能移动鼠标；先把光标钉在固定位置，再验证我们的点击不移动它。
    $origCursor = [W32]::CursorAndForeground() | ConvertFrom-Json
    [W32]::SetCursorPos(200, 200) | Out-Null
    Start-Sleep -Milliseconds 150
    $before = [W32]::CursorAndForeground() | ConvertFrom-Json
    $form = New-Object BgClickForm
    $form.Show()
    Start-Sleep -Milliseconds 300
    $btn = $form.ButtonHandle()
    # Post WM_LBUTTONDOWN/UP at the button's center (client coords 10,10 is inside).
    $lparam = [IntPtr]([int](10 -bor (10 -shl 16)))
    $okDown = [W32]::PostMessageW($btn, [W32]::WM_LBUTTONDOWN, [IntPtr]1, $lparam)
    $okUp = [W32]::PostMessageW($btn, [W32]::WM_LBUTTONUP, [IntPtr]0, $lparam)
    # BM_CLICK (0x00F5): documented way to programmatically click a Win32/WinForms button via 
    # a window message (no SendInput, no cursor move, no foreground change).
    $okBm = [W32]::PostMessageW($btn, 0x00F5, [IntPtr]0, [IntPtr]0)
    # PostMessage only queues; pump the target thread's message loop so the button sees it.
    for ($i = 0; $i -lt 20; $i++) { [System.Windows.Forms.Application]::DoEvents(); Start-Sleep -Milliseconds 20 }
    $clicked = $form.Clicked
    $after = [W32]::CursorAndForeground() | ConvertFrom-Json
    $form.Close()
    [System.Windows.Forms.Application]::DoEvents()
    Record ($okDown -and $okUp -and $okBm) "PostMessage 点击已投递（WM_LBUTTONDOWN/UP + BM_CLICK）" ("down=" + $okDown + " up=" + $okUp + " bm=" + $okBm)
    Record $clicked "按钮收到后台点击（Click 事件触发）"
    Record (($before.cursor[0] -eq $after.cursor[0]) -and ($before.cursor[1] -eq $after.cursor[1])) `
        "鼠标位置未变" ("before=" + ($before.cursor -join ',') + " after=" + ($after.cursor -join ','))
    [W32]::SetCursorPos($origCursor.cursor[0], $origCursor.cursor[1]) | Out-Null
    Record ($before.foreground -eq $after.foreground) "前台窗口未变" ("fg=" + $before.foreground + " -> " + $after.foreground)
    return [pscustomobject]@{ before = $before; after = $after; clicked = $clicked }
}

function Test-IsolatedDesktop {
    Section "B) CreateDesktop 隔离桌面（进程/窗口/GDI 截图/清理）"
    $desktopName = "PaperclipTest-" + [guid]::NewGuid().ToString('N').Substring(0, 8)
    $before = [W32]::CursorAndForeground() | ConvertFrom-Json
    $beforeStats = Get-CaptureStats
    $art = Join-Path $env:TEMP ("pc_iso_" + $desktopName)
    New-Item -ItemType Directory -Force $art | Out-Null
    $childPs1 = Join-Path $art 'child.ps1'
    $childJson = Join-Path $art 'child.json'
    $childErr = Join-Path $art 'child.error.txt'
    $stopFile = Join-Path $art 'stop.flag'

    $childCode = @'
param([string]$OutJson, [string]$StopFile, [string]$ErrFile)
$ErrorActionPreference = 'Stop'
try {
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices; using System.Drawing;
public static class C32 {
  [DllImport("user32.dll")] public static extern IntPtr GetDC(IntPtr h);
  [DllImport("user32.dll")] public static extern int ReleaseDC(IntPtr h, IntPtr dc);
  [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
  [DllImport("gdi32.dll")] public static extern IntPtr CreateCompatibleDC(IntPtr dc);
  [DllImport("gdi32.dll")] public static extern IntPtr CreateCompatibleBitmap(IntPtr dc, int w, int h);
  [DllImport("gdi32.dll")] public static extern IntPtr SelectObject(IntPtr dc, IntPtr o);
  [DllImport("gdi32.dll")] public static extern bool BitBlt(IntPtr d, int x, int y, int w, int h, IntPtr s, int sx, int sy, int rop);
  [DllImport("gdi32.dll")] public static extern int GetDIBits(IntPtr dc, IntPtr bmp, uint st, uint ln, byte[] bits, ref BIH bi, uint us);
  [DllImport("gdi32.dll")] public static extern bool DeleteObject(IntPtr o);
  [DllImport("gdi32.dll")] public static extern bool DeleteDC(IntPtr dc);
  [StructLayout(LayoutKind.Sequential)] public struct BIH { public int biSize, biWidth, biHeight; public short biPlanes, biBitCount; public int biCompression, biSizeImage, biXPelsPerMeter, biYPelsPerMeter, biClrUsed, biClrImportant; }
  public static string Stats() {
    int w = GetSystemMetrics(0), h = GetSystemMetrics(1);
    IntPtr s = GetDC(IntPtr.Zero), m = CreateCompatibleDC(s), b = CreateCompatibleBitmap(s, w, h);
    IntPtr old = SelectObject(m, b);
    BitBlt(m, 0, 0, w, h, s, 0, 0, 0x00CC0020);
    var bi = new BIH(); bi.biSize = Marshal.SizeOf(typeof(BIH)); bi.biWidth = w; bi.biHeight = -h; bi.biPlanes = 1; bi.biBitCount = 32;
    byte[] px = new byte[w*h*4]; GetDIBits(m, b, 0, (uint)h, px, ref bi, 0);
    SelectObject(m, old); DeleteObject(b); DeleteDC(m); ReleaseDC(IntPtr.Zero, s);
    long nonBlack = 0; var colors = new System.Collections.Generic.HashSet<int>();
    for (int y = 0; y < h; y += 5) for (int x = 0; x < w; x += 5) {
      int i = (y*w+x)*4; int bb = px[i], gg = px[i+1], rr = px[i+2];
      if (rr > 8 || gg > 8 || bb > 8) nonBlack++;
      colors.Add((rr<<16)|(gg<<8)|bb);
    }
    return "{\"w\":" + w + ",\"h\":" + h + ",\"nonBlack\":" + nonBlack + ",\"colors\":" + colors.Count + "}";
  }
}
"@
$form = New-Object System.Windows.Forms.Form
$form.Text = "PaperclipIsolatedProbeWindow"
$form.Width = 420; $form.Height = 240
$form.BackColor = [System.Drawing.Color]::FromArgb(20, 120, 220)
$form.StartPosition = 'Manual'; $form.Left = 40; $form.Top = 40
$form.Show()
[System.Windows.Forms.Application]::DoEvents()
$stats = [C32]::Stats()
$obj = [ordered]@{
    pid = $PID
    desktop = $env:PC_ISO_DESKTOP
    windowTitle = $form.Text
    windowHandle = $form.Handle.ToInt64()
    capture = ($stats | ConvertFrom-Json)
    readyAt = (Get-Date).ToString('s')
}
[System.IO.File]::WriteAllText($OutJson, ($obj | ConvertTo-Json -Depth 4), (New-Object System.Text.UTF8Encoding($false)))
$deadline = (Get-Date).AddSeconds(25)
while ((Get-Date) -lt $deadline -and -not (Test-Path $StopFile)) {
    [System.Windows.Forms.Application]::DoEvents()
    Start-Sleep -Milliseconds 100
}
$form.Close()
} catch { [System.IO.File]::WriteAllText($ErrFile, ($_.Exception.ToString()), (New-Object System.Text.UTF8Encoding($false))); exit 2 }
'@
    [System.IO.File]::WriteAllText($childPs1, $childCode, (New-Object System.Text.UTF8Encoding($false)))

    $desktop = [W32]::CreateDesktopW($desktopName, [IntPtr]::Zero, [IntPtr]::Zero, 0, [W32]::GENERIC_ALL, [IntPtr]::Zero)
    if ($desktop -eq [IntPtr]::Zero) {
        $err = [System.ComponentModel.Win32Exception]::new([System.Runtime.InteropServices.Marshal]::GetLastWin32Error()).Message
        Record $false "CreateDesktop 成功" ($desktopName + " : " + $err)
        Record $false "隔离桌面进程/截图/清理（前置失败跳过）" ""
        return $null
    }
    Record $true "CreateDesktop 成功" $desktopName
    $pid2 = 0
    try {
        $env:PC_ISO_DESKTOP = $desktopName
        $cmd = 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File "' + $childPs1 + '" -OutJson "' + $childJson + '" -StopFile "' + $stopFile + '" -ErrFile "' + $childErr + '"'
        $pid2 = [W32]::StartProcessOnDesktop($cmd, $desktopName, $art)
        Record ($pid2 -gt 0) "在隔离桌面启动子进程" ("pid=" + $pid2)

        $deadline = (Get-Date).AddSeconds($TimeoutSec)
        while ((Get-Date) -lt $deadline -and -not (Test-Path $childJson) -and -not (Test-Path $childErr)) { Start-Sleep -Milliseconds 200 }
        if (Test-Path $childErr) { $et = Get-Content $childErr -Raw -Encoding UTF8; Record $false '隔离桌面子进程启动报错' ($et.Substring(0, [Math]::Min(300, $et.Length))) }
        $child = $null
        if (Test-Path $childJson) { $child = Get-Content $childJson -Raw -Encoding UTF8 | ConvertFrom-Json }
        Record ($null -ne $child) "隔离桌面子进程就绪并回报" ($(if ($child) { "pid=" + $child.pid + " title=" + $child.windowTitle } else { 'no child.json' }))
        if ($child) {
            Record ([bool]($child.capture.nonBlack -gt 0)) "隔离桌面 GDI 截图拿到内容（非黑屏）" `
                ("nonBlack=" + $child.capture.nonBlack + " colors=" + $child.capture.colors + " " + $child.capture.w + "x" + $child.capture.h)
            $hostSees = [W32]::FindWindowW($null, $child.windowTitle)
            Record ($hostSees -eq [IntPtr]::Zero) "用户桌面（宿主）看不到隔离桌面窗口" ("FindWindow=" + $hostSees)
            $statsAfter = Get-CaptureStats
            Record ([bool]($statsAfter.nonBlack -gt 0)) "宿主自己的截图仍正常（未受影响）" ("nonBlack=" + $statsAfter.nonBlack)
        }
        $after = [W32]::CursorAndForeground() | ConvertFrom-Json
        Record (($before.cursor[0] -eq $after.cursor[0]) -and ($before.cursor[1] -eq $after.cursor[1])) "用户鼠标未被移动" ("before=" + ($before.cursor -join ',') + " after=" + ($after.cursor -join ','))
        Record ($before.foreground -eq $after.foreground) "用户前台窗口未变" ("fg=" + $before.foreground + " -> " + $after.foreground)

        # stop child, wait, verify cleanup
        New-Item -ItemType File -Path $stopFile -Force | Out-Null
        $proc = Get-Process -Id $pid2 -ErrorAction SilentlyContinue
        if ($proc) { $proc.WaitForExit(15000) | Out-Null }
        $still = Get-Process -Id $pid2 -ErrorAction SilentlyContinue
        if ($still) { [W32]::TerminateProcess($still.Handle, 1) | Out-Null; Start-Sleep -Milliseconds 500 }
        Record ($null -eq (Get-Process -Id $pid2 -ErrorAction SilentlyContinue)) "隔离桌面子进程已退出（无残留进程）" ("pid=" + $pid2)
    } finally {
        [W32]::CloseDesktop($desktop) | Out-Null
        Remove-Item Env:\PC_ISO_DESKTOP -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 300
    Record (-not [W32]::DesktopExists($desktopName)) "隔离桌面已关闭（无残留桌面）" $desktopName
    if (-not $KeepArtifacts) { Remove-Item $art -Recurse -Force -ErrorAction SilentlyContinue }
    return [pscustomobject]@{ desktop = $desktopName; childPid = $pid2; child = $child; beforeStats = $beforeStats }
}

function Invoke-OpenDesktop([string]$cmd) {
    if (-not $cmd) { throw '-Action OpenDesktop 需要 -Command（例如 "notepad.exe"）' }
    $desktopName = "PaperclipAgent-" + [guid]::NewGuid().ToString('N').Substring(0, 8)
    $desktop = [W32]::CreateDesktopW($desktopName, [IntPtr]::Zero, [IntPtr]::Zero, 0, [W32]::GENERIC_ALL, [IntPtr]::Zero)
    if ($desktop -eq [IntPtr]::Zero) { throw "CreateDesktop 失败" }
    try {
        $pid2 = [W32]::StartProcessOnDesktop($cmd, $desktopName, (Get-Location).Path)
        Write-Host ("[isolate] 已在隔离桌面 '" + $desktopName + "' 启动: " + $cmd + "  (pid=" + $pid2 + ")")
        Write-Host "[isolate] 注意：该桌面的窗口用户看不到；GDI 截图仅该桌面内的进程自己能拿到，DXGI 不可用。"
        Write-Host "[isolate] 按 Enter 结束该进程并清理桌面..."
        Read-Host | Out-Null
        $p = Get-Process -Id $pid2 -ErrorAction SilentlyContinue
        if ($p) { [W32]::TerminateProcess($p.Handle, 0) | Out-Null; Start-Sleep -Milliseconds 500 }
    } finally {
        [W32]::CloseDesktop($desktop) | Out-Null
    }
    Write-Host ("[isolate] 已清理: " + $desktopName)
}

function Invoke-ListDesktops {
    # Enumerate window station desktops via .NET is not exposed; use a small C# enumerator.
    Add-Type -TypeDefinition @'
using System; using System.Collections.Generic; using System.Runtime.InteropServices; using System.Text;
public static class DeskEnum {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr GetProcessWindowStation();
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern bool EnumDesktopsW(IntPtr hwinsta, EnumDesktopProc lpEnumFunc, IntPtr lParam);
  delegate bool EnumDesktopProc(string name, IntPtr lParam);
  [DllImport("user32.dll")] static extern IntPtr GetThreadDesktop(int dwThreadId);
  [DllImport("kernel32.dll")] static extern int GetCurrentThreadId();
  public static List<string> List() {
    var list = new List<string>();
    EnumDesktopsW(GetProcessWindowStation(), (n, l) => { list.Add(n); return true; }, IntPtr.Zero);
    return list;
  }
  public static string Current() {
    // best-effort: not all desktops expose their name; report list only
    return "";
  }
}
'@
    $names = [DeskEnum]::List()
    Write-Host "当前窗口站的桌面:"
    foreach ($n in $names) { Write-Host ("  - " + $n) }
    return $names
}

Write-Host "=== Paperclip 虚拟桌面/后台操作可行性探针 ==="
Write-Host ("session=" + $env:SESSIONNAME + "  user=" + $env:USERNAME + "  time=" + (Get-Date -Format 's'))
if ($Action -eq 'OpenDesktop') { Invoke-OpenDesktop $Command; exit 0 }
if ($Action -eq 'ListDesktops') { Invoke-ListDesktops | Out-Null; exit 0 }

$result = [ordered]@{ generatedAt = (Get-Date).ToString('s'); session = $env:SESSIONNAME; checks = @() }
if ($Test -eq 'All' -or $Test -eq 'BackgroundClick') {
    try { $r = Test-BackgroundClick; $result['backgroundClick'] = $r } catch { Record $false '后台点击测试异常' ($_.Exception.Message) }
}
if ($Test -eq 'All' -or $Test -eq 'IsolatedDesktop') {
    try { $r = Test-IsolatedDesktop; if ($r) { $result['isolatedDesktop'] = $r } } catch { Record $false '隔离桌面测试异常' ($_.Exception.Message) }
}
$result['checks'] = @($script:Checks.ToArray())
$result['passed'] = @($script:Checks | Where-Object { $_.ok }).Count
$result['failed'] = @($script:Checks | Where-Object { -not $_.ok }).Count
$reportDir = Join-Path $PSScriptRoot '..\UserData\logs'
New-Item -ItemType Directory -Force $reportDir | Out-Null
$reportPath = Join-Path $reportDir 'desktop_isolation_report.json'
[System.IO.File]::WriteAllText($reportPath, ($result | ConvertTo-Json -Depth 8), (New-Object System.Text.UTF8Encoding($false)))
Write-Host ("
=== 结果: " + $result.passed + " passed, " + $result.failed + " failed ===")
Write-Host ("报告: " + (Resolve-Path $reportPath))
if ($result.failed -gt 0) { exit 1 }
exit 0
