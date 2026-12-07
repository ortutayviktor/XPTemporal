// XPTLayer - tiny Vulkan implicit layer for XPTemporal.
//
// NVIDIA's DLSS (NGX) needs two device extensions that X-Plane 12 does not enable:
// VK_NVX_binary_import and VK_NVX_image_view_handle. This layer adds them to X-Plane's
// vkCreateDevice call when the GPU supports them. In every other program (an implicit layer
// is loaded into all Vulkan apps of this user) it changes nothing at all.
//
// It also remembers instance / physical device / device so the XPTemporal add-on can
// initialise NGX: XPTLayer_GetHandles().
//
// Remove: delete the registry value HKCU\SOFTWARE\Khronos\Vulkan\ImplicitLayers\<path to XPTLayer.json>,
// or set the environment variable DISABLE_XPTEMPORAL_LAYER=1.

#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "Engine.h"

#define XPT_EXPORT extern "C" __declspec(dllexport)

namespace {
std::mutex g_mx;
struct InstanceData { PFN_vkGetInstanceProcAddr gipa; PFN_vkDestroyInstance destroy; PFN_vkEnumeratePhysicalDevices enumPd; PFN_vkEnumerateDeviceExtensionProperties enumExt; };
struct DeviceData { PFN_vkGetDeviceProcAddr gdpa; PFN_vkDestroyDevice destroy; VkInstance instance; VkPhysicalDevice pd; bool ngxExts; };
std::map<void*, InstanceData> g_inst;        // key: dispatch table pointer of the instance
std::map<void*, DeviceData> g_dev;           // key: dispatch table pointer of the device
std::map<VkPhysicalDevice, VkInstance> g_pdInst;
std::map<VkInstance, InstanceData> g_instByHandle;
std::vector<VkDevice> g_devices;              // devices created in X-Plane (with NGX extensions)
std::map<VkDevice, DeviceData> g_devByHandle;
int g_isXPlane = -1;

template <typename T> void* key(T h) { return *(void**)h; }

bool isXPlane() {
    if (g_isXPlane < 0) {
        char p[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, p, MAX_PATH);
        const char* b = strrchr(p, '\\');
        b = b ? b + 1 : p;
        g_isXPlane = _stricmp(b, "X-Plane.exe") == 0 ? 1 : 0;
    }
    return g_isXPlane == 1;
}

void logLine(const std::string& s) {
    if (!isXPlane()) return;
    FILE* f = fopen((xptDataDir() + "layer_log.txt").c_str(), "a");
    if (f) { fprintf(f, "%s\n", s.c_str()); fclose(f); }
}

VkLayerDeviceCreateInfo* devLoaderData(const VkDeviceCreateInfo* ci) {
    auto* p = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == VK_LOADER_DATA_CALLBACK))
        p = (VkLayerDeviceCreateInfo*)p->pNext;
    return p;
}

VkLayerInstanceCreateInfo* instChain(const VkInstanceCreateInfo* ci) {
    auto* p = (VkLayerInstanceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && p->function == VK_LAYER_LINK_INFO))
        p = (VkLayerInstanceCreateInfo*)p->pNext;
    return p;
}
VkLayerDeviceCreateInfo* devChain(const VkDeviceCreateInfo* ci) {
    auto* p = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == VK_LAYER_LINK_INFO))
        p = (VkLayerDeviceCreateInfo*)p->pNext;
    return p;
}
}  // namespace

const std::string& xptXPlaneRoot() {
    static std::string root;
    static std::once_flag once;
    std::call_once(once, [] {
        char p[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, p, MAX_PATH);
        root = std::string(p);
        root = root.substr(0, root.find_last_of("\\/") + 1);
    });
    return root;
}

const std::string& xptDataDir() {
    static std::string dir;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string root = xptXPlaneRoot();
        const std::string dev = root + "XPTemporal\\remote\\";
        const DWORD a = GetFileAttributesA(dev.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) {
            dir = dev;
        } else {
            dir = root + "Resources\\plugins\\XPTemporal\\logs\\";
            CreateDirectoryA(dir.c_str(), nullptr);
        }
        // Keep the logs small: start a log fresh when it grew past 4 MB.
        static const char* kLogs[] = {"log.txt", "layer_log.txt", "ngx_log.txt", "events.txt"};
        for (const char* n : kLogs) {
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            const std::string f = dir + n;
            if (GetFileAttributesExA(f.c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 4u * 1024 * 1024))
                DeleteFileA(f.c_str());
        }
    });
    return dir;
}

void layerLog(const std::string& s) { logLine(s); }

static VKAPI_ATTR VkResult VKAPI_CALL L_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a, VkInstance* out) {
    VkLayerInstanceCreateInfo* chain = instChain(ci);
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult r = create(ci, a, out);
    if (r != VK_SUCCESS) return r;
    InstanceData d{};
    d.gipa = gipa;
    d.destroy = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
    d.enumPd = (PFN_vkEnumeratePhysicalDevices)gipa(*out, "vkEnumeratePhysicalDevices");
    d.enumExt = (PFN_vkEnumerateDeviceExtensionProperties)gipa(*out, "vkEnumerateDeviceExtensionProperties");
    std::lock_guard<std::mutex> lk(g_mx);
    g_inst[key(*out)] = d;
    g_instByHandle[*out] = d;
    return r;
}

static VKAPI_ATTR void VKAPI_CALL L_DestroyInstance(VkInstance inst, const VkAllocationCallbacks* a) {
    if (!inst) return;
    InstanceData d;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        d = g_inst[key(inst)];
        g_inst.erase(key(inst));
        g_instByHandle.erase(inst);
        for (auto it = g_pdInst.begin(); it != g_pdInst.end();) it = it->second == inst ? g_pdInst.erase(it) : std::next(it);
    }
    if (d.destroy) d.destroy(inst, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL L_EnumeratePhysicalDevices(VkInstance inst, uint32_t* count, VkPhysicalDevice* pds) {
    InstanceData d;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        d = g_inst[key(inst)];
    }
    VkResult r = d.enumPd(inst, count, pds);
    if (pds && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (uint32_t i = 0; i < *count; ++i) g_pdInst[pds[i]] = inst;
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL L_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a, VkDevice* out) {
    VkLayerDeviceCreateInfo* chain = devChain(ci);
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    VkLayerDeviceCreateInfo* ld = devLoaderData(ci);
    PFN_vkSetDeviceLoaderData setLoaderData = ld ? ld->u.pfnSetDeviceLoaderData : nullptr;

    VkInstance inst = VK_NULL_HANDLE;
    InstanceData idata{};
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_pdInst.find(pd);
        if (it != g_pdInst.end()) { inst = it->second; idata = g_instByHandle[inst]; }
        else if (g_instByHandle.size() == 1) { inst = g_instByHandle.begin()->first; idata = g_instByHandle.begin()->second; }
    }
    auto create = (PFN_vkCreateDevice)gipa(VK_NULL_HANDLE, "vkCreateDevice");  // loader layer-interface pattern
    if (!create && inst) create = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    // Only in X-Plane: add the NGX extensions the GPU supports and the app did not ask for.
    std::vector<const char*> exts(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    VkDeviceCreateInfo mod = *ci;
    bool added = false;
    if (isXPlane() && inst && idata.enumExt) {
        uint32_t n = 0;
        idata.enumExt(pd, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> props(n);
        idata.enumExt(pd, nullptr, &n, props.data());
        auto supported = [&](const char* e) { for (auto& p : props) if (!strcmp(p.extensionName, e)) return true; return false; };
        auto enabled = [&](const char* e) { for (auto* x : exts) if (!strcmp(x, e)) return true; return false; };
        static const char* kWant[] = {"VK_NVX_binary_import", "VK_NVX_image_view_handle"};
        std::string msg = "vkCreateDevice in X-Plane:";
        for (const char* e : kWant) {
            if (enabled(e)) { msg += std::string(" ") + e + "(already)"; continue; }
            if (!supported(e)) { msg += std::string(" ") + e + "(NOT SUPPORTED)"; continue; }
            exts.push_back(e);
            added = true;
            msg += std::string(" +") + e;
        }
        logLine(msg);
        mod.enabledExtensionCount = (uint32_t)exts.size();
        mod.ppEnabledExtensionNames = exts.data();
    }
    VkResult r = create(pd, added ? &mod : ci, a, out);
    if (r != VK_SUCCESS && added) {
        logLine("vkCreateDevice with NGX extensions failed (" + std::to_string((int)r) + "), retrying without them");
        added = false;
        r = create(pd, ci, a, out);
    }
    if (r != VK_SUCCESS) return r;
    DeviceData d{};
    d.gdpa = gdpa;
    d.destroy = (PFN_vkDestroyDevice)gdpa(*out, "vkDestroyDevice");
    d.instance = inst;
    d.pd = pd;
    d.ngxExts = added;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_dev[key(*out)] = d;
        g_devByHandle[*out] = d;
        if (isXPlane()) g_devices.push_back(*out);
    }
    if (isXPlane()) eng::onDeviceCreated(inst, pd, *out, idata.gipa, gdpa, setLoaderData, added ? &mod : ci);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL L_DestroyDevice(VkDevice dev, const VkAllocationCallbacks* a) {
    if (!dev) return;
    if (isXPlane()) eng::onDeviceDestroyed(dev);
    DeviceData d;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        d = g_dev[key(dev)];
        g_dev.erase(key(dev));
        g_devByHandle.erase(dev);
        for (auto it = g_devices.begin(); it != g_devices.end();) it = *it == dev ? g_devices.erase(it) : std::next(it);
    }
    if (d.destroy) d.destroy(dev, a);
}

XPT_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL XPTLayer_GetDeviceProcAddr(VkDevice dev, const char* name);

XPT_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL XPTLayer_GetInstanceProcAddr(VkInstance inst, const char* name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)XPTLayer_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)L_CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)L_DestroyInstance;
    if (!strcmp(name, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)L_EnumeratePhysicalDevices;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)L_CreateDevice;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)XPTLayer_GetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)L_DestroyDevice;
    if (!inst) return nullptr;
    PFN_vkGetInstanceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_inst.find(key(inst));
        if (it != g_inst.end()) next = it->second.gipa;
    }
    return next ? next(inst, name) : nullptr;
}

XPT_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL XPTLayer_GetDeviceProcAddr(VkDevice dev, const char* name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)XPTLayer_GetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)L_DestroyDevice;
    if (!dev) return nullptr;
    if (isXPlane())
        if (PFN_vkVoidFunction f = eng::hook(dev, name)) return f;
    PFN_vkGetDeviceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_dev.find(key(dev));
        if (it != g_dev.end()) next = it->second.gdpa;
    }
    return next ? next(dev, name) : nullptr;
}

// For the XPTemporal plugin: 1 when the layer's engine (ReShade-free path) resolves the image in
// this process, so the plugin should use the layer's XPT_* functions and jitter.
XPT_EXPORT int XPT_EngineActive() { return isXPlane() && eng::resolving() ? 1 : 0; }
// The add-on's interface for the plugin (it looks here only while XPT_EngineActive() is 1).
XPT_EXPORT void XPT_SubmitPayload(const float* data, int count, uint32_t frame) { eng::submitPayload(data, count, frame); }
XPT_EXPORT int XPT_RenderSize(int* w, int* h) { return eng::renderSize(w, h); }
XPT_EXPORT int XPT_BufferInfo(int* bw, int* bh, int* ww, int* wh, int* small) { return eng::bufferInfo(bw, bh, ww, wh, small); }
XPT_EXPORT int XPT_DlaaState() { return isXPlane() && eng::wanted() ? eng::dlaaState() : -1; }  // -1 unavailable, 0 off, 1 running
XPT_EXPORT int XPT_DlssInfo(int* iw, int* ih, int* ow, int* oh) { return isXPlane() && eng::wanted() ? eng::dlssInfo(iw, ih, ow, oh) : 0; }
XPT_EXPORT void XPT_Event(const char*) {}
// For the plugin's start-up: -1 X-Plane has no Vulkan device yet, 0 its device lacks the
// extensions DLSS needs (not an NVIDIA RTX setup), 1 they are enabled.
XPT_EXPORT int XPT_NgxCapable() {
    if (!isXPlane()) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_devices.empty()) return -1;
    for (VkDevice d : g_devices) {
        auto it = g_devByHandle.find(d);
        if (it != g_devByHandle.end() && it->second.ngxExts) return 1;
    }
    return 0;
}
// VR: 0 no VR, 1 VR without our DLSS, 2 our DLSS runs in the headset, -1 failed; per-eye sizes
XPT_EXPORT int XPT_VrState(int* iw, int* ih, int* ow, int* oh) { return isXPlane() && eng::wanted() ? eng::vrState(iw, ih, ow, oh) : 0; }

// For the XPTemporal add-on: the instance and physical device that belong to a device, and
// whether the NGX extensions were enabled on it. Returns 0 if the device is unknown.
XPT_EXPORT int XPTLayer_GetHandles(VkDevice dev, VkInstance* inst, VkPhysicalDevice* pd) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devByHandle.find(dev);
    if (it == g_devByHandle.end()) return 0;
    if (inst) *inst = it->second.instance;
    if (pd) *pd = it->second.pd;
    return it->second.ngxExts ? 2 : 1;
}

// For NGX: the next-layer entry points that match the handles returned by XPTLayer_GetHandles
// (the loader's top-level functions expect the application's own handles, which differ).
XPT_EXPORT int XPTLayer_GetNextProcAddrs(VkDevice dev, PFN_vkGetInstanceProcAddr* gipa, PFN_vkGetDeviceProcAddr* gdpa) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devByHandle.find(dev);
    if (it == g_devByHandle.end()) return 0;
    auto ii = g_instByHandle.find(it->second.instance);
    if (ii == g_instByHandle.end()) return 0;
    if (gipa) *gipa = ii->second.gipa;
    if (gdpa) *gdpa = it->second.gdpa;
    return 1;
}
