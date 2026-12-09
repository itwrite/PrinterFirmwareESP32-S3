// ============================================================================
// print_service.h —— 设备侧打印编排（Phase 6）
//
// 组装 PrintPipeline（core）+ Mock HAL（hal）+ FreeRTOS 任务（任务布局见
// memory_budget §4）+ 事件序列化（report_task）+ 超时看护。
//
// 任务：
//   rx_task     Core0 prio10 读数据 socket -> pipeline.rx_pump
//   decode_task Core1 prio12 pipeline.decode_pump
//   print_task  Core1 prio14 pipeline.print_pump -> Mock 喷头 -> finish
//   report_task Core0 prio3  事件队列 -> JSON -> ControlPlane 广播
// 超时（ctrl 空闲钩子驱动，100ms 周期）：
//   WAITING_DATA_CONN > DATA_CONNECT_TIMEOUT_MS -> JOB_TIMEOUT
//   RECEIVING 包间空闲 > PACKET_IDLE_TIMEOUT_MS  -> JOB_TIMEOUT
//   任务总时长 > JOB_TOTAL_TIMEOUT_MS            -> JOB_TIMEOUT
// ============================================================================
#ifndef IJPD_APP_PRINT_SERVICE_H
#define IJPD_APP_PRINT_SERVICE_H

#include <cstdint>

#include "app/control_plane.h"
#include "core/bin_frame_parser.h"
#include "core/ble_data_protocol.h"
#include "core/command_router.h"
#include "core/crc32.h"
#include "core/flow_meter.h"
#include "pass_strategy/pass_strategy.h"
#include "core/mqtt_chunk_protocol.h"
#include "core/print_pipeline.h"
#include "printer_hal/cutter_hal.h"
#include "printer_hal/printhead_hal.h"
#include "printer_hal/sensor_hal.h"
#include "printer_hal/stepper_hal.h"
#include "platform_esp/psram_allocator.h"

namespace ijpd {

// Non-owning HAL bundle. PrinterApp owns the concrete implementations and must
// keep them alive for the lifetime of PrintService.
struct PrinterHalBundle {
    IPrintheadHal* printhead = nullptr;
    IStepperHal* stepper = nullptr;
    ICutterHal* cutter = nullptr;
    ISensorHal* sensors = nullptr;
};

class PrintService {
public:
    static PrintService& instance() noexcept;

    // 创建任务与常驻资源（PSRAM 行缓冲等）
    Err start(PlatformMemory* mem, ControlPlane* plane) noexcept;

    // Inject non-owning hardware implementations before start(). Null entries
    // retain the built-in Mock implementation for that subsystem.
    void set_hal_bundle(const PrinterHalBundle& bundle) noexcept;
    void set_profile(const PrintProfile* profile) noexcept { profile_ = profile; }

    // ctrl 空闲钩子（100ms 周期）：超时看护 + 数据连接清理
    void tick() noexcept;

    // 数据 TCP 接受策略（ControlTcpServer 空闲时调用? -> DataTcpServer 回调）
    static bool data_accept(void* user, int fd, const char* peer) noexcept;
    static bool raw_accept(void* user, int fd, const char* peer) noexcept;
    static void mqtt_chunk(void* user, const uint8_t* data, size_t len) noexcept;
    static void mqtt_disconnected(void* user) noexcept;

    void set_mqtt_context(const char* base_topic, const char* device_id) noexcept;

    // Router 钩子
    static Err hook_start_print(void* user, const StartPrintParams& p,
                                JsonWriter& w) noexcept;
    bool has_active_job() const noexcept;
    using BleHelloAckFn = Err (*)(void* user, uint32_t token, uint16_t packet_bytes);
    using BlePacketAckFn = Err (*)(void* user, uint16_t packet_index);
    void set_ble_data_callbacks(void* user, BleHelloAckFn hello_ack,
                                BlePacketAckFn packet_ack) noexcept;
    static Err ble_data_packet(void* user, const uint8_t* data, size_t len) noexcept;
    static Err hook_cancel_print(void* user, const CancelPrintParams& p,
                                 JsonWriter& w) noexcept;
    static Err hook_pause_print(void* user, JsonWriter& w) noexcept;
    static Err hook_resume_print(void* user, JsonWriter& w) noexcept;
    static Err hook_print_status(void* user, JsonWriter& w) noexcept;
    static Err hook_feed_paper(void* user, const FeedPaperParams& p,
                               JsonWriter& w) noexcept;
    static Err hook_cut_paper(void* user, JsonWriter& w) noexcept;

private:
    PrintService() noexcept = default;

    // Os 适配
    static uint64_t os_now_ms(void* user) noexcept;
    static Err os_print_row(void* user, const uint8_t* row, size_t len,
                            uint32_t row_index) noexcept;
    static void os_on_event(void* user, const PrintPipeline::Event& ev) noexcept;
    void emit_flow_window_() noexcept;   // 接收窗口变化时上报(节流)
    static void mock_delay(void* user, uint32_t ms) noexcept;
    static void os_on_hello(void* user) noexcept;
    static void os_on_packet(void* user, uint16_t packet_index) noexcept;
    Err ble_data_packet_(const uint8_t* data, size_t len) noexcept;
    void* ble_ack_user_ = nullptr;
    BleHelloAckFn ble_hello_ack_ = nullptr;
    BlePacketAckFn ble_packet_ack_ = nullptr;
    bool ble_transport_ = false;
    uint16_t ble_packet_bytes_ = 0;

    void enqueue_event_(const PrintPipeline::Event& ev) noexcept;
    static void bfp_hello_cb_(void* user) noexcept;
    static void bfp_frame_cb_(void* user, const BinFrameParser::Frame& f) noexcept;
    void buffered_print_step_() noexcept;   // 打印相:缓存出行(print 任务)
    void streaming_print_step_() noexcept;  // Band Streaming:band-major 一遍过
    Err move_print_scan_block_(const RasterMeta& first_row,
                               uint32_t rows_in_block) noexcept;
    // 顺序通道打印的纸轴运动:band 间进给 / plane 间回零。
    Err feed_paper_rows_(uint32_t rows, bool direction_high) noexcept;
    // 任务完成后的 X 归位:蛇形终点取决于 band 数奇偶,统一线性走回 0 位。
    Err park_x_() noexcept;
    // 完成序列:X 走回蛇形起点与 Y 走回页首并发执行(双轴同时运动)。
    void y_home_task_(void* arg) noexcept;
    static void y_home_task_trampoline_(void* arg) noexcept;
    Err home_xy_() noexcept;
    volatile bool y_home_done_ = false;
    Err y_home_result_ = Err::OK;
    uint32_t y_home_rows_ = 0;
    // Y 当前逻辑位置(自归零起的累计进给行数):归位量以此为上限,<0 不允许。
    uint32_t y_pos_rows_ = 0;
    uint32_t y_pos_um_ = 0;    // Y 当前绝对位置(软限位追踪,0=打印起点)
    // 多 Pass 执行计划与状态(§11;streaming 模式消费器)
    pass_strategy::PassPlan pass_plan_{};
    uint32_t pass_chunk_k_ = 0;      // 数据流内 chunk 计数(1 chunk = 1 band 全通道)
    uint32_t passes_ = 1;            // 每颜色轮次(start_print "passes")
    void finish_buffered_(PrintPipeline::Event::Kind kind, Err code) noexcept;
    void close_data_socket_() noexcept;
    void close_raw_socket_() noexcept;
    void finish_raw_(PrintPipeline::Event::Kind kind, Err code) noexcept;
    void accept_mqtt_chunk_(const uint8_t* data, size_t len) noexcept;
    void fail_mqtt_job_(Err code) noexcept;
    void request_close_data_() noexcept;
    void check_timeouts_(uint64_t now) noexcept;
    bool serialize_event_(const PrintPipeline::Event& ev, char* buf, size_t cap,
                          size_t* len) noexcept;

    static void rx_task_(void* arg) noexcept;
    static void decode_task_(void* arg) noexcept;
    static void print_task_(void* arg) noexcept;
    static void report_task_(void* arg) noexcept;

    PrintPipeline pipeline_;
    MockPrintheadHal printhead_{&mock_delay, nullptr};
    MockStepperHal stepper_{&mock_delay, nullptr};
    MockCutterHal cutter_{};
    MockSensorHal sensors_{};
    IPrintheadHal* printhead_hal_ = &printhead_;
    IStepperHal* stepper_hal_ = &stepper_;
    ICutterHal* cutter_hal_ = &cutter_;
    ISensorHal* sensors_hal_ = &sensors_;
    const PrintProfile* profile_ = nullptr;

    PlatformMemory* mem_ = nullptr;
    ControlPlane* plane_ = nullptr;
    uint8_t* row_carry_ = nullptr;  // PSRAM，start 时分配

    // 数据 socket 单属主约定（防并发 double-close / fd 复用后误操作导致崩溃）：
    //   data_fd_  仅 dat_tcp 任务（data_accept）写、rx 任务读；
    //   fd 的 shutdown/close 仅由 rx_task 执行；
    //   其他任务（ctrl 侧 tick/超时/终态清理）只置 close_req_ 请求标志。
    volatile int data_fd_ = -1;
    volatile bool token_used_ = false;
    volatile bool close_req_ = false;
    // uint32 毫秒（回绕安全差值比较；rx 与 ctrl 跨任务访问）
    volatile uint32_t last_rx_ms_ = 0;
    volatile int raw_fd_ = -1;
    volatile bool raw_active_ = false;
    volatile bool raw_close_req_ = false;
    volatile uint8_t raw_close_kind_ =
        static_cast<uint8_t>(PrintPipeline::Event::Kind::Failed);
    volatile Err raw_close_code_ = Err::DATA_CONNECTION_LOST;
    volatile uint32_t raw_chunks_ = 0;
    volatile uint64_t raw_bytes_ = 0;
    uint64_t raw_started_ms_ = 0;
    bool mqtt_transport_ = false;
    uint32_t mqtt_next_chunk_ = 0;
    uint32_t mqtt_total_chunks_ = 0;
    MqttChunkSequence mqtt_sequence_{};
    char mqtt_base_topic_[128] = {};
    char mqtt_device_id_[32] = {};
    // 图片指纹（端到端校验）：print 任务写，report 任务读
    volatile uint32_t fp_state_ = CRC32_INIT_STATE;
    volatile uint32_t fp_bytes_ = 0;

    // ---- 页缓存直通模式(整页缓冲,接收全速/打印定速/边收边显) ----
    bool buffered_ = false;
    bool raster_dispatch_planes_ = false;
    bool raster_interleaved_ = false;
    bool raster_planar_ = true;
    bool raster_sequential_ = false;
    uint8_t raster_channel_count_ = 1;
    RasterLayout raster_layout_ = RasterLayout::Unknown;
    uint32_t raster_bits_per_channel_ = 1;
    uint32_t raster_bytes_per_pixel_ = 0;
    RasterChannel raster_channel_order_[4] = {RasterChannel::Black};
    BinFrameParser bfp_rx_;             // 直通模式帧解析器
    volatile bool buf_receiving_ = false;
    volatile bool buf_printing_ = false;
    volatile bool buf_cancel_ = false;
    // Band Streaming 水位计量(任务书 §7.3/§7.6):启动阈值+高水位背压+水位上报。
    FlowMeter buf_flow_;
    volatile bool buf_paused_ = false;   // pause_print:暂停消费与运动(缓存续收)
    uint32_t last_flow_window_rows_ = 0xFFFFFFFF;  // flow_window 变化检测
    uint32_t starved_log_ms_ = 0;                  // 断流告警节流
    uint32_t rx_eagain_ms_ = 0;                    // rx EAGAIN 累计(停滞观测)
    uint64_t decompress_us_ = 0;                   // Band Streaming LZ4 解压累计耗时
    uint32_t decompress_calls_ = 0;                // 解压调用次数
    // 动态打印区宽(um,App 按纸型在安全区内选定,start_print 运行时设置)。
    uint32_t x_travel_um_ = 148000;
    bool buf_streaming_ = false;   // start_print streaming=true 时启用
    bool buf_started_ = false;     // 已过启动阈值,开始消费
    // 蛇形扫描的运行方向:每次成功扫描翻转,任务开始时重置为初始方向。
    bool scan_direction_high_ = true;
    BinFrameParser::JobConfig buf_cfg_{};
    uint32_t buf_carry_len_ = 0;
    volatile uint32_t buf_rows_stored_ = 0;
    volatile uint32_t buf_rows_printed_ = 0;
    uint32_t buf_total_rows_ = 0;
    uint32_t buf_job_timeout_ms_ = cfg::JOB_TOTAL_TIMEOUT_MS;
    uint32_t raster_rows_per_channel_ = 0;
    volatile uint64_t buf_recv_bytes_ = 0;
    volatile uint32_t buf_pkts_ = 0;
    uint64_t buf_started_ms_ = 0;
    char job_id_[cfg::JOB_ID_MAX + 1] = {0};
    uint32_t data_token_ = 0;
    bool cutter_after_finish_ = false;
    volatile uint32_t event_seq_ = 0;
    uint64_t last_stall_log_ms_ = 0;  // 接收停顿诊断日志节流
    uint64_t rx_dbg_total_ = 0;       // 本次任务累计接收字节（诊断）
    uint64_t last_rx_seen_bytes_ = 0;
    uint32_t last_rx_seen_ms_ = 0;    // tick 任务上次观察到 RX 字节推进的时刻
    uint64_t rx_stall_log_ms_ = 0;    // buffered RX 停顿诊断节流
    bool rx_dbg_first_ = false;       // 首包诊断日志标志
    void* event_queue_ = nullptr;  // QueueHandle_t
    volatile bool running_ = false;
};

}  // namespace ijpd

#endif  // IJPD_APP_PRINT_SERVICE_H
