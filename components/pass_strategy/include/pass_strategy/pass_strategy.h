// ============================================================================
// pass_strategy.h —— 多 Pass 打印计划(任务书 §11,PKG-6)
//
// 统一两种执行模型为"子集序列+步进量+回零":
//   顺序通道(Channel Mode):每颜色一个 pass,pass 内全页行,pass 间回零
//   多 Pass 交织:每颜色 N 个 pass,band 错位分配,pass 间回零,Y 步进 ×N
//
// 数据分配不重不漏(§11.5):每个 band 恰好属于一个 (pass,plane) 子集。
// Y 步进量由参数计算(§11.4):page_rows / bands,多 Pass 时乘以 pass 数——
// 不写死任何"N Pass = 固定行数"。
//
// 纯计算,无 I/O;host 与设备共用(平台无关)。
// ============================================================================
#ifndef IJPD_PASS_STRATEGY_H
#define IJPD_PASS_STRATEGY_H

#include <cstdint>
#include <vector>

namespace ijpd {
namespace pass_strategy {

// 单个执行子集:一轮扫描序列(该 pass 内逐 band 提交+扫描+Y 步进)
struct PassSlice {
    uint32_t pass_index = 0;       // 轮次(0-based)
    uint8_t plane_index = 0;       // 颜色通道
    // 本 pass 覆盖的 band 序列(页内 band 序号,递增)
    std::vector<uint32_t> band_indices;
    // pass 内相邻 band 的 Y 步进(行当量);pass 间由执行器回零。
    uint32_t y_step_rows = 0;
    // slice 起始 Y 偏移(行当量):回零后先步进到此位置再扫首 band。
    // = band_indices.front() * band_rows(错位轮转的自然结果)。
    uint32_t first_row_offset_rows = 0;
};

// 完整打印计划
struct PassPlan {
    uint32_t band_rows = 0;        // band 高(行)= 喷头一次扫描覆盖行数
    uint32_t bands = 0;            // 页 band 总数 = ceil(page_rows / band_rows)
    uint32_t page_rows = 0;        // 页高(行)
    uint32_t planes = 0;           // 颜色通道数
    uint32_t passes = 0;           // 执行轮次总数 = slices.size()
    std::vector<PassSlice> slices; // 执行顺序(线性执行;pass 间回零)

    // 数据流总行数 = 页数据行数×平面(每个目标行恰好提交一次,§11.5;
    // 末 band 按实际行数,不按完整 band_rows 计)。
    uint64_t stream_rows() const noexcept {
        return static_cast<uint64_t>(page_rows) * planes;
    }
};

// ---- 顺序通道(Channel Mode 现状):每颜色一遍全页,pass 间回零 ----
PassPlan make_channel_sequential(uint32_t planes, uint32_t page_rows,
                                 uint32_t band_rows) noexcept;

// ---- 多 Pass 交织:band i 分配给 pass (i % passes),pass 间回零 ----
// 每颜色 passes 个轮次;Y 步进 = passes × band_rows(错位轮转,不重不漏)。
// 典型:2 Pass 单色/多色——喷头覆盖率 50% 的两轮互补完成整页(§11.1)。
PassPlan make_interleaved(uint32_t planes, uint32_t page_rows,
                          uint32_t band_rows, uint32_t passes) noexcept;

// ---- Y 步进计算说明(§11.4,供报告/文档引用) ----
// 步进行当量 = passes × band_rows(错位轮转分配的自然结果)。
// 物理步进(mm) = 行当量 / (dpi / 25.4)。喷嘴物理偏移补偿在
// NozzleMap(真实喷头接入后)叠加,当前 Mock 无偏移。

}  // namespace pass_strategy
}  // namespace ijpd

#endif  // IJPD_PASS_STRATEGY_H
