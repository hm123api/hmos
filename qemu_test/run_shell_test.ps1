param(
    [int]$BootSeconds = 6
)

# Shell regression for v0.3: built-in commands (ASCII aliases), command history
# via Up/Down, whole-word pinyin phrase candidates, clear, and reboot.
# Boots the BIOS ISO headless, drives the keyboard over the QEMU monitor and
# dumps a frame after each stage into qemu_test\shots\shell-*.ppm.

$ErrorActionPreference = "Stop"
$root   = Split-Path -Parent $PSScriptRoot
$qexe   = if ($env:QEMU) { $env:QEMU } else { "C:\Program Files\qemu\qemu-system-x86_64.exe" }
$iso    = "$root\hmos.iso"
$tdir   = "$root\qemu_test"
$shots  = "$tdir\shots"
New-Item -ItemType Directory -Force -Path $shots | Out-Null

$monPort = 55565
$serial  = "$tdir\serial-shell.log"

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
    -RedirectStandardOutput "$tdir\shell-stdout.log" `
    -RedirectStandardError  "$tdir\shell-stderr.log"

function Send-Monitor([string]$cmd) {
    try {
        $c = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $monPort)
        $w = New-Object System.IO.StreamWriter($c.GetStream())
        $w.NewLine = "`n"
        $w.WriteLine($cmd); $w.Flush()
        Start-Sleep -Milliseconds 140
        $c.Close()
    } catch { Write-Host "[monitor] $($_.Exception.Message)" }
}

function Send-Text([string]$text) {
    foreach ($ch in $text.ToCharArray()) {
        $k = switch ($ch) {
            ' '  { "spc" }
            '-'  { "minus" }
            '.'  { "dot" }
            default { "$ch" }
        }
        Send-Monitor "sendkey $k"
    }
}

function Send-Line([string]$text) {
    Send-Text $text
    Send-Monitor "sendkey ret"
    Start-Sleep -Milliseconds 350
}

function Dump([string]$name) {
    Send-Monitor "screendump $shots\$name.ppm"
    Start-Sleep -Milliseconds 250
}

Start-Sleep -Seconds $BootSeconds

# --- 1. built-in commands ------------------------------------------------
Send-Line "help"
Send-Line "about"
Send-Line "version"
Send-Line "date"
Send-Line "uptime"
Send-Line "firmware"
Send-Line "mem"
Send-Line "echo hello hmos"
Send-Line "nosuchcmd"
Start-Sleep -Milliseconds 200
Dump "shell-cmds"

# --- 2. history: Up recalls the previous command into the prompt ---------
Send-Monitor "sendkey up"
Start-Sleep -Milliseconds 250
Dump "shell-history-one"
Send-Monitor "sendkey down"          # back to a blank line
Start-Sleep -Milliseconds 200

# --- 3. whole-word phrase candidate: nihao -> 你好 ------------------------
Send-Monitor "sendkey tab"
Start-Sleep -Milliseconds 200
Send-Text "nihao"
Start-Sleep -Milliseconds 500
Dump "ime-phrase"
Send-Monitor "sendkey 1"
Start-Sleep -Milliseconds 300
Dump "ime-phrase-picked"
Send-Monitor "sendkey ret"
Start-Sleep -Milliseconds 400
Dump "ime-phrase-enter"

# --- 3b. Chinese command typed through the IME: bangzhu -> 帮助 ----------
Send-Text "bangzhu"
Start-Sleep -Milliseconds 500
Dump "ime-cmd-bangzhu"
Send-Monitor "sendkey 1"
Start-Sleep -Milliseconds 300
Send-Monitor "sendkey ret"
Start-Sleep -Milliseconds 500
Dump "ime-cmd-help"

# --- 4. clear -------------------------------------------------------------
Send-Monitor "sendkey tab"          # back to ASCII
Start-Sleep -Milliseconds 150
Send-Line "clear"
Start-Sleep -Milliseconds 250
Dump "shell-clear"

# --- 5. reboot: the machine should come back to the banner ---------------
Send-Line "reboot"
Start-Sleep -Seconds 5
Dump "shell-reboot"

Start-Sleep -Milliseconds 500
Send-Monitor "quit"
Start-Sleep -Milliseconds 500
if (-not $proc.HasExited) { $proc.Kill() }
Write-Host "[shell] done."