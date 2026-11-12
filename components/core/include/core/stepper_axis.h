// ==========================================================================
// stepper_axis.h - Logical axes shared by the test command and stepper HAL.
// ==========================================================================
#ifndef IJPD_CORE_STEPPER_AXIS_H
#define IJPD_CORE_STEPPER_AXIS_H

#include <cstdint>

namespace ijpd {

enum class StepperAxis : uint8_t {
    XCarriage = 0,
    YPaperFeed = 1,
};

}  // namespace ijpd

#endif  // IJPD_CORE_STEPPER_AXIS_H
