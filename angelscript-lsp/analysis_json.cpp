#include "analysis_json.h"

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
    analysis_json::JsonArrayBuilder diagnostics;
    for (const auto& diagnostic : result.diagnostics)
    {
        diagnostics.Raw(analysis_json::JsonObjectBuilder()
            .String("path", diagnostic.path)
            .Number("row", diagnostic.row)
            .Number("column", diagnostic.column)
            .Number("severity", diagnostic.severity)
            .String("message", diagnostic.message)
            .Finish());
    }

    analysis_json::JsonArrayBuilder symbols;
    for (const auto& symbol : result.symbols)
    {
        analysis_json::JsonArrayBuilder locals;
        for (const auto& [name, type] : symbol.locals)
            locals.Raw(analysis_json::JsonObjectBuilder().String("name", name).String("type", type).Finish());

        analysis_json::JsonArrayBuilder parameters;
        for (const auto& parameter : symbol.parameters)
        {
            parameters.Raw(analysis_json::JsonObjectBuilder()
                .String("type", parameter.type)
                .String("name", parameter.name)
                .String("defaultArgument", parameter.defaultArgument)
                .Number("flags", parameter.flags)
                .Finish());
        }

        symbols.Raw(analysis_json::JsonObjectBuilder()
            .String("name", symbol.name)
            .String("kind", symbol.kind)
            .String("detail", symbol.detail)
            .String("owner", symbol.owner)
            .String("type", symbol.type)
            .String("returnType", symbol.returnType)
            .String("path", symbol.path)
            .Number("row", symbol.row)
            .Number("column", symbol.column)
            .Boolean("nativeApi", symbol.nativeApi)
            .Boolean("accessorProperty", symbol.accessorProperty)
            .Boolean("propertyGetter", symbol.propertyGetter)
            .Boolean("objectMember", symbol.objectMember)
            .String("baseType", symbol.baseType)
            .Raw("locals", locals.Finish())
            .Raw("parameters", parameters.Finish())
            .Finish());
    }

    analysis_json::JsonArrayBuilder conversions;
    for (const auto& conversion : result.conversions)
    {
        conversions.Raw(analysis_json::JsonObjectBuilder()
            .String("path", conversion.path)
            .Number("offset", conversion.offset)
            .String("sourceType", conversion.sourceType)
            .String("targetType", conversion.targetType)
            .Finish());
    }

    analysis_json::JsonArrayBuilder nativeApiFiles;
    for (const auto& path : result.nativeApiFiles)
        nativeApiFiles.String(path);

    analysis_json::JsonArrayBuilder modules;
    for (const auto& module : result.modules)
    {
        analysis_json::JsonArrayBuilder sources;
        for (const auto& source : module.sources)
            sources.String(source);

        analysis_json::JsonArrayBuilder moduleDiagnostics;
        for (const auto& diagnostic : module.diagnostics)
            moduleDiagnostics.String(diagnostic);

        modules.Raw(analysis_json::JsonObjectBuilder()
            .String("name", module.name)
            .Boolean("success", module.success)
            .Number("diagnosticCount", module.diagnosticCount)
            .Raw("sources", sources.Finish())
            .Raw("diagnostics", moduleDiagnostics.Finish())
            .Finish());
    }

    return analysis_json::JsonObjectBuilder()
        .Raw("diagnostics", diagnostics.Finish())
        .Raw("symbols", symbols.Finish())
        .Raw("conversions", conversions.Finish())
        .Raw("nativeApiFiles", nativeApiFiles.Finish())
        .Raw("modules", modules.Finish())
        .String("status", result.status)
        .String("error", result.error)
        .Boolean("engineReady", result.engineReady)
        .Finish();
}

std::string AnalyzeAngelScriptRequest(const std::string& requestText, AnalysisEngine* scriptingEngine)
{
    AnalysisRequest request;
    if (!analysis_json::ParseRequest(requestText, request))
        return analysis_json::JsonObjectBuilder()
            .Raw("diagnostics", "[]")
            .String("error", "Invalid analysis request JSON.")
            .Finish();
    return SerializeAnalysisResult(AnalyzeAngelScriptRequest(request, scriptingEngine));
}
