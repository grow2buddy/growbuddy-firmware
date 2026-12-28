idf_component_register(
    SRCS
        "xz_app.cpp"
        "xz_app_bridge.cpp"
        "xz_ui.cpp"
        "xz_face.c"
        "xz_ptt.cpp"
        "xz_proto.c"
        "xz_ws.c"
        "xz_afe.c"
        "gb_xz_audio.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        esp32_s3_touch_rlcd_4_2b
        brookesia_core
        gb_terminal
        lvgl
        esp_timer
        espressif__cjson
        espressif__esp-sr
        lwip
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
