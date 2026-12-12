# paperclip/Public/broker/ocr_worker.ps1
# Persistent OCR broker for the "powershell" fallback backend of OcrEngine.
# src/vision/ocr_win.cpp embeds this same script and writes it to %TEMP% at
# runtime; this file is the canonical, human-editable copy.
#
# Protocol: one JSON object per line on stdin, one JSON object per line on stdout.
#   -> {"cmd":"ping"}                       <- {"ok":true,"pong":true}
#   -> {"cmd":"ocr","path":"C:\\a.png"}     <- {"ok":true,"lines":[{"text":"..","words":[{"text","x","y","w","h"}]}]}
# Startup line: {"ready":true,"language":"zh-Hans-CN"}
#
# ASCII only on purpose: Windows PowerShell 5.1 falls back to ANSI for BOM-less
# files, so non-ASCII source text would get mangled.
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
[Console]::InputEncoding = New-Object System.Text.UTF8Encoding($false)
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$null = [Windows.Media.Ocr.OcrEngine, Windows.Foundation, ContentType = WindowsRuntime]
$null = [Windows.Storage.StorageFile, Windows.Storage, ContentType = WindowsRuntime]
$null = [Windows.Graphics.Imaging.BitmapDecoder, Windows.Graphics.Imaging, ContentType = WindowsRuntime]
$null = [Windows.Graphics.Imaging.SoftwareBitmap, Windows.Graphics.Imaging, ContentType = WindowsRuntime]
$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' }) [0]
function AwaitResult($operation, $resultType) {
    $asTask = $asTaskGeneric.MakeGenericMethod($resultType)
    $task = $asTask.Invoke($null, @($operation))
    $task.Wait(-1) | Out-Null
    return $task.Result
}
$engine = [Windows.Media.Ocr.OcrEngine]::TryCreateFromUserProfileLanguages()
if ($null -eq $engine) { [Console]::Out.WriteLine('{"ready":false}'); [Console]::Out.Flush(); exit 1 }
$lang = $engine.RecognizerLanguage.LanguageTag
[Console]::Out.WriteLine('{"ready":true,"language":"' + $lang + '"}')
[Console]::Out.Flush()
while ($true) {
    $line = [Console]::In.ReadLine()
    if ($null -eq $line) { break }
    if ($line.Trim().Length -eq 0) { continue }
    try {
        $req = $line | ConvertFrom-Json
        if ($req.cmd -eq 'ping') {
            [Console]::Out.WriteLine('{"ok":true,"pong":true}')
            [Console]::Out.Flush()
            continue
        }
        if ($req.cmd -ne 'ocr') { throw 'unknown cmd' }
        $file = AwaitResult ([Windows.Storage.StorageFile]::GetFileFromPathAsync([string]$req.path)) ([Windows.Storage.StorageFile])
        $stream = AwaitResult ($file.OpenAsync([Windows.Storage.FileAccessMode]::Read)) ([Windows.Storage.Streams.IRandomAccessStream])
        $decoder = AwaitResult ([Windows.Graphics.Imaging.BitmapDecoder]::CreateAsync($stream)) ([Windows.Graphics.Imaging.BitmapDecoder])
        $bitmap = AwaitResult ($decoder.GetSoftwareBitmapAsync()) ([Windows.Graphics.Imaging.SoftwareBitmap])
        $result = AwaitResult ($engine.RecognizeAsync($bitmap)) ([Windows.Media.Ocr.OcrResult])
        $outLines = @()
        foreach ($ln in $result.Lines) {
            $ws = @()
            foreach ($w in $ln.Words) {
                $r = $w.BoundingRect
                $ws += @{ text = $w.Text; x = $r.X; y = $r.Y; w = $r.Width; h = $r.Height }
            }
            $outLines += @{ text = $ln.Text; words = $ws }
        }
        $json = @{ ok = $true; lines = $outLines } | ConvertTo-Json -Depth 6 -Compress
        [Console]::Out.WriteLine($json)
        [Console]::Out.Flush()
        $stream.Dispose()
    } catch {
        $msg = $_.Exception.Message -replace '\\', '/' -replace '"', "'" -replace "`r", ' ' -replace "`n", ' '
        [Console]::Out.WriteLine('{"ok":false,"error":"' + $msg + '"}')
        [Console]::Out.Flush()
    }
}
