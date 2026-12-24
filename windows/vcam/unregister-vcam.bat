@echo off
echo Unregistering ScreenShare Virtual Camera (requires Administrator)...
regsvr32 /u "%~dp0ScreenShareVCam.dll"
pause
