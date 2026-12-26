# run_tests.ps1 - regression suite for VX-OS.
#
#   .\run_tests.ps1            run everything, print PASS/FAIL per case
#
# Two kinds of cases:
#   tests\t_*.c        compiled and run through the VM (cctest.exe -r) - the
#                      expected output lines are listed below
#   tests\s*_*.txt     whole shell sessions fed to the simulator (vxos.exe)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$tmp  = Join-Path $root '_tmp'
$fail = 0

function Run-Exe([string]$exe, [string]$argList, [string]$outFile, [string]$inFile) {
    $sp = @{ FilePath = $exe; WorkingDirectory = $tmp; NoNewWindow = $true; PassThru = $true
             RedirectStandardOutput = $outFile; RedirectStandardError = "$outFile.err" }
    if ($argList) { $sp.ArgumentList = $argList }
    if ($inFile)  { $sp.RedirectStandardInput = $inFile }
    $p = Start-Process @sp
    if (-not $p.WaitForExit(60000)) { $p.Kill() }
    if (-not (Test-Path $outFile)) { return '' }
    return (Get-Content $outFile -Raw)
}

function Check([string]$name, [string]$text, [string[]]$want) {
    $bad = @()
    # plain substring search: brackets and stars in the wanted text must not be
    # read as wildcards, and the shell is case-insensitive anyway
    foreach ($w in $want) {
        if ($text.IndexOf($w, [System.StringComparison]::OrdinalIgnoreCase) -lt 0) { $bad += $w }
    }
    if ($bad.Count -eq 0) { Write-Host ("PASS  {0}" -f $name) -ForegroundColor Green }
    else {
        Write-Host ("FAIL  {0}  (missing: {1})" -f $name, ($bad -join ' | ')) -ForegroundColor Red
        $script:fail++
    }
}

# --- C programs, run in the VM ------------------------------------------------
$programs = @(
    @{ file = 'hello.c';            wants = @('hello from the 32-bit VM', '0 1 4 9 16') },
    @{ file = '..\tests\t_ctrl.c';  wants = @('fact 6 = 720', 'fib 10 = 55',
                                              'sum of squares 0..7 = 140', 'odd sum 1..7 = 16',
                                              '1 && 0 = 0  1 || 0 = 1  !0 = 1',
                                              '3<4 1 4<3 0 3==3 1 3!=3 0 5>=5 1',
                                              'hello,pointer len=13', 'pt = 11,31',
                                              'char A+1 = 66', 't_ctrl done') },
    @{ file = '..\tests\t_fault.c';     wants = @('write to read-only page', 'killed by the MMU') },
    # deep parser nesting + call chain: this is also the case that sums up to the
    # deepest native stack use the board has to survive (see MEM's stack line)
    @{ file = '..\tests\s5_deep.c';     wants = @('nest=-39', 'chain=33', 'rec=78') },
    @{ file = '..\tests\t_readfault.c'; wants = @('read from unmapped page', 'killed by the MMU') }
)

Set-Content -Path (Join-Path $tmp 'hello.c') -Encoding ascii -NoNewline -Value @'
extern void con_write(char *s);
extern void con_writeint(int n);
extern void con_writeln();
int main() {
    int i;
    con_write("hello from the 32-bit VM\n");
    for (i = 0; i < 5; i = i + 1) { con_writeint(i * i); con_write(" "); }
    con_writeln();
    return 0;
}
'@

foreach ($t in $programs) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($t.file)
    $text = Run-Exe (Join-Path $tmp 'cctest.exe') @('-r', $t.file) (Join-Path $tmp "rs_$name.txt")
    Check "program $name" $text $t.wants
}

# --- shell sessions in the simulator -----------------------------------------
$sessions = @(
    @{ script = 's1_fs.txt';    wants = @('HELLO2   C     273', 'compiled: HELLO2.VX',
                                          'second program on the VX disk', '1 2 3 4 5 ',
                                          '[pid 2 HELLO2] finished') },
    @{ script = 's2_tasks.txt'; wants = @('[ticker pid 2]', 'tick 0', 'tick 3', '[ticker done]',
                                          '[blinker done]', 'ps', 'pins') },
    @{ script = 's3_ext.txt';   wants = @('extension installed: MATH', 'MATH  (pid 2)  exports: add3, mul, sqr, gcd',
                                          'sqr(7) = 49', 'add3(1,2,3) = 6', 'gcd(1071,462) = 21',
                                          'extension unloaded: MATH',
                                          'program calls an unknown library function') },
    # swap: two tasks want more pages than the pool has, so the VM pushes pages
    # to the filesystem blocks reserved by SWAP; both programs must still print
    # the right sums, and SWAP 0 must refuse while pages are still out
    @{ script = 's6_swap.txt';  wants = @('swap on: 3 page(s), 3072 bytes of disk',
                                          'pages out:  2',
                                          'swap: 2 of 3 pages out',
                                          'page(s) are still swapped out',
                                          'p1 sum 36', 'p2 sum 72') },
    # I2C / OLED / DHT22: the simulator answers as one SSD1306 at 0x3C and one
    # DHT22 on pin 7, so the portable drivers (checksum, scaling, text grid,
    # page writes) are exercised even with no hardware attached
    @{ script = 's7_io.txt';   wants = @('device at 0x3C  (SSD1306 OLED)',
                                          'device at 0x32  (SD2405 RTC)', '2 device(s)',
                                          'no device answered',
                                          'DHT22 pin 7: 20.0 C, 30.0 %RH',
                                          'DHT read failed (no answer from the sensor)',
                                          'SSD1306 128x64 at 0x3C, 8 rows x 21 columns ready',
                                          'row 0: VX-OS IO TEST', 'row 3: TEMP 17.5~C',
                                          'oled: scrolling line two') },
    # the same hardware from inside a VM task: a C program calls dht_temp /
    # dht_hum / oled_text as natives, so the MMU-protected sandbox can drive
    # the display and the sensor without being able to touch the pins directly
    @{ script = 's8_iodev.txt'; wants = @('compiled: IO.VX', 'temp10=200 hum10=300',
                                          '[pid 2 IO] finished') },
    # the SD2405 RTC at 0x32: the simulator keeps a live BCD calendar, so the
    # BCD decode, the clock ticking, the SET path (needs the WRTC enable bits)
    # and the rtc_now() native all get exercised
    @{ script = 's9_rtc.txt';  wants = @('device at 0x32  (SD2405 RTC)',
                                          'RTC SD2405AL at 0x32: 2026-12-25 12:00:0',
                                          'RTC set: 2026-12-27 08:30:00',
                                          '2026-12-27 08:30:02',
                                          'that is not a date the clock can hold',
                                          'usage: RTC SET YYYY-MM-DD HH:MM:SS',
                                          'compiled: RTC.VX', 'rtc: 2026-12-27 08:30:0',
                                          '[pid 2 RTC] finished') }
)
foreach ($s in $sessions) {
    $src = Join-Path $root ('tests\' + $s.script)
    Copy-Item $src (Join-Path $tmp $s.script) -Force
    Remove-Item (Join-Path $tmp 'vxstore.img') -ErrorAction SilentlyContinue
    $text = Run-Exe (Join-Path $tmp 'vxos.exe') '' (Join-Path $tmp ('rs_' + $s.script + '.txt')) $src
    Check "session $($s.script)" $text $s.wants
}

if ($fail -eq 0) { Write-Host "`nALL TESTS PASSED" -ForegroundColor Green }
else             { Write-Host "`n$fail TEST(S) FAILED" -ForegroundColor Red; exit 1 }
