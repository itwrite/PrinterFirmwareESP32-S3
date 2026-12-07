// Band Streaming Mock 喷头单调校验复现测试:
// 14 bands × 4 planes × 180 行(末 band 140 实际+40 零),抓 INVALID_ARGUMENT 现场。
#include <cstdio>
#include <cstring>

#include "core/errors.h"
#include "printer_hal/ricoh_mh5440_mock_hal.h"
#include "printer_hal/printhead_hal.h"

using namespace ijpd;

namespace {

struct Meta { uint32_t row; uint8_t plane; };

int run_repro() {
    RicohMh5440MockConfig cfg{};  // 默认:1748 喷嘴/宽,strict,monotonic
    MockRicohMh5440Hal hal(cfg, nullptr, nullptr);

    PrintheadConfig ph{};
    ph.row_bytes = 219;
    ph.rows_per_second = 100000;  // 无延迟(>1000 → period<1ms 跳过 delay)
    ph.rows_per_plane = 180;
    ph.plane_count = 4;
    ph.channel_count = 4;
    ph.pixel_bits = 1;
    ph.pixel_width = 1748;
    ph.raster_layout = RasterLayout::Planar;
    ph.sequential_channels = true;
    ph.dispatch_planar_rows = true;
    ph.channel_order[0] = RasterChannel::Cyan;
    ph.channel_order[1] = RasterChannel::Magenta;
    ph.channel_order[2] = RasterChannel::Yellow;
    ph.channel_order[3] = RasterChannel::Black;
    const Err berr = hal.begin(ph);
    std::printf("begin err=%d\n", static_cast<int>(berr));
    if (berr != Err::OK) return 1;

    static uint8_t row[219] = {0};
    static uint8_t zero[219] = {0};
    for (int i = 0; i < 219; ++i) row[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);

    constexpr uint32_t kBandRows = 180;
    constexpr uint32_t kPlanes = 4;
    constexpr uint32_t kPageRows = 2480;
    constexpr uint32_t kBands = (kPageRows + kBandRows - 1) / kBandRows;  // 14

    for (uint32_t band = 0; band < kBands; ++band) {
        const uint32_t band_start = band * kBandRows * kPlanes;
        uint32_t rows_in_band = kPageRows - band_start;
        if (rows_in_band > kBandRows * kPlanes) rows_in_band = kBandRows * kPlanes;
        const uint32_t plane_rows = rows_in_band / kPlanes;
        for (uint32_t p = 0; p < kPlanes; ++p) {
            for (uint32_t r = 0; r < kBandRows; ++r) {
                const bool padding = r >= plane_rows;
                const Meta meta{r, static_cast<uint8_t>(p)};
                const Err e = hal.submitRaster(padding ? zero : row, 219, RasterMeta{meta.row, meta.plane});
                if (e != Err::OK) {
                    std::printf("FAIL at band=%u plane=%u row=%u (padding=%d) err=%d\n",
                                band, p, r, padding ? 1 : 0, static_cast<int>(e));
                    const auto st = hal.stats();
                    std::printf("stats: rows_accepted=%llu first_bad_row=%u fault=%d terminal=%d\n",
                                static_cast<unsigned long long>(st.rows_accepted), st.first_bad_row,
                                static_cast<int>(st.fault_count),
                                static_cast<int>(st.terminal_error));
                    return 2;
                }
            }
        }
    }
    std::printf("ALL %u bands OK\n", kBands);
    return 0;
}

}  // namespace

int main() {
    const int rc = run_repro();
    std::printf("exit=%d\n", rc);
    return rc;
}
