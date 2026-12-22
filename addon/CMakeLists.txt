set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")
set(GEN_HLSL_HPP "${GEN_DIR}/stereo_dibr_hlsl.hpp")

add_custom_command(
    OUTPUT "${GEN_HLSL_HPP}"
    COMMAND "${CMAKE_COMMAND}"
        "-DINPUT_HLSL=${CMAKE_CURRENT_SOURCE_DIR}/src/shaders/stereo_dibr.hlsl"
        "-DOUTPUT_HPP=${GEN_HLSL_HPP}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake_embed_hlsl.cmake"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders/stereo_dibr.hlsl"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake_embed_hlsl.cmake"
    COMMENT "Embedding stereo_dibr.hlsl into C++ header"
)

configure_file(version.rc.in "${GEN_DIR}/version.rc" @ONLY)

add_library(DepthXR_Addon SHARED
    src/dllmain.cpp
    src/depth_tracker.cpp
    src/profile_store.cpp
    src/stereo_dibr_d3d11.cpp
    src/stereo_dibr_d3d12.cpp
    src/overlay_ui.cpp
    "${GEN_HLSL_HPP}"
    "${GEN_DIR}/version.rc"
)

set_target_properties(DepthXR_Addon PROPERTIES
    OUTPUT_NAME "DepthXR"
    SUFFIX ".addon64"
    PREFIX ""
)

target_include_directories(DepthXR_Addon PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${GEN_DIR}"
    "${CMAKE_SOURCE_DIR}/third_party/reshade/include"
    "${CMAKE_SOURCE_DIR}/third_party/imgui"
)

target_link_libraries(DepthXR_Addon PRIVATE
    depthxr_common
    d3d11
    d3d12
    dxgi
    d3dcompiler
)

target_compile_definitions(DepthXR_Addon PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)
