idf_component_register(
    SRCS
        "main.cpp"
        "GbDesktopApp.cpp"
        "home_icon.c"
    PRIV_REQUIRES
        esp32_s3_touch_rlcd_4_2b
        brookesia_core
        Photos
        Settings
        xiaozhi
        network_service
        gb_terminal
        nvs_flash
    INCLUDE_DIRS "."
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)