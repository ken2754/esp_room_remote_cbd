cmake_minimum_required(VERSION 3.16)

set(IDF_TARGET esp32s3)

if(DEFINED ENV{ESP_MATTER_PATH})
    set(ESP_MATTER_PATH "$ENV{ESP_MATTER_PATH}")
elseif(EXISTS "/home/ken/esp/esp-matter")
    set(ESP_MATTER_PATH "/home/ken/esp/esp-matter")
    set(ENV{ESP_MATTER_PATH} "${ESP_MATTER_PATH}")
else()
    message(FATAL_ERROR "Please set ESP_MATTER_PATH (e.g. source ~/esp/esp-matter/export.sh)")
endif()

set(MATTER_SDK_PATH "${ESP_MATTER_PATH}/connectedhomeip/connectedhomeip")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(EXTRA_COMPONENT_DIRS
    "${MATTER_SDK_PATH}/config/esp32/components"
    "${ESP_MATTER_PATH}/components/esp_matter"
    "${ESP_MATTER_PATH}/components/esp_matter_console"
    "${ESP_MATTER_PATH}/components/esp_matter_controller"
)

project(esp_room_remote_cbd)

idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H;-Wno-overloaded-virtual" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)

# Thread Network Commissioning Driver is not used (Wi-Fi + BLE commissioning only)
idf_build_set_property(COMPILE_OPTIONS "-D_NO_GENERIC_THREAD_NETWORK_COMMISSIONING_DRIVER_" APPEND)

# Match esp-matter controller format warning flags
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security;-Wformat=0" APPEND)
