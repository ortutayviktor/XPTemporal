cmake_minimum_required(VERSION 3.20)
project(XPTemporal CXX)
set(CMAKE_CXX_STANDARD 17)

# third_party/xpsdk and third_party/dlss are downloaded by fetch-deps.ps1 (not in git).
set(TP ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
set(SDK ${TP}/xpsdk/SDK)
foreach(f ${SDK}/CHeaders/XPLM/XPLMPlugin.h ${TP}/dlss/include/nvsdk_ngx_vk.h ${TP}/dlss/lib/nvsdk_ngx_s.lib)
    if(NOT EXISTS ${f})
        message(FATAL_ERROR "Missing ${f}\nRun fetch-deps.ps1 first.")
    endif()
endforeach()

# ---- X-Plane plugin: jitter, camera/aircraft data, settings window
add_library(XPTemporal SHARED src/plugin/XPTemporal.cpp src/plugin/ObjModel.cpp src/plugin/SettingsWindow.cpp src/plugin/WebApi.cpp)
target_include_directories(XPTemporal PRIVATE ${SDK}/CHeaders/XPLM ${SDK}/CHeaders/Widgets)
target_compile_definitions(XPTemporal PRIVATE IBM=1 XPLM200=1 XPLM210=1 XPLM300=1 XPLM301=1 XPLM302=1 XPLM303=1 XPLM400=1 XPLM410=1 XPLM420=1 XPLM430=1
                           WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_link_libraries(XPTemporal PRIVATE ${SDK}/Libraries/Win/XPLM_64.lib ${SDK}/Libraries/Win/XPWidgets_64.lib opengl32 winhttp)
set_target_properties(XPTemporal PROPERTIES OUTPUT_NAME XPTemporal SUFFIX .xpl PREFIX "")
target_compile_options(XPTemporal PRIVATE /W3 /O2)
set_property(TARGET XPTemporal PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")

# ---- ReShade's FX compiler (BSD-3, compiler sources only): compiles shaders/XPTemporal.fx to SPIR-V
set(RFX ${TP}/reshadefx/source)
add_library(reshadefx STATIC ${RFX}/effect_codegen_spirv.cpp ${RFX}/effect_expression.cpp ${RFX}/effect_lexer.cpp
            ${RFX}/effect_parser_exp.cpp ${RFX}/effect_parser_stmt.cpp ${RFX}/effect_preprocessor.cpp ${RFX}/effect_symbol_table.cpp
            src/layer/FxCompile.cpp)
target_include_directories(reshadefx PUBLIC ${RFX} ${TP}/spirv-headers/include)
target_compile_features(reshadefx PUBLIC cxx_std_20)
target_compile_options(reshadefx PRIVATE /O2 /utf-8 /W0 /Zc:char8_t-)
target_compile_definitions(reshadefx PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
set_property(TARGET reshadefx PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")

# Offline shader check: XPTFxCheck <fx> <include dir> <width> <height>
add_executable(XPTFxCheck src/tools/FxCheck.cpp)
target_link_libraries(XPTFxCheck PRIVATE reshadefx)
set_property(TARGET XPTFxCheck PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")

# ---- XPTLayer.dll: Vulkan implicit layer (TAA / DLSS engine) + OpenXR API layer (VR DLSS)
add_library(XPTLayer SHARED src/layer/XPTLayer.cpp src/layer/Engine.cpp src/layer/XrLayer.cpp)
target_compile_options(XPTLayer PRIVATE /Zc:preprocessor /O2)
target_compile_features(XPTLayer PRIVATE cxx_std_20)
target_link_libraries(XPTLayer PRIVATE reshadefx ${TP}/dlss/lib/nvsdk_ngx_s.lib advapi32 version)
target_include_directories(XPTLayer PRIVATE ${TP}/vulkan/include ${TP}/dlss/include ${TP}/openxr/include)
target_compile_definitions(XPTLayer PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
set_target_properties(XPTLayer PROPERTIES OUTPUT_NAME XPTLayer PREFIX "")
set_property(TARGET XPTLayer PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
