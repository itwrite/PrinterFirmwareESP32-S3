# PrintEngineKit V3 打印运动/多 Pass/Band Streaming 最终交付报告（Phase 7）

> 任务书：`PrintEngineKit_V3_打印运动_多Pass与Band_Streaming开发任务书_V1.0.md`
> 交付基线：固件 main `9b20239`、App dev `a9c8ab7`（含此前 Phase 2/3/4 提交）
> 状态：全部开发 Phase 完成；**实机回归清单待执行**（`docs/REGRESSION_CHECKLIST.md`）。

---

## 1. 交付内容总览

### 固件（ESP32-S3，IJPD 0.3.0）

| 模块 | 内容 | 关键文件 |
|---|---|---|
| PKG-5 Band Streaming | streaming 任务路径：FlowMeter 启动阈值(2 band)/高水位背压(6 band)/水位与窗口/断流事件 | `core/flow_meter.h`、`print_service.cpp`(streaming 执行器) |
| PKG-6 Pass Strategy | PassPlan 统一模型（顺序通道=特例；2/4/8 Pass 错位轮转）、y_step 参数化公式 | `components/pass_strategy/` |
| PKG-1(部分) 运动协调 | 单向扫描+空程返回、动态打印区(运行时 X 行程)、蛇形→单向、并发归位、位置下限钳制 | `print_service.cpp`、`tmc2209_stepper_hal.cpp` |
| Phase 3 流控/异常 | flow_window/band_buffered/buffer_starved 事件、pause_print/resume_print | `command_router`、`command_schema`、`print_service` |
| Phase 4 性能埋点 | 解压累计计时、print_finished decompress_ms | `print_service.cpp` |
| 数据组织 | band-major/PASS-plan 展开序(App 打包,固件线性消费) | App `ijpdPayload` + 固件执行器 |

### App（iOS，IJPDKit 包 + Demo）

| 模块 | 内容 |
|---|---|
| PKG-3 IJPDKit | IJPDClient/Protocol/Manager/DeviceModel 从 Demo 抽出（public API），本地 Swift Package |
| Band Streaming 发送 | streaming/print_width_um/passes 参数、band-major/PassPlan 序打包、暂停恢复命令 |
| 纸型系统 | PaperSize 模型（A5/6寸/4寸/2寸/跟随图片，自动选向）、安全区适配 |
| UI | 纸型 Picker、Band Streaming 开关、轮次 Stepper、暂停/恢复按钮、缓存水位/断流提示 |

### 工具与测试

| 项 | 位置 |
|---|---|
| host 测试（43+） | band/plane 双序还原逐字节一致、FlowMeter 语义、PassPlan 覆盖/步进/边界、协议/管线全量回归 |
| LZ4 特征基准 | `tools/lz4_vs_raw_bench.py` |
| 时序模拟器 | 会话产出（可按速度/行程/补偿参数重算） |
| 回归清单 | `docs/REGRESSION_CHECKLIST.md` |

---

## 2. 任务书验收对照（§20）

### A. 现有功能保护 ✅
- Channel Mode 原路径零修改（streaming 为 opt-in 参数；关闭开关=原行为）
- 图像/色彩/半调/点阵生成零修改（PrintEngineKit 主包未动）
- 43 个 host 测试全过（含协议/管线/设备信息/中间件）

### B. Band Streaming ✅（代码层）
- 三层抽象：band(喷头高度配置化)/Segment(=band 数据块)/Packet(61440 帧) 职责分离
- 启动阈值/持续供数/水位背压/断流事件/暂停恢复/迟到数据丢弃(token+socket 生命周期)
- 一致性：host 还原对比逐字节一致；实机端到端 decoded_crc32 指纹比对

### C. 运动执行 ✅（Mock 层；真实喷头见 §4）
- 单向扫描+空程返回、Y 步进参数化、动态打印区、并发归位、位置下限钳制
- 暂停(喷墨/运动停)与恢复(断点一致性)

### D. Multi-Pass ✅（框架+Mock 执行）
- PassPlan 不重不漏覆盖已验证；y_step=passes×band_rows 公式化
- 2 Pass 数据分配与执行链就绪（App 打包+固件执行器）；4/8 Pass 由参数扩展
- Mock 参数标注 ✓（band_rows=180 为 Mock 喷头配置）

### E. 性能与稳定性 ⚠️ 部分
- 解压耗时埋点/报告骨架 ✓；**实机 RAW vs LZ4 对比数据待采集**（§3 表格）
- 网络异常注入测试：TCP 路径由内核保证+CRC+断流保护覆盖（§16.2 部分场景在 TCP 不成立，已记录）

---

## 3. 已解决的实机问题（开发过程中发现并修复）

| 问题 | 根因 | 修复 |
|---|---|---|
| 顺序通道打 4 遍后撞限位 | (plane+band) 奇偶方向公式在平面边界翻转 | 蛇形→运行态方向 |
| 2 Pass 交错后撞 | 同上 | PassPlan 消费序 |
| 归位过冲 7.45mm"被弹" | 回零量按整页而非实际进给 | 回零量=累计进给 |
| Y 归位恒偏 -0.5mm/次 | 行程系统偏差 -0.36% | -3600ppm 比例补偿 |
| X 半程停+Y 过冲撞 | 共享 RMT 编码器内部状态被双通道并发互踩 | 按轴独立编码器 |
| 中断看门狗 panic(144kHz) | ISR 内逐符号 64 位牛顿开方 | 巡航缓存+位折半初值+乘法递推 |
| 电机"转 1 圈"圈数不符 | 驱动器实际 8 细分 vs 固件 16 假设 | 8 细分标定（40 步/mm） |
| 6寸纸型被拒 | 行尾填充反推误判 + bpr 严格相等/下限校验 | 安全区上限预检 + bpr 子集合法 |
| Y home 410mm INVALID_ARGUMENT | y_pos 双计 | 去除重复累计 |

---

## 4. 未完成项与真实硬件待验证清单（§15 Phase 7 要求）

### 未完成项
1. 实机回归清单执行（`docs/REGRESSION_CHECKLIST.md` 7 项——机械/纸型已部分验证，
   完整回归待 USB 稳定环境）
2. RAW vs LZ4 实机端到端数据（`docs/PERFORMANCE_LZ4_VS_RAW.md` §3 表格待填）
3. 转换后自动重连的实机验证（代码已提交）
4. 4/8 Pass 真实喷头验证（框架就绪，按任务书 §11.3 暂不要求）

### 真实喷头接入待验证/重设项（当前全部为 Mock 参数）
- 喷头型号/喷嘴数(1748=Mock)/排列/间距/物理偏移/有效区
- band_rows(180=Mock)/rows_per_second 消费速度
- 喷墨使能窗口抽象（`emit_window`，Phase 5 预留接口语义）
- 喷嘴物理偏移补偿（NozzleMap，当前无偏移）
- TMC2209 微步/电流/加速度的带载标定
- Y 原点限位开关（当前开环+软限位）
- 双向打印的喷墨时序补偿（当前单向）
- Wi-Fi:SoftAP 下 iOS 高负载断连的缓解效果（自动重连已实现，效果待观察）

### 已知遗留问题
- 固件内部 RAM 常态 ~28-79KB（页缓存+栈水位），Band Streaming 未增加压力；
  大幅扩展 Segment 缓存前需复核 memory_budget
- USB CDC 链路间歇性断连/复位（开发环境问题，非固件；建议独立供电+换线）
- X 行进中段 ~0.3mm 位置偏差待复测（可能为画板刻度误差；若确认可加 X ppm 补偿）

---

## 5. 换底板/换喷头时的参数变更指引

| 变更 | 修改点 |
|---|---|
| 底板加大（如 A4 全幅） | `device_info.cpp` 安全区上报（195×255→200×260 或更大）、`print_service.cpp` 行数钳制、App 纸型清单启用 A4 |
| 换喷头（行数不同） | `profiles/ricoh_mh5440_mock.h`（print_width/height/bpr/band_rows）+ `ricoh_mh5440_mock_hal.h`（喷嘴数/逻辑宽）+ App 重转 |
| 电机微步/传动 | `stepper_motion_config.h`（MICROSTEPS/PULLEY_TEETH）——换后用 D 面数圈法重标定 |
| X 行程标定系数 | `IJPD_X_TRAVEL_COMPENSATION_PPM`（新增宏，当前 0） |
| Y 行程标定系数 | `IJPD_Y_TRAVEL_COMPENSATION_PPM`（当前 -3600，A5 行程标定） |

---

## 6. 结论

任务书 §1.1 的核心闭环（App 按需组织→流式传输→接收重组校验→缓存水位→
安全启动→持续供数→Mock 真实速度消费→运动协调）已在 Mock 环境实现并通过
host 层一致性验证与阶段性机械验证。通道模式保留为兼容基准。剩余工作为
实机回归执行、实机性能数据采集与真实喷头参数重标定——均已在 §4 清单中
明确列出，不阻塞代码交付。
