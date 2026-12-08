# app 组件 —— 应用组装层
# printer_app 依赖 ESP-IDF（esp_mac 等），仅设备侧构建；
# control_plane / device_info 为纯逻辑，同时参与主机侧测试（host_tests 按文件引用）。
if(AIRPRINT_ENABLE)
    idf_component_register(
        SRCS "src/control_plane.cpp"
             "src/device_info.cpp"
             "src/print_service.cpp"
             "src/printer_app.cpp"
        INCLUDE_DIRS "include"
        REQUIRES core platform_esp printer_hal airprint_core airprint_esp pass_strategy
    )
else()
    idf_component_register(
        SRCS "src/control_plane.cpp"
             "src/device_info.cpp"
             "src/print_service.cpp"
             "src/printer_app.cpp"
        INCLUDE_DIRS "include"
        REQUIRES core platform_esp printer_hal
    )
endif()
add_compile_options(-Werror)
if(AIRPRINT_ENABLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE IJPD_AIRPRINT_ENABLED=1)
endif()
if(IJPD_STEPPER_GPIO_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE IJPD_STEPPER_GPIO_TEST_ENABLED=1)
endif()
