#include "SmartCrop.h"

#if MOSAICRAFT_SMART_CROP
#include "core/runtime/platform/ExecutablePath.h"
#include "SmartCropModels.h"
#include "third_party/picosha2/picosha2.h"
#include "json.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#endif

namespace mosaicraft
{
#if MOSAICRAFT_SMART_CROP
namespace
{
const nlohmann::json &smartCropManifest()
{
    static const auto manifest = nlohmann::json::parse(kSmartCropModelManifest);
    return manifest;
}

std::filesystem::path smartCropModelDirectory()
{
    const auto executable = executableDirectory();
#ifdef __APPLE__
    const auto contents = executable.parent_path();
    if (executable.filename() == "MacOS" && contents.filename() == "Contents" &&
        contents.parent_path().extension() == ".app")
    {
        // 模型属于签名包的资源。开发构建仍可使用可执行文件旁的模型。
        const auto bundled = contents / "Resources" / "models";
        if (std::filesystem::is_directory(bundled))
        {
            return bundled;
        }
    }
#endif
    return executable / "models";
}

std::vector<unsigned char> readModel(const nlohmann::json &manifest, const char *id)
{
    for (const auto &model : manifest.at("models"))
    {
        if (model.at("id") != id)
        {
            continue;
        }
        const auto name = model.at("file").get<std::string>();
        const auto size = model.at("size").get<size_t>();
        std::ifstream input(smartCropModelDirectory() / name, std::ios::binary | std::ios::ate);
        if (!input || input.tellg() != static_cast<std::streamoff>(size))
        {
            throw SmartCropError("smart_crop_model", "missing or wrong-sized smart crop model: " + name);
        }
        std::vector<unsigned char> bytes(size);
        input.seekg(0);
        // Validate the very bytes used to initialize DNN, not a second read of the model.
        if (!input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size)) ||
            picosha2::hash256_hex_string(bytes) != model.at("sha256").get<std::string>())
        {
            throw SmartCropError("smart_crop_model", "SHA-256 verification failed for smart crop model: " + name);
        }
        return bytes;
    }
    throw SmartCropError("smart_crop_model", std::string("model missing from the built-in manifest: ") + id);
}
} // namespace
#endif

bool smartCropAvailable() noexcept
{
    return MOSAICRAFT_SMART_CROP;
}

bool smartCropModelsInstalled() noexcept
{
#if MOSAICRAFT_SMART_CROP
    try
    {
        const auto directory = smartCropModelDirectory();
        for (const auto &model : smartCropManifest().at("models"))
        {
            std::error_code error;
            const auto bytes = std::filesystem::file_size(directory / model.at("file").get<std::string>(), error);
            if (error || bytes != model.at("size").get<std::uintmax_t>()) return false;
        }
        // Inference verifies the SHA-256 of each model it loads.
        return true;
    }
    catch (...)
    {
        return false;
    }
#else
    return false;
#endif
}

#if MOSAICRAFT_SMART_CROP
SmartCropModelPair loadSmartCropModelPair(CropMode mode)
{
    const auto &manifest = smartCropManifest();
    return SmartCropModelPair{mode, readModel(manifest, "saliency"),
                              readModel(manifest, mode == CropMode::SmartReal ? "real" : "anime")};
}
#else
SmartCropModelPair loadSmartCropModelPair(CropMode)
{
    throw SmartCropError("smart_crop_unavailable", "this build does not support smart crop");
}
#endif
} // namespace mosaicraft
