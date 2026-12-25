@echo off
setlocal enabledelayedexpansion
rem VX-OS terminal / file transfer launcher.
rem
rem This machine has several Python installs and only one of them has pyserial
rem installed, which is what the serial mode needs.  Double-clicking vxterm.py
rem runs whatever Python Windows associates with .py - often the one WITHOUT
rem pyserial - and you get "No module named 'serial'".  So this script finds an
rem interpreter that can import serial and starts the window with it.
rem
rem   vxterm.cmd                open the window, pick sim / serial there
rem   vxterm.cmd --port COM8    connect to the board right away
rem   vxterm.cmd --sim          connect to the PC simulator (no pyserial needed)
rem
rem ASCII only on purpose: cmd.exe parses batch files in the OEM code page, so
rem non-ASCII comments or echo text break the parser on a GBK/936 console.

set "PYEXE="
for /d %%D in ("%LOCALAPPDATA%\Programs\Python\Python3*") do (
    if not defined PYEXE if exist "%%~D\python.exe" (
        "%%~D\python.exe" -c "import serial" >nul 2>&1 && set "PYEXE=%%~D\python.exe"
    )
)
if not defined PYEXE (
    python -c "import serial" >nul 2>&1 && set "PYEXE=python"
)
if not defined PYEXE (
    echo.
    echo No Python with pyserial found.  Install it once with:
    echo     python -m pip install pyserial
    echo Or use the simulator, which does not need pyserial:
    echo     vxterm.cmd --sim
    echo.
    pause
    exit /b 1
)
echo Using %PYEXE%
"%PYEXE%" "%~dp0tools\vxterm.py" %*
if errorlevel 1 pause
endlocal
