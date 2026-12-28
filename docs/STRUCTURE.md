# 文档目录规范

`docs/` 根目录使用 `README.md` 作导航，使用 `STRUCTURE.md` 说明目录和维护方式。

```text
docs/
├── README.md
├── STRUCTURE.md
├── archive/
│   ├── test_results/
│   ├── history/
│   └── logs/
├── development/
│   ├── building/
│   └── architecture/
└── user_guide/
    └── reference/
```

| 位置 | 内容 |
| --- | --- |
| `archive/test_results/` | 功能与发布验收、性能对照、实验方法和对应的 JSON、SVG 数据。按 verification、performance、gpu、studies 等主题存放 |
| `archive/history/` | 版本状态、旧版操作与发布说明。发版摘要写入 `releases.md` 对应版本 |
| `archive/logs/` | 运行日志、诊断输出与日志功能的历史记录 |
| `development/building/` | 环境搭建、构建、测试、安装、CI、发布步骤及 SDK 或模型维护 |
| `development/architecture/` | 产品架构、模块边界、数据契约、运行方式与实现原理 |
| `user_guide/` | 面向用户的下载、操作、排查教程。CLI 和 Web UI 操作就近与对应指南一起维护 |
| `user_guide/reference/` | 面向使用者的接口参数、JSON 字段与指标口径 |

## 更新规则

1. 按读者和任务确定位置。混有用户用法、实现细节和实测结果的长页可拆开并互相链接。
2. 以实现核对行为，以 `cli-options.json` 核对 CLI 参数，以 `contracts.json` 核对版本。发布说明中的附件状态应与实际验收一致。
3. 历史记录保留当时的版本、环境、输入、样本范围和验收状态。移动后更新导航链接，保存原始数据文件名和内容。哈希锁引用的文件移动后同步更新锁里的路径并校验摘要。
4. 每篇文档要能从[文档导航](README.md)到达。历史报告由[历史档案](archive/README.md)统一索引。相对链接按所在文档解析，Shell 示例注明命令执行位置。
5. 第三方依赖的 `SOURCE.md` 与许可证随依赖存放。CLI / Web UI 归档随附用户指南及参考文档。新增指向仅在仓库提供的页面的链接时，将目标加入 `cmake/release/ReleaseDocumentation.cmake` 的 `online_documents`，供打包时转换。
6. markdown文档跳转锚点采用HTML锚点格式。

<a id="check-and-packaging"></a>

## 检查与打包

在仓库根目录构建原生文档检查器，然后检查导航、相对链接和锚点。

```sh
cmake -S tools/release-check -B build/check-docs -DCMAKE_BUILD_TYPE=Release
cmake --build build/check-docs --config Release
./build/check-docs/mosaicraft_release_check --docs .
```

Visual Studio 生成器下运行 `build/check-docs/Release/mosaicraft_release_check.exe --docs .`。验收精简布局的归档时，用 `--package-docs <解包目录>` 从包内 README 检查页面可达性及本地链接。日常 CI 与 CTest 的 `documentation_native` 使用仓库检查入口。 [打包流程](development/building/packaging.md)
