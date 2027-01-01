@echo off
setlocal
set VW="%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`%VW% -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
"%VS%\VC\Tools\Llvm\x64\bin\clang.exe" -std=c23 -O2 -g -march=arrowlake-s -fms-extensions -fasync-exceptions -fuse-ld=lld ^
 "%~dp0jit.c" "%~dp0..\src\jit.c" "%~dp0..\src\interp.c" "%~dp0..\src\simd.c" "%~dp0..\src\host.c" -o "%~dp0..\build\jit.exe" && "%~dp0..\build\jit.exe" %*
