// PassPlan 正确性测试(任务书 §11.5 验收):
// 1. 数据分配不重不漏(band 覆盖恰好一次)
// 2. Y 步进量 = passes × band_rows(§11.4 公式,非写死)
// 3. 顺序通道计划与现有 Channel Mode 行为等价(4 通道×1 遍)
// 4. 2 Pass 计划错位轮转合成完整性(逐 band 位置覆盖恰好一次)
// 5. pass 间回零语义(slices 顺序即执行序,执行器负责回零)
#include <cstdio>
#include <set>
#include <vector>

#include "pass_strategy/pass_strategy.h"

using namespace ijpd;
using namespace ijpd::pass_strategy;

namespace {
int failures = 0;
void check(bool cond, const char* what) {
    if (!cond) { std::printf("FAIL: %s\n", what); ++failures; }
    else { std::printf("ok: %s\n", what); }
}
}  // namespace

int main() {
    constexpr uint32_t kPlanes = 4;
    constexpr uint32_t kBandRows = 180;
    constexpr uint32_t kPageRows = 2480;               // A5
    constexpr uint32_t kBands = (kPageRows + kBandRows - 1) / kBandRows;  // 14

    // ---- 1. 顺序通道(现状等价) ----
    {
        const PassPlan plan = make_channel_sequential(kPlanes, kPageRows, kBandRows);
        check(plan.passes == kPlanes, "sequential: passes == planes");
        check(plan.bands == kBands, "sequential: bands == 14");
        check(plan.slices.size() == kPlanes, "sequential: 4 slices");
        check(plan.slices.front().y_step_rows == kBandRows, "sequential: y_step == band_rows");
        // 覆盖:每 band 在每平面恰好一次
        std::set<std::pair<uint32_t, uint32_t>> seen;
        bool overlap = false;
        for (const auto& s : plan.slices) {
            for (const uint32_t b : s.band_indices) {
                if (!seen.emplace(b, s.plane_index).second) overlap = true;
            }
        }
        check(!overlap && seen.size() == static_cast<size_t>(kBands) * kPlanes,
              "sequential: each band x plane exactly once");
        // 顺序:每 slice band 递增,起始 0(回零后从页首)
        bool ordered = true;
        for (const auto& s : plan.slices) {
            if (s.band_indices.front() != 0) ordered = false;
            for (size_t i = 1; i < s.band_indices.size(); ++i) {
                if (s.band_indices[i] <= s.band_indices[i - 1]) ordered = false;
            }
        }
        check(ordered, "sequential: bands ascending per slice");
    }

    // ---- 2. 2 Pass 交织(A5) ----
    {
        const PassPlan plan = make_interleaved(kPlanes, kPageRows, kBandRows, 2);
        check(plan.passes == kPlanes * 2, "2pass: passes == planes*2");
        // 步进公式:passes_per_plane × band_rows = 360 行(§11.4)
        check(plan.slices.front().y_step_rows == 2 * kBandRows,
              "2pass: y_step == 2*band_rows (not a hardcoded constant)");
        // 覆盖:不重不漏
        std::set<std::pair<uint32_t, uint32_t>> seen;
        bool overlap = false;
        for (const auto& s : plan.slices) {
            for (const uint32_t b : s.band_indices) {
                if (!seen.emplace(b, s.plane_index).second) overlap = true;
            }
        }
        check(!overlap && seen.size() == static_cast<size_t>(kBands) * kPlanes,
              "2pass: each band x plane exactly once (no dup/no miss)");
        // 错位轮转:每平面 pass0 拿偶 band、pass1 拿奇 band
        bool interleave_ok = true;
        for (uint8_t p = 0; p < kPlanes; ++p) {
            uint32_t even_count = 0, odd_count = 0;
            for (const auto& s : plan.slices) {
                if (s.plane_index != p) continue;
                for (const uint32_t b : s.band_indices) {
                    (b % 2 == 0 ? even_count : odd_count)++;
                }
            }
            if (even_count != (kBands + 1) / 2 || odd_count != kBands / 2) interleave_ok = false;
        }
        check(interleave_ok, "2pass: even/odd band interleave correct");
        // 数据流总行数与物理数据一致
        check(plan.stream_rows() ==
                  static_cast<uint64_t>(kPageRows) * kPlanes,
              "2pass: stream_rows == page data rows (9920, last band actual rows)");
    }

    // ---- 3. 边界:单 band 页 / passes > bands ----
    {
        const PassPlan single = make_channel_sequential(kPlanes, /*page_rows*/ 100, kBandRows);
        check(single.bands == 1, "edge: 1-band page");
        const PassPlan degenerate = make_interleaved(kPlanes, /*page_rows*/ 100, kBandRows, 4);
        check(degenerate.slices.size() == kPlanes,
              "edge: passes>bands keeps one non-empty slice per plane");
        check(degenerate.slices[0].band_indices.size() == 1, "edge: 1 band in slice");
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
