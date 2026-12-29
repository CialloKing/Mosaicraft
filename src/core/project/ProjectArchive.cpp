#include "ProjectService.h"
#include "ProjectManifest.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/output/OutputPublication.h"
#include "core/runtime/HostMemory.h"
#include "third_party/miniz/miniz.h"
#include "third_party/picosha2/picosha2.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

namespace mosaicraft
{
using namespace project_detail;

namespace
{
void archiveManifest(mz_zip_archive &zip, const Project &project, const std::string &archiveName, mz_uint level)
{
    const auto path = resourcePath(project.root, "project.json");
    const auto size = fs::file_size(path);
    if (size > manifestLimit)
    {
        throw std::invalid_argument("project manifest exceeds 128 MiB");
    }
    // 校验和写入同一份清单字节，避免打包期间重读到另一份清单。
    std::string bytes(static_cast<size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        input.peek() != std::char_traits<char>::eof() || input.bad() || json::parse(bytes) != project.manifest)
    {
        throw std::runtime_error("project manifest changed during packing");
    }
    const auto read = [](void *opaque, mz_uint64 offset, void *buffer, size_t count) -> size_t
    {
        const auto &source = *static_cast<const std::string *>(opaque);
        if (offset >= source.size())
        {
            return 0;
        }
        return source.copy(static_cast<char *>(buffer), count, static_cast<size_t>(offset));
    };
    if (!mz_zip_writer_add_read_buf_callback(&zip, archiveName.c_str(), read, &bytes, size, nullptr, nullptr, 0,
                                             level, nullptr, 0, nullptr, 0))
    {
        throw std::runtime_error("cannot archive project resource: project.json");
    }
}

void archiveResource(mz_zip_archive &zip, const Project &project, const json &resource, const std::string &prefix,
                     mz_uint level)
{
    const auto &name = resource.at("path").get_ref<const std::string &>();
    const auto path = resourcePath(project.root, name);
    if (!fs::is_regular_file(path))
    {
        throw std::runtime_error("cannot archive project resource: " + name);
    }
    struct Input
    {
        std::ifstream stream;
        picosha2::hash256_one_by_one hash;
        uint64_t bytesRead = 0;
        bool failed = false;
    };
    Input input;
    input.stream.open(path, std::ios::binary);
    if (!input.stream)
    {
        throw std::runtime_error("cannot archive project resource: " + name);
    }
    const auto size = resource.at("bytes").get<uint64_t>();
    if (size == 0)
    {
        // miniz 不会调用空条目的读取回调，仍需确认文件确实为空。
        input.stream.peek();
    }
    const auto read = [](void *opaque, mz_uint64 offset, void *buffer, size_t count) -> size_t
    {
        auto &source = *static_cast<Input *>(opaque);
        if (offset != source.bytesRead)
        {
            source.failed = true;
            return 0;
        }
        try
        {
            auto *bytes = static_cast<char *>(buffer);
            source.stream.read(bytes, static_cast<std::streamsize>(count));
            const auto length = static_cast<size_t>(source.stream.gcount());
            source.hash.process(bytes, bytes + length);
            source.bytesRead += length;
            return length;
        }
        catch (...)
        {
            // 让 miniz 先释放它的缓冲区，再由调用方放弃临时归档。
            source.failed = true;
            return 0;
        }
    };
    if (!mz_zip_writer_add_read_buf_callback(&zip, (prefix + name).c_str(), read, &input, size, nullptr, nullptr, 0,
                                             level, nullptr, 0, nullptr, 0))
    {
        throw std::runtime_error("cannot archive project resource: " + name);
    }
    // 以 ZIP 实际接收的字节为准，重读源文件可能漏掉打包过程中发生的修改。
    input.hash.finish();
    if (input.failed || !input.stream.eof() || input.stream.bad() || input.bytesRead != size ||
        picosha2::get_hash_hex_string(input.hash) != resource.at("sha256").get_ref<const std::string &>())
    {
        throw std::runtime_error("project resource missing, truncated or checksum mismatch: " + name);
    }
}
} // namespace

ServiceResult ProjectService::pack(const ProjectRequest &request, RuntimeContext &runtime,
                                   const std::function<void()> &beforeFinalize) const
{
    try
    {
        // miniz 用同一参数传递等级和标志位，只允许标准的 STORE / DEFLATE 等级。
        if (request.zipCompressionLevel < MZ_NO_COMPRESSION || request.zipCompressionLevel > MZ_BEST_COMPRESSION)
        {
            throw std::invalid_argument("ZIP compression level must be between 0 and 9");
        }
        const auto level = static_cast<mz_uint>(request.zipCompressionLevel);
        const auto project = loadProject(request.projectPath, &runtime);
        try
        {
            verifyProject(project, request, runtime);
        }
        catch (const std::exception &error)
        {
            return runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_integrity_failed"), runtime);
        }
        protectOutput(request.outputPath, {pathToUtf8(project.root)});
        OutputPublication publication(request.outputPath, false, request.overwrite, {pathToUtf8(project.root)});
        struct Output
        {
            std::ofstream stream;
            mz_uint64 position = 0;
        };
        Output output;
        output.stream.open(u8path(publication.workPath()), std::ios::binary);
        mz_zip_archive zip{};
        zip.m_pIO_opaque = &output;
        zip.m_pWrite = [](void *opaque, mz_uint64 offset, const void *buffer, size_t size) -> size_t
        {
            auto &destination = *static_cast<Output *>(opaque);
            // 连续写入 ZIP 头、文件名和内容时，跳过会刷新缓冲区的 seekp。
            if (offset != destination.position)
            {
                destination.stream.seekp(static_cast<std::streamoff>(offset));
            }
            destination.stream.write(static_cast<const char *>(buffer), static_cast<std::streamsize>(size));
            if (!destination.stream)
            {
                return 0;
            }
            destination.position = offset + size;
            return size;
        };
        if (!mz_zip_writer_init_v2(&zip, 0, MZ_ZIP_FLAG_WRITE_ZIP64))
        {
            throw std::runtime_error("cannot initialize ZIP64 writer");
        }
        struct ZipGuard
        {
            mz_zip_archive &zip;
            ~ZipGuard()
            {
                mz_zip_writer_end(&zip);
            }
        } guard{zip};
        const auto prefix = pathToUtf8(project.root.filename()) + "/";
        const auto &resources = project.manifest.at("resources");
        const auto total = resources.size() + 1;
        runtime.stage("packing_project");
        runtime.checkCanceled();
        archiveManifest(zip, project, prefix + "project.json", level);
        size_t completed = 1;
        runtime.advance("resources", completed, total, "files");
        for (const auto &resource : resources)
        {
            runtime.checkCanceled();
            archiveResource(zip, project, resource, prefix, level);
            ++completed;
            runtime.advance("resources", completed, total, "files", completed == total);
        }
        if (!mz_zip_writer_finalize_archive(&zip))
        {
            throw std::runtime_error("cannot finalize ZIP64 archive");
        }
        output.stream.close();
        if (!output.stream)
        {
            throw std::runtime_error("ZIP64 write failed");
        }
        runtime.artifact("archive", "project-archive", publication.workPath(), "application/zip");
        publication.commit(runtime, beforeFinalize);
        return runtimeResult(ServiceResult::success("project packed"), runtime);
    }
    catch (const std::exception &error)
    {
        runtime.discardArtifacts();
        return runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_pack_failed"), runtime);
    }
}
} // namespace mosaicraft
