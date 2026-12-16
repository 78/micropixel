# SPDX-License-Identifier: Apache-2.0
include("${CMAKE_CURRENT_LIST_DIR}/sdk.cmake")
set(MPX_BOARD_ROOT "${MPX_ROOT}/boards/bl616cl")
set(MPX_FLASH_MIB 4)
get_filename_component(MPX_UPSTREAM "${MPX_ROOT}/../.." ABSOLUTE)
execute_process(COMMAND python3 "${MPX_ROOT}/tools/prepare_deps.py" --check
    COMMAND_ERROR_IS_FATAL ANY)

get_target_property(_crypto_definitions sdk_intf_lib INTERFACE_COMPILE_DEFINITIONS)
list(FILTER _crypto_definitions EXCLUDE REGEX "^MBEDTLS_CONFIG_FILE=")
set_property(TARGET sdk_intf_lib PROPERTY INTERFACE_COMPILE_DEFINITIONS ${_crypto_definitions})
sdk_add_compile_definitions(MBEDTLS_CONFIG_FILE="mpx_mbedtls_config.h")

set(MPX_HOST "${MPX_UPSTREAM}/firmware/espressif/main")

# Stream PNG rows directly into the final texture. Large authored atlases
# must not require a second full RGBA image during decoding.
set(MPX_PNG "${MPX_ROOT}/third_party/libpng")
set(MPX_ZLIB "${MPX_ROOT}/third_party/zlib")
set(MPX_PNG_SOURCES)
foreach(_source png pngerror pngget pngmem pngpread pngread pngrio pngrtran pngrutil pngset pngtrans)
    list(APPEND MPX_PNG_SOURCES "${MPX_PNG}/${_source}.c")
endforeach()
foreach(_source adler32 crc32 inffast inflate inftrees zutil)
    list(APPEND MPX_PNG_SOURCES "${MPX_ZLIB}/${_source}.c")
endforeach()
set_source_files_properties(${MPX_PNG_SOURCES} PROPERTIES COMPILE_DEFINITIONS
    "Z_PREFIX=1;PNG_ARM_NEON_OPT=0;PNG_POWERPC_VSX_OPT=0;PNG_INTEL_SSE_OPT=0;PNG_RISCV_RVV_OPT=0")
target_sources(app PRIVATE ${MPX_PNG_SOURCES})
sdk_add_include_directories("${MPX_PNG}" "${MPX_ZLIB}" "${MPX_ROOT}/third_party/stb")

sdk_add_link_options(-Wl,--wrap=__assert_no_args -Wl,--wrap=bflb_i2c_transfer)
sdk_add_compile_options($<$<COMPILE_LANGUAGE:C>:-std=gnu23>)
sdk_add_compile_definitions(-DCONFIG_SDH_BUS_WIDTH_1LINE -DMPX_OPUS_STACK_PSRAM=1)

configure_file("${MPX_BOARD_ROOT}/config/${MPX_BOARD}.ld.in" generated/board.ld.in @ONLY)
set(MPX_LINKER_CPP_FLAGS -DBFLB_USE_PICOLIBC=1)
execute_process(COMMAND ${CMAKE_C_COMPILER} -E -P ${MPX_LINKER_CPP_FLAGS}
    -include ${CMAKE_CURRENT_BINARY_DIR}/generated/autoconfig.h -x assembler-with-cpp
    ${CMAKE_CURRENT_BINARY_DIR}/generated/board.ld.in
    -o ${CMAKE_CURRENT_BINARY_DIR}/generated/linker.ld COMMAND_ERROR_IS_FATAL ANY)
sdk_set_linker_script("${CMAKE_CURRENT_BINARY_DIR}/generated/linker.ld")
set_property(GLOBAL PROPERTY LINKER_SCRIPT_IN "")

get_target_property(_sources liblvgl_v9 SOURCES)
list(FILTER _sources EXCLUDE REGEX "/port/lv_port_disp_(rgb|dbi|mcu)\\.c$")
set_property(TARGET liblvgl_v9 PROPERTY SOURCES ${_sources})
get_target_property(_sources app SOURCES)
list(FILTER _sources EXCLUDE REGEX "/bsp/common/touch/gt911_i2c\\.c$|/audio_player/mp3_player\\.c$")
set_property(TARGET app PROPERTY SOURCES ${_sources})

# Detect source drift instead of silently compiling an incomplete adapter.
function(mpx_replace_required needle replacement variable content)
    string(FIND "${content}" "${needle}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "Shared MicroPixel source changed; review Bouffalo substitution: ${needle}")
    endif()
    string(REPLACE "${needle}" "${replacement}" rewritten "${content}")
    set(${variable} "${rewritten}" PARENT_SCOPE)
endfunction()

# Zephyr's bare-metal libstdc++ has no std::mutex. Keep upstream pristine
# and substitute just this header with the FreeRTOS mutex implementation.
file(READ "${MPX_HOST}/runtime/bundlefs/bundlefs.hpp" _bundlefs_header)
mpx_replace_required("#include <mutex>" "#include \"micropixel_mutex.hpp\"" _bundlefs_header "${_bundlefs_header}")
mpx_replace_required("std::mutex mutex_" "BouffaloMutex mutex_" _bundlefs_header "${_bundlefs_header}")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime/bundlefs")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime/bundlefs/bundlefs.hpp" "${_bundlefs_header}")

sdk_add_include_directories(
    "${MPX_BOARD_ROOT}" "${MPX_BOARD_ROOT}/config"
    "${MPX_ROOT}/config" "${MPX_ROOT}/common" "${MPX_ROOT}/common/include"
    "${BL_SDK_BASE}/components/graphics/lvgl_v9/libs/gltf/stb_image"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${MPX_HOST}" "${MPX_UPSTREAM}/guest"
    "${BL_SDK_BASE}/bsp/common/audio_player"
    "${MPX_ROOT}/third_party/micro-opus/include"
    "${MPX_ROOT}/third_party/micro-opus/src"
    "${MPX_ROOT}/third_party/micro-ogg-demuxer/include"
    "${BL_SDK_BASE}/components/multimedia/opus/include/opus"
)
add_subdirectory("${MPX_ROOT}/common/wamr" wamr)

file(GLOB_RECURSE MPX_RUNTIME CONFIGURE_DEPENDS "${MPX_HOST}/runtime/*.cpp" "${MPX_HOST}/runtime/*.c")
list(FILTER MPX_RUNTIME EXCLUDE REGEX "/bundle/app_store\\.cpp$|/services/app_storage\\.cpp$|/resources/bitmap_decoder\\.cpp$|/wamr/watchdog\\.c$|/audio/audio_playback_service\\.cpp$")
file(READ "${MPX_HOST}/runtime/bundle/app_store.cpp" _store_source)
mpx_replace_required("#elif CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31" "#elif 1 /* Bouffalo RV32 ilp32f */" _store_source "${_store_source}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/app_store.cpp" "${_store_source}")
target_sources(app PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/app_store.cpp")
# Keep sufficient stack for the image decode resource worker.
file(READ "${MPX_HOST}/work/background_executor.cpp" _background_source)
mpx_replace_required("kTaskStackBytes = 8U * 1024U" "kTaskStackBytes = 16U * 1024U" _background_source "${_background_source}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/background_executor.cpp" "${_background_source}")
# The SDK fixed-point Opus decoder uses nested variable-length stack arrays.
# The 8 KiB upstream worker overflows during Demo Ogg playback on RV32.
file(READ "${MPX_HOST}/runtime/audio/audio_playback_service.cpp" _audio_playback_source)
mpx_replace_required("kWorkerStackBytes = 8U * 1024U" "kWorkerStackBytes = 32U * 1024U" _audio_playback_source "${_audio_playback_source}")
mpx_replace_required("    (void)xSemaphoreGive(worker_stopped_);"
    "    ESP_LOGI(kTag, \"Opus worker minimum free stack: %u bytes\", static_cast<unsigned>(uxTaskGetStackHighWaterMark2(nullptr)));\n    (void)xSemaphoreGive(worker_stopped_);"
    _audio_playback_source "${_audio_playback_source}")
mpx_replace_required("xTaskCreatePinnedToCore(WorkerEntry" "mpx_xTaskCreatePinnedToCorePsram(WorkerEntry"
    _audio_playback_source "${_audio_playback_source}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/audio_playback_service.cpp" "#include <freertos/task.h>\n${_audio_playback_source}")
file(GLOB MPX_PORT CONFIGURE_DEPENDS "${MPX_ROOT}/common/*.c" "${MPX_ROOT}/common/*.cpp" "${MPX_BOARD_ROOT}/*.c")
list(FILTER MPX_PORT EXCLUDE REGEX "/common/memory[.]c$")
target_sources(app PRIVATE
    ${MPX_RUNTIME} ${MPX_PORT}
    "${MPX_HOST}/device/device_services.cpp"
    "${MPX_HOST}/device/device_registry.cpp"
    "${MPX_HOST}/device/text.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/background_executor.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/audio_playback_service.cpp"
    "${MPX_HOST}/platform/graphics/pixel_compositor.cpp"
    "${MPX_HOST}/platform/graphics/guest_scene.cpp"
    "${MPX_HOST}/platform/graphics/app_surface_compositor.cpp"
    "${MPX_HOST}/platform/audio/audio_engine.cpp"
    "${MPX_HOST}/platform/audio/audio_mixer.cpp"
    "${MPX_HOST}/platform/lvgl/fonts/font_registry.cpp"
    "${MPX_HOST}/platform/lvgl/fonts/font_cbin_loader.cpp"
    "${MPX_HOST}/platform/lvgl/fonts/bitmap_font_rasterizer.cpp"
    "${MPX_ROOT}/third_party/micro-opus/src/ogg_opus_decoder.cpp"
    "${MPX_ROOT}/third_party/micro-opus/src/opus_header.cpp"
    "${MPX_ROOT}/third_party/micro-ogg-demuxer/src/ogg_demuxer.cpp"
)
# Use the public SDK's portable RV32IMAF/ILP32F Opus archive.
get_property(_sdk_libraries GLOBAL PROPERTY SDK_LIBS)
list(FILTER _sdk_libraries EXCLUDE REGEX "/libopus(_bl618dg)?[.]a$")
set_property(GLOBAL PROPERTY SDK_LIBS ${_sdk_libraries})
sdk_add_static_library("${BL_SDK_BASE}/components/multimedia/opus/libopus.a")
sdk_set_main_file("${MPX_ROOT}/main.c")
