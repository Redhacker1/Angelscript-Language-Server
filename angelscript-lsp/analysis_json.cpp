#include "analysis_json.h"

#include <sstream>
#include <utility>

namespace analysis_json
{
bool ParseRequest(const std::string& text, AnalysisRequest& request)
{
    jsonxx::Object jsonRequest;
    if (!jsonRequest.parse(text))
        return false;

    AnalysisRequest parsed;
    parsed.root = jsonRequest.get<std::string>("root", "");
    parsed.projectFile = jsonRequest.get<std::string>("projectFile", "");
    parsed.apiDirectoriesProvided = jsonRequest.has<jsonxx::Array>("apiDirectories");
    parsed.apiDirectories = ReadStringArray(jsonRequest, "apiDirectories");
    parsed.defaultApiDirectories = ReadStringArray(jsonRequest, "defaultApiDirectories");
    if (jsonRequest.has<jsonxx::Array>("modules"))
    {
        const auto& modules = jsonRequest.get<jsonxx::Array>("modules");
        for (unsigned int index = 0; index < modules.size(); ++index)
            if (modules.has<jsonxx::Object>(index))
                parsed.modules.push_back(ReadModule(modules.get<jsonxx::Object>(index), false));
    }
    if (jsonRequest.has<jsonxx::Array>("openDocuments"))
    {
        const auto& documents = jsonRequest.get<jsonxx::Array>("openDocuments");
        for (unsigned int index = 0; index < documents.size(); ++index)
        {
            if (!documents.has<jsonxx::Object>(index))
                continue;
            const auto document = documents.get<jsonxx::Object>(index);
            parsed.openDocuments.push_back({document.get<std::string>("path", ""),
                                            document.get<std::string>("text", "")});
        }
    }
    request = std::move(parsed);
    return true;
}
}

std::string SerializeAnalysisResult(const AnalysisResult& result)
{
    std::ostringstream json;
    json << "{\"diagnostics\":[";
    for (std::size_t index = 0; index < result.diagnostics.size(); ++index)
    {
        if (index) json << ',';
        const auto& diagnostic = result.diagnostics[index];
        json << "{\"path\":\"" << analysis_json::EscapeString(diagnostic.path) << "\",\"row\":" << diagnostic.row
             << ",\"column\":" << diagnostic.column << ",\"severity\":" << diagnostic.severity
             << ",\"message\":\"" << analysis_json::EscapeString(diagnostic.message) << "\"}";
    }
    json << "],\"symbols\":[";
    for (std::size_t index = 0; index < result.symbols.size(); ++index)
    {
        if (index) json << ',';
        const auto& symbol = result.symbols[index];
        json << "{\"name\":\"" << analysis_json::EscapeString(symbol.name) << "\",\"kind\":\""
             << analysis_json::EscapeString(symbol.kind) << "\",\"detail\":\""
             << analysis_json::EscapeString(symbol.detail) << "\",\"owner\":\""
             << analysis_json::EscapeString(symbol.owner) << "\",\"type\":\""
             << analysis_json::EscapeString(symbol.type) << "\",\"returnType\":\""
             << analysis_json::EscapeString(symbol.returnType) << "\",\"path\":\""
             << analysis_json::EscapeString(symbol.path) << "\",\"row\":" << symbol.row
             << ",\"column\":" << symbol.column << ",\"nativeApi\":" << (symbol.nativeApi ? "true" : "false")
             << ",\"accessorProperty\":" << (symbol.accessorProperty ? "true" : "false")
             << ",\"propertyGetter\":" << (symbol.propertyGetter ? "true" : "false")
             << ",\"objectMember\":" << (symbol.objectMember ? "true" : "false")
             << ",\"baseType\":\"" << analysis_json::EscapeString(symbol.baseType) << "\",\"locals\":[";
        for (std::size_t localIndex = 0; localIndex < symbol.locals.size(); ++localIndex)
        {
            if (localIndex) json << ',';
            json << "{\"name\":\"" << analysis_json::EscapeString(symbol.locals[localIndex].first)
                 << "\",\"type\":\"" << analysis_json::EscapeString(symbol.locals[localIndex].second) << "\"}";
        }
        json << "],\"parameters\":[";
        for (std::size_t parameterIndex = 0; parameterIndex < symbol.parameters.size(); ++parameterIndex)
        {
            if (parameterIndex) json << ',';
            const auto& parameter = symbol.parameters[parameterIndex];
            json << "{\"type\":\"" << analysis_json::EscapeString(parameter.type) << "\",\"name\":\""
                 << analysis_json::EscapeString(parameter.name) << "\",\"defaultArgument\":\""
                 << analysis_json::EscapeString(parameter.defaultArgument) << "\",\"flags\":" << parameter.flags << "}";
        }
        json << "]}";
    }
    json << "],\"conversions\":[";
    for (std::size_t index = 0; index < result.conversions.size(); ++index)
    {
        if (index) json << ',';
        const auto& conversion = result.conversions[index];
        json << "{\"path\":\"" << analysis_json::EscapeString(conversion.path) << "\",\"offset\":"
             << conversion.offset << ",\"sourceType\":\"" << analysis_json::EscapeString(conversion.sourceType)
             << "\",\"targetType\":\"" << analysis_json::EscapeString(conversion.targetType) << "\"}";
    }
    const auto appendStrings = [&](const char* name, const std::vector<std::string>& values)
    {
        json << "],\"" << name << "\":[";
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            if (index) json << ',';
            json << '\"' << analysis_json::EscapeString(values[index]) << '\"';
        }
    };
    appendStrings("nativeApiFiles", result.nativeApiFiles);
    json << "],\"modules\":[";
    for (std::size_t index = 0; index < result.modules.size(); ++index)
    {
        if (index) json << ',';
        const auto& module = result.modules[index];
        json << "{\"name\":\"" << analysis_json::EscapeString(module.name) << "\",\"success\":"
             << (module.success ? "true" : "false") << ",\"diagnosticCount\":" << module.diagnosticCount
             << ",\"sources\":[";
        for (std::size_t sourceIndex = 0; sourceIndex < module.sources.size(); ++sourceIndex)
        {
            if (sourceIndex) json << ',';
            json << '\"' << analysis_json::EscapeString(module.sources[sourceIndex]) << '\"';
        }
        json << "],\"diagnostics\":[";
        for (std::size_t diagnosticIndex = 0; diagnosticIndex < module.diagnostics.size(); ++diagnosticIndex)
        {
            if (diagnosticIndex) json << ',';
            json << '\"' << analysis_json::EscapeString(module.diagnostics[diagnosticIndex]) << '\"';
        }
        json << "]}";
    }
    json << "],\"status\":\"" << analysis_json::EscapeString(result.status) << "\",\"error\":\""
         << analysis_json::EscapeString(result.error) << "\",\"engineReady\":"
         << (result.engineReady ? "true" : "false") << '}';
    return json.str();
}

std::string AnalyzeAngelScriptRequest(const std::string& requestText, AnalysisEngine* scriptingEngine)
{
    AnalysisRequest request;
    if (!analysis_json::ParseRequest(requestText, request))
        return "{\"diagnostics\":[],\"error\":\"Invalid analysis request JSON.\"}";
    return SerializeAnalysisResult(AnalyzeAngelScriptRequest(request, scriptingEngine));
}
