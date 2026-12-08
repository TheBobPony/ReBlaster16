@echo off
rem ---------------------------------------------------------------------------
rem Builds sb16vx.sys with the Windows Driver Kit 7.1.0 (7600.16385.1): x86 for
rem Windows Vista and later, x64 for Windows XP x64 Edition, Server 2003 x64 and
rem later. Makes a driver package per architecture in .\out\x86 and .\out\x64
rem (sys + inf + cat).
rem
rem   build.cmd [path-to-WinDDK\7600.16385.1]
rem ---------------------------------------------------------------------------
setlocal

set ROOT=%~dp0
if "%ROOT:~-1%"=="\" set ROOT=%ROOT:~0,-1%

set WDK=%~1
if "%WDK%"=="" set WDK=%WDKROOT%
if "%WDK%"=="" set WDK=C:\WinDDK\7600.16385.1
if not exist "%WDK%\bin\setenv.bat" (
    echo WDK 7.1 not found at "%WDK%". Pass its path as the first argument.
    exit /b 1
)

rem x86 targets Vista (WLH). x64 targets Server 2003 (WNET, NT 5.2), so the one
rem binary runs on Windows XP x64 Edition, Server 2003 x64 and Vista and later.
call :build x86 i386  objfre_wlh_x86    WLH  || exit /b 1
call :build x64 amd64 objfre_wnet_amd64 WNET || exit /b 1

echo.
echo Creating catalog files...
"%WDK%\bin\selfsign\Inf2Cat.exe" /driver:"%ROOT%\out\x86" /os:Vista_X86 || exit /b 1
"%WDK%\bin\selfsign\Inf2Cat.exe" /driver:"%ROOT%\out\x64" /os:XP_X64,Server2003_X64,Vista_X64,Server2008_X64,7_X64,Server2008R2_X64 || exit /b 1

echo.
echo Done. Packages are in %ROOT%\out\x86 and %ROOT%\out\x64
exit /b 0

:build
rem %1 = setenv arch, %2 = obj subdir, %3 = obj root, %4 = target OS (WLH / WNET)
echo.
echo ===== Building %1 (%4 target) =====
setlocal
rem setenv.bat does not accept a quoted path (the WDK path must not contain spaces)
call %WDK%\bin\setenv.bat %WDK% fre %1 %4 no_oacr >nul
cd /d "%ROOT%\src"
build -cZg
if errorlevel 1 (
    echo Build failed for %1
    endlocal & exit /b 1
)
if not exist "%ROOT%\src\%3\%2\sb16vx.sys" (
    echo Build output missing for %1
    endlocal & exit /b 1
)
if not exist "%ROOT%\out\%1" mkdir "%ROOT%\out\%1"
copy /y "%ROOT%\src\%3\%2\sb16vx.sys" "%ROOT%\out\%1\" >nul
copy /y "%ROOT%\src\%3\%2\sb16vx.pdb" "%ROOT%\out\%1\" >nul
copy /y "%ROOT%\src\sb16vx.inf"       "%ROOT%\out\%1\" >nul
endlocal
exit /b 0
