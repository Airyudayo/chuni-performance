@echo off
setlocal

set "TARGET=%~1"
if "%TARGET%"=="" set "TARGET=D:\CHUNITHM Mate\bin"

if not exist "%TARGET%\chusanApp.exe" (
  echo [ERROR] chusanApp.exe not found in: %TARGET%
  echo Usage: install.bat "path\to\bin"
  pause
  exit /b 1
)

if not exist "%~dp0chuni_perf_x86.dll" (
  echo [ERROR] chuni_perf_x86.dll not found. Please run build.bat first.
  pause
  exit /b 1
)

echo [1/3] Copying chuni_perf_x86.dll and chuni_perf.ini to "%TARGET%" ...
copy /y "%~dp0chuni_perf_x86.dll" "%TARGET%\chuni_perf_x86.dll" > nul
if not exist "%TARGET%\chuni_perf.ini" (
  copy /y "%~dp0chuni_perf.ini" "%TARGET%\chuni_perf.ini" > nul
) else (
  echo       (Keeping existing chuni_perf.ini)
)

echo [2/3] Backing up and updating launch.bat ...
if exist "%TARGET%\launch.bat" (
  if not exist "%TARGET%\launch.bat.bak" (
    copy /y "%TARGET%\launch.bat" "%TARGET%\launch.bat.bak" > nul
  )
  powershell -NoProfile -Command ^
    "$p = Join-Path '%TARGET%' 'launch.bat'; " ^
    "$c = Get-Content -LiteralPath $p -Raw; " ^
    "if ($c -match 'chuni_perf_x86\.dll') { Write-Host '      launch.bat already includes chuni_perf_x86.dll' } " ^
    "elseif ($c -match '(-k\s+chusanhook_x86\.dll)(\s+chusanApp\.exe)') { " ^
    "  $n = $c -replace '(-k\s+chusanhook_x86\.dll)(\s+chusanApp\.exe)', '$1 -k chuni_perf_x86.dll$2'; " ^
    "  [System.IO.File]::WriteAllText($p, $n); " ^
    "  Write-Host '      Updated launch.bat successfully!' " ^
    "} else { Write-Host '      [WARN] Could not auto-update launch.bat. Please add: -k chuni_perf_x86.dll' }"
)

echo [3/3] Done!
echo You can now run "%TARGET%\launch.bat" (as Administrator) to launch the game.
echo To uninstall: delete chuni_perf_x86.dll and restore launch.bat.bak.
pause
