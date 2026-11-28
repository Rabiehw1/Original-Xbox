@echo off
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-NXDK-Test.ps1" -Disc
if errorlevel 1 pause
