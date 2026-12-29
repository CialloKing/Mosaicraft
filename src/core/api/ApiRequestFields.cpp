#include "ApiRequestFields.h"
#include "core/runtime/NumericParsing.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>

namespace mosaicraft::api_fields
{
bool validateFields(const json &body, ApiOperation operation, RequestError &error)
{
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation != operation)
        {
            continue;
        }
        for (auto value = body.begin(); value != body.end(); ++value)
        {
            if (std::find(endpoint.requestFields.begin(), endpoint.requestFields.end(), value.key()) == endpoint.requestFields.end() || value->is_null())
            {
                error.field = value.key();
                error = "unknown or null field: " + value.key();
                return false;
            }
        }
        if (operation == ApiOperation::Mosaic || operation == ApiOperation::SubmitBuildJob)
        {
            for (const auto &field : endpoint.requiredFields)
            {
                if (!body.contains(field))
                {
                    error.field = field;
                    error = "required field: " + field;
                    return false;
                }
            }
        }
        return true;
    }
    error = "unsupported operation";
    return false;
}

bool requireIntAtLeast(const std::string &field, int value, int minimum, RequestError &error)
{
    if (value >= minimum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be at least " + std::to_string(minimum);
    return false;
}

bool requireIntBetween(const std::string &field, int value, int minimum, int maximum, RequestError &error)
{
    if (value >= minimum && value <= maximum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be between " + std::to_string(minimum) + " and " + std::to_string(maximum);
    return false;
}

bool requireDoubleAtLeast(const std::string &field, double value, double minimum, RequestError &error)
{
    if (value >= minimum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be at least " + std::to_string(minimum);
    return false;
}

bool requireDoubleBetween(const std::string &field, double value, double minimum, double maximum, RequestError &error)
{
    if (value >= minimum && value <= maximum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be between " + std::to_string(minimum) + " and " + std::to_string(maximum);
    return false;
}

bool parseJsonObject(const std::string &body, json &values, RequestError &error)
{
    if (body.empty())
    {
        values = json::object();
        return true;
    }
    try
    {
        std::vector<std::set<std::string>> keys;
        auto uniqueKeys = [&](int, json::parse_event_t event, json &value)
        {
            if (event == json::parse_event_t::object_start)
            {
                keys.emplace_back();
            }
            else if (event == json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            {
                throw std::runtime_error("duplicate JSON key: " + value.get<std::string>());
            }
            else if (event == json::parse_event_t::object_end)
            {
                keys.pop_back();
            }
            return true;
        };
        values = json::parse(body, uniqueKeys);
    }
    catch (const json::parse_error &e)
    {
        error = std::string("invalid JSON body: ") + e.what();
        return false;
    }
    catch (const std::runtime_error &e)
    {
        error = e.what();
        return false;
    }
    if (!values.is_object())
    {
        error = "JSON body must be an object";
        return false;
    }
    return true;
}

bool getStringField(const json &body, const std::vector<std::string> &keys, std::string &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_string())
        {
            error.field = keys.front();
            error = key + " must be a string";
            return false;
        }
        out = it->get<std::string>();
        return true;
    }
    return false;
}

bool getIntField(const json &body, const std::vector<std::string> &keys, int &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_number_integer() && !it->is_number_unsigned())
        {
            error.field = keys.front();
            error = key + " must be a number";
            return false;
        }
        double value = it->get<double>();
        if (!std::isfinite(value) || value < static_cast<double>(std::numeric_limits<int>::min()) ||
            value > static_cast<double>(std::numeric_limits<int>::max()))
        {
            error.field = keys.front();
            error = key + " is out of range";
            return false;
        }
        if (std::floor(value) != value)
        {
            error.field = keys.front();
            error = key + " must be an integer";
            return false;
        }
        out = static_cast<int>(value);
        return true;
    }
    return false;
}

bool getDoubleField(const json &body, const std::vector<std::string> &keys, double &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_number())
        {
            error.field = keys.front();
            error = key + " must be a number";
            return false;
        }
        double value = it->get<double>();
        if (!std::isfinite(value))
        {
            error.field = keys.front();
            error = key + " is out of range";
            return false;
        }
        out = value;
        return true;
    }
    return false;
}

bool getBoolField(const json &body, const std::vector<std::string> &keys, bool &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_boolean())
        {
            error.field = keys.front();
            error = key + " must be a boolean";
            return false;
        }
        out = it->get<bool>();
        return true;
    }
    return false;
}

std::vector<std::string> keysFor(const std::string &field)
{
    return {field};
}
} // namespace mosaicraft::api_fields
