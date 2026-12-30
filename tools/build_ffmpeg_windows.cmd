@echo off
rem Runs tools/build_ffmpeg.sh with Visual C++ and MSYS2:  build_ffmpeg_windows.cmd <folder>
setlocal
if not defined MSYS2_ROOT set "MSYS2_ROOT=C:\msys64"
if not exist "%MSYS2_ROOT%\usr\bin\make.exe" goto :tools
if not exist "%MSYS2_ROOT%\usr\bin\nasm.exe" if not defined NASM_DIR goto :tools
set "VS="
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo build_ffmpeg_windows.cmd: Visual C++ not found 1>&2& exit /b 1
rem A short PATH of its own: the caller's may hold other tools of the same names.
set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\WindowsPowerShell\v1.0"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%MSYS2_ROOT%\usr\bin;%NASM_DIR%;%PATH%"
set MSYSTEM=MSYS
set MAKEFLAGS=
bash "%~dp0build_ffmpeg.sh" "%~1"
exit /b %ERRORLEVEL%
:tools
echo Building FFmpeg needs MSYS2 (https://www.msys2.org) with make and nasm: pacman -S --needed make nasm diffutils. 1>&2
echo If it isn't in C:\msys64, set MSYS2_ROOT. 1>&2
exit /b 1
