# PrintEngineKit V3 开发进度

## 当前阶段
- 阶段：Phase 4/5/6 完成（LZ4 计时/运动协调/PassPlan 执行器+多 Pass 客户端）
- 状态：两端编译通过、固件已烧录（PassPlan 执行器版）；全部 43 host 测试通过；
  实机回归清单待执行（暂停恢复/多纸型/多 Pass 错位轮转）
- 最近更新时间：2026-12-08

## 已完成
- [x] Phase 0 审查 → `docs/PRINTENGINE_V3_EXISTING_ARCHITECTURE.md` / `PRINTENGINE_V3_MIGRATION_PLAN.md`
- [x] 冲突裁决落地：#1 单向扫描+A5 区、#2 band_rows 入 profile、#4 streaming opt-in 字段
- [x] 运动安全改造：单向扫描+空程返回、回程 200mm/s、A5 行程
- [x] PKG-3 IJPDKit Swift 包（IJPDClient/Protocol/Manager/DeviceModel 从 Demo 抽出，public API）
- [x] PKG-5 部分：FlowMeter(core,SPSC 无锁) + streaming 启动阈值(2 band)/高水位背压(6 band)/水位事件
- [x] Band Streaming 一遍过：band-major 数据(App 打包)+每 band 一次扫描喷全 CMYK(56→14 扫描)
- [x] 动态打印区：device_info 安全区上报(195×255)+start_print print_width_um+固件行程运行时化+超限拒绝
- [x] 一致性验收：host 测试 band-major/plane-major 还原逐字节一致 + FlowMeter 阈值语义(test_band_streaming_order)
- [x] Bug 修复链：Mock 平面回绕(band 边界)、末 band 地址公式(plane_rows 步长)、Y 位置双计、
      bpr 严格相等校验放宽(子集宽度合法)、bpr_min=1、schema 加 streaming/print_width_um、
      预检改安全区上限、maxRowsPerPlane 表达式修复、禁用 streaming 的 Mock 单调校验
- [x] Phase 3：Event::Kind 扩展(FlowWindow/BandBuffered/BufferStarved) + 序列化；
      pause_print/resume_print 命令(schema/Hooks/router 分发/print_service 实现/
      printer_app 注册)；断流告警(5s 停滞+30s 节流)；恢复一致性说明
- [x] App：pausePrint/resumePrint + flow_window/band_buffered/buffer_starved 事件解析
      (isPaused/bufferStarved/bufferRowsPublished 发布) + 打印页暂停/恢复按钮
- [x] App：断线自动重连(意外断连一次重试；主动 disconnect 不触发)
- [x] 协议文档：ijpd-control.md 加 pause/resume/Band Streaming 通知事件章节；
      ijpd-data-tcp.md 过时值修正(60s/8192B)

## 进行中
- [ ] 动态打印区实机验证（A5/6寸各打一次对比尺寸；代码已完成，验证中遇 Wi-Fi 断连干扰）

## 待处理
- [ ] 转换后自动重连（iOS 高负载踢无外网 SoftAP 的缓解）
- [ ] Phase 3：显式流控窗口/Segment ACK/重传/断流恢复/暂停恢复（协议 v2 消息）
- [x] Phase 4：LZ4/RAW 对比——固件解压计时埋点(decompress_ms 事件字段)、
      App LZ4 压缩耗时日志、合成特征基准(tools/lz4_vs_raw_bench.py)、
      报告骨架 docs/PERFORMANCE_LZ4_VS_RAW.md(实机数据待填充)
- [ ] Phase 5：运动协调(喷墨使能窗口抽象)——PKG-1 motion_core 剥离
- [x] Phase 6 框架：PKG-6 pass_strategy(PassPlan 统一顺序通道/多 Pass 交织模型;
      band 错位分配不重不漏;y_step=passes×band_rows 参数化公式;
      host 测试 15 项全过。设备侧消费接入随 Phase 5 运动协调)
- [ ] Phase 7：回归+性能报告
- [ ] 文档修订：`docs/protocols/ijpd-data-tcp.md:128-129` 超时/缓冲值与代码对齐（60s/8KB）
- [ ] 诊断 printf 清理判定（ricoh_mh5440_mock_hal monotonic fail 输出——保留为失败诊断）

## 修改文件
- `docs/PRINTENGINE_V3_EXISTING_ARCHITECTURE.md`：新增
- `docs/PRINTENGINE_V3_MIGRATION_PLAN.md`：新增
- `docs/PRINTENGINE_V3_DEVELOPMENT_PROGRESS.md`：新增
- （未修改任何业务代码 ✓ Phase 0 约束）

## 测试记录
- 测试环境：只读审查，无运行时测试
- 测试输入：固件仓库 + iOS 仓库全量源码
- 测试结果：审查结论均可由文档内 文件:行号 复核
- 未通过项：无

## 风险与问题
- 问题：print_service.cpp 1489 行单文件承载过多
- 影响：Band Streaming 若继续内联将加剧不可维护
- 处理方案：迁移计划 §0.2 PKG-5 独立包 + §3 Phase 2 拆分策略
- 问题：USB 串口连接不稳定（本次会话多次掉线/重枚举）
- 影响：现场标定效率
- 处理方案：建议独立供电+换线（硬件事项）

## 下一步
1. 裁决冲突清单 #1-#4
2. 进入 Phase 1：ijpd_protocol 拆包（FW）+ IJPDKit 建包（iOS）
