# Third-party notices

XPTemporal's own code is MIT licensed (see `LICENSE`). It uses the following third-party
components, each under its own license.

## NVIDIA DLSS SDK 310.9.16

- Used for: DLSS / DLAA (`nvngx_dlss.dll`, shipped in the release zip, and the NGX static library
  linked into `XPTLayer.dll`).
- License: NVIDIA RTX SDKs license, included as `dlss/NVIDIA_DLSS_LICENSE.txt` in the release
  and in the SDK itself. It is **not** open source, and the MIT license does not apply to it.
- Not part of this repository. `fetch-deps.ps1` downloads it from https://github.com/NVIDIA/DLSS.
- NVIDIA, RTX and DLSS are trademarks of NVIDIA Corporation. XPTemporal is not made, endorsed or
  supported by NVIDIA.

## X-Plane Plugin SDK 4.3.0

- Used for: the X-Plane plugin API headers and import libraries.
- License: permissive license by Sandy Barbour and Ben Supnik (in `SDK/license.txt` of the SDK).
- Not part of this repository. `fetch-deps.ps1` downloads it from https://developer.x-plane.com.
- X-Plane is a trademark of Laminar Research. XPTemporal is not made or endorsed by Laminar Research.

## ReShade FX compiler (crosire/reshade v6.8.0, compiler sources only)

- Used for: compiling `shaders/XPTemporal.fx` to SPIR-V inside the layer. XPTemporal does not need
  or install ReShade.
- License: BSD 3-Clause, Copyright (C) 2014 Patrick Mours. See `third_party/reshadefx/LICENSE.md`.

## ReShade.fxh

- `shaders/ReShade.fxh`, from crosire/reshade-shaders. License: CC0-1.0.

## Vulkan headers (KhronosGroup/Vulkan-Headers)

- `third_party/vulkan/include`. License: Apache-2.0 OR MIT (SPDX tags in each file).

## OpenXR headers (KhronosGroup/OpenXR-SDK)

- `third_party/openxr/include`. License: Apache-2.0 OR MIT. See `third_party/openxr/LICENSE`.

## SPIR-V headers (KhronosGroup/SPIRV-Headers)

- `third_party/spirv-headers/include`. License: MIT-style Khronos license, see
  `third_party/spirv-headers/LICENSE`.
