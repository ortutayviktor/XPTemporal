XPTemporal - TAA and NVIDIA DLSS for X-Plane 12 (Windows)
=========================================================

Full guide: https://github.com/ortutayviktor/XPTemporal

INSTALL
1. Copy this XPTemporal folder into  X-Plane 12\Resources\plugins\
   (so that  X-Plane 12\Resources\plugins\XPTemporal\win_x64\XPTemporal.xpl  exists).
2. Double-click Install.cmd in that folder and click Yes when Windows asks for admin rights.
   It registers XPTemporal's Vulkan/OpenXR layer (layer\XPTLayer.dll) for X-Plane.
3. Start X-Plane (Steam is fine). In X-Plane, turn FXAA/MSAA off and leave the desktop
   Rendering Resolution at 100%.
4. Plugins > XPTemporal > Settings...

Run Install.cmd again if you move the X-Plane folder.

UNINSTALL
1. Run Uninstall.cmd (removes the registry entries).
2. Delete this XPTemporal folder.

LOGS
  logs\log.txt, logs\layer_log.txt, logs\ngx_log.txt and XPTemporal.log in this folder.

This project was vibe-coded (written with an AI coding assistant). Use at your own risk.
MIT license (LICENSE.txt). NVIDIA DLSS is under NVIDIA's own license (dlss\NVIDIA_DLSS_LICENSE.txt).
Uses NVIDIA DLSS. NVIDIA, RTX and DLSS are trademarks of NVIDIA Corporation.
