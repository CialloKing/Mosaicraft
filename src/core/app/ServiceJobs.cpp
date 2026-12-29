#include "JobManager.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiMetadata.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

namespace mosaicraft
{
std::string JobManager::submitMosaic(MosaicRequest request, std::shared_ptr<const MosaicSelection> selection)
{
    auto record = std::make_shared<JobRecord>();
    record->request = std::move(request);
    record->selection = std::move(selection);
    record->snapshot.id = nextId();
    record->snapshot.type = "mosaic";
    record->snapshot.requestJson = mosaicRequestToJson(record->request).dump();
    record->runtime->stage("queued");
    record->snapshot.state = JobState::Queued;
    record->snapshot.inputPath = record->request.inputPath;
    record->snapshot.outputPath = record->request.outputPath;
    record->snapshot.createdAt = std::chrono::system_clock::now();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.emplace(record->snapshot.id, record);
        m_queue.push_back(record->snapshot.id);
        interruptPreview();
    }
    m_cv.notify_one();

    return record->snapshot.id;
}

std::string JobManager::submitResultJob(std::string type, std::string path, ResultTask task)
{
    auto record = std::make_shared<JobRecord>();
    record->resultTask = std::move(task);
    record->snapshot.id = nextId();
    record->snapshot.type = std::move(type);
    record->snapshot.inputPath = std::move(path);
    record->snapshot.createdAt = std::chrono::system_clock::now();
    record->runtime->stage("queued");
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.emplace(record->snapshot.id, record);
        m_queue.push_back(record->snapshot.id);
        interruptPreview();
    }
    m_cv.notify_one();
    return record->snapshot.id;
}

void JobManager::runResultJob(const std::shared_ptr<JobRecord> &record)
{
    auto &runtime = *record->runtime;
    auto payload = std::make_shared<nlohmann::json>();
    auto task = std::move(record->resultTask);
    ServiceResult result;
    try
    {
        runtime.stage("validating");
        result = task(runtime, *payload);
    }
    catch (const std::exception &error)
    {
        result = ServiceResult::failure(1, error.what());
    }
    finishJob(record->snapshot.id, runtimeResult(std::move(result), runtime), std::move(payload));
}

std::string JobManager::submitBuild(BuildRequest request)
{
    auto record = std::make_shared<JobRecord>();
    record->buildRequest = std::move(request);
    record->snapshot.id = nextId();
    record->snapshot.type = "build";
    record->snapshot.requestJson = buildRequestToJson(record->buildRequest).dump();
    record->runtime->stage("queued");
    record->snapshot.state = JobState::Queued;
    record->snapshot.inputPath = record->buildRequest.inputDir;
    record->snapshot.outputPath = record->buildRequest.outputDir;
    record->snapshot.createdAt = std::chrono::system_clock::now();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.emplace(record->snapshot.id, record);
        m_queue.push_back(record->snapshot.id);
        interruptPreview();
    }
    m_cv.notify_one();

    return record->snapshot.id;
}

std::string JobManager::submitProject(const std::string &type, ProjectRequest request)
{
    if (type != "render" && type != "project-check" && type != "project-pack")
    {
        throw std::invalid_argument("unsupported project task");
    }
    auto record = std::make_shared<JobRecord>();
    record->projectRequest = std::move(request);
    record->snapshot.id = nextId();
    record->snapshot.type = type;
    auto fields = projectRequestToJson(record->projectRequest);
    const auto operation = type == "render"          ? ApiOperation::SubmitRenderJob
                           : type == "project-check" ? ApiOperation::SubmitProjectCheckJob
                                                     : ApiOperation::SubmitProjectPackJob;
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation == operation)
        {
            for (auto it = fields.begin(); it != fields.end();)
            {
                if (std::find(endpoint.requestFields.begin(), endpoint.requestFields.end(), it.key()) ==
                    endpoint.requestFields.end())
                {
                    it = fields.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
    }
    record->snapshot.requestJson = fields.dump();
    record->snapshot.inputPath = record->projectRequest.projectPath;
    record->snapshot.outputPath = record->projectRequest.outputPath;
    record->snapshot.createdAt = std::chrono::system_clock::now();
    record->runtime->stage("queued");
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.emplace(record->snapshot.id, record);
        m_queue.push_back(record->snapshot.id);
        interruptPreview();
    }
    m_cv.notify_one();
    return record->snapshot.id;
}

void JobManager::runProjectJob(const std::string &id)
{
    std::shared_ptr<JobRecord> record;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_jobs.find(id);
        if (it == m_jobs.end())
        {
            return;
        }
        record = it->second;
    }
    ServiceResult result;
    try
    {
        auto &runtime = *record->runtime;
        TaskResourceMonitor monitor(runtime, record->projectRequest.resourceMonitor);
        ProjectService service;
        result = record->snapshot.type == "render"          ? service.render(record->projectRequest, runtime)
                 : record->snapshot.type == "project-check" ? service.check(record->projectRequest, runtime)
                                                            : service.pack(record->projectRequest, runtime);
    }
    catch (const std::exception &error)
    {
        result = ServiceResult::failure(1, error.what());
    }
    finishJob(id, runtimeResult(std::move(result), *record->runtime));
}

void JobManager::runMosaicJob(const std::string& id)
{
    MosaicRequest request;
    std::shared_ptr<RuntimeContext> runtime;
    std::shared_ptr<const MosaicSelection> selection;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end()) return;
        auto& record = it->second;
        if (record->snapshot.state != JobState::Running)
        {
            return;
        }
        request = record->request;
        runtime = record->runtime;
        selection = std::move(record->selection);
    }

    ServiceResult result;
    try
    {
        TaskResourceMonitor monitor(*runtime, request.resourceMonitor);
        MosaicService service(MOSAICRAFT_TRIAL_HOT_ANN ? &m_libraryIndex : nullptr);
        result = service.run(request, *runtime, selection.get());
    }
    catch (const std::exception& e)
    {
        result = ServiceResult::failure(1, e.what());
    }
    catch (...)
    {
        result = ServiceResult::failure(1, "internal error");
    }

    finishJob(id, runtimeResult(std::move(result), *runtime));
}

void JobManager::runBuildJob(const std::string& id)
{
    BuildRequest request;
    std::shared_ptr<RuntimeContext> runtime;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end()) return;
        auto& record = it->second;
        if (record->snapshot.state != JobState::Running)
        {
            return;
        }
        request = record->buildRequest;
        runtime = record->runtime;
    }

    ServiceResult result;
    try
    {
        TaskResourceMonitor monitor(*runtime, request.resourceMonitor);
        BuildService service;
        result = service.run(request, *runtime);
    }
    catch (const std::exception& e)
    {
        result = ServiceResult::failure(1, e.what());
    }
    catch (...)
    {
        result = ServiceResult::failure(1, "internal error");
    }

    finishJob(id, runtimeResult(std::move(result), *runtime));
}
} // namespace mosaicraft
