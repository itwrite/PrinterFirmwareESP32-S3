// ESP-IDF native C++ API for the standalone CMYK stepper module.
#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t stepper_init() noexcept;
void request_print_stop() noexcept;
void step_x(int steps, bool direction) noexcept;
void step_y(int steps, bool direction) noexcept;
void print_one_pass(bool left_to_right) noexcept;
void print_one_color(int color_index) noexcept;
void print_cmyk() noexcept;
