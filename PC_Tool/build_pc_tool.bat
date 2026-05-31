@echo off
setlocal
cd /d "%~dp0"
gcc OCS_Serial_Oscilloscope.c -O2 -Wall -Wextra -mwindows -lgdi32 -o OCS_Serial_Oscilloscope.exe
if errorlevel 1 (
  echo Build failed.
  exit /b 1
)
echo Built OCS_Serial_Oscilloscope.exe
