@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0windows\play.ps1" %*
if errorlevel 1 pause
