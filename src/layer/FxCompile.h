// Compiles a ReShade FX effect (XPTemporal.fx, unchanged) to SPIR-V with ReShade's own
// compiler (third_party/reshadefx, BSD-3). Only the compiler is used, not ReShade's runtime.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "effect_module.hpp"

struct FxProgram {
    reshadefx::effect_module module;              // uniforms, textures, samplers, techniques/passes
    std::map<std::string, std::string> spirv;     // entry point unique name -> SPIR-V words (bytes)
    std::string errors;                           // preprocessor + parser messages (warnings too)
    uint32_t width = 0, height = 0;               // BUFFER_WIDTH / BUFFER_HEIGHT it was compiled for
};

// file: the .fx path; includeDirs: where ReShade.fxh etc. live. Returns false on errors.
bool fxCompile(const std::string& file, const std::vector<std::string>& includeDirs, uint32_t width, uint32_t height, FxProgram& out);
