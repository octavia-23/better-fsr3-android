# Copyright  © 2026 Arm Limited.
# SPDX-License-Identifier: MIT

# This tree is normally consumed via add_subdirectory() from a host project, but
# it can also be configured standalone (which is how the Android sample and the
# per-ABI CI builds drive it).
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.22)
    project(Arm_ASR LANGUAGES CXX)
endif()

include(CTest)

# Remove standalone VK backend.
# On Android the standalone backend is the whole point of the port, so default it in.
if(ANDROID)
    set(FFXM_REMOVE_BACKEND_DEFAULT OFF)
else()
    set(FFXM_REMOVE_BACKEND_DEFAULT ON)
endif()
set(FFXM_REMOVE_ARM_ASR_VK_STANDALONE_BACKEND ${FFXM_REMOVE_BACKEND_DEFAULT} CACHE BOOL "Compile away the VK standalone backend.")

# Use GLSL shaders
set(FFXM_USE_GLSL_SHADERS OFF CACHE BOOL "Use GLSL shaders instead of HLSL shaders.")

# Consume the SPIR-V blobs checked in under
# src/backends/shared/blob_accessors/prebuilt_shaders instead of invoking the
# FidelityFX shader compiler at build time. The shipped compiler binaries in
# tools/bin are Windows x86-64 executables, so this is the only option on any
# other host.
if(WIN32)
    set(FFXM_PREBUILT_SHADERS_DEFAULT OFF)
else()
    set(FFXM_PREBUILT_SHADERS_DEFAULT ON)
endif()
set(FFXM_USE_PREBUILT_SHADERS ${FFXM_PREBUILT_SHADERS_DEFAULT} CACHE BOOL "Use the checked-in prebuilt SPIR-V shader blobs instead of compiling shaders.")

if(NOT WIN32 AND NOT FFXM_USE_PREBUILT_SHADERS AND NOT FFXM_USE_GLSL_SHADERS)
    message(FATAL_ERROR
        "FFXM_USE_PREBUILT_SHADERS=OFF on non-Windows hosts requires -DFFXM_USE_GLSL_SHADERS=ON "
        "(which compiles GLSL shaders cross-platform via tools/compile_glsl_shaders.py and glslc).")
endif()

# Resolve Vulkan entry points through volk. On Android the NDK ships libvulkan.so
# in the sysroot, so the backend links it directly and volk is not needed.
if(ANDROID)
    set(FFXM_VKLOADER_VOLK_DEFAULT OFF)
else()
    set(FFXM_VKLOADER_VOLK_DEFAULT ON)
endif()
set(FFXM_VKLOADER_VOLK ${FFXM_VKLOADER_VOLK_DEFAULT} CACHE BOOL "Load Vulkan entry points through volk instead of linking the loader directly.")

if(CMAKE_GENERATOR STREQUAL "Ninja")
    set(USE_DEPFILE TRUE)
else()
    set(USE_DEPFILE FALSE)
endif()

if(WIN32)
    # Set Visual Studio version
    if(CMAKE_GENERATOR STREQUAL "Visual Studio 14 2015")
        set(FFXM_VS_VERSION 2015)
    elseif(CMAKE_GENERATOR STREQUAL "Visual Studio 15 2017")
        set(FFXM_VS_VERSION 2017)
    elseif(CMAKE_GENERATOR STREQUAL "Visual Studio 16 2019")
        set(FFXM_VS_VERSION 2019)
    elseif(CMAKE_GENERATOR STREQUAL "Visual Studio 17 2022")
        set(FFXM_VS_VERSION 2022)
    endif()

    # Add requred compile definitions
    add_compile_definitions(_UNICODE)
    add_compile_definitions(UNICODE)

    if(FFXM_VS_VERSION STREQUAL 2015 OR FFXM_VS_VERSION STREQUAL 2017)
        message(NOTICE "Forcing the SDK path for VS 2015 and VS 2017")
        set(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION "10.0.18362.0")
    endif()

    # Setup the shader compiler (Windows-only binary)
    set(FFXM_SC_EXECUTABLE ${CMAKE_CURRENT_SOURCE_DIR}/tools/bin/FidelityFX_SC.exe CACHE FILEPATH "Path to the FidelityFX shader compiler.")
endif()

# Setup common variables
set(FFXM_INCLUDE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(FFXM_SHARED_PATH ${CMAKE_CURRENT_SOURCE_DIR}/src/shared)
set(FFXM_HOST_PATH ${CMAKE_CURRENT_SOURCE_DIR}/include/host)
set(FFXM_GPU_PATH ${CMAKE_CURRENT_SOURCE_DIR}/include/gpu)
set(FFXM_COMPONENTS_PATH ${CMAKE_CURRENT_SOURCE_DIR}/src/components)
set(FFXM_HOST_BACKENDS_PATH ${FFXM_HOST_PATH}/backends)
set(FFXM_SRC_BACKENDS_PATH ${CMAKE_CURRENT_SOURCE_DIR}/src/backends)
set(FFXM_PREBUILT_SHADERS_PATH ${FFXM_SRC_BACKENDS_PATH}/shared/blob_accessors/prebuilt_shaders)

# ------------------------------------------------------
# Define common source groupings used by all effects

# Init shader sources (for easy viewing)
set(FFXM_PUBLIC_SHADER_SOURCES
    "${FFXM_GPU_PATH}/ffxm_common_types.h"
    "${FFXM_GPU_PATH}/ffxm_core.h"
    "${FFXM_GPU_PATH}/ffxm_core_cpu.h"
    "${FFXM_GPU_PATH}/ffxm_core_glsl.h"
    "${FFXM_GPU_PATH}/ffxm_core_gpu_common.h"
    "${FFXM_GPU_PATH}/ffxm_core_gpu_common_half.h"
    "${FFXM_GPU_PATH}/ffxm_core_hlsl.h"
    "${FFXM_GPU_PATH}/ffxm_core_portability.h")

# Components
if(NOT FFXM_REMOVE_ARM_ASR_VK_STANDALONE_BACKEND)
add_subdirectory(${FFXM_SRC_BACKENDS_PATH}/vk)
endif()

set(SRC "${FFXM_SHARED_PATH}/ffxm_assert.cpp")
list(APPEND SRC "${FFXM_SHARED_PATH}/ffxm_object_management.cpp")
list(APPEND SRC "${FFXM_COMPONENTS_PATH}/fsr2/ffxm_fsr2.cpp")
list(APPEND SRC "${FFXM_COMPONENTS_PATH}/fsr3upscaler/ffxm_fsr3upscaler.cpp")
list(APPEND SRC "${FFXM_COMPONENTS_PATH}/opticalflow/ffxm_opticalflow.cpp")
list(APPEND SRC "${FFXM_COMPONENTS_PATH}/frameinterpolation/ffxm_frameinterpolation.cpp")
list(APPEND SRC "${FFXM_COMPONENTS_PATH}/frameinterpolation/ffxm_frame_pacer.cpp")
list(APPEND SRC "${FFXM_COMPONENTS_PATH}/frameinterpolation/ffxm_adaptive_controller.cpp")

add_library(Arm_ASR_api ${SRC})
add_library(arm_asr::api ALIAS Arm_ASR_api)

target_include_directories(Arm_ASR_api PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<BUILD_INTERFACE:${FFXM_INCLUDE_PATH}>
    $<BUILD_INTERFACE:${FFXM_HOST_PATH}>
    $<BUILD_INTERFACE:${FFXM_GPU_PATH}>
    $<BUILD_INTERFACE:${FFXM_HOST_BACKENDS_PATH}/vk>
    $<INSTALL_INTERFACE:include>
    $<INSTALL_INTERFACE:include/host>
    $<INSTALL_INTERFACE:include/gpu>
    $<INSTALL_INTERFACE:include/host/backends/vk>)

target_compile_features(Arm_ASR_api PUBLIC cxx_std_20)

if(ANDROID)
    # ffxmAssertReport() reports through logcat.
    target_link_libraries(Arm_ASR_api PUBLIC log)
endif()

# ------------------------------------------------------
# Tests
if(BUILD_TESTING)
    add_executable(test_milestone2 tests/test_milestone2.cpp)
    target_link_libraries(test_milestone2 PRIVATE Arm_ASR_api)
    if(NOT FFXM_REMOVE_ARM_ASR_VK_STANDALONE_BACKEND)
        target_link_libraries(test_milestone2 PRIVATE Arm_ASR_backend)
        target_compile_definitions(test_milestone2 PRIVATE FFXM_HAS_VK_BACKEND=1)
        target_compile_definitions(test_milestone2 PRIVATE FFXM_ENABLE_TEST_HOOKS=1)
    else()
        target_sources(test_milestone2 PRIVATE
            src/backends/shared/ffxm_shader_blobs.cpp
            src/backends/shared/blob_accessors/ffxm_fsr3upscaler_shaderblobs.cpp
            src/backends/shared/blob_accessors/ffxm_fsr2_shaderblobs.cpp
            src/backends/shared/blob_accessors/ffxm_opticalflow_shaderblobs.cpp
            src/backends/shared/blob_accessors/ffxm_frameinterpolation_shaderblobs.cpp)
        target_include_directories(test_milestone2 PRIVATE
            src/backends/shared
            src/backends/shared/blob_accessors/prebuilt_shaders
            src/components)
        target_compile_definitions(test_milestone2 PRIVATE FFXM_FSR=1)
    endif()
    target_compile_definitions(test_milestone2 PRIVATE FFXM_VK_CONTEXT_TESTING=1)
    target_sources(test_milestone2 PRIVATE
        samples/android/app/src/main/cpp/vk_context.cpp)
    target_include_directories(test_milestone2 PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/samples/common
        ${CMAKE_CURRENT_SOURCE_DIR}/samples/android/app/src/main/cpp
        ${FFXM_INCLUDE_PATH}
        ${FFXM_HOST_PATH}
        ${FFXM_GPU_PATH}
        ${FFXM_HOST_BACKENDS_PATH}/vk
        ${FFXM_VULKAN_PATH})
    target_compile_features(test_milestone2 PRIVATE cxx_std_20)
    if(ANDROID)
        target_link_libraries(test_milestone2 PRIVATE log)
    endif()
    add_test(NAME test_milestone2 COMMAND test_milestone2)

    add_executable(test_image_quality tests/test_image_quality.cpp)
    target_link_libraries(test_image_quality PRIVATE Arm_ASR_api)
    if(NOT FFXM_REMOVE_ARM_ASR_VK_STANDALONE_BACKEND)
        target_link_libraries(test_image_quality PRIVATE Arm_ASR_backend)
        target_compile_definitions(test_image_quality PRIVATE FFXM_HAS_VK_BACKEND=1)
    else()
        target_sources(test_image_quality PRIVATE
            src/backends/shared/ffxm_shader_blobs.cpp
            src/backends/shared/blob_accessors/ffxm_fsr3upscaler_shaderblobs.cpp
            src/backends/shared/blob_accessors/ffxm_fsr2_shaderblobs.cpp
            src/backends/shared/blob_accessors/ffxm_opticalflow_shaderblobs.cpp
            src/backends/shared/blob_accessors/ffxm_frameinterpolation_shaderblobs.cpp)
        target_include_directories(test_image_quality PRIVATE
            src/backends/shared
            src/backends/shared/blob_accessors/prebuilt_shaders
            src/components)
        target_compile_definitions(test_image_quality PRIVATE FFXM_FSR=1)
    endif()
    target_include_directories(test_image_quality PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/samples/common
        ${FFXM_INCLUDE_PATH}
        ${FFXM_HOST_PATH}
        ${FFXM_GPU_PATH}
        ${FFXM_HOST_BACKENDS_PATH}/vk
        ${FFXM_VULKAN_PATH})
    target_compile_features(test_image_quality PRIVATE cxx_std_20)
    if(ANDROID)
        target_link_libraries(test_image_quality PRIVATE log)
    elseif(UNIX)
        target_link_libraries(test_image_quality PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME test_image_quality COMMAND test_image_quality)
    add_test(NAME test_image_performance COMMAND test_image_quality performance)
    add_test(NAME test_image_spd_quads COMMAND test_image_quality performance quads)
    add_test(NAME test_frame_generation COMMAND test_image_quality framegen)
    add_test(NAME test_hdr_upscaling COMMAND test_image_quality hdr)
    add_test(NAME test_dynamic_resolution COMMAND test_image_quality dynres)
    add_test(NAME test_reactive_mask COMMAND test_image_quality reactive)
    add_test(NAME test_multi_frame_gen COMMAND test_image_quality mfg)
    add_test(NAME test_mfg_stress COMMAND test_image_quality mfgstress)
    set_tests_properties(test_image_quality test_image_performance test_image_spd_quads test_frame_generation
                         test_hdr_upscaling test_dynamic_resolution test_reactive_mask test_multi_frame_gen test_mfg_stress
                         PROPERTIES SKIP_RETURN_CODE 77)
endif()

# ------------------------------------------------------
# Consumer Packaging (install() / export() / find_package(ArmASR))
option(FFXM_INSTALL "Generate CMake install and export targets for ArmASR." ${PROJECT_IS_TOP_LEVEL})
if(FFXM_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    set(_arm_asr_export_targets Arm_ASR_api)
    set_target_properties(Arm_ASR_api PROPERTIES EXPORT_NAME api)
    if(TARGET Arm_ASR_backend)
        set_target_properties(Arm_ASR_backend PROPERTIES EXPORT_NAME backend)
        list(APPEND _arm_asr_export_targets Arm_ASR_backend)
    endif()

    install(TARGETS ${_arm_asr_export_targets}
        EXPORT ArmASRTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

    install(DIRECTORY ${FFXM_INCLUDE_PATH}/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

    install(EXPORT ArmASRTargets
        FILE ArmASRTargets.cmake
        NAMESPACE arm_asr::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ArmASR)

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ArmASRConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/ArmASRConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ArmASR)

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/ArmASRConfigVersion.cmake
        VERSION 3.1.4
        COMPATIBILITY SameMajorVersion)

    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/ArmASRConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/ArmASRConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ArmASR)
endif()

