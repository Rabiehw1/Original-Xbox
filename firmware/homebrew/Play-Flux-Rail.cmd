@echo off
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0Play-Flux-Rail.ps1"
if errorlevel 1 pause
