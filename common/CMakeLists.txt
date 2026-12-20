add_library(depthxr_common INTERFACE)
target_include_directories(depthxr_common INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/third_party"
)
target_compile_features(depthxr_common INTERFACE cxx_std_20)
target_compile_definitions(depthxr_common INTERFACE DEPTHXR_VERSION="${PROJECT_VERSION}")
