#pragma once

#include "analysis.h"
#include "jsonxx.h"

#include <string>
#include <vector>

namespace analysis_json
{
inline std::string EscapeString(const std::string& value)
{
    std::string result;
    result.reserve(value.size());
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char character : value)
    {
        switch (character)
        {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (character < 0x20)
                {
                    result += "\\u00";
                    result += hex[(character >> 4) & 0x0f];
                    result += hex[character & 0x0f];
                }
                else
                    result += static_cast<char>(character);
        }
    }
    return result;
}

inline std::string Quote(const std::string& value)
{
    return '"' + EscapeString(value) + '"';
}

inline std::vector<std::string> ReadStringArray(const jsonxx::Object& object, const std::string& field)
{
    std::vector<std::string> values;
    if (!object.has<jsonxx::Array>(field))
        return values;
    const auto& array = object.get<jsonxx::Array>(field);
    for (unsigned int index = 0; index < array.size(); ++index)
        if (array.has<jsonxx::String>(index))
            values.push_back(array.get<jsonxx::String>(index));
    return values;
}

inline AnalysisModuleRequest ReadModule(const jsonxx::Object& object, const bool inferNameFromPath)
{
    AnalysisModuleRequest module;
    module.name = object.get<std::string>("name", "");
    if (object.has<jsonxx::Array>("paths"))
        module.paths = ReadStringArray(object, "paths");
    else if (object.has<jsonxx::String>("path"))
        module.paths.push_back(object.get<jsonxx::String>("path"));
    module.dependencies = ReadStringArray(object, "dependsOn");
    if (inferNameFromPath && module.name.empty() && !module.paths.empty())
        module.name = module.paths.front();
    return module;
}

inline bool ReadModule(const jsonxx::Value& value, const bool inferNameFromPath,
                       AnalysisModuleRequest& module)
{
    if (!value.is<jsonxx::Object>())
        return false;
    module = ReadModule(value.get<jsonxx::Object>(), inferNameFromPath);
    return true;
}

bool ParseRequest(const std::string& text, AnalysisRequest& request);
}
