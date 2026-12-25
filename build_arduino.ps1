# build_arduino.ps1 - build (and optionally flash) VX-OS for the Arduino UNO R4 WiFi.
#
#   .\build_arduino.ps1                 build only
#   .\build_arduino.ps1 -Upload         build, then flash over the USB serial port
#   .\build_arduino.ps1 -Upload -Port COM8
#
# Requires arduino-cli and the "arduino:renesas_uno" core:
#   arduino-cli core install arduino:renesas_uno
#
# The kernel itself is portable C: the very same src/*.c and include/*.h files
# build in the PC simulator (see build_host.ps1).  This script only copies them
# into the sketch folder next to the Arduino port (vxos_r4.ino + vxport.cpp).

param(
    [switch]$Upload,
    [string]$Port = 'COM8',
    [int]$PhysPages = 6,
    [int]$StackPages = 1,
    [string]$Define = '',
    [string]$Cli = '',
    [string]$DataDir = ''
)

$ErrorActionPreference = 'Stop'
$root  = Split-Path -Parent $MyInvocation.MyCommand.Path
$sketch = Join-Path $root 'arduino\vxos_r4'
$fqbn   = 'arduino:renesas_uno:unor4wifi'

# The toolchain lives inside the repo's _tmp by default (keeps everything in
# one folder and works under a restricted sandbox); pass -DataDir / -Cli to use
# an installation you already have.
if (-not $DataDir) { $DataDir = Join-Path $root '_tmp\arduino15' }

# --- locate arduino-cli -------------------------------------------------------
if (-not $Cli) {
    foreach ($c in @((Join-Path $root '_tmp\arduino-cli\arduino-cli.exe'),
                     (Get-Command arduino-cli -ErrorAction SilentlyContinue).Source)) {
        if ($c -and (Test-Path $c)) { $Cli = $c; break }
    }
}
if (-not $Cli -or -not (Test-Path $Cli)) { throw 'arduino-cli not found - pass -Cli <path>' }

# keep the toolchain inside the workspace (works under a restricted sandbox)
$env:ARDUINO_DIRECTORIES_DATA      = $DataDir
$env:ARDUINO_DIRECTORIES_DOWNLOADS = Join-Path $DataDir 'staging'
$env:ARDUINO_DIRECTORIES_USER      = Join-Path $DataDir 'user'
# arduino-cli puts its build cache under %LOCALAPPDATA% - keep that in the
# workspace too, so the build also works when AppData is not writable
$env:LOCALAPPDATA = Join-Path $DataDir 'localappdata'
New-Item -ItemType Directory -Force -Path $env:LOCALAPPDATA | Out-Null
$env:NO_COLOR = '1'

# --- sync the portable kernel + the Arduino port into the sketch --------------
New-Item -ItemType Directory -Force -Path $sketch | Out-Null
foreach ($f in Get-ChildItem (Join-Path $root 'include\*.h')) { Copy-Item $f.FullName $sketch -Force }
foreach ($f in Get-ChildItem (Join-Path $root 'src\*.c'))     { Copy-Item $f.FullName $sketch -Force }
foreach ($f in Get-ChildItem (Join-Path $root 'port\arduino\*')) { Copy-Item $f.FullName $sketch -Force }
Write-Host "synced $((Get-ChildItem $sketch -Filter *.c).Count) kernel sources, $((Get-ChildItem $sketch -Filter *.h).Count) headers, $((Get-ChildItem $sketch -Filter *.ino).Count) sketch + $((Get-ChildItem $sketch -Filter *.cpp).Count) port file"

# --- compile ------------------------------------------------------------------
$out = Join-Path $root '_tmp'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$log = Join-Path $out 'arduino_build.txt'
$err = Join-Path $out 'arduino_build.e'
$hex = Join-Path $out 'vxos_r4.ino.hex'
Remove-Item $hex -ErrorAction SilentlyContinue      # so a stale artifact cannot pass

# build.extra_flags is used by both the .c and the .cpp recipes of this platform.
# The value contains spaces, so it is passed as one pre-quoted "--flag=value".
$flags = "-DVX_PHYS_PAGES=$PhysPages -DVX_STACK_PAGES=$StackPages -DVX_PORT_NAME_BARE=unor4wifi $Define"

# The stock link recipe uses the FSP linker script, which reserves an 8 KB heap
# placeholder that VX-OS never uses (it calls no malloc).  port\arduino\vx_fsp.ld
# is that script with the placeholder discarded, giving the 8 KB back to the
# kernel's page pool and the stack.  The recipe is overridden to point at it.
$recipe = '"{compiler.path}{compiler.c.elf.cmd}" {compiler.c.elf.flags} {compiler.c.elf.extra_flags} {build.extra_flags} ' +
          '-o "{build.path}/{build.project_name}.elf" "-L{build.path}" "-L{build.variant.path}" ' +
          '"-T{build.source.path}/vx_fsp.ld" {object_files} -Wl,--whole-archive -Wl,--start-group {compiler.fsp} ' +
          '"{build.path}/{archive_file}" -Wl,--no-whole-archive {compiler.fsp.extra_ldflags} {compiler.libraries.ldflags} ' +
          '-Wl,--end-group "-Wl,-Map,{build.path}/{build.project_name}.map"'

$args = @(
    'compile', '--fqbn', $fqbn,
    "--build-property=`"build.extra_flags=$flags`"",
    "--build-property=`"recipe.c.combine.pattern=$recipe`"",
    '--output-dir', $out,
    $sketch
)
$p = Start-Process -FilePath $Cli -ArgumentList $args -NoNewWindow -PassThru `
     -RedirectStandardOutput $log -RedirectStandardError $err
$null = $p.Handle     # keep the handle so ExitCode is readable later
$p.WaitForExit() | Out-Null
Get-Content $log | Select-Object -Last 14
if ((Get-Item $err).Length -gt 0) { Write-Host '--- stderr ---'; Get-Content $err | Select-Object -Last 25 }
if (-not (Test-Path $hex)) { throw 'compile failed - see the compiler output above' }
Write-Host "built: $hex"

# --- upload -------------------------------------------------------------------
# NOTE: `arduino-cli upload` does not work on this board (its 1200-bps touch
# never gets the RA4M1 into the bootloader).  flash_arduino.ps1 does it over
# SWD + SAM-BA instead; see the header of that script.
if ($Upload) {
    & (Join-Path $root 'flash_arduino.ps1') -Port $Port -Bin (Join-Path $out 'vxos_r4.ino.bin')
}
