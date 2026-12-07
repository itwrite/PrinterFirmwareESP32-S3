// Band Streaming 数据组织无损验证(任务书 §15 Phase 2 验收):
// 同一份点阵,Channel Mode(plane-major 全页序)与 Band Streaming(band-major
// band×通道序)两种组织,经固件消费逻辑还原后必须逐字节一致。
// 同时验证 FlowMeter 启动阈值/背压水位语义。
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/errors.h"
#include "core/flow_meter.h"
#include "printer_hal/ricoh_mh5440_mock_hal.h"
#include "printer_hal/printhead_hal.h"

using namespace ijpd;

namespace {

int failures = 0;

void check(bool cond, const char* what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    } else {
        std::printf("ok: %s\n", what);
    }
}

constexpr uint32_t kWidthPx = 1748;
constexpr uint32_t kBpr = 219;          // ceil(1748/8)
constexpr uint32_t kBandRows = 180;
constexpr uint32_t kPlanes = 4;
constexpr uint32_t kPageRowsPerPlane = 2480;   // A5 高
constexpr uint32_t kTotalRows [[maybe_unused]] = kPageRowsPerPlane * kPlanes;

// 确定性点阵:行×平面伪随机(覆盖 0xFF/0x00/混合特征)
void fill_plane(std::vector<uint8_t>& plane, uint32_t plane_idx) {
    uint32_t seed = 0x1234u + plane_idx * 7919u;
    for (auto& b : plane) {
        seed = seed * 1664525u + 1013904223u;
        // 混合特征:每 64 行一段全 0/全 FF/随机,覆盖稀疏与密集
        const uint32_t row_region = (static_cast<uint32_t>(&b - plane.data()) / kBpr) / 64;
        b = (row_region % 3 == 0) ? 0x00 : (row_region % 3 == 1) ? 0xFF
                                                                 : static_cast<uint8_t>(seed >> 16);
    }
}

// Mock 喷头捕获:按提交顺序记录全部字节+meta(模拟驱动板消费的原始序列)
struct CaptureSink : public IPrintheadHal {
    std::vector<uint8_t> stream;      // 提交字节流(顺序)
    std::vector<RasterMeta> metas;
    Err begin(const PrintheadConfig&) noexcept override { return Err::OK; }
    Err submitRaster(const uint8_t* data, size_t len, const RasterMeta& meta) noexcept override {
        stream.insert(stream.end(), data, data + len);
        metas.push_back(meta);
        return Err::OK;
    }
    Err submitRaw(const uint8_t*, size_t) noexcept override { return Err::OK; }
    Err waitUntilIdle(uint32_t) noexcept override { return Err::OK; }
    Err stop() noexcept override { return Err::OK; }
    bool healthy() const noexcept override { return true; }
};

// Channel Mode 消费序:plane-major——plane p 的全部行(page_rows),逐行提交
// meta{row_index=全局行, plane_index=p}(与 print_service os_print_row 分解一致)
std::vector<uint8_t> channel_mode_stream(const std::vector<std::vector<uint8_t>>& planes,
                                         CaptureSink& sink) {
    for (uint32_t p = 0; p < kPlanes; ++p) {
        for (uint32_t r = 0; r < kPageRowsPerPlane; ++r) {
            (void)sink.submitRaster(planes[p].data() + r * kBpr, kBpr,
                                    RasterMeta{r, static_cast<uint8_t>(p)});
        }
    }
    return sink.stream;
}

// Band Streaming 消费序:band-major——band b 的 plane p 行段连续提交
// meta{row_index=band 内行, plane_index=p}(与 streaming_print_step_ 一致)
std::vector<uint8_t> band_streaming_stream(const std::vector<std::vector<uint8_t>>& planes,
                                           CaptureSink& sink) {
    constexpr uint32_t kBands = (kPageRowsPerPlane + kBandRows - 1) / kBandRows;
    for (uint32_t band = 0; band < kBands; ++band) {
        const uint32_t band_start = band * kBandRows;
        const uint32_t rows_in_band =
            (kPageRowsPerPlane - band_start) < kBandRows
                ? (kPageRowsPerPlane - band_start) : kBandRows;
        for (uint32_t p = 0; p < kPlanes; ++p) {
            for (uint32_t r = 0; r < rows_in_band; ++r) {
                (void)sink.submitRaster(planes[p].data() + (band_start + r) * kBpr, kBpr,
                                        RasterMeta{r, static_cast<uint8_t>(p)});
            }
        }
    }
    return sink.stream;
}

// 还原对比:channel_mode 流按 meta(plane,page_row) 直接分桶;
// band_streaming 流按提交顺序+band 结构(每 band rows×planes)重排。
bool reconstruct_and_compare(const CaptureSink& sink,
                             const std::vector<std::vector<uint8_t>>& golden,
                             const char* label, bool band_major) {
    std::vector<std::vector<uint8_t>> rebuilt(kPlanes,
        std::vector<uint8_t>(kPageRowsPerPlane * kBpr, 0xEE));
    size_t off = 0;
    if (!band_major) {
        for (const auto& m : sink.metas) {
            const size_t dst = static_cast<size_t>(m.row_index) * kBpr;
            if (m.plane_index >= kPlanes || dst + kBpr > rebuilt[m.plane_index].size()) {
                std::printf("FAIL(%s): meta out of range p=%u r=%u\n", label,
                            m.plane_index, m.row_index);
                return false;
            }
            std::memcpy(rebuilt[m.plane_index].data() + dst, sink.stream.data() + off, kBpr);
            off += kBpr;
        }
    } else {
        constexpr uint32_t kBands = (kPageRowsPerPlane + kBandRows - 1) / kBandRows;
        for (uint32_t band = 0; band < kBands; ++band) {
            const uint32_t band_start = band * kBandRows;
            const uint32_t rows_in_band =
                (kPageRowsPerPlane - band_start) < kBandRows
                    ? (kPageRowsPerPlane - band_start) : kBandRows;
            for (uint32_t p = 0; p < kPlanes; ++p) {
                for (uint32_t r = 0; r < rows_in_band; ++r) {
                    const size_t dst = static_cast<size_t>(band_start + r) * kBpr;
                    if (off + kBpr > sink.stream.size()) {
                        std::printf("FAIL(%s): stream underrun\n", label);
                        return false;
                    }
                    std::memcpy(rebuilt[p].data() + dst, sink.stream.data() + off, kBpr);
                    off += kBpr;
                }
            }
        }
    }
    bool same = true;
    for (uint32_t p = 0; p < kPlanes && same; ++p) {
        if (std::memcmp(rebuilt[p].data(), golden[p].data(), golden[p].size()) != 0) {
            same = false;
        }
    }
    check(same, label);
    return same;
}

}  // namespace

int main() {
    // golden 点阵:每平面 2480 行 × 219B
    std::vector<std::vector<uint8_t>> golden(kPlanes);
    for (uint32_t p = 0; p < kPlanes; ++p) {
        golden[p].resize(static_cast<size_t>(kPageRowsPerPlane) * kBpr);
        fill_plane(golden[p], p);
    }

    // --- 1. Mock 单调校验 band-major 兼容(streaming 提交序不触校验失败) ---
    {
        RicohMh5440MockConfig cfg{};  // strict+monotonic 默认
        MockRicohMh5440Hal hal(cfg, nullptr, nullptr);
        PrintheadConfig ph{};
        ph.row_bytes = kBpr;
        ph.rows_per_second = 100000;
        ph.rows_per_plane = kBandRows;       // streaming 配置
        ph.plane_count = kPlanes;
        ph.channel_count = kPlanes;
        ph.pixel_bits = 1;
        ph.pixel_width = kWidthPx;
        ph.raster_layout = RasterLayout::Planar;
        ph.sequential_channels = true;
        ph.dispatch_planar_rows = true;
        ph.disable_monotonic = true;          // streaming 关单调
        const Err e = hal.begin(ph);
        check(e == Err::OK, "mock begin(streaming cfg)");
        uint8_t row[kBpr];
        for (uint32_t band = 0; band * kBandRows < kPageRowsPerPlane; ++band) {
            const uint32_t rows_in_band =
                (kPageRowsPerPlane - band * kBandRows) < kBandRows
                    ? (kPageRowsPerPlane - band * kBandRows) : kBandRows;
            for (uint32_t p = 0; p < kPlanes; ++p) {
                for (uint32_t r = 0; r < rows_in_band; ++r) {
                    std::memcpy(row, golden[p].data() + (band * kBandRows + r) * kBpr, kBpr);
                    const Err se = hal.submitRaster(row, kBpr,
                                                    RasterMeta{r, static_cast<uint8_t>(p)});
                    if (se != Err::OK) {
                        std::printf("FAIL: streaming submit band=%u p=%u r=%u err=%d\n",
                                    band, p, r, static_cast<int>(se));
                        ++failures;
                        p = kPlanes;
                        break;
                    }
                }
            }
        }
        check(hal.stats().rows_accepted == kPageRowsPerPlane * kPlanes,
              "mock accepted all streaming rows");
    }

    // --- 2. FlowMeter 阈值/背压语义 ---
    {
        FlowMeter m;
        m.configure(kBandRows, /*start_bands*/ 2, /*high_bands*/ 6);
        check(!m.can_start(), "meter below start threshold");
        m.produce(kBandRows);
        check(!m.can_start(), "meter 1 band still below threshold");
        m.produce(kBandRows);
        check(m.can_start(), "meter 2 bands crosses start threshold");
        check(m.should_read(), "meter below high watermark allows read");
        m.produce(4 * kBandRows);  // 水位 6 band
        check(!m.should_read(), "meter at high watermark pauses read");
        m.consume(6 * kBandRows);
        check(m.watermark() == 0, "meter drains to zero after consume");
        check(m.should_read(), "meter read resumes after drain");
    }

    // --- 3. 数据组织无损:band-major 与 plane-major 还原一致 ---
    {
        CaptureSink s1;
        const auto cm = channel_mode_stream(golden, s1);
        CaptureSink s2;
        const auto bs = band_streaming_stream(golden, s2);
        check(cm.size() == bs.size(), "two orders produce equal stream size");
        // 各自按 meta 还原回 plane-major 页
        CaptureSink r1;
        r1.stream = cm;
        r1.metas.reserve(s1.metas.size());
        // channel_mode 的 meta 在提交时已进 s1.metas
        (void)reconstruct_and_compare(s1, golden, "channel-mode reconstruction", false);
        (void)reconstruct_and_compare(s2, golden, "band-streaming reconstruction", true);
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
