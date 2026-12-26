#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class AnalysisEngine;

struct AnalysisOpenDocument
{
    std::string path;
    std::string text;
};

struct AnalysisModuleRequest
{
    std::string name;
    std::vector<std::string> paths;
    std::vector<std::string> dependencies;
};

struct AnalysisRequest
{
    std::string root;
    std::string projectFile;
    bool apiDirectoriesProvided = false;
    std::vector<std::string> apiDirectories;
    std::vector<std::string> defaultApiDirectories;
    std::vector<AnalysisModuleRequest> modules;
    std::vector<AnalysisOpenDocument> openDocuments;
    std::function<bool()> cancelled;
};

struct AnalysisParameter
{
    std::string type;
    std::string name;
    std::string defaultArgument;
    unsigned int flags = 0;
};

struct AnalysisSymbol
{
    std::string name;
    std::string kind;
    std::string detail;
    std::string owner;
    std::string type;
    std::string returnType;
    std::string path;
    int row = 0;
    int column = 0;
    bool nativeApi = false;
    std::vector<std::pair<std::string, std::string>> locals;
    std::vector<AnalysisParameter> parameters;
    bool accessorProperty = false;
    bool propertyGetter = false;
    bool objectMember = false;
    std::string baseType;
};

namespace angelscript_lsp::analysis_symbol
{
    inline bool IsCallableKind(const std::string_view kind)
    {
        return kind == "function" || kind == "method";
    }
}

struct AnalysisDiagnostic
{
    std::string path;
    int row = 1;
    int column = 1;
    int severity = 1;
    std::string message;
};

struct AnalysisConversion
{
    std::string path;
    std::size_t offset = 0;
    std::string sourceType;
    std::string targetType;
};

struct AnalysisReferenceTarget
{
    std::string kind;
    std::string name;
    std::string owner;
    std::string detail;
    std::string path;
    int row = 0;
    int column = 0;
    int paramCount = 0;
    int requiredParams = 0;
    bool nativeApi = false;
    std::string pathKey;
};

struct AnalysisStatementReferences
{
    std::string path;
    int row = 0;
    int column = 0;
    int endRow = 0;
    int endColumn = 0;
    std::vector<AnalysisReferenceTarget> targets;
};

struct AnalysisModuleResult
{
    std::string name;
    bool success = false;
    std::size_t diagnosticCount = 0;
    std::vector<std::string> sources;
    std::vector<std::string> diagnostics;
};

struct AnalysisResult
{
    std::vector<AnalysisDiagnostic> diagnostics;
    std::vector<AnalysisSymbol> symbols;
    std::vector<AnalysisConversion> conversions;
    std::vector<AnalysisStatementReferences> references;
    std::vector<std::string> nativeApiFiles;
    std::vector<AnalysisModuleResult> modules;
    std::string status;
    std::string error;
    bool engineReady = false;
};

// Analyzes one typed worker request against the configured analysis sources.
AnalysisResult AnalyzeAngelScriptRequest(const AnalysisRequest& request,
                                         AnalysisEngine* scriptingEngine);
std::string SerializeAnalysisResult(const AnalysisResult& result);

// JSON compatibility adapter for callers that still exchange worker requests and responses as text.
std::string AnalyzeAngelScriptRequest(const std::string& requestText,
                                      AnalysisEngine* scriptingEngine);
