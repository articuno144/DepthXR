# 1. Core Unit + GPU Interop + HLSL DIBR Compute Tests
set(GEN_DIR "${CMAKE_BINARY_DIR}/addon/generated")

add_executable(depthxr_tests
    test_core_and_gpu_ipc.cpp
    "${CMAKE_SOURCE_DIR}/addon/src/profile_store.cpp"
)
add_dependencies(depthxr_tests DepthXR_Addon)

target_include_directories(depthxr_tests PRIVATE
    "${GEN_DIR}"
    "${CMAKE_SOURCE_DIR}/addon/src"
    "${CMAKE_SOURCE_DIR}/third_party/reshade/include"
)

target_link_libraries(depthxr_tests PRIVATE
    depthxr_common
    d3d11
    d3d12
    dxgi
    d3dcompiler
)

add_test(NAME depthxr_core_and_gpu_tests COMMAND depthxr_tests)

# 2. Genuine Khronos OpenXR 1.0 Loopback Verification Runtime DLL
add_library(depthxr_mock_openxr SHARED
    mock_openxr_runtime/mock_openxr_runtime.cpp
)

target_include_directories(depthxr_mock_openxr PRIVATE
    "${CMAKE_SOURCE_DIR}/third_party/openxr/include"
    "${CMAKE_SOURCE_DIR}/third_party"
)

target_link_libraries(depthxr_mock_openxr PRIVATE
    d3d11
    dxgi
)

set_target_properties(depthxr_mock_openxr PROPERTIES
    PREFIX ""
    OUTPUT_NAME "depthxr_mock_openxr"
)

# Generate OpenXR runtime manifest JSON next to the built DLL. file(GENERATE) writes one
# file per configuration, so the output path must carry the configuration for multi-config
# generators; $<TARGET_FILE_DIR:...> does and ${CMAKE_BINARY_DIR}/bin does not.
file(GENERATE
    OUTPUT "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
    CONTENT "{\n  \"file_format_version\": \"1.0.0\",\n  \"runtime\": {\n    \"name\": \"DepthXR PICO Space Pro OpenXR Loopback\",\n    \"library_path\": \"$<TARGET_FILE:depthxr_mock_openxr>\"\n  }\n}\n"
)

# 3. DepthXRHost smoke test through the genuine Khronos loader and the mock runtime.
# Needs no game and writes no registry value. It creates a D3D11 device on the default
# adapter, hence the gpu label. It skips when another host already owns the headset.
add_test(NAME depthxr_host_mock_openxr_smoke
    COMMAND "$<TARGET_FILE:DepthXRHost>"
        --eager-session
        --no-register
        --exit-after-frames 200
        --timeout-sec 30
)
set_tests_properties(depthxr_host_mock_openxr_smoke PROPERTIES
    LABELS gpu
    TIMEOUT 90
    ENVIRONMENT "XR_RUNTIME_JSON=$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
    PASS_REGULAR_EXPRESSION "Reached target frames"
    SKIP_REGULAR_EXPRESSION "already running"
)
