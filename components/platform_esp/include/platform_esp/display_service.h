// ============================================================================
// display_service.h —— 2.8" SPI 屏(ILI9341 240x320)还原显示
//
// 打印时流式接收光栅行 → PSRAM 页缓存 → 后台任务周期性降采样渲染
// (最近邻缩放 + 通道合成) → esp_lcd 推屏,实现"边传边看"。
// 未打印时显示待机斜纹。
// ============================================================================
#ifndef IJPD_PLATFORM_DISPLAY_SERVICE_H
#define IJPD_PLATFORM_DISPLAY_SERVICE_H

#include <cstddef>
#include <cstdint>

#include "core/errors.h"
#include "core/print_profile.h"
#include "core/raster_channels.h"

namespace ijpd {

class DisplayService {
public:
    static DisplayService& instance() noexcept;

    // 面板初始化 + 刷屏任务(上电调用一次;失败不致命,显示功能降级关闭)
    Err start() noexcept;

    // 开始一个还原任务:像素宽/高、位深(1|8)、平面数、每行字节数。
    // 页缓存按需分配(PSRAM);显示不可用时返回错误,由打印服务降级。
    Err begin_job(uint32_t width_px, uint32_t height_px, uint32_t bits,
                  uint32_t planes, uint32_t bytes_per_row,
                  const RasterChannel* channel_order = nullptr,
                  uint32_t channel_order_count = 0,
                  bool interleaved = false,
                  uint32_t bytes_per_pixel = 1,
                  uint32_t physical_width_um = 0,
                  uint32_t dpi = 0,
                  uint32_t packed_pixel_bits = 0) noexcept;

    // 打印行到达(单写者:print 任务)。非活动任务时为空操作。
    void feed_row(uint32_t row_index, const uint8_t* data, size_t len) noexcept;
    // 显式平面坐标预览 feed:跳过行序解码(band-major 变长末 band 的
    // 平面边界无法用固定 band_rows 除法还原),由调用方直接给出平面号
    // 与页内源行。不写页缓存(行已由 store_row 落盘)。
    void feed_row_planar(uint32_t plane, uint32_t source_y,
                         const uint8_t* data, size_t len) noexcept;
    void set_raster_contract(const RasterChannel* channel_order,
                             uint32_t channel_count,
                             uint32_t bits_per_channel,
                             bool interleaved,
                             uint32_t packed_pixel_bits,
                             bool sequential_channels,
                             bool band_major = false) noexcept;

    // Band Streaming:band 高(行),配合 band_major 契约解码预览。
    void set_band_rows(uint32_t rows) noexcept;

    // Store a row without advancing the visible preview. Used when transport
    // reception is decoupled from the printhead consumer.
    void store_row(uint32_t row_index, const uint8_t* data, size_t len) noexcept;

    // 只读访问页缓存中的某行(页缓存常驻,任务期内有效);越界返回 nullptr。
    const uint8_t* peek_row(uint32_t row_index) const noexcept;

    // 任务终态:保留最后一帧(含完成进度条),等待下一个任务。
    void end_job() noexcept;

private:
    DisplayService() noexcept = default;
    static void flush_task_(void* arg) noexcept;
    void render_preview_row_(uint32_t display_row) noexcept;
    void render_incremental_() noexcept;
    void render_frame_() noexcept;
    void release_job_buffers_() noexcept;

    struct Impl;
    Impl* impl_ = nullptr;
    volatile bool started_ = false;
};

}  // namespace ijpd

#endif  // IJPD_PLATFORM_DISPLAY_SERVICE_H
