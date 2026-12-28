#pragma once

#include "core/ApiRequestParser.h"
#include "core/ApiMetadata.h"
#include "json.hpp"

#include <string>
#include <vector>

namespace mosaicraft::api_fields
{
using json = nlohmann::json;

bool validateFields(const json &body, ApiOperation operation, RequestError &error);
bool requireIntAtLeast(const std::string &field, int value, int minimum, RequestError &error);
bool requireIntBetween(const std::string &field, int value, int minimum, int maximum, RequestError &error);
bool requireDoubleAtLeast(const std::string &field, double value, double minimum, RequestError &error);
bool requireDoubleBetween(const std::string &field, double value, double minimum, double maximum, RequestError &error);
bool parseJsonObject(const std::string &body, json &values, RequestError &error);
bool getStringField(const json &body, const std::vector<std::string> &keys, std::string &out, RequestError &error);
bool getIntField(const json &body, const std::vector<std::string> &keys, int &out, RequestError &error);
bool getDoubleField(const json &body, const std::vector<std::string> &keys, double &out, RequestError &error);
bool getBoolField(const json &body, const std::vector<std::string> &keys, bool &out, RequestError &error);
std::vector<std::string> keysFor(const std::string &field);
} // namespace mosaicraft::api_fields
