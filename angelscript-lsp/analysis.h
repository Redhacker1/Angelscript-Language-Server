#pragma once

#include <cstddef>
#include <string>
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
