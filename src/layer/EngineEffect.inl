// Included by Engine.cpp (namespace eng). Stage 3: the effect runtime.
//
// Runs a ReShade FX effect (XPTemporal.fx, unchanged, compiled by FxCompile with ReShade's own
// compiler) on images we hand it. ReShade semantics are mapped to our captures:
//   COLOR (ReShade::BackBufferTex)  -> a UNORM copy of the image being processed (encoded bytes, like ReShade)
//   DEPTH, XPT_DEPTH                -> our depth capture
//   XPT_SCENE                       -> our pre-UI scene capture (linear half float)
//   XPT_SCENEUI                     -> the image the UI is drawn over (UI mask reference)
//   XPT_DLSS                        -> DLSS output while DLAA runs (EngineDlaa.inl), else 1x1 black
//   unknown                         -> 1x1 black
// fxPrepare() + fxRecord() only fill a command buffer. *When* they run is the caller's choice:
// today the present hook, later an OpenXR frame (VR), where frames do not go through present.

namespace {
// ---------------------------------------------------------------- state
struct FxPassObj {
    const reshadefx::pass* info = nullptr;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorSet sets[3] = {};
    std::vector<int> rts;  // module texture index per color attachment, -1 = the processed image (back buffer)
    uint32_t vw = 0, vh = 0;
};
struct FxTech { std::string name; std::vector<FxPassObj> passes; bool enabled = true; };

struct Fx {
    bool ready = false;
    uint32_t failW = 0, failH = 0;  // compile/create failed for this size: retry only after "reload"
    VkFormat bbFmt = VK_FORMAT_UNDEFINED;
    FxProgram prog;
    std::vector<OwnImage> tex;      // render targets (semantic textures stay empty)
    std::vector<VkSampler> samplers;
    VkDescriptorSetLayout uboLayout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet uboSets[3] = {};
    VkBuffer ubo[3] = {};
    VkDeviceMemory uboMem[3] = {};
    void* uboMap[3] = {};
    std::vector<uint8_t> uniforms;  // CPU copy of the effect's uniform buffer (reflected offsets, bools as 32-bit)
    std::map<std::string, VkShaderModule> modules;
    std::vector<FxTech> techs;
    OwnImage dummy, bbIn, bbOut;    // 1x1 black; copy of the processed image; target of back-buffer passes
    std::vector<OwnImage*> pendingClear;
};
Fx g_fx;
bool g_fxOn = true;      // remote "taa 0|1"
bool g_fxReload = false; // remote "reload"
uint64_t g_fxRuns = 0, g_fxSceneRuns = 0;  // runs, runs with this frame's scene
struct FxOverride { bool isFloat; double v; };
std::map<std::string, FxOverride> g_fxOverrides;  // seti/setf values, re-applied after a reload

// plugin data (XPT_SubmitPayload), handed to the effect as uniform XPTPayload / XPTPayloadCount
std::mutex g_pmx;
std::vector<float> g_payload;
bool g_payloadFresh = false;
uint64_t g_payloadSubmits = 0;

std::string xpRootDir() { return xptXPlaneRoot(); }
bool fileExists(const std::string& p) { DWORD a = GetFileAttributesA(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

VkFormat fxFormat(reshadefx::texture_format f) {
    using F = reshadefx::texture_format;
    switch (f) {
        case F::r8: return VK_FORMAT_R8_UNORM;
        case F::r16f: return VK_FORMAT_R16_SFLOAT;
        case F::r16: return VK_FORMAT_R16_UNORM;
        case F::r32f: return VK_FORMAT_R32_SFLOAT;
        case F::r32u: return VK_FORMAT_R32_UINT;
        case F::r32i: return VK_FORMAT_R32_SINT;
        case F::rg8: return VK_FORMAT_R8G8_UNORM;
        case F::rg16f: return VK_FORMAT_R16G16_SFLOAT;
        case F::rg16: return VK_FORMAT_R16G16_UNORM;
        case F::rg32f: return VK_FORMAT_R32G32_SFLOAT;
        case F::rgba8: return VK_FORMAT_R8G8B8A8_UNORM;
        case F::rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case F::rgba16: return VK_FORMAT_R16G16B16A16_UNORM;
        case F::rgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case F::rgba32u: return VK_FORMAT_R32G32B32A32_UINT;
        case F::rgba32i: return VK_FORMAT_R32G32B32A32_SINT;
        case F::rgb10a2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case F::rg11b10f: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}
// The effect works on encoded bytes like ReShade does (its back buffer view is never sRGB).
VkFormat unormOf(VkFormat f) {
    switch (f) {
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return f;
    }
}
VkBlendFactor fxBlend(reshadefx::blend_factor b) {
    using B = reshadefx::blend_factor;
    switch (b) {
        case B::zero: return VK_BLEND_FACTOR_ZERO;
        case B::one: return VK_BLEND_FACTOR_ONE;
        case B::source_color: return VK_BLEND_FACTOR_SRC_COLOR;
        case B::one_minus_source_color: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case B::dest_color: return VK_BLEND_FACTOR_DST_COLOR;
        case B::one_minus_dest_color: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case B::source_alpha: return VK_BLEND_FACTOR_SRC_ALPHA;
        case B::one_minus_source_alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case B::dest_alpha: return VK_BLEND_FACTOR_DST_ALPHA;
        case B::one_minus_dest_alpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}
VkBlendOp fxBlendOp(reshadefx::blend_op o) {
    using O = reshadefx::blend_op;
    switch (o) {
        case O::subtract: return VK_BLEND_OP_SUBTRACT;
        case O::reverse_subtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case O::min: return VK_BLEND_OP_MIN;
        case O::max: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}
VkPrimitiveTopology fxTopology(reshadefx::primitive_topology p) {
    using P = reshadefx::primitive_topology;
    switch (p) {
        case P::point_list: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case P::line_list: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case P::line_strip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case P::triangle_strip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
VkSamplerAddressMode fxAddress(reshadefx::texture_address_mode a) {
    using A = reshadefx::texture_address_mode;
    switch (a) {
        case A::wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case A::mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case A::border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

void memBarrier(DevTable* t, VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    t->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}
void copyWhole(DevTable* t, VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t w, uint32_t h) {
    VkImageCopy rg{};
    rg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rg.extent = {w, h, 1};
    t->vkCmdCopyImage(cb, src, sl, dst, dl, 1, &rg);
}

// ---------------------------------------------------------------- uniforms
const reshadefx::uniform* fxUniform(const std::string& name) {
    for (const auto& u : g_fx.prog.module.uniforms) if (u.name == name) return &u;
    return nullptr;
}
void fxPut(const reshadefx::uniform& u, uint32_t comp, double v) {
    if ((comp + 1) * 4 > u.size || u.offset + (comp + 1) * 4 > g_fx.uniforms.size()) return;
    uint8_t* p = &g_fx.uniforms[u.offset + comp * 4];
    if (u.type.is_floating_point()) { const float f = (float)v; memcpy(p, &f, 4); }
    else if (u.type.is_boolean()) { const uint32_t b = v != 0 ? 1u : 0u; memcpy(p, &b, 4); }
    else { const int32_t i = (int32_t)v; memcpy(p, &i, 4); }
}
bool fxSet(const std::string& name, std::initializer_list<double> vals) {
    const reshadefx::uniform* u = fxUniform(name);
    if (!u) return false;
    uint32_t c = 0;
    for (double v : vals) fxPut(*u, c++, v);
    return true;
}
void fxInitUniforms() {
    const auto& m = g_fx.prog.module;
    g_fx.uniforms.assign((m.total_uniform_size + 15) / 16 * 16, 0);
    for (const auto& u : m.uniforms) {
        if (!u.has_initializer_value || u.type.is_array()) continue;
        for (uint32_t c = 0; c < u.type.components() && c < 16; ++c)
            fxPut(u, c, u.type.is_floating_point() ? (double)u.initializer_value.as_float[c] : (double)u.initializer_value.as_int[c]);
    }
    for (const auto& kv : g_fxOverrides) fxSet(kv.first, {kv.second.v});
}

// ---------------------------------------------------------------- create / destroy
void fxDestroy(DevTable* t) {
    // our work only runs in our own command buffers: once their fences signal, nothing uses these objects
    for (Slot& s : g_pc.slots) if (s.fence) t->vkWaitForFences(t->dev, 1, &s.fence, VK_TRUE, UINT64_MAX);
    for (FxTech& te : g_fx.techs)
        for (FxPassObj& p : te.passes) {
            if (p.pipe) t->vkDestroyPipeline(t->dev, p.pipe, nullptr);
            if (p.layout) t->vkDestroyPipelineLayout(t->dev, p.layout, nullptr);
            if (p.setLayout) t->vkDestroyDescriptorSetLayout(t->dev, p.setLayout, nullptr);
        }
    for (auto& kv : g_fx.modules) t->vkDestroyShaderModule(t->dev, kv.second, nullptr);
    for (VkSampler s : g_fx.samplers) if (s) t->vkDestroySampler(t->dev, s, nullptr);
    if (g_fx.pool) t->vkDestroyDescriptorPool(t->dev, g_fx.pool, nullptr);
    if (g_fx.uboLayout) t->vkDestroyDescriptorSetLayout(t->dev, g_fx.uboLayout, nullptr);
    for (int i = 0; i < 3; ++i) {
        if (g_fx.uboMap[i]) t->vkUnmapMemory(t->dev, g_fx.uboMem[i]);
        if (g_fx.ubo[i]) t->vkDestroyBuffer(t->dev, g_fx.ubo[i], nullptr);
        if (g_fx.uboMem[i]) t->vkFreeMemory(t->dev, g_fx.uboMem[i], nullptr);
    }
    for (OwnImage& o : g_fx.tex) destroyOwn(t, o);
    destroyOwn(t, g_fx.dummy);
    destroyOwn(t, g_fx.bbIn);
    destroyOwn(t, g_fx.bbOut);
    const uint32_t fw = g_fx.failW, fh = g_fx.failH;
    g_fx = Fx();
    g_fx.failW = fw; g_fx.failH = fh;
}

bool fxFail(DevTable* t, const std::string& why, uint32_t w, uint32_t h) {
    rlog("effect: " + why + " - effect off (fix, then \"reload\")");
    fxDestroy(t);
    g_fx.failW = w; g_fx.failH = h;
    g_resolving = false;  // the plugin must not jitter while nothing resolves
    return false;
}

std::string fxFindFile() {
    const std::string root = xpRootDir();
    const std::string cands[] = {root + "Resources\\plugins\\XPTemporal\\shaders\\XPTemporal.fx", root + "reshade-shaders\\Shaders\\XPTemporal.fx"};
    for (const auto& c : cands) if (fileExists(c)) return c;
    return "";
}

bool fxCreate(DevTable* t, uint32_t w, uint32_t h, VkFormat swapFmt) {
    const std::string file = fxFindFile();
    if (file.empty()) return fxFail(t, "XPTemporal.fx not found (plugin shaders folder or reshade-shaders\\Shaders)", w, h);
    const std::string dir = file.substr(0, file.find_last_of('\\'));
    const std::string root = xpRootDir();
    const double t0 = GetTickCount64();
    if (!fxCompile(file, {dir, root + "Resources\\plugins\\XPTemporal\\shaders", root + "reshade-shaders\\Shaders"}, w, h, g_fx.prog)) {
        if (FILE* f = fopen((remoteDir() + "fx_errors.txt").c_str(), "w")) { fputs(g_fx.prog.errors.c_str(), f); fclose(f); }
        return fxFail(t, "compile failed (remote\\fx_errors.txt): " + g_fx.prog.errors.substr(0, 300), w, h);
    }
    rlog("effect: compiled " + file + " for " + std::to_string(w) + "x" + std::to_string(h) + " in " + std::to_string((int)(GetTickCount64() - t0)) + " ms" +
         (g_fx.prog.errors.empty() ? "" : " (warnings in remote\\fx_errors.txt)"));
    if (!g_fx.prog.errors.empty())
        if (FILE* f = fopen((remoteDir() + "fx_errors.txt").c_str(), "w")) { fputs(g_fx.prog.errors.c_str(), f); fclose(f); }
    const auto& m = g_fx.prog.module;
    fxInitUniforms();

    // shader modules
    for (const auto& kv : g_fx.prog.spirv) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = kv.second.size();
        ci.pCode = (const uint32_t*)kv.second.data();
        VkShaderModule sm = VK_NULL_HANDLE;
        if (t->vkCreateShaderModule(t->dev, &ci, nullptr, &sm) != VK_SUCCESS) return fxFail(t, "cannot create shader module " + kv.first, w, h);
        g_fx.modules[kv.first] = sm;
    }
    // textures: own images for render targets, cleared once (NaN-free history)
    const VkImageUsageFlags rtUse =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    g_fx.tex.resize(m.textures.size());
    for (size_t i = 0; i < m.textures.size(); ++i) {
        const auto& tx = m.textures[i];
        if (!tx.semantic.empty()) continue;
        if (tx.storage_access) return fxFail(t, "storage textures are not supported (" + tx.unique_name + ")", w, h);
        if (tx.levels > 1) rlog("effect: " + tx.unique_name + " has mip levels; only level 0 is used");
        const VkFormat f = fxFormat(tx.format);
        if (f == VK_FORMAT_UNDEFINED || !ensureOwn(t, g_fx.tex[i], f, tx.width, tx.height, rtUse, tx.unique_name.c_str()))
            return fxFail(t, "cannot create texture " + tx.unique_name, w, h);
        g_fx.pendingClear.push_back(&g_fx.tex[i]);
    }
    g_fx.bbFmt = unormOf(swapFmt);
    if (!ensureOwn(t, g_fx.dummy, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, "effect dummy") ||
        !ensureOwn(t, g_fx.bbIn, g_fx.bbFmt, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   "effect back buffer") ||
        !ensureOwn(t, g_fx.bbOut, g_fx.bbFmt, w, h, rtUse, "effect output"))
        return fxFail(t, "cannot create back buffer images", w, h);
    g_fx.pendingClear.push_back(&g_fx.dummy);
    g_fx.pendingClear.push_back(&g_fx.bbIn);
    g_fx.pendingClear.push_back(&g_fx.bbOut);

    // samplers
    for (const auto& s : m.samplers) {
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        const unsigned fl = (unsigned)s.filter;
        ci.magFilter = (fl & 0x04) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.minFilter = (fl & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.mipmapMode = (fl & 0x01) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = fxAddress(s.address_u);
        ci.addressModeV = fxAddress(s.address_v);
        ci.addressModeW = fxAddress(s.address_w);
        ci.mipLodBias = s.lod_bias;
        ci.minLod = s.min_lod < 0 ? 0.0f : s.min_lod;
        ci.maxLod = s.max_lod > 1000.0f ? VK_LOD_CLAMP_NONE : s.max_lod;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        if (s.srgb) rlog("effect: sampler " + s.unique_name + " wants sRGB reads; not supported, reading raw");
        VkSampler smp = VK_NULL_HANDLE;
        if (t->vkCreateSampler(t->dev, &ci, nullptr, &smp) != VK_SUCCESS) return fxFail(t, "cannot create sampler", w, h);
        g_fx.samplers.push_back(smp);
    }
    // uniform buffers (one per frame slot, host visible)
    {
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &b;
        if (t->vkCreateDescriptorSetLayout(t->dev, &ci, nullptr, &g_fx.uboLayout) != VK_SUCCESS) return fxFail(t, "cannot create UBO layout", w, h);
        for (int i = 0; i < 3; ++i) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = std::max<size_t>(g_fx.uniforms.size(), 16);
            bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
            if (t->vkCreateBuffer(t->dev, &bci, nullptr, &g_fx.ubo[i]) != VK_SUCCESS) return fxFail(t, "cannot create UBO", w, h);
            VkMemoryRequirements mr;
            t->vkGetBufferMemoryRequirements(t->dev, g_fx.ubo[i], &mr);
            const int type = findMemType(t, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = (uint32_t)type;
            if (type < 0 || t->vkAllocateMemory(t->dev, &mai, nullptr, &g_fx.uboMem[i]) != VK_SUCCESS) return fxFail(t, "cannot allocate UBO", w, h);
            t->vkBindBufferMemory(t->dev, g_fx.ubo[i], g_fx.uboMem[i], 0);
            t->vkMapMemory(t->dev, g_fx.uboMem[i], 0, VK_WHOLE_SIZE, 0, &g_fx.uboMap[i]);
        }
    }
    // techniques and passes
    uint32_t nPasses = 0, nSamplers = 0;
    for (const auto& te : m.techniques)
        for (const auto& p : te.passes) { ++nPasses; nSamplers += (uint32_t)p.sampler_bindings.size(); }
    {
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, std::max(1u, 3 * nSamplers)}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 3 + 3 * nPasses;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        if (t->vkCreateDescriptorPool(t->dev, &ci, nullptr, &g_fx.pool) != VK_SUCCESS) return fxFail(t, "cannot create descriptor pool", w, h);
        VkDescriptorSetLayout ls[3] = {g_fx.uboLayout, g_fx.uboLayout, g_fx.uboLayout};
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_fx.pool;
        ai.descriptorSetCount = 3;
        ai.pSetLayouts = ls;
        if (t->vkAllocateDescriptorSets(t->dev, &ai, g_fx.uboSets) != VK_SUCCESS) return fxFail(t, "cannot allocate UBO sets", w, h);
        VkDescriptorBufferInfo bi[3];
        VkWriteDescriptorSet wr[3];
        for (int i = 0; i < 3; ++i) {
            bi[i] = {g_fx.ubo[i], 0, VK_WHOLE_SIZE};
            wr[i] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr[i].dstSet = g_fx.uboSets[i];
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            wr[i].pBufferInfo = &bi[i];
        }
        t->vkUpdateDescriptorSets(t->dev, 3, wr, 0, nullptr);
    }
    for (const auto& te : m.techniques) {
        FxTech ft;
        ft.name = te.name;
        ft.enabled = te.name == "XPTemporal";  // XPTemporalDLAA runs only right after DLSS (fxRecord)
        for (const auto& p : te.passes) {
            FxPassObj po;
            po.info = &p;
            if (!p.cs_entry_point.empty()) return fxFail(t, "compute passes are not supported (" + p.name + ")", w, h);
            if (!p.storage_bindings.empty()) return fxFail(t, "storage bindings are not supported (" + p.name + ")", w, h);
            if (p.srgb_write_enable) rlog("effect: pass " + p.name + " wants sRGB writes; not supported, writing raw");
            std::vector<VkFormat> fmts;
            for (const auto& rn : p.render_target_names) {
                if (rn.empty()) continue;
                int idx = -1;
                for (size_t i = 0; i < m.textures.size(); ++i) if (m.textures[i].unique_name == rn) idx = (int)i;
                if (idx < 0 || !g_fx.tex[idx].img) return fxFail(t, "pass " + p.name + ": render target " + rn + " unknown", w, h);
                po.rts.push_back(idx);
                fmts.push_back(g_fx.tex[idx].fmt);
            }
            if (po.rts.empty()) { po.rts.push_back(-1); fmts.push_back(g_fx.bbFmt); }
            po.vw = po.rts[0] < 0 ? w : g_fx.tex[po.rts[0]].ext.width;
            po.vh = po.rts[0] < 0 ? h : g_fx.tex[po.rts[0]].ext.height;
            if (p.viewport_width) { po.vw = p.viewport_width; po.vh = p.viewport_height; }
            // set 1: combined image samplers at the bindings the compiler chose for this pass
            std::vector<VkDescriptorSetLayoutBinding> bs;
            for (const auto& sb : p.sampler_bindings)
                bs.push_back({sb.entry_point_binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                              VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
            VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            lci.bindingCount = (uint32_t)bs.size();
            lci.pBindings = bs.data();
            if (t->vkCreateDescriptorSetLayout(t->dev, &lci, nullptr, &po.setLayout) != VK_SUCCESS) return fxFail(t, "cannot create pass layout", w, h);
            VkDescriptorSetLayout sl[2] = {g_fx.uboLayout, po.setLayout};
            VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            plci.setLayoutCount = 2;
            plci.pSetLayouts = sl;
            if (t->vkCreatePipelineLayout(t->dev, &plci, nullptr, &po.layout) != VK_SUCCESS) return fxFail(t, "cannot create pipeline layout", w, h);
            VkDescriptorSetLayout ls[3] = {po.setLayout, po.setLayout, po.setLayout};
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = g_fx.pool;
            ai.descriptorSetCount = 3;
            ai.pSetLayouts = ls;
            if (t->vkAllocateDescriptorSets(t->dev, &ai, po.sets) != VK_SUCCESS) return fxFail(t, "cannot allocate pass sets", w, h);
            // pipeline (dynamic rendering, like X-Plane itself)
            VkPipelineShaderStageCreateInfo st[2]{};
            uint32_t nst = 0;
            auto stage = [&](const std::string& ep, VkShaderStageFlagBits bit) {
                auto it = g_fx.modules.find(ep);
                if (it == g_fx.modules.end()) return false;
                st[nst] = VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                st[nst].stage = bit;
                st[nst].module = it->second;
                st[nst].pName = it->first.c_str();
                ++nst;
                return true;
            };
            if (!stage(p.vs_entry_point, VK_SHADER_STAGE_VERTEX_BIT)) return fxFail(t, "pass " + p.name + ": no vertex shader", w, h);
            if (!p.ps_entry_point.empty() && !stage(p.ps_entry_point, VK_SHADER_STAGE_FRAGMENT_BIT))
                return fxFail(t, "pass " + p.name + ": no pixel shader", w, h);
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = fxTopology(p.topology);
            VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vps.viewportCount = 1;
            vps.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            VkPipelineColorBlendAttachmentState cba[8]{};
            for (size_t k = 0; k < fmts.size(); ++k) {
                cba[k].blendEnable = p.blend_enable[k] ? VK_TRUE : VK_FALSE;
                cba[k].srcColorBlendFactor = fxBlend(p.source_color_blend_factor[k]);
                cba[k].dstColorBlendFactor = fxBlend(p.dest_color_blend_factor[k]);
                cba[k].colorBlendOp = fxBlendOp(p.color_blend_op[k]);
                cba[k].srcAlphaBlendFactor = fxBlend(p.source_alpha_blend_factor[k]);
                cba[k].dstAlphaBlendFactor = fxBlend(p.dest_alpha_blend_factor[k]);
                cba[k].alphaBlendOp = fxBlendOp(p.alpha_blend_op[k]);
                cba[k].colorWriteMask = p.render_target_write_mask[k] & 0xF;
            }
            VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cbs.attachmentCount = (uint32_t)fmts.size();
            cbs.pAttachments = cba;
            const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            ds.dynamicStateCount = 2;
            ds.pDynamicStates = dyn;
            VkPipelineRenderingCreateInfo pri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            pri.colorAttachmentCount = (uint32_t)fmts.size();
            pri.pColorAttachmentFormats = fmts.data();
            VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gp.pNext = &pri;
            gp.stageCount = nst;
            gp.pStages = st;
            gp.pVertexInputState = &vi;
            gp.pInputAssemblyState = &ia;
            gp.pViewportState = &vps;
            gp.pRasterizationState = &rs;
            gp.pMultisampleState = &ms;
            gp.pDepthStencilState = &dss;
            gp.pColorBlendState = &cbs;
            gp.pDynamicState = &ds;
            gp.layout = po.layout;
            if (t->vkCreateGraphicsPipelines(t->dev, VK_NULL_HANDLE, 1, &gp, nullptr, &po.pipe) != VK_SUCCESS)
                return fxFail(t, "cannot create pipeline for pass " + p.name, w, h);
            ft.passes.push_back(po);
        }
        g_fx.techs.push_back(std::move(ft));
    }
    g_fx.ready = true;
    g_fx.failW = g_fx.failH = 0;
    std::string desc;
    for (const auto& ft : g_fx.techs) desc += " " + ft.name + "(" + std::to_string(ft.passes.size()) + (ft.enabled ? " passes, on)" : " passes, off)");
    rlog("effect: ready," + desc + ", " + std::to_string(m.uniforms.size()) + " uniforms, " + std::to_string(m.textures.size()) + " textures");
    return true;
}

// ---------------------------------------------------------------- per frame
// What one run of the effect works on. The caller owns `color` (read, then overwritten with the
// result) and says which layout it is in before and must be in after.
struct FxFrame {
    VkImage color = VK_NULL_HANDLE;
    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkExtent2D ext{0, 0};
    const OwnImage* scene = nullptr;  // pre-UI scene (null = none)
    const OwnImage* sceneUi = nullptr; // what the UI is drawn over (dynamic resolution: corner stretched), else = scene
    bool sceneValid = false;          // captured for this very frame
    const OwnImage* depth = nullptr;  // depth capture (null = none)
    int slot = 0;                     // 0..2: the caller's frame slot (its fence was waited for)
    // plugin data, taken once by the caller (VR: one snapshot for both eyes)
    const std::vector<float>* payload = nullptr;  // latest payload (may be old)
    bool payloadFresh = false;                    // submitted since the last frame
    // DLAA / DLSS (EngineDlaa.inl: dlaaPrepare fills these, dlaaEvaluate uses them)
    bool dlaa = false;                // evaluate DLSS after technique XPTemporal, then composite
    bool dlssUpscale = false;         // input = X-Plane's low-res image (Rendering Resolution below native)
    bool dlssDyn = false;             // dynamic resolution: input = top-left inW x inH of the full-size scene/depth
    bool stretch = false;             // dynamic resolution without DLSS this frame: stretch the corner instead
    uint32_t inW = 0, inH = 0;        // DLSS input (render) size
    float jitter[2] = {0, 0};         // sub-pixel sample offset in render pixels
    const OwnImage* dlssIn = nullptr; // scene or low-res image
    const OwnImage* dlss = nullptr;   // DLSS output (XPT_DLSS)
};
bool dlaaEvaluate(DevTable* t, VkCommandBuffer cb, const FxFrame& in);  // EngineDlaa.inl

// index of an effect texture by its name in the .fx file, or -1
int fxTexIndex(const char* name) {
    const auto& ts = g_fx.prog.module.textures;
    for (size_t i = 0; i < ts.size(); ++i) if (ts[i].name == name) return (int)i;
    return -1;
}

// Ready to run for this size/format? Compiles and builds on first use, after "reload" and on resize.
bool fxPrepare(DevTable* t, uint32_t w, uint32_t h, VkFormat swapFmt) {
    if (g_fxReload) {
        g_fxReload = false;
        fxDestroy(t);
        g_fx.failW = g_fx.failH = 0;
        rlog("effect: reloading");
    }
    if (g_fx.ready && (g_fx.prog.width != w || g_fx.prog.height != h || g_fx.bbFmt != unormOf(swapFmt))) {
        rlog("effect: image size/format changed, rebuilding");
        fxDestroy(t);
    }
    if (g_fx.ready) return true;
    if (g_fx.failW == w && g_fx.failH == h) return false;
    return fxCreate(t, w, h, swapFmt);
}

VkImageView fxView(size_t texIdx, const FxFrame& in, VkImageLayout& layout) {
    const auto& tx = g_fx.prog.module.textures[texIdx];
    const OwnImage* o = nullptr;
    if (tx.semantic.empty()) o = &g_fx.tex[texIdx];
    else if (tx.semantic == "COLOR") o = &g_fx.bbIn;
    else if (tx.semantic == "XPT_SCENE") o = in.scene;
    else if (tx.semantic == "XPT_SCENEUI") o = in.sceneUi ? in.sceneUi : in.scene;
    else if (tx.semantic == "DEPTH" || tx.semantic == "XPT_DEPTH") o = in.depth;
    else if (tx.semantic == "XPT_DLSS") o = in.dlss;
    if (!o || !o->view || (o->layout != VK_IMAGE_LAYOUT_GENERAL && o->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) o = &g_fx.dummy;
    layout = o->layout;
    return o->view;
}

// CPU side for this slot: uniforms + descriptor sets (the slot's previous use has finished)
void fxUpdate(DevTable* t, const FxFrame& in) {
    {
        int n = 0;
        if (in.payloadFresh && in.payload && !in.payload->empty())
            if (const reshadefx::uniform* u = fxUniform("XPTPayload")) {
                n = (int)std::min<size_t>(in.payload->size(), u->size / 4);
                memset(&g_fx.uniforms[u->offset], 0, u->size);
                memcpy(&g_fx.uniforms[u->offset], in.payload->data(), (size_t)n * 4);
            }
        fxSet("XPTPayloadCount", {(double)n});  // 0 = nothing new this frame: the effect falls back / pauses
    }
    fxSet("XPTSceneValid", {in.sceneValid && in.scene ? 1.0 : 0.0});
    if (in.sceneValid && in.scene) ++g_fxSceneRuns;
    fxSet("XPTDlaaActive", {in.dlaa ? 1.0 : 0.0});  // the Output pass then leaves the image alone
    // while DLSS upscales, the Motion pass works in render pixels (top-left region of texXPTMotion)
    const bool lowMv = in.dlaa && in.dlssUpscale;
    fxSet("XPTMvSize", {lowMv ? (double)in.inW : 0.0, lowMv ? (double)in.inH : 0.0});
    // dynamic resolution: only the top-left render-size corner of the scene and depth copies is valid
    const bool dynFrame = in.dlaa && (in.dlssDyn || in.stretch);
    if (dynFrame)
        fxSet("XPTDepthSize", {(double)in.inW, (double)in.inH});
    else
        fxSet("XPTDepthSize", {in.depth ? (double)in.depth->ext.width : 0.0, in.depth ? (double)in.depth->ext.height : 0.0});
    fxSet("XPTSceneSize", {dynFrame ? (double)in.inW : 0.0, dynFrame ? (double)in.inH : 0.0});
    memcpy(g_fx.uboMap[in.slot], g_fx.uniforms.data(), g_fx.uniforms.size());

    std::vector<VkDescriptorImageInfo> infos;
    std::vector<VkWriteDescriptorSet> wr;
    size_t total = 0;
    for (const FxTech& te : g_fx.techs) for (const FxPassObj& p : te.passes) total += p.info->sampler_bindings.size();
    infos.reserve(total);
    for (const FxTech& te : g_fx.techs) {
        if (!te.enabled && !(in.dlaa && te.name == "XPTemporalDLAA")) continue;
        for (const FxPassObj& p : te.passes)
            for (const auto& sb : p.info->sampler_bindings) {
                const auto& smp = g_fx.prog.module.samplers[sb.index];
                size_t texIdx = 0;
                for (size_t i = 0; i < g_fx.prog.module.textures.size(); ++i)
                    if (g_fx.prog.module.textures[i].unique_name == smp.texture_name) texIdx = i;
                VkDescriptorImageInfo ii{g_fx.samplers[sb.index], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
                ii.imageView = fxView(texIdx, in, ii.imageLayout);
                infos.push_back(ii);
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = p.sets[in.slot];
                w.dstBinding = sb.entry_point_binding;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &infos.back();
                wr.push_back(w);
            }
    }
    if (!wr.empty()) t->vkUpdateDescriptorSets(t->dev, (uint32_t)wr.size(), wr.data(), 0, nullptr);
}

void fxRecord(DevTable* t, VkCommandBuffer cb, const FxFrame& in) {
    const uint32_t w = in.ext.width, h = in.ext.height;
    // first use of our images: UNDEFINED -> GENERAL, cleared to 0
    for (OwnImage* o : g_fx.pendingClear) {
        barrier(t, cb, o->img, o->fullAspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkClearColorValue zero{};
        const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        t->vkCmdClearColorImage(cb, o->img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
        o->layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    g_fx.pendingClear.clear();
    // the image to process -> our UNORM copy (the effect's back buffer)
    barrier(t, cb, in.color, VK_IMAGE_ASPECT_COLOR_BIT, in.colorLayout, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    memBarrier(t, cb);
    copyWhole(t, cb, in.color, VK_IMAGE_LAYOUT_GENERAL, g_fx.bbIn.img, VK_IMAGE_LAYOUT_GENERAL, w, h);
    memBarrier(t, cb);
    bool wroteBB = false;
    auto runTech = [&](const FxTech& te) {
        for (const FxPassObj& p : te.passes) {
            const bool toBB = p.rts[0] < 0;
            if (toBB) {  // like ReShade: a pass drawing to the back buffer starts from its current content
                copyWhole(t, cb, g_fx.bbIn.img, VK_IMAGE_LAYOUT_GENERAL, g_fx.bbOut.img, VK_IMAGE_LAYOUT_GENERAL, w, h);
                memBarrier(t, cb);
            }
            VkRenderingAttachmentInfo att[8]{};
            for (size_t k = 0; k < p.rts.size(); ++k) {
                att[k] = VkRenderingAttachmentInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                att[k].imageView = p.rts[k] < 0 ? g_fx.bbOut.view : g_fx.tex[p.rts[k]].view;
                att[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                att[k].loadOp = p.info->clear_render_targets ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                att[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {p.vw, p.vh}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = (uint32_t)p.rts.size();
            ri.pColorAttachments = att;
            t->vkCmdBeginRendering(cb, &ri);
            t->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
            const VkDescriptorSet sets[2] = {g_fx.uboSets[in.slot], p.sets[in.slot]};
            t->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, 2, sets, 0, nullptr);
            const VkViewport vp{0, 0, (float)p.vw, (float)p.vh, 0, 1};
            const VkRect2D sc{{0, 0}, {p.vw, p.vh}};
            t->vkCmdSetViewport(cb, 0, 1, &vp);
            t->vkCmdSetScissor(cb, 0, 1, &sc);
            t->vkCmdDraw(cb, p.info->num_vertices, 1, 0, 0);
            t->vkCmdEndRendering(cb);
            memBarrier(t, cb);
            if (toBB) {  // later passes see the new back buffer
                copyWhole(t, cb, g_fx.bbOut.img, VK_IMAGE_LAYOUT_GENERAL, g_fx.bbIn.img, VK_IMAGE_LAYOUT_GENERAL, w, h);
                memBarrier(t, cb);
                wroteBB = true;
            }
        }
    };
    for (const FxTech& te : g_fx.techs) {
        if (!te.enabled) continue;
        runTech(te);
        // DLAA: DLSS reads the Motion pass's vectors, then the composite writes its result under the UI
        if (in.dlaa && te.name == "XPTemporal" && dlaaEvaluate(t, cb, in))
            for (const FxTech& c : g_fx.techs)
                if (c.name == "XPTemporalDLAA") runTech(c);
    }
    if (wroteBB) {
        copyWhole(t, cb, g_fx.bbIn.img, VK_IMAGE_LAYOUT_GENERAL, in.color, VK_IMAGE_LAYOUT_GENERAL, w, h);
        memBarrier(t, cb);
    }
    barrier(t, cb, in.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, in.colorLayout, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    ++g_fxRuns;
}
}  // namespace
