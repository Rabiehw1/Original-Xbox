@echo off
setlocal
cd /d "%~dp0" || exit /b 1
set "COPPERMINE_XGD1_DVD=1"
start "" "%~dp0coppermine.exe"
