idf_component_register(
    SRCS
        "src/opengnd_board_power.c"
    INCLUDE_DIRS
        "include"
        "../../hardware"
    REQUIRES
        esp_driver_gpio
        esp_hw_support
        esp_hal_wdt
        esp_timer
        esp_system
        esp_rom
        soc
        freertos
        log
    WHOLE_ARCHIVE
        TRUE
)

target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_restart_noos")
