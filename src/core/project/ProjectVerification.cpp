#include "ProjectService.h"
#include "ProjectManifest.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "core/runtime/HostMemory.h"
#include "core/image/ImageCache.h"
#include "core/output/TileCompositor.h"
#include "third_party/picosha2/picosha2.h"

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

namespace mosaicraft
{
namespace project_detail
{
namespace
{
constexpr size_t verificationBatch = 128;
} // namespace

unsigned verificationWorkers(size_t total, int requestedThreads)
{
    return total < 32 ? 1 : cpuWorkers(std::min(total, verificationBatch), requestedThreads);
}

namespace
{
cv::Mat verifyResource(const Project &project, const json &resource, bool deep)
{
    const auto &name = resource.at("path").get_ref<const std::string &>();
    const auto path = resourcePath(project.root, name);
    const auto size = resource.at("bytes").get<uint64_t>();
    const auto &digest = resource.at("sha256").get_ref<const std::string &>();
    const auto integrityError = [&]
    {
        return std::runtime_error("project resource missing, truncated or checksum mismatch: " + name);
    };
    if (!fs::is_regular_file(path) || fs::file_size(path) != size)
    {
        throw integrityError();
    }
    const bool decode = deep && resource.value("width", 0) > 0;
    cv::Mat image;
    // 小素材共用校验与解码的压缩字节。大图先流式验摘要，以限制并行校验的内存开销。
    constexpr uint64_t bufferedImageLimit = 4ULL * 1024 * 1024;
    if (decode && size > 0 && size <= bufferedImageLimit)
    {
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        std::ifstream input(path, std::ios::binary);
        if (!input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size)) ||
            input.peek() != std::char_traits<char>::eof() || input.bad() ||
            picosha2::hash256_hex_string(bytes) != digest)
        {
            throw integrityError();
        }
        image = decodeImageBytes(bytes);
    }
    else
    {
        if (sha256File(path) != digest)
        {
            throw integrityError();
        }
        if (decode)
        {
            image = imreadUnicode(pathToUtf8(path));
        }
    }
    if (decode && (image.empty() || image.cols != resource.at("width") || image.rows != resource.at("height")))
    {
        throw std::runtime_error("project resource decode or dimension mismatch: " + name);
    }
    return image;
}
} // namespace

void verifyResources(const Project &project, const std::vector<ResourceCheck> &resources, bool deep,
                     int requestedThreads, RuntimeContext &runtime, cv::Size tileSize)
{
    const auto total = resources.size();
    const auto verify = [&](size_t i)
    {
        const auto &entry = resources[i];
        auto image = verifyResource(project, *entry.resource, deep);
        if (entry.tile)
        {
            *entry.tile = ImageCache::resizeTile(image, tileSize);
        }
        if (entry.pixels)
        {
            *entry.pixels = std::move(image);
        }
    };
    const auto report = [&](size_t completed)
    {
        runtime.advance("resources", completed, total, "files", completed == total);
    };
    report(0);
    const auto workers = verificationWorkers(total, requestedThreads);
    if (workers == 1)
    {
        for (size_t i = 0; i < total; ++i)
        {
            runtime.checkCanceled();
            verify(i);
            report(i + 1);
        }
        return;
    }

    std::array<std::exception_ptr, verificationBatch> errors;
    WorkerPool pool(workers);
    for (size_t first = 0; first < total;)
    {
        runtime.checkCanceled();
        const auto count = std::min(verificationBatch, total - first);
        std::fill_n(errors.begin(), count, nullptr);
        // 同批的资源独立校验，调用线程仍按清单顺序报告进度和第一处错误。
        pool.run(count, [&](size_t i)
        {
            if (runtime.cancellationRequested())
            {
                return;
            }
            try
            {
                verify(first + i);
            }
            catch (...)
            {
                errors[i] = std::current_exception();
            }
        });
        runtime.checkCanceled();
        for (size_t i = 0; i < count; ++i)
        {
            if (errors[i])
            {
                std::rethrow_exception(errors[i]);
            }
            report(first + i + 1);
        }
        first += count;
    }
}

void verifySnapshot(const Project &project)
{
    const auto bytes = readBytesUnicode(pathToUtf8(resourcePath(project.root, project.manifest.at("entry"))));
    const std::string html(bytes.begin(), bytes.end());
    const std::string start = "<script id=\"mosaicraft-snapshot\" type=\"application/json\">";
    const auto position = html.find(start);
    const auto end = html.find("</script>", position == std::string::npos ? 0 : position + start.size());
    if (position == std::string::npos || end == std::string::npos ||
        json::parse(html.substr(position + start.size(), end - position - start.size())) !=
            browseSnapshot(project.manifest))
    {
        throw std::runtime_error("HTML browse snapshot differs from project.json");
    }
}

void verifyProject(const Project &project, const ProjectRequest &request, RuntimeContext &runtime)
{
    runtime.stage("checking_project");
    std::vector<ResourceCheck> resources;
    resources.reserve(project.manifest["resources"].size());
    for (const auto &resource : project.manifest["resources"])
    {
        resources.push_back({&resource});
    }
    verifyResources(project, resources, request.deep, request.config.threads, runtime);
    runtime.checkCanceled();
    verifySnapshot(project);
}
} // namespace project_detail

using namespace project_detail;

std::string sha256File(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        throw std::runtime_error("cannot read resource: " + pathToUtf8(path));
    }
    picosha2::hash256_one_by_one hash;
    std::array<char, 65536> buffer;
    while (input)
    {
        input.read(buffer.data(), buffer.size());
        hash.process(buffer.begin(), buffer.begin() + input.gcount());
    }
    if (!input.eof())
    {
        throw std::runtime_error("resource read failed: " + pathToUtf8(path));
    }
    hash.finish();
    return picosha2::get_hash_hex_string(hash);
}
} // namespace mosaicraft
