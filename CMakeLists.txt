cmake_minimum_required(VERSION 3.24)

project(FyxCams VERSION 1.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "FyxCam v1 is Windows-only")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "FyxCam requires MSVC because it uses Windows SDK COM/C++-WinRT headers")
endif()
enable_language(RC)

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
        "$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8;/EHsc;/Zc:__cplusplus>"
    )
endfunction()

add_library(fyxcam_common STATIC
    src/common/src/adaptive_quality.cpp
    src/common/src/config.cpp
    src/common/src/instance.cpp
    src/common/src/logging.cpp
    src/common/src/nv12_conversion.cpp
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

add_executable(FyxCams.Controller WIN32
    src/controller/src/main.cpp
    src/controller/src/source_picker.cpp
    src/controller/resources/controller.rc
)
set_source_files_properties(src/controller/resources/controller.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/controller/resources/fyx-optical.ico")
fyxcam_configure_target(FyxCams.Controller)
target_compile_definitions(FyxCams.Controller PRIVATE FYXCAMS_VERSION=L"${PROJECT_VERSION}")
target_link_libraries(FyxCams.Controller PRIVATE fyxcam_common fyxcam_transport fyxcam_capture fyxcam_camera comctl32 dwmapi uxtheme)
set_target_properties(FyxCams.Controller PROPERTIES OUTPUT_NAME "FyxCams.Controller")

add_executable(FyxCams.Capture
    src/capture/src/main.cpp
    src/capture/src/source_test.cpp
)
fyxcam_configure_target(FyxCams.Capture)
target_link_libraries(FyxCams.Capture PRIVATE fyxcam_common fyxcam_transport fyxcam_capture fyxcam_camera)
set_target_properties(FyxCams.Capture PROPERTIES OUTPUT_NAME "FyxCams.Capture")

add_library(FyxCams.MFSource SHARED
    src/camera/mfsource/src/dllmain.cpp
    src/camera/mfsource/src/FyxCams.MFSource.def
)
fyxcam_configure_target(FyxCams.MFSource)
target_include_directories(FyxCams.MFSource PRIVATE src/camera/include)
target_link_libraries(FyxCams.MFSource PRIVATE fyxcam_common fyxcam_transport mfplat mfuuid mfsensorgroup ksuser)
set_target_properties(FyxCams.MFSource PROPERTIES OUTPUT_NAME "FyxCams.MFSource")

add_executable(FyxCams.Install
    src/installer/src/main.cpp
)
fyxcam_configure_target(FyxCams.Install)
target_link_libraries(FyxCams.Install PRIVATE fyxcam_common)
set_target_properties(FyxCams.Install PROPERTIES OUTPUT_NAME "FyxCams.Install")

add_executable(FyxCams.CommonTests
    tests/common_tests.cpp
)
fyxcam_configure_target(FyxCams.CommonTests)
target_link_libraries(FyxCams.CommonTests PRIVATE fyxcam_common fyxcam_transport)
set_target_properties(FyxCams.CommonTests PROPERTIES OUTPUT_NAME "FyxCams.CommonTests")

enable_testing()
add_test(NAME common_tests COMMAND FyxCams.CommonTests)
