param(
    [int]$Seconds = 14
)

# Smoke test for the built-in mini pinyin IME: boot BIOS ISO, toggle the IME
# with Tab, type pinyin, pick candidates by number. Screendumps verify the
# candidate bar and the hanzi inserted into the line.

$ErrorActionPreference = "Stop"
$root   = Split-Path -Parent $PSScriptRoot
$qexe   = if ($env:QEMU) { $env:QEMU } else { "C:\Program Files\qemu\qemu-system-x86_64.exe" }
$iso    = "$root\hmos.iso"
$tdir   = "$root\qemu_test"
$shots  = "$tdir\shots"
New-Item -ItemType Directory -Force -Path $shots | Out-Null

$monPort = 55563
$serial  = "$tdir\serial-ime.log"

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
    -RedirectStandardOutput "$tdir\ime-stdout.log" `
    -RedirectStandardError  "$tdir\ime-stderr.log"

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

# Wait for Limine countdown + kernel handoff.
Start-Sleep -Seconds 6

# Toggle IME on.
Send-Monitor "sendkey tab"
Start-Sleep -Milliseconds 250

# Type "ni" -> candidate "你".
foreach ($ch in @("n","i")) { Send-Monitor "sendkey $ch" }
Start-Sleep -Milliseconds 400
Send-Monitor "screendump $shots\ime-pinyin-ni.ppm"
Start-Sleep -Milliseconds 200

# Pick candidate 1.
Send-Monitor "sendkey 1"
Start-Sleep -Milliseconds 400
Send-Monitor "screendump $shots\ime-pick-ni.ppm"

# Type "hao" -> candidates 好 / 号.
foreach ($ch in @("h","a","o")) { Send-Monitor "sendkey $ch" }
Start-Sleep -Milliseconds 400
Send-Monitor "screendump $shots\ime-pinyin-hao.ppm"

# Pick candidate 2 (号).
Send-Monitor "sendkey 2"
Start-Sleep -Milliseconds 400
Send-Monitor "screendump $shots\ime-pick-hao.ppm"

# Submit the line.
Send-Monitor "sendkey ret"
Start-Sleep -Milliseconds 500
Send-Monitor "screendump $shots\ime-enter.ppm"

Start-Sleep -Seconds 1
Send-Monitor "quit"
Start-Sleep -Milliseconds 500
if (-not $proc.HasExited) { $proc.Kill() }
Write-Host "[ime] done."
