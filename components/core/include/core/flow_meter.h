// ============================================================================
// flow_meter.h —— 打印缓存水位计量(平台无关,SPSC 无锁)
//
// Band Streaming(任务书 §7)的最小水位语义:生产端(接收/解码)与消费端(打印)
// 各自推进单调递增的行计数,水位 = produced - consumed。
// - 启动阈值:watermark >= start_rows 才允许消费端开始(§7.3)。
// - 高水位背压:watermark >= high_rows 时生产端暂停读 socket(§7.6),
//   TCP 窗口随之关闭,App 停发——与既有 rx_should_read 同构。
// - 断流:watermark == 0 且数据未收完 → 消费端安全等待(不喷墨)。
// 计数回绕:uint32 行数在可预见任务规模内不回绕;uint16 水位取模安全
// (diff 恒 <= produced 起点)。
// ============================================================================
#ifndef IJPD_CORE_FLOW_METER_H
#define IJPD_CORE_FLOW_METER_H

#include <atomic>
#include <cstdint>

namespace ijpd {

class FlowMeter {
public:
    void configure(uint32_t band_rows, uint32_t start_bands,
                   uint32_t high_bands) noexcept {
        band_rows_.store(band_rows, std::memory_order_relaxed);
        start_rows_.store(band_rows * start_bands, std::memory_order_relaxed);
        high_rows_.store(band_rows * high_bands, std::memory_order_relaxed);
    }

    // 生产端:接收/解码推进 produced(任意线程,单调递增)。
    void produce(uint32_t rows) noexcept {
        produced_.fetch_add(rows, std::memory_order_acq_rel);
    }

    // 消费端:打印推进 consumed。
    void consume(uint32_t rows) noexcept {
        consumed_.fetch_add(rows, std::memory_order_acq_rel);
    }

    uint32_t watermark() const noexcept {
        return produced_.load(std::memory_order_acquire) -
               consumed_.load(std::memory_order_acquire);
    }

    // 消费端是否允许启动/继续(启动阈值以上或已有存量可消费)。
    bool can_start() const noexcept {
        return watermark() >= start_rows_.load(std::memory_order_acquire);
    }
    bool has_band() const noexcept {
        return watermark() >= band_rows_.load(std::memory_order_relaxed);
    }

    // 生产端是否应继续读 socket(低于高水位)。
    bool should_read() const noexcept {
        return watermark() < high_rows_.load(std::memory_order_acquire);
    }

    uint32_t produced_rows() const noexcept {
        return produced_.load(std::memory_order_acquire);
    }
    uint32_t consumed_rows() const noexcept {
        return consumed_.load(std::memory_order_acquire);
    }

private:
    std::atomic<uint32_t> produced_{0};
    std::atomic<uint32_t> consumed_{0};
    std::atomic<uint32_t> band_rows_{0};
    std::atomic<uint32_t> start_rows_{0};
    std::atomic<uint32_t> high_rows_{0};
};

}  // namespace ijpd

#endif  // IJPD_CORE_FLOW_METER_H
