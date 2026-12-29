#include "doctest.h"
#include "core/output/OutputPublication.h"
#include "core/project/ProjectService.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "json.hpp"
#include "tests/support/RegressionFixtures.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>
#include <vector>
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("portable HTML stays renderable after relocation and rejects corrupt manifests")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    auto build = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(build).ok);
    auto mosaic = makeMosaicRequest(workspace);
    const auto original = workspace.outputDir() / "artwork";
    mosaic.outputPath = utf8(original);
    mosaic.config.outputMode = OutputMode::Html;
    mosaic.config.formatExplicit = false;
    RuntimeContext create(false);
    const auto created = MosaicService().run(mosaic, create);
    INFO(created.runtime.diagnostic.message);
    REQUIRE(created.ok);
    const auto relocated = workspace.root / u8path(u8"移动 后的作品");
    // 刚写完的目录可能被临时占用，沿用正式发布路径的重命名重试。
    std::error_code moveError;
    renameOutput(original, relocated, moveError);
    REQUIRE_MESSAGE(!moveError, moveError.message());
    renameOutput(workspace.libraryDir(), workspace.root / "offline", moveError);
    REQUIRE_MESSAGE(!moveError, moveError.message());
    ProjectService project;
    ProjectRequest request;
    request.projectPath = utf8(relocated);
    request.outputPath = utf8(workspace.root / "portable.zip");
    request.deep = true;
    auto run = [&](auto method)
    {
        RuntimeContext runtime(false);
        return (project.*method)(request, runtime).ok;
    };
    REQUIRE(run(&ProjectService::check));
    SUBCASE("store entries by default")
    {
        CHECK(request.zipCompressionLevel == 0);
    }
    SUBCASE("deflate manifest and resources")
    {
        request.zipCompressionLevel = 9;
    }
    RuntimeContext packRuntime(false);
    REQUIRE(project.pack(request, packRuntime).ok);
    const auto archive = readBytesUnicode(request.outputPath);
    RuntimeContext repeatPackRuntime(false);
    CHECK_FALSE(project.pack(request, repeatPackRuntime).ok);
    CHECK(readBytesUnicode(request.outputPath) == archive);
    const auto manifestPath = utf8(relocated / "project.json");
    const auto bytes = readBytesUnicode(manifestPath);
    const auto manifest = nlohmann::json::parse(bytes);
    const auto sourcePath = utf8(relocated / u8path(manifest.at("assets").at(0).at("path").get<std::string>()));
    const auto source = readBytesUnicode(sourcePath);
    REQUIRE_FALSE(source.empty());
    auto changed = source;
    changed.front() ^= 1;
    bool mutated = false;
    // 在预检结束后修改同等长度的资源，打包仍需核对归档里的摘要。
    RuntimeContext interrupted(false, [&](const std::string &stage)
    {
        if (stage == "packing_project")
        {
            mutated = writeBytesUnicode(sourcePath, changed);
        }
    });
    request.overwrite = true;
    const auto rejected = project.pack(request, interrupted);
    request.overwrite = false;
    REQUIRE(mutated);
    REQUIRE(writeBytesUnicode(sourcePath, source));
    CHECK_FALSE(rejected.ok);
    CHECK(rejected.runtime.diagnostic.code == "project_pack_failed");
    CHECK(readBytesUnicode(request.outputPath) == archive);
    mz_zip_archive zip{};
    REQUIRE(mz_zip_reader_init_mem(&zip, archive.data(), archive.size(), 0));
    const std::unique_ptr<mz_zip_archive, decltype(&mz_zip_reader_end)> reader(&zip, mz_zip_reader_end);
    const auto extracted = workspace.root / "unpacked";
    const std::string top = utf8(relocated.filename()) + "/";
    for (mz_uint index = 0; index < mz_zip_reader_get_num_files(&zip); ++index)
    {
        mz_zip_archive_file_stat file{};
        REQUIRE(mz_zip_reader_file_stat(&zip, index, &file));
        CHECK(file.m_method == (request.zipCompressionLevel == 0 ? 0 : MZ_DEFLATED));
        const std::string name = file.m_filename;
        REQUIRE(name.rfind(top, 0) == 0);
        REQUIRE(name.find("..") == std::string::npos);
        REQUIRE_FALSE(file.m_is_directory);
        std::vector<uint8_t> contents(static_cast<size_t>(file.m_uncomp_size));
        REQUIRE(mz_zip_reader_extract_to_mem(&zip, index, contents.data(), contents.size(), 0));
        CHECK(contents == readBytesUnicode(utf8(relocated / u8path(name.substr(top.size())))));
        const auto path = extracted / u8path(name);
        fs::create_directories(path.parent_path());
        REQUIRE(writeBytesUnicode(utf8(path), contents));
    }
    request.outputPath = utf8(workspace.mosaicPath());
    REQUIRE(run(&ProjectService::render));
    auto rendered = readBytesUnicode(request.outputPath);
    REQUIRE_FALSE(rendered.empty());
    request.overwrite = true;
    std::atomic_bool canceled{false};
    RuntimeContext canceledOutput(false, [&](const std::string &stage)
    {
        if (stage == "writing_output")
        {
            canceled = true;
        }
    }, {}, &canceled);
    const auto canceledRender = project.render(request, canceledOutput);
    CHECK_FALSE(canceledRender.ok);
    CHECK(canceledRender.runtime.diagnostic.code == "task_canceled");
    CHECK(readBytesUnicode(request.outputPath) == rendered);

    REQUIRE(writeBytesUnicode(sourcePath, changed));
    RuntimeContext corruptOutput(false);
    const auto corruptRender = project.render(request, corruptOutput);
    REQUIRE(writeBytesUnicode(sourcePath, source));
    CHECK_FALSE(corruptRender.ok);
    CHECK(corruptRender.message.find("checksum mismatch:") != std::string::npos);
    CHECK(readBytesUnicode(request.outputPath) == rendered);
    request.overwrite = false;
    request.projectPath = utf8(extracted / relocated.filename());
    request.outputPath = utf8(workspace.root / "unpacked.png");
    REQUIRE(run(&ProjectService::check));
    REQUIRE(run(&ProjectService::render));
    CHECK(readBytesUnicode(request.outputPath) == rendered);
    request.projectPath = utf8(relocated);
    request.outputPath = utf8(workspace.mosaicPath());
    for (int mutation = 0; mutation < 5; ++mutation)
    {
        auto changed = manifest;
        switch (mutation)
        {
        case 0: changed["type"] = "unrelated-project"; break;
        case 1: changed["resources"][0]["path"] = "../outside.png"; break;
        case 2: changed["resources"][0]["sha256"] = std::string(64, '0'); break;
        case 3: changed["grid"]["columns"] = 2.5; break;
        case 4:
        {
            // 摘要不变时，深度校验仍须核对解码所得的尺寸。
            auto &asset = changed["assets"][0];
            asset["width"] = asset.at("width").get<int>() + 1;
            for (auto &resource : changed["resources"])
            {
                if (resource.at("path") == asset.at("path"))
                {
                    resource["width"] = asset.at("width");
                }
            }
            break;
        }
        }
        const auto text = changed.dump();
        REQUIRE(writeBytesUnicode(manifestPath, {text.begin(), text.end()}));
        RuntimeContext check(false);
        const auto checked = project.check(request, check);
        CHECK_FALSE(checked.ok);
        if (mutation == 4)
        {
            CHECK(checked.message.find("project resource decode or dimension mismatch: ") == 0);
        }
    }
    REQUIRE(writeBytesUnicode(manifestPath, bytes));
    request.config.outputMode = OutputMode::Html;
    request.overwrite = true;
    CHECK_FALSE(run(&ProjectService::render));
    CHECK(readBytesUnicode(request.outputPath) == rendered);
}
