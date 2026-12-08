@echo off
rem ---------------------------------------------------------------------------
rem Test-signs the catalogs and drivers in .\out\x86 and .\out\x64 with a
rem self-signed certificate (created on first run in the current user's
rem "PrivateCertStore"). 64-bit Windows only loads test-signed drivers with
rem test signing enabled:   bcdedit /set testsigning on   (then reboot)
rem
rem   test-sign.cmd [path-to-WinDDK\7600.16385.1]
rem ---------------------------------------------------------------------------
setlocal
set ROOT=%~dp0
set WDK=%~1
if "%WDK%"=="" set WDK=%WDKROOT%
if "%WDK%"=="" set WDK=C:\WinDDK\7600.16385.1
set TOOLS=%WDK%\bin\x86
set CERTNAME=SB16VX Test Signing

"%TOOLS%\CertMgr.exe" -s PrivateCertStore 2>nul | find /i "%CERTNAME%" >nul
if errorlevel 1 (
    echo Creating test certificate "%CERTNAME%"...
    "%TOOLS%\MakeCert.exe" -r -pe -ss PrivateCertStore -n "CN=%CERTNAME%" "%ROOT%sb16vx-test.cer" || exit /b 1
)

for %%A in (x86 x64) do (
    "%TOOLS%\SignTool.exe" sign /s PrivateCertStore /n "%CERTNAME%" "%ROOT%out\%%A\sb16vx.sys" || exit /b 1
    "%TOOLS%\SignTool.exe" sign /s PrivateCertStore /n "%CERTNAME%" "%ROOT%out\%%A\sb16vx.cat" || exit /b 1
)

echo.
echo Signed. On the target PC, import sb16vx-test.cer into "Trusted Root
echo Certification Authorities" and "Trusted Publishers" (Local Computer).
