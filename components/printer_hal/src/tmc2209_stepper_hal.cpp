// tmc2209_stepper_hal.cpp - Bounded TMC2209 STEP/DIR/EN GPIO control.
#include "printer_hal/tmc2209_stepper_hal.h"

#include <climits>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_rom_sys.h"

namespace ijpd {
namespace {

Err map_error(esp_err_t error) noexcept {
    if (error == ESP_OK) return Err::OK;
    if (error == ESP_ERR_NO_MEM) return Err::OUT_OF_MEMORY;
    if (error == ESP_ERR_INVALID_ARG) return Err::INVALID_ARGUMENT;
    if (error == ESP_ERR_INVALID_STATE) return Err::HAL_NOT_CONFIGURED;
    return Err::HAL_FAULT;
}

// Integer Newton square root (encoder callbacks run in RMT context: no FP).
// Bit-halving initial guess keeps this at ~5 iterations even for 33-bit
// inputs; the naive n/2 seed needs ~25 and starves the interrupt watchdog
// at 144 kHz step rates.
uint32_t isqrt64(uint64_t n) noexcept {
    if (n < 2) return static_cast<uint32_t>(n);
    uint32_t shift = 0;
    uint64_t m = n;
    while (m != 0) { ++shift; m >>= 1; }
    uint32_t x = 1u << ((shift + 1) / 2);
    uint64_t y = (static_cast<uint64_t>(x) + n / x) / 2;
    while (y < x) {
        x = static_cast<uint32_t>(y);
        y = (x + n / x) / 2;
    }
    return x;
}

}  // namespace

Tmc2209StepperHal::~Tmc2209StepperHal() {
    (void)stop();
    if (x_.channel != nullptr) {
        (void)rmt_disable(x_.channel);
        (void)rmt_del_channel(x_.channel);
        x_.channel = nullptr;
    }
    if (y_.channel != nullptr) {
        (void)rmt_disable(y_.channel);
        (void)rmt_del_channel(y_.channel);
        y_.channel = nullptr;
    }
    if (repeat_encoder_ != nullptr) {
        (void)rmt_del_encoder(repeat_encoder_);
        repeat_encoder_ = nullptr;
    }
    if (x_scan_encoder_ != nullptr) {
        (void)rmt_del_encoder(x_scan_encoder_);
        x_scan_encoder_ = nullptr;
    }
    if (y_scan_encoder_ != nullptr) {
        (void)rmt_del_encoder(y_scan_encoder_);
        y_scan_encoder_ = nullptr;
    }
    if (x_mutex_ != nullptr) {
        vSemaphoreDelete(x_mutex_);
        x_mutex_ = nullptr;
    }
    if (y_mutex_ != nullptr) {
        vSemaphoreDelete(y_mutex_);
        y_mutex_ = nullptr;
    }
}

Tmc2209StepperHal::AxisOutput* Tmc2209StepperHal::select_axis_(
    StepperAxis axis, AxisOutput* x, AxisOutput* y) noexcept {
    switch (axis) {
        case StepperAxis::XCarriage: return x;
        case StepperAxis::YPaperFeed: return y;
    }
    return nullptr;
}

size_t Tmc2209StepperHal::encode_repeated_symbol_(
    const void* data, size_t data_size, size_t symbols_written,
    size_t symbols_free, rmt_symbol_word_t* symbols, bool* done,
    void* arg) noexcept {
    if (data == nullptr || data_size < sizeof(uint32_t) || symbols == nullptr ||
        done == nullptr || arg == nullptr) {
        if (done != nullptr) *done = true;
        return 0;
    }
    const uint32_t total_symbols = *static_cast<const uint32_t*>(data);
    if (symbols_written >= total_symbols) {
        *done = true;
        return 0;
    }
    const size_t count = (total_symbols - symbols_written < symbols_free)
        ? static_cast<size_t>(total_symbols - symbols_written) : symbols_free;
    const auto* self = static_cast<const Tmc2209StepperHal*>(arg);
    for (size_t i = 0; i < count; ++i) symbols[i] = self->repeat_symbol_;
    *done = symbols_written + count >= total_symbols;
    return count;
}

size_t Tmc2209StepperHal::encode_print_scan_(
    const void* data, size_t data_size, size_t symbols_written,
    size_t symbols_free, rmt_symbol_word_t* symbols, bool* done,
    void*) noexcept {
    if (data == nullptr || data_size < sizeof(PrintScanPayload) ||
        symbols == nullptr || done == nullptr) {
        if (done != nullptr) *done = true;
        return 0;
    }
    const auto& scan = *static_cast<const PrintScanPayload*>(data);
    if (scan.pulses == 0 || scan.max_frequency_hz == 0 ||
        symbols_written >= scan.pulses) {
        *done = true;
        return 0;
    }

    const size_t count = (scan.pulses - symbols_written < symbols_free)
        ? static_cast<size_t>(scan.pulses - symbols_written) : symbols_free;
    constexpr uint32_t kStepResolutionHz = 10000000u;
    constexpr uint32_t kStepHighTicks = 20u;
    constexpr uint32_t kStartFrequencyHz = kMinPrintScanFrequencyHz;
    const uint64_t kRampPulses = scan.ramp_pulses != 0 ? scan.ramp_pulses : 1u;
    // Constant-acceleration ramp: the step frequency squared grows linearly
    // with pulse index. A linear-in-frequency ramp spends log(n) time in the
    // slow region (0.5 s per edge at these settings); constant acceleration
    // keeps the ramp at v_max * d_ramp^-1 (~0.2 s per edge) and is what the
    // mechanical profile actually specifies.
    const uint64_t f0_sq = static_cast<uint64_t>(kStartFrequencyHz) *
                           kStartFrequencyHz;
    const uint64_t fmax_sq = static_cast<uint64_t>(scan.max_frequency_hz) *
                             scan.max_frequency_hz;
    const uint64_t ramp_span = fmax_sq > f0_sq ? fmax_sq - f0_sq : 0;
    // Hot path: the cruise region (ramp saturated) needs no per-symbol math,
    // and the ramp region multiplies a precomputed increment instead of a
    // 64-bit division per symbol. Both keep the RMT ISR well under budget
    // at 144 kHz step rates.
    const uint32_t cruise_period_ticks = isqrt64(f0_sq + ramp_span);
    const uint32_t cruise_period = kStepResolutionHz / cruise_period_ticks;
    const uint64_t ramp_increment = ramp_span / kRampPulses;
    size_t encoded = 0;
    for (; encoded < count; ++encoded) {
        if (scan.cancel_requested != nullptr && *scan.cancel_requested) break;
        const uint32_t pulse_index =
            static_cast<uint32_t>(symbols_written + encoded);
        const uint32_t pulses_remaining = scan.pulses - pulse_index - 1u;
        const uint32_t ramp_position = pulse_index < pulses_remaining
            ? pulse_index : pulses_remaining;
        const uint64_t ramp_distance = ramp_position < kRampPulses
            ? ramp_position : kRampPulses;
        uint32_t period_ticks;
        if (ramp_distance >= kRampPulses) {
            period_ticks = cruise_period;
        } else {
            const uint64_t f_sq = f0_sq + ramp_increment * ramp_distance;
            period_ticks = kStepResolutionHz / isqrt64(f_sq);
        }
        symbols[encoded] = rmt_symbol_word_t{
            .duration0 = static_cast<uint16_t>(kStepHighTicks),
            .level0 = 1,
            .duration1 = static_cast<uint16_t>(period_ticks - kStepHighTicks),
            .level1 = 0,
        };
    }
    *done = encoded < count || symbols_written + encoded >= scan.pulses;
    return encoded;
}

Err Tmc2209StepperHal::begin() {
    if (initialized_) return healthy_ ? Err::OK : Err::HAL_FAULT;
    x_mutex_ = xSemaphoreCreateMutex();
    y_mutex_ = xSemaphoreCreateMutex();
    if (x_mutex_ == nullptr || y_mutex_ == nullptr) return Err::OUT_OF_MEMORY;

    const uint64_t pin_mask = (uint64_t{1} << x_.step_gpio) |
                              (uint64_t{1} << x_.direction_gpio) |
                              (uint64_t{1} << x_.enable_gpio) |
                              (uint64_t{1} << y_.step_gpio) |
                              (uint64_t{1} << y_.direction_gpio) |
                              (uint64_t{1} << y_.enable_gpio);
    gpio_config_t gpio_configuration{};
    gpio_configuration.pin_bit_mask = pin_mask;
    gpio_configuration.mode = GPIO_MODE_OUTPUT;
    gpio_configuration.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_configuration.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_configuration.intr_type = GPIO_INTR_DISABLE;
    esp_err_t error = gpio_config(&gpio_configuration);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }

    // Keep both drivers disabled, STEP low, and DIR at the documented idle level.
    gpio_set_level(static_cast<gpio_num_t>(x_.enable_gpio), 1);
    gpio_set_level(static_cast<gpio_num_t>(y_.enable_gpio), 1);
    gpio_set_level(static_cast<gpio_num_t>(x_.step_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(y_.step_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(x_.direction_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(y_.direction_gpio), 0);

    const rmt_tx_channel_config_t x_configuration{
        .gpio_num = static_cast<gpio_num_t>(x_.step_gpio),
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = kStepResolutionHz,
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
        .intr_priority = 0,
        .flags = {},
    };
    error = rmt_new_tx_channel(&x_configuration, &x_.channel);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }

    auto y_configuration = x_configuration;
    y_configuration.gpio_num = static_cast<gpio_num_t>(y_.step_gpio);
    error = rmt_new_tx_channel(&y_configuration, &y_.channel);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }

    const rmt_simple_encoder_config_t encoder_configuration{
        .callback = encode_repeated_symbol_,
        .arg = this,
        .min_chunk_size = 64,
    };
    error = rmt_new_simple_encoder(&encoder_configuration, &repeat_encoder_);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }
    auto print_scan_encoder_configuration = encoder_configuration;
    print_scan_encoder_configuration.callback = encode_print_scan_;
    error = rmt_new_simple_encoder(&print_scan_encoder_configuration,
                                   &x_scan_encoder_);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }
    error = rmt_new_simple_encoder(&print_scan_encoder_configuration,
                                   &y_scan_encoder_);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }
    error = rmt_enable(x_.channel);
    if (error == ESP_OK) error = rmt_enable(y_.channel);
    if (error != ESP_OK) {
        healthy_ = false;
        return map_error(error);
    }
    initialized_ = true;
    healthy_ = true;
    return Err::OK;
}

Err Tmc2209StepperHal::feed(const FeedRequest& request, uint32_t* moved_um) {
    if (!initialized_ || !healthy_) return Err::HAL_NOT_CONFIGURED;
    if (request.distance_um == 0 || request.um_per_second == 0) {
        return Err::INVALID_ARGUMENT;
    }
    const uint64_t pulse_numerator =
        static_cast<uint64_t>(request.distance_um) * kStepsPerMm;
    const uint32_t pulses = static_cast<uint32_t>((pulse_numerator + 500u) / 1000u);
    if (pulses == 0) return Err::INVALID_ARGUMENT;
    const uint64_t frequency_numerator =
        static_cast<uint64_t>(request.um_per_second) * kStepsPerMm;
    // um/s * steps/mm / um_per_mm = steps/s.
    uint32_t frequency = static_cast<uint32_t>((frequency_numerator + 999u) / 1000u);
    if (frequency == 0) frequency = 1;
    // Mode 2: Y carries the printhead on a belt slide, so it may use the
    // carriage-class speed ceiling rather than the friction-feed limit.
    if (frequency > kMaxYMotionFrequencyHz) frequency = kMaxYMotionFrequencyHz;
    // Short moves (band feeds) ramp over 2 mm for snappy head steps; long
    // moves (page home) ramp over 15 mm to keep acceleration belt-friendly.
    const uint32_t ramp_pulses = pulses < 50u * kStepsPerMm
        ? 2u * kStepsPerMm : 15u * kStepsPerMm;
    // Constant-acceleration ramp (shared with the X print scan encoder):
    // a hard start at carriage speeds would stall the motor; the low-speed
    // legacy constant-rate path is kept only for diagnostics.
    const Err result = run_print_scan_(StepperAxis::YPaperFeed, pulses, frequency,
                                       request.direction_high, ramp_pulses,
                                       nullptr);
    if (result == Err::OK && moved_um != nullptr) {
        *moved_um = static_cast<uint32_t>((static_cast<uint64_t>(pulses) * 1000u +
                                           kStepsPerMm / 2u) / kStepsPerMm);
    }
    return result;
}

Err Tmc2209StepperHal::diagnostic_pulses(StepperAxis axis, uint32_t pulses,
                                         uint32_t frequency_hz,
                                         bool direction_high) {
    if (pulses == 0 || pulses > kMaxDiagnosticPulses ||
        frequency_hz < kMinDiagnosticFrequencyHz ||
        frequency_hz > kMaxDiagnosticFrequencyHz) {
        return Err::INVALID_ARGUMENT;
    }
    return run_pulses_(axis, pulses, frequency_hz, direction_high, true);
}

Err Tmc2209StepperHal::move_for_print(StepperAxis axis, uint32_t pulses,
                                      uint32_t frequency_hz, bool direction_high,
                                      const volatile bool* cancel_requested) {
    if (!initialized_ || !healthy_) return Err::HAL_NOT_CONFIGURED;
    if (pulses == 0 || pulses > kMaxPrintScanPulses ||
        frequency_hz < kMinPrintScanFrequencyHz ||
        frequency_hz > kMaxPrintScanFrequencyHz) {
        return Err::INVALID_ARGUMENT;
    }
    if (axis != StepperAxis::XCarriage) {
        return Err::INVALID_ARGUMENT;
    }
    return run_print_scan_(axis, pulses, frequency_hz, direction_high,
                           kPrintRampPulses, cancel_requested);
}

Err Tmc2209StepperHal::run_print_scan_(
    StepperAxis axis, uint32_t pulses, uint32_t max_frequency_hz,
    bool direction_high, uint32_t ramp_pulses,
    const volatile bool* cancel_requested) noexcept {
    if (!initialized_ || !healthy_ || x_mutex_ == nullptr || y_mutex_ == nullptr) {
        return Err::HAL_NOT_CONFIGURED;
    }
    AxisOutput* const output = select_axis_(axis, &x_, &y_);
    // Per-axis bounds: X prints a 210 mm carriage scan, Y moves the head
    // across the page height (mode 2: paper fixed, XY gantry).
    const bool is_x = axis == StepperAxis::XCarriage;
    const uint32_t max_pulses = is_x ? kMaxPrintScanPulses : kMaxYMotionPulses;
    const uint32_t max_frequency = is_x ? kMaxPrintScanFrequencyHz
                                        : kMaxYMotionFrequencyHz;
    if (output == nullptr || pulses == 0 ||
        pulses > max_pulses ||
        max_frequency_hz < kMinPrintScanFrequencyHz ||
        max_frequency_hz > max_frequency) {
        return Err::INVALID_ARGUMENT;
    }
    SemaphoreHandle_t* const axis_mutex = is_x ? &x_mutex_ : &y_mutex_;
    volatile bool* const axis_active = is_x ? &active_x_ : &active_y_;
    if (xSemaphoreTake(*axis_mutex, portMAX_DELAY) != pdTRUE) return Err::INTERNAL_ERROR;
    if (*axis_active) {
        (void)xSemaphoreGive(*axis_mutex);
        return Err::JOB_ALREADY_RUNNING;
    }
    *axis_active = true;

    gpio_set_level(static_cast<gpio_num_t>(output->direction_gpio), direction_high ? 1 : 0);
    esp_rom_delay_us(2);
    gpio_set_level(static_cast<gpio_num_t>(output->enable_gpio), 0);

    PrintScanPayload payload{pulses, max_frequency_hz, ramp_pulses,
                             cancel_requested};
    const rmt_transmit_config_t transmission{.loop_count = 0, .flags = {}};
    const rmt_encoder_handle_t scan_encoder =
        is_x ? x_scan_encoder_ : y_scan_encoder_;
    esp_err_t error = rmt_transmit(output->channel, scan_encoder, &payload,
                                   sizeof(payload), &transmission);
    if (error == ESP_OK) {
        const uint32_t timeout_ms = static_cast<uint32_t>(
            (static_cast<uint64_t>(pulses) * 1000u +
             kMinPrintScanFrequencyHz - 1u) /
                kMinPrintScanFrequencyHz + 1000u);
        error = rmt_tx_wait_all_done(output->channel, static_cast<int>(timeout_ms));
    }

    gpio_set_level(static_cast<gpio_num_t>(output->step_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(output->enable_gpio), 1);
    *axis_active = false;
    (void)xSemaphoreGive(*axis_mutex);
    if (error != ESP_OK) {
        healthy_ = false;
        disable_all_();
        return map_error(error);
    }
    if (cancel_requested != nullptr && *cancel_requested) return Err::JOB_CANCELLED;
    return Err::OK;
}

Err Tmc2209StepperHal::run_pulses_(StepperAxis axis, uint32_t pulses,
                                   uint32_t frequency_hz, bool direction_high,
                                   bool diagnostic) noexcept {
    if (!initialized_ || !healthy_) return Err::HAL_NOT_CONFIGURED;
    AxisOutput* const output = select_axis_(axis, &x_, &y_);
    if (output == nullptr || pulses == 0 || frequency_hz == 0 ||
        frequency_hz > kMaxFeedFrequencyHz || x_mutex_ == nullptr ||
        y_mutex_ == nullptr) {
        return Err::INVALID_ARGUMENT;
    }
    if (diagnostic && (pulses > kMaxDiagnosticPulses ||
                       frequency_hz < kMinDiagnosticFrequencyHz ||
                       frequency_hz > kMaxDiagnosticFrequencyHz)) {
        return Err::INVALID_ARGUMENT;
    }
    const bool is_x = axis == StepperAxis::XCarriage;
    SemaphoreHandle_t* const axis_mutex = is_x ? &x_mutex_ : &y_mutex_;
    volatile bool* const axis_active = is_x ? &active_x_ : &active_y_;
    if (xSemaphoreTake(*axis_mutex, portMAX_DELAY) != pdTRUE) return Err::INTERNAL_ERROR;
    if (*axis_active) {
        (void)xSemaphoreGive(*axis_mutex);
        return Err::JOB_ALREADY_RUNNING;
    }
    *axis_active = true;

    const uint32_t period_ticks = kStepResolutionHz / frequency_hz;
    const uint32_t high_ticks = kStepHighUs * kStepResolutionHz / 1000000u;
    if (period_ticks <= high_ticks || pulses > static_cast<uint32_t>(INT_MAX)) {
        *axis_active = false;
        (void)xSemaphoreGive(*axis_mutex);
        return Err::INVALID_ARGUMENT;
    }
    gpio_set_level(static_cast<gpio_num_t>(output->direction_gpio), direction_high ? 1 : 0);
    esp_rom_delay_us(2);  // TMC2209 DIR setup time margin before STEP.
    gpio_set_level(static_cast<gpio_num_t>(output->enable_gpio), 0);  // EN is active-low.

    const rmt_symbol_word_t pulse_symbol{
        .duration0 = static_cast<uint16_t>(high_ticks),
        .level0 = 1,
        .duration1 = static_cast<uint16_t>(period_ticks - high_ticks),
        .level1 = 0,
    };
    const rmt_transmit_config_t transmission{
        .loop_count = 0,
        .flags = {},
    };
    repeat_symbol_ = pulse_symbol;
    esp_err_t error = rmt_transmit(output->channel, repeat_encoder_, &pulses,
                                   sizeof(pulses), &transmission);
    if (error == ESP_OK) {
        const uint32_t timeout_ms = static_cast<uint32_t>(
            (static_cast<uint64_t>(pulses) * 1000u + frequency_hz - 1u) /
                frequency_hz + 1000u);
        error = rmt_tx_wait_all_done(output->channel, static_cast<int>(timeout_ms));
    }
    gpio_set_level(static_cast<gpio_num_t>(output->step_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(output->enable_gpio), 1);
    *axis_active = false;
    (void)xSemaphoreGive(*axis_mutex);
    if (error != ESP_OK) {
        healthy_ = false;
        disable_all_();
    }
    return map_error(error);
}

Err Tmc2209StepperHal::stop() {
    if (!initialized_) return Err::OK;
    if (x_mutex_ != nullptr && y_mutex_ != nullptr &&
        xSemaphoreTake(x_mutex_, portMAX_DELAY) == pdTRUE) {
        if (xSemaphoreTake(y_mutex_, portMAX_DELAY) == pdTRUE) {
            (void)rmt_tx_wait_all_done(x_.channel, 1000);
            (void)rmt_tx_wait_all_done(y_.channel, 1000);
            disable_all_();
            active_x_ = false;
            active_y_ = false;
            (void)xSemaphoreGive(y_mutex_);
        }
        (void)xSemaphoreGive(x_mutex_);
    }
    return Err::OK;
}

bool Tmc2209StepperHal::healthy() const {
    return initialized_ && healthy_;
}

void Tmc2209StepperHal::disable_all_() noexcept {
    gpio_set_level(static_cast<gpio_num_t>(x_.step_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(y_.step_gpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(x_.enable_gpio), 1);
    gpio_set_level(static_cast<gpio_num_t>(y_.enable_gpio), 1);
}

}  // namespace ijpd
