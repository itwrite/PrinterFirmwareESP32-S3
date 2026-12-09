// Adjustable mock motion geometry and speed profile for logic-analyzer tuning.
#ifndef IJPD_PRINTER_HAL_STEPPER_MOTION_CONFIG_H
#define IJPD_PRINTER_HAL_STEPPER_MOTION_CONFIG_H

// GT2 belt: 2 mm pitch x 20-tooth pulley = 40 mm travel per revolution.
#ifndef IJPD_STEPPER_FULL_STEPS_PER_REV
#define IJPD_STEPPER_FULL_STEPS_PER_REV 200u
#endif
#ifndef IJPD_STEPPER_MICROSTEPS
#define IJPD_STEPPER_MICROSTEPS 8u
#endif
#ifndef IJPD_X_PULLEY_TEETH
#define IJPD_X_PULLEY_TEETH 20u
#endif
#ifndef IJPD_X_BELT_PITCH_UM
#define IJPD_X_BELT_PITCH_UM 2000u
#endif
#define IJPD_X_LEAD_UM_PER_REV (IJPD_X_PULLEY_TEETH * IJPD_X_BELT_PITCH_UM)
#define IJPD_STEPPER_STEPS_PER_REV \
    (IJPD_STEPPER_FULL_STEPS_PER_REV * IJPD_STEPPER_MICROSTEPS)
#define IJPD_STEPPER_STEPS_PER_MM \
    ((IJPD_STEPPER_STEPS_PER_REV * 1000u + IJPD_X_LEAD_UM_PER_REV / 2u) / \
     IJPD_X_LEAD_UM_PER_REV)

// Productive X scan: configurable from 150 to 350 mm/s.
#ifndef IJPD_X_PRINT_SPEED_MM_S
#define IJPD_X_PRINT_SPEED_MM_S 200u
#endif
#if IJPD_X_PRINT_SPEED_MM_S < 150u || IJPD_X_PRINT_SPEED_MM_S > 350u
#error "IJPD_X_PRINT_SPEED_MM_S must be in the range 150..350 mm/s"
#endif
// Physical X travel per scan: A5 width (148mm) per current bed limit.
#ifndef IJPD_X_PRINT_TRAVEL_MM
#define IJPD_X_PRINT_TRAVEL_MM 148u
#endif
#ifndef IJPD_X_RETURN_SPEED_MM_S
#define IJPD_X_RETURN_SPEED_MM_S 200u
#endif
#ifndef IJPD_X_ACCEL_MM_S2
#define IJPD_X_ACCEL_MM_S2 3000u
#endif
#ifndef IJPD_X_ACCEL_BUFFER_MM
#define IJPD_X_ACCEL_BUFFER_MM 20u
#endif
#define IJPD_X_PRINT_SPEED_STEPS_S \
    (IJPD_X_PRINT_SPEED_MM_S * IJPD_STEPPER_STEPS_PER_MM)
#define IJPD_X_RETURN_SPEED_STEPS_S \
    (IJPD_X_RETURN_SPEED_MM_S * IJPD_STEPPER_STEPS_PER_MM)
#define IJPD_X_PRINT_STEP_PERIOD_NS \
    (1000000000u / IJPD_X_PRINT_SPEED_STEPS_S)
#define IJPD_X_RETURN_STEP_PERIOD_NS \
    (1000000000u / IJPD_X_RETURN_SPEED_STEPS_S)
#define IJPD_X_ACCEL_BUFFER_STEPS \
    (IJPD_X_ACCEL_BUFFER_MM * IJPD_STEPPER_STEPS_PER_MM)
// Kinematic distances ceil(v^2 / 2a); the requested 450 mm/s return needs
// about 34 mm to decelerate at 3000 mm/s^2, more than the configured 20 mm buffer.
#define IJPD_X_PRINT_REQUIRED_RAMP_MM \
    ((IJPD_X_PRINT_SPEED_MM_S * IJPD_X_PRINT_SPEED_MM_S + \
      2u * IJPD_X_ACCEL_MM_S2 - 1u) / (2u * IJPD_X_ACCEL_MM_S2))
#define IJPD_X_RETURN_REQUIRED_RAMP_MM \
    ((IJPD_X_RETURN_SPEED_MM_S * IJPD_X_RETURN_SPEED_MM_S + \
      2u * IJPD_X_ACCEL_MM_S2 - 1u) / (2u * IJPD_X_ACCEL_MM_S2))
// Y axis motion profile. Mode 2 kinematics: the paper stays fixed and the
// printhead rides both X and Y carriages, so Y is a belt-driven slide with
// the same class of capability as X (not a friction feed roller).
#ifndef IJPD_Y_FEED_SPEED_MM_S
#define IJPD_Y_FEED_SPEED_MM_S 100u
#endif
#ifndef IJPD_Y_RETURN_SPEED_MM_S
#define IJPD_Y_RETURN_SPEED_MM_S 120u
#endif
#ifndef IJPD_Y_ACCEL_MM_S2
#define IJPD_Y_ACCEL_MM_S2 1000u
#endif
// Y travel calibration: measured homing drift was -0.5mm per 137mm pass
// (-0.36%). Applied as a ratio to every Y move so feed steps and the
// final home cancel out. Tune by re-running the single-plane calibration.
#ifndef IJPD_Y_TRAVEL_COMPENSATION_PPM
#define IJPD_Y_TRAVEL_COMPENSATION_PPM (-3600)
#endif
// Homing offset note (hardware fix pending): every color's return-to-top
// lands on the SAME offset (-2.4mm measured, highly repeatable) — so
// CMYK registration is exact and printing is unaffected; the absolute
// origin offset is absorbed by operator homing. Software compensation
// attempts (-2400/+2400) both introduced cumulative drift (worse) and
// were reverted. Root fix = Y origin limit switch (hardware).
#ifndef IJPD_Y_HOME_LOSTSTEP_COMP_UM
#define IJPD_Y_HOME_LOSTSTEP_COMP_UM 0
#endif
// ---- 传动比标定补偿(方向修正版,2026-12-09) ----
// 物理模型(实测反推):X 每 band 空程过冲 ~0.69mm(累计越过 0 负侧);
// Y 回零欠走 ~0.8mm(回不到位停在 + 侧)。补偿=反向修正:
// X 空程指令缩短 700um/band;Y 回零指令加长 800um。
#ifndef IJPD_X_RETURN_COMP_UM
#define IJPD_X_RETURN_COMP_UM (-10)
#endif
#ifndef IJPD_Y_HOME_COMP_UM
#define IJPD_Y_HOME_COMP_UM 450
#endif
#define IJPD_Y_FEED_SPEED_STEPS_S \
    (IJPD_Y_FEED_SPEED_MM_S * IJPD_STEPPER_STEPS_PER_MM)
#define IJPD_Y_RETURN_SPEED_STEPS_S \
    (IJPD_Y_RETURN_SPEED_MM_S * IJPD_STEPPER_STEPS_PER_MM)
#define IJPD_Y_FEED_STEP_PERIOD_NS \
    (1000000000u / IJPD_Y_FEED_SPEED_STEPS_S)

#endif  // IJPD_PRINTER_HAL_STEPPER_MOTION_CONFIG_H
