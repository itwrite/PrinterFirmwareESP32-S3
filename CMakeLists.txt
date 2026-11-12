
cmake_minimum_required(VERSION 3.16)

# AirPrint is enabled in the standard firmware image. Set
# -DAIRPRINT_ENABLE=OFF to exclude the IPP core and ESP-IDF transport.
option(AIRPRINT_ENABLE "Include the AirPrint IPP components" ON)
option(IJPD_STEPPER_GPIO_TEST "Enable bounded TMC2209 GPIO pulse test" OFF)
option(IJPD_FORCE_WIFI_PORTAL "Start the SoftAP provisioning portal on boot" OFF)
set(IJPD_WIFI_BOOTSTRAP_SSID "" CACHE STRING "One-time Wi-Fi bootstrap SSID")
set(IJPD_WIFI_BOOTSTRAP_PASSWORD "" CACHE STRING "One-time Wi-Fi bootstrap password")
if(NOT IJPD_WIFI_BOOTSTRAP_SSID STREQUAL "")
    set(IJPD_WIFI_BOOTSTRAP_ENABLED ON)
else()
    set(IJPD_WIFI_BOOTSTRAP_ENABLED OFF)
endif()
if(NOT AIRPRINT_ENABLE)
    set(EXCLUDE_COMPONENTS "airprint_core;airprint_esp" CACHE STRING
        "ESP-IDF components excluded from the default build" FORCE)
elseif(EXCLUDE_COMPONENTS STREQUAL "airprint_core;airprint_esp" OR
       EXCLUDE_COMPONENTS STREQUAL "airprint_core")
    unset(EXCLUDE_COMPONENTS CACHE)
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(AIRPRINT_ENABLE "${AIRPRINT_ENABLE}")
project(ijpd_printer)
