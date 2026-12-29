#include "MosaicService.h"

#include "core/output/OutputPlan.h"
#include "core/output/OutputPublication.h"
#include "core/app/RequestValidation.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <chrono>
#include <filesystem>

namespace mosaicraft
{

std::mutex& pipelineMutex()
{
    // 匹配工作区属于整条管线；同步 HTTP 调用也保持一次只运行一个任务。
    static std::mutex mutex;
    return mutex;
}

std::string resolveDbPathForService(const std::string& rawPath)
{
    std::error_code ec;
    if (std::filesystem::is_directory(u8path(rawPath), ec))
    {
        return pathToUtf8(u8path(rawPath) / "mosaicraft.db");
    }
    return rawPath;
}

static ServiceResult runMosaic(const MosaicRequest &request, RuntimeContext &runtime,
                               const MosaicSelection *selection, LibraryIndexSession *session)
{
    runtime.stage("validating");
    if (request.inputPath.empty())
    {
        return runtimeFailure(runtime, 1, "inputPath is required", "invalid_argument", "inputPath");
    }
    if (request.dbPath.empty())
    {
        return runtimeFailure(runtime, 1, "dbPath is required", "invalid_argument", "dbPath");
    }
    if (request.outputPath.empty())
    {
        return runtimeFailure(runtime, 1, "outputPath is required", "invalid_argument", "outputPath");
    }

    std::error_code ec;
    if (!request.directoryOutput && std::filesystem::is_directory(u8path(request.outputPath), ec))
    {
        return runtimeFailure(runtime, 1, "outputPath is a directory, expected a file path", "invalid_argument",
                              "outputPath");
    }

    MosaicRequest validated = request;
    std::string error, field;
    if (!validateMosaicRequest(validated, error, &field))
    {
        return runtimeFailure(runtime, 1, error, "invalid_argument", field);
    }
    // 新编码器可能在写入期间报错，省略 outputMode 的 API 请求也使用成品暂存。
    const bool atomicOutput = validated.atomicOutput || detail::isSingleImageOnlyFormat(validated.config.outputFormat);
    try
    {
        std::lock_guard<std::mutex> lock(pipelineMutex());
        MosaicEngine engine(session);
        const auto dbPath = resolveDbPathForService(request.dbPath);
        protectOutput(request.outputPath, {request.inputPath, pathToUtf8(u8path(dbPath).parent_path())});
        std::unique_ptr<OutputPublication> publication;
        auto path = request.outputPath;
        if (atomicOutput)
        {
            publication = std::make_unique<OutputPublication>(
                path, request.directoryOutput, request.overwrite,
                std::vector<std::string>{request.inputPath, pathToUtf8(u8path(dbPath).parent_path())});
            path = detail::mosaicOutputBase(publication->workPath(), request.directoryOutput, validated.config.outputMode);
            validated.config.deferUsage = true;
        }
        const bool ok =
            selection ? engine.renderSelection(request.inputPath, dbPath, path, validated.config, *selection, runtime)
                      : engine.generate(request.inputPath, dbPath, path, validated.config, runtime);

        if (publication)
        {
            if (ok)
            {
                using Clock = std::chrono::steady_clock;
                const auto publishStart = Clock::now();
                publication->commit(runtime, [&]()
                {
                    const auto usageStart = Clock::now();
                    if (!request.deferUsageUntilPublication)
                    {
                        runtime.commitUsage();
                    }
                    if (validated.config.benchmark)
                    {
                        runtime.metric("usageCommitMs", std::chrono::duration<double, std::milli>(Clock::now() - usageStart).count());
                    }
                });
                if (validated.config.benchmark)
                {
                    // 发布墙钟已含统计提交；两者不能重复相加。
                    runtime.metric("publishIncludingUsageMs", std::chrono::duration<double, std::milli>(Clock::now() - publishStart).count());
                }
            }
            else
            {
                runtime.discardArtifacts();
            }
        }
        const auto diagnostic = runtime.snapshot().diagnostic;
        const int code = diagnostic.code == "out_of_memory" ? 3
            : (diagnostic.code.rfind("cuda_", 0) == 0 || diagnostic.code.rfind("gpu_", 0) == 0) ? 4
            : diagnostic.code.rfind("library_", 0) == 0 ? 2 : 1;
        return ok ? ServiceResult::success("mosaic generated")
                  : ServiceResult::failure(code, diagnostic.message.empty() ? "mosaic generation failed"
                                                                            : diagnostic.message);
    }
    catch (const InvalidLibraryFeatures &error)
    {
        runtime.discardArtifacts();
        return runtimeFailure(runtime, 2, error.what(), "library_incompatible", "dbPath", request.dbPath);
    }
    catch (const std::bad_alloc&)
    {
        runtime.discardArtifacts();
        return runtimeFailure(runtime, 3, "not enough memory to generate mosaic", "out_of_memory");
    }
    catch (const std::exception& exception)
    {
        if (atomicOutput)
        {
            runtime.discardArtifacts();
        }
        if (runtime.snapshot().diagnostic.code.empty())
        {
            const auto snapshot = runtime.snapshot();
            const bool cudaMatching = snapshot.progress.stage == "matching" &&
                (snapshot.featureBackend.find("cuda") != std::string::npos ||
                 snapshot.scoreBackend.find("cuda") != std::string::npos ||
                 snapshot.featureBackend == "vulkan" || snapshot.featureBackend == "metal");
            runtime.fail(cudaMatching ? (snapshot.featureBackend == "vulkan" || snapshot.featureBackend == "metal" ? "gpu_execution_failed" : "cuda_execution_failed")
                         : snapshot.progress.stage == "analyzing" ? "analysis_write_failed" : "internal_error",
                         exception.what());
        }
        const auto code = runtime.snapshot().diagnostic.code;
        return ServiceResult::failure((code.rfind("cuda_", 0) == 0 || code.rfind("gpu_", 0) == 0) ? 4 : 1,
                                      exception.what());
    }
}

ServiceResult MosaicService::run(const MosaicRequest &request) const
{
    RuntimeContext runtime;
    return run(request, runtime);
}

ServiceResult MosaicService::run(const MosaicRequest &request, RuntimeContext &runtime,
                                 const MosaicSelection *selection) const
{
    return runtimeResult(runMosaic(request, runtime, selection, m_session), runtime);
}

ServiceResult MosaicService::preview(const MosaicRequest &request, uint32_t seed, PreviewWorkspace &workspace,
                                     const std::atomic_bool &canceled, MosaicSelection &selection) const
{
    RuntimeContext runtime(false, {}, {}, &canceled);
    return preview(request, seed, workspace, canceled, selection, runtime);
}

ServiceResult MosaicService::preview(const MosaicRequest &request, uint32_t seed, PreviewWorkspace &workspace,
                                     const std::atomic_bool &canceled, MosaicSelection &selection,
                                     RuntimeContext &runtime) const
{
    try
    {
        std::lock_guard<std::mutex> lock(pipelineMutex());
        const bool ok = MosaicEngine(m_session).preview(request.inputPath, resolveDbPathForService(request.dbPath),
                                               request.config, seed, workspace, canceled, selection, runtime);
        const auto diagnostic = runtime.snapshot().diagnostic;
        const int code = diagnostic.code.rfind("gpu_", 0) == 0 || diagnostic.code.rfind("cuda_", 0) == 0 ? 4 : 1;
        return runtimeResult(ok ? ServiceResult::success() :
            ServiceResult::failure(code, diagnostic.message), runtime);
    }
    catch (const InvalidLibraryFeatures &error)
    {
        return runtimeResult(runtimeFailure(runtime, 2, error.what(), "library_incompatible", "dbPath", request.dbPath), runtime);
    }
    catch (const std::bad_alloc &)
    {
        return runtimeResult(runtimeFailure(runtime, 3, "not enough memory to preview mosaic", "out_of_memory"),
                             runtime);
    }
    catch (const std::exception &error)
    {
        const auto state = runtime.snapshot();
        const bool portable = state.featureBackend == "vulkan" || state.featureBackend == "metal";
        return runtimeResult(runtimeFailure(runtime, portable ? 4 : 1, error.what(),
                                           portable ? "gpu_execution_failed" : "internal_error"), runtime);
    }
}
} // namespace mosaicraft
