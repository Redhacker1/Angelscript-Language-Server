#pragma once

#include "analysis.h"
#include "jsonxx.h"

#include <charconv>
#include <limits>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace analysis_json
{
inline void AppendArraySeparator(std::string& output, bool& first)
{
    if (!first)
        output += ',';
    first = false;
}

inline void AppendArraySeparator(std::ostream& output, bool& first)
{
    if (!first)
        output << ',';
    first = false;
}

template <typename Append>
inline void AppendEscapedStringParts(const std::string_view value, Append&& append)
{
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char character : value)
    {
        switch (character)
        {
            case '"': append("\\\""); break;
            case '\\': append("\\\\"); break;
            case '\b': append("\\b"); break;
            case '\f': append("\\f"); break;
            case '\n': append("\\n"); break;
            case '\r': append("\\r"); break;
            case '\t': append("\\t"); break;
            default:
                if (character < 0x20)
                {
                    const char escaped[] = {
                        '\\', 'u', '0', '0', hex[(character >> 4) & 0x0f], hex[character & 0x0f]
                    };
                    append(std::string_view(escaped, sizeof(escaped)));
                }
                else
                {
                    const char raw = static_cast<char>(character);
                    append(std::string_view(&raw, 1));
                }
        }
    }
}

inline void AppendEscapedString(std::string& output, const std::string_view value)
{
    AppendEscapedStringParts(value, [&output](const std::string_view part) { output.append(part); });
}

inline void AppendEscapedString(std::ostream& output, const std::string_view value)
{
    AppendEscapedStringParts(value, [&output](const std::string_view part) {
        output.write(part.data(), static_cast<std::streamsize>(part.size()));
    });
}

inline void AppendStringArrayItem(std::ostream& output, const std::string_view value)
{
    output.put('"');
    AppendEscapedString(output, value);
    output.put('"');
}

inline std::string EscapeString(const std::string& value)
{
    std::string result;
    result.reserve(value.size());
    AppendEscapedString(result, value);
    return result;
}

inline std::string Quote(const std::string& value)
{
    std::string result;
    result.reserve(value.size() + 2);
    result += '"';
    AppendEscapedString(result, value);
    result += '"';
    return result;
}

class JsonObjectBuilder
{
public:
    JsonObjectBuilder& String(const std::string_view name, const std::string_view value)
    {
        AppendSeparator();
        AppendQuoted(name);
        value_ += ':';
        AppendQuoted(value);
        return *this;
    }

    JsonObjectBuilder& Boolean(const std::string_view name, const bool value)
    {
        AppendSeparator();
        AppendQuoted(name);
        value_ += value ? ":true" : ":false";
        return *this;
    }

    template <typename Integer>
        requires (std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>)
    JsonObjectBuilder& Number(const std::string_view name, const Integer value)
    {
        AppendSeparator();
        AppendQuoted(name);
        value_ += ':';
        char buffer[std::numeric_limits<Integer>::digits10 + 3];
        const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), value);
        if (error == std::errc{})
            value_.append(buffer, static_cast<std::size_t>(end - buffer));
        else
            value_ += std::to_string(value);
        return *this;
    }

    JsonObjectBuilder& Raw(const std::string_view name, const std::string_view json)
    {
        AppendSeparator();
        AppendQuoted(name);
        value_ += ':';
        value_.append(json);
        return *this;
    }

    std::string Finish()
    {
        value_ += '}';
        return std::move(value_);
    }

private:
    void AppendSeparator()
    {
        if (value_.size() > 1)
            value_ += ',';
    }

    void AppendQuoted(const std::string_view value)
    {
        value_ += '"';
        AppendEscapedString(value_, value);
        value_ += '"';
    }

    std::string value_ = "{";
};

class JsonArrayBuilder
{
public:
    JsonArrayBuilder& String(const std::string_view value)
    {
        AppendSeparator();
        AppendQuoted(value);
        return *this;
    }

    template <typename Integer>
        requires (std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>)
    JsonArrayBuilder& Number(const Integer value)
    {
        AppendSeparator();
        char buffer[std::numeric_limits<Integer>::digits10 + 3];
        const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), value);
        if (error == std::errc{})
            value_.append(buffer, static_cast<std::size_t>(end - buffer));
        else
            value_ += std::to_string(value);
        return *this;
    }

    JsonArrayBuilder& Boolean(const bool value)
    {
        AppendSeparator();
        value_ += value ? "true" : "false";
        return *this;
    }

    JsonArrayBuilder& Raw(const std::string_view json)
    {
        AppendSeparator();
        value_.append(json);
        return *this;
    }

    std::string Finish()
    {
        value_ += ']';
        return std::move(value_);
    }

private:
    void AppendSeparator()
    {
        if (!first_)
            value_ += ',';
        first_ = false;
    }

    void AppendQuoted(const std::string_view value)
    {
        value_ += '"';
        AppendEscapedString(value_, value);
        value_ += '"';
    }

    std::string value_ = "[";
    bool first_ = true;
};

template <typename Position>
inline std::string PositionJson(const Position& position)
{
    return JsonObjectBuilder()
        .Number("line", position.line)
        .Number("character", position.character)
        .Finish();
}

template <typename Position>
inline std::string RangeJson(const Position& start, const Position& end)
{
    return JsonObjectBuilder()
        .Raw("start", PositionJson(start))
        .Raw("end", PositionJson(end))
        .Finish();
}

template <typename Position>
inline std::string LocationJson(const std::string_view uri, const Position& start, const Position& end)
{
    return JsonObjectBuilder()
        .String("uri", uri)
        .Raw("range", RangeJson(start, end))
        .Finish();
}

inline std::string LogMessageJson(const int type, const std::string_view message)
{
    return JsonObjectBuilder()
        .Number("type", type)
        .String("message", message)
        .Finish();
}

inline std::string PublishDiagnosticsJson(const std::string_view uri, const std::string_view diagnostics,
                                          const std::optional<int> version = std::nullopt)
{
    JsonObjectBuilder result;
    result.String("uri", uri);
    if (version)
        result.Number("version", *version);
    return result.Raw("diagnostics", diagnostics).Finish();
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
