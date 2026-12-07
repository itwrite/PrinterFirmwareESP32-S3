# PrintEngineKit V3 迁移计划与 Package 抽象规划

> 文档类型：Phase 0 产出（第二份）\
> 前置：`PRINTENGINE_V3_EXISTING_ARCHITECTURE.md`（现状审查）\
> 任务书映射：§15 各 Phase → 真实文件；附加 §0：**Package/工具包抽象规划**（用户要求）

---

## 0. Package / 工具包抽象规划（重点）

原则：**只在已有真实代码聚集处抽包**，不为未来功能预建空壳。按成熟度分三批。

### 0.1 第一批：从现有代码直接抽象（低风险，已验证逻辑）

#### PKG-1 `motion-core`（固件 C++ 组件：运动控制工具包）

- **来源（已验证逻辑）**：`printer_hal` 的 `IStepperHal`/`Tmc2209StepperHal`（RMT 恒加速
  ramp、按轴锁、按轴编码器）、`stepper_motion_config.h`（参数宏体系）、
  print_service 内的标定补偿（-3600ppm）、`park_x_`/`home_xy_` 并发归位、
  `y_pos_rows_` 位置钳制。
- **抽象内容**：
  - `MotionPlanner`：蛇形方向状态机、band 步进计算、归位序列（从 print_service 剥离）
  - `MotionCalibration`：steps/mm 派生、行程补偿 ppm、微步识别辅助
  - `MotionLimits`：位置下限/限位钳制（y_pos_rows_ 模式泛化到两轴）
- **收益**：print_service 瘦身；任何 XY 龙门项目可复用；运动参数与打印编排解耦
  （任务书 §4.4 运动参数抽象的落点）。
- **落位**：FW `components/motion_core`（平台无关，只依赖 esp_driver_rmt 的薄接口适配层）。

#### PKG-2 `ijpd-protocol`（固件 C++ 组件：IJPD 帧协议工具包）

- **来源（已验证逻辑）**：`core` 中 `BinFrameParser`/`crc32`/`lz4_block`/`frame_splitter`/
  `byte_order`/`flow_control`。
- **抽象内容**：帧编解码、Hello、CRC、LZ4 Block、水位滞回 `FlowControl` 独立成包；
  Band Streaming（§6-7）的新 **Segment 重组器/Segment 校验器** 直接在此包扩展，
  不进 print_service。
- **收益**：协议层可单测（host_tests 已有框架）；App 侧 Swift 实现与之对齐有单一权威。
- **落位**：FW `components/ijpd_protocol`（从 core 拆出，core 保留命令路由/状态机/JSON）。

#### PKG-3 `IJPDKit`（iOS Swift Package：App 侧打印客户端工具包）

- **来源（已验证逻辑）**：Demo 的 `IJPD/IJPDClient.swift`(902 行)、`IJPDProtocol.swift`、
  `IJPDPrinterManager.swift`、`PrintJob/PrintJobManager.swift`（AppPrintJob 状态机）、
  `BluetoothPrinterManager` 的 IJPD BLE 部分。
- **抽象内容**：
  - `IJPDClient`（控制+数据通道、发送窗口、终态等待）
  - `IJPDDataFrame`/`Hello`/`CRC32`（与固件 ijpd-protocol 对齐的 Swift 权威实现）
  - `IJPDDeviceProfile`（head profile 模型，从 DemoViewModel 剥离）
  - Band Streaming 发送器（Phase 2 新增：Segment 生成/分包/窗口）落此包
- **收益**：Demo 瘦身为纯 UI；发送逻辑可单测（当前 Demo 无任何测试）；未来多 App 复用。
- **落位**：`PrintEngineKitV3/IJPDKit`（新本地 Swift Package，Demo 依赖它）。

#### PKG-4 `print-sim-tools`（Python 标定/仿真工具包）

- **来源（已验证逻辑）**：`tools/ijpd_mock_server.py`、`tools/send_job.py`、
  本次会话的时序模拟器（print_timing_sim.py）、D 面微步标定法、3200 步标定固件流程。
- **抽象内容**：时序模拟器参数化（速度/行程/band 高/补偿 ppm 均为入参）、
  回零偏差回归脚本（发任务→读日志→解析偏差）、微步识别向导。
- **落位**：FW `tools/parking_calibration/` + `tools/timing_sim/`。

### 0.2 第二批：Phase 1-2 新建（任务书核心增量）

#### PKG-5 `band-streaming`（固件 C++：流式数据引擎，任务书 §6-7/§10）

- **新抽象**（放 `components/band_streaming`）：
  - `BandTracker`：Band 元数据与执行状态（任务书 §6.1）
  - `SegmentReassembler`：Packet→Segment 重组+校验+幂等去重（§6.3/§9.4）
  - `SegmentRing`：Segment 粒度环形缓存+水位（高低水位/安全启动阈值，§7.3/7.5）
  - `FlowWindow`：显式接收窗口上报（§7.6，App 据此调速）——**替代**当前 TCP 背压隐式流控
  - `ConsumerClock`：Mock 按真实消费速度出队（§10.3）
- **接口边界**：复用 PKG-2 的帧解析输出；向下对接 `DisplayService 页缓存`或独立
  Segment 缓冲；`PrintService` 只保留编排（决策路径/超时/状态映射）。

#### PKG-6 `pass-strategy`（固件 C++：多 Pass 框架，任务书 §11）

- **新抽象**（放 `components/pass_strategy`，平台无关可 host 测试）：
  - `PassStrategy` 协议 + `SinglePassStrategy`（现有行为）+ `TwoPassStrategy`（Mock）
  - `YStepCalculator`：按喷嘴间距/有效行数/重叠比例/偏移计算步进（§11.4，替换 180 行硬绑定）
  - `PassSynthesizer`：多 Pass 输出合成 → 与目标点阵逐像素对比（§11.5 验收工具）
- **依赖**：喷嘴映射描述（§5.2）以 Mock 配置先行（`NozzleMapMock`）。

### 0.3 第三批：暂不抽包（明确不做，防止过度设计）

- LCD 预览（DisplayService）：与 ILI9341 硬件耦合，保留在 platform_esp。
- AirPrint 全栈：独立体系，本次不动。
- License/图像算法（PrintEngineKit 主包）：已是独立包 ✓ 不动。
- 现有 `PipelineAdapters`：**保留但本阶段不扩展**（Demo 未使用的现状维持），
  Band Streaming 的 Swift 侧落位 PKG-3 而非 PA，避免双轨。

### 0.4 抽象节奏（与 Phase 对齐）

| Phase | 抽包动作 |
|---|---|
| Phase 1 | 建 PKG-2（从 core 拆协议）+ PKG-3（Swift 包骨架+搬 IJPDClient） |
| Phase 2 | 建 PKG-5（Segment 环+水位+窗口）→ PKG-3 增加 BandStreamingSender |
| Phase 3 | PKG-5 补重传/断流/窗口调速 |
| Phase 4 | LZ4 落 PKG-2（压缩协商已有） |
| Phase 5 | 建 PKG-1（运动从 print_service 剥离） |
| Phase 6 | 建 PKG-6 |
| 全程 | PKG-4 随标定/测试持续沉淀 |

---

## 1. 任务书目标 → 现有代码映射

| 任务书条目 | 现有真实落点 | 动作 |
|---|---|---|
| §4.2 单向扫描+空程返回 | `move_print_scan_block_`（蛇形已实现**双向有效**） | ⚠ 冲突：现状蛇形双向打印已机械验证（笔迹 208mm）。处理：保留蛇形为配置项，增加 `single_direction` 模式满足任务书第一阶段，默认仍蛇形（迁移计划冲突清单 #1） |
| §4.3 喷墨由运动时钟决定 | 当前 Mock：submitRaster 无喷墨时序概念 | Phase 5 新增 `PrintheadHal::set_emit_window` 抽象（Mock 先行） |
| §4.4 运动参数抽象 | `stepper_motion_config.h` 宏 | 抽 PKG-1 运行时参数对象 |
| §5 喷嘴映射 | `RasterMeta` 平面拆分（print_service.cpp:1131-1138） | PKG-6 NozzleMap 抽象 |
| §6 三层数据 | band=180 行硬编码 / packet=61440 帧 | PKG-5 显式三层 |
| §7.3 启动阈值 | buffered 无阈值（首 band 行到位即打，1024 行）；槽池无显式阈值 | PKG-5 SegmentRing 阈值 |
| §7.5 缓存策略 | SlotPool（6×64KB）/页缓存（384B×4000 行） | 保留两者；PKG-5 SegmentRing 独立新增 |
| §7.6 流控 | TCP 背压（4/2 水位）+ App 1MB 窗口 | PKG-5 FlowWindow 显式窗口（协议加 `flow_window` 事件） |
| §7.7 断流 | 数据不足→暂停步进（buffered 等行,1089-1093）；60s 超时 | 增加喷墨使能关闭语义（Phase 5） |
| §8 压缩 | LZ4 Block 已有（协商/独立片压缩） ✓ | RAW 保留 ✓；补解压长度校验报告 |
| §9 协议 | ijpd-control 1.0 + data-tcp v1 ✓ 兼容扩展 | 加 band/segment 元数据消息（Phase 2） |
| §9.5 确认分离 | 无 Segment ACK | PKG-5 FlowWindow ACK（Phase 3） |
| §10.3 Mock 消费速度 | row_period_us + rows_per_second 注入 ✓ | 补"按 band 消费"模型（Phase 2） |
| §10.4 状态机 | JobStateMachine 11 态 + buffered 标志 | buffered 并入状态机（Phase 2，消除双轨） |
| §11 多 Pass | 顺序 plane（每色全页一遍） | PKG-6 框架；顺序通道注册为 `ChannelSequentialPassStrategy` |
| §13 模式 A-E | A=现状 ✓；B/C/D/E 新增 | 见 Phase 表 |

## 2. 冲突清单（任务书 vs 现状，需项目负责人裁决）

1. **双向蛇形 vs 单向扫描**：任务书 §4.2 要求第一阶段单向打印+空程返回；实测蛇形双向
   打印已机械验证（笔迹 208mm、画板比对通过）。建议：保留蛇形为默认，新增
   `scan_mode: "single_direction"` 配置满足任务书语义；不影响数据层。
2. **band 高度=喷头行数**：任务书 §5.1 禁止把 180 行写死为常量。现状 `kMockPrintheadRows=180`
   是 Mock 喷头参数。建议：迁移为 `PrintheadConfig.band_rows`（Mock 配置注入），
   协议/存储层不出现 180。
3. **Y 高度钳制 3050 行**（print_service.cpp:555-559 机械限位）：Band Streaming 的
   Segment 缓存不受页缓存容量限制后，此钳制应改为**运行时限位参数**（MotionLimits）。
4. **协议无 ACK**：现状 TCP 无 ACK 是有意设计（`ijpd-data-tcp.md:139`）。Band Streaming
   需要显式窗口/ACK → **新协议版本 v2 消息**，与 v1 共存（start_print 参数选择），
   不破坏 Channel Mode。

## 3. Phase 落地文件清单（真实文件）

### Phase 1（数据模型+接口+抽包起步）
- FW 新增：`components/ijpd_protocol/{CMakeLists.txt,include,src}`（从 core 迁移
  bin_frame_parser/crc32/lz4_block/flow_control/frame_splitter/byte_order，core 旧位置留转发头一版）
- iOS 新增：`IJPDKit/Package.swift` + `Sources/IJPDKit/{Client,Protocol,Profile,BandStreaming}`；
  Demo 改 `import IJPDKit`（Xcode 工程引用本地包）
- 文档：协议扩展说明（band/segment 元数据消息草案）、状态机合并说明

### Phase 2（Band Streaming RAW 闭环）
- FW 新增：`components/band_streaming/{segment_ring.cpp,reassembler.cpp,flow_window.cpp,consumer_clock.cpp}`
- FW 修改：`print_service.cpp`（路径 C：band-streaming 接入 start_print 决策；
  buffered/槽池路径不动）；`printer_app.cpp`（新命令字段）
- iOS：IJPDKit `BandStreamingSender`（按 Segment 生成+窗口发送）；PrintPreviewView 发送模式选择
- Mock：`ricoh_mh5440_mock_hal.cpp` 增加 band 级消费节奏接口

### Phase 3（流控/异常）
- PKG-5 补重传请求/迟到数据丢弃/高低水位事件；App 侧窗口调速

### Phase 4（LZ4 对比）
- 复用现有 lz4_block；Segment 独立压缩已在协议；补性能报告

### Phase 5（运动协调）
- FW 新增：`components/motion_core/`（PKG-1 剥离）；`PrintheadHal::emit_window` 抽象
- print_service：扫描区间/喷墨使能与 Segment 空间范围关联

### Phase 6（Multi-Pass）
- FW 新增：`components/pass_strategy/`（PKG-6）；Mock 喷嘴配置 `nozzle_map_mock.h`
- iOS：Pass 合成对比工具（Swift 模拟器，复用 DotPreview 渲染逻辑）

### Phase 7（回归）
- FW host_tests 增加 ijpd_protocol/band_streaming/pass_strategy 测试
- iOS：IJPDKit 单测（帧编解码/窗口/重传状态机）
- 性能报告 + `docs/PRINTENGINE_V3_DEVELOPMENT_PROGRESS.md` 全程更新

## 4. 兼容性承诺

- Channel Mode（顺序通道 planar 路径）**零行为变化**：start_print 不带 band-streaming
  参数时走原路径（buffered/槽池），代码路径原样保留。
- 图像/色彩/半调/点阵生成（PrintEngineKit 主包）**零修改**。
- 协议向后兼容：新消息为新 version/字段，旧 App 忽略。
- 每阶段验收 = 任务书 §15 各 Phase 验收条款 + 上表真实文件可复核。

## 5. 未知硬件参数（明确标记，不得写成事实）

- 喷头型号/喷嘴数/排列/间距/偏移/有效区 → 全部走 Mock 配置（当前 180 行=Mock 参数）
- 真实喷头驱动板接口（当前 submitRaster 为 Mock 契约）
- X 原点光电/限位开关（当前开环+软限位）
- 双向打印的喷嘴偏移补偿参数（蛇形双向已机械验证笔迹，但喷墨级双向未验证）

## 6. 验收方法（每 Phase 可执行）

- Phase 1：`host_tests` 通过 + IJPDKit 单测通过 + Demo 回归（转换+Wi-Fi 打印全流程）
- Phase 2：单 C 通道 250mm 打印（Band Streaming RAW）与 Channel Mode 输出指纹一致；
  接收窗口日志可见水位变化
- Phase 3：mock 网络注入（delay/丢包脚本）下无重复喷墨、无覆盖
- Phase 4：RAW vs LZ4 耗时/内存表
- Phase 5：断流时笔停且无墨点（笔代喷头目测）
- Phase 6：2 Pass 合成对比零漏点/零重复（模拟器）
- Phase 7：全量回归 + 报告
