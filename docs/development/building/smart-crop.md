# 智能裁剪构建与模型

<a id="smart-crop-build"></a>

## 构建入口与运行时模型路径

本地开发（CPU、CUDA CUTLASS、Vulkan ncnn 及其自由组合）与正式归档打包命令已统一维护在 [1. 开发环境搭建](environment.md) 和 [2. 构建、打包和安装流程](packaging.md#cmake-release-entry)，功能用法见 [智能裁剪教程](../../user_guide/smart-crop.md)。

- **运行时模型位置**：Windows / Linux 的 CLI 与桌面端从可执行文件旁的 `models/` 读取 ONNX，从 `models/vulkan/` 读取 `saliency`、`real`、`anime` 的 `.param` 和 `.bin`；macOS ARM64 CLI 从可执行文件旁的 `models/` 读取 ONNX，Qt 桌面应用包从 `MosaicraftDesktop.app/Contents/Resources/models/` 读取 ONNX（随 `.app` 一起签名）。
- **直接配置源码时的 CMake 变量**：启用推理传 `MOSAICRAFT_SMART_CROP=ON`（`MOSAICRAFT_SMART_CROP_MODELS_DIR` 指定校验后的 ONNX 目录）；CUDA CUTLASS 传 `MOSAICRAFT_SMART_CROP_CUDA=ON` 与 `MOSAICRAFT_SMART_CROP_CUTLASS=ON`（使用 `smart-crop-cutlass` 依赖树）；Vulkan 另传 `MOSAICRAFT_SMART_CROP_VULKAN=ON`、`ncnn_DIR`、`MOSAICRAFT_NCNN_LICENSE` 与 `MOSAICRAFT_SMART_CROP_VULKAN_MODELS_DIR`。

CUDA 智能裁剪默认使用 CUTLASS。选择 cuDNN 后端时，在开发准备命令中加 `-DSMART_CROP_CUDA=ON -DSMART_CROP_CUTLASS=OFF -DMOSAICRAFT_CUDNN_SDK=<SDK 目录>`。支持 cuDNN 9.28.1 起的 9.x，需匹配 CUDA 13。重新分发运行库仍需通过项目的文件清单和哈希校验。

## 更新 Vulkan 模型

1. 用 `MODE=Models` 取得锁定的 ONNX。按 `cmake/manifests/smart-crop-vulkan.json` 准备 ncnn、pnnx 归档并解包 pnnx。使用 Windows x64 静态 Vulkan ncnn SDK（至少为 `20261020`） 构建 `scripts/smart_crop/smart_crop_vulkan_probe`，将 `ncnn_DIR` 指向其 CMake 配置目录。
2. 在装有 Python ONNX 的环境中调用 `scripts/smart_crop/prepare_smart_crop_vulkan.py`。按顺序传入 ONNX 目录、工具目录和新的转换目录，再用 `--probe` 指定探针、`--device` 指定本机的 Vulkan 适配器索引。检查真人、动漫和显著性模型在探针中的运行结果。
3. 更新 `cmake/manifests/smart-crop-vulkan.json` 中的模型哈希和 `cmake/manifests/smart-crop-vulkan-prebuilt.json` 中版本化归档的地址及 SHA-256。从空目录运行 `MODE=SmartCropVulkanModels` 复验下载和解包。 [探针与转换示例](../../archive/test_results/gpu/smart-crop-vulkan.md#如何复现)

<a id="model-lock-and-release-gate"></a>

## 模型锁与发布条件

- `cmake/manifests/smart-crop-models.json` 锁定三个权重的来源、大小和哈希。YuNet `2023mar` 有对应的 MIT 声明。原 U²-Net 权重的授权说明不能单独证明 rembg 发布附件的导出来源；DeepGHS 仓库模型卡标为 MIT，但所选权重的上游权利链还需核对。维护者接受范围已扩展至现行三个平台的智能裁剪包，包括 Windows/Linux 使用的 Vulkan 转换权重。具体范围见锁定文件。
- 三份权重及审核记录按 `cmake/manifests/smart-crop-models.json` 校验。默认发布 Windows/Linux 的 CUDA + Vulkan 智能裁剪包（CLI/Web UI 与 Qt 桌面端均支持 CPU 推理回退），按需提供 macOS 的 CPU 智能裁剪包（CLI/Web UI 与 Qt 桌面端）。验包默认用生成的测试图核对实际推理设备和输出尺寸。提供锁定的标注正例后，可用原生像素检查额外验证主脸保全。[验包方法](releasing.md#native-package-verifier)
- 初审须覆盖偏侧真人、偏侧动漫、多人、主脸比窗口宽、无脸主体及无明显主体。分别统计两个模式在可保全主脸的样本上是否优于中心裁剪，以及中心裁剪已保全的主脸是否有新切断；另记录无脸主体效果、误移动率、批耗时及峰值内存。把批准的审核文档路径、大小和 SHA-256 写入 `qualityReview`；不得用两个解包正例代替总体质量审核。
- 解包正例锁定 PNG 和人工标注的 `mainFace: [left, top, right, bottom]`（半开坐标）。每张图高 320、宽大于 180，主脸能完整落入 `180×320`，但中心裁剪切脸。开启标注验收时，从其他工作目录运行，以输出像素核对裁剪位置和主脸覆盖，同时检查检测和移动指标。复验已有智能裁剪版本时，使用该版本的源码锁及标注。
