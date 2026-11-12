idf_component_register(SRCS "app_main.cpp" INCLUDE_DIRS "." ".."
                       REQUIRES app core printer_hal)
add_compile_options(-Werror)
if(AIRPRINT_ENABLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE IJPD_AIRPRINT_ENABLED=1)
endif()
if(IJPD_STEPPER_GPIO_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE IJPD_STEPPER_GPIO_TEST_ENABLED=1)
endif()
if(IJPD_WIFI_BOOTSTRAP_ENABLED)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        IJPD_WIFI_BOOTSTRAP_ENABLED=1
        IJPD_WIFI_BOOTSTRAP_SSID=\"${IJPD_WIFI_BOOTSTRAP_SSID}\"
        IJPD_WIFI_BOOTSTRAP_PASSWORD=\"${IJPD_WIFI_BOOTSTRAP_PASSWORD}\")
endif()
