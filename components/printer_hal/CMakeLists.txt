# printer_hal 组件 —— 硬件抽象接口 + Mock 实现（纯 C++，设备/主机可编译）
# 真实喷头/走纸驱动在 Phase 7 依据硬件官方资料实现（当前仅有 Mock）。
set(PRINTER_HAL_SRCS
    "src/printhead_hal_mock.cpp"
    "src/ricoh_mh5440_mock_hal.cpp"
    "src/stepper_hal_mock.cpp"
)
set(PRINTER_HAL_REQUIRES core esp_driver_gpio esp_driver_rmt esp_rom freertos)
if(IJPD_STEPPER_GPIO_TEST)
    list(APPEND PRINTER_HAL_SRCS "src/tmc2209_stepper_hal.cpp")
endif()

idf_component_register(
    SRCS ${PRINTER_HAL_SRCS}
    INCLUDE_DIRS "include"
    REQUIRES ${PRINTER_HAL_REQUIRES}
)
add_compile_options(-Werror)
