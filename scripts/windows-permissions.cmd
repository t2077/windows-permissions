@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0windows-permissions.ps1" %*
