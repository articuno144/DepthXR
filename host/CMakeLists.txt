add_executable(DepthXRHost
    src/main.cpp
    src/ipc_consumer.cpp
    src/backends/pico_space_pro_openxr.cpp
    src/backends/desktop_preview_backend.cpp
)

target_include_directories(DepthXRHost PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/third_party/openxr/include"
)

target_link_libraries(DepthXRHost PRIVATE
    depthxr_common
    openxr_loader
    d3d11
    d3dcompiler
    dxgi
)

target_compile_definitions(DepthXRHost PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)
