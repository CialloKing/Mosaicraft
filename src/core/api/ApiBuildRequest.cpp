#include "ApiRequestParser.h"
#include "ApiRequestFields.h"
#include "core/runtime/NumericParsing.h"
#include "core/app/RequestValidation.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace mosaicraft
{
using namespace api_fields;

bool parseBuildRequestJson(const std::string &body, BuildRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    int intValue = 0;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::SubmitBuildJob, error))
    {
        return false;
    }

    if (getStringField(values, keysFor("inputDir"), text, error))
    {
        request.inputDir = text;
    }
    if (getStringField(values, keysFor("outputDir"), text, error))
    {
        request.outputDir = text;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }

    if (getIntField(values, keysFor("threads"), intValue, error))
    {
        if (!requireIntAtLeast("threads", intValue, 0, error))
        {
            return false;
        }
        request.threads = intValue;
    }
    if (getIntField(values, keysFor("normalizeWidth"), intValue, error))
    {
        if (!requireIntAtLeast("normalizeWidth", intValue, 1, error))
        {
            return false;
        }
        request.normalizeWidth = intValue;
    }
    if (getIntField(values, keysFor("normalizeHeight"), intValue, error))
    {
        if (!requireIntAtLeast("normalizeHeight", intValue, 1, error))
        {
            return false;
        }
        request.normalizeHeight = intValue;
    }

    if (getBoolField(values, keysFor("appendMode"), boolValue, error))
    {
        request.appendMode = boolValue;
    }
    if (getBoolField(values, keysFor("normalizeOnly"), boolValue, error))
    {
        request.normalizeOnly = boolValue;
    }
    if (values.contains("cropMode") && error.empty())
    {
        const auto &value = values.at("cropMode");
        const auto crop = value.is_string() ? parseCropMode(value.get<std::string>()) : std::nullopt;
        if (!crop)
        {
            error.field = "cropMode";
            error = "cropMode must be center, smart-real or smart-anime";
            return false;
        }
        request.cropMode = *crop;
    }
    if (values.contains("cropDevice") && error.empty())
    {
        const auto &value = values.at("cropDevice");
        const auto device = value.is_string() ? parseCropDevice(value.get<std::string>()) : std::nullopt;
        if (!device)
        {
            error.field = "cropDevice";
            error = "cropDevice must be auto, cpu, cuda, vulkan or cuda+vulkan";
            return false;
        }
        request.cropDevice = *device;
    }
    if (values.contains("cudaSessions") && error.empty())
    {
        const auto &value = values.at("cudaSessions");
        if (value == "auto")
        {
            request.cudaSessions = 0;
        }
        else if (value.is_number_integer() && value >= 1 && value <= detail::kCudaCropMaxSessions)
        {
            request.cudaSessions = value.get<int>();
        }
        else
        {
            error.field = "cudaSessions";
            error = "cudaSessions must be auto or an integer in [1, 8]";
            return false;
        }
    }
    if (getBoolField(values, keysFor("cudaRetune"), boolValue, error))
    {
        request.cudaRetune = boolValue;
    }
    if (request.normalizeOnly && error.empty())
    {
        for (const auto *key : {"jpgQuality", "webpQuality", "pngLevel"})
        {
            if (values.contains(key))
            {
                error.field = key;
                error = std::string(key) + " is only available for library build or add";
                return false;
            }
        }
    }
    if (getIntField(values, {"jpgQuality"}, intValue, error))
    {
        request.encoding.jpgQuality = intValue;
    }
    if (getIntField(values, {"webpQuality"}, intValue, error))
    {
        request.encoding.webpQuality = intValue;
    }
    if (getIntField(values, {"pngLevel"}, intValue, error))
    {
        request.encoding.pngLevel = intValue;
    }
    if (getBoolField(values, keysFor("forceMode"), boolValue, error))
    {
        request.forceMode = boolValue;
    }
    if (getBoolField(values, keysFor("recursive"), boolValue, error))
    {
        request.recursive = boolValue;
    }
    if (getBoolField(values, keysFor("resourceMonitor"), boolValue, error))
    {
        request.resourceMonitor = boolValue;
    }
    if (getBoolField(values, keysFor("benchmark"), boolValue, error))
    {
        request.benchmark = boolValue;
    }

    request.allowPrompt = false;
    if (getStringField(values, {"backend"}, text, error))
    {
        try
        {
            request.backend = parseBackend(text);
        }
        catch (const std::exception &exception)
        {
            error = exception.what();
            return false;
        }
    }
    if (getStringField(values, {"device"}, text, error))
    {
        request.device = text;
    }
    return error.empty() && validateBuildRequest(request, error.message, &error.field);
}
} // namespace mosaicraft
