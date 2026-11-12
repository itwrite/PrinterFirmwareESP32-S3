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
    if (print_scan_encoder_ != nullptr) {
        (void)rmt_del_encoder(print_scan_encoder_);
        print_scan_encoder_ = nullptr;
    }
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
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
    constexpr uint32_t kRampPulses = kPrintRampPulses;
    size_t encoded = 0;
    for (; encoded < count; ++encoded) {
        if (scan.cancel_requested != nullptr && *scan.cancel_requested) break;
        const uint32_t pulse_index =
            static_cast<uint32_t>(symbols_written + encoded);
        const uint32_t pulses_remaining = scan.pulses - pulse_index - 1u;
        const uint32_t ramp_position = pulse_index < pulses_remaining
            ? pulse_index : pulses_remaining;
        const uint32_t ramp_distance = ramp_position < kRampPulses
            ? ramp_position : kRampPulses;
        const uint32_t frequency_hz = kStartFrequencyHz +
            static_cast<uint32_t>((static_cast<uint64_t>(ramp_distance) *
                                   (scan.max_frequency_hz - kStartFrequencyHz)) /
                                  kRampPulses);
        const uint32_t period_ticks = kStepResolutionHz / frequency_hz;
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
    mutex_ = xSemaphoreCreateMutex();
    if (mutex_ == nullptr) return Err::OUT_OF_MEMORY;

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
                                   &print_scan_encoder_);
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
    if (frequency > kMaxFeedFrequencyHz) frequency = kMaxFeedFrequencyHz;
    const Err result = run_pulses_(StepperAxis::YPaperFeed, pulses, frequency, true, false);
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
                           cancel_requested);
}

Err Tmc2209StepperHal::run_print_scan_(
    StepperAxis axis, uint32_t pulses, uint32_t max_frequency_hz,
    bool direction_high, const volatile bool* cancel_requested) noexcept {
    if (!initialized_ || !healthy_ || mutex_ == nullptr) return Err::HAL_NOT_CONFIGURED;
    AxisOutput* const output = select_axis_(axis, &x_, &y_);
    if (output == nullptr || axis != StepperAxis::XCarriage || pulses == 0 ||
        pulses > kMaxPrintScanPulses ||
        max_frequency_hz < kMinPrintScanFrequencyHz ||
        max_frequency_hz > kMaxPrintScanFrequencyHz) {
        return Err::INVALID_ARGUMENT;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) return Err::INTERNAL_ERROR;
    if (active_) {
        (void)xSemaphoreGive(mutex_);
        return Err::JOB_ALREADY_RUNNING;
    }
    active_ = true;

    gpio_set_level(static_cast<gpio_num_t>(output->direction_gpio), direction_high ? 1 : 0);
    esp_rom_delay_us(2);
    gpio_set_level(static_cast<gpio_num_t>(output->enable_gpio), 0);

    PrintScanPayload payload{pulses, max_frequency_hz, cancel_requested};
    const rmt_transmit_config_t transmission{.loop_count = 0, .flags = {}};
    esp_err_t error = rmt_transmit(output->channel, print_scan_encoder_, &payload,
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
    active_ = false;
    (void)xSemaphoreGive(mutex_);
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
        frequency_hz > kMaxFeedFrequencyHz || mutex_ == nullptr) {
        return Err::INVALID_ARGUMENT;
    }
    if (diagnostic && (pulses > kMaxDiagnosticPulses ||
                       frequency_hz < kMinDiagnosticFrequencyHz ||
                       frequency_hz > kMaxDiagnosticFrequencyHz)) {
        return Err::INVALID_ARGUMENT;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) return Err::INTERNAL_ERROR;
    if (active_) {
        (void)xSemaphoreGive(mutex_);
        return Err::JOB_ALREADY_RUNNING;
    }
    active_ = true;

    const uint32_t period_ticks = kStepResolutionHz / frequency_hz;
    const uint32_t high_ticks = kStepHighUs * kStepResolutionHz / 1000000u;
    if (period_ticks <= high_ticks || pulses > static_cast<uint32_t>(INT_MAX)) {
        active_ = false;
        (void)xSemaphoreGive(mutex_);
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
    active_ = false;
    (void)xSemaphoreGive(mutex_);
    if (error != ESP_OK) {
        healthy_ = false;
        disable_all_();
    }
    return map_error(error);
}

Err Tmc2209StepperHal::stop() {
    if (!initialized_) return Err::OK;
    if (mutex_ != nullptr && xSemaphoreTake(mutex_, portMAX_DELAY) == pdTRUE) {
        (void)rmt_tx_wait_all_done(x_.channel, 1000);
        (void)rmt_tx_wait_all_done(y_.channel, 1000);
        disable_all_();
        active_ = false;
        (void)xSemaphoreGive(mutex_);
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
