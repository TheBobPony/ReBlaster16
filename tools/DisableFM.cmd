@echo off
rem DisableFM.cmd - stop the sb16vx driver from using the FM (OPL3) chip.
rem
rem Works around 86Box's AWE64 Value / Gold emulation, whose FM engine
rem crashes 86Box (0xC0000374) once the chip has been set up. Wave playback,
rem recording and the mixer are unaffected. Run EnableFM.cmd to undo.
rem Run as administrator, then restart Windows.

setlocal
set CLASS=HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e96c-e325-11ce-bfc1-08002be10318}

net session >nul 2>&1
if errorlevel 1 (
    echo This needs administrator rights.
    echo Right-click the file and choose "Run as administrator".
    pause
    exit /b 1
)

set FOUND=0
for /f "delims=" %%K in ('reg query "%CLASS%" 2^>nul ^| findstr /b /i "HKEY_"') do (
    reg query "%%K" /v Driver 2>nul | findstr /i /c:"sb16vx.sys" >nul
    if not errorlevel 1 (
        reg add "%%K" /v DisableFm /t REG_DWORD /d 1 /f >nul
        if errorlevel 1 (
            echo Failed to update %%K
        ) else (
            echo FM disabled for %%K
            set FOUND=1
        )
    )
)

if "%FOUND%"=="0" (
    echo No Sound Blaster 16 device using sb16vx.sys was found.
    echo Install the driver first, then run this again.
    pause
    exit /b 1
)

echo.
echo Done. Restart Windows for the change to take effect.
pause
exit /b 0
