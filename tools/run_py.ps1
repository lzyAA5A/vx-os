# run_py.ps1 - run a python script with output captured to files.
# The sandbox forbids piped stdio between programs, so use Start-Process with
# redirect files and then print them.
#
#   .\run_py.ps1 -Script tools\vxcli.py -Arguments @('--sim','dir')
param(
    [Parameter(Mandatory=$true)][string]$Script,
    [string[]]$Arguments = @(),
    [string]$Python = 'C:\Users\asus\AppData\Local\Programs\Python\Python310\python.exe',
    [int]$TimeoutSec = 120,
    [switch]$PassThru  # also print the raw exit marker
)
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$o = Join-Path $root '_tmp\py_out.txt'
$e = Join-Path $root '_tmp\py_err.txt'
New-Item -ItemType Directory -Force -Path (Join-Path $root '_tmp') | Out-Null
Remove-Item $o, $e -ErrorAction SilentlyContinue
$full = if (Test-Path $Script) { (Resolve-Path $Script).Path } else { Join-Path $root $Script }
$p = Start-Process -FilePath $Python -ArgumentList (@($full) + $Arguments) -NoNewWindow -PassThru `
        -RedirectStandardOutput $o -RedirectStandardError $e
if (-not $p.WaitForExit($TimeoutSec * 1000)) { $p.Kill(); Write-Host '[timeout]' }
Write-Host '--- stdout'
if (Test-Path $o) { Get-Content $o }
Write-Host '--- stderr'
if (Test-Path $e) { Get-Content $e }
