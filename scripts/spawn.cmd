@echo off
rem Scheduled task action. The task principal is SYSTEM, so unlock.exe spawn
rem starts life as LocalSystem in session 0 and jumps itself into the console
rem session on winsta0\Winlogon.
"%~dp0unlock.exe" spawn
