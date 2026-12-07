// pass_strategy.cpp —— PassPlan 构造(纯计算)
#include "pass_strategy/pass_strategy.h"

namespace ijpd {
namespace pass_strategy {

namespace {
// 通用构造:band i → pass (i % passes);每个 pass 内每平面都执行一遍。
// slices 顺序:pass 0(C 各 band, M 各 band, ...) → pass 1(...)。
// 即通道外层、轮次内层——与顺序通道(C 全页→M 全页)的套印习惯一致,
// 多 Pass 时每颜色连续完成自己的全部轮次再切换下一色。
PassPlan build(uint32_t planes, uint32_t page_rows, uint32_t band_rows,
               uint32_t passes_per_plane) noexcept {
    PassPlan plan;
    plan.band_rows = band_rows;
    plan.page_rows = page_rows;
    plan.planes = planes;
    plan.passes = planes * passes_per_plane;
    plan.bands = (page_rows + band_rows - 1) / band_rows;

    plan.slices.reserve(plan.passes);
    for (uint32_t plane = 0; plane < planes; ++plane) {
        for (uint32_t pass = 0; pass < passes_per_plane; ++pass) {
            PassSlice s;
            s.pass_index = pass;
            s.plane_index = static_cast<uint8_t>(plane);
            s.y_step_rows = passes_per_plane * band_rows;
            s.band_indices.reserve(plan.bands);
            for (uint32_t band = 0; band < plan.bands; ++band) {
                if (band % passes_per_plane == pass) {
                    s.band_indices.push_back(band);
                }
            }
            // 单 band 页等边界:该轮可能没有分配到 band(passes > bands 时)
            if (!s.band_indices.empty()) {
                plan.slices.push_back(s);
            }
        }
    }
    plan.passes = plan.slices.size();
    return plan;
}
}  // namespace

PassPlan make_channel_sequential(uint32_t planes, uint32_t page_rows,
                                 uint32_t band_rows) noexcept {
    return build(planes, page_rows, band_rows, /*passes_per_plane*/ 1);
}

PassPlan make_interleaved(uint32_t planes, uint32_t page_rows,
                          uint32_t band_rows, uint32_t passes) noexcept {
    if (passes == 0) passes = 1;
    return build(planes, page_rows, band_rows, passes);
}

}  // namespace pass_strategy
}  // namespace ijpd
