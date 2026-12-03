@echo off
setlocal EnableExtensions
rem ============================================================================
rem  projectwolf - Build fuer Windows
rem  Voraussetzung: Visual Studio Build Tools 2026 mit
rem    - "Desktopentwicklung mit C++"
rem    - "C++-Clang-Compiler fuer Windows"
rem    - "C++-CMake-Tools fuer Windows"
rem  Aufruf:  build.bat                    (Standardpfad im Downloads-Ordner)
rem           build.bat "C:\Pfad\Tungsten.xex"
rem ============================================================================

set "XEX=%~1"
if "%XEX%"=="" set "XEX=%USERPROFILE%\Downloads\Wolfenstein - The New Order (Feb 23, 2013)\Wolfenstein - The New Order (Feb 23, 2013)\Tungsten.xex"
if not exist "%XEX%" (
    echo Tungsten.xex wurde nicht gefunden:
    echo   %XEX%
    echo Aufruf: build.bat "C:\Pfad\zu\Tungsten.xex"
    pause
    exit /b 1
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo Visual Studio Build Tools wurden nicht gefunden.
    pause
    exit /b 1
)
set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if "%VSINSTALL%"=="" (
    echo Die C++-Werkzeuge der Build Tools fehlen ^("Desktopentwicklung mit C++"^).
    pause
    exit /b 1
)
echo Visual Studio: %VSINSTALL%
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
set "PATH=%VSINSTALL%\VC\Tools\Llvm\x64\bin;%PATH%"

where clang-cl >nul 2>nul || (
    echo clang-cl fehlt: im Visual Studio Installer "C++-Clang-Compiler fuer Windows" installieren.
    pause
    exit /b 1
)
where cmake >nul 2>nul || (
    echo cmake fehlt: im Visual Studio Installer "C++-CMake-Tools fuer Windows" installieren.
    pause
    exit /b 1
)
where ninja >nul 2>nul || (
    echo ninja fehlt: im Visual Studio Installer "C++-CMake-Tools fuer Windows" installieren.
    pause
    exit /b 1
)

cd /d "%~dp0"
echo.
echo [1/2] Konfigurieren und Tungsten.xex nach C++ uebersetzen ...
set "CLANGCL=%VSINSTALL%\VC\Tools\Llvm\x64\bin\clang-cl.exe"
if not exist "%CLANGCL%" set "CLANGCL=clang-cl"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="%CLANGCL%" -DCMAKE_CXX_COMPILER="%CLANGCL%" -DWOLF_XEX_PATH="%XEX%"
if errorlevel 1 (
    echo Konfigurieren fehlgeschlagen.
    pause
    exit /b 1
)

echo.
echo [2/2] Kompilieren (das dauert beim ersten Mal 10-30 Minuten) ...
cmake --build build --target projectwolf
if errorlevel 1 (
    echo Kompilieren fehlgeschlagen.
    pause
    exit /b 1
)

echo.
echo Fertig: %~dp0build\projectwolf.exe
echo Beim ersten Start fragt das Programm nach dem Ordner mit Tungsten.xex.
pause
