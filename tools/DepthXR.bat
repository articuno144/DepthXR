@echo off
cd /d "%~dp0.."
python "%~dp0depthxr_manager.py" gui
if errorlevel 1 pause
