# Mosaicraft

[简体中文](README.md) · **English**

Mosaicraft recreates a target image as a mosaic of photos from your image library. It offers a Qt desktop app, a local Web UI, and a command-line tool. You can preview the mosaic, replace individual tiles, stream very large images to disk, and open exported HTML projects offline.

(This project was generated entirely by AI, including all source code.)

[Download the stable release](https://github.com/CialloKing/Mosaicraft/releases/latest) · [Quick start guide](docs/user_guide/quick-start.md) · [Documentation](docs/README.md) · [Development setup](docs/development/building/environment.md)

## Download and run

Under **Assets** on GitHub Releases, choose the package for your platform. Smart crop packages include the CLI and Web UI. Qt packages include the desktop app. The table lists the filename suffixes. [Download the stable release](https://github.com/CialloKing/Mosaicraft/releases/latest) · [Release history](docs/archive/history/releases.md)

| Platform | Smart crop package | Qt desktop package |
| --- | --- | --- |
| Windows x64 | `_windows-x64_cuda-vulkan-smart-crop.zip` | `_windows-x64_qt_cuda-vulkan.zip` |
| Linux x64 | `_linux-x64_cuda-vulkan-smart-crop.tar.gz` | `_linux-x64_qt_cuda-vulkan.tar.gz` |
| macOS ARM64 (when available) | `_macos-arm64_cpu-only-smart-crop.tar.gz` | `_macos-arm64_qt.tar.gz` |

> **Mac binaries may be unavailable for some releases.** Limited macOS ARM64 runner capacity on GitHub Actions has led to long queues, so we’ve temporarily paused automatic macOS CI and packaging. For the latest version, [build from source on macOS](docs/development/building/environment.md#route-b-macos).

The Windows and Linux smart crop packages include models for photos of people and anime artwork, with CPU, CUDA, and Vulkan inference. Vulkan inference is available when building a library or normalizing images from the command line, and when creating a library in the Qt desktop app. Smart crop on macOS uses the CPU. To use the desktop app, extract the package and launch `MosaicraftDesktop` (open `MosaicraftDesktop.app` on macOS). [Smart crop guide](docs/user_guide/smart-crop.md) · [Qt desktop packages](docs/development/building/packaging.md#qt-desktop-packages)

## Quick start

To use the Web UI, launch `MosaicraftWebUI.exe` on Windows or run `./MosaicraftWebUI` from the extracted directory on Linux or macOS. Open [http://localhost:8080](http://localhost:8080) in your browser.

1. On the library-building page (「建库」), import source images to create a library.
2. On the mosaic generation page (「生成马赛克」), select the target image, library, and output path.
3. Preview the tile selections, then generate the mosaic. The task details show which backend ran and how long it took.

Run these CLI commands from the extracted directory. The first command builds a library from the `photos` directory. The second uses that library to turn `target.jpg` into `result.png`.

```sh
./mosaicraft library build photos -o library --size 180x320 -r
./mosaicraft create target.jpg -l library -o result.png --output-tile 18x32 --thumbnail
```

In Windows PowerShell, use `./mosaicraft.exe`. See the [quick start guide](docs/user_guide/quick-start.md) for the full walkthrough.

## Windows File Explorer freezes when right-clicking large AVIF images

Some very large AVIF images contain many grid tiles. When you right-click one, File Explorer may stop responding while reading its properties. If you encounter this problem, disabling the Windows AVIF property handler can help.

- **Qt desktop app** — Open **Settings → General → Windows Compatibility**. Under **Fix AVIF Right-Click Freezes**, click **Disable AVIF Property Handler**. The change takes effect on administrator approval, without clicking **Save**. To undo it, click **Enable AVIF Property Handler** in the same place.
- **Web UI and CLI** — Open PowerShell in the folder containing `MosaicraftWebUI.exe` or `mosaicraft.exe`. Run `.\Set-AvifPropertyHandler.ps1` and enter `D` to disable or `R` to restore when prompted. Keep `MosaicraftAvifHandler.exe` beside the script.

**This change requires administrator approval and affects all AVIF files for every user on the computer.** Image files stay intact, but File Explorer and Windows Search may lose access to dimensions and other properties. The Qt app and script share a backup, so either can restore the handler. [Script options and backup details](docs/user_guide/quick-start.md#windows-avif)

## Documentation

The guides below are in Chinese.

| Task | Documentation |
| --- | --- |
| Use the Qt desktop app with screenshots, GIFs, and video walkthrough | [Desktop app guide](docs/user_guide/desktop.md) |
| Use the interface, preview mosaics, and copy commands for different shells | [Web UI guide](docs/user_guide/web-ui.md) |
| Manage libraries, adjust dimensions, and choose output formats | [CLI guide](docs/user_guide/cli.md) |
| Choose a GPU, backend, and precision mode | [GPU backends](docs/user_guide/gpu-backends.md) |
| Move libraries, browse projects offline, or reimport projects | [Portable libraries](docs/user_guide/portable-libraries.md) · [Portable projects](docs/user_guide/portable-projects.md) |
| Integrate with the service, build, test, and package | [HTTP API](docs/user_guide/reference/api.md) · [Developer documentation](docs/README.md#section-development) |
| Find past release validation, performance samples, and research | [Archive](docs/archive/README.md) · [Raw performance data](docs/archive/test_results/performance/README.md) |

## Star history

<p align="center">
  <a href="https://github.com/CialloKing/Mosaicraft/blob/star-history/stars.csv">
    <img src="https://raw.githubusercontent.com/CialloKing/Mosaicraft/refs/heads/star-history/star-history.svg" alt="Mosaicraft star count over time" width="960">
  </a>
</p>

GitHub Actions records the star count daily at 03:17 Beijing time. The initial history was reconstructed from the timestamps of stars still active at the time of collection. Later entries come from daily counts. [View the raw CSV](https://github.com/CialloKing/Mosaicraft/blob/star-history/stars.csv)

## License

The source code is licensed under the GNU General Public License, version 3 only (GPL-3.0-only). [Full license text](LICENSE)

All rights are reserved for the Mosaicraft icon and brand marks. Separate use requires written permission. [Brand asset notice](BRAND-NOTICE.txt)
