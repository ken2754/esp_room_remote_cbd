idf_component_register(
    SRCS
        "main.c"
        "app_config.c"
        "wifi_mgr.c"
        "wifi_portal.c"
        "display_drv.c"
        "lv_jp_font.c"
        "sonos_ssdp.c"
        "sonos_xml.c"
        "sonos_soap.c"
        "artwork_mgr.c"
        "app_controller.c"
        "echonet_lite.cpp"
        "matter_controller.cpp"
        "ui_manager.c"
        "ui_now_playing.c"
        "ui_favorites.c"
        "ui_plugs.c"
        "ui_settings.c"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "." "${ESP_MATTER_PATH}/examples/common/utils"
    LDFRAGMENTS "linker.lf"
    REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_spi
        esp_driver_ledc
        esp_lcd
        mbedtls
        json
        esp_http_client
        esp_http_server
        esp_wifi
        esp_netif
        esp_event
        lwip
        nvs_flash
        esp_partition
        spi_flash
        esp_timer
        esp_matter
        esp_matter_console
        esp_matter_controller
        chip
        console
        bt
)

target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/jp_fonts.bin")
        esptool_py_flash_to_partition(flash "fonts" "${CMAKE_CURRENT_SOURCE_DIR}/jp_fonts.bin")
    endif()
endif()
