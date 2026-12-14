// print_service.cpp —— 设备侧打印编排实现
#include "app/print_service.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "core/crc32.h"
#include "core/flow_meter.h"
#include "pass_strategy/pass_strategy.h"
#include "core/lz4_block.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "platform_esp/display_service.h"
#include "platform_esp/log_adapter.h"
#include "platform_esp/task_layout.h"
#include "printer_hal/tmc2209_stepper_hal.h"

namespace ijpd {
namespace {
constexpr const char* kTag = "print";
constexpr size_t kEventQueueDepth = 16;
constexpr uint32_t kMockStepsPerMm = Tmc2209StepperHal::kStepsPerMm;
// Productive X scan speed comes from stepper_motion_config.h. The return
// speed is exposed separately for a future explicit empty-traverse operation.
constexpr uint32_t kPrintScanFrequencyHz =
    Tmc2209StepperHal::kPrintScanFrequencyHz;
constexpr uint32_t kMockPrintheadRows = 180;
constexpr uint32_t kReturnFrequencyHz = Tmc2209StepperHal::kReturnFrequencyHz;

// 事件队列项
struct EventItem {
    PrintPipeline::Event ev;
    char job_id[cfg::JOB_ID_MAX + 1];
};

const char* status_text(const PrintPipeline::Event& ev) {
    switch (ev.kind) {
        case PrintPipeline::Event::Kind::Completed: return "completed";
        case PrintPipeline::Event::Kind::DoneWithWarning: return "done_with_warning";
        case PrintPipeline::Event::Kind::Cancelled: return "cancelled";
        case PrintPipeline::Event::Kind::Failed: return "error";
        default: return nullptr;
    }
}
}  // namespace

PrintService& PrintService::instance() noexcept {
    static PrintService s;
    return s;
}

bool PrintService::has_active_job() const noexcept {
    return pipeline_.active() || buffered_ || raw_active_ || data_fd_ >= 0 || raw_fd_ >= 0 ||
           close_req_ || raw_close_req_;
}

void PrintService::set_ble_data_callbacks(void* user, BleHelloAckFn hello_ack,
                                          BlePacketAckFn packet_ack) noexcept {
    ble_ack_user_ = user;
    ble_hello_ack_ = hello_ack;
    ble_packet_ack_ = packet_ack;
}

Err PrintService::ble_data_packet(void* user, const uint8_t* data, size_t len) noexcept {
    return static_cast<PrintService*>(user)->ble_data_packet_(data, len);
}

Err PrintService::ble_data_packet_(const uint8_t* data, size_t len) noexcept {
    if (!ble_transport_ || data == nullptr || len == 0 || !pipeline_.active()) {
        return Err::DATA_CONNECTION_LOST;
    }
    last_rx_ms_ = static_cast<uint32_t>(task_layout::now_ms());
    size_t offset = 0;
    while (offset < len) {
        size_t consumed = 0;
        const PrintPipeline::Pump result = pipeline_.rx_pump(
            data + offset, len - offset, &consumed);
        offset += consumed;
        if (result == PrintPipeline::Pump::Failed) return pipeline_.last_error();
        if (result == PrintPipeline::Pump::WouldBlock && consumed == 0) {
            return Err::QUEUE_TIMEOUT;
        }
    }
    return Err::OK;
}

void PrintService::set_hal_bundle(const PrinterHalBundle& bundle) noexcept {
    if (running_ || pipeline_.active() || buffered_ || raw_active_) return;
    printhead_hal_ = bundle.printhead != nullptr ? bundle.printhead : &printhead_;
    stepper_hal_ = bundle.stepper != nullptr ? bundle.stepper : &stepper_;
    cutter_hal_ = bundle.cutter != nullptr ? bundle.cutter : &cutter_;
    sensors_hal_ = bundle.sensors != nullptr ? bundle.sensors : &sensors_;
}

void PrintService::set_mqtt_context(const char* base_topic, const char* device_id) noexcept {
    if (base_topic == nullptr) {
        mqtt_base_topic_[0] = '\0';
    } else {
        strncpy(mqtt_base_topic_, base_topic, sizeof(mqtt_base_topic_) - 1);
        mqtt_base_topic_[sizeof(mqtt_base_topic_) - 1] = '\0';
    }
    if (device_id == nullptr) {
        mqtt_device_id_[0] = '\0';
    } else {
        strncpy(mqtt_device_id_, device_id, sizeof(mqtt_device_id_) - 1);
        mqtt_device_id_[sizeof(mqtt_device_id_) - 1] = '\0';
    }
}

void PrintService::mock_delay(void*, uint32_t ms) noexcept {
    vTaskDelay(pdMS_TO_TICKS(ms));
}

void PrintService::os_on_hello(void* user) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (!self->ble_transport_ || self->ble_hello_ack_ == nullptr) return;
    (void)self->ble_hello_ack_(self->ble_ack_user_, self->data_token_,
                               self->ble_packet_bytes_);
}

void PrintService::os_on_packet(void* user, uint16_t packet_index) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (!self->ble_transport_ || self->ble_packet_ack_ == nullptr) return;
    (void)self->ble_packet_ack_(self->ble_ack_user_, packet_index);
}

uint64_t PrintService::os_now_ms(void*) noexcept { return task_layout::now_ms(); }

// 图片指纹:对实际送达打印头的每个字节做流式 CRC32(zlib 同源),
// 任务终态回传给 App 比对 —— 端到端证明"芯片收到的 == App 发出的"。
// 单写者(print 任务),report 任务读取;32 位对齐读原子。
Err PrintService::os_print_row(void* user, const uint8_t* row, size_t len,
                               uint32_t row_index) noexcept {
    auto* self = static_cast<PrintService*>(user);
    self->fp_state_ = crc32_update(self->fp_state_, row, len);
    self->fp_bytes_ += len;
    self->last_rx_ms_ = static_cast<uint32_t>(task_layout::now_ms());
    DisplayService::instance().feed_row(row_index, row, len);

    RasterMeta meta{row_index, 0};
    const uint32_t plane_count = self->raster_channel_count_;
    if (self->raster_dispatch_planes_) {
        if (self->raster_rows_per_channel_ == 0) return Err::INVALID_ARGUMENT;
        if (self->raster_sequential_) {
            meta.plane_index = static_cast<uint8_t>(row_index / self->raster_rows_per_channel_);
            meta.row_index = row_index % self->raster_rows_per_channel_;
        } else {
            meta.plane_index = static_cast<uint8_t>(row_index / self->raster_rows_per_channel_);
            meta.row_index = row_index % self->raster_rows_per_channel_;
        }
        if (meta.plane_index >= plane_count) return Err::INVALID_ARGUMENT;
    }
    const Err print_result = self->printhead_hal_->submitRaster(row, len, meta);
    return print_result;
}

Err PrintService::move_print_scan_block_(const RasterMeta& first_row,
                                         uint32_t rows_in_block) noexcept {
    if (profile_ == nullptr || profile_->pixel_format != PixelFormat::CMYK1 ||
        !profile_->print_channels_sequentially || profile_->print_width_um == 0 ||
        raster_rows_per_channel_ == 0 || stepper_hal_ == nullptr ||
        !stepper_hal_->supports_print_motion()) {
        return Err::OK;
    }
    if (first_row.plane_index >= profile_->channel_count ||
        first_row.plane_index >= 4) {
        return Err::OK;
    }
    if (rows_in_block == 0 || rows_in_block > kMockPrintheadRows ||
        first_row.row_index >= raster_rows_per_channel_ ||
        rows_in_block > raster_rows_per_channel_ - first_row.row_index) {
        return Err::INVALID_ARGUMENT;
    }
    // Scan X on all sequential CMYK passes. the Y axis remains stationary.
    // 任务书 §4.2 第一阶段单向扫描:恒定左→右有效打印,到右端后以回程
    // 速度空程返回左端(不提交任何行),再由调用方 Y 步进。这消除了蛇形
    // 终点侧不确定性,每个任务/每 band 的起始侧恒为左端 0。
    const uint32_t x_steps = x_travel_um_ * kMockStepsPerMm / 1000u;
    constexpr bool kScanDirectionHigh = true;  // 单向:恒左→右
    const int64_t scan_started_us = esp_timer_get_time();
    Err result = stepper_hal_->move_for_print(
        StepperAxis::XCarriage, x_steps, kPrintScanFrequencyHz,
        kScanDirectionHigh, &buf_cancel_);
    int64_t scan_elapsed_ms =
        (esp_timer_get_time() - scan_started_us) / 1000;
    IJPD_LOGI(kTag, "CMYK X scan plane=%u band=%u rows=%u steps=%u max_hz=%u elapsed_ms=%lld result=%s",
              static_cast<unsigned>(first_row.plane_index),
              static_cast<unsigned>(first_row.row_index / kMockPrintheadRows),
              static_cast<unsigned>(rows_in_block),
              static_cast<unsigned>(x_steps),
              static_cast<unsigned>(kPrintScanFrequencyHz),
              static_cast<long long>(scan_elapsed_ms), err_name(result));
    // 空程返回:右→左,回程速度,不携带任何打印数据。
    if (result == Err::OK) {
        const int64_t return_started_us = esp_timer_get_time();
        result = stepper_hal_->move_for_print(
            StepperAxis::XCarriage, x_steps, kReturnFrequencyHz,
            !kScanDirectionHigh, &buf_cancel_);
        const int64_t return_elapsed_ms =
            (esp_timer_get_time() - return_started_us) / 1000;
        IJPD_LOGI(kTag, "CMYK X return plane=%u band=%u steps=%u elapsed_ms=%lld result=%s",
                  static_cast<unsigned>(first_row.plane_index),
                  static_cast<unsigned>(first_row.row_index / kMockPrintheadRows),
                  static_cast<unsigned>(x_steps),
                  static_cast<long long>(return_elapsed_ms), err_name(result));
    }
    // 单向模式每 band 结束都在左端 0,无需蛇形方向跟踪;归位(park)恒跳过。
    scan_direction_high_ = true;
    return result;
}

// 顺序通道打印的 Y 轴运动(模式 2:纸不动,打印头 XY 龙门)。
// band 间把头进给一个喷头高度;plane 末尾快速退回页首,使下一色从同一
// 物理行序开始(套印)。Y 正向 = 头向页尾;极性按机械安装标定。
// 任务完成后的 X 归位:蛇形扫描的终点侧取决于 band 数奇偶(偶序号 band
// 从左向右结束停在右端),完成任务时统一以线性打印速度走回起始 0 位。
// scan_direction_high_ 已被最后一笔翻转:为 true 表示下一笔向右,即头
// 当前停在左端(0),无需归位。
// ---------------------------------------------------------------------------
// Band Streaming(任务书 §6.2/§13 模式 B):数据按 band-major 组织——
// 每个 band 的全部颜色通道(C+M+Y+K)连续排列,收满一个 band 即可执行
// 一次 X 扫描(一遍过),整页 = bands 次扫描,替代顺序通道的 planes 倍扫描。
// 全局行序: row = band*band_rows_total + plane*band_rows + row_in_plane
void PrintService::streaming_print_step_() noexcept {
    // 暂停(§7.7):消费与运动停,接收继续(高水位背压自然截止)。
    while (buf_paused_ && !buf_cancel_) {
        emit_flow_window_();
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    // ---- Band Streaming 一遍过执行器(band-major) ----
    // 数据流(App band-major 打包):[band0: C,M,Y,K 各 180 行][band1: ...]...
    // 每个 chunk = 一个 band 的全通道块(band 行数 × planes 行)——
    // 收满一个 band 即一次 X 扫描喷全 CMYK,一遍过整页(任务书 §6.2)。
    const uint32_t planes = raster_channel_count_ > 0 ? raster_channel_count_ : 1;
    const uint32_t band_rows = kMockPrintheadRows;
    // 页高取任务数据实际行数(App 声明的 total_rows/planes)——纸型/图片
    // 尺寸各异(4寸 898 行),用 profile 的 print_height_px(2480) 会在末 band
    // 越界 8 行导致数据齐判定永不满足(接收完成后卡死的根因)。
    const uint32_t page_rows = buf_total_rows_ / planes;
    const uint32_t bands_total = (page_rows + band_rows - 1) / band_rows;
    const uint32_t band_index = pass_chunk_k_;
    if (band_index >= bands_total) return;

    const uint32_t page_band_rows_left = page_rows - band_index * band_rows;
    const uint32_t band_rows_actual =
        band_rows < page_band_rows_left ? band_rows : page_band_rows_left;
    const uint32_t chunk_rows = band_rows_actual * planes;
    const uint32_t chunk_row_start = buf_rows_printed_;

    // chunk 数据齐(§7.7:数据不足不喷墨)
    if (buf_rows_stored_ < chunk_row_start + chunk_rows) {
        // 断流告警(节流)
        const uint32_t now = static_cast<uint32_t>(task_layout::now_ms());
        const uint32_t since_rx = now - last_rx_ms_;
        if (buf_receiving_ && buf_flow_.watermark() == 0 &&
            since_rx > 5000u && now - starved_log_ms_ > 30000u) {
            starved_log_ms_ = now;
            PrintPipeline::Event ev{};
            ev.kind = PrintPipeline::Event::Kind::BufferStarved;
            ev.stats.buffer_rows = 0;
            enqueue_event_(ev);
            IJPD_LOGW(kTag, "buffer starved: waiting data (%ums idle)",
                      static_cast<unsigned>(since_rx));
        }
        // 等数据:让出 2ms 而非忙轮询(taskYIELD 只让同优先级,
        // print 独占 CPU1 会饿死 IDLE 触发 task_wdt)。
        vTaskDelay(pdMS_TO_TICKS(2));
        return;
    }

    // 提交 chunk 全部行(band 内平面×行;数据流序连续)
    const uint32_t bpr =
        static_cast<uint32_t>(buf_cfg_.total_bytes_uncompressed / buf_total_rows_);
    for (uint32_t p = 0; p < planes && !buf_cancel_; ++p) {
        for (uint32_t r = 0; r < band_rows_actual && !buf_cancel_; ++r) {
            const uint8_t* row = DisplayService::instance().peek_row(
                chunk_row_start + p * band_rows_actual + r);
            if (row == nullptr) {
                IJPD_LOGW(kTag, "streaming peek null: row=%u ctx(printed=%u band=%u/%u p=%u r=%u)",
                          static_cast<unsigned>(chunk_row_start + p * band_rows_actual + r),
                          static_cast<unsigned>(buf_rows_printed_),
                          static_cast<unsigned>(band_index),
                          static_cast<unsigned>(bands_total),
                          static_cast<unsigned>(p), static_cast<unsigned>(r));
                vTaskDelay(pdMS_TO_TICKS(2));
                return;  // 缺行:等
            }
            RasterMeta meta{r, static_cast<uint8_t>(p)};
            const Err e = printhead_hal_->submitRaster(row, bpr, meta);
            if (e != Err::OK) {
                IJPD_LOGW(kTag, "streaming submit failed: err=%s plane=%u row=%u",
                          err_name(e), static_cast<unsigned>(p),
                          static_cast<unsigned>(r));
                finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
                return;
            }
            fp_state_ = crc32_update(fp_state_, row, bpr);
            fp_bytes_ += bpr;
        }
    }
    if (buf_cancel_) return;

    // X 单向扫描 + 空程返回(§4.2)
    const uint32_t x_steps = x_travel_um_ * kMockStepsPerMm / 1000u;
    const int64_t scan_started_us = esp_timer_get_time();
    Err result = stepper_hal_->move_for_print(
        StepperAxis::XCarriage, x_steps, kPrintScanFrequencyHz, true, &buf_cancel_);
    IJPD_LOGI(kTag, "BS X scan band=%u/%u rows=%u elapsed_ms=%lld result=%s",
              static_cast<unsigned>(band_index),
              static_cast<unsigned>(bands_total),
              static_cast<unsigned>(band_rows_actual),
              static_cast<long long>((esp_timer_get_time() - scan_started_us) / 1000),
              err_name(result));
    if (result == Err::OK) {
        const int64_t rt = esp_timer_get_time();
        // X 空程传动比补偿:实测每 band 空程过冲——指令按有符号补偿修正
        //(负宏经无符号乘法会溢出成巨数,导致参数校验拒绝)。
        const int64_t comp_steps =
            static_cast<int64_t>(IJPD_X_RETURN_COMP_UM) *
            static_cast<int64_t>(kMockStepsPerMm) / 1000;
        const uint32_t x_return_steps = static_cast<uint32_t>(
            static_cast<int64_t>(x_steps) + comp_steps > 0
                ? static_cast<int64_t>(x_steps) + comp_steps : 1);
        result = stepper_hal_->move_for_print(
            StepperAxis::XCarriage, x_return_steps, kReturnFrequencyHz, false, &buf_cancel_);
        IJPD_LOGI(kTag, "BS X return band=%u elapsed_ms=%lld result=%s",
                  static_cast<unsigned>(band_index),
                  static_cast<long long>((esp_timer_get_time() - rt) / 1000),
                  err_name(result));
    }
    if (result != Err::OK) {
        finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
        return;
    }

    // 推进 + 进度事件(所有 band 统一,含末 band)
    buf_rows_printed_ = chunk_row_start + chunk_rows;
    buf_flow_.consume(chunk_rows);

    // 预览推进(与 Channel Mode 同模式):band 完成时按行喂显示。
    // 显式平面坐标:变长末 band(尾行数 < band_rows)的流序号无法被
    // 显示侧固定 band_rows 除法正确还原平面/行号,直接给定 plane/源行。
    // planar 光栅的预览由打印侧驱动(接收侧只对 interleaved 即时预览)。
    for (uint32_t p = 0; p < planes; ++p) {
        for (uint32_t r = 0; r < band_rows_actual; ++r) {
            const uint32_t row_index = chunk_row_start + p * band_rows_actual + r;
            const uint8_t* row = DisplayService::instance().peek_row(row_index);
            if (row != nullptr) {
                DisplayService::instance().feed_row_planar(
                    p, band_index * band_rows + r, row, bpr);
            }
        }
    }

    PrintPipeline::Event ev{};
    ev.kind = PrintPipeline::Event::Kind::Progress;
    ev.state = JobState::Draining;
    ev.stats.packets_received = buf_pkts_;
    ev.stats.packets_decoded = buf_pkts_;
    ev.stats.bytes_decoded = buf_recv_bytes_;
    ev.stats.bytes_printed = buf_rows_printed_ * bpr;
    ev.stats.buffer_rows = buf_flow_.watermark();
    enqueue_event_(ev);
    emit_flow_window_();

    // ---- Y 运动 ----
    const bool last_band = (band_index + 1 >= bands_total);
    if (!last_band) {
        // band 间 Y 步进一个喷头高度(正向)
        const Err motion = feed_paper_rows_(band_rows, true);
        if (motion != Err::OK) {
            finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
            return;
        }
        y_pos_rows_ += band_rows;
    } else {
        // 末 band:并发归位 0,0 后完成。
        y_home_rows_ = y_pos_rows_;
        const Err home_err = home_xy_();
        if (home_err != Err::OK) {
            finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
            return;
        }
        y_pos_rows_ = 0;
        finish_buffered_(PrintPipeline::Event::Kind::Completed, Err::OK);
        return;
    }

    pass_chunk_k_ += 1;
}

Err PrintService::park_x_() noexcept {
    if (stepper_hal_ == nullptr || scan_direction_high_) return Err::OK;
    const uint32_t steps = IJPD_X_PRINT_TRAVEL_MM * kMockStepsPerMm;
    const int64_t started_us = esp_timer_get_time();
    const Err result = stepper_hal_->move_for_print(
        StepperAxis::XCarriage, steps, kPrintScanFrequencyHz,
        false, &buf_cancel_);
    IJPD_LOGI(kTag, "X park steps=%u elapsed_ms=%lld result=%s",
              static_cast<unsigned>(steps),
              static_cast<long long>((esp_timer_get_time() - started_us) / 1000),
              err_name(result));
    return result;
}

// Y 归位任务:与 X 归位并发(各自独立驱动器+独立 RMT 通道,按轴锁互斥)。
void PrintService::y_home_task_trampoline_(void* arg) noexcept {
    static_cast<PrintService*>(arg)->y_home_task_(arg);
}

void PrintService::y_home_task_(void* arg) noexcept {
    (void)arg;
    y_home_result_ = feed_paper_rows_(y_home_rows_, false);
    y_home_done_ = true;
    vTaskDelete(nullptr);
}

// 完成序列:X 走回蛇形起点、Y 走回页首,双轴同时运动(对角线归位)。
// Y 归位量由调用方写入 y_home_rows_。任一轴失败以 HAL_FAULT 上报。
Err PrintService::home_xy_() noexcept {
    if (stepper_hal_ == nullptr) return Err::OK;
    y_home_done_ = false;
    y_home_result_ = Err::OK;
    BaseType_t created = xTaskCreatePinnedToCore(
        y_home_task_trampoline_, "yhome", task_layout::kStackPrint, this,
        task_layout::kPrioPrint, nullptr, 1);
    if (created != pdPASS) {
        // 任务创建失败:串行退化,仍保证归位。
        const Err y_err = feed_paper_rows_(y_home_rows_, false);
        const Err x_err = park_x_();
        return y_err != Err::OK ? y_err : x_err;
    }
    const Err x_err = park_x_();
    while (!y_home_done_) vTaskDelay(1);
    return x_err != Err::OK ? x_err : y_home_result_;
}

Err PrintService::feed_paper_rows_(uint32_t rows, bool direction_high) noexcept {    if (stepper_hal_ == nullptr || rows == 0) return Err::OK;
    const uint32_t dpi = profile_ != nullptr ? profile_->dpi : 0;
    if (dpi == 0) return Err::OK;
    uint32_t um = static_cast<uint32_t>(
        (static_cast<uint64_t>(rows) * 25400u + dpi / 2u) / dpi);
    if (um == 0) return Err::OK;
    // 行程比例标定:进给与回零同比例修正,色间回零才能精确归零。
    um = static_cast<uint32_t>(
        static_cast<uint64_t>(um) *
        (1000000u + IJPD_Y_TRAVEL_COMPENSATION_PPM) / 1000000u);
    // 回零丢步补偿:正向 band 进给的累积丢步在回零时一次性补回,
    // 使每次色间归位都精确落在原点(偏差恒定可重复,实测 -2.4mm)。
    if (!direction_high) {
        um = static_cast<uint32_t>(
            static_cast<int64_t>(um) + IJPD_Y_HOME_LOSTSTEP_COMP_UM);
    }
    // Y 回零传动比补偿(行程相关,两点实测拟合):C(D)=BASE+SLOPE*D。
    // 固定项吸收启停丢步,斜率项吸收皮带弹性。
    if (!direction_high) {
        const int64_t comp_um = static_cast<int64_t>(um) +
            (IJPD_Y_HOME_COMP_BASE_UM +
             IJPD_Y_HOME_COMP_SLOPE_UM_PER_MM *
                 static_cast<int64_t>(um) / 1000);
        um = comp_um > 0 ? static_cast<uint32_t>(comp_um) : 0;
    }
    FeedRequest req{};
    req.distance_um = um;
    // 进给用工作速度;回零(整页 297mm)用回程速度,均受 HAL 轴上限钳制。
    req.um_per_second = (direction_high ? IJPD_Y_FEED_SPEED_MM_S
                                        : IJPD_Y_RETURN_SPEED_MM_S) * 1000u;
    req.direction_high = direction_high;
    uint32_t moved_um = 0;
    // Y 位置追踪(软限位基准):进给累加/回零扣减(钳 0)。
    if (direction_high) {
        y_pos_um_ += um;
    } else {
        y_pos_um_ = y_pos_um_ > um ? y_pos_um_ - um : 0;
    }
    const int64_t started_us = esp_timer_get_time();
    const Err result = stepper_hal_->feed(req, &moved_um);
    const int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;
    IJPD_LOGI(kTag, "CMYK Y %s rows=%u um=%u pos_um=%u elapsed_ms=%lld result=%s",
              direction_high ? "feed" : "home",
              static_cast<unsigned>(rows), static_cast<unsigned>(um),
              static_cast<unsigned>(y_pos_um_),
              static_cast<long long>(elapsed_ms), err_name(result));
    return result;
}

// ---------------------------------------------------------------- 事件

void PrintService::os_on_event(void* user, const PrintPipeline::Event& ev) noexcept {
    auto* self = static_cast<PrintService*>(user);
    self->enqueue_event_(ev);
    // 终态事件即刻请求数据连接关闭(不等 100ms tick):大幅收窄
    // [任务终态 → 新任务 start_print] 窗口内 data_fd_ 残留导致
    // 新任务数据连接被拒的竞态。
    if (ev.kind != PrintPipeline::Event::Kind::Progress) {
        IJPD_LOGW(kTag, "job terminal: kind=%d code=%s", static_cast<int>(ev.kind),
                  err_name(ev.code));
        DisplayService::instance().end_job();
        // 自动缓存审计:任务结束应归还全部槽位(PSRAM);异常驻留=泄漏,
        // 立即暴露以便定位。顺带打印堆水位。
        if (!self->pipeline_.all_slots_free()) {
            IJPD_LOGE(kTag, "slot leak after job (slots not all free)");
        }
        IJPD_LOGI(kTag, "mem after job: psram_free=%u heap_free=%u",
                  static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                  static_cast<unsigned>(esp_get_free_heap_size()));
        self->request_close_data_();
    }
}

void PrintService::enqueue_event_(const PrintPipeline::Event& ev) noexcept {
    if (event_queue_ == nullptr) return;
    EventItem item;
    item.ev = ev;
    strncpy(item.job_id, job_id_, sizeof(item.job_id) - 1);
    item.job_id[sizeof(item.job_id) - 1] = '\0';
    if (xQueueSendToBack(static_cast<QueueHandle_t>(event_queue_), &item, 0) != pdTRUE) {
        IJPD_LOGW(kTag, "event queue full, dropped kind=%d", static_cast<int>(ev.kind));
    }
}

bool PrintService::serialize_event_(const PrintPipeline::Event& ev, char* buf,
                                    size_t cap, size_t* len) noexcept {
    const uint32_t seq = event_seq_ + 1;
    event_seq_ = seq;
    char msg_id[16];
    snprintf(msg_id, sizeof(msg_id), "evt-%04u", static_cast<unsigned>(seq));

    JsonWriter w(buf, cap);
    if (!w.begin_object()) return false;
    if (!w.kv_cstr("msg_id", msg_id)) return false;
    // 事件名:通知类(FlowWindow/BandBuffered/BufferStarved)独立事件名,
    // 其余维持 print_progress/print_finished 二分。
    const char* event_name = nullptr;
    switch (ev.kind) {
        case PrintPipeline::Event::Kind::FlowWindow:    event_name = "flow_window"; break;
        case PrintPipeline::Event::Kind::BandBuffered:  event_name = "band_buffered"; break;
        case PrintPipeline::Event::Kind::BufferStarved: event_name = "buffer_starved"; break;
        default: break;
    }
    const bool terminal_ev = event_name == nullptr &&
        ev.kind != PrintPipeline::Event::Kind::Progress;
    if (event_name != nullptr) {
        // 通知类事件:轻量 JSON(event + job_id + buffer_rows)
        if (!w.kv_cstr("cmd", event_name)) return false;
        if (!w.key("data") || !w.begin_object()) return false;
        if (!w.kv_cstr("job_id", job_id_)) return false;
        if (!w.kv_i64("buffer_rows", ev.stats.buffer_rows)) return false;
        if (!w.kv_i64("band_index", static_cast<int64_t>(ev.duration_ms))) return false;
        if (!w.kv_bool("can_receive", ev.stats.queue_watermark != 0)) return false;
        if (!w.end_object()) return false;
        if (!w.end_object()) return false;
        *len = w.length();
        return true;
    }
    if (!w.kv_cstr("cmd", terminal_ev ? "print_finished" : "print_progress")) return false;
    if (!w.key("data") || !w.begin_object()) return false;

    const bool ok = ev.kind == PrintPipeline::Event::Kind::Completed ||
                    ev.kind == PrintPipeline::Event::Kind::DoneWithWarning ||
                    ev.kind == PrintPipeline::Event::Kind::Progress;
    if (!w.kv_bool("success", ok)) return false;

    if (!w.key("result")) {
        return false;
    }
    if (!ok) {
        if (!w.value_null()) return false;
    } else if (!w.begin_object()) {
        return false;
    } else {
        const Stats::Snapshot& s = ev.stats;
        if (!w.kv_cstr("job_id", job_id_)) return false;
        if (!w.kv_cstr("status", terminal_ev ? status_text(ev) : job_state_name(ev.state)))
            return false;
        if (!w.kv_i64("packets_received", s.packets_received)) return false;
        if (!w.kv_i64("packets_decoded", s.packets_decoded)) return false;
        if (terminal_ev) {
            if (!w.kv_i64("bytes_printed", s.bytes_printed)) return false;
            if (!w.kv_i64("buffer_rows", s.buffer_rows)) return false;
            if (!w.kv_i64("duration_ms", static_cast<int64_t>(ev.duration_ms))) return false;
            // 图片指纹:App 侧对发送载荷算同源 CRC32 比对,证明端到端一致
            if (!w.kv_i64("decoded_bytes", static_cast<int64_t>(fp_bytes_))) return false;
            // Phase 4 性能:LZ4 解压累计(仅 streaming+LZ4 任务非零)
            if (!w.kv_i64("decompress_ms",
                          static_cast<int64_t>(decompress_us_ / 1000))) return false;
            if (!w.kv_i64("decompress_calls",
                          static_cast<int64_t>(decompress_calls_))) return false;
            if (!w.kv_i64("decoded_crc32",
                          static_cast<int64_t>(crc32_final(fp_state_)))) {
                return false;
            }
            if (!w.key("warning")) {
                return false;
            }
            if (ev.kind == PrintPipeline::Event::Kind::DoneWithWarning) {
                if (!w.value_cstr(err_name(ev.code))) return false;
            } else if (!w.value_null()) {
                return false;
            }
        } else {
            if (!w.kv_i64("bytes_decoded", s.bytes_decoded)) return false;
            if (!w.kv_i64("bytes_printed", s.bytes_printed)) return false;
            if (!w.kv_i64("queue_watermark", s.queue_watermark)) return false;
            if (!w.kv_i64("queue_watermark_max", s.queue_watermark_max)) return false;
            if (!w.kv_i64("throughput_bps", s.throughput_bps)) return false;
        }
        if (!w.end_object()) return false;
    }

    if (!w.key("error")) return false;
    if (ok) {
        if (!w.value_null()) return false;
    } else {
        if (!w.begin_object()) return false;
        if (!w.kv_cstr("code", err_name(ev.code))) return false;
        if (!w.kv_cstr("message", err_default_message(ev.code))) return false;
        if (!w.end_object()) return false;
    }
    if (!w.end_object()) return false;
    if (!w.end_object()) return false;
    if (!w.end_frame()) return false;
    *len = w.length();
    return w.ok();
}

// ---------------------------------------------------------------- 启动

Err PrintService::start(PlatformMemory* mem, ControlPlane* plane) noexcept {
    if (mem == nullptr || plane == nullptr) return Err::INVALID_ARGUMENT;
    mem_ = mem;
    plane_ = plane;

    row_carry_ = static_cast<uint8_t*>(heap_caps_malloc(cfg::SLOT_SIZE, MALLOC_CAP_SPIRAM));
    if (row_carry_ == nullptr) {
        IJPD_LOGE(kTag, "row carry alloc failed");
        return Err::PSRAM_UNAVAILABLE;
    }

    event_queue_ = xQueueCreate(kEventQueueDepth, sizeof(EventItem));
    if (event_queue_ == nullptr) return Err::OUT_OF_MEMORY;

    running_ = true;
    Err e = task_layout::spawn("rx", rx_task_, this, 0, task_layout::kPrioRx,
                               task_layout::kStackRx);
    if (e == Err::OK) {
        e = task_layout::spawn("decode", decode_task_, this, 1, task_layout::kPrioDecode,
                               task_layout::kStackDecode);
    }
    if (e == Err::OK) {
        e = task_layout::spawn("print", print_task_, this, 1, task_layout::kPrioPrint,
                               task_layout::kStackPrint);
    }
    if (e == Err::OK) {
        e = task_layout::spawn("report", report_task_, this, 0, task_layout::kPrioReport,
                               task_layout::kStackReport);
    }
    if (e != Err::OK) {
        running_ = false;
        return e;
    }

    (void)stepper_hal_->begin();
    (void)printhead_hal_->begin(PrintheadConfig{0, 200, 0});  // 由 start_print 重新 begin
    IJPD_LOGI(kTag, "print service started (mock hal)");
    return Err::OK;
}

// ---------------------------------------------------------------- Router 钩子

Err PrintService::hook_start_print(void* user, const StartPrintParams& p,
                                   JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    self->ble_transport_ = false;
    if (self->pipeline_.active() || self->raw_active_) {
        return Err::JOB_ALREADY_RUNNING;
    }
    // 上一任务已终态但数据 socket 清理尚未完成(rx_task 异步执行):
    // 此时接受新任务会在数据连接接入时被拒。直接回忙,客户端稍后重试即可
    // (清理通常在微秒~毫秒级完成)。
    if (self->data_fd_ >= 0 || self->raw_fd_ >= 0 || self->close_req_) {
        return Err::JOB_ALREADY_RUNNING;
    }
    if (!self->mem_->psram_available) {
        return Err::PSRAM_UNAVAILABLE;
    }
    if (p.transport == StartPrintTransport::Mqtt &&
        self->mqtt_base_topic_[0] == '\0') {
        return Err::UNSUPPORTED;
    }

    // 任务参数 -> pipeline 配置
    PrintPipeline::Config cfg;
    cfg.job_id = self->job_id_;
    strncpy(self->job_id_, p.job_id, sizeof(self->job_id_) - 1);
    self->job_id_[sizeof(self->job_id_) - 1] = '\0';
    cfg.job_id = self->job_id_;
    esp_fill_random(&cfg.data_token, sizeof(cfg.data_token));
    self->data_token_ = cfg.data_token;
    self->token_used_ = false;
    self->mqtt_transport_ = p.transport == StartPrintTransport::Mqtt;
    self->mqtt_next_chunk_ = 0;
    self->mqtt_total_chunks_ = 0;
    self->mqtt_sequence_.reset();
    self->cutter_after_finish_ = p.cutter_after_finish;
    cfg.total_packets = p.total_packets;
    cfg.total_bytes_uncompressed = p.total_bytes_uncompressed;
    cfg.nominal_packet_bytes = static_cast<uint16_t>(p.nominal_packet_bytes);
    cfg.last_packet_bytes = static_cast<uint16_t>(p.last_packet_bytes);
    cfg.bytes_per_row = p.bytes_per_row;
    cfg.total_rows = p.total_rows;
    cfg.compression = p.compression;
    cfg.integrity = p.integrity;
    cfg.data_mode = p.mode;
    self->ble_transport_ = p.transport == StartPrintTransport::Ble;
    if (self->ble_transport_) {
        if (self->ble_ack_user_ == nullptr || self->ble_hello_ack_ == nullptr ||
            self->ble_packet_ack_ == nullptr) {
            self->ble_transport_ = false;
            return Err::UNSUPPORTED;
        }
        self->ble_packet_bytes_ = static_cast<uint16_t>(
            p.nominal_packet_bytes > ble_data::kLogicalPacketBytes
                ? ble_data::kLogicalPacketBytes
                : p.nominal_packet_bytes);
        if (p.mode != StartPrintMode::Raster || p.compression != Compression::None ||
            p.integrity != Integrity::Crc32 ||
            p.nominal_packet_bytes != self->ble_packet_bytes_) {
            return Err::INVALID_ARGUMENT;
        }
    }
    cfg.raw_chunk_bytes = 512;  // escpos 转发块（Profile 细化后由 profile 提供）
    for (size_t i = 0; i < cfg::COMPRESSED_BUF_COUNT; ++i) {
        cfg.comp_buf[i] = self->mem_->comp[i];
    }
    cfg.slot_memory = self->mem_->slots;
    cfg.slot_count = cfg::SLOT_COUNT;
    cfg.slot_size = cfg::SLOT_SIZE;
    cfg.row_carry = self->row_carry_;

    // Generic raster contract is populated once from the selected head profile
    // and request metadata. Both display and printhead receive rows from the
    // same page cache; each consumer owns its own interpretation of that row.
    const uint32_t d_bits = p.pixel_bits > 0 ? p.pixel_bits : 1;
    const uint32_t d_planes = p.image_planes > 0 ? p.image_planes : 1;
    const uint32_t d_width = self->profile_ != nullptr
        ? self->profile_->print_width_px
        : (p.raster_layout == RasterLayout::Interleaved
            ? p.bytes_per_row * 8 / (d_bits * d_planes)
            : p.bytes_per_row * 8 / d_bits);
    const RasterLayout raster_layout = self->profile_ != nullptr
        ? self->profile_->raster_layout : p.raster_layout;
    const uint32_t packed_pixel_bits = raster_layout == RasterLayout::Interleaved
        ? d_bits * d_planes : 0;
    const uint32_t profile_rows = self->profile_ != nullptr && self->profile_->print_height_px > 0
        ? self->profile_->print_height_px
        : (raster_layout == RasterLayout::Planar ? p.total_rows / d_planes : p.total_rows);
    const uint32_t display_rows = profile_rows;
    RasterChannel display_order[8] = {};
    for (uint32_t i = 0; i < d_planes && i < 8; ++i) {
        display_order[i] = p.channel_order_count > i
            ? p.channel_order[i] : RasterChannel::Black;
    }
    const uint32_t display_width_um = self->profile_ != nullptr
        ? self->profile_->print_width_um : 0;
    const uint32_t display_dpi = self->profile_ != nullptr ? self->profile_->dpi : 0;
    // Buffered printing requires the complete raster page to fit the shared
    // display cache. Larger interleaved rows stay on the streaming pipeline;
    // the display can still preview each row while the HAL consumes it.
    const bool fits_page = d_planes <= 4 && p.bytes_per_row <= 384 &&
        display_rows <= 4000;
    self->raster_channel_count_ = static_cast<uint8_t>(d_planes);
    self->raster_planar_ = raster_layout == RasterLayout::Planar;
    self->raster_interleaved_ = raster_layout == RasterLayout::Interleaved;
    self->raster_layout_ = raster_layout;
    self->raster_bits_per_channel_ = d_bits;
    self->raster_bytes_per_pixel_ = p.bytes_per_pixel;
    for (uint32_t i = 0; i < d_planes && i < 4; ++i) {
        self->raster_channel_order_[i] = display_order[i];
    }
    self->raster_dispatch_planes_ = self->raster_planar_ && self->raster_channel_count_ > 1;
    self->raster_sequential_ = self->raster_dispatch_planes_ &&
        self->profile_ != nullptr && self->profile_->print_channels_sequentially;
    // RIG LIMIT 防御层:profile 已是 A5(2480 行),此钳制作为机械限位的
    // 第二道防线保留(profile 未来恢复 A4 时仍受底板约束)。
    self->raster_rows_per_channel_ = profile_rows > 2480u ? 2480u : profile_rows;
    self->buffered_ = p.transport != StartPrintTransport::Ble && fits_page &&
    DisplayService::instance().begin_job(
            d_width, display_rows, d_bits, d_planes, p.bytes_per_row,
            display_order, d_planes,
            raster_layout == RasterLayout::Interleaved,
            p.bytes_per_pixel > 0 ? p.bytes_per_pixel : 1,
            display_width_um, display_dpi, packed_pixel_bits) == Err::OK;
    if (self->buffered_) {
        // 直通模式:不走槽池流水线,本地帧解析 + 页缓存
        self->buf_cfg_ = BinFrameParser::JobConfig{};
        self->buf_cfg_.data_token = cfg.data_token;
        self->buf_cfg_.total_packets = p.total_packets;
        self->buf_cfg_.total_bytes_uncompressed = p.total_bytes_uncompressed;
        self->buf_cfg_.nominal_packet_bytes =
            static_cast<uint16_t>(p.nominal_packet_bytes);
        self->buf_cfg_.last_packet_bytes =
            static_cast<uint16_t>(p.last_packet_bytes);
        self->buf_cfg_.compression = p.compression;
        self->buf_cfg_.integrity = p.integrity;
        self->buf_carry_len_ = 0;
        self->buf_rows_stored_ = 0;
        self->buf_rows_printed_ = 0;
        self->buf_total_rows_ = p.total_rows;
        self->buf_job_timeout_ms_ = cfg::JOB_TOTAL_TIMEOUT_MS;
        const bool print_x_scans = self->profile_ != nullptr &&
            self->profile_->pixel_format == PixelFormat::CMYK1 &&
            self->profile_->print_channels_sequentially &&
            self->profile_->channel_count != 0 &&
            self->profile_->channel_count <= 4 &&
            self->profile_->channel_order[0] == RasterChannel::Cyan &&
            self->stepper_hal_ != nullptr &&
            self->stepper_hal_->supports_print_motion();
        if (print_x_scans) {
            const uint32_t rows_per_plane = p.total_rows / d_planes;
            const uint32_t scan_count =
                (rows_per_plane + kMockPrintheadRows - 1u) / kMockPrintheadRows;
            const uint64_t x_steps =
                (static_cast<uint64_t>(self->profile_->print_width_um) *
                     kMockStepsPerMm + 500u) / 1000u;
            const uint64_t scan_ms =
                (x_steps * 1000u + kPrintScanFrequencyHz - 1u) /
                    kPrintScanFrequencyHz + 1000u;
            const uint64_t total_scan_count =
                static_cast<uint64_t>(scan_count) * self->profile_->channel_count;
            const uint64_t job_timeout = cfg::JOB_TOTAL_TIMEOUT_MS +
                                         scan_ms * total_scan_count;
            self->buf_job_timeout_ms_ = job_timeout > UINT32_MAX
                ? UINT32_MAX : static_cast<uint32_t>(job_timeout);
            IJPD_LOGI(kTag, "CMYK X scans=%u timeout=%ums",
                      static_cast<unsigned>(total_scan_count),
                      static_cast<unsigned>(self->buf_job_timeout_ms_));
        }
        self->buf_recv_bytes_ = 0;
        self->buf_pkts_ = 0;
        self->buf_started_ms_ = task_layout::now_ms();
        self->buf_receiving_ = true;
        self->buf_printing_ = self->mqtt_transport_;
        self->buf_cancel_ = false;
        // 每个任务从同一起始侧开始蛇形扫描(上任务结束方向不继承)。
        self->scan_direction_high_ = true;
        self->y_pos_um_ = 0;  // 任务起点=人工置 0(软限位基准)
        // Band Streaming 水位参数:2 band 启动阈值,6 band 高水位背压。
        self->buf_streaming_ = p.streaming;
        self->passes_ = p.passes != 0 ? p.passes : 1u;
        // 动态打印区(§4.4):App 按纸型/图片在安全区(195×255mm)内选定,
        // X 行程随之运行时确定;超安全区拒绝(机械防护)。
        constexpr uint32_t kSafeWidthUm = 195000u;
        constexpr uint32_t kSafeHeightRows = 3011u;  // 255mm @300dpi
        if (p.print_width_um > kSafeWidthUm) {
            IJPD_LOGW(kTag, "print_width_um=%u exceeds safe area %u",
                      static_cast<unsigned>(p.print_width_um),
                      static_cast<unsigned>(kSafeWidthUm));
            return Err::INVALID_ARGUMENT;
        }
        if (p.total_rows > kSafeHeightRows * d_planes) {
            IJPD_LOGW(kTag, "total_rows=%u exceeds safe area rows=%u",
                      static_cast<unsigned>(p.total_rows),
                      static_cast<unsigned>(kSafeHeightRows * d_planes));
            return Err::INVALID_ARGUMENT;
        }
        self->x_travel_um_ = p.print_width_um != 0 ? p.print_width_um
                                                   : kSafeWidthUm;
        self->buf_started_ = !p.streaming;  // 非流式沿用旧行为(到位即打)
        self->buf_flow_.configure(kMockPrintheadRows, /*start_bands*/ 2,
                                  /*high_bands*/ 6);
        // 多 Pass 计划(§11):passes=1 退化为每平面单轮(与现有 band-major 一致;
        // slices 展开序 = App 数据打包序)。
        self->pass_chunk_k_ = 0;
        self->pass_plan_ = pass_strategy::make_interleaved(
            static_cast<uint32_t>(d_planes), static_cast<uint32_t>(profile_rows),
            kMockPrintheadRows, self->passes_);
        self->buf_flow_.produce(0);
        self->buf_flow_.consume(0);
        if (self->bfp_rx_.begin_job(self->buf_cfg_) != Err::OK ||
            self->bfp_rx_.set_payload_buffer(self->mem_->comp[0],
                                             cfg::MAX_PACKET_COMPRESSED_SIZE)
                != Err::OK) {
            self->buffered_ = false;
            self->buf_receiving_ = false;
            DisplayService::instance().end_job();
        } else {
            IJPD_LOGI(kTag, "buffered job: page-cache passthrough (rx unthrottled)");
        }
    } else {
        DisplayService::instance().end_job();  // 容量不满足:显示本任务不还原
    }

    PrintPipeline::Os os;
    os.user = self;
    os.now_ms = os_now_ms;
    os.print_row = os_print_row;
    os.on_hello = os_on_hello;
    os.on_packet = os_on_packet;
    os.on_event = os_on_event;

    PrintheadConfig ph{};
    ph.row_bytes = p.bytes_per_row;
    ph.rows_per_second = 10000;
    // Band Streaming 按喷头 band 高切平面(Mock 单调校验与提交序一致);
    // 顺序通道仍按整平面行数。
    ph.rows_per_plane = self->buf_streaming_ ? kMockPrintheadRows
                                             : self->raster_rows_per_channel_;
    ph.plane_count = static_cast<uint8_t>(d_planes);
    ph.channel_count = static_cast<uint8_t>(self->profile_ != nullptr
        ? self->profile_->channel_count : d_planes);
    ph.pixel_bits = static_cast<uint8_t>(self->profile_ != nullptr
        ? self->profile_->bits_per_channel() : d_bits);
    // 数据实际像素宽(bpr×8/位,含行尾填充):窄纸型为喷头子集。
    ph.pixel_width = p.pixel_bits > 0
        ? p.bytes_per_row * 8u / p.pixel_bits
        : d_width;
    ph.raster_layout = raster_layout;
    ph.sequential_channels = self->raster_sequential_;
    // Band Streaming 的提交序(平面×band 行)由数据组织保证,Mock 行单调
    // 校验不适用(末 band 行数 < band_rows 会误判)。
    ph.disable_monotonic = self->buf_streaming_;
    ph.dispatch_planar_rows = self->raster_dispatch_planes_;
    for (uint32_t i = 0; i < ph.channel_count && i < 4; ++i) {
        ph.channel_order[i] = self->profile_ != nullptr
            ? self->profile_->channel_order[i] : display_order[i];
    }
    const Err begin_err = self->printhead_hal_->begin(ph);
    IJPD_LOGI(kTag, "printhead begin: err=%s row_bytes=%u rows_per_plane=%u "
                    "planes=%u ch=%u bits=%u w=%u seq=%d disp=%d layout=%d",
              err_name(begin_err), static_cast<unsigned>(ph.row_bytes),
              static_cast<unsigned>(ph.rows_per_plane),
              static_cast<unsigned>(ph.plane_count),
              static_cast<unsigned>(ph.channel_count),
              static_cast<unsigned>(ph.pixel_bits),
              static_cast<unsigned>(ph.pixel_width),
              ph.sequential_channels ? 1 : 0, ph.dispatch_planar_rows ? 1 : 0,
              static_cast<int>(ph.raster_layout));

    if (!self->buffered_) {
        // 还原显示(旧路径):像素宽 = 每行字节数×8/位深;像素高 = 总行数/平面数
        if (p.bytes_per_row > 0 && display_rows > 0) {
            (void)DisplayService::instance().begin_job(
                d_width, display_rows, d_bits, d_planes, p.bytes_per_row,
                display_order, d_planes,
                raster_layout == RasterLayout::Interleaved,
                p.bytes_per_pixel > 0 ? p.bytes_per_pixel : 1,
                display_width_um, display_dpi, packed_pixel_bits);
        }
    }

    if (!self->buffered_) {
        const Err e = self->pipeline_.start(cfg, os);
        if (e != Err::OK) return e;
    }
    self->fp_state_ = CRC32_INIT_STATE;
    self->fp_bytes_ = 0;
    self->last_rx_ms_ = static_cast<uint32_t>(task_layout::now_ms());
    self->rx_dbg_total_ = 0;
    self->rx_dbg_first_ = false;
    self->last_stall_log_ms_ = 0;
    self->last_rx_seen_ms_ = task_layout::now_ms();
    self->last_rx_seen_bytes_ = 0;
    self->rx_stall_log_ms_ = 0;

    // 响应（协议 §4.3）
    if (!w.begin_object()) return Err::INTERNAL_ERROR;
    if (!w.kv_cstr("job_id", p.job_id)) return Err::INTERNAL_ERROR;
    if (!w.kv_cstr("status", self->mqtt_transport_
                                 ? "waiting_mqtt_chunks"
                                 : self->ble_transport_ ? "waiting_ble_data"
                                                        : "waiting_data_conn")) {
        return Err::INTERNAL_ERROR;
    }
    if (self->mqtt_transport_) {
        const Err seq = self->mqtt_sequence_.begin(self->job_id_, std::strlen(self->job_id_));
        if (seq != Err::OK) return seq;
        char topic[192] = {};
        const int n = snprintf(topic, sizeof(topic), "%s/%s/job/%s/chunk",
                               self->mqtt_base_topic_, self->mqtt_device_id_, self->job_id_);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(topic) ||
            !w.kv_cstr("mqtt_chunk_topic", topic)) return Err::INTERNAL_ERROR;
    } else if (self->ble_transport_) {
        if (!w.kv_cstr("transport", "ble") ||
            !w.kv_i64("ble_packet_bytes", self->ble_packet_bytes_) ||
            !w.kv_i64("ble_window_packets", ble_data::kWindowPackets)) {
            return Err::INTERNAL_ERROR;
        }
    } else if (!w.kv_i64("data_port", cfg::DATA_TCP_PORT)) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_i64("data_token", static_cast<int64_t>(self->data_token_))) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_i64("nominal_packet_bytes", p.nominal_packet_bytes)) return Err::INTERNAL_ERROR;
    if (!w.kv_cstr("compression", p.compression == Compression::None ? "none" : "lz4_block")) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_cstr("integrity", p.integrity == Integrity::Crc32 ? "crc32" : "none")) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_cstr("mode", start_print_mode_name(p.mode))) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_i64("data_connect_timeout_ms", cfg::DATA_CONNECT_TIMEOUT_MS)) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.key("limits") || !w.begin_object()) return Err::INTERNAL_ERROR;
    if (!w.kv_i64("max_packet_uncompressed", cfg::MAX_PACKET_UNCOMPRESSED_SIZE)) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_i64("max_job_bytes", cfg::MAX_JOB_BYTES)) return Err::INTERNAL_ERROR;
    if (!w.end_object()) return Err::INTERNAL_ERROR;
    return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
}

bool PrintService::raw_accept(void* user, int fd, const char* peer) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (!self->mem_->psram_available || self->raw_active_ ||
        self->pipeline_.active() || self->buffered_ || self->data_fd_ >= 0) {
        return false;
    }

    self->raw_fd_ = fd;
    self->raw_active_ = true;
    self->raw_close_req_ = false;
    self->raw_close_kind_ = static_cast<uint8_t>(PrintPipeline::Event::Kind::Completed);
    self->raw_close_code_ = Err::OK;
    self->raw_chunks_ = 0;
    self->raw_bytes_ = 0;
    self->raw_started_ms_ = task_layout::now_ms();
    self->last_rx_ms_ = static_cast<uint32_t>(self->raw_started_ms_);
    self->fp_state_ = CRC32_INIT_STATE;
    self->fp_bytes_ = 0;
    strncpy(self->job_id_, "escpos-raw", sizeof(self->job_id_) - 1);
    self->job_id_[sizeof(self->job_id_) - 1] = '\0';

    const PrintheadConfig ph{0, 1, 0, 512};
    if (self->printhead_hal_->begin(ph) != Err::OK) {
        self->raw_active_ = false;
        self->raw_fd_ = -1;
        return false;
    }
    IJPD_LOGI(kTag, "raw escpos conn accepted from %s", peer);
    return true;
}

void PrintService::mqtt_chunk(void* user, const uint8_t* data, size_t len) noexcept {
    auto* self = static_cast<PrintService*>(user);
    self->accept_mqtt_chunk_(data, len);
}

void PrintService::mqtt_disconnected(void* user) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (self->mqtt_transport_) self->fail_mqtt_job_(Err::DATA_CONNECTION_LOST);
}

void PrintService::fail_mqtt_job_(Err code) noexcept {
    if (buffered_) {
        finish_buffered_(PrintPipeline::Event::Kind::Failed, code);
    } else if (mqtt_transport_) {
        pipeline_.fail(code);
        mqtt_transport_ = false;
    }
}

void PrintService::accept_mqtt_chunk_(const uint8_t* data, size_t len) noexcept {
    if (!mqtt_transport_ || (!buffered_ && !pipeline_.active())) return;
    MqttChunkView view{};
    const Err parsed = parse_mqtt_chunk(data, len, &view);
    if (parsed != Err::OK || view.job_id_len != std::strlen(job_id_) ||
        std::memcmp(view.job_id, job_id_, view.job_id_len) != 0) {
        fail_mqtt_job_(parsed == Err::OK ? Err::INVALID_ARGUMENT : parsed);
        return;
    }
    last_rx_ms_ = static_cast<uint32_t>(task_layout::now_ms());
    const Err sequence_error = mqtt_sequence_.accept(view);
    if (sequence_error != Err::OK) {
        fail_mqtt_job_(sequence_error);
        return;
    }

    size_t offset = 0;
    while (offset < view.payload_len) {
        if (buffered_) {
            BinFrameParser::Events events{this, bfp_hello_cb_, bfp_frame_cb_};
            bfp_rx_.set_payload_buffer(mem_->comp[0], cfg::MAX_PACKET_COMPRESSED_SIZE + 1);
            const auto result = bfp_rx_.feed(view.payload + offset,
                                              view.payload_len - offset, events);
            offset += result.consumed;
            if (result.status == BinFrameParser::FeedStatus::Failed) {
                fail_mqtt_job_(result.error);
                return;
            }
            if (result.status == BinFrameParser::FeedStatus::NeedBuffer) continue;
            break;
        }
        size_t consumed = 0;
        const auto result = pipeline_.rx_pump(view.payload + offset,
                                               view.payload_len - offset, &consumed);
        offset += consumed;
        if (result == PrintPipeline::Pump::Failed) return;
        if (result == PrintPipeline::Pump::WouldBlock) return;
    }
    mqtt_next_chunk_ = mqtt_sequence_.next_index();
    mqtt_total_chunks_ = mqtt_sequence_.total_chunks();
}

void PrintService::close_raw_socket_() noexcept {
    const int fd = raw_fd_;
    raw_fd_ = -1;
    raw_close_req_ = false;
    raw_active_ = false;
    if (fd >= 0) {
        lwip_shutdown(fd, SHUT_RDWR);
        lwip_close(fd);
    }
}

void PrintService::finish_raw_(PrintPipeline::Event::Kind kind, Err code) noexcept {
    if (!raw_active_) return;
    raw_close_kind_ = static_cast<uint8_t>(kind);
    raw_close_code_ = code;
    raw_active_ = false;
    close_raw_socket_();

    PrintPipeline::Event ev{};
    ev.kind = kind;
    ev.code = code;
    ev.state = (kind == PrintPipeline::Event::Kind::Completed)
                   ? JobState::Completed
                   : (kind == PrintPipeline::Event::Kind::Cancelled
                          ? JobState::Cancelled
                          : JobState::Error);
    ev.stats.packets_received = raw_chunks_;
    ev.stats.packets_decoded = raw_chunks_;
    ev.stats.bytes_decoded = raw_bytes_;
    ev.stats.bytes_printed = raw_bytes_;
    ev.duration_ms = task_layout::now_ms() - raw_started_ms_;
    enqueue_event_(ev);
    IJPD_LOGI(kTag, "raw escpos terminal: kind=%d code=%s bytes=%llu",
              static_cast<int>(kind), err_name(code),
              static_cast<unsigned long long>(raw_bytes_));
}

// ---- Band Streaming 暂停/恢复(§7.7):消费与运动停,接收继续 ----
Err PrintService::hook_pause_print(void* user, JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    (void)w;
    if (!self->buffered_ || !self->buf_streaming_) return Err::UNSUPPORTED;
    if (self->buf_cancel_ || !self->buf_printing_) return Err::NO_ACTIVE_JOB;
    self->buf_paused_ = true;
    IJPD_LOGI(kTag, "streaming paused");
    return Err::OK;
}

Err PrintService::hook_resume_print(void* user, JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    (void)w;
    if (!self->buffered_ || !self->buf_streaming_) return Err::UNSUPPORTED;
    if (!self->buf_paused_) return Err::NO_ACTIVE_JOB;
    // 恢复一致性(§7.7.6):consumed<=produced 恒成立,断点 band 续打
    // (streaming_print_step_ 按 buf_rows_printed_ 定位)。
    self->buf_paused_ = false;
    IJPD_LOGI(kTag, "streaming resumed: watermark=%u", static_cast<unsigned>(self->buf_flow_.watermark()));
    return Err::OK;
}

// 接收窗口上报(§7.6):水位变化才发(变化检测节流)。
void PrintService::emit_flow_window_() noexcept {
    if (!buffered_ || !buf_streaming_) return;
    const uint32_t wm = buf_flow_.watermark();
    if (wm == last_flow_window_rows_) return;
    last_flow_window_rows_ = wm;
    PrintPipeline::Event ev{};
    ev.kind = PrintPipeline::Event::Kind::FlowWindow;
    ev.stats.buffer_rows = wm;
    ev.stats.queue_watermark = buf_flow_.should_read() ? 1u : 0u;  // 非 0=可继续接收
    enqueue_event_(ev);
}

Err PrintService::hook_cancel_print(void* user, const CancelPrintParams& p,
                                    JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (p.has_job_id && strncmp(p.job_id, self->job_id_, sizeof(self->job_id_)) != 0) {
        return Err::NO_ACTIVE_JOB;
    }
    if (self->buffered_) {
        if (!self->buf_receiving_ && !self->buf_printing_) {
            return Err::NO_ACTIVE_JOB;
        }
        self->buf_cancel_ = true;
        self->finish_buffered_(PrintPipeline::Event::Kind::Cancelled, Err::OK);
        if (!w.begin_object() || !w.kv_cstr("job_id", self->job_id_) ||
            !w.kv_cstr("status", "cancelling")) {
            return Err::INTERNAL_ERROR;
        }
        return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
    }
    if (self->raw_active_) {
        self->raw_close_kind_ = static_cast<uint8_t>(PrintPipeline::Event::Kind::Cancelled);
        self->raw_close_code_ = Err::JOB_CANCELLED;
        self->raw_close_req_ = true;
        if (!w.begin_object() || !w.kv_cstr("job_id", self->job_id_) ||
            !w.kv_cstr("status", "cancelling")) return Err::INTERNAL_ERROR;
        return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
    }
    if (!self->pipeline_.active()) return Err::NO_ACTIVE_JOB;
    self->pipeline_.cancel();
    if (!w.begin_object() || !w.kv_cstr("job_id", self->job_id_) ||
        !w.kv_cstr("status", "cancelling")) {
        return Err::INTERNAL_ERROR;
    }
    return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
}

Err PrintService::hook_print_status(void* user, JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    const auto s = self->pipeline_.snapshot();
    if (self->buffered_) {
        const uint32_t rows_printed = self->buf_rows_printed_;
        const uint64_t row_bytes = self->buf_total_rows_ == 0
            ? 0 : self->buf_cfg_.total_bytes_uncompressed / self->buf_total_rows_;
        const uint64_t bytes_printed = static_cast<uint64_t>(rows_printed) * row_bytes;
        const char* status = self->buf_cancel_ ? "cancelling"
            : (self->buf_printing_ ? "printing"
                                   : (self->buf_receiving_ ? "receiving" : "completed"));
        if (!w.begin_object() || !w.kv_cstr("job_id", self->job_id_) ||
            !w.kv_cstr("status", status) || !w.kv_i64("generation", 0) ||
            !w.key("stats") || !w.begin_object() ||
            !w.kv_i64("packets_received", self->buf_pkts_) ||
            !w.kv_i64("packets_decoded", self->buf_pkts_) ||
            !w.kv_i64("bytes_decoded", self->buf_recv_bytes_) ||
            !w.kv_i64("bytes_printed", static_cast<int64_t>(bytes_printed)) ||
            !w.kv_i64("rows_stored", self->buf_rows_stored_) ||
            !w.kv_i64("rows_printed", rows_printed) ||
            !w.kv_i64("rows_total", self->buf_total_rows_) ||
            !w.kv_i64("queue_watermark", 0) ||
            !w.kv_i64("queue_watermark_max", 0) ||
            !w.kv_i64("throughput_bps", 0) ||
            !w.end_object() || !w.end_object()) {
            return Err::INTERNAL_ERROR;
        }
        return Err::OK;
    }
    if (self->raw_active_) {
        if (!w.begin_object() || !w.kv_cstr("job_id", self->job_id_) ||
            !w.kv_cstr("status", "printing") || !w.kv_i64("generation", 0) ||
            !w.key("stats") || !w.begin_object() ||
            !w.kv_i64("packets_received", self->raw_chunks_) ||
            !w.kv_i64("packets_decoded", self->raw_chunks_) ||
            !w.kv_i64("bytes_decoded", self->raw_bytes_) ||
            !w.kv_i64("bytes_printed", self->raw_bytes_) ||
            !w.kv_i64("queue_watermark", 0) ||
            !w.kv_i64("queue_watermark_max", 0) ||
            !w.kv_i64("throughput_bps", 0) ||
            !w.end_object() || !w.end_object()) return Err::INTERNAL_ERROR;
        return Err::OK;
    }
    const bool has_job = self->job_id_[0] != '\0';
    if (!w.begin_object()) return Err::INTERNAL_ERROR;
    if (has_job ? !w.kv_cstr("job_id", self->job_id_) : !w.kv_null("job_id")) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_cstr("status", job_state_name(self->pipeline_.state()))) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.kv_i64("generation", self->pipeline_.generation())) return Err::INTERNAL_ERROR;
    if (!w.key("stats") || !w.begin_object()) return Err::INTERNAL_ERROR;
    if (!w.kv_i64("packets_received", s.packets_received) ||
        !w.kv_i64("packets_decoded", s.packets_decoded) ||
        !w.kv_i64("bytes_decoded", s.bytes_decoded) ||
        !w.kv_i64("bytes_printed", s.bytes_printed) ||
        !w.kv_i64("queue_watermark", s.queue_watermark) ||
        !w.kv_i64("queue_watermark_max", s.queue_watermark_max) ||
        !w.kv_i64("throughput_bps", s.throughput_bps) ||
        !w.kv_i64("crc_errors", s.crc_errors) ||
        !w.kv_i64("decode_errors", s.decode_errors)) {
        return Err::INTERNAL_ERROR;
    }
    if (!w.end_object()) return Err::INTERNAL_ERROR;
    return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
}

Err PrintService::hook_feed_paper(void* user, const FeedPaperParams& p,
                                  JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (self->pipeline_.active() || self->buffered_ || self->raw_active_) {
        return Err::JOB_ALREADY_RUNNING;
    }
    // 负向走纸(校准测试):I64 有符号距离,正向走纸语义不变。
    const bool backward = p.distance_um < 0;
    const uint32_t dist = backward
        ? static_cast<uint32_t>(-static_cast<int64_t>(p.distance_um))
        : p.distance_um;
    uint32_t moved = 0;
    const Err e = self->stepper_hal_->feed(
        FeedRequest{dist, IJPD_Y_FEED_SPEED_MM_S * 1000u, !backward}, &moved);
    if (e != Err::OK) return e;
    if (!w.begin_object() || !w.kv_i64("moved_um", backward ? -moved : moved))
        return Err::INTERNAL_ERROR;
    return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
}

Err PrintService::hook_cut_paper(void* user, JsonWriter& w) noexcept {
    auto* self = static_cast<PrintService*>(user);
    const Err e = self->cutter_hal_->cut();
    if (e != Err::OK) return e;  // UNSUPPORTED 由能力门控前置拦截
    if (!w.begin_object() || !w.kv_bool("cut", true)) return Err::INTERNAL_ERROR;
    return w.end_object() ? Err::OK : Err::INTERNAL_ERROR;
}

// ---------------------------------------------------------------- 页缓存直通

void PrintService::bfp_hello_cb_(void* user) noexcept {
    IJPD_LOGI(kTag, "buffered: hello ok");
}

// 帧到达:载荷(按需解压)→ 行拼装 → 页缓存(显示同步可见)
void PrintService::bfp_frame_cb_(void* user, const BinFrameParser::Frame& f) noexcept {
    auto* self = static_cast<PrintService*>(user);
    if (!self->buffered_ || !self->buf_receiving_) return;

    // 载荷指针:压缩时解压到 PSRAM 乒乓第二缓冲(直通模式下槽池路径空闲,
    // 绝不能在回调栈上放大缓冲——rx 任务栈仅数 KB,会溢出)
    const uint8_t* payload = f.payload;
    size_t plen = f.compressed_len;
    if (self->buf_cfg_.compression == Compression::Lz4Block &&
        f.compressed_len < f.uncompressed_len) {
        uint8_t* dst = self->mem_->comp[1];
        const int64_t dec_t0 = esp_timer_get_time();
        const int n = lz4_block_decompress(f.payload, f.compressed_len, dst,
                                           cfg::COMPRESSED_BUF_SIZE,
                                           f.uncompressed_len);
        self->decompress_us_ += static_cast<uint64_t>(esp_timer_get_time() - dec_t0);
        self->decompress_calls_ += 1;
        if (n != static_cast<int>(f.uncompressed_len)) {
            IJPD_LOGE(kTag, "buffered: lz4 fail (%d != %u)", n,
                      static_cast<unsigned>(f.uncompressed_len));
            self->buf_cancel_ = true;  // 以失败终态收尾
            return;
        }
        payload = dst;
        plen = f.uncompressed_len;
    }

    const uint32_t bpr = self->buf_cfg_.total_bytes_uncompressed /
                         self->buf_total_rows_;
    // 行拼装:跨包残留保存在 row_carry_(与旧路径互斥使用)
    size_t off = 0;
    while (off < plen) {
        const size_t need = bpr - self->buf_carry_len_;
        const size_t take = (plen - off < need) ? (plen - off) : need;
        std::memcpy(self->row_carry_ + self->buf_carry_len_, payload + off, take);
        self->buf_carry_len_ += static_cast<uint32_t>(take);
        off += take;
        if (self->buf_carry_len_ == bpr) {
            // Keep the entire received page for decoupled printing. The
            // visible preview is advanced by buffered_print_step_ as each
            // row/pass reaches the simulated printhead, matching the physical
            // channel-by-channel print order rather than the faster network.
            DisplayService::instance().store_row(self->buf_rows_stored_,
                                                 self->row_carry_, bpr);
            // Interleaved rows contain all color channels together, so they
            // can be previewed as soon as the complete row arrives. Planar
            // rasters are previewed later in actual print/pass order below.
            if (self->raster_interleaved_) {
                DisplayService::instance().feed_row(self->buf_rows_stored_,
                                                    self->row_carry_, bpr);
            }
            self->buf_rows_stored_++;
            self->buf_flow_.produce(1);
            self->buf_carry_len_ = 0;
        }
    }
    self->buf_recv_bytes_ += plen;
    self->buf_pkts_++;

    // 接收完成 → 停收相(打印相已在连接时开启,边传边打)
    if (self->buf_recv_bytes_ >= self->buf_cfg_.total_bytes_uncompressed) {
        self->buf_receiving_ = false;
        IJPD_LOGI(kTag, "buffered: rx done (%u pkts, %u rows), print continues",
                  static_cast<unsigned>(self->buf_pkts_),
                  static_cast<unsigned>(self->buf_rows_stored_));
        // 通知 App:传输完毕(打印可能已进行中)
        PrintPipeline::Event ev{};
        ev.kind = PrintPipeline::Event::Kind::Progress;
        ev.state = JobState::Draining;
        ev.stats.packets_received = self->buf_pkts_;
        ev.stats.packets_decoded = self->buf_pkts_;
        ev.stats.bytes_decoded = self->buf_recv_bytes_;
        ev.stats.bytes_printed = self->buf_rows_printed_ *
            (self->buf_cfg_.total_bytes_uncompressed / self->buf_total_rows_);
        self->enqueue_event_(ev);
    }
}

// 打印相(print 任务):从页缓存按喷头节拍出行,行进指纹。
// 边传边打:行到位即打,打印进度可落后于接收进度(喷头慢于网络)。
// 全部行打完且接收已完成 → 终态。
void PrintService::buffered_print_step_() noexcept {
    while (buf_printing_ && !buf_cancel_) {
        // Band Streaming 启动阈值(§7.3):首个 band 提交前缓存须达到
        // start_bands×band_rows;未达阈值不消费、不运动、不喷墨(Mock)。
        if (buf_streaming_ && !buf_started_) {
            if (buf_flow_.can_start()) {
                buf_started_ = true;
            } else {
                return;  // 等待缓存积累
            }
        }
        if (buf_streaming_) {
            // Band-major 预览契约:feed_row 的 planar 解码按 band 行序
            // (band 内全平面连续),否则通道全部错位。
            DisplayService::instance().set_raster_contract(
                raster_channel_order_, raster_channel_count_,
                raster_bits_per_channel_, false, 0, false, true);
            DisplayService::instance().set_band_rows(kMockPrintheadRows);
            streaming_print_step_();
            return;
        }
        // 顺序通道(plane-major)恢复默认预览契约
        DisplayService::instance().set_raster_contract(
            raster_channel_order_, raster_channel_count_,
            raster_bits_per_channel_, raster_interleaved_,
            raster_interleaved_ ? raster_bits_per_channel_ *
                raster_channel_count_ : 0, false, false);
        if (buf_rows_printed_ >= buf_rows_stored_) {
            // 行未到位:接收中(等更多行)或全部打完(终态)
            if (!buf_receiving_ && buf_rows_printed_ >= buf_total_rows_) {
                finish_buffered_(PrintPipeline::Event::Kind::Completed, Err::OK);
            }
            return;  // 等行(打印任务 2ms 后重试)
        }
        if (raster_dispatch_planes_ && raster_rows_per_channel_ == 0) {
            finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::INVALID_ARGUMENT);
            return;
        }
        const uint32_t bpr = static_cast<uint32_t>(
            buf_cfg_.total_bytes_uncompressed / buf_total_rows_);
        const uint32_t start_row = buf_rows_printed_;
        RasterMeta first_meta{start_row, 0};
        if (raster_dispatch_planes_) {
            first_meta.plane_index =
                static_cast<uint8_t>(start_row / raster_rows_per_channel_);
            first_meta.row_index = start_row % raster_rows_per_channel_;
        }

        uint32_t rows_in_band = 1;
        const bool cmyk_print_motion = profile_ != nullptr &&
            profile_->pixel_format == PixelFormat::CMYK1 &&
            profile_->print_channels_sequentially &&
            stepper_hal_ != nullptr &&
            stepper_hal_->supports_print_motion();
        if (cmyk_print_motion) {
            const uint32_t rows_left_in_plane =
                raster_rows_per_channel_ - first_meta.row_index;
            rows_in_band = kMockPrintheadRows < rows_left_in_plane
                ? kMockPrintheadRows : rows_left_in_plane;
        }
        // Do not start a printhead band until all of its raster rows have
        // arrived. This preserves transfer/print overlap while modelling the
        // real 180-row head block.
        if (buf_rows_stored_ - start_row < rows_in_band) return;

        Err e = Err::OK;
        uint32_t printed_in_band = 0;
        for (; printed_in_band < rows_in_band; ++printed_in_band) {
            if (buf_cancel_) break;
            const uint32_t row_index = start_row + printed_in_band;
            const uint8_t* row = DisplayService::instance().peek_row(row_index);
            if (row == nullptr) break;
            RasterMeta meta{row_index, 0};
            if (raster_dispatch_planes_) {
                meta.plane_index = static_cast<uint8_t>(row_index / raster_rows_per_channel_);
                meta.row_index = row_index % raster_rows_per_channel_;
            }
            e = printhead_hal_->submitRaster(row, bpr, meta);
            if (e != Err::OK) break;
            fp_state_ = crc32_update(fp_state_, row, bpr);
            fp_bytes_ += bpr;
        }
        if (e != Err::OK) {
            IJPD_LOGW(kTag, "submitRaster failed: err=%s row=%u/%u band_rows=%u "
                            "plane=%u row_index=%u bpr=%u peek=%d stored=%u",
                      err_name(e), static_cast<unsigned>(start_row),
                      static_cast<unsigned>(buf_total_rows_),
                      static_cast<unsigned>(rows_in_band),
                      static_cast<unsigned>(first_meta.plane_index),
                      static_cast<unsigned>(first_meta.row_index),
                      static_cast<unsigned>(bpr),
                      DisplayService::instance().peek_row(start_row) != nullptr ? 1 : 0,
                      static_cast<unsigned>(buf_rows_stored_));
            finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
            return;
        }

        if (buf_cancel_) return;
        if (printed_in_band != rows_in_band) return;
        if (cmyk_print_motion) {
            e = move_print_scan_block_(first_meta, rows_in_band);
            if (buf_cancel_ || e == Err::JOB_CANCELLED) return;
            if (e != Err::OK) {
                IJPD_LOGW(kTag, "move_print_scan_block failed: err=%s plane=%u "
                                "row=%u rows_in_band=%u",
                          err_name(e),
                          static_cast<unsigned>(first_meta.plane_index),
                          static_cast<unsigned>(first_meta.row_index),
                          static_cast<unsigned>(rows_in_band));
                finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
                return;
            }
        }

        // Update the preview only as the corresponding printhead band completes.
        for (uint32_t i = 0; i < rows_in_band; ++i) {
            const uint32_t row_index = start_row + i;
            const uint8_t* row = DisplayService::instance().peek_row(row_index);
            if (row != nullptr) DisplayService::instance().feed_row(row_index, row, bpr);
        }
        buf_rows_printed_ = start_row + rows_in_band;
        buf_flow_.consume(rows_in_band);

        // 顺序通道纸轴运动:band 间进给一个喷头高度;plane 打完后退回页首
        // (最后一色除外——任务即将完成,纸停在出纸位置)。
        if (cmyk_print_motion) {
            const bool plane_done =
                first_meta.row_index + rows_in_band >= raster_rows_per_channel_;
            const bool last_plane = static_cast<uint32_t>(first_meta.plane_index) +
                1u >= (profile_ != nullptr && profile_->channel_count != 0
                           ? profile_->channel_count : raster_channel_count_);
            if (plane_done && last_plane) {
                IJPD_LOGI(kTag, "last band done, homing to 0,0");
                // 全部色打完:X 回蛇形起点与 Y 回页首并发,一次归位到 0,0。
                // Y 归位量 = 本色累计进给(末 band 起始行),clamp 到当前
                // 位置,坐标不允许越过 0(否则撞限位)。
                y_home_rows_ = first_meta.row_index < y_pos_rows_
                    ? first_meta.row_index : y_pos_rows_;
                const Err home_err = home_xy_();
                if (home_err != Err::OK) {
                    finish_buffered_(PrintPipeline::Event::Kind::Failed,
                                     Err::HAL_FAULT);
                    return;
                }
                y_pos_rows_ = 0;
            } else if (plane_done) {
                // 色间回零:Y 单独退回页首(下一色从 0 开始套印),
                // X 蛇形停在左端 0 不动。回零量 = 本色实际累计进给。
                y_home_rows_ = first_meta.row_index < y_pos_rows_
                    ? first_meta.row_index : y_pos_rows_;
                const Err motion = feed_paper_rows_(y_home_rows_, false);
                if (motion != Err::OK) {
                    IJPD_LOGW(kTag, "plane home failed: err=%s plane=%u",
                              err_name(motion),
                              static_cast<unsigned>(first_meta.plane_index));
                    finish_buffered_(PrintPipeline::Event::Kind::Failed,
                                     Err::HAL_FAULT);
                    return;
                }
                y_pos_rows_ = 0;
            } else {
                // band 间进给(正向,不会越过 0)。
                const Err motion = feed_paper_rows_(rows_in_band, true);
                if (motion != Err::OK) {
                    IJPD_LOGW(kTag, "paper feed failed: err=%s plane=%u",
                              err_name(motion),
                              static_cast<unsigned>(first_meta.plane_index));
                    finish_buffered_(PrintPipeline::Event::Kind::Failed,
                                     Err::HAL_FAULT);
                    return;
                }
                y_pos_rows_ += rows_in_band;
            }
        }

        PrintPipeline::Event ev{};
        ev.kind = PrintPipeline::Event::Kind::Progress;
        ev.state = JobState::Draining;
        ev.stats.packets_received = buf_pkts_;
        ev.stats.packets_decoded = buf_pkts_;
        ev.stats.bytes_decoded = buf_recv_bytes_;
        ev.stats.bytes_printed = buf_rows_printed_ *
            (buf_cfg_.total_bytes_uncompressed / buf_total_rows_);
        ev.stats.buffer_rows = buf_flow_.watermark();
        enqueue_event_(ev);
        if (buf_rows_printed_ >= buf_total_rows_ && !buf_receiving_) {
            y_home_rows_ = first_meta.row_index < y_pos_rows_
                ? first_meta.row_index : y_pos_rows_;
            const Err home_err = home_xy_();
            if (home_err != Err::OK) {
                finish_buffered_(PrintPipeline::Event::Kind::Failed,
                                 Err::HAL_FAULT);
                return;
            }
            finish_buffered_(PrintPipeline::Event::Kind::Completed, Err::OK);
            return;
        }
    }
}

// 直通任务终态:事件 + 显示定格 + 数据连接关闭
void PrintService::finish_buffered_(PrintPipeline::Event::Kind kind,
                                     Err code) noexcept {
    if (!buffered_) return;
    buf_printing_ = false;
    buf_receiving_ = false;
    DisplayService::instance().end_job();
    PrintPipeline::Event ev{};
    ev.kind = kind;
    ev.code = code;
    ev.duration_ms = task_layout::now_ms() - buf_started_ms_;
    ev.stats.packets_received = buf_pkts_;
    ev.stats.packets_decoded = buf_pkts_;
    ev.stats.bytes_printed = buf_rows_printed_ *
        (buf_cfg_.total_bytes_uncompressed / buf_total_rows_);
    enqueue_event_(ev);
    IJPD_LOGW(kTag, "buffered terminal: kind=%d code=%s rows=%u/%u",
              static_cast<int>(kind), err_name(code),
              static_cast<unsigned>(buf_rows_printed_),
              static_cast<unsigned>(buf_total_rows_));
    // 终态事件入队后延迟关数据 socket:report 任务(200ms tick)需要时间把
    // print_finished 广播到控制通道;立即关闭会让 App 先收 FIN,其 3s 宽限
    // 与广播相位竞争,曾出现"数据连接断开,任务已终止"误报。
    vTaskDelay(pdMS_TO_TICKS(400));
    if (data_fd_ >= 0 || close_req_) request_close_data_();
    buffered_ = false;
}

// ---------------------------------------------------------------- 数据连接

bool PrintService::data_accept(void* user, int fd, const char* peer) noexcept {
    auto* self = static_cast<PrintService*>(user);
    const bool waiting =
        self->pipeline_.state() == JobState::WaitingDataConn ||
        (self->buffered_ && self->buf_receiving_);
    if (!waiting || self->token_used_ || self->data_fd_ >= 0) {
        return false;  // 无任务等待 / 令牌已用 / 已有连接
    }
    self->data_fd_ = fd;      // rx_task 接管（唯一写者）
    self->close_req_ = false; // 新连接：撤销遗留的关闭请求
    // 边传边打:数据连接一建立即开打印相(喷头按行消费,行到位就打,
    // 传输与打印重叠;喷头速度(200行/s)远慢于网络,传输先完)
    self->buf_printing_ = self->buffered_;
    IJPD_LOGI(kTag, "data conn taken from %s", peer);
    return true;
}

// 仅 rx_task 调用：真正执行 shutdown/close（单属主，杜绝 double-close
// 与 fd 号被下一连接复用后误关的竞态）。
void PrintService::close_data_socket_() noexcept {
    const int fd = data_fd_;
    data_fd_ = -1;
    close_req_ = false;
    if (fd >= 0) {
        lwip_shutdown(fd, SHUT_RDWR);
        lwip_close(fd);
        IJPD_LOGI(kTag, "data socket closed");
    }
}

// 任意任务可调：请求 rx_task 关闭数据连接（不直接触碰 fd）。
void PrintService::request_close_data_() noexcept { close_req_ = true; }

// ---------------------------------------------------------------- 超时看护

void PrintService::check_timeouts_(uint64_t now) noexcept {
    if (raw_active_) {
        const uint32_t last = last_rx_ms_;
        if (raw_close_req_) return;
        if (now >= last && now - last >= cfg::PACKET_IDLE_TIMEOUT_MS) {
            raw_close_kind_ = static_cast<uint8_t>(PrintPipeline::Event::Kind::Failed);
            raw_close_code_ = Err::JOB_TIMEOUT;
            raw_close_req_ = true;
        } else if (now - raw_started_ms_ >= cfg::JOB_TOTAL_TIMEOUT_MS) {
            raw_close_kind_ = static_cast<uint8_t>(PrintPipeline::Event::Kind::Failed);
            raw_close_code_ = Err::JOB_TIMEOUT;
            raw_close_req_ = true;
        }
        return;
    }
    if (mqtt_transport_ && !buffered_) {
        if (pipeline_.terminal()) return;
        const uint32_t last = last_rx_ms_;
        if (now >= last && now - last >= cfg::PACKET_IDLE_TIMEOUT_MS) {
            pipeline_.fail(Err::JOB_TIMEOUT);
            mqtt_transport_ = false;
        } else if (now - pipeline_.started_ms() >= cfg::JOB_TOTAL_TIMEOUT_MS) {
            pipeline_.fail(Err::JOB_TIMEOUT);
            mqtt_transport_ = false;
        }
        return;
    }
    if (buffered_ && (buf_receiving_ || buf_printing_)) {
        const uint64_t started = buf_started_ms_;
        // 多核读序:last_rx 可能被 rx 任务(另一核)更新到比 now 更晚。
        // 先读 last_rx 再取 now,now < last 视为"刚收到"跳过(不下溢)。
        const uint32_t last = last_rx_ms_;
        const uint64_t rx_total = rx_dbg_total_;
        if (rx_total != 0 && rx_total != last_rx_seen_bytes_) {
            last_rx_seen_bytes_ = rx_total;
            last_rx_seen_ms_ = now;
        }
        const uint64_t idle = now >= last_rx_seen_ms_ ? now - last_rx_seen_ms_ : 0;
        if (buf_receiving_ && rx_total == 0 &&
            now - rx_stall_log_ms_ >= 2000) {
            rx_stall_log_ms_ = now;
            IJPD_LOGI(kTag, "buffered waiting: idle=%llums rx_bytes=%llu",
                      static_cast<unsigned long long>(now - started),
                      static_cast<unsigned long long>(rx_total));
        }
        if (buf_receiving_ && idle >= 3000 &&
            now - rx_stall_log_ms_ >= 2000) {
            rx_stall_log_ms_ = now;
            IJPD_LOGW(kTag, "buffered stall: idle=%llums rx_bytes=%u packets=%u "
                            "rows_stored=%u rows_printed=%u dram_free=%u",
                      static_cast<unsigned long long>(now - last),
                      static_cast<unsigned>(buf_recv_bytes_),
                      static_cast<unsigned>(buf_pkts_),
                      static_cast<unsigned>(buf_rows_stored_),
                      static_cast<unsigned>(buf_rows_printed_),
                      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        }
        if (buf_receiving_ && now >= last &&
            now - last >= cfg::PACKET_IDLE_TIMEOUT_MS) {
            IJPD_LOGW(kTag, "buffered rx idle timeout: now=%llu last_rx=%u "
                      "diff=%llu idle_ms=%u started=%llu",
                      static_cast<unsigned long long>(now),
                      static_cast<unsigned>(last_rx_ms_),
                      static_cast<unsigned long long>(now - last_rx_ms_),
                      static_cast<unsigned>(cfg::PACKET_IDLE_TIMEOUT_MS),
                      static_cast<unsigned long long>(started));
            finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::JOB_TIMEOUT);
            token_used_ = true;
            return;
        }
        if (now - started >= buf_job_timeout_ms_) {
            IJPD_LOGW(kTag, "buffered total timeout");
            finish_buffered_(PrintPipeline::Event::Kind::Failed, Err::JOB_TIMEOUT);
            token_used_ = true;
            return;
        }
        return;  // 直通任务不走旧流水线超时分支
    }
    const JobState st = pipeline_.state();
    const uint32_t now32 = static_cast<uint32_t>(now);
    if (st == JobState::WaitingDataConn &&
        now - pipeline_.started_ms() >= cfg::DATA_CONNECT_TIMEOUT_MS) {
        IJPD_LOGW(kTag, "data connect timeout");
        pipeline_.fail(Err::JOB_TIMEOUT);
    } else if (st == JobState::Receiving &&
               pipeline_.rx_should_read() &&
               now32 >= last_rx_ms_ &&  // rx 任务(另一核)刚刷新 last 时 now 快照滞后，防下溢误判
               now32 - last_rx_ms_ >= static_cast<uint32_t>(cfg::PACKET_IDLE_TIMEOUT_MS)) {
        // 设备主动背压（rx_should_read()==false，槽池/压缩缓冲满）时不应计时：
        // 传输限速是正常流控，不是断流。缓冲腾出后窗口恢复，last_rx_ms_ 随之
        // 刷新；若流水线卡死，JOB_TOTAL_TIMEOUT_MS 仍兜底。
        IJPD_LOGW(kTag, "packet idle timeout: st=%d rx_read=%d last=%u now=%u "
                        "rxdbg=%llu",
                  static_cast<int>(st), pipeline_.rx_should_read() ? 1 : 0,
                  static_cast<unsigned>(last_rx_ms_), static_cast<unsigned>(now32),
                  static_cast<unsigned long long>(rx_dbg_total_));
        pipeline_.fail(Err::JOB_TIMEOUT);
        request_close_data_();
    } else if (pipeline_.active() &&
               now - pipeline_.started_ms() >= cfg::JOB_TOTAL_TIMEOUT_MS) {
        IJPD_LOGW(kTag, "job total timeout");
        pipeline_.fail(Err::JOB_TIMEOUT);
        request_close_data_();
    }
    if (pipeline_.terminal() && (data_fd_ >= 0 || close_req_)) {
        request_close_data_();  // rx_task 执行实际关闭
        token_used_ = true;
    }
}

void PrintService::tick() noexcept {
    if (!running_) return;
    check_timeouts_(task_layout::now_ms());
    // 接收停顿诊断：>3s 没有新字节时每 2s 打印一次流水线水位，
    // 用于区分“App 侧停发”vs“槽池/解码卡死”两类卡顿。
    const JobState st = pipeline_.state();
    if (st == JobState::Receiving) {
        const uint64_t now = task_layout::now_ms();
        const uint32_t last = last_rx_ms_;
        const uint64_t idle = now >= last ? now - last : 0;
        if (idle >= 3000 && now - last_stall_log_ms_ >= 2000) {
            last_stall_log_ms_ = now;
            const auto s = pipeline_.snapshot();
            IJPD_LOGW(kTag, "stall? idle=%ums rx_read=%d slots_free=%d "
                            "rx=%u dec=%u printed=%u bytes=%llu wm=%u dram_free=%u",
                      static_cast<unsigned>(idle),
                      pipeline_.rx_should_read() ? 1 : 0,
                      pipeline_.all_slots_free() ? 1 : 0,
                      static_cast<unsigned>(s.packets_received),
                      static_cast<unsigned>(s.packets_decoded),
                      static_cast<unsigned>(s.bytes_printed),
                      static_cast<unsigned long long>(s.bytes_decoded),
                      static_cast<unsigned>(s.queue_watermark),
                      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        }
    } else {
        last_stall_log_ms_ = 0;
    }
}

// ---------------------------------------------------------------- 任务

void PrintService::rx_task_(void* arg) noexcept {
    auto* self = static_cast<PrintService*>(arg);
    // Larger recv blocks reduce lwIP/socket call overhead during streaming.
    // The RX task is unique, so a static buffer avoids consuming its small stack.
    static uint8_t buf[8192];
    while (self->running_) {
        // 关闭请求优先处理（本任务是 fd 唯一属主；fd<0 时仅清除标志）
        if (self->close_req_) {
            self->close_data_socket_();
        }
        if (self->raw_close_req_ && self->raw_active_) {
            self->finish_raw_(static_cast<PrintPipeline::Event::Kind>(self->raw_close_kind_),
                              self->raw_close_code_);
            continue;
        }
        if (self->raw_active_) {
            const int raw_fd = self->raw_fd_;
            if (raw_fd < 0) {
                self->finish_raw_(PrintPipeline::Event::Kind::Failed,
                                  Err::DATA_CONNECTION_LOST);
                continue;
            }
            const ssize_t n = lwip_recv(raw_fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                self->last_rx_ms_ = static_cast<uint32_t>(task_layout::now_ms());
        const Err e = self->printhead_hal_->submitRaw(buf, static_cast<size_t>(n));
                if (e != Err::OK) {
                    self->finish_raw_(PrintPipeline::Event::Kind::Failed, Err::HAL_FAULT);
                } else {
                    self->fp_state_ = crc32_update(self->fp_state_, buf, static_cast<size_t>(n));
                    self->fp_bytes_ += static_cast<uint32_t>(n);
                    self->raw_chunks_++;
                    self->raw_bytes_ += static_cast<size_t>(n);
                }
            } else if (n == 0) {
                self->finish_raw_(PrintPipeline::Event::Kind::Completed, Err::OK);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                self->finish_raw_(PrintPipeline::Event::Kind::Failed,
                                  Err::DATA_CONNECTION_LOST);
            } else {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            continue;
        }
        const int fd = self->data_fd_;
        // 直通模式下流水线未启动,读取条件须显式包含 buffered_
        if (fd < 0 || (!self->pipeline_.active() && !self->buffered_ && !self->raw_active_)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        // 高水位背压:槽池流水线(压缩缓冲满)或 Band Streaming(页缓存水位
        // 达到 high_bands)时暂停读 socket,TCP 窗口收缩 → App 停发(§7.6)。
        if ((!self->buffered_ && !self->pipeline_.rx_should_read()) ||
            (self->buffered_ && self->buf_streaming_ &&
             !self->buf_flow_.should_read())) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        const ssize_t n = lwip_recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            self->last_rx_ms_ = static_cast<uint32_t>(task_layout::now_ms());
            if (!self->rx_dbg_first_) {
                self->rx_dbg_first_ = true;
                IJPD_LOGI(kTag, "tcp rx first bytes n=%d st=%d", static_cast<int>(n),
                          static_cast<int>(self->pipeline_.state()));
            }
            self->rx_dbg_total_ += static_cast<uint64_t>(n);
            if (self->rx_dbg_total_ / (4 * 1024 * 1024) !=
                (self->rx_dbg_total_ - static_cast<uint64_t>(n)) / (4 * 1024 * 1024)) {
                IJPD_LOGI(kTag, "tcp rx %llu MB st=%d",
                          static_cast<unsigned long long>(self->rx_dbg_total_ / (1024 * 1024)),
                          static_cast<int>(self->pipeline_.state()));
            }
            if (self->buffered_) {
                // 页缓存直通:帧校验(Hello/CRC/顺序/长度)+行落缓存,无背压。
                // 粘包协议要求:每帧派发后重挂载荷缓冲再继续喂
                //(与流水线 rx_pump 同一模式,否则第二帧起 NeedBuffer 丢流)。
                BinFrameParser::Events bev{self, bfp_hello_cb_, bfp_frame_cb_};
                size_t off = 0;
                while (off < static_cast<size_t>(n)) {
                    self->bfp_rx_.set_payload_buffer(
                        self->mem_->comp[0], cfg::MAX_PACKET_COMPRESSED_SIZE + 1);
                    const auto r = self->bfp_rx_.feed(
                        buf + off, static_cast<size_t>(n) - off, bev);
                    if (r.status == BinFrameParser::FeedStatus::Failed) {
                        IJPD_LOGE(kTag, "buffered feed failed: %s",
                                  err_name(r.error));
                        self->buf_cancel_ = true;
                        break;
                    }
                    if (r.status == BinFrameParser::FeedStatus::NeedBuffer) {
                        off += r.consumed;
                        continue;  // 缓冲已在循环头重挂
                    }
                    break;  // Ok:本块全部消费
                }
            } else {
                size_t off = 0;
                while (off < static_cast<size_t>(n)) {
                    size_t consumed = 0;
                    const auto r = self->pipeline_.rx_pump(buf + off,
                                                           static_cast<size_t>(n) - off,
                                                           &consumed);
                    off += consumed;
                    if (r == PrintPipeline::Pump::Failed) {
                        self->close_data_socket_();
                        break;
                    }
                    if (r == PrintPipeline::Pump::WouldBlock) {
                        vTaskDelay(pdMS_TO_TICKS(2));  // 等待压缩缓冲（TCP 背压）
                    }
                }
            }
        } else if (n == 0) {
            // 对端关闭：活动任务 -> DATA_CONNECTION_LOST（协议 V1）
            if (self->pipeline_.active()) {
                IJPD_LOGW(kTag, "data conn lost");
                self->pipeline_.fail(Err::DATA_CONNECTION_LOST);
            }
            self->close_data_socket_();
        } else {
            const int err = errno;
            if (err != EAGAIN && err != EWOULDBLOCK) {
                if (self->pipeline_.active()) {
                    self->pipeline_.fail(Err::DATA_CONNECTION_LOST);
                }
                self->close_data_socket_();
            } else {
                // CALIBRATION: 停滞观测——EAGAIN 持续时每 5s 打一次 rx 状态
                // (4寸/6寸小数据量卡在 57% 的接收停滞定位)。
                self->rx_eagain_ms_ += 2;
                if (self->rx_eagain_ms_ >= 5000) {
                    self->rx_eagain_ms_ = 0;
                    IJPD_LOGW(kTag, "rx idle: eagain 5s (total=%llu stored=%u printed=%u wm=%u)",
                              static_cast<unsigned long long>(self->rx_dbg_total_),
                              static_cast<unsigned>(self->buf_rows_stored_),
                              static_cast<unsigned>(self->buf_rows_printed_),
                              static_cast<unsigned>(self->buf_flow_.watermark()));
                }
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        }
        self->rx_eagain_ms_ = 0;
    }
    vTaskDelete(nullptr);
}

void PrintService::decode_task_(void* arg) noexcept {
    auto* self = static_cast<PrintService*>(arg);
    while (self->running_) {
        const auto r = self->pipeline_.decode_pump();
        if (r == PrintPipeline::Pump::WouldBlock) {
            vTaskDelay(pdMS_TO_TICKS(2));
        } else if (r == PrintPipeline::Pump::Failed) {
            vTaskDelay(pdMS_TO_TICKS(50));  // 已失败：低速待命
        }
    }
    vTaskDelete(nullptr);
}

void PrintService::print_task_(void* arg) noexcept {
    auto* self = static_cast<PrintService*>(arg);
    while (self->running_) {
        if (self->buf_printing_) {
            self->buffered_print_step_();
            // The printhead HAL owns raster pacing. Adding a one-tick delay
            // here serialized an extra millisecond after every synchronous
            // mock row and cut the effective print rate roughly in half.
            taskYIELD();
            continue;
        }
        const auto r = self->pipeline_.print_pump();
        if (r == PrintPipeline::Pump::Done) {
            // FINALIZING：切纸评估（默认不支持 -> 警告完成）
            const bool want_cut = self->cutter_after_finish_;
            const bool can_cut = self->cutter_hal_->supported();
            Err warn = Err::OK;
            bool warning = false;
            if (want_cut && can_cut) {
                const Err ce = self->cutter_hal_->cut();
                if (ce != Err::OK) {
                    warning = true;
                    warn = ce;
                }
            } else if (want_cut && !can_cut) {
                warning = true;
                warn = Err::UNSUPPORTED;
            }
            (void)self->pipeline_.finish(warning, warn);
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (r == PrintPipeline::Pump::WouldBlock) {
            vTaskDelay(pdMS_TO_TICKS(2));
        } else if (r == PrintPipeline::Pump::Failed) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    vTaskDelete(nullptr);
}

void PrintService::report_task_(void* arg) noexcept {
    auto* self = static_cast<PrintService*>(arg);
    static char evbuf[cfg::MAX_RESPONSE_FRAME_SIZE];
    EventItem item;
    while (self->running_) {
        if (xQueueReceive(static_cast<QueueHandle_t>(self->event_queue_), &item,
                          pdMS_TO_TICKS(100)) == pdTRUE) {
            size_t len = 0;
            if (self->serialize_event_(item.ev, evbuf, sizeof(evbuf) - 1, &len)) {
                // 事件帧以 '#' 结尾(与命令响应同构)——App 分帧器按 '#' 切帧;
                // 此前事件缺分隔符导致事件流拼接无法解析,进度全部积压
                // (Band Streaming 进度条不动的根因)。
                evbuf[len] = '#';
                ++len;
                self->plane_->broadcast(reinterpret_cast<const uint8_t*>(evbuf), len);
            } else {
                IJPD_LOGE(kTag, "event serialize failed kind=%d cap=%u",
                          static_cast<int>(item.ev.kind),
                          static_cast<unsigned>(sizeof(evbuf)));
            }
        }
        self->pipeline_.tick(task_layout::now_ms());  // 进度节流
    }
    vTaskDelete(nullptr);
}

}  // namespace ijpd
