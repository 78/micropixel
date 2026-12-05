# Board wiring, power sequencing and the board's own device drivers. Shared transports,
# renderers and sensor drivers are listed explicitly, so this board never compiles
# another board's hardware set.
list(APPEND micropixel_sources
    "platform/boards/candis/platform.cpp"
    "platform/boards/candis/battery_peripheral.cpp"
    "platform/boards/candis/display/display_pipeline.cpp"
    "platform/boards/candis/display/panel_transport.cpp"
    "platform/boards/candis/dock.cpp"
    "platform/boards/candis/haptic_actuator.cpp"
    "platform/boards/candis/i2s_audio_sink.cpp"
    "platform/boards/candis/pmic.cpp"
    "platform/boards/candis/power_key.cpp"
    "platform/boards/candis/presentation.cpp"
    "platform/boards/candis/rtc_clock.cpp"
    "platform/boards/candis/sd_card.cpp"
    "platform/boards/candis/sensor_peripheral.cpp"
    "platform/boards/candis/touch_input.cpp"
    "platform/boards/candis/usb_cdc_console.cpp"
    # Shared device drivers and transports this board uses.
    "platform/drivers/power/tg28_esp.cpp"
    "platform/drivers/rtc/rx8130.cpp"
    "platform/drivers/sensors/bmi270.cpp"
    "platform/sensors/polled_vector_sensor_peripheral.cpp"
    "platform/storage/sector_block_storage.cpp"
    "platform/transports/development_display_control.cpp"
    "platform/transports/tinyusb_cdc_local_control.cpp"
)
# Rails, boot order and the charge policy belong to this board; the TG28 register
# driver is the shared one under platform/drivers/power.
list(APPEND micropixel_requires
    espressif__esp_lcd_touch_cst9220
    bosch_sensorapi
    esp_driver_gpio
    esp_driver_i2c
    esp_driver_i2s
    esp_driver_ledc
    esp_driver_sdmmc
    esp_driver_spi
    esp_driver_uart
    esp_lcd
    esp_pm
    esp_timer
    sdmmc
)

# Register the private HAL dependency after main's component target exists.
cmake_language(DEFER CALL target_link_libraries ${COMPONENT_LIB} PRIVATE idf::esp_hal_wdt)

# This IDF revision can stall while recalibrating the PSRAM PLL on wake.
# Apply the XTAL/MPLL retention workaround only to this board and revision.
idf_build_get_property(candis_idf_version IDF_VER)
# IDF_VER carries the abbreviated object name, and its length depends on how the tree was
# cloned: 812f3e98ca from a full clone, 812f3e98 from a shallow one, and seven digits when git
# is asked for the shortest unique prefix. The first seven are matched, so that every form
# enables the workaround instead of one silently dropping it.
if(CONFIG_SPIRAM AND candis_idf_version MATCHES "(^|g)812f3e9[0-9a-f]*(-dirty)?$")
    idf_component_get_property(candis_hw_support_lib esp_hw_support COMPONENT_LIB)
    idf_component_get_property(candis_hw_support_dir esp_hw_support COMPONENT_DIR)
    set_property(SOURCE "${candis_hw_support_dir}/port/esp32s31/pmu_sleep.c"
        TARGET_DIRECTORY ${candis_hw_support_lib} APPEND PROPERTY COMPILE_OPTIONS
        "-include" "${CMAKE_CURRENT_LIST_DIR}/psram_sleep_clock.h")
    set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/platform.cpp" APPEND PROPERTY COMPILE_DEFINITIONS
        MICROPIXEL_CANDIS_RETAIN_PSRAM_CLOCK=1)
endif()

# The pinned 1.6.2 client force-deletes its worker on a timed-out join.
# Limit the adapter to its client sources; other FreeRTOS and VFS callers keep
# their normal wait semantics. Handshake cleanup also runs while the board is awake.
if(CONFIG_MICROPIXEL_REMOTE_CONTROL_AGENT)
    list(APPEND micropixel_sources "platform/boards/candis/http3_stop.cpp")
    idf_component_get_property(http3_lib 78__esp-http3 COMPONENT_LIB)
    # The client archive uses these board hooks even when the sleep entry has
    # no reference to Http3StopMutex. Pull their object from the main archive.
    target_link_options(${http3_lib} INTERFACE "LINKER:-u,candis_http3_wait_bits")
    idf_component_get_property(http3_dir 78__esp-http3 COMPONENT_DIR)
    # Keep the managed sources pristine. The event loop must be able to acquire
    # the connection mutex while the owner joins it after a failed handshake.
    set(upstream_client "${http3_dir}/src/client/http3_async_client.cc")
    set(patch_dir "${CMAKE_CURRENT_BINARY_DIR}/candis_http3")
    set(handshake_patch "${CMAKE_CURRENT_LIST_DIR}/http3_handshake.patch")
    configure_file("${upstream_client}" "${patch_dir}/http3_async_client.cc" COPYONLY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${handshake_patch}")
    find_package(Git REQUIRED)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
                            "${GIT_EXECUTABLE}" apply --no-index -- "${handshake_patch}"
                    WORKING_DIRECTORY "${patch_dir}" COMMAND_ERROR_IS_FATAL ANY)
    get_target_property(http3_sources ${http3_lib} SOURCES)
    list(REMOVE_ITEM http3_sources "${upstream_client}")
    set_property(TARGET ${http3_lib} PROPERTY SOURCES "${http3_sources};${patch_dir}/http3_async_client.cc")
    set(candis_http3_units "${patch_dir}/http3_async_client.cc"
                           "${http3_dir}/src/client/http3_async_scheduler.cc")
    set_property(SOURCE ${candis_http3_units} TARGET_DIRECTORY ${http3_lib} APPEND PROPERTY
        COMPILE_OPTIONS "-include" "${CMAKE_CURRENT_LIST_DIR}/http3_stop_hooks.h")
endif()

idf_component_get_property(candis_lvgl_lib lvgl__lvgl COMPONENT_LIB)
if(CONFIG_LV_USE_PPA)
    # The decoder includes LVGL private headers that expose driver/ppa.h when PPA is enabled.
    target_link_libraries(${candis_lvgl_lib} INTERFACE idf::esp_driver_ppa)
endif()

if(NOT CONFIG_LV_ATTRIBUTE_FAST_MEM_USE_IRAM)
    # Keep the RGB565 software blending used by this panel in instruction RAM.
    # Use the same section name on declarations and definitions in this file.
    idf_component_get_property(candis_lvgl_dir lvgl__lvgl COMPONENT_DIR)
    set_property(SOURCE "${candis_lvgl_dir}/src/draw/sw/blend/lv_draw_sw_blend_to_rgb565.c"
        TARGET_DIRECTORY ${candis_lvgl_lib} APPEND PROPERTY COMPILE_DEFINITIONS
        "LV_ATTRIBUTE_FAST_MEM=__attribute__((section(\".iram1.candis_rgb565\")))")
endif()
