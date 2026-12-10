cmake_minimum_required(VERSION 3.24)

project(FyxCam VERSION 1.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "FyxCam v1 is Windows-only")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "FyxCam requires MSVC because it uses Windows SDK COM/C++-WinRT headers")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

function(fyxcam_configure_target target)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
    )
    target_compile_options(${target} PRIVATE
        /W4
        /permissive-
        /utf-8
        /EHsc
        /Zc:__cplusplus
    )
endfunction()

add_library(fyxcam_common STATIC
    src/common/src/config.cpp
    src/common/src/instance.cpp
    src/common/src/logging.cpp
    src/common/src/paths.cpp
)
fyxcam_configure_target(fyxcam_common)
target_include_directories(fyxcam_common PUBLIC src/common/include)
target_link_libraries(fyxcam_common PUBLIC shell32 ole32 advapi32)

add_library(fyxcam_transport STATIC
    src/transport/src/frame_transport.cpp
)
fyxcam_configure_target(fyxcam_transport)
target_include_directories(fyxcam_transport PUBLIC src/transport/include)
target_link_libraries(fyxcam_transport PUBLIC fyxcam_common)

add_library(fyxcam_capture STATIC
    src/capture/src/capture_session.cpp
    src/capture/src/webcam_session.cpp
)
fyxcam_configure_target(fyxcam_capture)
target_include_directories(fyxcam_capture PUBLIC src/capture/include)
target_link_libraries(fyxcam_capture PUBLIC fyxcam_common fyxcam_transport)
target_link_libraries(fyxcam_capture PRIVATE d3d11 dxgi coremessaging windowsapp mf mfplat mfreadwrite mfuuid)

add_library(fyxcam_camera STATIC
    src/camera/src/virtual_camera.cpp
)
fyxcam_configure_target(fyxcam_camera)
target_include_directories(fyxcam_camera PUBLIC src/camera/include)
target_link_libraries(fyxcam_camera PUBLIC fyxcam_common fyxcam_transport)
target_link_libraries(fyxcam_camera PRIVATE mfplat mfuuid mfsensorgroup)

add_executable(FyxCam.Controller WIN32
    src/controller/src/main.cpp
)
fyxcam_configure_target(FyxCam.Controller)
target_link_libraries(FyxCam.Controller PRIVATE fyxcam_common fyxcam_transport fyxcam_capture fyxcam_camera)
set_target_properties(FyxCam.Controller PROPERTIES OUTPUT_NAME "FyxCam.Controller")

add_executable(FyxCam.Capture
    src/capture/src/main.cpp
    src/capture/src/source_test.cpp
)
fyxcam_configure_target(FyxCam.Capture)
target_link_libraries(FyxCam.Capture PRIVATE fyxcam_common fyxcam_transport fyxcam_capture fyxcam_camera)
set_target_properties(FyxCam.Capture PROPERTIES OUTPUT_NAME "FyxCam.Capture")

add_library(FyxCam.MFSource SHARED
    src/camera/mfsource/src/dllmain.cpp
    src/camera/mfsource/src/FyxCam.MFSource.def
)
fyxcam_configure_target(FyxCam.MFSource)
target_include_directories(FyxCam.MFSource PRIVATE src/camera/include)
target_link_libraries(FyxCam.MFSource PRIVATE fyxcam_common fyxcam_transport mfplat mfuuid mfsensorgroup ksuser)
set_target_properties(FyxCam.MFSource PROPERTIES OUTPUT_NAME "FyxCam.MFSource")

add_executable(FyxCam.Install
    src/installer/src/main.cpp
)
fyxcam_configure_target(FyxCam.Install)
target_link_libraries(FyxCam.Install PRIVATE fyxcam_common)
set_target_properties(FyxCam.Install PROPERTIES OUTPUT_NAME "FyxCam.Install")

add_executable(FyxCam.CommonTests
    tests/common_tests.cpp
)
fyxcam_configure_target(FyxCam.CommonTests)
target_link_libraries(FyxCam.CommonTests PRIVATE fyxcam_common fyxcam_transport)
set_target_properties(FyxCam.CommonTests PROPERTIES OUTPUT_NAME "FyxCam.CommonTests")

enable_testing()
add_test(NAME common_tests COMMAND FyxCam.CommonTests)
