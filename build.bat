@echo off
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :notools
rem vcvars64.bat looks for vswhere on the PATH
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto :notools
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

if not exist build mkdir build
rc /nologo /i src /fo build\app.res src\app.rc || exit /b 1
cl /nologo /MP /std:c++20 /O2 /W4 /WX /EHsc /MT /utf-8 /permissive- ^
   /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0A00 ^
   /Fobuild\ /Febuild\SSMW.exe src\main.cpp src\metrics.cpp src\renderer.cpp src\updater.cpp build\app.res ^
   /link /SUBSYSTEM:WINDOWS /MANIFEST:NO ^
   user32.lib gdi32.lib shell32.lib advapi32.lib comctl32.lib d2d1.lib dwrite.lib pdh.lib iphlpapi.lib powrprof.lib winhttp.lib bcrypt.lib windowsapp.lib || exit /b 1
echo Built build\SSMW.exe
exit /b 0

:notools
echo Visual Studio Build Tools with the C++ workload were not found.
exit /b 1
