idf_component_register(
    SRCS
        "gb_terminal.cpp"
        "gb_model.cpp"
        "gb_net.cpp"
        "gb_voice.cpp"
        "gb_voice_clips.c"
        "gb_ui.cpp"
        "gb_text.cpp"
        "fonts/gb_font_16.c"
        "fonts/gb_font_20.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp32_s3_touch_rlcd_4_2b
        network_service
        brookesia_core
        lvgl
        nvs_flash
        esp_http_client
        espressif__cjson
        esp_timer
        esp_wifi
        lwip
        esp_hw_support
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)