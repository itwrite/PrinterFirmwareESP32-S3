# PrintEngineKit V3 现有架构审查报告

> 文档类型：Phase 0 审查产出\
> 依据：`PrintEngineKit_V3_打印运动_多Pass与Band_Streaming开发任务书_V1.0.md` §2\
> 审查范围：固件 `/Users/zzpzero/CLionProjects/ESP32-S3`（下称 FW）、App `PrintEngineKitV3/Demo`、Swift 包 `PrintEngineKit/`\
> 原则：所有描述均有真实文件与行号依据；未修改任何业务代码。

---

## 1. 系统总览

```
┌─────────────────────────── iOS App (Demo) ────────────────────────────┐
│ PhotosPicker → ImageDecoder → PrintEngine.prepareDetailed()           │
│   (图像→线性RGB→墨水分离→校准→半调→BitPacker 打包)                      │
│   → [RasterPlane] planar 点阵 (MSB-first, 每行字节对齐)                │
│ 发送层: IJPDClient.printRaster()                                       │
│   → start_print (TCP 9100 JSON) → 数据通道 (TCP 9101 二进制帧)         │
│   → Hello(12B) → 分包 61440B → 每片 LZ4 → CRC32 → 1MB 在途窗口          │
└────────────────────────────────────────────────────────────────────────┘
                    │ Wi-Fi (App↔打印机同一 LAN 或 SoftAP 直连)
┌─────────────────────────── ESP32-S3 固件 (IJPD) ──────────────────────┐
│ dat_tcp(9101 accept) → rx_task(8KB recv→BinFrameParser 状态机)         │
│   ├─ 路径 A 槽池流式: rx_pump → decode_pump(LZ4→SlotPool 6×64KB)       │
│   │      → print_pump(逐行 os_print_row → MockPrintheadHal.submitRaster)│
│   └─ 路径 B 页缓存直通(buffered): 校验→LZ4→行拼装→DisplayService 页缓存 │
│          → print_task 按 band(180行) peek_row → submitRaster           │
│ 运动控制: Tmc2209StepperHal (RMT STEP/DIR/EN, 按轴锁+按轴编码器)        │
│   X: 打印扫描 190mm @200mm/s 蛇形 | Y: 进给 15.24mm/band + 回零 + 并发归位│
└────────────────────────────────────────────────────────────────────────┘
```

现状关键结论：**数据已经是"边传边打"的流水线**（两种路径都是），但任务书 §7 所要求的
**Band/Segment/Packet 三层语义、显式缓存水位流控、消费确认、Pass Strategy、喷嘴映射**
尚未以独立抽象存在——它们隐含在 `print_service.cpp`（1489 行）的单文件实现里。

---

## 2. 固件（FW）组件与任务

### 2.1 组件清单

| 组件 | 职责 | 关键接口 |
|---|---|---|
| `app` | 应用装配/控制面/打印编排 | `print_service.h`(打印编排核心)、`control_plane.h`(4 通道汇入)、`device_info.h` |
| `core` | **平台无关**（禁依赖 ESP-IDF，`core/CMakeLists.txt:2-3`）：帧解析/CRC32/LZ4/槽池/流水线/状态机/JSON/命令路由/流控 | 22 个头文件（`bin_frame_parser.h`、`slot_pool.h`、`print_pipeline.h`、`flow_control.h`、`job_state_machine.h` 等） |
| `printer_hal` | 硬件抽象+Mock | `stepper_hal.h`、`printhead_hal.h`、`tmc2209_stepper_hal.h`、`stepper_motion_config.h` |
| `platform_esp` | ESP-IDF 平台层 | 3×TCP server、BLE、Wi-Fi、PSRAM、LCD、配网、task_layout |
| `airprint_core` / `airprint_esp` | IPP/AirPrint（平台无关+传输） | `ipp_*`、`apple_raster_*` |

### 2.2 FreeRTOS 任务（task_layout.h:26-40）

| 任务 | 栈 | 优先级 | 核 | 职责 |
|---|---|---|---|---|
| ctl_tcp | 16384 | 4 | C0 | 9100 select 循环 |
| dat_tcp | 6144 | 4 | C0 | 9101 accept |
| rx | 4096 | 10 | C0 | 数据 socket 唯一属主，帧解析 |
| decode | 6144 | 12 | C1 | LZ4→槽位（仅槽池路径） |
| print | 4096 | 14 | C1 | 打印消费 pump / buffered band 出行 |
| report | 4096 | 3 | C0 | 事件队列→JSON 广播 |
| disp | 3072 | 15 | C1 | LCD 增量预览 |
| yhome（瞬时） | 4096 | 14 | C1 | 完成时与 X 并发的 Y 回页首 |

### 2.3 数据接收链路（真实调用链）

- 控制：`ctl_tcp` → `FrameSplitter('#' 分帧) → CommandRouter(schema+白名单+hook)` →
  `printer_app.cpp:465-476` 注册的 hooks（start_print/cancel/get_device_info/feed_paper 等）。
- 数据：`dat_tcp` accept 策略 `PrintService::data_accept`（`print_service.cpp:1285-1300`，
  仅 WaitingDataConn/buf_receiving 且 token 未用时接受；置 `buf_printing_` 开启边传边打）→
  `rx_task`（8KB 静态缓冲，`print_service.cpp:1462-1592`）：
  - **路径 A 槽池流式**（大/interleaved 行）：`pipeline_.rx_pump`（Hello→帧校验→压缩缓冲乒乓）→
    `decode_pump`（LZ4→SlotPool READY）→ `print_pump`（逐行 `os_print_row`：
    指纹 CRC → `DisplayService::feed_row` → 平面拆分 `RasterMeta` → `submitRaster`）。
  - **路径 B 页缓存直通 buffered**（planar 且 fits_page：planes≤4、bpr≤384、rows≤4000，
    `print_service.cpp:541-542,560-566`）：`bfp_rx_` 校验→LZ4→`row_carry_` 行拼装→
    `DisplayService::store_row` 页缓存 → `buffered_print_step_()` 按 band 出行。
- 校验：CRC32 zlib 同源，覆盖 6B 头+载荷（`bin_frame_parser.cpp:164,187`）。
- Hello 12B：magic `IJPD` + version 0x0001 + token u32 + reserved（`config_limits.h:71`）。

### 2.4 状态机

- `JobStateMachine` 11 态（`job_state_machine.h:51-63`）：IDLE/PREPARING/WAITING_DATA_CONN/
  RECEIVING/DRAINING/FINALIZING/CANCELLING/COMPLETED/DONE_WITH_WARNING/CANCELLED/ERROR；
  CAS 无锁 `fire()`（:86-110）。**仅槽池路径使用**。
- buffered 路径用三个 volatile 标志（`buf_receiving_/buf_printing_/buf_cancel_`，
  `print_service.h:193-195`）+ `hook_print_status` 映射（:915-940）。
- 超时：DATA_CONNECT 10s / 包间空闲 60s / 总 600s（`config_limits.h:62-64`）；
  buffered 的 CMYK X 扫描会按扫描数动态扩展总超时（:584-611）。

### 2.5 运动控制现状

- 接口 `IStepperHal`（`stepper_hal.h:23-43`）：feed/move_for_print/diagnostic_pulses/stop。
- 实现 `Tmc2209StepperHal`：RMT STEP/DIR/EN；X=GPIO 4/5/6，Y=7/15/16（:109-110）；
  **按轴锁 + 按轴扫描编码器**（:111-121，双轴并发归位的根因修复）；
  恒加速度 ramp（f² 线性 + isqrt，ISR 预算优化：巡航缓存 + 位折半牛顿）。
- 参数宏 `stepper_motion_config.h`：8 细分/20 齿 GT2=40 步/mm 等效（STEPS_PER_MM 派生）、
  X 200mm/s(150..350)/行程 190mm/Y 进给 200 回程 450/标定补偿 -3600ppm。
- 归位：`scan_direction_high_` 运行态蛇形（`move_print_scan_block_:180-204`）、
  `park_x_`、`home_xy_`（yhome 任务并发对角归位，:240-258）、`y_pos_rows_` 下限钳制。
- **局限**：`move_for_print` 硬编码仅 X 轴（`tmc2209_stepper_hal.cpp:308-322`）；
  Y 步进量 = 喷头 band 高（180 行）硬编码关联，尚无独立 Pass Strategy 计算。

### 2.6 协议能力

- TCP 数据路径：**无应用层 ACK/重传**（`docs/protocols/ijpd-data-tcp.md:139`），
  流控=TCP 背压（`rx_should_read` 高低水位 4/2，`flow_control.h:4-9`）。
- 事件：`print_progress`（200ms/10 包节流）/`print_finished`（含端到端 `decoded_crc32` 指纹）。
- BLE 路径：`ble_data_protocol`（HelloAck/PacketAck 信封 `IJBD`），逐包 ACK；
  强约束 mode=raster+none+crc32；**不走 buffered**（:560 排除 Ble）。
- 已知文档不一致：`ijpd-data-tcp.md:128-129` 的超时/缓冲值与代码不符（60s/8KB 为准）。

### 2.7 Mock 体系

- `MockRicohMh5440Hal`：确定性 CMYK 契约 Mock（行周期 5000us 默认、行单调校验、
  popcount 统计、故障注入：fault_after_rows/backpressure/missing_nozzle/jam）。
- `MockStepperHal`（delay 折算）、`MockCutterHal`、`DisplayService`（页缓存+LCD 预览）。
- `PrintheadConfig` 由 start_print 注入 `rows_per_second=10000`（:644）。

---

## 3. iOS App（Demo）与 Swift 包

### 3.1 Demo 结构（15 个 Swift 文件，无测试）

| 文件 | 职责 |
|---|---|
| DemoViewModel | 转换编排 + head profile 动态注册（`registerIJPDDevice`→`makeIJPDProfile` :77-160） |
| Preview/PrintPreviewView | 打印发起三路径（Wi-Fi IJPD / BLE IJPD / ESC-POS）、布局、兼容性预检（:439-470） |
| IJPD/IJPDClient | printRaster 完整实现（压缩协商/保活/分包/1MB 窗口/300s 终态等待） |
| IJPD/IJPDProtocol | CRC32、JSON 帧、数据帧格式、`IJPDDeviceInfo` |
| IJPD/IJPDPrinterManager | mDNS 发现/连接/事件→UI 状态 |
| Bluetooth/BluetoothPrinterManager | CoreBluetooth + IJPD BLE（**逐包串行 ACK**，非窗口 4） |
| PrintJob/PrintJobManager | AppPrintJob 状态机（pending→…→completed） |

### 3.2 图像→点阵链路（真实调用链）

`PhotosPicker → loadPhoto → ImageDecoder.decode → PrintEngine.prepareDetailed`
（条带 256 行：normalize→linearRGB→ink separate→calibration→halftone→quality→pack）
→ `[RasterPlane]`（**planar**，MSB-first，行独立对齐；`PrintEngine.swift:96-98` 注明
IJPD 发送端做交织）→ 发送端 `ijpdPayload()`（`PrintPreviewView.swift:379-414`）
planar 直接拼接 / interleaved 逐像素交织（`bitOffset=x×packedBPP+ch×depth`）。

转换参数全部由 **head profile 驱动**：连接时 `get_device_info` → `makeIJPDProfile`
动态生成 `PrinterProfile`（dpi/宽度/位深/layout/通道数）→ `RasterProfile` → 光栅尺寸。
兼容性预检：宽/位深/通道数/行数/字节上限（`PrintPreviewView.swift:439-470`）。

### 3.3 测试与库使用现状

- `PrintEngineKitTests` 34 个测试文件；**PipelineAdapters 仅 1 个**；**Demo 无测试**。
- **PipelineAdapters 包未被 Demo 使用**（DemoViewModel.swift:210 注释"点阵后处理直接内联"）；
  Demo 发送链路自实现 IJPDClient，未用 PA 的 TCPTransport。

---

## 4. 与任务书 §7 对照的差距清单

| 任务书要求 | 现状 | 差距 |
|---|---|---|
| Band/Segment/Packet 三层 | 概念隐含（band=喷头 180 行、packet=61440B 帧） | **无显式三层抽象**，band 大小硬编码 `kMockPrintheadRows=180`（print_service.cpp:34） |
| 显式缓存水位/流控 | 槽池路径有高低水位 4/2；buffered 无水位 | buffered（当前主路径）**无水位、无接收窗口** |
| 接收确认与消费确认分离 | 仅终态事件+进度节流 | **无 Segment 级 ACK/重传** |
| Pass Strategy | "顺序通道"= 每色全页一遍（顺序 plane） | **无 Pass 框架**；Y 步进量与 band 高硬绑定 |
| 喷嘴映射层 | MockPrintheadHal 的 RasterMeta 平面拆分 | 无独立映射层；通道映射散落 print_service |
| 运动参数抽象 | stepper_motion_config.h 宏集中 ✓（好基础） | 缺 dpi/扫描区间/喷墨使能区间等打印级参数对象 |
| Mock 按真实速度消费 | MockRicohMh5440Hal row_period + 故障注入 ✓ | 缺"按 band/X 位置消费"模型 |
| 逐字节一致性验证 | 端到端 decoded_crc32 指纹 ✓ | 无 Band/Segment 级还原对比工具 |

---

## 5. 风险与限制（真实存在）

1. `print_service.cpp` 1489 行单文件承载编排+两条路径+运动协调——Band Streaming
   增量必须拆分而非继续内联（任务书 §19.16 禁止大重构，需渐进拆分策略）。
2. buffered 直通与页缓存容量耦合（fits_page 384B×4000 行）——**Band Streaming 的
   Segment 缓存必须独立于该页缓存**，否则 3050 行钳制（print_service.cpp:555-559）继续限制打印高度。
3. `move_for_print` 仅 X 轴的硬约束——多 Pass 的 Y 定位将依赖 `feed`（已支持方向/速度），
   但"按位置喷墨使能"需要新增打印头 HAL 能力（当前 Mock 无喷墨使能开关）。
4. 文档两处过时（`ijpd-data-tcp.md:128-129`），需在 Phase 1 修订。
5. App 侧 `PipelineAdapters` 包空置——Band Streaming 的 Swift 侧数据组织**不应**再内联进
   DemoViewModel/PrintPreviewView，应落位到包（见迁移计划 §3）。
