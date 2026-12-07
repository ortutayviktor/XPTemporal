# XPTemporal

Temporal anti-aliasing and NVIDIA DLSS for X-Plane 12 on Windows, on the desktop and in VR.

X-Plane 12's built-in options are FXAA and MSAA, and neither does much about the shimmering
fences, power lines, building edges and instrument needles. XPTemporal adds two methods:

- **DLSS / DLAA**, NVIDIA's AI anti-aliasing and upscaling. Needs an NVIDIA RTX card.
- **TAA**, XPTemporal's own temporal anti-aliasing. It doesn't depend on NVIDIA.

Both run on the 3D image *before* X-Plane draws its menus and 2D windows, so text, popups and
the settings screens stay sharp and don't smear.

![Native, FXAA, MSAA 2x, XPTemporal TAA and DLAA on the same frame](docs/images/compare.png)

*Zoomed crop, LOWS runway 15, Piper PA-18. From top to bottom: no AA, X-Plane FXAA, X-Plane MSAA 2x,
XPTemporal TAA, DLAA.*

> **A note on how this was made.** I'm not a programmer. This project was vibe-coded: I described
> what I wanted, tested it in the sim, and an AI coding assistant (Claude) wrote the code. It works
> well on my machine, and I've tried to be honest below about what is and isn't tested. Read the
> code before trusting it with anything important, and expect rough edges.

## What you get

- **DLAA**: DLSS at full resolution, as pure anti-aliasing.
- **DLSS upscaling**: Quality 67%, Balanced 59% or Performance 50% render resolution, scaled back up
  by DLSS. You can switch it live from the settings window.
- **TAA**: works without DLSS, with sharpness, stability and anti-ghosting sliders.
- **VR**: DLSS per eye in the headset, through OpenXR. Tested with SteamVR only.
- **Moving cockpit parts and propellers**: XPTemporal reads the aircraft's 3D objects, so yokes,
  levers, needles and prop discs get their own motion and don't ghost.

It doesn't add frame generation or AMD FSR.

## Requirements

- Windows 10 or 11, 64-bit.
- X-Plane 12.4 or newer. Tested on 12.4.4 (Steam).
- For DLSS: an NVIDIA RTX graphics card (any RTX 20, 30, 40 or 50) and a recent driver.
  Without one, XPTemporal falls back to TAA.
- For VR: a PC VR headset with SteamVR as the OpenXR runtime.

## Install

1. Download `XPTemporal-x.y.z.zip` from the [Releases](../../releases) page.
2. Unzip it and copy the `XPTemporal` folder into `X-Plane 12\Resources\plugins\`.
   You should end up with `X-Plane 12\Resources\plugins\XPTemporal\win_x64\XPTemporal.xpl`.
3. Double-click `Install.cmd` inside that folder, and click **Yes** when Windows asks for admin
   rights.
4. Start X-Plane as usual. Starting it from Steam is fine.

**Why it needs admin rights.** Most of XPTemporal is a Vulkan layer
(`layer\XPTLayer.dll`), not just a plugin, because an X-Plane plugin can't get at the frame
X-Plane renders. Windows only loads such a layer if it is registered in the registry, and a Steam
launch only sees layers registered for the whole machine (HKLM). `Install.cmd` writes two registry
values, one for Vulkan and one for OpenXR (VR). It changes nothing else on your system.

Keep the folder name `XPTemporal`. The layer looks for its files there. If you move the X-Plane
folder, run `Install.cmd` again from the new location.

**Updating:** close X-Plane and copy the new `XPTemporal` folder over the old one. Your settings
in `XPTemporal.ini` are kept, because the zip doesn't contain that file. Windows may refuse to
replace `layer\XPTLayer.dll` while another program still has it loaded. The Meta Quest Link app
(OculusDash) and Vulkan games do that, so close them first. Renaming the old DLL also works.

### X-Plane settings

- **Antialiasing:** turn X-Plane's FXAA and MSAA off. They're not needed, and MSAA costs a lot.
- **Rendering resolution (desktop):** leave it at 100%. In DLSS mode XPTemporal picks the resolution
  from its own window. It starts X-Plane at full resolution and lowers it live.
- **Rendering resolution (VR):** this one *is* the DLSS input size in VR. See [VR](#vr).

## Using it

Open **Plugins → XPTemporal → Settings…**. You can also bind the `xptemporal/settings` command to a
key, and `xptemporal/toggle` switches anti-aliasing on and off.

<img src="docs/images/settings.png" alt="XPTemporal settings window" width="400">

| Setting | What it does |
|---|---|
| Anti-aliasing | On or off. Off gives you X-Plane's normal image. |
| Method | **DLSS / DLAA** (default) or **TAA**. |
| Render resolution | DLSS only. DLAA 100%, Quality 67%, Balanced 59%, Performance 50%. Lower means more FPS. |
| TAA settings | TAA only. Quality (jitter pattern length), sharpness, stability (higher is calmer but smears more), anti-ghosting (higher means fewer trails but more flicker). |

The status line in the window tells you what is actually running, for example
`DLSS upscaling 1280x720 -> 1920x1080 (67%)`. If it says DLSS is not available, check the log
(see [Troubleshooting](#troubleshooting)).

Settings are saved in `Resources\plugins\XPTemporal\XPTemporal.ini`.

**Which one to pick?** On an RTX card, DLAA gives the best image. If you need FPS, use Quality
67%. TAA is softer than DLAA but still much calmer than FXAA. On the desktop at 1080p X-Plane is
usually CPU-bound, so upscaling mostly helps image quality there. In VR it gives you real FPS.

## VR

VR DLSS follows the Method setting: if Method is DLSS, the headset gets DLSS too. In VR:

- **X-Plane's VR rendering resolution is the DLSS input.** The XPTemporal window shows a
  *VR render resolution* row while you're in VR (100 / 67 / 59 / 50%). It applies after an
  X-Plane restart. I use 67%.
- **The output size comes from SteamVR.** Set SteamVR's per-app resolution for X-Plane to 100% and
  set supersampling the way you like it. SteamVR's "recommended" size per eye is what DLSS
  upscales to.
- **Don't stack other upscalers.** OpenXR Toolkit's upscaling or sharpening, for example, fights
  with this. I uninstalled OpenXR Toolkit.
- In VR XPTemporal uses DLSS preset E, which is cheaper than the transformer model.
  It costs about 3.3 ms for both eyes on an RTX 3060.

VR motion vectors currently cover head rotation only. Head translation and the aircraft's own
motion aren't in them yet, so fast sideways head moves or the view outside while turning can
smear a little. It still looks clearly calmer than without DLSS to me.

## Tested with

- **PC:** RTX 3060 12 GB, Windows 11, X-Plane 12.4.4 (Steam), 1920×1080 fullscreen.
- **VR:** Meta Quest 3S over Quest Link (USB cable), SteamVR 2.19 as the OpenXR runtime.
- **Aircraft checked in the sim:** Laminar PA-18 (main test aircraft, taxi and take-off), C172,
  737-800, R22, F-14, LevelUp 737NG, AeroGenesis A330.
- **Aircraft whose 3D objects parse correctly (offline check):** all Laminar default aircraft, LevelUp
  737-600/700/800/900/900ER, Zibo 737, 747, EC135, F-22, Space Shuttle. The R-26S doesn't parse (old
  binary `.acf`), so it gets no moving-part motion, but everything else still works.
- **Other plugins running at the same time:** X-Camera, XPRealistic, simHeaven X-World, AviTab,
  DataRefTool, FlyWithLua.

## Not tested

- AMD and Intel GPUs. DLSS can't run there, and TAA should work, but nobody has tried it.
- RTX 20, 40 and 50 series cards. They should be fine, but I only have a 3060.
- Multi-monitor setups, and resolutions other than 1080p.
- Other VR headsets, and other OpenXR runtimes such as Meta's own or WMR.
- Twin-engine aircraft and aircraft with canted propellers (prop handling was tuned on single
  props).
- Linux and macOS. XPTemporal is Windows-only.

## Known issues

- **Semi-transparent X-Plane UI** (dark overlays, some popups) shows the raw image underneath,
  without anti-aliasing.
- **Desktop DLSS:** I've seen the ground shake slightly relative to the aircraft when looking
  out sideways. Most likely the aircraft data is one frame late.
- **Changing X-Plane's own Graphics settings in flight** can rebuild X-Plane's buffers. The
  XPTemporal window then asks for a restart before the resolution can change again.
- **Live resolution switching uses X-Plane's local Web API** (port 8086, on by default). If it is
  turned off, resolution changes apply on the next X-Plane start instead.
- **XPTemporal edits X-Plane's settings file.** In DLSS mode it sets `renopt_FSR_04` in
  `Output\preferences\X-Plane.prf` (desktop Rendering Resolution) so that X-Plane starts at full
  resolution. It restores your old value when you switch back to TAA. If DLSS can't run on your
  PC (no RTX card, or DLSS failed to start once), it leaves this setting alone. A VR resolution
  picked in its window is written to `vr_renopt_FSR_04` once, at the next start.
- **Not an XPTemporal bug, but you'll probably hit it:** if SteamVR is your OpenXR runtime and no
  headset is connected, X-Plane 12 can crash at the main menu inside SteamVR's `vrclient_x64.dll`.
  This also happens with XPTemporal's OpenXR layer turned off. The easy fix is to connect the
  headset (Quest Link active) before starting X-Plane. To fly on the desktop without the headset,
  start `X-Plane.exe` directly with the environment variable `XR_RUNTIME_JSON` pointing to a file
  that doesn't exist. That hides VR for that run. For the Steam version, a direct start also
  needs a file `steam_appid.txt` containing `2014780` next to `X-Plane.exe`. Then:

  ```bat
  cmd /c "set XR_RUNTIME_JSON=C:\none.json&& start "" "C:\...\X-Plane 12\X-Plane.exe""
  ```

### The layer is loaded into other programs too

Windows loads registered Vulkan and OpenXR layers into *every* program that uses Vulkan or OpenXR.
`XPTLayer.dll` checks the program name and does nothing unless it is `X-Plane.exe`. All it does
elsewhere is pass the calls straight through. Still, if a game with anti-cheat ever complains
about it, you can:

- turn it off for one program with the environment variables `DISABLE_XPTEMPORAL_LAYER=1`
  (Vulkan) and `DISABLE_XR_APILAYER_XPTEMPORAL=1` (OpenXR), or
- run `Uninstall.cmd`.

## Uninstall

1. Run `Uninstall.cmd` in the XPTemporal folder. It removes the two registry values.
2. Delete `X-Plane 12\Resources\plugins\XPTemporal`. If `XPTLayer.dll` is "in use", close the
   Meta Quest Link app and any Vulkan games, or restart Windows, and try again.
3. Check X-Plane's **Settings → Graphics → Rendering Resolution** (desktop and VR) and set it the
   way you want it.

## Troubleshooting

- **The window says "XPTemporal layer not active".** `Install.cmd` hasn't been run from this
  folder, or the folder has moved since. Run it again and restart X-Plane.
- **Logs** are in `Resources\plugins\XPTemporal\logs\`:
  - `log.txt`: engine messages, including why DLSS did or didn't start;
  - `layer_log.txt`: Vulkan device setup;
  - `ngx_log.txt`: NVIDIA's DLSS log.

  The plugin's own log is `Resources\plugins\XPTemporal\XPTemporal.log`.
- **Is the layer loaded?** Open `X-Plane 12\Log.txt` and find the line starting with
  `Vulkan Layers:`. It should list `VK_LAYER_XPTEMPORAL_ngx`.

When you report a problem, attach those logs and `Log.txt`.

## How it works (short version)

- **The plugin (`XPTemporal.xpl`)** shifts X-Plane's camera by a fraction of a pixel every frame
  (jitter). It reads the camera and aircraft matrices and the positions of the aircraft's moving
  parts, and hands all of that to the layer.
- **The layer (`XPTLayer.dll`)** sits between X-Plane and the Vulkan driver. It finds X-Plane's
  own FSR pass, which runs on the finished 3D image just before the UI is drawn. It captures the
  image and depth buffer there and builds motion vectors from depth plus the camera data. Then it
  runs either our TAA shader or NVIDIA DLSS, and puts the result back under the UI.
- **In VR** the same DLL is also an OpenXR API layer. It jitters each eye's view and gives the
  compositor the un-jittered view back. DLSS replaces X-Plane's FSR upscale per eye.

The TAA shader (`shaders/XPTemporal.fx`) is written in ReShade's FX language. The layer compiles it
with ReShade's open-source compiler, so you don't need ReShade.

## Building from source

You need Visual Studio 2022 with the C++ desktop workload, CMake 3.20+ and Ninja. All three come
with Visual Studio's "C++ CMake tools" component.

```powershell
.\fetch-deps.ps1   # once: NVIDIA DLSS SDK 310.9.16 and the X-Plane SDK 4.3.0 (~700 MB download)
.\build.ps1        # builds and packages into dist\XPTemporal and dist\XPTemporal-<version>.zip
```

The DLSS SDK isn't in this repository because NVIDIA's license doesn't allow it in an
open-source repo. `fetch-deps.ps1` downloads it from NVIDIA's GitHub.

For development, if a folder `X-Plane 12\XPTemporal\remote\` exists, the layer writes its logs
there instead and reads commands from `remote\cmd.txt`. That's how most of the testing was
automated. Test menu items in the plugin appear with `dev_menu=1` under `[xptemporal]` in
`XPTemporal.ini`.

The project started out as a ReShade effect plus a ReShade add-on, and the plugin and the shader
can still talk to that older path. The add-on isn't part of this repository. Everything ships
through `XPTLayer.dll` now.

## License and credits

XPTemporal's own code is MIT licensed, see [LICENSE](LICENSE).

Third-party parts keep their own licenses, see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md):

- **NVIDIA DLSS:** this software uses NVIDIA DLSS. NVIDIA, RTX and DLSS are trademarks of
  NVIDIA Corporation. The DLSS SDK is under NVIDIA's own license and is not covered by the MIT
  license.
- **ReShade's FX compiler** (BSD-3) by Patrick Mours.
- **Khronos** Vulkan, OpenXR and SPIR-V headers.
- **X-Plane SDK** by Laminar Research (Sandy Barbour and Ben Supnik).

XPTemporal is not affiliated with Laminar Research or NVIDIA.
