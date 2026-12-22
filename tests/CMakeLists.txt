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
set_tests_properties(depthxr_core_and_gpu_tests PROPERTIES LABELS gpu)

# The same suite on the software rasterizer, which is all a CI runner has. `ctest -LE gpu`
# runs the cases that need neither a GPU nor a shell without administrator rights.
add_test(NAME depthxr_core_tests_software_adapter COMMAND depthxr_tests --software-adapter)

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

# The runtime manifest, next to the DLL it names. file(GENERATE) writes one file per
# configuration, so the output path has to carry the configuration, which $<TARGET_FILE_DIR:...>
# does and ${CMAKE_BINARY_DIR}/bin does not.
file(GENERATE
    OUTPUT "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
    CONTENT "{\n  \"file_format_version\": \"1.0.0\",\n  \"runtime\": {\n    \"name\": \"DepthXR PICO Space Pro OpenXR Loopback\",\n    \"library_path\": \"$<TARGET_FILE:depthxr_mock_openxr>\"\n  }\n}\n"
)

# 3. DepthXRHost through the genuine Khronos loader and the mock runtime. Every case below
# passes --expect-runtime, so the host starts on the mock or not at all. The loader ignores
# XR_RUNTIME_JSON in an elevated process, and there the cases skip. DEPTHXR_INSTANCE gives a
# case its own shared memory and single-instance mutex, so the cases can run side by side and
# leave a running game alone.

# The host must refuse a runtime other than the one a test names. Needs no GPU.
add_test(NAME depthxr_host_refuses_other_runtime
    COMMAND "$<TARGET_FILE:DepthXRHost>"
        --eager-session
        --no-register
        --expect-runtime some_other_runtime
        --timeout-sec 5
)
set_tests_properties(depthxr_host_refuses_other_runtime PROPERTIES
    TIMEOUT 60
    ENVIRONMENT "XR_RUNTIME_JSON=$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json;DEPTHXR_INSTANCE=depthxr_host_refuses_other_runtime"
    PASS_REGULAR_EXPRESSION "Not starting"
)

# The smoke test needs no game and writes no registry value. It creates a D3D11 device on the
# default adapter, hence the gpu label.
add_test(NAME depthxr_host_mock_openxr_smoke
    COMMAND "$<TARGET_FILE:DepthXRHost>"
        --eager-session
        --no-register
        --expect-runtime depthxr_mock_openxr
        --exit-after-frames 90
        --timeout-sec 30
)
set_tests_properties(depthxr_host_mock_openxr_smoke PROPERTIES
    LABELS gpu
    TIMEOUT 90
    ENVIRONMENT "XR_RUNTIME_JSON=$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json;DEPTHXR_INSTANCE=depthxr_host_mock_openxr_smoke"
    PASS_REGULAR_EXPRESSION "Reached target frames"
    SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
)

# The same run in the one configuration the add-on ever launches.
add_test(NAME depthxr_host_mock_openxr_addon_options
    COMMAND "$<TARGET_FILE:DepthXRHost>"
        --backend pico_space_pro
        --floating-window
        --minimized
        --eager-session
        --no-register
        --expect-runtime depthxr_mock_openxr
        --exit-after-frames 90
        --timeout-sec 30
)
set_tests_properties(depthxr_host_mock_openxr_addon_options PROPERTIES
    LABELS gpu
    TIMEOUT 90
    ENVIRONMENT "XR_RUNTIME_JSON=$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json;DEPTHXR_INSTANCE=depthxr_host_mock_openxr_addon_options"
    PASS_REGULAR_EXPRESSION "Reached target frames"
    SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
)

# 4. End-to-end check that the host shows the eye images an add-on publishes. The test program
# plays the add-on's part, creates shared D3D11 textures and a shared fence on the
# high-performance adapter and starts the host itself, hence the gpu label.
add_executable(depthxr_host_eye_image_test
    host_eye_image_test.cpp
)

target_link_libraries(depthxr_host_eye_image_test PRIVATE
    depthxr_common
    d3d11
    dxgi
)

target_compile_definitions(depthxr_host_eye_image_test PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

add_dependencies(depthxr_host_eye_image_test DepthXRHost depthxr_mock_openxr)

add_test(NAME depthxr_host_eye_image
    COMMAND depthxr_host_eye_image_test
        "$<TARGET_FILE:DepthXRHost>"
        "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
        "${CMAKE_CURRENT_BINARY_DIR}/host_eye_image_dump"
)
set_tests_properties(depthxr_host_eye_image PROPERTIES
    LABELS gpu
    TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
)

# The same run with one wait for a swapchain image or one release of it failed, which leaves
# that image acquired. The host has to give the swapchains back and build new ones without
# losing the session, so the mock must see no call out of order and no layer on a swapchain
# that is gone.
foreach(call wait release)
    string(TOUPPER ${call} switch)
    add_test(NAME depthxr_host_eye_image_${call}_failure
        COMMAND depthxr_host_eye_image_test
            "$<TARGET_FILE:DepthXRHost>"
            "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
            "${CMAKE_CURRENT_BINARY_DIR}/host_eye_image_${call}_dump"
    )
    set_tests_properties(depthxr_host_eye_image_${call}_failure PROPERTIES
        LABELS gpu
        TIMEOUT 180
        ENVIRONMENT "DEPTHXR_MOCK_FAIL_${switch}_AFTER=5"
        FAIL_REGULAR_EXPRESSION "called twice without a release;swapchain does not exist;submit_stereo_frame failed"
        SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
    )
endforeach()

# The same producer against a runtime that refuses the game's GPU, which the test program asks
# the mock for. The host can only wait and try again, and all the while it has to tell the
# add-on that it is there and why it shows nothing.
add_test(NAME depthxr_host_eye_image_headset_refused
    COMMAND depthxr_host_eye_image_test
        "$<TARGET_FILE:DepthXRHost>"
        "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
        "${CMAKE_CURRENT_BINARY_DIR}/host_eye_image_refused_dump"
        --headset-refused
)
set_tests_properties(depthxr_host_eye_image_headset_refused PROPERTIES
    LABELS gpu
    TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
)

# The same producer when the player leaves 3D from inside the headset. The host has to stay out
# until it is asked back, which the test program does the way the add-on does on F12.
add_test(NAME depthxr_host_eye_image_headset_left
    COMMAND depthxr_host_eye_image_test
        "$<TARGET_FILE:DepthXRHost>"
        "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
        "${CMAKE_CURRENT_BINARY_DIR}/host_eye_image_left_dump"
        --headset-left
)
set_tests_properties(depthxr_host_eye_image_headset_left PROPERTIES
    LABELS gpu
    TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
)

# One game right after another, with the --auto-exit the add-on starts the host with.
add_test(NAME depthxr_host_eye_image_next_game
    COMMAND depthxr_host_eye_image_test
        "$<TARGET_FILE:DepthXRHost>"
        "$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json"
        "${CMAKE_CURRENT_BINARY_DIR}/host_eye_image_next_game_dump"
        --next-game
)
set_tests_properties(depthxr_host_eye_image_next_game PROPERTIES
    LABELS gpu
    TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
)

# These five end a session that has shown a picture. OpenXR forbids destroying a swapchain while
# the GPU still works on its images, and the mock says so when the host does it.
set_property(TEST
    depthxr_host_eye_image
    depthxr_host_eye_image_wait_failure
    depthxr_host_eye_image_release_failure
    depthxr_host_eye_image_headset_left
    depthxr_host_eye_image_next_game
    APPEND PROPERTY FAIL_REGULAR_EXPRESSION "GPU still works on its images"
)

# 5. One case per scripted mock failure, each looking for the line the host prints for it. The
# host keeps running after every one of them, so the last arguments say when a run ends.
function(depthxr_add_mock_failure_test name mock_switch expected_line)
    add_test(NAME ${name}
        COMMAND "$<TARGET_FILE:DepthXRHost>"
            --backend pico_space_pro
            --eager-session
            --no-register
            --expect-runtime depthxr_mock_openxr
            ${ARGN}
    )
    set_tests_properties(${name} PROPERTIES
        LABELS gpu
        TIMEOUT 60
        ENVIRONMENT "XR_RUNTIME_JSON=$<TARGET_FILE_DIR:depthxr_mock_openxr>/depthxr_mock_openxr.json;DEPTHXR_INSTANCE=${name};${mock_switch}"
        PASS_REGULAR_EXPRESSION "${expected_line}"
        SKIP_REGULAR_EXPRESSION "an elevated process ignores XR_RUNTIME_JSON"
    )
endfunction()

depthxr_add_mock_failure_test(depthxr_host_mock_no_rgba8
    "DEPTHXR_MOCK_NO_RGBA8=1" "offers no R8G8B8A8 swapchain format"
    --timeout-sec 2)
depthxr_add_mock_failure_test(depthxr_host_mock_foreign_luid
    "DEPTHXR_MOCK_FOREIGN_LUID=1" "Headset runtime requires GPU"
    --timeout-sec 2)
depthxr_add_mock_failure_test(depthxr_host_mock_no_cylinder
    "DEPTHXR_MOCK_NO_CYLINDER=1" "runtime has no cylinder layer.*Reached target frames"
    --exit-after-frames 30 --timeout-sec 30)

# A lost session or instance may be created again. The mock takes every one away after 20
# frames, so 30 frames need a second one.
depthxr_add_mock_failure_test(depthxr_host_mock_session_loss
    "DEPTHXR_MOCK_LOSE_SESSION_AFTER=20" "OpenXR session loss pending.*Reached target frames"
    --exit-after-frames 30 --timeout-sec 30)
depthxr_add_mock_failure_test(depthxr_host_mock_instance_loss
    "DEPTHXR_MOCK_LOSE_INSTANCE_AFTER=20" "OpenXR instance loss pending.*Reached target frames"
    --exit-after-frames 30 --timeout-sec 30)

# A session that fails before it showed anything is tried again after 1.5 s, 3 s, 6 s and so on.
# At an even 1.5 s the headset would go in and out of 3D four times within this run.
depthxr_add_mock_failure_test(depthxr_host_mock_frames_refused
    "DEPTHXR_MOCK_REFUSE_FRAMES=1" "xrEndFrame failed"
    --timeout-sec 6)
set_tests_properties(depthxr_host_mock_frames_refused PROPERTIES
    FAIL_REGULAR_EXPRESSION "resetting backend.*resetting backend.*resetting backend.*resetting backend")

# EXITING is the user leaving from inside the headset, and OpenXR asks an application not to
# start again by itself after it. A host that did would be back 1.5 s after the exit.
depthxr_add_mock_failure_test(depthxr_host_mock_runtime_exit
    "DEPTHXR_MOCK_EXIT_AFTER=20" "Waiting for Return-to-3D"
    --timeout-sec 4)
set_tests_properties(depthxr_host_mock_runtime_exit PROPERTIES
    FAIL_REGULAR_EXPRESSION "runtime ended the session.*Backend '[^']*' initialized")
