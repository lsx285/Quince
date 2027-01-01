@echo off
setlocal
set VW="%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`%VW% -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist "%~dp0build" mkdir "%~dp0build"
"%VS%\VC\Tools\Llvm\x64\bin\clang.exe" -std=c23 -O3 -march=x86-64-v3 -maes -mpclmul -mrdrnd -D_CRT_SECURE_NO_WARNINGS -flto -fuse-ld=lld -Wall -Wextra ^
 -Wno-missing-field-initializers -Wno-microsoft -Wno-sign-compare -municode -Wl,/HIGHENTROPYVA:NO "%~dp0src\*.c" -o "%~dp0build\quince.exe" %*
