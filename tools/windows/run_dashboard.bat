@echo off
cd /d "%~dp0"
py charger_dashboard.py
if errorlevel 1 pause
