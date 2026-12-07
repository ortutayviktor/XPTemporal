// XPTFxCheck: compiles an effect the way the XPTLayer engine does and prints its description
// (uniforms, textures, samplers, passes). Usage: XPTFxCheck <file.fx> <includeDir> [width height]
#include <cstdio>
#include <cstdlib>
#include "../layer/FxCompile.h"

int main(int argc, char** argv) {
    if (argc < 3) { printf("usage: XPTFxCheck file.fx includeDir [width height]\n"); return 2; }
    const uint32_t w = argc > 4 ? (uint32_t)atoi(argv[3]) : 1920, h = argc > 4 ? (uint32_t)atoi(argv[4]) : 1080;
    FxProgram p;
    const bool ok = fxCompile(argv[1], {argv[2]}, w, h, p);
    if (!p.errors.empty()) printf("messages:\n%s\n", p.errors.c_str());
    if (!ok) { printf("COMPILE FAILED\n"); return 1; }
    const auto& m = p.module;
    printf("uniform buffer %u bytes, %zu uniforms\n", m.total_uniform_size, m.uniforms.size());
    for (const auto& u : m.uniforms)
        printf("  %-18s base %u rows %u cols %u array %u  offset %u size %u%s\n", u.name.c_str(), (unsigned)u.type.base, (unsigned)u.type.rows,
               (unsigned)u.type.cols, (unsigned)u.type.array_length, u.offset, u.size, u.has_initializer_value ? " (init)" : "");
    printf("textures %zu\n", m.textures.size());
    for (const auto& t : m.textures)
        printf("  %-22s %ux%u fmt %d levels %u semantic '%s' rt %d storage %d\n", t.unique_name.c_str(), t.width, t.height, (int)t.format, t.levels,
               t.semantic.c_str(), t.render_target, t.storage_access);
    printf("samplers %zu\n", m.samplers.size());
    for (const auto& s : m.samplers)
        printf("  %-22s tex %-22s filter 0x%x addr %d/%d srgb %d\n", s.unique_name.c_str(), s.texture_name.c_str(), (int)s.filter, (int)s.address_u,
               (int)s.address_v, s.srgb);
    for (const auto& t : m.techniques) {
        printf("technique %s (%zu passes)\n", t.name.c_str(), t.passes.size());
        for (const auto& ps : t.passes) {
            printf("  pass %-8s vs %s ps %s cs %s verts %u clear %d srgbw %d rt:", ps.name.c_str(), ps.vs_entry_point.c_str(), ps.ps_entry_point.c_str(),
                   ps.cs_entry_point.c_str(), ps.num_vertices, ps.clear_render_targets, ps.srgb_write_enable);
            for (const auto& r : ps.render_target_names) if (!r.empty()) printf(" %s", r.c_str());
            printf("\n    samplers:");
            for (const auto& sb : ps.sampler_bindings) printf(" %u=%s", sb.entry_point_binding, m.samplers[sb.index].unique_name.c_str());
            printf("\n");
        }
    }
    for (const auto& kv : p.spirv) printf("spirv %-28s %zu bytes\n", kv.first.c_str(), kv.second.size());
    return 0;
}
