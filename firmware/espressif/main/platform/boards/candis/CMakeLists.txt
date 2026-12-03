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

# On this IDF revision the MSPI relock after light sleep can wait forever on
# MSPI_CAL_END, so the PSRAM PLL is retained across the sleep instead of being relocked.
#
# Measured on hardware (2026-12-03, light sleep, everything else down):
#   retained, PSRAM half sleep off : 13 mA  (sleep and wake always worked)
#   not retained                   :  5 mA  (one wake in a run hung: the board sat at
#                                            30 mA with a dark screen until the RTC
#                                            watchdog reset it, i.e. exactly this relock)
# Retention is the price of a reliable wake, not a correctness fix. The ~8 mA it costs is
# the reason CONFIG_PM_SLP_SPIRAM_HALFSLEEP_ENABLED is on: half sleep lowers the PSRAM's
# own draw without powering the PLL down, so it does not bring the relock back.
idf_build_get_property(candis_idf_version IDF_VER)
if(CONFIG_SPIRAM AND candis_idf_version MATCHES "(^|g)812f3e98ca(-dirty)?$")
    idf_component_get_property(candis_hw_support_lib esp_hw_support COMPONENT_LIB)
    idf_component_get_property(candis_hw_support_dir esp_hw_support COMPONENT_DIR)
    set_property(SOURCE "${candis_hw_support_dir}/port/esp32s31/pmu_sleep.c"
        TARGET_DIRECTORY ${candis_hw_support_lib} APPEND PROPERTY COMPILE_OPTIONS
        "-include" "${CMAKE_CURRENT_LIST_DIR}/psram_sleep_clock.h")
    set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/platform.cpp" APPEND PROPERTY COMPILE_DEFINITIONS
        MICROPIXEL_CANDIS_RETAIN_PSRAM_CLOCK=1)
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
