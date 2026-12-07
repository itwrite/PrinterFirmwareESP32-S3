# PrintEngineKit V3 开发进度

## 当前阶段
- 阶段：Phase 0 现有项目审查（完成）
- 状态：两份产出文档已交付，待项目负责人审查裁决冲突清单
- 最近更新时间：2026-12-07

## 已完成
- [x] 固件全景审查（组件/任务/链路/状态机/运动/协议/Mock/构建）→
      `docs/PRINTENGINE_V3_EXISTING_ARCHITECTURE.md`
- [x] App + Swift 包审查（15 文件结构、点阵链路、IJPD 发送、profile 机制、测试现状）→ 同上文档 §3
- [x] 迁移计划与 Package 抽象规划（6 个包，三批次节奏）→
      `docs/PRINTENGINE_V3_MIGRATION_PLAN.md`
- [x] 冲突清单 4 项（双向蛇形、band 高度常量、Y 行程钳制、协议 ACK 缺位）

## 进行中
- [ ] 冲突清单等待裁决：#1 双向蛇形 vs 任务书单向扫描（建议：保留蛇形+新增 single_direction 配置）

## 待处理
- [ ] Phase 1：`components/ijpd_protocol` 拆包 + `IJPDKit` Swift 包骨架
- [ ] 文档修订：`docs/protocols/ijpd-data-tcp.md:128-129` 超时/缓冲值与代码对齐（60s/8KB）
- [ ] IJPDClient.swift:334 过时注释（"默认 16KB"→实际 60KB）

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
