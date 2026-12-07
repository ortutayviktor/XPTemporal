// See FxCompile.h. Mirrors what ReShade's runtime does for a Vulkan effect: same predefined
// macros, SPIR-V under Vulkan semantics, vertex Y flipped (ReShade's PostProcessVS is D3D style).
#include "FxCompile.h"
#include <memory>
#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"

bool fxCompile(const std::string& file, const std::vector<std::string>& includeDirs, uint32_t width, uint32_t height, FxProgram& out) {
    out = FxProgram{};
    out.width = width;
    out.height = height;
    reshadefx::preprocessor pp;
    for (const std::string& d : includeDirs) pp.add_include_path(d);
    pp.add_macro_definition("__RESHADE__", "60800");  // the ReShade version the effect is developed with
    pp.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", "0");
    pp.add_macro_definition("__VENDOR__", "0x10DE");
    pp.add_macro_definition("__DEVICE__", "0");
    pp.add_macro_definition("__RENDERER__", "0x20000");  // Vulkan
    pp.add_macro_definition("__APPLICATION__", "0");
    pp.add_macro_definition("BUFFER_WIDTH", std::to_string(width));
    pp.add_macro_definition("BUFFER_HEIGHT", std::to_string(height));
    pp.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
    pp.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
    pp.add_macro_definition("BUFFER_COLOR_SPACE", "1");
    pp.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", "8");
    pp.add_macro_definition("XPT_ENGINE", "1");  // run by the XPTLayer engine, not ReShade (the effect does not need it)
    const bool ppOk = pp.append_file(file);
    out.errors += pp.errors();
    if (!ppOk) return false;

    std::unique_ptr<reshadefx::codegen> cg(reshadefx::create_codegen_spirv(true /*vulkan*/, false /*debug info*/, false /*spec constants*/,
                                                                           false /*16 bit*/, true /*flip vertex y*/));
    reshadefx::parser parser;
    const bool ok = parser.parse(pp.output(), cg.get());
    out.errors += parser.errors();
    if (!ok) return false;
    out.module = cg->module();
    for (const auto& ep : out.module.entry_points) {
        std::string bin, asmText, err;
        if (!cg->assemble_code_for_entry_point(ep.first, bin, asmText, err)) {
            out.errors += "cannot assemble entry point " + ep.first + "\n" + err;
            return false;
        }
        out.spirv[ep.first] = std::move(bin);
    }
    return true;
}
