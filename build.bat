@echo off
setlocal

set "CC=%~1"
if "%CC%"=="" set "CC=gcc"

echo Building chuni_perf_x86.dll with %CC% ...
"%CC%" -shared -O2 -Wall -Wextra -s ^
  -o "%~dp0chuni_perf_x86.dll" ^
  "%~dp0chuni_perf_x86.c" ^
  -ld3d9 -luser32 -lgdi32 -lkernel32 -lwinmm ^
  -Wl,--kill-at

if errorlevel 1 (
  echo [ERROR] Build failed!
  exit /b 1
)

echo [OK] Built chuni_perf_x86.dll successfully.
