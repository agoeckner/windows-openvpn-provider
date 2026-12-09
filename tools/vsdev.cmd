@echo off
rem Runs a command inside a VS 2022 x64 developer environment.
rem VS 2026 on the dev machine ships an MSVC without x64 libraries, so pin VS 2022 (17.x).
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSINSTALL="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -version [17.0^,18.0^) -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
  echo VS 2022 with the C++ x64 tools was not found. 1>&2
  exit /b 1
)
set "VSCMD_SKIP_SENDTELEMETRY=1"
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not defined VCPKG_ROOT set "VCPKG_ROOT=%VSINSTALL%\VC\vcpkg"
rem "call" re-expands %%VARS%% in the arguments, e.g. %%VCPKG_ROOT%%.
call %*
