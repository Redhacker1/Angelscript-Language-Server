#include "analysis_engine.h"
#include "ScriptBuilder/scriptbuilder.h"
#include "analysis.h"
#include "analysis_json.h"
#include "jsonxx.h"
#include "script_tokenizer.h"
#include "scripthelper_config.h"
#include "compiler/analysis_ir.h"
#include "compiler/conversion_classifier.h"
#include "compiler/source_index.h"
#include "compiler/source_structure.h"
#include "compiler/implicit_conversion_observer.h"
#include "reflection_symbols.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cctype>
#include <cstring>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace
{
struct SourceFile
{
    fs::path path;
    std::string text;
};

using Diagnostic = AnalysisDiagnostic;

struct ConversionCaptureContext
{
    angelscript_lsp::compiler::AnalysisIR* moduleIr = nullptr;
};

bool ShouldCaptureCompilerConversion(void* userData, const asSImplicitConversionFacts& facts)
{
    auto* context = static_cast<ConversionCaptureContext*>(userData);
    return context && context->moduleIr && facts.section &&
           angelscript_lsp::compiler::IsRelevantImplicitConversion(facts);
}

void CaptureCompilerConversion(void* userData, const asSImplicitConversionFacts& facts,
                               const char* sourceType, const char* targetType)
{
    auto* context = static_cast<ConversionCaptureContext*>(userData);
    if (!context || !context->moduleIr || !facts.section || !targetType || !*targetType) return;
    context->moduleIr->AddImplicitConversion(facts.section, facts.offset,
                                             sourceType ? sourceType : "", targetType);
}

using ReflectedSymbol = AnalysisSymbol;

class AnalysisEngineStateGuard
{
public:
    explicit AnalysisEngineStateGuard(AnalysisEngine& scriptingEngine)
        : scriptingEngine_(scriptingEngine),
          engine_(scriptingEngine.engine)
    {
        if (!engine_)
            throw std::runtime_error("The live AngelScript engine is not initialized.");

        previousGlobalInitialization_ = engine_->GetEngineProperty(asEP_INIT_GLOBAL_VARS_AFTER_BUILD);
        if (engine_->SetEngineProperty(asEP_INIT_GLOBAL_VARS_AFTER_BUILD, 0) < 0)
            throw std::runtime_error("Could not disable AngelScript global initialization for analysis.");

        scriptingEngine_.ClearMessages();
        scriptingEngine_.captureMessages = true;
    }

    ~AnalysisEngineStateGuard()
    {
        scriptingEngine_.captureMessages = false;
        engine_->SetEngineProperty(asEP_INIT_GLOBAL_VARS_AFTER_BUILD, previousGlobalInitialization_);
    }

private:
    AnalysisEngine& scriptingEngine_;
    asIScriptEngine* engine_;
    asPWORD previousGlobalInitialization_ = 0;
};

class TemporaryModuleSet
{
public:
    explicit TemporaryModuleSet(asIScriptEngine* engine) : engine_(engine)
    {
        modules_.reserve(2);
    }

    ~TemporaryModuleSet()
    {
        for (auto module = modules_.rbegin(); module != modules_.rend(); ++module)
            engine_->DiscardModule(module->c_str());
    }

    void Add(std::string moduleName)
    {
        modules_.push_back(std::move(moduleName));
    }

private:
    asIScriptEngine* engine_;
    std::vector<std::string> modules_;
};

std::string MakeTemporaryModuleName(asIScriptEngine* engine, const char* prefix)
{
    static std::atomic<std::uint64_t> nextId{1};
    std::string moduleName;
    do
    {
        moduleName = std::string(prefix) + std::to_string(nextId.fetch_add(1, std::memory_order_relaxed));
    }
    while (engine->GetModule(moduleName.c_str(), asGM_ONLY_IF_EXISTS));
    return moduleName;
}

struct BuildContext
{
    AnalysisEngine* scriptingEngine = nullptr;
    struct Overlay
    {
        fs::path path;
        std::string text;
    };
    std::map<std::string, Overlay> overlays;
    std::vector<Diagnostic>* diagnostics = nullptr;
};

std::string ToUtf8(const fs::path& path)
{
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

fs::path FromUtf8(const std::string& value)
{
    return fs::u8path(value);
}

std::string NormalizeKey(const fs::path& path)
{
    std::string key = ToUtf8(path.lexically_normal());
#ifdef _WIN32
    std::transform(key.begin(), key.end(), key.begin(), [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
#endif
    return key;
}

std::string ReadFile(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return {};
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string ReadSource(const fs::path& path, const BuildContext& context)
{
    const auto it = context.overlays.find(NormalizeKey(path));
    if (it != context.overlays.end())
        return it->second.text;
    return ReadFile(path);
}

fs::path ResolveDirectory(const fs::path& root, const fs::path& relativePath)
{
    std::error_code directError;
    const auto direct = root / relativePath;
    if (!fs::exists(direct, directError))
    {
        directError.clear();
        const auto parentRelative = root.parent_path() / relativePath;
        if (fs::exists(parentRelative, directError))
            return parentRelative;
    }
    fs::path result = root;
    for (const auto& component : relativePath)
    {
        const fs::path exact = result / component;
        std::error_code error;
        if (fs::exists(exact, error))
        {
            result = exact;
            continue;
        }

        const std::string desired = component.string();
        std::string loweredDesired = desired;
        std::transform(loweredDesired.begin(), loweredDesired.end(), loweredDesired.begin(),
                       [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        bool found = false;
        fs::directory_iterator it(result, fs::directory_options::skip_permission_denied, error);
        for (const auto end = fs::directory_iterator{}; !error && it != end; it.increment(error))
        {
            std::string candidate = it->path().filename().string();
            std::transform(candidate.begin(), candidate.end(), candidate.begin(),
                           [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (candidate == loweredDesired)
            {
                result = it->path();
                found = true;
                break;
            }
        }
        if (!found)
            return root / relativePath;
    }
    return result;
}

bool IsExcluded(const fs::path& path)
{
    for (const auto& component : path)
    {
        std::string name = component.string();
        std::ranges::transform(name, name.begin(), [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (name == "tests" || name == "test" || name == "build" || name == "out" ||
            name.rfind("cmake-build-", 0) == 0 ||
            name == "node_modules" || name == ".git")
            return true;
    }
    return false;
}

bool IsInside(const fs::path& path, const fs::path& root)
{
    std::string child = NormalizeKey(path);
    std::string parent = NormalizeKey(root);
    std::ranges::replace(child, '\\', '/');
    std::ranges::replace(parent, '\\', '/');
    if (!parent.empty() && parent.back() != '/')
        parent += '/';
    return !parent.empty() && child.starts_with(parent);
}

bool IsScript(const fs::path& path)
{
    return path.extension() == ".as" || path.extension() == ".asc";
}

bool IsNativeApiFile(const fs::path& path)
{
    const std::string extension = path.extension().string();
    return extension == ".predefined" || extension == ".asapi" || extension == ".asconfig" ||
           extension == ".as" || extension == ".asc";
}

void AddDiscoveredFile(std::map<std::string, fs::path>& files, const fs::path& path)
{
    std::error_code error;
    const auto absolute = fs::absolute(path, error).lexically_normal();
    if (!error)
        files.emplace(NormalizeKey(absolute), absolute);
}

template<typename IncludeFile, typename ExcludeDirectory>
void CollectFilesFromRoot(std::map<std::string, fs::path>& files, const fs::path& sourceRoot,
                          const bool includeRootFile, IncludeFile&& includeFile,
                          ExcludeDirectory&& excludeDirectory)
{
    std::error_code error;
    if (includeRootFile && fs::is_regular_file(sourceRoot, error))
    {
        if (includeFile(sourceRoot))
            AddDiscoveredFile(files, sourceRoot);
        return;
    }
    error.clear();
    if (!fs::is_directory(sourceRoot, error))
        return;

    fs::recursive_directory_iterator it(sourceRoot, fs::directory_options::skip_permission_denied, error);
    const fs::recursive_directory_iterator end;
    while (it != end)
    {
        if (error)
        {
            error.clear();
            it.increment(error);
            continue;
        }
        const auto path = it->path();
        if (it->is_directory(error) && excludeDirectory(path.lexically_relative(sourceRoot)))
            it.disable_recursion_pending();
        else if (it->is_regular_file(error) && includeFile(path))
            AddDiscoveredFile(files, path);
        it.increment(error);
    }
}

template<typename IsEligible>
void AddEligibleOverlays(const BuildContext& context, std::map<std::string, fs::path>& files,
                         IsEligible&& isEligible)
{
    for (const auto& [key, overlay] : context.overlays)
        if (!files.contains(key) && isEligible(key, overlay))
            files.emplace(key, overlay.path);
}

std::vector<fs::path> ResolveSourceRoots(const fs::path& root, const std::vector<std::string>& directories)
{
    std::vector<fs::path> sourceRoots;
    sourceRoots.reserve(directories.size());
    for (const auto& directory : directories)
    {
        fs::path sourceRoot = FromUtf8(directory);
        if (sourceRoot.is_relative())
            sourceRoot = ResolveDirectory(root, sourceRoot);
        sourceRoots.push_back(std::move(sourceRoot));
    }
    return sourceRoots;
}

std::vector<SourceFile> MaterializeSourceFiles(const std::map<std::string, fs::path>& files,
                                               const BuildContext& context)
{
    std::vector<SourceFile> sources;
    sources.reserve(files.size());
    for (const auto& [key, path] : files)
    {
        (void)key;
        sources.push_back({path, ReadSource(path, context)});
    }
    return sources;
}

std::string StripComments(const asIScriptEngine& engine, const std::string& source)
{
    std::string result;
    script_tokenizer::Tokenize(engine, source, &result, false);
    return result;
}

std::string Trim(const std::string &value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::size_t FindClosingBrace(const std::string& source, const std::size_t openingBrace)
{
    int depth = 1;
    for (std::size_t index = openingBrace + 1; index < source.size(); ++index)
    {
        if (source[index] == '{') ++depth;
        else if (source[index] == '}' && --depth == 0) return index;
    }
    return std::string::npos;
}

struct NativeApiSource
{
    SourceFile source;
    std::string text;
};

void NativeApiStub(asIScriptGeneric*)
{
}

class GenericStringFactory final : public asIStringFactory
{
public:
    const void* GetStringConstant(const char* data, asUINT length) override
    {
        values_.emplace_back(data ? data : "", length);
        return values_.back().data();
    }

    int ReleaseStringConstant(const void*) override
    {
        return 0;
    }

    int GetRawStringData(const void* string, char* data, asUINT* length) const override
    {
        if (!length)
            return asINVALID_ARG;
        const auto* value = static_cast<const char*>(string);
        const auto found = std::ranges::find_if(values_,
                                                [&](const std::string& candidate)
                                                { return candidate.data() == value; });
        if (found == values_.end())
            return asINVALID_ARG;
        if (data)
            std::memcpy(data, found->data(), std::min<std::size_t>(*length, found->size()));
        *length = static_cast<asUINT>(found->size());
        return 0;
    }

private:
    std::deque<std::string> values_;
};

GenericStringFactory genericStringFactory;

void NativeValueConstruct(void* memory)
{
    if (memory)
        std::memset(memory, 0, 1);
}

void NativeValueDestruct(void*)
{
}

bool NativeTemplateCallback(asITypeInfo*, bool& dontGarbageCollect)
{
    dontGarbageCollect = false;
    return true;
}

std::vector<NativeApiSource> CollectNativeApiSources(const asIScriptEngine& engine,
                                                     const fs::path& root,
                                                     const std::vector<std::string>& directories,
                                                     const BuildContext& context)
{
    std::map<std::string, fs::path> files;
    std::vector<fs::path> configuredRoots;
    for (auto sourceRoot : ResolveSourceRoots(root, directories))
    {
        std::error_code error;
        const auto absoluteRoot = fs::absolute(sourceRoot, error).lexically_normal();
        if (!error)
            configuredRoots.push_back(absoluteRoot);
        CollectFilesFromRoot(files, sourceRoot, true, IsNativeApiFile,
                             [](const fs::path&) { return false; });
    }

    AddEligibleOverlays(context, files, [&](const std::string& key, const BuildContext::Overlay& overlay)
    {
        const bool configured = std::ranges::any_of(configuredRoots, [&](const fs::path& sourceRoot)
        {
            return NormalizeKey(sourceRoot) == key || IsInside(overlay.path, sourceRoot);
        });
        return configured && IsNativeApiFile(overlay.path);
    });

    std::vector<NativeApiSource> result;
    result.reserve(files.size());
    for (auto& source : MaterializeSourceFiles(files, context))
    {
        result.push_back({std::move(source), {}});
        result.back().text = StripComments(engine, result.back().source.text);
    }
    return result;
}

std::vector<std::string> SplitParameters(const asIScriptEngine& engine, const std::string& parameters,
                                         const bool trackAngleBrackets = true)
{
    std::vector<std::string> result;
    std::size_t start = 0;
    int angleDepth = 0;
    int parenthesesDepth = 0;
    for (const auto& token : script_tokenizer::Tokenize(engine, parameters))
    {
        if (trackAngleBrackets && token.text == "<") ++angleDepth;
        else if (trackAngleBrackets && token.text == ">") angleDepth = std::max(0, angleDepth - 1);
        else if (token.text == "(") ++parenthesesDepth;
        else if (token.text == ")") parenthesesDepth = std::max(0, parenthesesDepth - 1);
        if (token.text == "," && angleDepth == 0 && parenthesesDepth == 0)
        {
            result.push_back(Trim(parameters.substr(start, token.start - start)));
            start = token.end;
        }
    }
    result.push_back(Trim(parameters.substr(start)));
    return result;
}

bool IsUnsupportedReferenceValue(const asIScriptEngine* engine, std::string type)
{
    type = Trim(type);
    if (type.empty() || type.find('@') != std::string::npos || type.find('&') != std::string::npos)
        return false;
    const int typeId = engine->GetTypeIdByDecl(type.c_str());
    if (typeId < 0)
        return false;
    const auto typeInfo = engine->GetTypeInfoById(typeId);
    return typeInfo && (typeInfo->GetFlags() & asOBJ_REF);
}

bool HasUnsupportedReferenceValue(const asIScriptEngine* engine, const std::string& declaration)
{
    const auto open = declaration.find('(');
    const auto close = declaration.rfind(')');
    if (open == std::string::npos || close < open)
        return true;

    const auto prefix = Trim(declaration.substr(0, open));
    const auto nameSeparator = prefix.find_last_of(" \t");
    if (nameSeparator == std::string::npos ||
        IsUnsupportedReferenceValue(engine, prefix.substr(0, nameSeparator)))
        return true;

    for (auto parameter : SplitParameters(*engine, declaration.substr(open + 1, close - open - 1)))
    {
        if (parameter.empty())
            continue;
        const auto defaultValue = parameter.find('=');
        if (defaultValue != std::string::npos)
            parameter = Trim(parameter.substr(0, defaultValue));
        const auto nameStart = parameter.find_last_of(" \t");
        const auto type = nameStart == std::string::npos ? parameter : parameter.substr(0, nameStart);
        if (IsUnsupportedReferenceValue(engine, type))
            return true;
    }
    return false;
}

bool HasUnregisteredTemplateType(const asIScriptEngine* engine,
                                 const std::string& declaration,
                                 const std::string& currentTemplate)
{
    for (std::size_t open = declaration.find('<');
         open != std::string::npos;
         open = declaration.find('<', open + 1))
    {
        std::size_t nameEnd = open;
        while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(declaration[nameEnd - 1])))
            --nameEnd;
        std::size_t nameBegin = nameEnd;
        while (nameBegin > 0)
        {
            const auto character = static_cast<unsigned char>(declaration[nameBegin - 1]);
            if (!(std::isalnum(character) || character == '_'))
                break;
            --nameBegin;
        }
        if (nameBegin == nameEnd)
            continue;
        const auto templateName = declaration.substr(nameBegin, nameEnd - nameBegin);
        if (currentTemplate.compare(0, templateName.size(), templateName) != 0 ||
            currentTemplate.size() == templateName.size() ||
            currentTemplate[templateName.size()] != '<')
        {
            const auto templateDeclaration = templateName + "<T>";
            if (!engine->GetTypeInfoByName(templateName.c_str()) &&
                !engine->GetTypeInfoByName(templateDeclaration.c_str()))
                return true;
        }
    }
    return false;
}

struct ParsedApiType
{
    std::string name;
    std::string templateArguments;
    std::string nameSpace;
    std::string body;
    bool isInterface = false;
    bool isEnum = false;
    bool isTemplate = false;
    bool isValue = false;
    bool isPod = false;
    bool isString = false;
    bool isGc = false;
    bool noHandle = false;
    bool scoped = false;
    bool gc = false;
    bool templateType = false;
    bool asHandle = false;
    bool implicitHandle = false;
    std::string sourcePath;
    int line = 1;
};

bool IsConstructorDeclaration(const ParsedApiType& type, const std::string& declaration)
{
    if (declaration.empty() || declaration.front() == '~')
        return false;
    const auto open = declaration.find('(');
    return open == type.name.size() && declaration.compare(0, type.name.size(), type.name) == 0;
}

std::vector<std::string> SplitMemberDeclarations(const asIScriptEngine& engine, const ParsedApiType& type)
{
    std::vector<std::string> declarations;
    std::size_t start = 0;
    for (const auto& token : script_tokenizer::Tokenize(engine, type.body))
    {
        if (token.text != ";")
            continue;
        const auto declaration = Trim(type.body.substr(start, token.start - start));
        if (!declaration.empty())
            declarations.push_back(declaration);
        start = token.end;
    }
    const auto declaration = Trim(type.body.substr(start));
    if (!declaration.empty())
        declarations.push_back(declaration);
    return declarations;
}

struct TypeBehaviorRegistration
{
    bool handled = false;
    bool allowAlreadyRegistered = false;
    int result = asSUCCESS;
    const char* failureOperation = "";
};

TypeBehaviorRegistration RegisterTypeBehavior(asIScriptEngine* engine,
                                               const ParsedApiType& type,
                                               const std::string& objectName,
                                               const std::string& declaration,
                                               const bool isTemplate)
{
    const auto open = declaration.find('(');
    const bool destructor = declaration.front() == '~';
    const bool constructor = IsConstructorDeclaration(type, declaration);
    if (!destructor && !constructor)
        return {};

    if (constructor && !type.isValue)
    {
        if (type.noHandle)
            return {true};
        const auto factoryDeclaration = objectName + "@ f" + declaration.substr(open);
        return {true, false,
                engine->RegisterObjectBehaviour(objectName.c_str(), asBEHAVE_FACTORY,
                                                factoryDeclaration.c_str(), asFUNCTION(NativeApiStub),
                                                asCALL_GENERIC),
                "register object factory"};
    }

    if (!type.isValue || (!isTemplate &&
        (destructor || (constructor && declaration == type.name + "()"))))
        return {true};

    const auto behaviour = destructor ? asBEHAVE_DESTRUCT : asBEHAVE_CONSTRUCT;
    const auto behaviourDeclaration = constructor
        ? "void f" + declaration.substr(open)
        : "void f()";
    return {true, !isTemplate,
            engine->RegisterObjectBehaviour(objectName.c_str(), behaviour,
                                            behaviourDeclaration.c_str(), asFUNCTION(NativeApiStub),
                                            asCALL_GENERIC),
            isTemplate ? "register template behaviour" : "register value behaviour"};
}

bool HasZeroArgumentFactory(const asITypeInfo& type)
{
    for (asUINT factoryIndex = 0; factoryIndex < type.GetFactoryCount(); ++factoryIndex)
    {
        const auto factory = type.GetFactoryByIndex(factoryIndex);
        if (!factory)
            continue;

        bool acceptsNoArguments = true;
        for (asUINT parameterIndex = 0; parameterIndex < factory->GetParamCount(); ++parameterIndex)
        {
            const char* defaultArgument = nullptr;
            if (factory->GetParam(parameterIndex, nullptr, nullptr, nullptr, &defaultArgument) < 0 || !defaultArgument)
            {
                acceptsNoArguments = false;
                break;
            }
        }
        if (acceptsNoArguments)
            return true;
    }
    return false;
}

struct ApiDeclaration
{
    std::string nameSpace;
    std::string declaration;
    std::string sourcePath;
    int line = 1;
};

class SourceLineIndex
{
public:
    explicit SourceLineIndex(const std::string& text) : textSize_(text.size())
    {
        lineStarts_.push_back(0);
        for (std::size_t offset = 0; offset < text.size(); ++offset)
            if (text[offset] == '\n')
                lineStarts_.push_back(offset + 1);
    }

    int Line(const std::size_t offset) const
    {
        const auto boundedOffset = std::min(offset, textSize_);
        return static_cast<int>(std::ranges::upper_bound(lineStarts_, boundedOffset) - lineStarts_.begin());
    }

private:
    std::size_t textSize_;
    std::vector<std::size_t> lineStarts_;
};

bool IsIdentifierStart(const char value)
{
    return std::isalpha(static_cast<unsigned char>(value)) || value == '_';
}

bool IsIdentifierPart(const char value)
{
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
}

void SkipWhitespace(const std::string& text, std::size_t& position)
{
    while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position])))
        ++position;
}

std::string ReadIdentifier(const std::string& text, std::size_t& position)
{
    if (position >= text.size() || !IsIdentifierStart(text[position]))
        return {};
    const auto start = position++;
    while (position < text.size() && IsIdentifierPart(text[position]))
        ++position;
    return text.substr(start, position - start);
}

std::string ReadQualifiedName(const std::string& text, std::size_t& position)
{
    std::string result = ReadIdentifier(text, position);
    while (!result.empty())
    {
        const auto saved = position;
        SkipWhitespace(text, position);
        if (position + 1 >= text.size() || text[position] != ':' || text[position + 1] != ':')
        {
            position = saved;
            break;
        }
        position += 2;
        SkipWhitespace(text, position);
        const auto component = ReadIdentifier(text, position);
        if (component.empty())
        {
            position = saved;
            break;
        }
        result += "::" + component;
    }
    return result;
}

std::size_t FindMatchingDelimiter(const std::string& text, const std::size_t opening, const char open, const char close)
{
    int depth = 1;
    bool quoted = false;
    char quote = 0;
    for (std::size_t index = opening + 1; index < text.size(); ++index)
    {
        const char value = text[index];
        if (quoted)
        {
            if (value == '\\') ++index;
            else if (value == quote) quoted = false;
            continue;
        }
        if (value == '\'' || value == '"')
        {
            quoted = true;
            quote = value;
        }
        else if (value == open) ++depth;
        else if (value == close && --depth == 0) return index;
    }
    return std::string::npos;
}

bool IsReservedTypeName(const std::string& name)
{
    static const std::set<std::string> reserved = {
        "class", "interface", "struct", "enum", "funcdef", "namespace"
    };
    return reserved.contains(name);
}

std::string RemoveApiAttributes(const std::string &declaration)
{
    std::string result;
    for (std::size_t index = 0; index < declaration.size();)
    {
        if (declaration[index] != '[')
        {
            result.push_back(declaration[index++]);
            continue;
        }
        const auto close = FindMatchingDelimiter(declaration, index, '[', ']');
        if (close == std::string::npos) break;
        index = close + 1;
    }
    return Trim(result);
}

void MaskSourceRange(std::string& source, const std::size_t start, const std::size_t end)
{
    const auto boundedStart = std::min(start, source.size());
    const auto boundedEnd = std::min(end, source.size());
    for (auto offset = boundedStart; offset < boundedEnd; ++offset)
        if (source[offset] != '\r' && source[offset] != '\n')
            source[offset] = ' ';
}

struct DeclarationMaskingFacts : angelscript_lsp::source_index::Index
{
    std::vector<bool> externallyMaskedTokens;
};

DeclarationMaskingFacts AnalyzeDeclarations(const asIScriptEngine& engine, const std::string& source)
{
    DeclarationMaskingFacts facts;
    static_cast<angelscript_lsp::source_index::Index&>(facts) = angelscript_lsp::source_index::Build(
        engine, source, {.parserMode = angelscript_lsp::source_index::ParserMode::TokenOnly,
                         .maskQuotedValues = false, .matchDelimiters = false, .buildScopeFacts = false,
                         .buildIdentifierIndex = false});
    facts.externallyMaskedTokens.resize(facts.tokens.size());
    return facts;
}

std::string MaskRegisteredExternalDeclarations(const asIScriptEngine& engine, const std::string& source,
                                               DeclarationMaskingFacts& facts)
{
    std::string result = source;
    const auto& tokens = facts.tokens;
    const auto& declarationSource = facts.maskedCode;
    std::map<std::size_t, angelscript_lsp::source_structure::ByteRange> declarationRanges;
    for (const auto* function : angelscript_lsp::source_structure::NodesOfKind(
             facts.structure, angelscript_lsp::source_structure::NodeKind::Function))
        if (function->hasRange)
            declarationRanges.emplace(function->range.start, function->range);
    for (const auto* variable : angelscript_lsp::source_structure::VariableDeclarations(facts.structure))
        if (variable->hasDeclarationRange)
            declarationRanges.emplace(variable->declarationRange.start, variable->declarationRange);
    for (std::size_t index = 0; index < tokens.size();)
    {
        if (tokens[index].text != "external" || index + 1 >= tokens.size() ||
            tokens[index + 1].text != "shared")
        {
            ++index;
            continue;
        }

        const auto declarationStart = tokens[index + 1].end;
        auto terminator = tokens.size();
        const auto declarationFact = declarationRanges.find(tokens[index].start);
        if (declarationFact != declarationRanges.end() &&
            declarationFact->second.start == tokens[index].start &&
            declarationFact->second.end <= declarationSource.size() &&
            declarationFact->second.end > declarationFact->second.start &&
            declarationSource[declarationFact->second.end - 1] == ';')
        {
            const auto endToken = std::lower_bound(tokens.begin() + index + 2, tokens.end(), declarationFact->second.end,
                [](const script_tokenizer::Token& token, const std::size_t end) { return token.end < end; });
            if (endToken != tokens.end() && endToken->end == declarationFact->second.end && endToken->text == ";")
                terminator = static_cast<std::size_t>(endToken - tokens.begin());
        }
        if (terminator == tokens.size())
        {
            terminator = index + 2;
            int parentheses = 0;
            int brackets = 0;
            for (; terminator < tokens.size(); ++terminator)
            {
                const auto& text = tokens[terminator].text;
                if (text == "(") ++parentheses;
                else if (text == ")" && parentheses > 0) --parentheses;
                else if (text == "[") ++brackets;
                else if (text == "]" && brackets > 0) --brackets;
                else if ((text == ";" || text == "{") && parentheses == 0 && brackets == 0)
                    break;
            }
        }

        const bool complete = terminator < tokens.size() && tokens[terminator].text == ";";
        const auto declarationEnd = terminator < tokens.size() ? tokens[terminator].start : declarationSource.size();
        const auto declaration = Trim(declarationSource.substr(declarationStart, declarationEnd - declarationStart));
        bool registered = false;
        std::size_t firstTokenPosition = 0;
        auto firstToken = ReadIdentifier(declaration, firstTokenPosition);
        while (firstToken == "abstract" || firstToken == "final" || firstToken == "shared")
        {
            SkipWhitespace(declaration, firstTokenPosition);
            firstToken = ReadIdentifier(declaration, firstTokenPosition);
        }
        if (firstToken == "class" || firstToken == "interface" || firstToken == "struct" || firstToken == "enum")
        {
            std::size_t namePosition = firstTokenPosition;
            SkipWhitespace(declaration, namePosition);
            const auto name = ReadIdentifier(declaration, namePosition);
            const auto* type = name.empty() ? nullptr : engine.GetTypeInfoByName(name.c_str());
            registered = type && !type->GetModule();
        }
        else
        {
            const auto normalized = RemoveApiAttributes(declaration);
            registered = engine.GetGlobalFunctionByDecl(normalized.c_str()) != nullptr ||
                         engine.GetGlobalPropertyIndexByDecl(normalized.c_str()) >= 0;
        }
        if (complete && registered)
        {
            MaskSourceRange(result, tokens[index].start, tokens[terminator].end);
            std::fill(facts.externallyMaskedTokens.begin() + static_cast<std::ptrdiff_t>(index),
                      facts.externallyMaskedTokens.begin() + static_cast<std::ptrdiff_t>(terminator + 1), true);
        }
        if (terminator == tokens.size())
            break;
        index = terminator + 1;
    }
    return result;
}

std::string MaskRegisteredGlobalProperties(const asIScriptEngine& engine,
                                           const std::string& source,
                                           std::set<std::string>& seenProperties,
                                           const DeclarationMaskingFacts& facts,
                                           std::string result)
{
    const auto& tokens = facts.tokens;
    std::set<std::string> registeredProperties;
    for (asUINT index = 0; index < engine.GetGlobalPropertyCount(); ++index)
    {
        const char* name = nullptr;
        const char* nameSpace = nullptr;
        if (engine.GetGlobalPropertyByIndex(index, &name, &nameSpace, nullptr) < 0 || !name)
            continue;
        const std::string propertyKey = nameSpace && *nameSpace
                                            ? std::string(nameSpace) + "::" + name
                                            : name;
        registeredProperties.insert(propertyKey);
    }
    struct Scope
    {
        bool isNamespace = false;
        std::string name;
    };
    std::vector<Scope> namespaceScopes;
    std::size_t statementStart = 0;
    int parentheses = 0;
    int brackets = 0;
    int initializerBraces = 0;

    const auto inGlobalScope = [&]()
    {
        return std::ranges::all_of(namespaceScopes, [](const Scope& scope) { return scope.isNamespace; });
    };
    const auto startsNamespace = [&](const std::size_t openIndex, std::string& name)
    {
        for (auto index = openIndex; index > 0;)
        {
            --index;
            const auto& text = tokens[index].text;
            if (text == "namespace")
            {
                for (auto nameIndex = index + 1; nameIndex < openIndex; ++nameIndex)
                    name += tokens[nameIndex].text;
                return true;
            }
            if (text == ";" || text == "{" || text == "}") return false;
        }
        return false;
    };
    const auto maskInitializedDeclaration = [&](const std::size_t statementEnd)
    {
        std::size_t equals = statementEnd;
        int nestedParentheses = 0;
        int nestedBrackets = 0;
        int nestedBraces = 0;
        for (auto index = statementStart; index < statementEnd; ++index)
        {
            const auto& text = tokens[index].text;
            if (text == "(") ++nestedParentheses;
            else if (text == ")" && nestedParentheses > 0) --nestedParentheses;
            else if (text == "[") ++nestedBrackets;
            else if (text == "]" && nestedBrackets > 0) --nestedBrackets;
            else if (text == "{") ++nestedBraces;
            else if (text == "}" && nestedBraces > 0) --nestedBraces;
            else if (text == "=" && nestedParentheses == 0 && nestedBrackets == 0 && nestedBraces == 0)
            {
                equals = index;
                break;
            }
        }
        if (equals == statementEnd || equals == statementStart)
            return;

        const auto nameIndex = equals - 1;
        if (tokens[nameIndex].tokenClass != asTC_IDENTIFIER || nameIndex == statementStart)
            return;
        const auto& beforeName = tokens[nameIndex - 1].text;
        if (beforeName == "." || beforeName == "::" || beforeName == "]" || beforeName == ")")
            return;

        const auto& name = tokens[nameIndex].text;
        const auto maskStart = tokens[statementStart].start;
        const auto maskEnd = tokens[statementEnd].end;
        std::string currentNamespace;
        for (const auto& scope : namespaceScopes)
        {
            if (!scope.isNamespace || scope.name.empty())
                continue;
            if (!currentNamespace.empty())
                currentNamespace += "::";
            currentNamespace += scope.name;
        }
        const std::string propertyKey = currentNamespace.empty() ? name : currentNamespace + "::" + name;
        if (registeredProperties.contains(propertyKey) || !seenProperties.insert(propertyKey).second)
            MaskSourceRange(result, maskStart, maskEnd);
    };

    for (std::size_t index = 0; index < tokens.size(); ++index)
    {
        if (facts.externallyMaskedTokens[index])
        {
            statementStart = index + 1;
            parentheses = 0;
            brackets = 0;
            initializerBraces = 0;
            continue;
        }
        const auto& text = tokens[index].text;
        if (text == "{")
        {
            if (initializerBraces > 0)
                ++initializerBraces;
            else if (inGlobalScope() && std::any_of(tokens.begin() + static_cast<std::ptrdiff_t>(statementStart),
                                                    tokens.begin() + static_cast<std::ptrdiff_t>(index),
                                                    [](const script_tokenizer::Token& token) {
                                                        return token.text == "=";
                                                    }))
                initializerBraces = 1;
            else
            {
                std::string namespaceName;
                const bool namespaceScope = inGlobalScope() && startsNamespace(index, namespaceName);
                namespaceScopes.push_back({namespaceScope, std::move(namespaceName)});
                if (namespaceScope)
                    statementStart = index + 1;
            }
        }
        else if (text == "}")
        {
            if (initializerBraces > 0)
                --initializerBraces;
            else if (!namespaceScopes.empty())
            {
                const bool closingNamespace = namespaceScopes.back().isNamespace;
                namespaceScopes.pop_back();
                if (closingNamespace || inGlobalScope())
                    statementStart = index + 1;
            }
        }
        else if (text == "(") ++parentheses;
        else if (text == ")" && parentheses > 0) --parentheses;
        else if (text == "[") ++brackets;
        else if (text == "]" && brackets > 0) --brackets;
        else if (text == ";" && inGlobalScope() && parentheses == 0 && brackets == 0 && initializerBraces == 0)
        {
            maskInitializedDeclaration(index);
            statementStart = index + 1;
        }
    }
    return result;
}

std::string QualifiedTypeName(const ParsedApiType& type)
{
    return type.nameSpace.empty() ? type.name : type.nameSpace + "::" + type.name;
}

using ReflectedEnumValues = std::map<std::string, std::vector<std::pair<std::string, int>>>;

ReflectedEnumValues EvaluateNativeEnums(const std::vector<ParsedApiType>& types)
{
    const auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    if (!engine)
        throw std::runtime_error("Could not create AngelScript engine for native enum reflection.");

    const auto module = engine->GetModule("native_enum_reflection", asGM_ALWAYS_CREATE);
    if (!module)
    {
        engine->Release();
        throw std::runtime_error("Could not create AngelScript module for native enum reflection.");
    }

    bool addedAllEnums = true;
    for (const auto& type : types)
    {
        if (!type.isEnum)
            continue;

        std::string declaration;
        std::size_t namespaceStart = 0;
        while (namespaceStart < type.nameSpace.size())
        {
            const auto namespaceEnd = type.nameSpace.find("::", namespaceStart);
            declaration += "namespace " + type.nameSpace.substr(namespaceStart, namespaceEnd - namespaceStart) + " {\n";
            if (namespaceEnd == std::string::npos)
                break;
            namespaceStart = namespaceEnd + 2;
        }
        declaration += "enum " + type.name + " {" + type.body + "}\n";
        namespaceStart = 0;
        while (namespaceStart < type.nameSpace.size())
        {
            declaration += "}\n";
            const auto namespaceEnd = type.nameSpace.find("::", namespaceStart);
            if (namespaceEnd == std::string::npos)
                break;
            namespaceStart = namespaceEnd + 2;
        }

        const auto sectionName = QualifiedTypeName(type);
        if (module->AddScriptSection(sectionName.c_str(), declaration.c_str(),
                                     static_cast<asUINT>(declaration.size())) < 0)
        {
            addedAllEnums = false;
            break;
        }
    }

    ReflectedEnumValues values;
    if (addedAllEnums && module->Build() >= 0)
    {
        for (const auto& type : types)
        {
            if (!type.isEnum)
                continue;
            const asITypeInfo* enumType = nullptr;
            for (asUINT index = 0; index < module->GetEnumCount(); ++index)
            {
                auto* candidate = module->GetEnumByIndex(index);
                if (!candidate)
                    continue;
                const auto* nameSpace = candidate->GetNamespace();
                const auto candidateName = nameSpace && *nameSpace
                    ? std::string(nameSpace) + "::" + candidate->GetName()
                    : candidate->GetName();
                if (candidateName == QualifiedTypeName(type))
                {
                    enumType = candidate;
                    break;
                }
            }
            if (!enumType)
                continue;

            auto& enumValues = values[QualifiedTypeName(type)];
            for (asUINT index = 0; index < enumType->GetEnumValueCount(); ++index)
            {
                asINT64 value = 0;
                const char* name = enumType->GetEnumValueByIndex(index, &value);
                if (name)
                    enumValues.emplace_back(name, static_cast<int>(value));
            }
        }
    }

    engine->DiscardModule("native_enum_reflection");
    engine->Release();
    return values;
}

std::string RegisterNativeApi(AnalysisEngine& scriptingEngine,
                              const std::vector<NativeApiSource>& sources,
                              std::set<std::string>& nativeInterfaces)
{
    asIScriptEngine* engine = scriptingEngine.engine;
    const auto registrationFailure = [](const std::string& operation, const std::string& path, const int line,
                                        const std::string& declaration)
    {
        return "Could not " + operation + " at " + path + ":" + std::to_string(line) +
               ". Declaration: " + declaration;
    };
    std::vector<ParsedApiType> types;
    std::vector<const ParsedApiType*> newlyRegisteredReferenceTypes;
    std::vector<ApiDeclaration> typedefs;
    std::vector<ApiDeclaration> funcdefs;
    std::vector<ApiDeclaration> globalProperties;
    std::vector<ApiDeclaration> globalFunctions;
    std::vector<NativeApiSource> declarationSources;
    std::string parseFailure;

    for (const auto& source : sources)
    {
        if (source.source.path.extension() != ".asconfig")
        {
            declarationSources.push_back(source);
            continue;
        }

        const char* currentNamespace = engine->GetDefaultNamespace();
        const std::string previousNamespace = currentNamespace ? currentNamespace : "";
        const asDWORD previousAccessMask = engine->SetDefaultAccessMask(0xFFFFFFFF);
        engine->SetDefaultAccessMask(previousAccessMask);
        std::istringstream stream(source.text);
        const std::string configPath = ToUtf8(source.source.path);
        const int configureResult = ConfigEngineFromStream(engine, stream, configPath.c_str());
        engine->SetDefaultNamespace(previousNamespace.c_str());
        engine->SetDefaultAccessMask(previousAccessMask);
        if (configureResult < 0)
            return "Could not load AngelScript configuration at " + configPath;
    }

    for (const auto& source : declarationSources)
    {
        const auto& text = source.text;
        const SourceLineIndex sourceLines(text);
        std::function<void(std::size_t, std::size_t, const std::string&)> parse;
        parse = [&](std::size_t begin, std::size_t end, const std::string& currentNamespace)
        {
            std::size_t position = begin;
            std::size_t statementStart = begin;
            bool pendingValue = false;
            bool pendingPod = false;
            bool pendingString = false;
            bool pendingGc = false;
            bool pendingNoHandle = false;
            while (position < end)
            {
                SkipWhitespace(text, position);
                if (position >= end) break;
                if (text[position] == '[')
                {
                    const auto close = FindMatchingDelimiter(text, position, '[', ']');
                    if (close == std::string::npos || close >= end) break;
                    const auto attribute = Trim(text.substr(position + 1, close - position - 1));
                    const auto nameEnd = attribute.find_first_of("( \t");
                    const auto name = attribute.substr(0, nameEnd);
                    pendingValue = pendingValue || name == "as_value";
                    pendingPod = pendingPod || name == "as_pod";
                    pendingString = pendingString || name == "as_string";
                    pendingGc = pendingGc || name == "as_gc";
                    pendingNoHandle = pendingNoHandle || name == "as_nohandle";
                    position = close + 1;
                    continue;
                }
                const auto tokenStart = position;
                const auto keyword = ReadIdentifier(text, position);
                if (keyword.empty()) { ++position; continue; }
                if (keyword == "namespace")
                {
                    SkipWhitespace(text, position);
                    const auto namespaceName = ReadQualifiedName(text, position);
                    SkipWhitespace(text, position);
                    if (position < end && text[position] == '{')
                    {
                        const auto close = FindMatchingDelimiter(text, position, '{', '}');
                        if (close == std::string::npos || close > end) break;
                        const auto fullNamespace = currentNamespace.empty() ? namespaceName : currentNamespace + "::" + namespaceName;
                        parse(position + 1, close, fullNamespace);
                        position = close + 1;
                        statementStart = position;
                        pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false;
                        continue;
                    }
                }

                if (keyword == "class" || keyword == "interface" || keyword == "struct" || keyword == "enum")
                {
                    SkipWhitespace(text, position);
                    const auto name = ReadIdentifier(text, position);
                    if (name.empty()) continue;
                    if (IsReservedTypeName(name))
                    {
                        parseFailure = registrationFailure("parse native API declaration",
                                                            ToUtf8(source.source.path),
                                                            sourceLines.Line(tokenStart),
                                                            keyword + " " + name);
                        return;
                    }
                    SkipWhitespace(text, position);
                    std::string templateArguments;
                    if (position < end && text[position] == '<')
                    {
                        const auto close = FindMatchingDelimiter(text, position, '<', '>');
                        if (close == std::string::npos || close > end) break;
                        templateArguments = text.substr(position, close - position + 1);
                        position = close + 1;
                    }
                    while (position < end && text[position] != '{' && text[position] != ';') ++position;
                    if (position >= end || text[position] == ';') { pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false; continue; }
                    const auto close = FindMatchingDelimiter(text, position, '{', '}');
                    if (close == std::string::npos || close > end) break;
                    types.push_back({name, templateArguments, currentNamespace,
                                     text.substr(position + 1, close - position - 1),
                                     keyword == "interface", keyword == "enum", !templateArguments.empty(),
                                     pendingValue, pendingPod, pendingString, pendingGc});
                    types.back().noHandle = pendingNoHandle;
                    types.back().sourcePath = ToUtf8(source.source.path);
                    types.back().line = sourceLines.Line(tokenStart);
                    position = close + 1;
                    statementStart = position;
                    pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false;
                    continue;
                }
                if (keyword == "typedef")
                {
                    const auto semicolon = text.find(';', position);
                    if (semicolon == std::string::npos || semicolon >= end) break;
                    typedefs.push_back({currentNamespace, Trim(text.substr(statementStart, semicolon - statementStart)),
                                        ToUtf8(source.source.path), sourceLines.Line(tokenStart)});
                    position = statementStart = semicolon + 1;
                    pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false;
                    continue;
                }
                if (keyword == "funcdef")
                {
                    const auto semicolon = text.find(';', position);
                    if (semicolon == std::string::npos || semicolon >= end) break;
                    funcdefs.push_back({currentNamespace, Trim(text.substr(position, semicolon - position)),
                                        ToUtf8(source.source.path), sourceLines.Line(tokenStart)});
                    position = semicolon + 1;
                    statementStart = position;
                    pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false;
                    continue;
                }
                while (position < end && text[position] != ';' && text[position] != '{') ++position;
                if (position < end && text[position] == '{')
                {
                    const auto close = FindMatchingDelimiter(text, position, '{', '}');
                    if (close == std::string::npos || close > end) break;
                    position = close + 1;
                    statementStart = position;
                    pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false;
                    continue;
                }
                if (position < end)
                {
                    const auto declaration = Trim(text.substr(statementStart, position - statementStart));
                    if (declaration.find('(') != std::string::npos && declaration.find(')') != std::string::npos)
                        globalFunctions.push_back({currentNamespace, declaration, ToUtf8(source.source.path),
                                                   sourceLines.Line(tokenStart)});
                    else if (!declaration.empty())
                        globalProperties.push_back({currentNamespace, declaration, ToUtf8(source.source.path),
                                                     sourceLines.Line(tokenStart)});
                    position = statementStart = position + 1;
                    pendingValue = pendingPod = pendingString = pendingGc = pendingNoHandle = false;
                }
                (void)tokenStart;
            }
        };
        parse(0, text.size(), {});
        if (!parseFailure.empty())
            return parseFailure;
    }

    const auto reflectedEnumValues = EvaluateNativeEnums(types);

    for (const auto& entry : typedefs)
    {
        if (engine->SetDefaultNamespace(entry.nameSpace.c_str()) < 0)
            continue;
        const auto declaration = RemoveApiAttributes(entry.declaration);
        const auto typedefPrefix = declaration.find("typedef ");
        const auto aliasDeclaration = typedefPrefix == std::string::npos
            ? std::string{} : Trim(declaration.substr(typedefPrefix + 8));
        const auto separator = aliasDeclaration.find_last_of(" \t");
        if (separator == std::string::npos)
            return registrationFailure("parse typedef declaration", entry.sourcePath, entry.line, declaration);
        const auto type = Trim(aliasDeclaration.substr(0, separator));
        const auto alias = Trim(aliasDeclaration.substr(separator + 1));
        if (type.empty() || alias.empty())
            return registrationFailure("parse typedef declaration", entry.sourcePath, entry.line, declaration);
        if (engine->GetTypeIdByDecl(alias.c_str()) < 0 &&
            engine->RegisterTypedef(alias.c_str(), type.c_str()) < 0)
            return registrationFailure("register typedef", entry.sourcePath, entry.line, declaration);
        engine->SetDefaultNamespace("");
    }

    for (const auto& type : types)
    {
        if (type.isTemplate)
        {
            if (engine->SetDefaultNamespace(type.nameSpace.c_str()) < 0) continue;
            const auto templateName = type.name + type.templateArguments;
            std::string templateRegistrationName = type.name + "<";
            const auto templateParameters = type.templateArguments.substr(
                1, type.templateArguments.size() > 1 ? type.templateArguments.size() - 2 : 0);
            const auto parameters = SplitParameters(*engine, templateParameters);
            for (std::size_t parameterIndex = 0; parameterIndex < parameters.size(); ++parameterIndex)
            {
                if (parameterIndex != 0)
                    templateRegistrationName += ", ";
                const auto parameter = Trim(parameters[parameterIndex]);
                templateRegistrationName += parameter.starts_with("class ") ? parameter : "class " + parameter;
            }
            templateRegistrationName += '>';
            if (!engine->GetTypeInfoByName(templateRegistrationName.c_str()))
            {
                const auto flags = (type.isValue ? asOBJ_VALUE | asOBJ_APP_CLASS | asOBJ_APP_CLASS_ALLINTS :
                                                     (asOBJ_REF | (type.noHandle ? asOBJ_NOHANDLE :
                                                                   (type.isGc ? asOBJ_GC : asOBJ_NOCOUNT)))) |
                                   asOBJ_TEMPLATE | (type.isPod ? asOBJ_POD : 0) |
                                   (type.isGc ? asOBJ_GC : 0) |
                                   (type.noHandle ? asOBJ_NOHANDLE : 0);
                if (engine->RegisterObjectType(templateRegistrationName.c_str(), type.isValue ? 1 : 0, flags) >= 0)
                {
                    if (engine->RegisterObjectBehaviour(templateName.c_str(), asBEHAVE_TEMPLATE_CALLBACK,
                                                        "bool f(int &in, bool &out)", asFUNCTION(NativeTemplateCallback), asCALL_CDECL) < 0)
                        return registrationFailure("register template callback", type.sourcePath, type.line, templateName);
                    if (type.isGc)
                    {
                        constexpr std::array gcBehaviours{
                            std::pair{asBEHAVE_ADDREF, "void f()"},
                            std::pair{asBEHAVE_RELEASE, "void f()"},
                            std::pair{asBEHAVE_GETREFCOUNT, "int f()"},
                            std::pair{asBEHAVE_SETGCFLAG, "void f()"},
                            std::pair{asBEHAVE_GETGCFLAG, "bool f()"},
                            std::pair{asBEHAVE_ENUMREFS, "void f(int &in)"}};
                        for (const auto& [behaviour, declaration] : gcBehaviours)
                        {
                            if (engine->RegisterObjectBehaviour(templateName.c_str(), behaviour, declaration,
                                                                 asFUNCTION(NativeApiStub), asCALL_GENERIC) < 0)
                                return registrationFailure("register template GC behaviour", type.sourcePath, type.line, declaration);
                        }
                        if (engine->RegisterObjectBehaviour(templateName.c_str(), asBEHAVE_RELEASEREFS,
                                                             "void f(int &in)", asFUNCTION(NativeApiStub),
                                                             asCALL_GENERIC) < 0)
                            return registrationFailure("register template GC behaviour", type.sourcePath, type.line,
                                                       "void f(int &in)");
                    }
                    if (type.name == "array" && !type.noHandle)
                    {
                        const std::string factory = templateName + "@ f(int &in)";
                        const std::string listFactory = templateName + "@ f(int &in, int &in) {repeat T}";
                        if (engine->RegisterObjectBehaviour(templateName.c_str(), asBEHAVE_FACTORY, factory.c_str(),
                                                             asFUNCTION(NativeApiStub), asCALL_GENERIC) < 0 ||
                            engine->RegisterObjectBehaviour(templateName.c_str(), asBEHAVE_LIST_FACTORY,
                                                             listFactory.c_str(), asFUNCTION(NativeApiStub),
                                                             asCALL_GENERIC) < 0)
                            return registrationFailure("register template factory", type.sourcePath, type.line, factory);
                    }
                }
            }
            engine->SetDefaultNamespace("");
            continue;
        }
        if (type.isInterface) nativeInterfaces.insert(type.nameSpace.empty() ? type.name : type.nameSpace + "::" + type.name);
        if (engine->SetDefaultNamespace(type.nameSpace.c_str()) < 0) continue;
        if (engine->GetTypeInfoByName(type.name.c_str())) { engine->SetDefaultNamespace(""); continue; }
        if (type.isEnum)
        {
            if (engine->RegisterEnum(type.name.c_str()) < 0)
                return registrationFailure("register enum", type.sourcePath, type.line, type.name);
            if (const auto reflectedValues = reflectedEnumValues.find(QualifiedTypeName(type)); reflectedValues != reflectedEnumValues.end())
            {
                for (const auto& [name, value] : reflectedValues->second)
                {
                    if (engine->RegisterEnumValue(type.name.c_str(), name.c_str(), value) < 0)
                        return registrationFailure("register enum value", type.sourcePath, type.line, name);
                }
            }
            else
            {
                int nextValue = 0;
                for (const auto& entry : SplitParameters(*engine, type.body, false))
                {
                    const auto declaration = Trim(entry);
                    if (declaration.empty())
                        continue;
                    const auto equals = declaration.find('=');
                    const auto name = Trim(declaration.substr(0, equals));
                    if (name.empty())
                        continue;
                    int value = nextValue;
                    if (equals != std::string::npos)
                    {
                        const auto explicitValue = Trim(declaration.substr(equals + 1));
                        const auto parsed = std::from_chars(explicitValue.data(),
                                                            explicitValue.data() + explicitValue.size(), value);
                        if (parsed.ec != std::errc{} || parsed.ptr != explicitValue.data() + explicitValue.size())
                            value = nextValue;
                    }
                    if (engine->RegisterEnumValue(type.name.c_str(), name.c_str(), value) < 0)
                        return registrationFailure("register enum value", type.sourcePath, type.line, declaration);
                    nextValue = value + 1;
                }
            }
        }
        else if (type.isInterface)
        {
            if (engine->RegisterInterface(type.name.c_str()) >= 0)
            {
                for (const auto& declaration : SplitMemberDeclarations(*engine, type))
                {
                    if (declaration.find('(') != std::string::npos && declaration.find(')') != std::string::npos)
                    {
                        if (engine->RegisterInterfaceMethod(type.name.c_str(), declaration.c_str()) < 0)
                            return registrationFailure("register interface method", type.sourcePath, type.line, declaration);
                    }
                }
            }
            else
                return registrationFailure("register interface", type.sourcePath, type.line, type.name);
        }
        else
        {
            const auto flags = type.isValue
                ? (asOBJ_VALUE | asOBJ_APP_CLASS | asOBJ_APP_CLASS_ALLINTS | (type.isPod ? asOBJ_POD : 0))
                : (asOBJ_REF | (type.noHandle ? asOBJ_NOHANDLE : asOBJ_NOCOUNT));
            if (const int typeResult = engine->RegisterObjectType(type.name.c_str(), type.isValue ? 1 : 0, flags); typeResult < 0)
                return registrationFailure("register object type", type.sourcePath, type.line, type.name);
            if (!type.isValue && !type.noHandle)
                newlyRegisteredReferenceTypes.push_back(&type);
            if (type.isValue && !type.isPod)
            {
                if (engine->RegisterObjectBehaviour(type.name.c_str(), asBEHAVE_CONSTRUCT, "void f()",
                                                     asFUNCTION(NativeValueConstruct), asCALL_CDECL_OBJLAST) < 0)
                    return registrationFailure("register value constructor", type.sourcePath, type.line, type.name);
                if (engine->RegisterObjectBehaviour(type.name.c_str(), asBEHAVE_DESTRUCT, "void f()",
                                                     asFUNCTION(NativeValueDestruct), asCALL_CDECL_OBJLAST) < 0)
                    return registrationFailure("register value destructor", type.sourcePath, type.line, type.name);
            }
            if (type.isString &&
                engine->RegisterStringFactory(type.name.c_str(), &genericStringFactory) < 0)
                return registrationFailure("register string factory", type.sourcePath, type.line, type.name);
        }
        engine->SetDefaultNamespace("");
    }
    for (const auto& type : types)
    {
        if (!type.isTemplate)
            continue;
        if (engine->SetDefaultNamespace(type.nameSpace.c_str()) < 0)
            continue;
        const auto templateName = type.name + type.templateArguments;
        for (const auto& declaration : SplitMemberDeclarations(*engine, type))
        {
            if (declaration.find('(') == std::string::npos ||
                declaration.find(')') == std::string::npos)
                continue;
            const auto behavior = RegisterTypeBehavior(engine, type, templateName, declaration, true);
            if (behavior.handled)
            {
                if (behavior.result < 0)
                    return registrationFailure(behavior.failureOperation, type.sourcePath, type.line, declaration);
            }
            else if (!HasUnregisteredTemplateType(engine, declaration, templateName) &&
                     engine->RegisterObjectMethod(templateName.c_str(), declaration.c_str(),
                                                   asFUNCTION(NativeApiStub), asCALL_GENERIC) < 0)
            {
                return registrationFailure("register template method", type.sourcePath, type.line, declaration);
            }
        }
        engine->SetDefaultNamespace("");
    }
    for (const auto& entry : funcdefs)
    {
        const auto& nameSpace = entry.nameSpace;
        const auto& declaration = entry.declaration;
        if (engine->SetDefaultNamespace(nameSpace.c_str()) < 0) continue;
        const auto open = declaration.find('(');
        const auto prefix = open == std::string::npos ? std::string{} : Trim(declaration.substr(0, open));
        const auto separator = prefix.find_last_of(" \t");
        const auto name = prefix.substr(separator == std::string::npos ? 0 : separator + 1);
        if (!name.empty() && declaration.find('<') == std::string::npos && declaration.find('>') == std::string::npos && !engine->GetTypeInfoByName(name.c_str()))
        {
            if (engine->RegisterFuncdef(declaration.c_str()) < 0)
                return registrationFailure("register funcdef", entry.sourcePath, entry.line, declaration);
        }
        engine->SetDefaultNamespace("");
    }
    for (const auto& type : types)
    {
        if (type.isTemplate || type.isInterface || type.isEnum)
            continue;
        if (engine->SetDefaultNamespace(type.nameSpace.c_str()) < 0)
            continue;
        if (!engine->GetTypeInfoByName(type.name.c_str()))
        {
            engine->SetDefaultNamespace("");
            continue;
        }
        if (type.isString)
        {
            const auto assignment = type.name + " &opAssign(const " + type.name + " &in)";
            const auto typeInfo = engine->GetTypeInfoByName(type.name.c_str());
            if (!typeInfo->GetMethodByDecl(assignment.c_str()) &&
                engine->RegisterObjectMethod(type.name.c_str(), assignment.c_str(),
                                              asFUNCTION(NativeApiStub), asCALL_GENERIC) < 0)
                return registrationFailure("register string assignment", type.sourcePath, type.line, assignment);
        }
        for (const auto& declaration : SplitMemberDeclarations(*engine, type))
        {
            if (declaration.find('(') == std::string::npos ||
                declaration.find(')') == std::string::npos)
            {
                const auto separator = declaration.find_last_of(" \t");
                if (separator == std::string::npos)
                    continue;
                const auto propertyType = Trim(declaration.substr(0, separator));
                if (engine->GetTypeIdByDecl(propertyType.c_str()) < 0)
                    continue;
                const int propertyResult = engine->RegisterObjectProperty(
                    type.name.c_str(), declaration.c_str(), 0);
                if (propertyResult == asALREADY_REGISTERED)
                    scriptingEngine.ClearMessages();
                else if (propertyResult < 0)
                    return registrationFailure("register object property", type.sourcePath, type.line, declaration);
                continue;
            }

            const auto behavior = RegisterTypeBehavior(engine, type, type.name, declaration, false);
            if (behavior.handled)
            {
                if (behavior.result == asALREADY_REGISTERED && behavior.allowAlreadyRegistered)
                    scriptingEngine.ClearMessages();
                else if (behavior.result < 0)
                    return registrationFailure(behavior.failureOperation, type.sourcePath, type.line, declaration);
                continue;
            }
            if (HasUnsupportedReferenceValue(engine, declaration))
                continue;
            const auto typeInfo = engine->GetTypeInfoByName(type.name.c_str());
            if (!typeInfo->GetMethodByDecl(declaration.c_str()) &&
                engine->RegisterObjectMethod(type.name.c_str(), declaration.c_str(),
                                              asFUNCTION(NativeApiStub), asCALL_GENERIC) < 0)
                return registrationFailure("register object method", type.sourcePath, type.line, declaration);
        }
        engine->SetDefaultNamespace("");
    }
    for (const auto* type : newlyRegisteredReferenceTypes)
    {
        if (engine->SetDefaultNamespace(type->nameSpace.c_str()) < 0)
            continue;
        const auto typeInfo = engine->GetTypeInfoByName(type->name.c_str());
        if (typeInfo && !HasZeroArgumentFactory(*typeInfo))
        {
            const auto factory = type->name + "@ f()";
            if (engine->RegisterObjectBehaviour(type->name.c_str(), asBEHAVE_FACTORY,
                                                 factory.c_str(), asFUNCTION(NativeApiStub),
                                                 asCALL_GENERIC) < 0)
                return registrationFailure("register object factory", type->sourcePath, type->line, factory);
        }
        engine->SetDefaultNamespace("");
    }
    for (const auto& entry : globalProperties)
    {
        const auto& declaration = entry.declaration;
        const auto normalized = RemoveApiAttributes(declaration);
        if (normalized.empty())
            continue;
        if (engine->SetDefaultNamespace(entry.nameSpace.c_str()) < 0)
            continue;
        if (engine->GetGlobalPropertyIndexByDecl(normalized.c_str()) < 0)
        {
            const auto separator = normalized.find_last_of(" \t");
            if (separator == std::string::npos)
                return registrationFailure("parse global property", entry.sourcePath, entry.line, declaration);
            const auto propertyType = Trim(normalized.substr(0, separator));
            const int typeId = engine->GetTypeIdByDecl(propertyType.c_str());
            if (typeId < 0)
                return registrationFailure("resolve global property type", entry.sourcePath, entry.line, declaration);
            std::size_t storageSize = sizeof(void*);
            if (const auto typeInfo = engine->GetTypeInfoById(typeId))
                storageSize = std::max(storageSize, static_cast<std::size_t>(typeInfo->GetSize()));
            const int propertyResult = engine->RegisterGlobalProperty(
                normalized.c_str(), scriptingEngine.AllocateNativeApiPropertyStorage(storageSize));
            if (propertyResult < 0)
                return registrationFailure("register global property", entry.sourcePath, entry.line, declaration);
        }
        engine->SetDefaultNamespace("");
    }
    for (const auto& entry : globalFunctions)
    {
        const auto& nameSpace = entry.nameSpace;
        const auto& declaration = entry.declaration;
        const auto normalized = RemoveApiAttributes(declaration);
        if (normalized.empty()) continue;
        if (engine->SetDefaultNamespace(nameSpace.c_str()) < 0) continue;
        if (!HasUnsupportedReferenceValue(engine, normalized) &&
            !engine->GetGlobalFunctionByDecl(normalized.c_str()))
        {
            if (engine->RegisterGlobalFunction(normalized.c_str(), asFUNCTION(NativeApiStub), asCALL_GENERIC) < 0)
                return registrationFailure("register global function", entry.sourcePath, entry.line, normalized);
        }
        engine->SetDefaultNamespace("");
    }
    return {};
}

std::vector<SourceFile> CollectSources(const fs::path& root,
                                      const std::vector<std::string>& directories,
                                      const BuildContext& context,
                                      const bool includeExternalOverlays,
                                      const fs::path& excludedRoot = {})
{
    std::map<std::string, fs::path> unique;
    const auto sourceRoots = ResolveSourceRoots(root, directories);
    for (const auto& sourceRoot : sourceRoots)
    {
        CollectFilesFromRoot(unique, sourceRoot, false, IsScript,
                             [](const fs::path& relative) { return IsExcluded(relative); });
    }

    AddEligibleOverlays(context, unique, [&](const std::string&, const BuildContext::Overlay& overlay)
    {
        const fs::path path = overlay.path;
        if (!excludedRoot.empty() && IsInside(path, excludedRoot))
            return false;
        bool insideSourceRoot = false;
        bool excluded = false;
        for (const auto& sourceRoot : sourceRoots)
        {
            if (IsInside(path, sourceRoot))
            {
                insideSourceRoot = true;
                excluded = IsExcluded(path.lexically_relative(sourceRoot));
                break;
            }
        }
        if (excluded)
            return false;
        if (!insideSourceRoot && !includeExternalOverlays)
            return false;
        return IsScript(path);
    });

    return MaterializeSourceFiles(unique, context);
}

enum class SectionMaskingPolicy
{
    Preserve,
    MaskRegisteredDeclarations
};

int AddSourceSection(CScriptBuilder& builder, const fs::path& path, const std::string& source,
                     const asIScriptEngine& engine, const SectionMaskingPolicy maskingPolicy,
                     std::set<std::string>* seenProperties, bool* hasScriptContent = nullptr)
{
    std::string preparedSource = source;
    if (maskingPolicy == SectionMaskingPolicy::MaskRegisteredDeclarations)
    {
        auto declarationFacts = AnalyzeDeclarations(engine, source);
        preparedSource = MaskRegisteredExternalDeclarations(engine, source, declarationFacts);
        if (seenProperties)
            preparedSource = MaskRegisteredGlobalProperties(engine, source, *seenProperties, declarationFacts,
                                                            std::move(preparedSource));
    }
    if (hasScriptContent && std::ranges::any_of(preparedSource,
                                                [](const unsigned char character) { return !std::isspace(character); }))
        *hasScriptContent = true;

    const std::string sectionName = ToUtf8(path);
    return builder.AddSectionFromMemory(sectionName.c_str(), preparedSource.data(),
                                        static_cast<unsigned int>(preparedSource.size()), 0);
}

int ResolveInclude(const char* include, const char* from, CScriptBuilder* builder, void* userParam)
{
    if (!include || !builder || !userParam)
        return -1;
    const auto& context = *static_cast<BuildContext*>(userParam);
    fs::path includePath = FromUtf8(include);
    if (includePath.is_relative())
    {
        const fs::path sourcePath = from ? FromUtf8(from) : fs::path{};
        if (sourcePath.has_parent_path())
            includePath = sourcePath.parent_path() / includePath;
    }
    std::error_code error;
    includePath = fs::absolute(includePath, error).lexically_normal();
    if (error || (!context.overlays.contains(NormalizeKey(includePath)) &&
        (!fs::exists(includePath, error) || !fs::is_regular_file(includePath, error))))
    {
        if (context.diagnostics)
            context.diagnostics->push_back({from ? from : "", 1, 1, 1, std::string("Could not read included file: ") + include});
        return -1;
    }
    const std::string text = ReadSource(includePath, context);
    const int result = AddSourceSection(*builder, includePath, text, *context.scriptingEngine->engine,
                                        SectionMaskingPolicy::Preserve, nullptr);
    return result < 0 ? result : 0;
}

void AddDiagnostics(const AnalysisEngine& scriptingEngine, std::vector<Diagnostic>& diagnostics)
{
    for (const auto& message : scriptingEngine.messages)
    {
        const std::string text = message.message;
        if (message.type == asMSGTYPE_INFORMATION && text.find("missing") == std::string::npos)
            continue;
        if (message.section.empty() && text == "Nothing was built in the module")
            continue;
        fs::path path = message.section.c_str();
        if (path.empty())
            path = "<unknown>";
        const int severity = message.type == asMSGTYPE_ERROR ? 1 : 2;
        diagnostics.push_back({ToUtf8(path), std::max(1, message.row), std::max(1, message.col), severity, text});
    }
}

struct ModuleBuildResult
{
    asIScriptModule* module = nullptr;
    AnalysisModuleResult status;
};

ModuleBuildResult BuildModule(AnalysisEngine& scriptingEngine,
                              const std::string& moduleName,
                              const std::vector<SourceFile>& sources,
                              BuildContext& context,
                              std::vector<Diagnostic>& diagnostics,
                              std::vector<angelscript_lsp::compiler::AnalysisIR>& analysisModules,
                              TemporaryModuleSet& temporaryModules)
{
    ModuleBuildResult result;
    result.status.name = moduleName;
    for (const auto& source : sources)
        result.status.sources.push_back(ToUtf8(source.path));
    const auto diagnosticStart = diagnostics.size();
    const auto complete = [&](asIScriptModule* module)
    {
        result.module = module;
        result.status.success = module != nullptr;
        result.status.diagnosticCount = diagnostics.size() - diagnosticStart;
        for (std::size_t index = diagnosticStart; index < diagnostics.size(); ++index)
        {
            const auto& diagnostic = diagnostics[index];
            result.status.diagnostics.push_back(diagnostic.path + ":" + std::to_string(diagnostic.row) + ":" +
                                                std::to_string(diagnostic.column) + ": " + diagnostic.message);
        }
        if (!result.status.success && result.status.diagnostics.empty())
            result.status.diagnostics.emplace_back("AngelScript rejected the module build without emitting a diagnostic.");
        return std::move(result);
    };

    scriptingEngine.ClearMessages();
    CScriptBuilder builder;
    std::set<std::string> seenProperties;
    const int startResult = builder.StartNewModule(scriptingEngine.engine, moduleName.c_str());
    if (startResult < 0)
    {
        AddDiagnostics(scriptingEngine, diagnostics);
        diagnostics.push_back({moduleName, 1, 1, 1, "Could not create AngelScript module."});
        return complete(nullptr);
    }
    temporaryModules.Add(moduleName);
    builder.SetIncludeCallback(ResolveInclude, &context);
    bool sectionsAdded = true;
    bool hasScriptContent = false;
    angelscript_lsp::compiler::AnalysisIR moduleIr(moduleName);
    for (const auto& source : sources)
    {
        const std::string section = ToUtf8(source.path);
        moduleIr.AddSource(section, source.text);
        const int addResult = AddSourceSection(builder, source.path, source.text, *scriptingEngine.engine,
                                               SectionMaskingPolicy::MaskRegisteredDeclarations,
                                               &seenProperties, &hasScriptContent);
        if (addResult < 0)
            sectionsAdded = false;
    }
    if (sectionsAdded && !hasScriptContent)
    {
        analysisModules.push_back(std::move(moduleIr));
        return complete(scriptingEngine.engine->GetModule(moduleName.c_str(), asGM_ONLY_IF_EXISTS));
    }
    ConversionCaptureContext conversionContext{&moduleIr};
    asSImplicitConversionObserver observer{ShouldCaptureCompilerConversion, CaptureCompilerConversion,
                                           &conversionContext};
    int buildResult = asERROR;
    {
        asCScopedImplicitConversionObserver observerScope(&observer);
        buildResult = builder.BuildModule();
    }
    const auto diagnosticCountBefore = diagnostics.size();
    AddDiagnostics(scriptingEngine, diagnostics);
    if (!sectionsAdded || buildResult < 0)
    {
        if (buildResult < 0 && diagnostics.size() == diagnosticCountBefore)
        {
            const auto fallbackPath = sources.empty() ? moduleName : ToUtf8(sources.front().path);
            if (scriptingEngine.messages.empty())
                diagnostics.push_back({fallbackPath, 1, 1, 1,
                                       "AngelScript rejected the module build (return code " +
                                       std::to_string(buildResult) + ") without emitting a message."});
            else
            {
                for (const auto& message : scriptingEngine.messages)
                {
                    diagnostics.push_back({message.section.empty() ? fallbackPath : message.section,
                                           std::max(1, message.row), std::max(1, message.col), 1,
                                           "AngelScript rejected the module build (return code " +
                                           std::to_string(buildResult) + "): " + message.message});
                }
            }
        }
        return complete(nullptr);
    }
    asIScriptModule* module = scriptingEngine.engine->GetModule(moduleName.c_str(), asGM_ONLY_IF_EXISTS);
    if (module)
        analysisModules.push_back(std::move(moduleIr));
    return complete(module);
}

using AnalysisModule = AnalysisModuleRequest;

std::vector<AnalysisModuleResult> AnalyzeModules(
    AnalysisEngine& scriptingEngine, const fs::path& root, BuildContext& context,
    const std::vector<AnalysisModule>& modules, const std::set<std::string>& nativeInterfaces,
    std::vector<Diagnostic>& diagnostics, std::vector<ReflectedSymbol>& symbols,
    std::vector<angelscript_lsp::compiler::AnalysisIR>& analysisModules,
    TemporaryModuleSet& temporaryModules)
{
    std::vector<AnalysisModuleResult> moduleStatuses;
    std::map<std::string, bool> moduleSuccess;
    for (const auto& module : modules)
    {
        const auto failedDependency = std::ranges::find_if(module.dependencies,
                                                           [&](const std::string& dependency)
                                                           {
                                                               const auto result = moduleSuccess.find(dependency);
                                                               return result == moduleSuccess.end() || !result->second;
                                                           });
        if (failedDependency != module.dependencies.end())
        {
            moduleSuccess[module.name] = false;
            AnalysisModuleResult status;
            status.name = module.name;
            status.success = false;
            status.diagnostics.push_back("Module was not compiled because dependency '" +
                                         *failedDependency + "' failed or was not available.");
            moduleStatuses.push_back(std::move(status));
            continue;
        }
        const std::vector<SourceFile> sources = CollectSources(root, module.paths, context, false);
        const std::string temporaryName = MakeTemporaryModuleName(scriptingEngine.engine, "LspModule_");
        auto build = BuildModule(scriptingEngine, temporaryName, sources, context, diagnostics,
                                 analysisModules, temporaryModules);
        moduleSuccess[module.name] = build.module != nullptr;
        build.status.name = module.name;
        moduleStatuses.push_back(std::move(build.status));
        if (build.module)
            angelscript_lsp::reflection::ReflectModuleSymbols(build.module, nativeInterfaces, symbols);
    }

    std::set<std::string> diagnosticPaths;
    std::set<std::string> analyzedPaths;
    for (const auto& diagnostic : diagnostics)
        diagnosticPaths.insert(NormalizeKey(FromUtf8(diagnostic.path)));
    for (const auto& status : moduleStatuses)
        for (const auto& source : status.sources)
            analyzedPaths.insert(NormalizeKey(FromUtf8(source)));
    for (const auto& [key, overlay] : context.overlays)
    {
        if (!IsScript(overlay.path) || diagnosticPaths.contains(key) || analyzedPaths.contains(key))
            continue;
        const std::vector<SourceFile> source{{overlay.path, overlay.text}};
        const std::string temporaryName = MakeTemporaryModuleName(scriptingEngine.engine, "LspOpenDocument_");
        BuildModule(scriptingEngine, temporaryName, source, context, diagnostics, analysisModules,
                    temporaryModules);
    }
    return moduleStatuses;
}

void ReadStringArray(const jsonxx::Object& object, const char* field, std::vector<std::string>& values)
{
    auto parsed = analysis_json::ReadStringArray(object, field);
    values.insert(values.end(), std::make_move_iterator(parsed.begin()), std::make_move_iterator(parsed.end()));
}

bool ReadProjectConfiguration(const std::string& projectFile,
                              const fs::path& root,
                              jsonxx::Object& manifest)
{
    const std::array<std::string, 4> candidates{
        projectFile, ".asworkspace", ".asproject", "angelscript.workspace.json"
    };
    for (const auto& candidate : candidates)
    {
        if (candidate.empty())
            continue;
        const fs::path path = root / FromUtf8(candidate);
        if (const std::string text = ReadFile(path); text.empty() || !manifest.parse(text))
            continue;
        return true;
    }
    return false;
}

std::vector<AnalysisModule> ReadModules(const AnalysisRequest& request,
                                        const jsonxx::Object& manifest)
{
    std::vector<AnalysisModule> modules;
    modules.reserve(request.modules.size());
    for (const auto& requested : request.modules)
        modules.push_back({requested.name, requested.paths, requested.dependencies});
    if (modules.empty() && manifest.has<jsonxx::Array>("modules") &&
        !manifest.get<jsonxx::Array>("modules").empty())
    {
        const auto& configured = manifest.get<jsonxx::Array>("modules");
        for (unsigned int index = 0; index < configured.size(); ++index)
        {
            AnalysisModule module;
            if (!analysis_json::ReadModule(configured.get<jsonxx::Value>(index), true, module))
                continue;
            if (module.paths.empty())
                continue;
            modules.push_back(std::move(module));
        }
    }
    if (modules.empty())
    {
        // Without a project manifest there is no reliable way to infer an
        // engine-specific module graph. Treat the workspace as one module so
        // the worker remains usable from any directory on the filesystem.
        modules = {
            {"workspace", {"."}, {}}
        };
    }

    std::map<std::string, std::size_t> indexByName;
    for (std::size_t index = 0; index < modules.size(); ++index)
    {
        if (!indexByName.emplace(modules[index].name, index).second)
            throw std::runtime_error("AngelScript module names must be unique: " + modules[index].name);
    }

    std::vector<AnalysisModule> sorted;
    std::vector emitted(modules.size(), false);
    while (sorted.size() < modules.size())
    {
        bool progress = false;
        for (std::size_t index = 0; index < modules.size(); ++index)
        {
            if (emitted[index])
                continue;
            bool ready = true;
            for (const auto& dependency : modules[index].dependencies)
            {
                const auto found = indexByName.find(dependency);
                if (found == indexByName.end())
                    throw std::runtime_error("Unknown AngelScript module dependency '" + dependency + "' in module '" + modules[index].name + "'.");
                if (!emitted[found->second])
                    ready = false;
            }
            if (ready)
            {
                emitted[index] = true;
                sorted.push_back(modules[index]);
                progress = true;
            }
        }
        if (!progress)
            throw std::runtime_error("AngelScript module dependencies contain a cycle.");
    }
    return sorted;
}

AnalysisResult Analyze(const AnalysisRequest& request, AnalysisEngine* scriptingEngine)
{
    if (!scriptingEngine || !scriptingEngine->engine)
        throw std::runtime_error("The standalone AngelScript analysis engine is unavailable.");

    fs::path root = request.root.empty() ? fs::path(".") : FromUtf8(request.root);
    std::error_code error;
    root = fs::absolute(root, error).lexically_normal();
    if (error)
        root = fs::current_path();

    BuildContext context;
    for (const auto& document : request.openDocuments)
    {
        const fs::path path = fs::absolute(FromUtf8(document.path), error).lexically_normal();
        if (error)
        {
            error.clear();
            continue;
        }
        context.overlays[NormalizeKey(path)] = {path, document.text};
    }
    std::vector<std::string> apiDirectories = request.apiDirectoriesProvided
        ? request.apiDirectories : request.defaultApiDirectories;
    jsonxx::Object projectManifest;
    const bool hasProjectConfiguration = ReadProjectConfiguration(request.projectFile, root, projectManifest);
    if ((!request.apiDirectoriesProvided || request.apiDirectories.empty()) && hasProjectConfiguration &&
        projectManifest.has<jsonxx::Array>("apiDirectories"))
    {
        apiDirectories.clear();
        ReadStringArray(projectManifest, "apiDirectories", apiDirectories);
    }
    const std::vector<AnalysisModule> modules = ReadModules(request, projectManifest);
    std::vector<AnalysisModuleResult> moduleStatuses;

    std::vector<Diagnostic> diagnostics;
    std::vector<ReflectedSymbol> symbols;
    std::vector<angelscript_lsp::compiler::AnalysisIR> analysisModules;
    context.diagnostics = &diagnostics;
    const auto nativeApiSources = CollectNativeApiSources(*scriptingEngine->engine, root, apiDirectories, context);
    {
        AnalysisEngineStateGuard engineState(*scriptingEngine);
        TemporaryModuleSet temporaryModules(scriptingEngine->engine);
        context.scriptingEngine = scriptingEngine;
        std::set<std::string> nativeInterfaces;
        const auto registrationContext = RegisterNativeApi(*scriptingEngine, nativeApiSources, nativeInterfaces);
        if (!registrationContext.empty() || !scriptingEngine->messages.empty())
        {
            const std::string detail = scriptingEngine->messages.empty()
                ? "AngelScript rejected the registration operation without emitting a message."
                : (scriptingEngine->messages.front().message.empty()
                    ? "AngelScript rejected a native API declaration."
                    : scriptingEngine->messages.front().message);
            std::ostringstream error;
            error << "Native API registration failed while registering " << nativeApiSources.size()
                  << " configured API file(s).";
            if (registrationContext.empty() && !nativeApiSources.empty())
                error << " First file: " << ToUtf8(nativeApiSources.front().source.path) << ".";
            if (!registrationContext.empty())
                error << ' ' << registrationContext << '.';
            error << " AngelScript reported: " << detail;
            AnalysisResult result;
            result.status = "error";
            result.error = error.str();
            return result;
        }
        // API declarations are also consumed by the worker's reflection/indexing
        // path. AngelScript can reject valid SDK declarations when their native
        // value/reference registration details are unavailable to the standalone
        // worker; those registration diagnostics must not be reported as script
        // errors for the user's workspace.
        scriptingEngine->messages.clear();
        AddDiagnostics(*scriptingEngine, diagnostics);
        angelscript_lsp::reflection::ReflectEngineSymbols(scriptingEngine->engine, nativeInterfaces, symbols);
        for (auto& symbol : symbols)
            symbol.nativeApi = true;
        moduleStatuses = AnalyzeModules(*scriptingEngine, root, context, modules, nativeInterfaces, diagnostics,
                                        symbols, analysisModules, temporaryModules);
    }

    angelscript_lsp::reflection::SortAndUniqueSymbols(symbols);

    AnalysisResult result;
    std::set<std::string> seen;
    for (const auto& diagnostic : diagnostics)
    {
        const std::string key = diagnostic.path + "\n" + std::to_string(diagnostic.row) + "\n" + std::to_string(diagnostic.column) + "\n" + diagnostic.message;
        if (!seen.insert(key).second)
            continue;
        result.diagnostics.push_back({diagnostic.path, diagnostic.row, diagnostic.column,
                                      diagnostic.severity, diagnostic.message});
    }
    result.symbols = std::move(symbols);
    for (const auto& moduleIr : analysisModules)
    {
        for (const auto& operation : moduleIr.Operations())
        {
            if (operation.kind == angelscript_lsp::compiler::OperationKind::ImplicitConversion)
                result.conversions.push_back({operation.sourcePath, operation.byteOffset,
                                              operation.sourceType, operation.targetType});
        }
    }
    for (const auto& source : nativeApiSources)
        result.nativeApiFiles.push_back(ToUtf8(source.source.path));
    const bool modulesSucceeded = std::ranges::all_of(moduleStatuses,
                                                      [](const AnalysisModuleResult& module) { return module.success; });
    result.status = modulesSucceeded ? "ok" : "error";
    result.engineReady = true;
    if (!modulesSucceeded)
    {
        for (const auto& module : moduleStatuses)
        {
            if (module.success)
                continue;
            if (!result.error.empty())
                result.error += ' ';
            result.error += "Module '" + module.name + "' failed.";
            for (const auto& diagnostic : module.diagnostics)
                result.error += " " + diagnostic;
        }
    }
    result.modules = std::move(moduleStatuses);
    return result;
}
}

AnalysisResult AnalyzeAngelScriptRequest(const AnalysisRequest& request,
                                         AnalysisEngine* scriptingEngine)
{
    try
    {
        return Analyze(request, scriptingEngine);
    }
    catch (const std::exception& exception)
    {
        AnalysisResult result;
        result.status = "error";
        result.error = exception.what();
        return result;
    }
}
