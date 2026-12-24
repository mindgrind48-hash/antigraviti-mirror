@echo off
echo Registering ScreenShare Virtual Camera (requires Administrator)...
regsvr32 "%~dp0ScreenShareVCam.dll"
pause
