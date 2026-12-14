list(APPEND micropixel_sources
    "platform/boards/wio_tracker_l2/battery_peripheral.cpp"
    "platform/boards/wio_tracker_l2/board_hardware.cpp"
    "platform/boards/wio_tracker_l2/display_hardware.cpp"
    "platform/boards/wio_tracker_l2/i2s_audio_sink.cpp"
    "platform/boards/wio_tracker_l2/platform.cpp"
    # The Host UI binds a device::Input, so the touch adapter is linked with
    # the board that drives it; the BOOT key rides the same input layer.
    "platform/input/esp_lcd_touch_input.cpp"
    "platform/input/gpio_key_input.cpp"
    "platform/transports/development_display_control.cpp"
    "platform/transports/usb_serial_jtag_local_control.cpp"
)

list(APPEND micropixel_requires
    espressif__esp_lcd_touch_gt911
    espressif__esp_lcd_nv3031b
)
