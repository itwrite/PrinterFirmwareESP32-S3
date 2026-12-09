#!/usr/bin/env python3
# LZ4 vs RAW 压缩特征基准(任务书 §8.3/§14):
# 用 make_packets 的 LZ4 压缩器(与固件解压器交叉验证过)对三类代表性
# 1-bit 点阵数据测压缩率与耗时。数据特征模拟半调输出:
#   sparse  = 文字线稿(大量空白)      dense   = 满幅照片点阵
#   mixed   = 稀疏/密集分段交替(典型照片)
import sys, time, os
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..'))
from tools.make_packets import lz4_compress

BPR = 219          # A5 宽 1748px @1bit
ROWS_PER_PLANE = 2480
PLANES = 4

def make_plane(pattern: str, seed: int) -> bytes:
    rows = ROWS_PER_PLANE
    buf = bytearray(rows * BPR)
    for r in range(rows):
        base = r * BPR
        if pattern == 'sparse':
            # 文字线稿:每行两端空白,中段细笔画
            for c in range(0, BPR, 9):
                buf[base + c] = 0x18 if (r + c) % 3 == 0 else 0x00
        elif pattern == 'dense':
            for c in range(BPR):
                buf[base + c] = ((r * 31 + c * 17 + seed) & 0x55) | 0xA0
        else:  # mixed:照片典型(上 1/3 天空白,中 1/3 纹理,下 1/3 密集)
            frac = r / rows
            for c in range(BPR):
                v = (r * 13 + c * 29 + seed) & 0xFF
                if frac < 0.33:
                    buf[base + c] = v if (c % 37 == 0) else 0
                elif frac < 0.66:
                    buf[base + c] = v & 0x3F
                else:
                    buf[base + c] = v | 0xC0
    return bytes(buf)

def bench(name: str, pattern: str, seed: int):
    total_raw = 0
    total_cmp = 0
    t0 = time.perf_counter()
    for p in range(PLANES):
        plane = make_plane(pattern, seed + p)
        total_raw += len(plane)
        cmp_data = lz4_compress(plane)
        total_cmp += len(cmp_data)
    dt = time.perf_counter() - t0
    ratio = total_cmp / total_raw * 100.0
    mb = total_raw / (1024 * 1024)
    speed = mb / dt if dt > 0 else 0
    print(f"{name:8s} raw={total_raw/1048576:6.2f}MB lz4={total_cmp/1048576:6.2f}MB "
          f"ratio={ratio:5.1f}% 压缩耗时={dt*1000:6.0f}ms "
          f"吞吐={speed:5.1f}MB/s | 传输量节省 {(total_raw-total_cmp)/1048576:5.2f}MB")
    return total_raw, total_cmp

def main():
    print("== LZ4 vs RAW 压缩特征基准 (Python 参考实现, 1-bit 点阵, A5 4 通道) ==")
    print("       (设备解压耗时见实机 print_finished 事件 decompress_ms;App 压缩耗时见传输日志)\n")
    grand_raw = grand_cmp = 0
    counts = {}
    for name, pattern, seed in [('sparse', 'sparse', 1),
                                ('dense', 'dense', 2),
                                ('mixed', 'mixed', 3)]:
        raw, cmp_ = bench(name, pattern, seed)
        grand_raw += raw
        grand_cmp += cmp_
        counts[name] = (raw, cmp_)
    print(f"\n平均: raw={grand_raw/1048576:.2f}MB lz4={grand_cmp/1048576:.2f}MB "
          f"ratio={grand_cmp/grand_raw*100:.1f}%")
    print("特征结论: sparse(文字)压缩收益最大; dense(照片点阵)收益有限;")
    print("         mixed(典型照片)为主要使用场景——以 mixed 行作为 LZ4 默认依据。")

if __name__ == '__main__':
    main()
