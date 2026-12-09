@echo off
rem Runs a command inside a VS 2026 (18.x) developer environment: x64 by default, or an
rem x64-hosted ARM64 cross environment when OVPN_ARCH=arm64 (needs "MSVC ARM64 build tools").
rem The vcpkg triplets pin the same toolset (v145) so ports and project share one STL.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSINSTALL="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -version [18.0^,19.0^) -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
  echo VS 2026 with the C++ x64 tools was not found. 1>&2
  exit /b 1
)
set "VSCMD_SKIP_SENDTELEMETRY=1"
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
set "VCVARS=vcvars64.bat"
if /i "%OVPN_ARCH%"=="arm64" set "VCVARS=vcvarsamd64_arm64.bat"
call "%VSINSTALL%\VC\Auxiliary\Build\%VCVARS%" >nul || (
  echo %VCVARS% failed: are the C++ build tools for %OVPN_ARCH% installed? 1>&2
  exit /b 1
)
rem vcvarsamd64_arm64 "succeeds" without the ARM64 tools and leaves the x64 compiler on PATH.
if /i "%OVPN_ARCH%"=="arm64" if not exist "%VCToolsInstallDir%bin\Hostx64\arm64\cl.exe" (
  echo The MSVC ARM64 build tools are not installed ^(Visual Studio Installer: "MSVC ARM64 build tools"^). 1>&2
  exit /b 1
)
if not defined VCPKG_ROOT set "VCPKG_ROOT=%VSINSTALL%\VC\vcpkg"
rem "call" re-expands %%VARS%% in the arguments, e.g. %%VCPKG_ROOT%%.
call %*
