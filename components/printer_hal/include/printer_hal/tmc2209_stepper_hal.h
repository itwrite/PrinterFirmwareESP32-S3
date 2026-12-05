// ============================================================================
// tmc2209_stepper_hal.h - Bounded ESP32-S3 STEP/DIR/EN output for TMC2209.
//
// Geometry, microstep, speed, acceleration and buffer macros live in
// stepper_motion_config.h. STEP high time remains 2 us.
// EN is active-low and stays disabled except during a synchronous move.
// ============================================================================
#ifndef IJPD_PRINTER_HAL_TMC2209_STEPPER_HAL_H
#define IJPD_PRINTER_HAL_TMC2209_STEPPER_HAL_H

#include <cstdint>

#include "printer_hal/stepper_hal.h"
#include "printer_hal/stepper_motion_config.h"

#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace ijpd {

class Tmc2209StepperHal final : public IStepperHal {
public:
    static constexpr uint32_t kStepsPerMm = IJPD_STEPPER_STEPS_PER_MM;
    static constexpr uint32_t kStepResolutionHz = 10000000;
    static constexpr uint32_t kStepHighUs = 2;
    static constexpr uint32_t kMaxFeedFrequencyHz = IJPD_Y_FEED_SPEED_STEPS_S;
    static constexpr uint32_t kMaxPrintScanPulses = 210u * kStepsPerMm;
    static constexpr uint32_t kMinPrintScanFrequencyHz = 320;
    static constexpr uint32_t kPrintScanFrequencyHz = IJPD_X_PRINT_SPEED_STEPS_S;
    static constexpr uint32_t kReturnFrequencyHz = IJPD_X_RETURN_SPEED_STEPS_S;
    // Y carriage travel (mode 2: paper fixed, printhead on XY gantry).
    static constexpr uint32_t kMaxYMotionPulses = 320u * kStepsPerMm;
    static constexpr uint32_t kYFeedFrequencyHz = IJPD_Y_FEED_SPEED_STEPS_S;
    static constexpr uint32_t kYReturnFrequencyHz = IJPD_Y_RETURN_SPEED_STEPS_S;
    static constexpr uint32_t kMaxYMotionFrequencyHz =
        kYReturnFrequencyHz > kYFeedFrequencyHz
            ? kYReturnFrequencyHz : kYFeedFrequencyHz;
    static constexpr uint32_t kAccelBufferPulses = IJPD_X_ACCEL_BUFFER_STEPS;
    static constexpr uint32_t kPrintRampPulses = kAccelBufferPulses;
    static constexpr uint32_t kReturnRequiredRampPulses =
        IJPD_X_RETURN_REQUIRED_RAMP_MM * kStepsPerMm;
    static constexpr uint32_t kXAccelerationMmPerSec2 = IJPD_X_ACCEL_MM_S2;
    static constexpr uint32_t kYAccelerationMmPerSec2 = IJPD_Y_ACCEL_MM_S2;
    static constexpr uint32_t kXPrintRequiredRampMm = IJPD_X_PRINT_REQUIRED_RAMP_MM;
    static constexpr uint32_t kXReturnRequiredRampMm = IJPD_X_RETURN_REQUIRED_RAMP_MM;
    static constexpr uint32_t kMaxPrintScanFrequencyHz =
        kReturnFrequencyHz > kPrintScanFrequencyHz
            ? kReturnFrequencyHz : kPrintScanFrequencyHz;
    static constexpr uint32_t kMaxDiagnosticPulses = 1600;
    static constexpr uint32_t kMinDiagnosticFrequencyHz = 500;
    static constexpr uint32_t kMaxDiagnosticFrequencyHz = 1000;

    Tmc2209StepperHal() noexcept = default;
    ~Tmc2209StepperHal() override;

    Err begin() override;
    Err feed(const FeedRequest& request, uint32_t* moved_um) override;
    Err diagnostic_pulses(StepperAxis axis, uint32_t pulses,
                          uint32_t frequency_hz, bool direction_high) override;
    Err move_for_print(StepperAxis axis, uint32_t pulses,
                       uint32_t frequency_hz, bool direction_high,
                       const volatile bool* cancel_requested) override;
    bool supports_print_motion() const override {
        return initialized_ && healthy_;
    }
    bool supports_diagnostic_pulses() const override { return initialized_ && healthy_; }
    Err stop() override;
    bool healthy() const override;
    bool diagnostic_supported() const noexcept { return supports_diagnostic_pulses(); }

private:
    struct PrintScanPayload {
        uint32_t pulses;
        uint32_t max_frequency_hz;
        uint32_t ramp_pulses;
        const volatile bool* cancel_requested;
    };

    struct AxisOutput {
        int step_gpio = -1;
        int direction_gpio = -1;
        int enable_gpio = -1;
        rmt_channel_handle_t channel = nullptr;
    };

    Err run_pulses_(StepperAxis axis, uint32_t pulses,
                    uint32_t frequency_hz, bool direction_high,
                    bool diagnostic) noexcept;
    Err run_print_scan_(StepperAxis axis, uint32_t pulses,
                        uint32_t max_frequency_hz, bool direction_high,
                        uint32_t ramp_pulses,
                        const volatile bool* cancel_requested) noexcept;
    static AxisOutput* select_axis_(StepperAxis axis, AxisOutput* x,
                                    AxisOutput* y) noexcept;
    static size_t encode_repeated_symbol_(const void* data, size_t data_size,
                                          size_t symbols_written,
                                          size_t symbols_free,
                                          rmt_symbol_word_t* symbols, bool* done,
                                          void* arg) noexcept;
    static size_t encode_print_scan_(const void* data, size_t data_size,
                                     size_t symbols_written,
                                     size_t symbols_free,
                                     rmt_symbol_word_t* symbols, bool* done,
                                     void* arg) noexcept;
    void disable_all_() noexcept;

    AxisOutput x_{4, 5, 6, nullptr};
    AxisOutput y_{7, 15, 16, nullptr};
    rmt_encoder_handle_t repeat_encoder_ = nullptr;
    // Per-axis scan encoders: the IDF simple encoder keeps internal state
    // (bytes_left), so X and Y moving concurrently each need their own
    // instance or the two channels corrupt each other's transfer progress.
    rmt_encoder_handle_t x_scan_encoder_ = nullptr;
    rmt_encoder_handle_t y_scan_encoder_ = nullptr;
    rmt_symbol_word_t repeat_symbol_{};
    // Per-axis locks: X and Y move concurrently during the final park, so
    // each axis serializes against itself only.
    SemaphoreHandle_t x_mutex_ = nullptr;
    SemaphoreHandle_t y_mutex_ = nullptr;
    volatile bool initialized_ = false;
    volatile bool active_x_ = false;
    volatile bool active_y_ = false;
    volatile bool healthy_ = true;
};

}  // namespace ijpd

#endif  // IJPD_PRINTER_HAL_TMC2209_STEPPER_HAL_H
