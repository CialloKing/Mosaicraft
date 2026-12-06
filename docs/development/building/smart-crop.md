# 智能裁剪构建与模型

## 本地构建

普通源码构建默认不开启智能裁剪。完成[开发环境搭建](environment.md)后，在仓库根目录运行以下命令，准备锁定的 OpenCV 5.1.0 DNN 依赖和模型，再构建、安装 CPU 推理版本。

```powershell
cmake -DSMART_CROP=ON "-DBUILD_DIR=build/dev-smart-crop" -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-smart-crop --config Release --target mosaicraft_test_targets
cmake --install build/dev-smart-crop --config Release --prefix build/smart-crop-local
```

构建入口准备 OpenCV DNN 与锁定的 ONNX 模型。运行时从可执行文件旁的 `models/` 查找模型。使用安装目录中的 CLI 运行真人或动漫归一化。 [智能裁剪教程](../../user_guide/smart-crop.md)

## CUDA 与 Vulkan 构建

Windows/Linux x64 双后端归档需要 CUTLASS CUDA、ncnn Vulkan SDK 和经校验的转换模型。按打包入口准备 SDK 和依赖，再用 `MODE=Models` 与 `MODE=SmartCropVulkanModels` 准备模型。后者从锁定归档取得真人、动漫和显著性的六个 Vulkan 模型文件。 [双后端打包命令](packaging.md#cmake-发布入口)

直接配置本地源码时，用 `MOSAICRAFT_SMART_CROP=ON` 启用推理。Vulkan 另需 `MOSAICRAFT_SMART_CROP_VULKAN=ON` 和 `ncnn_DIR`，部署时用 `MOSAICRAFT_SMART_CROP_VULKAN_MODELS_DIR` 指定校验后的 Vulkan 模型目录。程序从 `models/vulkan/` 读取 `saliency`、`real`、`anime` 的 `.param` 和 `.bin`，从 `models/` 读取 ONNX。启用 CUTLASS CUDA 推理时，使用专用 vcpkg 安装树及打包入口对应的 CUDA 智能裁剪选项。

## 更新 Vulkan 模型

1. 用 `MODE=Models` 取得锁定的 ONNX。按 `cmake/smart-crop-vulkan.json` 准备 ncnn、pnnx 归档并解包 pnnx。使用锁定的 Windows x64 ncnn SDK 构建 `scripts/smart_crop_vulkan_probe`，将 `ncnn_DIR` 指向其 CMake 配置目录。
2. 在装有 Python ONNX 的环境中调用 `scripts/prepare_smart_crop_vulkan.py`。按顺序传入 ONNX 目录、工具目录和新的转换目录，再用 `--probe` 指定探针、`--device` 指定本机的 Vulkan 适配器索引。检查真人、动漫和显著性模型在探针中的运行结果。
3. 更新 `cmake/smart-crop-vulkan.json` 中的模型哈希和 `cmake/smart-crop-vulkan-prebuilt.json` 中版本化归档的地址及 SHA-256。从空目录运行 `MODE=SmartCropVulkanModels` 复验下载和解包。 [探针与转换示例](../../archive/test_results/gpu/smart-crop-vulkan.md#如何复现)

## 模型锁与发布条件

- `cmake/smart-crop-models.json` 锁定三个权重的来源、大小和哈希。YuNet `2023mar` 有对应的 MIT 声明。原 U²-Net 权重的授权说明不能单独证明 rembg 发布附件的导出来源；DeepGHS 仓库模型卡标为 MIT，但所选权重的上游权利链还需核对。维护者接受范围已扩展至现行三个平台的智能裁剪包，包括 Windows/Linux 使用的 Vulkan 转换权重。具体范围见锁定文件。
- 三份权重及审核记录按 `cmake/smart-crop-models.json` 校验。发布矩阵包含 Windows/Linux 的 CUDA + Vulkan 智能裁剪包和 macOS 的 CPU 智能裁剪包，GPU 包还支持 CPU 推理回退。验包默认用生成的测试图核对实际推理设备和输出尺寸。提供锁定的标注正例后，可用原生像素检查额外验证主脸保全。[验包方法](releasing.md#使用原生验包器)
- 初审须覆盖偏侧真人、偏侧动漫、多人、主脸比窗口宽、无脸主体及无明显主体。分别统计两个模式在可保全主脸的样本上是否优于中心裁剪，以及中心裁剪已保全的主脸是否有新切断；另记录无脸主体效果、误移动率、批耗时及峰值内存。把批准的审核文档路径、大小和 SHA-256 写入 `qualityReview`；不得用两个解包正例代替总体质量审核。
- 解包正例锁定 PNG 和人工标注的 `mainFace: [left, top, right, bottom]`（半开坐标）。每张图高 320、宽大于 180，主脸能完整落入 `180×320`，但中心裁剪切脸。开启标注验收时，从其他工作目录运行，以输出像素核对裁剪位置和主脸覆盖，同时检查检测和移动指标。复验已有智能裁剪版本时，使用该版本的源码锁及标注。
