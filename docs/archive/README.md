# 历史档案

这些记录保留各次验收所用的版本、环境、命令与结论。当前操作入口见[文档导航](../README.md)。

## 历史归档

- [版本状态与发布历史](history/releases.md)
- [Mosaicraft 1.15.0 不兼容更新](history/breaking-1.15.0.md)
- [Mosaicraft 项目百科全书 / Project Encyclopedia](history/encyclopedia.md)
- [Mosaicraft Release Checklist](history/release-checklist-legacy.md)

## 测试结果

### 功能与发布验收

- [基础图透明叠加验证](test_results/verification/base-image-overlay-verification.md)
- [边界与一致性修复验证](test_results/verification/bugfix-verification.md)
- [CLI、HTML 工程与回导验收记录](test_results/verification/cli-projects-verification.md)
- [平均颜色 HSV v2 验证](test_results/verification/color-order-verification.md)
- [构建入口与引擎整理验收](test_results/verification/engine-refactor-verification.md)
- [指定目标图 HTML 工程生成测试](test_results/verification/html-nahaki-generation-check.md)
- [无版本工程生成检查](test_results/verification/html-project-generation-check.md)
- [HTML 便携工程真实图库验收](test_results/verification/html-project-real-data-verification.md)
- [HTML 工程单份素材与原文件名验收](test_results/verification/html-project-single-asset-verification.md)
- [HTML 最大缩放与可视窗口加载检查](test_results/verification/html-viewport-check.md)
- [窗口中心加载与素材卸载实测](test_results/verification/html-window-center-check.md)
- [输出格式与超限适配验收](test_results/verification/output-format-verification.md)
- [可选预览图验证](test_results/verification/preview-verification.md)
- [早期智能裁剪发布验收](test_results/verification/smart-crop-release-evidence.md)
- [v1.15.15 智能裁剪初审](test_results/verification/smart-crop-v1-15-15-preliminary.md)
- [同尺寸素材免重编码验证](test_results/verification/same-size-normalization.md)

### 性能报告与数据

- [CI 与打包历史采样](test_results/performance/packaging-20261108.md)
- [CPU、CUDA 和 Vulkan 多轮复测](test_results/performance/backend-retest-20261118.md)
- [CPU、CUDA 和 Vulkan 重负载复测](test_results/performance/backend-scale-20261118.md)
- [全项目匹配优化报告](test_results/performance/matching-optimization-20261118.md)
- [第一轮缓存与建库优化验收](test_results/performance/performance-phase1.md)
- [第二轮有界匹配验收](test_results/performance/performance-phase2.md)
- [v1.14.0 性能与稳定性验收报告](test_results/performance/performance-v1.14.0.md)
- [v1.14.1 选图提速与内存收敛验收报告](test_results/performance/performance-v1.14.1.md)
- [v1.14.5 性能与兼容说明](test_results/performance/performance-v1.14.5.md)
- [配对实验、JSON 与 SVG 原始数据](test_results/performance/README.md)

### 选图与质量研究

- [图库搬移与研究环境历史约定](test_results/studies/portable-paths.md)
- [Mosaicraft 可复现画质对照实验](test_results/studies/quality-study.md)
- [Mosaicraft 选图策略实验](test_results/studies/selection-study.md)

### GPU 验收与实验

- [四后端历史验收](test_results/gpu/portable-gpu-20261113.md)
- [智能裁剪历史测试与实验](test_results/gpu/smart-crop-history.md)
- [CUDA 多架构历史验证](test_results/gpu/cuda-architectures-history.md)
- [CUDA 13.5 迁移验证](test_results/gpu/cuda-13-5-migration.md)
- [CUDA 传输流水线验证](test_results/gpu/cuda-transfer-pipeline.md)
- [动态尺寸 CUDA 特征提取验证](test_results/gpu/dynamic-cuda-features.md)
- [独立 CUDA 评分验证](test_results/gpu/independent-cuda-scoring.md)
- [CUTLASS 轻量化实验](test_results/gpu/smart-crop-cutlass.md)
- [Vulkan 与双 GPU 智能裁剪实验](test_results/gpu/smart-crop-vulkan.md)

## 日志记录

- [运行诊断与 Web UI 验收](logs/runtime-diagnostics-verification.md)
- [运行性能日志与开销对照](logs/runtime-logging-198f2d83b.md)
