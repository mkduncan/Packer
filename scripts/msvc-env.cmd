@echo off
rem Runs the given command inside an MSVC x64 developer environment.
rem Usage: scripts\msvc-env.cmd <command> [args...]
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo error: vswhere.exe not found; install Visual Studio 2022 17.10+ or 2026 with the C++ workload 1>&2
  exit /b 2
)
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
  echo error: no Visual Studio installation with the MSVC x64 toolset was found 1>&2
  exit /b 2
)
if defined PACKER_MSVC_ENV_DONE goto run
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if errorlevel 1 exit /b 2
where clang-cl.exe >nul 2>nul
if errorlevel 1 (
  if exist "%VSINSTALL%\VC\Tools\Llvm\x64\bin\clang-cl.exe" (
    set "PATH=%VSINSTALL%\VC\Tools\Llvm\x64\bin;%PATH%"
  ) else if exist "%ProgramFiles%\LLVM\bin\clang-cl.exe" (
    set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
  )
)
set PACKER_MSVC_ENV_DONE=1
:run
%*
exit /b %ERRORLEVEL%
