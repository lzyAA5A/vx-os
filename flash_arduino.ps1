# flash_arduino.ps1 - put a VX-OS image into the UNO R4 WiFi and prove it.
#
#   .\flash_arduino.ps1                 flash _tmp\vxos_r4.ino.bin, verify, boot
#   .\flash_arduino.ps1 -Port COM8
#
# How the board is flashed (the stock `arduino-cli upload` does NOT work on
# this board - its 1200-bps touch never puts the RA4M1 into the bootloader):
#
#   1. tools\unor4_dfu.py       over the onboard CMSIS-DAP probe: pre-load the
#                               bootloader's double-tap magic
#                               (R_SYSTEM->VBTBKR[0] = 0x07738135 at 0x4001E500,
#                               needs PRCR=0xA502 to unlock) and issue
#                               SYSRESETREQ.  The bootloader then stays in
#                               SAM-BA mode instead of jumping to the sketch.
#   2. tools\unor4_flash.py     talk SAM-BA (extended) at 230400 baud through
#                               the ESP32 bridge: S/Y commands, 2 KB blocks.
#   3. tools\unor4_verify_flash.py  read the app region back over SWD and
#                               compare it byte for byte with the .bin, and
#                               check that the bootloader region is untouched.
#   4. tools\unor4_boot_app.py  K# (NVIC_SystemReset) + read the VX-OS banner.
#
# The whole thing takes about 25 seconds.

param(
    [string]$Port = 'COM8',
    [string]$Bin  = '',
    [string]$Python = '',
    [string]$Tools  = '',
    [string]$BootRef = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$out  = Join-Path $root '_tmp'
New-Item -ItemType Directory -Force -Path $out | Out-Null
if (-not $Bin) { $Bin = Join-Path $out 'vxos_r4.ino.bin' }
if (-not (Test-Path $Bin)) { throw "no image: $Bin  (run build_arduino.ps1 first)" }
# the four helper scripts live next to this file
if (-not $Tools) { $Tools = Join-Path $root 'tools' }
# python needs pyserial (and pyocd for the SWD steps): prefer an interpreter
# that has pyocd installed next to it, then whatever `python` resolves to
if (-not $Python) {
    foreach ($p in (Get-ChildItem (Join-Path $env:LOCALAPPDATA 'Programs\Python\Python3*\python.exe') -ErrorAction SilentlyContinue | Sort-Object FullName -Descending)) {
        if (Test-Path (Join-Path $p.DirectoryName 'Scripts\pyocd.exe')) { $Python = $p.FullName; break }
    }
}
if (-not $Python) {
    $cmd = Get-Command python -ErrorAction SilentlyContinue
    if ($cmd) { $Python = $cmd.Source }
}
if (-not $Python) { throw 'python not found - pass -Python <path>' }

function Run-Py {
    param([string]$Script, [string[]]$Args2 = @())
    $o = Join-Path $out ("py_" + [IO.Path]::GetFileNameWithoutExtension($Script) + ".out")
    $e = Join-Path $out ("py_" + [IO.Path]::GetFileNameWithoutExtension($Script) + ".err")
    Remove-Item $o, $e -ErrorAction SilentlyContinue
    $p = Start-Process -FilePath $Python -ArgumentList (@((Join-Path $Tools $Script)) + $Args2) `
         -NoNewWindow -PassThru -RedirectStandardOutput $o -RedirectStandardError $e
    if (-not $p.WaitForExit(600000)) { $p.Kill(); throw "$Script timed out" }
    if (Test-Path $o) { Get-Content $o }
    if ((Test-Path $e) -and ((Get-Item $e).Length -gt 0)) {
        Write-Host "--- $Script stderr ---"
        Get-Content $e
    }
}

Write-Host '=== 1/4 enter the RA4M1 bootloader over SWD'
Run-Py 'unor4_dfu.py'

Write-Host '=== 2/4 program the image through SAM-BA (230400 baud)'
Run-Py 'unor4_flash.py' @($Bin, $Port, '230400') | Select-Object -Last 3

Write-Host '=== 3/4 verify the flash over SWD'
$verArgs = @($Bin)
if ($BootRef) { $verArgs += @('--boot-ref', $BootRef) }
$ver = Run-Py 'unor4_verify_flash.py' $verArgs
$ver
if (-not ($ver -join "`n" | Select-String -SimpleMatch 'RESULT         : OK')) {
    throw 'verification failed - image not in flash'
}

Write-Host '=== 4/4 reboot and read the console'
Run-Py 'unor4_boot_app.py' @($Port, '115200')
