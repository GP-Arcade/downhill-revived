@echo off
rem Builds the PS Vita's game core (core.suprx) from your own Downhill Domination (USA) disc image.
rem Drag the .iso onto this file, or run it and type the path. See port/vita/build_core_from_disc.py.
setlocal
cd /d "%~dp0..\.."
set "DISC=%~1"
if "%DISC%"=="" set /p "DISC=Path to your Downhill Domination (USA) .iso: "
set "DISC=%DISC:"=%"
python port\vita\build_core_from_disc.py --iso "%DISC%" %2 %3 %4 %5
echo.
pause
