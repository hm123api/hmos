param(
    [int]$Lines = 2,
    [int]$Delay = 260
)

# Regression for the reported bug: after submitting Chinese lines and moving to
# a new prompt row, typing again must draw the candidate bar directly under the
# *current* prompt, not on an older line. Boots BIOS ISO, drives the IME over
# the QEMU monitor, and dumps a frame with the candidate bar visible.

$ErrorActionPreference = "Stop"
$root   = Split-Path -Parent $PSScriptRoot
$qexe   = if ($env:QEMU) { $env:QEMU } else { "C:\Program Files\qemu\qemu-system-x86_64.exe" }
$iso    = "$root\hmos.iso"
$tdir   = "$root\qemu_test"
$shots  = "$tdir\shots"
New-Item -ItemType Directory -Force -Path $shots | Out-Null

$monPort = 55564
$serial  = "$tdir\serial-imeline.log"

$qargs = @(
    "-machine", "pc-q35-9.2",
    "-m", "512",
    "-drive", "file=$iso,media=cdrom,index=2",
    "-boot", "d",
    "-serial", "file:`"$serial`"",
    "-monitor", "tcp:127.0.0.1:$monPort,server=on,wait=off",
    "-vga", "std",
    "-display", "none"
)

$proc = Start-Process -FilePath $qexe -ArgumentList $qargs -NoNewWindow -PassThru `
    -RedirectStandardOutput "$tdir\imeline-stdout.log" `
    -RedirectStandardError  "$tdir\imeline-stderr.log"

function Send-Monitor([string]$cmd) {
    try {
        $c = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $monPort)
        $w = New-Object System.IO.StreamWriter($c.GetStream())
        $w.NewLine = "`n"
        $w.WriteLine($cmd); $w.Flush()
        Start-Sleep -Milliseconds 180
        $c.Close()
    } catch { Write-Host "[monitor] $($_.Exception.Message)" }
}

function Type-Keys([string[]]$keys) {
    foreach ($k in $keys) { Send-Monitor "sendkey $k" }
}

Start-Sleep -Seconds 6

# Enter pinyin mode once and keep it on across submissions.
Send-Monitor "sendkey tab"
Start-Sleep -Milliseconds 250

for ($i = 0; $i -lt $Lines; $i++) {
    Type-Keys @("n","i")
    Start-Sleep -Milliseconds $Delay
    Send-Monitor "sendkey 1"
    Start-Sleep -Milliseconds $Delay
    Send-Monitor "sendkey ret"
    Start-Sleep -Milliseconds $Delay
}

Send-Monitor "screendump $shots\imeline-before-type.ppm"
Start-Sleep -Milliseconds 250

# Type a new pinyin on the fresh prompt row: the bar must appear right below it.
Type-Keys @("h","a","o")
Start-Sleep -Milliseconds 500
Send-Monitor "screendump $shots\imeline-after-type.ppm"
Start-Sleep -Milliseconds 250

Start-Sleep -Seconds 1
Send-Monitor "quit"
Start-Sleep -Milliseconds 500
if (-not $proc.HasExited) { $proc.Kill() }
Write-Host "[imeline] done."
