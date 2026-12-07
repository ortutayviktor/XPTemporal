// XPTemporal engine inside the XPTLayer Vulkan layer: everything the ReShade add-on + effect
// did, without ReShade. Runs only in X-Plane.exe and only when ReShade is not loaded
// (with ReShade present the old add-on path stays in charge). In every other program the
// layer returns the next layer's functions unchanged.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <string>

void layerLog(const std::string& s);  // XPTLayer.cpp: <data dir>\layer_log.txt
// X-Plane's folder, with a trailing backslash.
const std::string& xptXPlaneRoot();
// Where logs, the remote command file (cmd.txt) and config.txt live, with a trailing backslash.
// <X-Plane>\XPTemporal\remote\ if that folder exists (development setup), otherwise
// <X-Plane>\Resources\plugins\XPTemporal\logs\ (created on first use). Logs over 4 MB are
// started fresh once per X-Plane start.
const std::string& xptDataDir();

namespace eng {
bool wanted();  // X-Plane, ReShade not loaded, not disabled by <data dir>\config.txt ("noengine")
void onDeviceCreated(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetInstanceProcAddr gipa,
                     PFN_vkGetDeviceProcAddr gdpa, PFN_vkSetDeviceLoaderData setLoaderData,
                     const VkDeviceCreateInfo* ci);
void onDeviceDestroyed(VkDevice dev);
// Our replacement for a device-level function, or null (not hooked, engine inactive, or the
// next layer does not have it).
PFN_vkVoidFunction hook(VkDevice dev, const char* name);
// True once the engine resolves the image (effect runtime running): the plugin jitters and
// sends its data only then.
bool resolving();
// Plugin data for the effect (uniform XPTPayload), once per frame before present.
void submitPayload(const float* data, int count, uint32_t frame);
// X-Plane's 3D render size while it renders below native ("Rendering Resolution"), else 0.
int renderSize(int* w, int* h);
int bufferInfo(int* bufW, int* bufH, int* winW, int* winH, int* smallBuffers);
// DLAA / DLSS (stage 4) for the plugin's status line: -1 unavailable, 0 off, 1 running;
// sizes of the running DLSS feature (render -> window), 0 when none.
int dlaaState();
int dlssInfo(int* inW, int* inH, int* outW, int* outH);
// VR (EngineVr.inl): 0 no VR, 1 VR (our DLSS off), 2 our DLSS runs per eye, -1 failed; eye sizes
int vrState(int* inW, int* inH, int* outW, int* outH);
}  // namespace eng
