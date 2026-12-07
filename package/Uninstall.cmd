@echo off
rem Removes XPTemporal's Vulkan/OpenXR layer registration (asks for admin rights).
rem Afterwards delete this XPTemporal folder to remove the plugin itself.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -Uninstall
