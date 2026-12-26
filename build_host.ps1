# build_host.ps1 - build the VX-OS PC simulator (the same kernel the board runs).
#
#   .\build_host.ps1              -> _tmp\vxos.exe    (interactive shell)
#   .\build_host.ps1 -Tools       -> _tmp\cctest.exe  (compiler bench: -r run, -d disassemble)
#
# Needs a C compiler: gcc (MinGW), clang or cl.  The kernel is plain C99 with
# no dependencies beyond a libc for the simulator's console/file/GUI glue.

param([switch]$Tools, [string]$CC = '')

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$out  = Join-Path $root '_tmp'
New-Item -ItemType Directory -Force -Path $out | Out-Null

if (-not $CC) {
    foreach ($c in @('C:\msys64\mingw64\bin\gcc.exe', 'gcc', 'clang')) {
        $cmd = if (Test-Path $c) { $c } else { (Get-Command $c -ErrorAction SilentlyContinue).Source }
        if ($cmd) { $CC = $cmd; break }
    }
}
if (-not $CC) { throw 'no C compiler found - pass -CC <path>' }

$sources = @('vm.c','swap.c','fs.c','sched.c','syslib.c','cc.c','ext.c','kernel.c','shell.c','xfer.c','oled.c','dht.c','rtc.c') |
           ForEach-Object { Join-Path $root "src\$_" }
$portFiles = if ($Tools) { @((Join-Path $root 'tools\port_stub.c'), (Join-Path $root 'tools\cctest.c')) }
             else        { @((Join-Path $root 'port\host_main.c')) }
$exe = Join-Path $out $(if ($Tools) { 'cctest.exe' } else { 'vxos.exe' })

$gccArgs = @('-std=c99', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter',
             '-DVX_PORT_NAME_BARE=sim', ('-I' + (Join-Path $root 'include')), '-o', $exe) +
           $sources + $portFiles

$log = Join-Path $out 'host_build.e'
Remove-Item $exe -ErrorAction SilentlyContinue
$p = Start-Process -FilePath $CC -ArgumentList $gccArgs -NoNewWindow -PassThru `
       -RedirectStandardOutput (Join-Path $out 'host_build.txt') -RedirectStandardError $log
$p.WaitForExit() | Out-Null
if ((Get-Item $log).Length -gt 0) { Get-Content $log }
if (-not (Test-Path $exe)) { throw 'build failed - see the compiler output above' }
Write-Host "built $exe"
