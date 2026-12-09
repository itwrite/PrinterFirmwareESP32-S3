// ESP-IDF 原生 C++ 示例：CMYK 分层、双向扫描的步进运动控制。
//
// 本文件提供独立驱动函数，不定义 app_main()，可由应用代码显式调用：
//   stepper_init();
//   print_cmyk();
// 外部任务/控制命令可调用 request_print_stop() 请求停止。
// 本文件不自动启动整页运动，也不包含喷头数据发送。
//
// 引脚沿用本项目已确认的接线：
//   X STEP=GPIO4, DIR=GPIO5, EN=GPIO6（EN 低有效）
//   Y STEP=GPIO7, DIR=GPIO15, EN=GPIO16（EN 低有效）
// GPIO6 已分配给 X 轴 EN，因此 Y 使用 GPIO7/15/16，避免引脚复用。
//
// 方向约定：X DIR=HIGH 向右、LOW 向左；Y DIR=HIGH 走纸前进、LOW 回退。
// A4 模拟：每个逻辑行左->右扫描、Y 前进、右->左扫描、Y 再前进；每色
// 3508 行后，Y 共前进 56,128 步，再按相反方向走回累计步数。
// 固定时序 STEP 高 5 us、低 995 us（约 1 kHz），不做加减速。

#include "esp_idf_cmyk_stepper.h"

#include "driver/gpio.h"
#include "esp_rom_sys.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace {

constexpr gpio_num_t kXStepPin = GPIO_NUM_4;
constexpr gpio_num_t kXDirPin = GPIO_NUM_5;
constexpr gpio_num_t kXEnablePin = GPIO_NUM_6;

constexpr gpio_num_t kYStepPin = GPIO_NUM_7;
constexpr gpio_num_t kYDirPin = GPIO_NUM_15;
constexpr gpio_num_t kYEnablePin = GPIO_NUM_16;

constexpr int kXStepsPerPass = 1680;
constexpr int kYStepsPerRasterLine = 8;
constexpr int kA4Rows = 3508;  // 297 mm @ 300 dpi 的逻辑高度
constexpr uint32_t kStepHighUs = 5;
constexpr uint32_t kStepLowUs = 995;

std::atomic<bool> g_abortRequested{false};
bool g_initialized = false;
std::atomic<bool> g_printRunning{false};

bool stop_requested() noexcept {
    return g_abortRequested.load(std::memory_order_relaxed);
}

void set_motors_enabled(bool enabled) noexcept {
    // TMC2209 ENN 为低有效；空闲或停止时保持禁用。
    const uint32_t level = enabled ? 0u : 1u;
    (void)gpio_set_level(kXEnablePin, level);
    (void)gpio_set_level(kYEnablePin, level);
}

void pulse_step(gpio_num_t stepPin) noexcept {
    (void)gpio_set_level(stepPin, 1);
    esp_rom_delay_us(kStepHighUs);
    (void)gpio_set_level(stepPin, 0);
    esp_rom_delay_us(kStepLowUs);
}

}  // namespace

// 初始化 STEP/DIR/EN GPIO。初始化后电机保持禁用，不会自动运动。
esp_err_t stepper_init() noexcept {
    const gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << kXStepPin) | (1ULL << kXDirPin) |
                        (1ULL << kXEnablePin) | (1ULL << kYStepPin) |
                        (1ULL << kYDirPin) | (1ULL << kYEnablePin),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t error = gpio_config(&outputs);
    if (error != ESP_OK) return error;

    (void)gpio_set_level(kXStepPin, 0);
    (void)gpio_set_level(kYStepPin, 0);
    (void)gpio_set_level(kXDirPin, 0);
    (void)gpio_set_level(kYDirPin, 0);
    set_motors_enabled(false);
    g_abortRequested.store(false, std::memory_order_relaxed);
    g_initialized = true;
    return ESP_OK;
}

// 外部任务/控制命令调用此函数请求停止。当前步脉冲结束后停止后续运动。
void request_print_stop() noexcept {
    g_abortRequested.store(true, std::memory_order_relaxed);
}

// 控制 X 轴。direction=true: DIR HIGH 向右；false: DIR LOW 向左。
void step_x(int steps, bool direction) noexcept {
    if (!g_initialized || steps <= 0) return;
    (void)gpio_set_level(kXDirPin, direction ? 1 : 0);
    esp_rom_delay_us(5);  // DIR 建立时间
    for (int i = 0; i < steps && !stop_requested(); ++i) {
        pulse_step(kXStepPin);
    }
}

// 控制 Y 轴。direction=true: DIR HIGH 走纸前进；false: DIR LOW 回退。
void step_y(int steps, bool direction) noexcept {
    if (!g_initialized || steps <= 0) return;
    (void)gpio_set_level(kYDirPin, direction ? 1 : 0);
    esp_rom_delay_us(5);  // DIR 建立时间
    for (int i = 0; i < steps && !stop_requested(); ++i) {
        pulse_step(kYStepPin);
    }
}

// 模拟打印一个方向的一行。喷头数据发送暂留空，仅控制 X 轴扫描。
// left_to_right=true 为左到右；false 为右到左。
void print_one_pass(bool left_to_right) noexcept {
    if (stop_requested()) return;
    // TODO: 在此处发送当前颜色、当前行的喷头数据。
    step_x(kXStepsPerPass, left_to_right);
}

// 打印一个颜色：每行双向扫描，每个方向扫描后 Y 前进 8 步。
// 所有行完成后，Y 反向走回 2 * 行数 * 每次进纸步数。仅正常完成时回退。
void print_one_color(int color_index) noexcept {
    static constexpr const char* kColorNames[] = {"C", "M", "Y", "K"};
    if (!g_initialized || color_index < 0 || color_index >= 4 || stop_requested()) return;

    std::printf("开始颜色 %s，逻辑行数=%d\n", kColorNames[color_index], kA4Rows);
    for (int row = 0; row < kA4Rows && !stop_requested(); ++row) {
        print_one_pass(true);   // 当前逻辑行左到右
        if (stop_requested()) break;
        step_y(kYStepsPerRasterLine, true);
        if (stop_requested()) break;

        print_one_pass(false);  // 同一逻辑行右到左
        if (stop_requested()) break;
        step_y(kYStepsPerRasterLine, true);
    }

    if (!stop_requested()) {
        step_y(2 * kA4Rows * kYStepsPerRasterLine, false);
        std::printf("颜色 %s 完成，Y 已按步数回到起点\n", kColorNames[color_index]);
    }
}

// 按 C -> M -> Y -> K 顺序执行四个颜色通道。
// 注意：整页演示会产生大量运动；必须由调用方显式触发。
void print_cmyk() noexcept {
    if (!g_initialized) return;
    bool expected = false;
    if (!g_printRunning.compare_exchange_strong(expected, true,
                                                std::memory_order_relaxed)) {
        return;
    }
    g_abortRequested.store(false, std::memory_order_relaxed);
    set_motors_enabled(true);

    for (int color = 0; color < 4 && !stop_requested(); ++color) {
        print_one_color(color);
    }

    // 正常完成或中止时都禁用驱动；中止位置未知，不自动继续回零。
    set_motors_enabled(false);
    (void)gpio_set_level(kXStepPin, 0);
    (void)gpio_set_level(kYStepPin, 0);
    g_printRunning.store(false, std::memory_order_relaxed);
}
