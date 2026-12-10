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
// 短行程速度分级:小纸型(2寸/4寸)的回零/打印行程基本全程处于加减速
// 段,高速启停的动态误差(丢步/皮带弹性)占比急剧放大——实测 2寸 Y 欠走
// 1mm(4寸仅 0.15)。短行程降速(回零 80 / 打印 150)提高精度。
#ifndef IJPD_Y_SHORT_TRAVEL_MM
#define IJPD_Y_SHORT_TRAVEL_MM 60u
#endif
#ifndef IJPD_Y_RETURN_SLOW_SPEED_MM_S
#define IJPD_Y_RETURN_SLOW_SPEED_MM_S 80u
#endif
#ifndef IJPD_X_SHORT_TRAVEL_MM
#define IJPD_X_SHORT_TRAVEL_MM 60u
#endif
#ifndef IJPD_X_PRINT_SLOW_SPEED_MM_S
#define IJPD_X_PRINT_SLOW_SPEED_MM_S 150u
#endif
#ifndef IJD_X_RETURN_SLOW_SPEED_MM_S
#define IJPD_X_RETURN_SLOW_SPEED_MM_S 150u
#endif
#ifndef IJPD_Y_RETURN_SPEED_MM_S
#define IJPD_Y_RETURN_SPEED_MM_S 100u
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
// Y 回零补偿归零:45mm 往返校准实测精确(同速 100mm/s 对称往返),
// 拟合补偿模型来自矛盾数据,实际加剧 2寸偏差(-2mm)。回零与进给
// 同速对称互逆,由运动学保证归位,无需软件补偿。
#ifndef IJPD_Y_HOME_COMP_BASE_UM
#define IJPD_Y_HOME_COMP_BASE_UM 0
#endif
#ifndef IJPD_Y_HOME_COMP_SLOPE_UM_PER_MM
#define IJPD_Y_HOME_COMP_SLOPE_UM_PER_MM 0
#endif
#define IJPD_Y_FEED_SPEED_STEPS_S \
    (IJPD_Y_FEED_SPEED_MM_S * IJPD_STEPPER_STEPS_PER_MM)
#define IJPD_Y_RETURN_SPEED_STEPS_S \
    (IJPD_Y_RETURN_SPEED_MM_S * IJPD_STEPPER_STEPS_PER_MM)
#define IJPD_Y_FEED_STEP_PERIOD_NS \
    (1000000000u / IJPD_Y_FEED_SPEED_STEPS_S)

#endif  // IJPD_PRINTER_HAL_STEPPER_MOTION_CONFIG_H
