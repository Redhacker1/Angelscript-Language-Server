#include <catch2/catch_test_macros.hpp>

#include "analysis.h"
#include "analysis_engine.h"
#include "analysis_json.h"
#include "lsp_document_store.h"
#include "lsp_protocol.h"
#include "lsp_server.h"
#include "lsp_symbol_index.h"
#include "path_utils.h"
#include "jsonxx.h"
#include "reflection_symbols.h"
#include "scoped_default_namespace.h"
#include "compiler/analysis_ir.h"
#include "compiler/conversion_classifier.h"
#include "compiler/parser_adapter.h"
#include "compiler/source_index.h"
#include "compiler/source_structure.h"
#include "features/document_symbols.h"
#include "features/folding_ranges.h"
#include "features/signature_help.h"
#include "features/selection_ranges.h"
#include "script_tokenizer.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
std::string Frame(const std::string& message)
{
    return "Content-Length: " + std::to_string(message.size()) + "\r\n\r\n" + message;
}

using JsonField = std::pair<std::string, jsonxx::Value>;

template <typename T>
jsonxx::Value JsonValue(const T& value)
{
    return jsonxx::Value(value);
}

jsonxx::Object JsonObject(std::initializer_list<JsonField> fields)
{
    jsonxx::Object object;
    for (const auto& [key, value] : fields) object.import(key, value);
    return object;
}

jsonxx::Array JsonArray(std::initializer_list<jsonxx::Value> values)
{
    jsonxx::Array array;
    for (const auto& value : values) array.append(value);
    return array;
}

jsonxx::Object JsonRpcRequest(const int id, const std::string& method, const jsonxx::Value& params)
{
    return JsonObject({
        {"jsonrpc", JsonValue("2.0")},
        {"id", JsonValue(id)},
        {"method", JsonValue(method)},
        {"params", params}
    });
}

jsonxx::Object JsonRpcNotification(const std::string& method, const jsonxx::Value& params)
{
    return JsonObject({
        {"jsonrpc", JsonValue("2.0")},
        {"method", JsonValue(method)},
        {"params", params}
    });
}

std::string Frame(const jsonxx::Object& message)
{
    return Frame(message.json());
}

TEST_CASE("JSON builders serialize strings, numbers, booleans, and nested values", "[json]")
{
    REQUIRE(analysis_json::JsonObjectBuilder()
                .String("key\"", "line\n\t")
                .Number("negative", -7)
                .Number("unsigned", 4294967295u)
                .Raw("nested", analysis_json::JsonObjectBuilder().Boolean("valid", true).Finish())
                .Finish() ==
            "{\"key\\\"\":\"line\\n\\t\",\"negative\":-7,\"unsigned\":4294967295,\"nested\":{\"valid\":true}}");

    REQUIRE(analysis_json::JsonArrayBuilder()
                .String("array\n")
                .Number(-1)
                .Boolean(false)
                .Raw(analysis_json::JsonObjectBuilder().Boolean("valid", false).Finish())
                .Finish() == "[\"array\\n\",-1,false,{\"valid\":false}]");

    AnalysisResult result;
    result.diagnostics.push_back({"path\"\n", -2, 4, 8, "message\\\t"});
    jsonxx::Object serializedResult;
    REQUIRE(serializedResult.parse(SerializeAnalysisResult(result)));
    const auto diagnostics = serializedResult.get<jsonxx::Array>("diagnostics");
    REQUIRE(diagnostics.size() == 1);
    const auto diagnostic = diagnostics.get<jsonxx::Object>(0);
    CHECK(diagnostic.get<jsonxx::String>("path") == "path\"\n");
    CHECK(diagnostic.get<jsonxx::Number>("row") == -2);
    CHECK(diagnostic.get<jsonxx::String>("message") == "message\\\t");
    CHECK(serializedResult.get<jsonxx::Array>("symbols").empty());
    CHECK(serializedResult.get<jsonxx::Array>("conversions").empty());
    CHECK(serializedResult.get<jsonxx::Array>("nativeApiFiles").empty());
    CHECK(serializedResult.get<jsonxx::Array>("modules").empty());
    CHECK(serializedResult.get<jsonxx::Boolean>("engineReady") == false);
}

TEST_CASE("Matching delimiter search respects bounds and validates cached matches", "[tokenizer]")
{
    const std::vector<script_tokenizer::Token> tokens{
        {"(", 0, 1}, {"(", 1, 2}, {")", 2, 3}, {")", 3, 4}};
    const std::vector<std::size_t> matchingDelimiters{3, 2, 1, 0};
    CHECK(script_tokenizer::FindMatchingDelimiter(tokens, 0, tokens.size(), "(", ")", &matchingDelimiters) == 3);
    CHECK(script_tokenizer::FindMatchingDelimiter(tokens, 0, 3, "(", ")", &matchingDelimiters) == 3);

    const std::vector<std::size_t> invalidMatchingDelimiters{1, 0, 3, 2};
    CHECK(script_tokenizer::FindMatchingDelimiter(tokens, 0, tokens.size(), "(", ")",
                                                  &invalidMatchingDelimiters) == 3);

    const std::vector<script_tokenizer::Token> incomplete{{"(", 0, 1}, {"(", 1, 2}, {")", 2, 3}};
    CHECK(script_tokenizer::FindMatchingDelimiter(incomplete, 0, incomplete.size(), "(", ")") ==
          incomplete.size());
}

class TestNamespaceContext
{
public:
    explicit TestNamespaceContext(std::string nameSpace) : nameSpace(std::move(nameSpace)) {}

    const char* GetDefaultNamespace() const { return nameSpace.c_str(); }

    int SetDefaultNamespace(const char* value)
    {
        if (value == failedNamespace)
            return -1;
        nameSpace = value;
        return 0;
    }

    std::string nameSpace;
    std::string failedNamespace;
};

TEST_CASE("Scoped default namespace restores the previous namespace", "[angelscript][namespace]")
{
    TestNamespaceContext context("outer");
    {
        angelscript_lsp::ScopedDefaultNamespace namespaceGuard(context, "inner");
        REQUIRE(namespaceGuard);
        CHECK(context.nameSpace == "inner");
    }
    CHECK(context.nameSpace == "outer");

    context.failedNamespace = "unavailable";
    {
        angelscript_lsp::ScopedDefaultNamespace namespaceGuard(context, context.failedNamespace);
        CHECK_FALSE(static_cast<bool>(namespaceGuard));
        CHECK(context.nameSpace == "outer");
    }
    CHECK(context.nameSpace == "outer");
}

TEST_CASE("AngelScript tokenizer ignores shared lookalikes in comments and strings", "[angelscript][tokenizer]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source = R"(// external shared int Imported(int value
string text = "escaped \" external shared int Imported(int value";
int my_external = 0;
external shared int Imported(int value);)";

    const auto tokens = script_tokenizer::Tokenize(*engine, source);
    CHECK(std::count_if(tokens.begin(), tokens.end(), [](const auto& token) { return token.text == "external"; }) == 1);
    const auto external = std::find_if(tokens.begin(), tokens.end(), [](const auto& token) { return token.text == "external"; });
    REQUIRE(external != tokens.end());
    CHECK(external->tokenClass == asTC_IDENTIFIER);
    REQUIRE(external + 1 != tokens.end());
    CHECK((external + 1)->text == "shared");
    CHECK((external + 1)->tokenClass == asTC_IDENTIFIER);
    engine->Release();
}

TEST_CASE("AngelScript tokenizer bounds malformed and incomplete input", "[angelscript][tokenizer]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source = std::string(1, '\x01') + "int value;\r\n/* unfinished comment";
    std::string masked;

    const auto emptyTokens = script_tokenizer::Tokenize(*engine, "", &masked);
    CHECK(emptyTokens.empty());
    CHECK(masked.empty());

    const auto tokens = script_tokenizer::Tokenize(*engine, source, &masked);
    CHECK(masked.size() == source.size());
    CHECK(masked.find("\r\n") != std::string::npos);
    CHECK(masked.find("unfinished comment") == std::string::npos);
    for (const auto& token : tokens)
    {
        CHECK(token.start < token.end);
        CHECK(token.end <= source.size());
        CHECK(token.text == source.substr(token.start, token.end - token.start));
    }
    engine->Release();
}

TEST_CASE("Token helpers locate starts and split nested comma lists", "[angelscript][tokenizer]")
{
    std::vector<script_tokenizer::Token> tokens{
        {"first", 0, 5}, {",", 5, 6}, {"call", 7, 11}, {"(", 11, 12},
        {"inner", 12, 17}, {",", 17, 18}, {"value", 19, 24}, {")", 24, 25},
        {",", 25, 26}, {"array", 27, 32}, {"<", 32, 33}, {"int", 33, 36},
        {",", 36, 37}, {"float", 38, 43}, {">", 43, 44}, {",", 44, 45},
        {"{", 46, 47}, {"left", 47, 51}, {",", 51, 52}, {"right", 53, 58},
        {"}", 58, 59}, {",", 59, 60}, {"last", 61, 65}
    };
    CHECK(script_tokenizer::LowerBoundByStart(tokens, 7)->text == "call");
    CHECK(script_tokenizer::LowerBoundByStart(tokens, 6)->text == "call");

    script_tokenizer::TopLevelCommaOptions options;
    options.parentheses = true;
    options.braces = true;
    options.angleBrackets = true;
    std::vector<std::size_t> commas;
    script_tokenizer::ForEachTopLevelComma(tokens, 0, tokens.size(), options,
                                           [&](const std::size_t comma) { commas.push_back(comma); });
    const std::vector<std::size_t> expectedCommas{1, 8, 15, 21};
    CHECK(commas == expectedCommas);

    const std::vector<script_tokenizer::Token> segmentTokens{
        {"first", 0, 5}, {",", 5, 6}, {",", 6, 7}, {"group", 7, 12}, {"(", 12, 13},
        {"inner", 13, 18}, {",", 18, 19}, {"value", 19, 24}, {")", 24, 25}, {",", 25, 26},
        {"last", 27, 31}
    };
    script_tokenizer::TopLevelSegmentOptions segmentOptions;
    std::vector<std::pair<std::size_t, std::size_t>> segments;
    std::vector<bool> hasSeparators;
    script_tokenizer::ForEachTopLevelSegment(segmentTokens, 0, segmentTokens.size(), ",", segmentOptions,
        [&](const std::size_t begin, const std::size_t end, const bool hasSeparator) {
            segments.emplace_back(begin, end);
            hasSeparators.push_back(hasSeparator);
        });
    const std::vector<std::pair<std::size_t, std::size_t>> expectedSegments{
        {0, 1}, {2, 2}, {3, 9}, {10, 11}
    };
    CHECK(segments == expectedSegments);
    CHECK(hasSeparators == std::vector<bool>{true, true, true, false});

    const std::vector<script_tokenizer::Token> unmatchedGroup{
        {"call", 0, 4}, {"(", 4, 5}, {"first", 5, 10}, {",", 10, 11}, {"second", 11, 17}
    };
    segmentOptions.parentheses = true;
    segmentOptions.skipMatchedGroups = true;
    segmentOptions.unmatchedGroupsAreTopLevel = true;
    std::vector<std::pair<std::size_t, std::size_t>> unmatchedSegments;
    script_tokenizer::ForEachTopLevelSegment(unmatchedGroup, 0, unmatchedGroup.size(), ",", segmentOptions,
        [&](const std::size_t begin, const std::size_t end, const bool) {
            unmatchedSegments.emplace_back(begin, end);
        });
    CHECK(unmatchedSegments == std::vector<std::pair<std::size_t, std::size_t>>{{0, 3}, {4, 5}});
    segmentOptions.unmatchedGroupsAreTopLevel = false;
    unmatchedSegments.clear();
    script_tokenizer::ForEachTopLevelSegment(unmatchedGroup, 0, unmatchedGroup.size(), ",", segmentOptions,
        [&](const std::size_t begin, const std::size_t end, const bool) {
            unmatchedSegments.emplace_back(begin, end);
        });
    CHECK(unmatchedSegments == std::vector<std::pair<std::size_t, std::size_t>>{{0, 5}});
}

TEST_CASE("Source structure segments template parameters and empty call arguments", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "void target(Foo<int, float> first, int second) {} void caller() { target(, second,); }";
    std::string masked;
    const auto tokens = script_tokenizer::Tokenize(*engine, source, &masked);
    const auto parsed = angelscript_lsp::source_structure::ParseTokens(source, tokens, {});
    REQUIRE(parsed.parsed);

    const auto* target = angelscript_lsp::source_structure::FindFunction(
        parsed, source.find("target"), "target");
    REQUIRE(target);
    std::vector<const angelscript_lsp::source_structure::Node*> parameters;
    for (const auto& child : target->children)
        if (child.kind == angelscript_lsp::source_structure::NodeKind::Variable)
            parameters.push_back(&child);
    REQUIRE(parameters.size() == 2);
    CHECK(parameters[0]->name == "first");
    CHECK(parameters[0]->type == "Foo<int, float>");
    CHECK(parameters[1]->name == "second");

    const auto callStart = source.find("target(", source.find("caller"));
    const auto calls = angelscript_lsp::source_structure::NodesOfKind(
        parsed, angelscript_lsp::source_structure::NodeKind::Call);
    const auto call = std::find_if(calls.begin(), calls.end(), [&](const auto* node) {
        return node->nameStart == callStart;
    });
    REQUIRE(call != calls.end());
    std::vector<const angelscript_lsp::source_structure::Node*> arguments;
    for (const auto& child : (*call)->children)
        if (child.kind == angelscript_lsp::source_structure::NodeKind::Argument)
            arguments.push_back(&child);
    REQUIRE(arguments.size() == 3);
    const auto firstComma = source.find(',', callStart);
    const auto trailingComma = source.find(",);", callStart);
    CHECK(arguments[0]->range.start == firstComma);
    CHECK(arguments[0]->range.end == firstComma);
    CHECK(source.substr(arguments[1]->range.start,
                        arguments[1]->range.end - arguments[1]->range.start) == "second");
    CHECK(arguments[2]->range.start == trailingComma + 1);
    CHECK(arguments[2]->range.end == trailingComma + 1);

    const std::string incompleteSource = "void caller() { broken(1, nested(2, 3";
    std::string incompleteMasked;
    const auto incompleteTokens = script_tokenizer::Tokenize(*engine, incompleteSource, &incompleteMasked);
    const auto incomplete = angelscript_lsp::source_structure::ParseTokens(incompleteSource, incompleteTokens, {});
    const auto incompleteCalls = angelscript_lsp::source_structure::NodesOfKind(
        incomplete, angelscript_lsp::source_structure::NodeKind::Call);
    const auto brokenCall = std::find_if(incompleteCalls.begin(), incompleteCalls.end(), [](const auto* node) {
        return node->name == "broken";
    });
    REQUIRE(brokenCall != incompleteCalls.end());
    CHECK(std::count_if((*brokenCall)->children.begin(), (*brokenCall)->children.end(), [](const auto& child) {
        return child.kind == angelscript_lsp::source_structure::NodeKind::Argument;
    }) == 3);
    engine->Release();
}

TEST_CASE("AngelScript parser adapter copies ranges and rejects errors", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "// 😀\r\n"
        "namespace Outer {\r\n"
        "namespace Inner {\r\n"
        "class Thing {\r\n"
        "void method(int value) { if (value > 0) { int local; } }\r\n"
        "}\r\n"
        "}\r\n"
        "}\r\n";
    const auto parsed = angelscript_lsp::parser_adapter::ParseDocument(*engine, source, "parser-adapter.as");
    REQUIRE(parsed.parsed);

    bool foundOuterNamespace = false;
    bool foundInnerNamespace = false;
    bool foundClass = false;
    bool foundFunction = false;
    std::function<void(const angelscript_lsp::parser_adapter::Node&)> verifyNodes = [&](const auto& node) {
        if (node.hasRange) {
            CHECK(node.range.start <= node.range.end);
            CHECK(node.range.end <= source.size());
        }
        foundOuterNamespace |= node.kind == angelscript_lsp::parser_adapter::NodeKind::Namespace &&
            node.hasRange && source.substr(node.range.start, node.range.end - node.range.start).find("Outer") != std::string::npos;
        foundInnerNamespace |= node.kind == angelscript_lsp::parser_adapter::NodeKind::Namespace &&
            node.hasRange && source.substr(node.range.start, node.range.end - node.range.start).find("Inner") != std::string::npos;
        foundClass |= node.kind == angelscript_lsp::parser_adapter::NodeKind::Class;
        foundFunction |= node.kind == angelscript_lsp::parser_adapter::NodeKind::Function && node.name == "method";
        for (const auto& child : node.children) verifyNodes(child);
    };
    for (const auto& root : parsed.roots) verifyNodes(root);
    CHECK(foundOuterNamespace);
    CHECK(foundInnerNamespace);
    CHECK(foundClass);
    CHECK(foundFunction);

    const auto methodName = source.find("method");
    const auto methodRange = angelscript_lsp::parser_adapter::FindFunctionRange(parsed, methodName, "method");
    REQUIRE(methodRange.has_value());
    CHECK(methodRange->start == source.find("void method"));
    CHECK(methodRange->end <= source.size());
    CHECK(source[methodRange->end - 1] == '}');

    const auto incomplete = angelscript_lsp::parser_adapter::ParseDocument(
        *engine, "namespace Outer {\r\nclass Thing {\r\nvoid unfinished() {\r\nint local;", "incomplete.as");
    CHECK_FALSE(incomplete.parsed);
    CHECK(angelscript_lsp::parser_adapter::FindFunctionRange(incomplete, 39, "unfinished") == std::nullopt);
    CHECK(angelscript_lsp::parser_adapter::FindFunctionRange(parsed, methodName, "method").has_value());
    engine->Release();
}

TEST_CASE("AngelScript source index shares UTF-16 positions and scope facts", "[angelscript][source-index]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source = "// 😀\r\nclass Outer { void method() { int value; } class Inner { } }\r\n";
    const auto index = angelscript_lsp::source_index::Build(
        *engine, source, {.parserMode = angelscript_lsp::source_index::ParserMode::None});

    const auto firstLineEnd = source.find("\r\n");
    const auto outerPosition = angelscript_lsp::source_index::PositionAt(index, source.find("class Outer"));
    CHECK(outerPosition.line == 1);
    CHECK(outerPosition.character == 0);
    CHECK(angelscript_lsp::source_index::OffsetAt(index, {0, 5}) == firstLineEnd);
    CHECK(angelscript_lsp::source_index::LineText(index, 0) == "// 😀");
    REQUIRE(index.typeScopes.size() == 2);
    const auto innerOffset = source.find("class Inner");
    const auto* enclosingType = angelscript_lsp::source_index::EnclosingTypeAt(index, innerOffset);
    REQUIRE(enclosingType);
    CHECK(enclosingType->name == "Outer");
    const auto methodBody = source.find("int value");
    const auto functionBody = std::find_if(index.functionNameTokens.begin(), index.functionNameTokens.end(),
        [&](const std::size_t nameToken) {
            return nameToken < index.tokens.size() && index.tokens[nameToken].text == "method";
        });
    REQUIRE(functionBody != index.functionNameTokens.end());
    CHECK(index.tokens[static_cast<std::size_t>(functionBody - index.functionNameTokens.begin())].start < methodBody);
    engine->Release();
}

TEST_CASE("AngelScript conversion classifier uses public reflection facts", "[angelscript][conversion]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    auto* module = engine->GetModule("conversion-classifier", asGM_ALWAYS_CREATE);
    REQUIRE(module);
    REQUIRE(module->AddScriptSection("conversion-classifier",
        "class Base {} class Derived : Base {} class Target {} "
        "class Source { Target opImplCast() const { return Target(); } }") >= 0);
    REQUIRE(module->Build() >= 0);

    const auto* baseType = module->GetTypeInfoByName("Base");
    const auto* derivedType = module->GetTypeInfoByName("Derived");
    const auto* targetType = module->GetTypeInfoByName("Target");
    const auto* sourceType = module->GetTypeInfoByName("Source");
    REQUIRE(baseType);
    REQUIRE(derivedType);
    REQUIRE(targetType);
    REQUIRE(sourceType);

    asSImplicitConversionFacts facts{};
    facts.sourceObjectType = derivedType;
    facts.targetObjectType = baseType;
    CHECK(angelscript_lsp::compiler::IsRelevantImplicitConversion(facts));

    facts.sourceObjectType = sourceType;
    facts.targetObjectType = targetType;
    facts.sourceObjectIsConst = true;
    CHECK(angelscript_lsp::compiler::IsRelevantImplicitConversion(facts));

    facts.sourceObjectType = nullptr;
    facts.targetObjectType = nullptr;
    facts.sourceObjectIsConst = false;
    facts.sourceIsMathType = true;
    facts.targetIsMathType = true;
    facts.sourceIsIntegerType = true;
    facts.sourceSizeInBytes = 8;
    facts.targetIsFloatType = true;
    facts.targetSizeInBytes = 4;
    facts.sourceIsConstant = false;
    CHECK(angelscript_lsp::compiler::IsRelevantImplicitConversion(facts));
    facts.sourceIsConstant = true;
    CHECK_FALSE(angelscript_lsp::compiler::IsRelevantImplicitConversion(facts));
    engine->Release();
}

TEST_CASE("Reflected script parameters reuse metadata after variable locals", "[angelscript][reflection]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    auto* module = engine->GetModule("reflection-parameters", asGM_ALWAYS_CREATE);
    REQUIRE(module);
    REQUIRE(module->AddScriptSection("reflection-parameters",
        "void inspect(int first, int, float third = 2.5f) { int local; }") >= 0);
    REQUIRE(module->Build() >= 0);

    const auto* function = module->GetFunctionByName("inspect");
    REQUIRE(function);
    int metadataTypeId = 0;
    asDWORD flags = 0;
    const char* metadataName = nullptr;
    const char* defaultArgument = nullptr;
    REQUIRE(function->GetParam(2, &metadataTypeId, &flags, &metadataName, &defaultArgument) >= 0);
    int localTypeId = 0;
    const char* localName = nullptr;
    REQUIRE(function->GetParam(2, &localTypeId, nullptr, &localName) >= 0);
    CHECK(localTypeId == metadataTypeId);
    REQUIRE(metadataName);
    REQUIRE(localName);
    CHECK(localName == std::string(metadataName));

    std::vector<angelscript_lsp::reflection::ReflectedSymbol> symbols;
    angelscript_lsp::reflection::AccessorPropertyIndex accessorPropertyIndex;
    angelscript_lsp::reflection::ReflectModuleSymbols(module, {}, symbols, accessorPropertyIndex);
    const auto symbol = std::ranges::find_if(symbols, [](const auto& candidate) {
        return candidate.name == "inspect";
    });
    REQUIRE(symbol != symbols.end());
    REQUIRE(symbol->parameters.size() == 3);
    CHECK(symbol->parameters[0].name == "first");
    CHECK(symbol->parameters[1].name.empty());
    CHECK(symbol->parameters[2].name == "third");
    CHECK(symbol->parameters[2].defaultArgument == (defaultArgument ? defaultArgument : ""));
    CHECK(symbol->parameters[2].flags == flags);
    const std::vector<std::pair<std::string, std::string>> expectedLocals{
        {"first", "int"}, {"third", "float"}, {"local", "int"},
        {"first", "int"}, {"third", "float"}};
    CHECK(symbol->locals == expectedLocals);
    engine->Release();
}

TEST_CASE("AngelScript parser adapter copies direct initialized declarations", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "int globalValue(1), siblingValue(2);\n"
        "class Holder { int field(3), siblingField(4); }\n"
        "void use() { int localValue; }\n";
    const auto parsed = angelscript_lsp::parser_adapter::ParseDocument(*engine, source, "declarations.as");
    REQUIRE(parsed.parsed);
    const auto variables = angelscript_lsp::source_structure::VariableDeclarations(parsed);
    REQUIRE(variables.size() == 4);
    for (const auto* variable: variables) {
        REQUIRE(variable != nullptr);
        CHECK(variable->kind == angelscript_lsp::source_structure::NodeKind::Variable);
        CHECK(variable->type == "int");
        REQUIRE(variable->hasDeclarationRange);
        CHECK(variable->declarationRange.start <= variable->nameStart);
        CHECK(variable->declarationRange.end > variable->range.end);
        CHECK(source[variable->declarationRange.end - 1] == ';');
        CHECK(variable->range.start == source.find(variable->name));
        CHECK(source.substr(variable->range.start, variable->range.end - variable->range.start) == variable->name);
    }
    CHECK(std::any_of(variables.begin(), variables.end(), [](const auto* variable) {
        return variable->name == "globalValue";
    }));
    CHECK(std::any_of(variables.begin(), variables.end(), [](const auto* variable) {
        return variable->name == "siblingValue";
    }));
    CHECK(std::any_of(variables.begin(), variables.end(), [](const auto* variable) {
        return variable->name == "field";
    }));
    CHECK(std::any_of(variables.begin(), variables.end(), [](const auto* variable) {
        return variable->name == "siblingField";
    }));

    const std::string incomplete = source + "void unfinished() { int local;";
    const auto failedParse = angelscript_lsp::parser_adapter::ParseDocument(*engine, incomplete, "incomplete-declarations.as");
    CHECK_FALSE(failedParse.parsed);
    std::string masked;
    const auto tokens = script_tokenizer::Tokenize(*engine, incomplete, &masked);
    const angelscript_lsp::source_structure::ParseRequest request{
        engine, incomplete, "incomplete-declarations.as", tokens, masked, {}};
    const angelscript_lsp::source_structure::TokenParser tokenParser;
    const angelscript_lsp::parser_adapter::EngineParser engineParser;
    const auto fallback = angelscript_lsp::source_structure::ParseWithFallback(request, engineParser, tokenParser);
    CHECK(fallback.tolerant);
    CHECK(angelscript_lsp::source_structure::VariableDeclarations(fallback).size() == 4);
    engine->Release();
}

TEST_CASE("AngelScript structure parsers distinguish complete declarations and functions", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "// \xF0\x9F\x98\x80\r\n"
        "namespace Pack { const Foo@[] objects; interface Api { int prototype(int argument); } "
        "int low = call(1, 2), high = 5; void body() { int local; } }\r\n";
    std::string masked;
    const auto tokens = script_tokenizer::Tokenize(*engine, source, &masked);
    const angelscript_lsp::source_structure::ParseRequest request{engine, source, "scopes.as", tokens, masked, {}};
    const angelscript_lsp::source_structure::TokenParser tokenParser;
    const angelscript_lsp::parser_adapter::EngineParser engineParser;
    for (const auto* parser: std::vector<const angelscript_lsp::source_structure::Parser*>{&tokenParser, &engineParser}) {
        const auto parsed = parser->Parse(request);
        REQUIRE(parsed.parsed);
        const auto variables = angelscript_lsp::source_structure::VariableDeclarations(parsed);
        std::string variableNames;
        for (const auto* variable: variables) variableNames += variable->name + " ";
        INFO("tolerant=" << parsed.tolerant << " variables=" << variableNames);
        REQUIRE(variables.size() == 3);
        const auto find = [&](const std::string& name) -> const angelscript_lsp::source_structure::Node* {
            for (const auto* node: variables) if (node->name == name) return node;
            return nullptr;
        };
        const auto* objects = find("objects");
        REQUIRE(objects != nullptr);
        CHECK(objects->type == "const Foo@[]");
        REQUIRE(objects->hasDeclarationRange);
        CHECK(source.substr(objects->declarationRange.start,
                            objects->declarationRange.end - objects->declarationRange.start) == "const Foo@[] objects;");
        for (const auto* name: {"low", "high"}) {
            const auto* variable = find(name);
            REQUIRE(variable != nullptr);
            CHECK(variable->type == "int");
            REQUIRE(variable->hasDeclarationRange);
            CHECK(source.substr(variable->declarationRange.start,
                                variable->declarationRange.end - variable->declarationRange.start) ==
                  "int low = call(1, 2), high = 5;");
        }
        CHECK(find("prototype") == nullptr);
        CHECK(find("argument") == nullptr);
        CHECK(find("local") == nullptr);
    }
    engine->Release();
}

TEST_CASE("AngelScript tolerant parser recovers global and field declarations", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "// \xF0\x9F\x98\x80\r\n"
        "int first(1), second(make(2, 3));\r\n"
        "class Holder { int field(4), nextField(5); }\r\n"
        "void unfinished() { int local;";
    std::string masked;
    const auto tokens = script_tokenizer::Tokenize(*engine, source, &masked);
    const angelscript_lsp::source_structure::ParseRequest request{
        engine, source, "tolerant-declarations.as", tokens, masked, {}};
    const angelscript_lsp::source_structure::TokenParser tokenParser;
    const angelscript_lsp::parser_adapter::EngineParser engineParser;
    const auto parsed = angelscript_lsp::source_structure::ParseWithFallback(request, engineParser, tokenParser);
    REQUIRE(parsed.parsed);
    CHECK(parsed.tolerant);

    const auto variables = angelscript_lsp::source_structure::VariableDeclarations(parsed);
    REQUIRE(variables.size() == 4);
    std::set<std::string> names;
    for (const auto* variable: variables) {
        REQUIRE(variable != nullptr);
        CHECK(variable->type == "int");
        CHECK(variable->nameStart == variable->range.start);
        CHECK(source.substr(variable->range.start, variable->range.end - variable->range.start) == variable->name);
        names.insert(variable->name);
    }
    CHECK(names == std::set<std::string>{"first", "second", "field", "nextField"});

    const std::string malformed = "int empty = , phantom; int okay; void unfinished() {";
    std::string malformedMasked;
    const auto malformedTokens = script_tokenizer::Tokenize(*engine, malformed, &malformedMasked);
    const angelscript_lsp::source_structure::ParseRequest malformedRequest{
        engine, malformed, "malformed.as", malformedTokens, malformedMasked, {}};
    const auto recovered = tokenParser.Parse(malformedRequest);
    const auto recoveredVariables = angelscript_lsp::source_structure::VariableDeclarations(recovered);
    REQUIRE(recoveredVariables.size() == 1);
    CHECK(recoveredVariables.front()->name == "okay");
    engine->Release();
}

TEST_CASE("AngelScript source providers expose locals, scopes, calls and selections", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "void outer(int value) {\n"
        "  int local = 1;\n"
        "  local.member = 2;\n"
        "  if (value) { string inner; }\n"
        "  consume(local, outer(2));\n"
        "}\n";
    std::string masked;
    const auto tokens = script_tokenizer::Tokenize(*engine, source, &masked);
    const angelscript_lsp::source_structure::ParseRequest request{
        engine, source, "provider-locals.as", tokens, masked, {}};
    const angelscript_lsp::source_structure::TokenParser tokenParser;
    const auto tolerant = tokenParser.Parse(request);
    const auto engineFirst = angelscript_lsp::source_structure::ParseDocument(request);
    for (const auto* document : {&tolerant, &engineFirst}) {
        REQUIRE(document->parsed);
        const auto locals = angelscript_lsp::source_structure::LocalDeclarations(*document);
        const auto findLocal = [&](const std::string& name) -> const angelscript_lsp::source_structure::Node* {
            for (const auto* local : locals)
                if (local->name == name) return local;
            return nullptr;
        };
        const auto* parameter = findLocal("value");
        const auto* local = findLocal("local");
        const auto* inner = findLocal("inner");
        const auto* member = findLocal("member");
        CHECK(member == nullptr);
        REQUIRE(parameter != nullptr);
        REQUIRE(local != nullptr);
        REQUIRE(inner != nullptr);
        CHECK(angelscript_lsp::source_structure::IsParameter(*document, *parameter));
        CHECK_FALSE(angelscript_lsp::source_structure::IsParameter(*document, *local));
        CHECK_FALSE(angelscript_lsp::source_structure::IsParameter(*document, *inner));
        CHECK(parameter->ownerFunction == "outer");
        CHECK(local->ownerFunction == "outer");
        CHECK(inner->ownerFunction == "outer");
        CHECK(parameter->scopeRange.start == source.find('{'));
        CHECK(local->scopeRange.start <= local->nameStart);
        CHECK(inner->scopeRange.start > local->scopeRange.start);
        CHECK(inner->scopeRange.end <= local->scopeRange.end);
        CHECK(angelscript_lsp::source_structure::FunctionAt(*document, source.find("void outer")) == nullptr);
        const auto* enclosingFunction = angelscript_lsp::source_structure::FunctionAt(
            *document, source.find("consume(local"));
        REQUIRE(enclosingFunction != nullptr);
        CHECK(enclosingFunction->name == "outer");

        std::size_t activeArgument = 0;
        const auto outerCall = source.find("consume(");
        const auto* secondArgumentCall = angelscript_lsp::source_structure::FindCallAt(
            *document, source.find("outer(2)") + std::string("outer(").size(), &activeArgument);
        REQUIRE(secondArgumentCall != nullptr);
        CHECK(secondArgumentCall->name == "outer");
        CHECK(activeArgument == 0);
        const auto* consumeCall = angelscript_lsp::source_structure::FindCallAt(
            *document, outerCall + std::string("consume(local,").size(), &activeArgument);
        REQUIRE(consumeCall != nullptr);
        CHECK(consumeCall->name == "consume");
        CHECK(activeArgument == 1);
        const auto nestedCallEnd = source.find("outer(2)") + std::string("outer(2)").size();
        const auto* enclosingCall = angelscript_lsp::source_structure::FindCallAt(
            *document, nestedCallEnd, &activeArgument);
        REQUIRE(enclosingCall != nullptr);
        CHECK(enclosingCall->name == "consume");
        CHECK(activeArgument == 1);

        const auto folds = angelscript_lsp::source_structure::FoldableRanges(*document);
        CHECK_FALSE(folds.empty());
        const auto selections = angelscript_lsp::source_structure::SelectionRangesAt(
            *document, source.find("local =") + 1);
        CHECK(std::any_of(selections.begin(), selections.end(), [&](const auto& range) {
            return range.start == local->range.start && range.end == local->range.end;
        }));
    }

    const std::string scopedSource =
        "namespace Pack { class Holder { void method() {} } interface IThing { void method(); } }";
    std::string scopedMasked;
    const auto scopedTokens = script_tokenizer::Tokenize(*engine, scopedSource, &scopedMasked);
    const angelscript_lsp::source_structure::ParseRequest scopedRequest{
        engine, scopedSource, "provider-scopes.as", scopedTokens, scopedMasked, {}};
    const auto scopedTolerant = tokenParser.Parse(scopedRequest);
    const auto scopedEngineFirst = angelscript_lsp::source_structure::ParseDocument(scopedRequest);
    for (const auto* document : {&scopedTolerant, &scopedEngineFirst}) {
        for (const auto& expected : {
                 std::pair{angelscript_lsp::source_structure::NodeKind::Namespace, std::string("Pack")},
                 std::pair{angelscript_lsp::source_structure::NodeKind::Class, std::string("Holder")},
                 std::pair{angelscript_lsp::source_structure::NodeKind::Interface, std::string("IThing")}}) {
            const auto scopes = angelscript_lsp::source_structure::NodesOfKind(*document, expected.first);
            const auto found = std::find_if(scopes.begin(), scopes.end(), [&](const auto* scope) {
                return scope->hasName && scope->name == expected.second && scope->hasBodyRange;
            });
            REQUIRE(found != scopes.end());
            CHECK((*found)->range.start < (*found)->nameStart);
            CHECK((*found)->nameStart + (*found)->name.size() <= (*found)->range.end);
        }
    }

    const std::string incomplete = "void unfinished(int argument) { int completeLocal;";
    std::string incompleteMasked;
    const auto incompleteTokens = script_tokenizer::Tokenize(*engine, incomplete, &incompleteMasked);
    const angelscript_lsp::source_structure::ParseRequest incompleteRequest{
        engine, incomplete, "incomplete-provider.as", incompleteTokens, incompleteMasked, {}};
    const auto recovered = angelscript_lsp::source_structure::ParseDocument(incompleteRequest);
    const auto recoveredLocals = angelscript_lsp::source_structure::LocalDeclarations(recovered);
    CHECK(std::any_of(recoveredLocals.begin(), recoveredLocals.end(), [](const auto* local) {
        return local->name == "argument" || local->name == "completeLocal";
    }));
    engine->Release();
}

TEST_CASE("AngelScript source providers expose complete external declaration spans", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "external shared int Imported(int value);\n"
        "external shared int ImportedValue;\n";
    const auto tokens = script_tokenizer::Tokenize(*engine, source);
    const auto document = angelscript_lsp::source_structure::ParseTokens(source, tokens, {});
    REQUIRE(document.parsed);
    const auto* function = angelscript_lsp::source_structure::FindFunction(
        document, source.find("Imported("), "Imported");
    REQUIRE(function != nullptr);
    CHECK(function->range.start == source.find("external shared"));
    CHECK(source[function->range.end - 1] == ';');
    const auto variables = angelscript_lsp::source_structure::VariableDeclarations(document);
    REQUIRE(variables.size() == 1);
    REQUIRE(variables.front()->hasDeclarationRange);
    CHECK(variables.front()->declarationRange.start == source.find("external shared", source.find('\n')));
    CHECK(source[variables.front()->declarationRange.end - 1] == ';');
    engine->Release();
}

TEST_CASE("AngelScript parsers implement a shared structure interface", "[angelscript][parser]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source =
        "namespace Outer {\n"
        "class Thing {\n"
        "void method(int value) { if (value > 0) { int nested; } }\n"
        "}\n"
        "interface IThing {\n"
        "void declaration(float value);\n"
        "}\n"
        "}\n"
        "void overloaded(int value) { }\n"
        "void overloaded(float value) { }\n";
    std::string masked;
    const auto tokens = script_tokenizer::Tokenize(*engine, source, &masked);
    const angelscript_lsp::source_structure::ParseRequest request{
        engine, source, "shared-structure.as", tokens, masked, {}};
    const angelscript_lsp::source_structure::TokenParser tokenParser;
    const angelscript_lsp::parser_adapter::EngineParser engineParser;
    const auto tolerant = tokenParser.Parse(request);
    const auto parsed = engineParser.Parse(request);

    REQUIRE(angelscript_lsp::source_structure::IsUsable(tolerant, source.size()));
    REQUIRE(angelscript_lsp::source_structure::IsUsable(parsed, source.size()));
    CHECK(tolerant.tolerant);
    CHECK_FALSE(parsed.tolerant);

    const auto methodName = source.find("method");
    const auto* tolerantMethod = angelscript_lsp::source_structure::FindFunction(tolerant, methodName, "method");
    const auto* parsedMethod = angelscript_lsp::source_structure::FindFunction(parsed, methodName, "method");
    REQUIRE(tolerantMethod);
    REQUIRE(parsedMethod);
    CHECK(tolerantMethod->hasBodyRange);
    REQUIRE(parsedMethod->hasBodyRange);
    CHECK(source[parsedMethod->bodyRange.start - 1] == '{');
    CHECK(source[parsedMethod->bodyRange.end - 1] == '}');

    const auto declarationName = source.find("declaration");
    const auto* declaration = angelscript_lsp::source_structure::FindFunction(parsed, declarationName, "declaration");
    REQUIRE(declaration);
    REQUIRE(declaration->hasBodyRange);
    CHECK(declaration->bodyRange.start == declaration->bodyRange.end);

    const auto firstName = source.find("overloaded");
    const auto secondName = source.find("overloaded", firstName + 1);
    const auto* firstFunction = angelscript_lsp::source_structure::FindFunction(parsed, firstName, "overloaded");
    const auto* secondFunction = angelscript_lsp::source_structure::FindFunction(parsed, secondName, "overloaded");
    REQUIRE(firstFunction);
    REQUIRE(secondFunction);
    CHECK(firstFunction != secondFunction);
    CHECK(firstFunction->range.start == source.find("void overloaded"));
    CHECK(secondFunction->range.start == source.rfind("void ", secondName));

    struct CountingParser final : angelscript_lsp::source_structure::Parser {
        explicit CountingParser(angelscript_lsp::source_structure::Document value) : document(value) {}
        angelscript_lsp::source_structure::Document Parse(
            const angelscript_lsp::source_structure::ParseRequest&) const override {
            ++calls;
            return document;
        }
        angelscript_lsp::source_structure::Document document;
        mutable std::size_t calls = 0;
    };
    CountingParser successfulPrimary(parsed);
    CountingParser unusedFallback(tolerant);
    const auto selected = angelscript_lsp::source_structure::ParseWithFallback(
        request, successfulPrimary, unusedFallback);
    CHECK(angelscript_lsp::source_structure::FindFunction(selected, methodName, "method"));
    CHECK(successfulPrimary.calls == 1);
    CHECK(unusedFallback.calls == 0);

    const std::string incompleteSource = "void unfinished(int value) { string text = \"}\"; /* } */";
    std::string incompleteMasked;
    const auto incompleteTokens = script_tokenizer::Tokenize(*engine, incompleteSource, &incompleteMasked);
    const angelscript_lsp::source_structure::ParseRequest incompleteRequest{
        engine, incompleteSource, "incomplete-shared-structure.as", incompleteTokens, incompleteMasked, {}};
    const auto unfinishedName = incompleteSource.find("unfinished");
    const auto failedParse = engineParser.Parse(incompleteRequest);
    CHECK_FALSE(angelscript_lsp::source_structure::IsUsable(failedParse, incompleteSource.size()));
    const auto fallback = angelscript_lsp::source_structure::ParseWithFallback(
        incompleteRequest, engineParser, tokenParser);
    CHECK(fallback.tolerant);
    CHECK(angelscript_lsp::source_structure::IsUsable(fallback, incompleteSource.size()));
    const auto* unfinished = angelscript_lsp::source_structure::FindFunction(
        fallback, unfinishedName, "unfinished");
    REQUIRE(unfinished);
    CHECK(unfinished->range.end == incompleteSource.size());
    engine->Release();
}

TEST_CASE("AngelScript LSP analysis IR preserves sources and scopes operations by module", "[angelscript][lsp][ir]")
{
    using angelscript_lsp::compiler::AnalysisIR;

    std::string source = "alpha\r\n";
    source.append("\xF0\x9F\x98\x80");
    source += " beta\r\n";
    AnalysisIR firstModule("first");
    firstModule.AddSource("main.as", source);
    firstModule.AddImplicitConversion("main.as", 2, "int", "float");
    firstModule.AddImplicitConversion("main.as", 11, "Child", "Base");

    AnalysisIR secondModule("second");
    secondModule.AddSource("main.as", source);
    secondModule.AddImplicitConversion("main.as", 2, "int", "double");

    CHECK(firstModule.ModuleName() == "first");
    CHECK(firstModule.EmitSource("main.as").value() == source);
    CHECK_FALSE(firstModule.EmitSource("missing.as").has_value());

    const auto selected = firstModule.QueryOperations("main.as", 2, 12);
    REQUIRE(selected.size() == 2);
    CHECK(selected[0].sourceType == "int");
    CHECK(selected[0].targetType == "float");
    CHECK(selected[1].byteOffset == 11);

    const auto isolated = secondModule.QueryOperations("main.as", 0, source.size());
    REQUIRE(isolated.size() == 1);
    CHECK(isolated.front().targetType == "double");
    CHECK(firstModule.QueryOperations("main.as", 3, 10).empty());
}

std::string JsonEscape(const std::string& value)
{
    return analysis_json::EscapeString(value);
}

TEST_CASE("AngelScript analysis JSON helpers preserve module compatibility and escaping", "[angelscript][worker][analysis]")
{
    const std::string value = std::string("quote\" slash\\ control\x01\n") + "emoji \xF0\x9F\x98\x80";
    CHECK(analysis_json::EscapeString(value) == "quote\\\" slash\\\\ control\\u0001\\nemoji \xF0\x9F\x98\x80");
    CHECK(analysis_json::Quote(value) == "\"" + analysis_json::EscapeString(value) + "\"");

    const auto object = JsonObject({
        {"name", JsonValue("")},
        {"path", JsonValue("legacy")},
        {"paths", JsonValue(JsonArray({
            JsonValue(""), JsonValue("first"), JsonValue(7), JsonValue(jsonxx::Null{})
        }))},
        {"dependsOn", JsonValue(JsonArray({
            JsonValue("base"), JsonValue(false), JsonValue("common")
        }))}
    });
    const auto jsonModule = analysis_json::ReadModule(object, false);
    CHECK(jsonModule.name.empty());
    CHECK(jsonModule.paths == std::vector<std::string>{"", "first"});
    CHECK(jsonModule.dependencies == std::vector<std::string>{"base", "common"});

    const auto manifestModule = analysis_json::ReadModule(object, true);
    CHECK(manifestModule.name.empty());

    const auto pathFallback = JsonObject({{"path", JsonValue("legacy")}});
    CHECK(analysis_json::ReadModule(pathFallback, false).paths == std::vector<std::string>{"legacy"});
    CHECK(analysis_json::ReadModule(pathFallback, true).name == "legacy");

    const auto explicitEmptyPaths = JsonObject({
        {"path", JsonValue("legacy")},
        {"paths", JsonValue(JsonArray({}))}
    });
    CHECK(analysis_json::ReadModule(explicitEmptyPaths, true).paths.empty());
}

std::size_t Utf16Column(const std::string& text, std::size_t byteColumn)
{
    std::size_t units = 0;
    for (std::size_t i = 0; i < std::min(byteColumn, text.size()); ++i)
    {
        const auto ch = static_cast<unsigned char>(text[i]);
        if ((ch & 0xc0) == 0x80) continue;
        units += (ch & 0xf8) == 0xf0 ? 2 : 1;
    }
    return units;
}

jsonxx::Object FindResponse(const std::string& output, int id)
{
    std::istringstream input(output);
    std::string line;
    while (std::getline(input, line))
    {
        std::size_t length = 0;
        bool foundLength = false;
        do
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) break;
            const auto colon = line.find(':');
            if (colon != std::string::npos && line.substr(0, colon) == "Content-Length")
            {
                length = static_cast<std::size_t>(std::stoull(line.substr(colon + 1)));
                foundLength = true;
            }
        } while (std::getline(input, line));
        if (!foundLength) break;
        std::string payload(length, '\0');
        input.read(payload.data(), static_cast<std::streamsize>(length));
        jsonxx::Object message;
        REQUIRE(message.parse(payload));
        if (message.has<jsonxx::Number>("id") && static_cast<int>(message.get<jsonxx::Number>("id")) == id)
            return message;
    }
    return {};
}

struct SemanticToken
{
    std::size_t line;
    std::size_t character;
    std::size_t length;
    int type;
    int modifiers;
};

std::vector<SemanticToken> ReadSemanticTokens(const std::string& output, int id)
{
    const auto response = FindResponse(output, id);
    REQUIRE(response.has<jsonxx::Object>("result"));
    const auto result = response.get<jsonxx::Object>("result");
    REQUIRE(result.has<jsonxx::Array>("data"));
    const auto data = result.get<jsonxx::Array>("data");
    std::vector<SemanticToken> tokens;
    std::size_t line = 0;
    std::size_t character = 0;
    for (unsigned int index = 0; index + 4 < data.size(); index += 5)
    {
        const auto lineDelta = static_cast<std::size_t>(data.get<jsonxx::Number>(index));
        const auto characterDelta = static_cast<std::size_t>(data.get<jsonxx::Number>(index + 1));
        line += lineDelta;
        character = lineDelta == 0 ? character + characterDelta : characterDelta;
        tokens.push_back({line, character,
            static_cast<std::size_t>(data.get<jsonxx::Number>(index + 2)),
            static_cast<int>(data.get<jsonxx::Number>(index + 3)),
            static_cast<int>(data.get<jsonxx::Number>(index + 4))});
    }
    return tokens;
}

const SemanticToken* FindSemanticToken(const std::vector<SemanticToken>& tokens,
                                       std::size_t line, std::size_t character)
{
    const auto found = std::find_if(tokens.begin(), tokens.end(), [&](const SemanticToken& token)
    {
        return token.line == line && token.character == character;
    });
    return found == tokens.end() ? nullptr : &*found;
}

jsonxx::Array ResponseArray(const std::string& output, int id)
{
    const auto response = FindResponse(output, id);
    REQUIRE(response.has<jsonxx::Array>("result"));
    return response.get<jsonxx::Array>("result");
}

const jsonxx::Object* FindSymbol(const jsonxx::Array& symbols, const std::string& name)
{
    for (unsigned int index = 0; index < symbols.size(); ++index)
        if (symbols.has<jsonxx::Object>(index) && symbols.get<jsonxx::Object>(index).has<jsonxx::String>("name") &&
            symbols.get<jsonxx::Object>(index).get<jsonxx::String>("name") == name)
            return &symbols.get<jsonxx::Object>(index);
    return nullptr;
}

const jsonxx::Array& SymbolChildren(const jsonxx::Object& symbol)
{
    REQUIRE(symbol.has<jsonxx::Array>("children"));
    return symbol.get<jsonxx::Array>("children");
}

std::string FileUri(const std::filesystem::path& path)
{
    std::string value = path.generic_string();
#ifdef _WIN32
    if (value.size() >= 2 && value[1] == ':') value.insert(value.begin(), '/');
#else
    if (value.empty() || value.front() != '/') value.insert(value.begin(), '/');
#endif
    return "file://" + value;
}

std::filesystem::path UniqueTempPath(const std::string& prefix)
{
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() / (prefix + std::to_string(ticks));
}
}

TEST_CASE("AngelScript document store preserves overlays and invalidates source indexes", "[angelscript][document-store]")
{
    namespace document_store = angelscript_lsp::document_store;
    const auto root = UniqueTempPath("angelscript-document-store-test-");
    const auto path = root / "source.as";
    std::filesystem::create_directories(root);
    {
        std::ofstream source(path, std::ios::binary);
        source << "int fromDisk;";
    }

    document_store::Store store;
    int builds = 0;
    const document_store::Store::IndexBuilder build = [&](const std::string& source) {
        ++builds;
        auto index = std::make_shared<document_store::SourceIndex>();
        index->sourceText = source;
        return index;
    };

    const auto diskIndex = store.SourceIndexForPath(path.string(), build);
    REQUIRE(diskIndex);
    CHECK(diskIndex->sourceText == "int fromDisk;");
    CHECK(store.SourceIndexForPath(path.string(), build) == diskIndex);
    CHECK(builds == 1);

    auto& overlay = store["file:///source.as"];
    overlay.uri = "file:///source.as";
    overlay.path = path.string();
    overlay.text = "int fromBuffer;";
    const auto overlayIndex = store.SourceIndexForPath(path.string(), build);
    REQUIRE(overlayIndex);
    CHECK(overlayIndex->sourceText == "int fromBuffer;");
    CHECK(overlayIndex != diskIndex);

    overlay.text = "int editedBuffer;";
    ++overlay.revision;
    const auto editedIndex = store.SharedSourceIndex(overlay, build);
    REQUIRE(editedIndex);
    CHECK(editedIndex->sourceText == "int editedBuffer;");
    CHECK(editedIndex != overlayIndex);
    CHECK(builds == 3);

    store.erase(overlay.uri);
    CHECK(store.SourceIndexForPath(path.string(), build) == diskIndex);
    CHECK(builds == 3);
    {
        std::ofstream source(path, std::ios::binary | std::ios::trunc);
        source << "int changedOnDisk;";
    }
    const auto changedDiskIndex = store.SourceIndexForPath(path.string(), build);
    REQUIRE(changedDiskIndex);
    CHECK(changedDiskIndex != diskIndex);
    CHECK(changedDiskIndex->sourceText == "int changedOnDisk;");
    CHECK(builds == 4);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript symbol index preserves exact and substring ordering after rebuild", "[angelscript][symbol-index]")
{
    angelscript_lsp::symbol_index::Index index;
    index.Rebuild({"Foo", "foobar", "food", "Bar", "Foo"});

    CHECK((index.Candidates("Foo") == std::vector<std::size_t>{0, 4}));
    CHECK((index.Candidates("foo", true) == std::vector<std::size_t>{0, 1, 2, 4}));
    CHECK((index.Candidates("FOO", true) == std::vector<std::size_t>{0, 1, 2, 4}));

    index.Rebuild({"newName"});
    CHECK(index.Candidates("Foo").empty());
    CHECK((index.Candidates("new", true) == std::vector<std::size_t>{0}));
}

TEST_CASE("AngelScript indexed source features cover ranges and symbols", "[angelscript][features]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    SECTION("folding and selection")
    {
        const std::string source = "void run() {\n    int value = 1;\n}\n";
        const auto index = angelscript_lsp::source_index::Build(*engine, source);

        const auto folds = angelscript_lsp::features::folding_ranges::Compute(index);
        REQUIRE_FALSE(folds.empty());
        CHECK(folds.front().startLine < folds.front().endLine);

        const auto offset = source.find("value");
        const auto position = angelscript_lsp::source_index::PositionAt(index, offset);
        const auto selections = angelscript_lsp::features::selection_ranges::Compute(index, position);
        REQUIRE_FALSE(selections.empty());
        CHECK(selections.front().start.character <= position.character);
        CHECK(selections.front().end.character >= position.character);
    }

    SECTION("document symbol containers")
    {
        const std::string source = "namespace Outer { class Thing { void method() { int local; } } }\n";
        const auto index = angelscript_lsp::source_index::Build(*engine, source);
        const std::string path = "C:\\workspace\\main.as";
        AnalysisSymbol type;
        type.name = "Thing";
        type.kind = "class";
        type.path = path;
        type.row = 1;
        type.column = static_cast<int>(source.find("Thing") + 1);
        AnalysisSymbol method;
        method.name = "method";
        method.kind = "method";
        method.path = path;
        method.row = 1;
        method.column = static_cast<int>(source.find("method") + 1);
        AnalysisSymbol local;
        local.name = "local";
        local.kind = "global";
        local.path = path;
        local.row = 1;
        local.column = static_cast<int>(source.find("local") + 1);
        const std::vector<const AnalysisSymbol*> symbols{&type, &method, &local};

        const auto hierarchical = angelscript_lsp::features::document_symbols::Compute(
            index, path, "file:///workspace/main.as", symbols, true);
        CHECK(hierarchical.find("\"name\":\"Outer\"") != std::string::npos);
        CHECK(hierarchical.find("\"name\":\"Thing\"") != std::string::npos);
        CHECK(hierarchical.find("\"name\":\"method\"") != std::string::npos);
        CHECK(hierarchical.find("\"name\":\"local\"") != std::string::npos);
        CHECK(hierarchical.find("\"children\":[") != std::string::npos);

        const auto flat = angelscript_lsp::features::document_symbols::Compute(
            index, path, "file:///workspace/main.as", symbols, false);
        CHECK(flat.find("\"containerName\":\"Outer\"") != std::string::npos);
        CHECK(flat.find("\"containerName\":\"Thing\"") != std::string::npos);
        CHECK(flat.find("\"containerName\":\"method\"") != std::string::npos);
    }
    engine->Release();
}

TEST_CASE("AngelScript signature help handles nested and unresolved calls", "[angelscript][features]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source = "void caller() { target(1, nested(2, 3), 4); unknown(1, 2); }\n";
    const auto index = angelscript_lsp::source_index::Build(*engine, source);
    AnalysisSymbol target;
    target.name = "target";
    target.kind = "function";
    target.detail = "void target(int first, int second, int third)";
    AnalysisSymbol nested;
    nested.name = "nested";
    nested.kind = "function";
    nested.detail = "int nested(int left, int right)";
    const auto resolver = [&](const std::size_t tokenIndex, const std::size_t) {
        std::vector<const AnalysisSymbol*> result;
        if (index.tokens[tokenIndex].text == "target") result.push_back(&target);
        else if (index.tokens[tokenIndex].text == "nested") result.push_back(&nested);
        return result;
    };

    const auto outerOffset = source.find("4);");
    const auto outer = angelscript_lsp::features::signature_help::Compute(index, outerOffset, *engine, resolver);
    CHECK(outer.find("\"activeParameter\":2") != std::string::npos);
    CHECK(outer.find("\"label\":\"int third\"") != std::string::npos);

    const auto nestedOffset = source.find("3),");
    const auto nestedHelp = angelscript_lsp::features::signature_help::Compute(index, nestedOffset, *engine, resolver);
    CHECK(nestedHelp.find("\"activeParameter\":1") != std::string::npos);
    CHECK(nestedHelp.find("\"label\":\"int right\"") != std::string::npos);

    const auto unknownOffset = source.find("2);");
    CHECK(angelscript_lsp::features::signature_help::Compute(index, unknownOffset, *engine, resolver) == "null");
    engine->Release();
}

TEST_CASE("AngelScript LSP worker serves diagnostics and completion over stdio", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-cpp-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "int ccbNumber() { return 1; }\n"
        "float ccbFloatValue() { return 1.0f; }\n"
        "int ccbIntValue() { return 2; }\n"
        "void use() { float expected = ccb; ccbNumber(); }\n"
        "// ccbNumber\n";
    {
        std::ofstream sourceFile(sourcePath, std::ios::binary);
        sourceFile << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto textDocument = JsonObject({{"uri", JsonValue(uri)}});
    const auto positionParams = [&textDocument](const int line, const int character) {
        return JsonObject({
            {"textDocument", JsonValue(textDocument)},
            {"position", JsonValue(JsonObject({
                {"line", JsonValue(line)},
                {"character", JsonValue(character)}
            }))}
        });
    };
    const auto initializeParams = JsonObject({
        {"rootUri", JsonValue(FileUri(root))},
        {"capabilities", JsonValue(JsonObject({
            {"textDocument", JsonValue(JsonObject({
                {"documentSymbol", JsonValue(JsonObject({
                    {"hierarchicalDocumentSymbolSupport", JsonValue(true)}
                }))},
                {"hover", JsonValue(JsonObject({
                    {"contentFormat", JsonValue(JsonArray({
                        JsonValue("markdown"), JsonValue("plaintext")
                    }))}
                }))},
                {"completion", JsonValue(JsonObject({
                    {"completionItem", JsonValue(JsonObject({
                        {"documentationFormat", JsonValue(JsonArray({
                            JsonValue("markdown"), JsonValue("plaintext")
                        }))}
                    }))}
                }))}
            }))}
        }))},
        {"initializationOptions", JsonValue(JsonObject({
            {"apiDirectories", JsonValue(JsonArray({}))},
            {"modules", JsonValue(JsonArray({JsonValue(JsonObject({
                {"name", JsonValue("game")},
                {"path", JsonValue("scripts")}
            }))}))}
        }))}
    });
    std::ostringstream input;
    input << Frame(JsonRpcRequest(1, "initialize", JsonValue(initializeParams)));
    input << Frame(JsonRpcNotification("initialized", JsonValue(JsonObject({}))));
    const auto openedDocument = JsonObject({
        {"uri", JsonValue(uri)},
        {"languageId", JsonValue("angelscript")},
        {"version", JsonValue(1)},
        {"text", JsonValue(source)}
    });
    input << Frame(JsonRpcNotification("textDocument/didOpen", JsonValue(JsonObject({
        {"textDocument", JsonValue(openedDocument)}
    }))));
    input << Frame(JsonRpcRequest(2, "textDocument/completion", JsonValue(positionParams(3, 33))));
    input << Frame(JsonRpcRequest(3, "textDocument/hover", JsonValue(positionParams(0, 6))));
    input << Frame(JsonRpcRequest(4, "textDocument/definition", JsonValue(positionParams(0, 6))));
    input << Frame(JsonRpcRequest(5, "textDocument/documentSymbol", JsonValue(JsonObject({
        {"textDocument", JsonValue(textDocument)}
    }))));
    input << Frame(JsonRpcRequest(6, "workspace/symbol", JsonValue(JsonObject({
        {"query", JsonValue("ccb")}
    }))));
    input << Frame(JsonRpcRequest(8, "textDocument/signatureHelp", JsonValue(positionParams(3, 50))));
    input << Frame(JsonRpcRequest(9, "textDocument/references", JsonValue(positionParams(0, 6))));
    input << Frame(JsonRpcRequest(10, "textDocument/documentHighlight", JsonValue(positionParams(0, 6))));
    auto renameParams = positionParams(0, 6);
    renameParams.import("newName", JsonValue("renamedNumber"));
    input << Frame(JsonRpcRequest(11, "textDocument/rename", JsonValue(renameParams)));
    input << Frame(JsonRpcRequest(12, "textDocument/semanticTokens/full", JsonValue(JsonObject({
        {"textDocument", JsonValue(textDocument)}
    }))));
    input << Frame(JsonRpcRequest(13, "textDocument/documentHighlight", JsonValue(positionParams(4, 3))));
    input << Frame(JsonRpcRequest(7, "shutdown", JsonValue(jsonxx::Null{})));
    input << Frame(JsonRpcNotification("exit", JsonValue(JsonObject({}))));

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"completionProvider\"") != std::string::npos);
    REQUIRE(output.find("\"semanticTokensProvider\"") != std::string::npos);
    REQUIRE(output.find("\"id\":12,\"result\":{\"data\":[") != std::string::npos);
    REQUIRE(output.find(",2,") != std::string::npos);
    REQUIRE(output.find("\"signatureHelpProvider\"") != std::string::npos);
    REQUIRE(output.find("\"referencesProvider\":true") != std::string::npos);
    REQUIRE(output.find("\"renameProvider\":{\"prepareProvider\":true}") != std::string::npos);
    REQUIRE(output.find("\"method\":\"textDocument/publishDiagnostics\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"ccbFloatValue\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"ccbIntValue\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"ccbNumber\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"ccbFloatValue\"") < output.find("\"label\":\"ccbIntValue\"") );
    REQUIRE(output.find("```angelscript\\nint ccbNumber") != std::string::npos);
    REQUIRE(output.find("\"uri\":\"" + uri + "\",\"range\"") != std::string::npos);
    REQUIRE(output.find("\"name\":\"ccbNumber\"") != std::string::npos);
    REQUIRE(output.find("\"activeParameter\":0") != std::string::npos);
    REQUIRE(output.find("\"newText\":\"renamedNumber\"") != std::string::npos);
    REQUIRE(output.find("\"result\":null") != std::string::npos);
    CHECK(ResponseArray(output, 13).empty());

    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP document symbols form a source-ranged hierarchy", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-outline-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const std::string source =
        "// class FalsePositive { void nope() { } }\n"
        "namespace Outer {\n"
        "int rootValue;\n"
        "class Thing /* } { */ {\n"
        " int field;\n"
        " void /*😀*/ run() {\n"
        "  int local;\n"
        "  string literal = \"}\";\n"
        "  int afterLiteral;\n"
        " }\n"
        " void run(int amount) { int local; }\n"
        "}\n"
        "void top() { int local; }\n"
        "}\n";
    std::ostringstream input;
    const auto initializeParams = JsonObject({
        {"rootUri", JsonValue(FileUri(root))},
        {"capabilities", JsonValue(JsonObject({
            {"textDocument", JsonValue(JsonObject({
                {"documentSymbol", JsonValue(JsonObject({
                    {"hierarchicalDocumentSymbolSupport", JsonValue(true)}
                }))}
            }))}
        }))}
    });
    input << Frame(JsonRpcRequest(1, "initialize", JsonValue(initializeParams)));
    input << Frame(JsonRpcNotification("initialized", JsonValue(JsonObject({}))));
    const auto textDocument = JsonObject({
        {"uri", JsonValue(uri)},
        {"version", JsonValue(1)},
        {"text", JsonValue(source)}
    });
    input << Frame(JsonRpcNotification("textDocument/didOpen", JsonValue(JsonObject({
        {"textDocument", JsonValue(textDocument)}
    }))));
    input << Frame(JsonRpcRequest(2, "textDocument/documentSymbol", JsonValue(JsonObject({
        {"textDocument", JsonValue(JsonObject({{"uri", JsonValue(uri)}}))}
    }))));
    const std::string incomplete = "namespace Outer {\nclass Thing {\nvoid unfinished() {\nint local;";
    input << Frame(JsonRpcNotification("textDocument/didChange", JsonValue(JsonObject({
        {"textDocument", JsonValue(JsonObject({{"uri", JsonValue(uri)}, {"version", JsonValue(2)}}))},
        {"contentChanges", JsonValue(JsonArray({JsonValue(JsonObject({{"text", JsonValue(incomplete)}}))}))}
    }))));
    input << Frame(JsonRpcRequest(3, "textDocument/documentSymbol", JsonValue(JsonObject({
        {"textDocument", JsonValue(JsonObject({{"uri", JsonValue(uri)}}))}
    }))));
    input << Frame(JsonRpcRequest(6, "shutdown", JsonValue(jsonxx::Null{})));
    input << Frame(JsonRpcNotification("exit", JsonValue(JsonObject({}))));
    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    const auto symbols = ResponseArray(protocolOutput.str(), 2);
    const auto* outer = FindSymbol(symbols, "Outer");
    REQUIRE(outer != nullptr);
    REQUIRE(FindSymbol(symbols, "FalsePositive") == nullptr);
    const auto& outerChildren = SymbolChildren(*outer);
    REQUIRE(FindSymbol(outerChildren, "rootValue") != nullptr);
    const auto* thing = FindSymbol(outerChildren, "Thing");
    REQUIRE(thing != nullptr);
    const auto& thingChildren = SymbolChildren(*thing);
    REQUIRE(FindSymbol(thingChildren, "field") != nullptr);
    const jsonxx::Object* firstRun = nullptr;
    std::size_t runCount = 0;
    for (unsigned int index = 0; index < thingChildren.size(); ++index)
    {
        const auto& child = thingChildren.get<jsonxx::Object>(index);
        if (child.has<jsonxx::String>("name") && child.get<jsonxx::String>("name") == "run")
        {
            if (!firstRun) firstRun = &child;
            ++runCount;
        }
    }
    REQUIRE(runCount == 2);
    REQUIRE(firstRun != nullptr);
    const auto& runChildren = SymbolChildren(*firstRun);
    REQUIRE(FindSymbol(runChildren, "local") != nullptr);
    REQUIRE(FindSymbol(runChildren, "literal") != nullptr);
    REQUIRE(FindSymbol(runChildren, "afterLiteral") != nullptr);
    const auto& methodSelection = firstRun->get<jsonxx::Object>("selectionRange").get<jsonxx::Object>("start");
    const auto runOffset = source.find("run");
    const auto methodLineStart = source.rfind('\n', runOffset) + 1;
    const auto methodLineEnd = source.find('\n', runOffset);
    const auto methodLine = source.substr(methodLineStart, methodLineEnd - methodLineStart);
    REQUIRE(static_cast<std::size_t>(methodSelection.get<jsonxx::Number>("character")) ==
        Utf16Column(methodLine, methodLine.find("run")));
    const auto& methodRangeEnd = firstRun->get<jsonxx::Object>("range").get<jsonxx::Object>("end");
    REQUIRE(static_cast<int>(methodRangeEnd.get<jsonxx::Number>("line")) == 9);

    const auto incompleteSymbols = ResponseArray(protocolOutput.str(), 3);
    const auto* incompleteOuter = FindSymbol(incompleteSymbols, "Outer");
    REQUIRE(incompleteOuter != nullptr);
    const auto* incompleteThing = FindSymbol(SymbolChildren(*incompleteOuter), "Thing");
    REQUIRE(incompleteThing != nullptr);
    const auto* unfinished = FindSymbol(SymbolChildren(*incompleteThing), "unfinished");
    REQUIRE(unfinished != nullptr);
    const auto* incompleteLocal = FindSymbol(SymbolChildren(*unfinished), "local");
    REQUIRE(incompleteLocal != nullptr);
    const auto& incompleteEnd = unfinished->get<jsonxx::Object>("range").get<jsonxx::Object>("end");
    REQUIRE(static_cast<int>(incompleteEnd.get<jsonxx::Number>("line")) == 3);
    const auto& outerEnd = incompleteOuter->get<jsonxx::Object>("range").get<jsonxx::Object>("end");
    REQUIRE(static_cast<int>(outerEnd.get<jsonxx::Number>("line")) == 3);

    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP selection ranges preserve bounds", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-selection-range-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const auto emptyUri = FileUri(scripts / "empty.as");
    const std::string source =
        "// 😀 before accessor\r\n"
        "class SelectionFixture {\r\n"
        "    int stored;\r\n"
        "    int Value\r\n"
        "    {\r\n"
        "        get const\r\n"
        "        {\r\n"
        "            /*😀*/ return cast<const SelectionFixture@>(this).stored;\r\n"
        "        }\r\n"
        "        set\r\n"
        "        {\r\n"
        "            stored = cast<SelectionFixture@>(this).stored;\r\n"
        "        }\r\n"
        "    }\r\n"
        "}\r\n";
    const auto positionAt = [](const std::string& text, const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        const auto start = lineStart == std::string::npos ? 0 : lineStart + 1;
        const auto lineEnd = text.find('\n', start);
        const auto lineText = text.substr(start, lineEnd == std::string::npos ? std::string::npos : lineEnd - start);
        return std::pair<std::size_t, std::size_t>{line, Utf16Column(lineText, offset - start)};
    };

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        emptyUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"\"}}}");
    const auto getterOffset = source.find("stored", source.find("return cast<const SelectionFixture@>"));
    const auto setterOffset = source.find("stored = cast<SelectionFixture@>");
    const auto emojiOffset = source.find("😀");
    REQUIRE(getterOffset != std::string::npos);
    REQUIRE(setterOffset != std::string::npos);
    REQUIRE(emojiOffset != std::string::npos);
    const auto afterEmojiOffset = emojiOffset + std::string("😀").size();
    const auto getterPosition = positionAt(source, getterOffset);
    const auto setterPosition = positionAt(source, setterOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"positions\":[{\"line\":" + std::to_string(getterPosition.first) + ",\"character\":" +
        std::to_string(getterPosition.second) + "},{\"line\":" + std::to_string(setterPosition.first) +
        ",\"character\":" + std::to_string(setterPosition.second) + "}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"positions\":[]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        emptyUri + "\"},\"positions\":[{\"line\":0,\"character\":0}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"file:///missing.as\"},\"positions\":[{\"line\":0,\"character\":0}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"positions\":[{\"line\":999,\"character\":999}]}}");
    const auto afterEmojiPosition = positionAt(source, afterEmojiOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"positions\":[{\"line\":" + std::to_string(afterEmojiPosition.first) + ",\"character\":" +
        std::to_string(afterEmojiPosition.second) + "}]}}");
    const std::string updatedSource = "// updated\r\nvoid changed() { int replacement; }\r\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(updatedSource) + "\"}]}}");
    const auto replacementOffset = updatedSource.find("replacement");
    REQUIRE(replacementOffset != std::string::npos);
    const auto updatedPosition = positionAt(updatedSource, replacementOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/selectionRange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"positions\":[{\"line\":" + std::to_string(updatedPosition.first) + ",\"character\":" +
        std::to_string(updatedPosition.second) + "}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto selections = ResponseArray(output, 2);
    REQUIRE(selections.size() == 2);
    const auto readPosition = [](const jsonxx::Object& position)
    {
        return std::pair<int, int>{static_cast<int>(position.get<jsonxx::Number>("line")),
            static_cast<int>(position.get<jsonxx::Number>("character"))};
    };
    for (unsigned int index = 0; index < selections.size(); ++index)
    {
        const auto expectedPosition = index == 0 ? getterPosition : setterPosition;
        const auto& selection = selections.get<jsonxx::Object>(index);
        auto current = &selection;
        std::pair<int, int> childStart{};
        std::pair<int, int> childEnd{};
        std::pair<int, int> leafStart{};
        std::pair<int, int> leafEnd{};
        std::size_t depth = 0;
        while (current)
        {
            const auto& range = current->get<jsonxx::Object>("range");
            const auto start = readPosition(range.get<jsonxx::Object>("start"));
            const auto end = readPosition(range.get<jsonxx::Object>("end"));
            CHECK(start <= end);
            if (!depth)
            {
                leafStart = start;
                leafEnd = end;
            }
            if (depth)
            {
                CHECK(start <= childStart);
                CHECK(childEnd <= end);
            }
            childStart = start;
            childEnd = end;
            if (!current->has<jsonxx::Object>("parent")) break;
            ++depth;
            current = &current->get<jsonxx::Object>("parent");
        }
        CHECK(depth >= 2);
        const auto position = std::pair<int, int>{static_cast<int>(expectedPosition.first),
            static_cast<int>(expectedPosition.second)};
        CHECK(leafStart <= position);
        const auto containsPosition = position <= leafEnd;
        CHECK(containsPosition);
    }
    CHECK(ResponseArray(output, 3).empty());
    const auto emptyDocumentSelection = ResponseArray(output, 4);
    REQUIRE(emptyDocumentSelection.size() == 1);
    const auto emptyRange = emptyDocumentSelection.get<jsonxx::Object>(0).get<jsonxx::Object>("range");
    CHECK((readPosition(emptyRange.get<jsonxx::Object>("start")) == std::pair<int, int>{0, 0}));
    CHECK((readPosition(emptyRange.get<jsonxx::Object>("end")) == std::pair<int, int>{0, 0}));
    CHECK(ResponseArray(output, 5).empty());
    const auto clampedSelection = ResponseArray(output, 6);
    REQUIRE(clampedSelection.size() == 1);
    CHECK(clampedSelection.get<jsonxx::Object>(0).has<jsonxx::Object>("range"));
    const auto updatedSelection = ResponseArray(output, 7);
    REQUIRE(updatedSelection.size() == 1);
    const auto updatedRange = updatedSelection.get<jsonxx::Object>(0).get<jsonxx::Object>("range");
    CHECK(readPosition(updatedRange.get<jsonxx::Object>("start")).first == 1);
    CHECK(readPosition(updatedRange.get<jsonxx::Object>("end")).first == 1);
    const auto afterEmojiSelection = ResponseArray(output, 8);
    REQUIRE(afterEmojiSelection.size() == 1);
    const auto afterEmojiRange = afterEmojiSelection.get<jsonxx::Object>(0).get<jsonxx::Object>("range");
    constexpr auto utf16EmojiPosition = std::pair{0, 5};
    CHECK(readPosition(afterEmojiRange.get<jsonxx::Object>("start")) == utf16EmojiPosition);
    CHECK(readPosition(afterEmojiRange.get<jsonxx::Object>("end")) == utf16EmojiPosition);

    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP masking preserves tokens around literals and edits", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-tokenizer-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const std::string source =
        "// class CommentFalsePositive {}\n"
        "class BeforeLiteral {}\n"
        "string text = \"\"\"\n"
        "A \" class HeredocFalsePositive { void hidden() {} } AfterLiteral \" B\n"
        "\"\"\";\n"
        "uint64 separated = 1'000'000;\n"
        "string escaped = \"text \\\" class EscapedFalsePositive {}\";\n"
        "/*😀*/ class AfterLiteral { int visible; }\n"
        "void useAfter() { AfterLiteral instance; }\n";
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false},\"capabilities\":{\"textDocument\":{\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true}}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    const auto afterOffset = source.find("AfterLiteral", source.find("/*😀*/"));
    REQUIRE(afterOffset != std::string::npos);
    const auto afterLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + afterOffset, '\n'));
    const auto afterLineStart = source.rfind('\n', afterOffset) + 1;
    const auto afterLineEnd = source.find('\n', afterOffset);
    const auto afterLineText = source.substr(afterLineStart, afterLineEnd - afterLineStart);
    const auto afterCharacter = Utf16Column(afterLineText, afterLineText.find("AfterLiteral"));
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/references\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(afterLine) + ",\"character\":" +
        std::to_string(afterCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(afterLine) + ",\"character\":" +
        std::to_string(afterCharacter) + "},\"newName\":\"RenamedAfter\"}}");
    const auto incomplete = source + "/* unfinished comment";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(incomplete) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    const auto unfinishedString = source + "string unfinished = \"class StringFalsePositive {}";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(unfinishedString) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    for (const int responseId : {2, 5, 6})
    {
        const auto symbols = ResponseArray(protocolOutput.str(), responseId);
        REQUIRE(FindSymbol(symbols, "BeforeLiteral") != nullptr);
        REQUIRE(FindSymbol(symbols, "HeredocFalsePositive") == nullptr);
        REQUIRE(FindSymbol(symbols, "EscapedFalsePositive") == nullptr);
        REQUIRE(FindSymbol(symbols, "StringFalsePositive") == nullptr);
        const auto* afterLiteral = FindSymbol(symbols, "AfterLiteral");
        REQUIRE(afterLiteral != nullptr);
        REQUIRE(FindSymbol(SymbolChildren(*afterLiteral), "visible") != nullptr);
        REQUIRE(FindSymbol(symbols, "CommentFalsePositive") == nullptr);
        const auto& selection = afterLiteral->get<jsonxx::Object>("selectionRange").get<jsonxx::Object>("start");
        REQUIRE(static_cast<std::size_t>(selection.get<jsonxx::Number>("character")) ==
            afterCharacter);
    }
    const auto references = ResponseArray(protocolOutput.str(), 3);
    REQUIRE(references.size() == 2);
    const auto rename = FindResponse(protocolOutput.str(), 4).get<jsonxx::Object>("result");
    const auto changes = rename.get<jsonxx::Object>("changes").get<jsonxx::Array>(uri);
    REQUIRE(changes.size() == 2);
    for (unsigned int index = 0; index < changes.size(); ++index)
        REQUIRE(changes.get<jsonxx::Object>(index).get<jsonxx::String>("newText") == "RenamedAfter");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript engine parser improves declaration symbols with lexical fallback", "[angelscript][lsp][parser]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-parser-symbols-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const std::string source =
        "int normalGlobal;\n"
        "int globalValue(1), siblingValue(2);\n"
        "class Holder { int normalField; int field(3), siblingField(4); }\n"
        "void use() { int localValue; }\n";
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false},\"capabilities\":{\"textDocument\":{\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true}}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(source) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    const std::string incomplete =
        "int globalValue(1), siblingValue(2);\n"
        "class Holder { int field(3), siblingField(4); }\n"
        "void unfinished() { int localValue; siblingValue;";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(incomplete) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    constexpr auto usageColumn = std::string("void unfinished() { int localValue; ").size();
    for (const auto& [id, method]: std::vector<std::pair<int, std::string>>{
             {5, "completion"}, {6, "hover"}, {7, "definition"}}) {
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
            ",\"method\":\"textDocument/" + method + "\",\"params\":{\"textDocument\":{\"uri\":\"" + uri +
            "\"},\"position\":{\"line\":2,\"character\":" + std::to_string(usageColumn + 3) + "}}}");
    }
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    const auto completeSymbols = ResponseArray(protocolOutput.str(), 2);
    const auto* completeFunction = FindSymbol(completeSymbols, "use");
    REQUIRE(completeFunction != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*completeFunction), "localValue") != nullptr);
    REQUIRE(FindSymbol(completeSymbols, "Holder") != nullptr);
    const auto* holder = FindSymbol(completeSymbols, "Holder");
    REQUIRE(holder != nullptr);
    REQUIRE(FindSymbol(completeSymbols, "globalValue") != nullptr);
    REQUIRE(FindSymbol(completeSymbols, "siblingValue") != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*holder), "field") != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*holder), "siblingField") != nullptr);
    CHECK(FindSymbol(completeSymbols, "globalValue")->get<jsonxx::Number>("kind") == 13);
    CHECK(FindSymbol(SymbolChildren(*holder), "field")->get<jsonxx::Number>("kind") == 13);
    REQUIRE(FindSymbol(completeSymbols, "normalGlobal") != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*holder), "normalField") != nullptr);
    const auto& range = FindSymbol(completeSymbols, "siblingValue")->get<jsonxx::Object>("range");
    CHECK(range.get<jsonxx::Object>("start").get<jsonxx::Number>("line") == 1);
    CHECK(range.get<jsonxx::Object>("start").get<jsonxx::Number>("character") == 0);
    CHECK(range.get<jsonxx::Object>("end").get<jsonxx::Number>("character") ==
          std::string("int globalValue(1), siblingValue(2);").size());

    const auto incompleteSymbols = ResponseArray(protocolOutput.str(), 3);
    const auto* unfinished = FindSymbol(incompleteSymbols, "unfinished");
    REQUIRE(unfinished != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*unfinished), "localValue") != nullptr);
    REQUIRE(FindSymbol(incompleteSymbols, "siblingValue") != nullptr);
    const auto* incompleteHolder = FindSymbol(incompleteSymbols, "Holder");
    REQUIRE(incompleteHolder != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*incompleteHolder), "siblingField") != nullptr);
    const auto completion = FindResponse(protocolOutput.str(), 5).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool foundSibling = false;
    for (unsigned int index = 0; index < completion.size(); ++index)
        if (completion.has<jsonxx::Object>(index) && completion.get<jsonxx::Object>(index).has<jsonxx::String>("label") &&
            completion.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "siblingValue") foundSibling = true;
    CHECK(foundSibling);
    const auto hover = FindResponse(protocolOutput.str(), 6);
    REQUIRE(hover.has<jsonxx::Object>("result"));
    CHECK(hover.get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
          .get<jsonxx::String>("value").find("int siblingValue") != std::string::npos);
    const auto definition = ResponseArray(protocolOutput.str(), 7);
    REQUIRE(definition.size() == 1);
    const auto& definitionRange = definition.get<jsonxx::Object>(0).get<jsonxx::Object>("range");
    CHECK(definitionRange.get<jsonxx::Object>("start").get<jsonxx::Number>("line") == 0);
    CHECK(definitionRange.get<jsonxx::Object>("start").get<jsonxx::Number>("character") ==
          std::string("int globalValue(1), ").size());
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP does not treat numeric literal fragments as identifiers", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-numeric-token-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const std::string source = "int xFACE;\nvoid useNumber() { uint value = 0xFACE; }\n";
    const auto literalFragment = source.find("xFACE", source.find("0xFACE"));
    REQUIRE(literalFragment != std::string::npos);
    const auto literalLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + literalFragment, '\n'));
    const auto lineStart = source.rfind('\n', literalFragment) + 1;
    const auto literalCharacter = literalFragment - lineStart;

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/references\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(literalLine) + ",\"character\":" +
        std::to_string(literalCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(literalLine) + ",\"character\":" +
        std::to_string(literalCharacter) + "},\"newName\":\"renamed\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    const auto output = protocolOutput.str();
    REQUIRE(ResponseArray(output, 2).empty());
    REQUIRE(FindResponse(output, 3).get<jsonxx::Value>("result").is<jsonxx::Null>());
    const auto tokens = ReadSemanticTokens(output, 4);
    REQUIRE(FindSemanticToken(tokens, literalLine, literalCharacter) == nullptr);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP validates rename targets with AngelScript tokens", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-rename-keyword-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const std::string source = "int original;\n";

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":5},\"newName\":\"class\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":5},\"newName\":\"two words\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":5},\"newName\":\"name/*comment*/\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":5},\"newName\":\"\\\"literal\\\"\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":5},\"newName\":\"renamed\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    const auto output = protocolOutput.str();
    for (const int id : {2, 3, 4, 5})
        REQUIRE(FindResponse(output, id).get<jsonxx::Value>("result").is<jsonxx::Null>());
    REQUIRE(FindResponse(output, 6).get<jsonxx::Value>("result").is<jsonxx::Object>());
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP document symbols fall back to flat symbol information", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-flat-outline-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const std::string source = "namespace Outer { void run() { int value; } }\n";
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);

    const auto symbols = ResponseArray(protocolOutput.str(), 2);
    const auto* outer = FindSymbol(symbols, "Outer");
    const auto* run = FindSymbol(symbols, "run");
    const auto* value = FindSymbol(symbols, "value");
    REQUIRE(outer != nullptr);
    REQUIRE(run != nullptr);
    REQUIRE(value != nullptr);
    REQUIRE(outer->has<jsonxx::String>("containerName"));
    REQUIRE(outer->get<jsonxx::String>("containerName").empty());
    REQUIRE(run->get<jsonxx::String>("containerName") == "Outer");
    REQUIRE(value->get<jsonxx::String>("containerName") == "run");
    REQUIRE(run->has<jsonxx::Object>("location"));
    REQUIRE(run->get<jsonxx::Object>("location").has<jsonxx::Object>("range"));
    REQUIRE_FALSE(run->has<jsonxx::Array>("children"));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP clears edit diagnostics after correction", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-diagnostics-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    {
        std::ofstream source(sourcePath, std::ios::binary);
        source << "void use() {}\n";
    }
    {
        std::ofstream configuration(root / ".angelscript-lsp.json", std::ios::binary);
        configuration << "{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}";
    }
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"void use() { int x; x = int; }\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"void use() { int x; x = 1; }\\n\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"severity\":1") != std::string::npos);
    REQUIRE(output.find("\"version\":2,\"diagnostics\":[]") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP registers native class members before compiling modules", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-native-members-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "as.predefined");
        predefined << "[as_value]\n"
                      "[as_string]\n"
        "class string {\n"
        "    string& opAssign(const string&in);\n"
        "}\n"
        "funcdef void Callback();\n"
                      "class NativeNode {\n"
                      "    string getName() const;\n"
                      "    int getID() const;\n"
                      "    int value;\n"
                      "    void setCallback(Callback@ callback);\n"
                      "    void opCast(?&out) const;\n"
                      "}\n"
                      "class A {\n"
                      "    void Take(B@ bClass);\n"
                      "    B@ varB;\n"
                      "}\n"
                      "class B {\n"
                      "    void Take(A@ aClass);\n"
                      "    A@ varA;\n"
                      "}\n";
    }
    const std::string source =
        "void use(NativeNode@ node) {\n"
        "    string name = node.getName();\n"
        "    int id = node.getID();\n"
        "    int value = node.value;\n"
        "    A@ a = null;\n"
        "    B@ b = null;\n"
        "    a.Take(b);\n"
        "    b.Take(a);\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("No matching symbol") == std::string::npos);
    REQUIRE(output.find("Identifier 'NativeNode' is not a data type") == std::string::npos);
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("Invalid configuration") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP outlines script property accessors separately from variables", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-property-accessors-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "int scriptGlobalStorage;\n"
        "int get_scriptGlobal() property { return scriptGlobalStorage; }\n"
        "void set_scriptGlobal(int value) property { scriptGlobalStorage = value; }\n"
        "class ScriptAccessors {\n"
        "    int stored;\n"
        "    int value { get const { return stored; } set { stored = value; } }\n"
        "    int get_explicit() const property { return stored; }\n"
        "    void set_explicit(int value) property { stored = value; }\n"
        "    int get_readOnly() const property { return stored; }\n"
        "    void set_writeOnly(int value) property { stored = value; }\n"
        "    int get_opIndex(int index) const property { return index; }\n"
        "    void set_opIndex(int index, int value) property { stored = value; }\n"
        "}\n"
        "interface IAccessors { int value { get const; set; } }\n"
        "namespace Inner {\n"
        "    int stored;\n"
        "    int get_namespaced() property { return stored; }\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"capabilities\":{\"textDocument\":{\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true}}},\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"class Incomplete { int unfinished { get { return 1; }\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    const auto symbols = ResponseArray(output, 2);
    const auto* type = FindSymbol(symbols, "ScriptAccessors");
    REQUIRE(type != nullptr);
    const auto& children = SymbolChildren(*type);
    const auto* stored = FindSymbol(children, "stored");
    REQUIRE(stored != nullptr);
    REQUIRE(stored->get<jsonxx::Number>("kind") == 13);
    for (const auto* name : {"value", "explicit", "readOnly", "writeOnly", "opIndex"})
    {
        const auto* accessor = FindSymbol(children, name);
        REQUIRE(accessor != nullptr);
        REQUIRE(accessor->get<jsonxx::Number>("kind") == 7);
    }
    REQUIRE(FindSymbol(children, "get_explicit") == nullptr);
    const auto* interfaceType = FindSymbol(symbols, "IAccessors");
    REQUIRE(interfaceType != nullptr);
    const auto* interfaceProperty = FindSymbol(SymbolChildren(*interfaceType), "value");
    REQUIRE(interfaceProperty != nullptr);
    REQUIRE(interfaceProperty->get<jsonxx::Number>("kind") == 7);
    const auto* globalProperty = FindSymbol(symbols, "scriptGlobal");
    REQUIRE(globalProperty != nullptr);
    REQUIRE(globalProperty->get<jsonxx::Number>("kind") == 7);
    const auto* globalStorage = FindSymbol(symbols, "scriptGlobalStorage");
    REQUIRE(globalStorage != nullptr);
    REQUIRE(globalStorage->get<jsonxx::Number>("kind") == 13);
    const auto* inner = FindSymbol(symbols, "Inner");
    REQUIRE(inner != nullptr);
    REQUIRE(FindSymbol(SymbolChildren(*inner), "namespaced") != nullptr);

    const auto incompleteSymbols = ResponseArray(output, 3);
    const auto* incompleteType = FindSymbol(incompleteSymbols, "Incomplete");
    REQUIRE(incompleteType != nullptr);
    const auto* incompleteProperty = FindSymbol(SymbolChildren(*incompleteType), "unfinished");
    REQUIRE(incompleteProperty != nullptr);
    REQUIRE(incompleteProperty->get<jsonxx::Number>("kind") == 7);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP reflects native property and indexed accessors", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-native-property-accessors-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "class NativeAccessors {\n"
                      "    int stored;\n"
                      "    int get_value() const property;\n"
                      "    void set_value(int value) property;\n"
                      "    int get_readOnly() const property;\n"
                      "    void set_writeOnly(int value) property;\n"
                      "    int get_opIndex(int index) const property;\n"
                      "    void set_opIndex(int index, int value) property;\n"
                      "}\n"
                      "int get_nativeGlobal() property;\n"
                      "void set_nativeGlobal(int value) property;\n"
                      "int get_globalArray(int index) property;\n"
                      "void set_globalArray(int index, int value) property;\n"
                      "namespace NativeNamespace {\n"
                      "    int get_namespacedGlobal() property;\n"
                      "    void set_namespacedGlobal(int value) property;\n"
                      "    int get_namespacedArray(int index) property;\n"
                      "    void set_namespacedArray(int index, int value) property;\n"
                      "}\n";
    }
    const std::string source =
        "using namespace NativeNamespace;\n"
        "void use(NativeAccessors@ value) {\n"
        "    value.value = value[0];\n"
        "    value.readOnly;\n"
        "    value.writeOnly = 1;\n"
        "    value[0] = value.value;\n"
        "    value.stored = value.stored;\n"
        "    nativeGlobal = globalArray[0];\n"
        "    namespacedGlobal = namespacedArray[0];\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":2,\"character\":10}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":6,\"character\":12}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":7,\"character\":10}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":7,\"character\":24}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":8,\"character\":12}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":3,\"character\":14}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":4,\"character\":15}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":3,\"character\":12}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    const auto completionResponse = FindResponse(output, 2);
    REQUIRE(completionResponse.has<jsonxx::Object>("result"));
    const auto completionResult = completionResponse.get<jsonxx::Object>("result");
    REQUIRE(completionResult.has<jsonxx::Array>("items"));
    const auto completion = completionResult.get<jsonxx::Array>("items");
    bool foundProperty = false;
    for (unsigned int index = 0; index < completion.size(); ++index)
    {
        const auto& item = completion.get<jsonxx::Object>(index);
        const auto label = item.get<jsonxx::String>("label");
        foundProperty = foundProperty || label == "value";
    }
    REQUIRE(foundProperty);

    const auto hasLabel = [&](const int id, const std::string& expected)
    {
        const auto response = FindResponse(output, id);
        REQUIRE(response.has<jsonxx::Object>("result"));
        const auto result = response.get<jsonxx::Object>("result");
        REQUIRE(result.has<jsonxx::Array>("items"));
        const auto items = result.get<jsonxx::Array>("items");
        for (unsigned int index = 0; index < items.size(); ++index)
            if (items.has<jsonxx::Object>(index) && items.get<jsonxx::Object>(index).has<jsonxx::String>("label") &&
                items.get<jsonxx::Object>(index).get<jsonxx::String>("label") == expected)
                return true;
        return false;
    };
    REQUIRE(hasLabel(7, "readOnly"));
    REQUIRE(hasLabel(8, "writeOnly"));
    REQUIRE(hasLabel(3, "stored"));
    REQUIRE(hasLabel(4, "nativeGlobal"));
    REQUIRE(hasLabel(5, "globalArray"));
    REQUIRE(hasLabel(6, "namespacedGlobal"));
    const auto hoverResponse = FindResponse(output, 9);
    REQUIRE(hoverResponse.has<jsonxx::Object>("result"));
    const auto hoverResult = hoverResponse.get<jsonxx::Object>("result");
    REQUIRE(hoverResult.has<jsonxx::Object>("contents"));
    const auto hoverContents = hoverResult.get<jsonxx::Object>("contents");
    REQUIRE(hoverContents.has<jsonxx::String>("value"));
    CHECK(hoverContents.get<jsonxx::String>("value").find("int NativeAccessors::readOnly") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP registers native reference constructors as factories", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-native-factories-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "enum ShapeType { Box = 1 << 2, Capsule = Box | 1 }\n"
                      "[as_value]\n"
                      "class vector3df {\n"
                      "    vector3df(float x, float y, float z);\n"
                      "    vector3df(float value);\n"
                      "    vector3df& opAssign(const vector3df&in);\n"
                      "}\n"
                      "[as_value]\n"
                      "class NativeValue {\n"
                      "    NativeValue();\n"
                      "    NativeValue(int value);\n"
                      "    ~NativeValue();\n"
                      "    int getValue() const;\n"
                      "}\n"
                      "class DynamicBody {\n"
                      "    DynamicBody(const ShapeType shape, vector3df position, vector3df rotation, vector3df size, const float density, const bool affectedByGravity);\n"
                      "    DynamicBody(const ShapeType shape, vector3df position);\n"
                      "}\n"
                      "namespace TestNamespace {\n"
                      "    class OverloadedFactory {\n"
                      "        OverloadedFactory(int value);\n"
                      "        OverloadedFactory(float value);\n"
                      "    }\n"
                      "    class ExplicitDefaultFactory {\n"
                      "        ExplicitDefaultFactory();\n"
                      "    }\n"
                      "    class DefaultArgumentFactory {\n"
                      "        DefaultArgumentFactory(ForwardFactoryReference@ reference = null, int value = 3, float scale = 1.0f);\n"
                      "    }\n"
                      "    class ForwardFactoryReference {\n"
                      "        ForwardFactoryReference(int value);\n"
                      "    }\n"
                      "    class SyntheticDefaultFactory {}\n"
                      "}\n";
    }
    const std::string source =
        "void use(vector3df position) {\n"
        "    DynamicBody@ namedArguments = DynamicBody(ShapeType::Box, position, vector3df(0), vector3df(2, 4, 2), 1.0f, false);\n"
        "    DynamicBody@ temporaryArguments = DynamicBody(ShapeType::Box, vector3df(0), vector3df(0), vector3df(2, 4, 2), 1.0f, false);\n"
        "    int enumValue = int(ShapeType::Capsule);\n"
        "    DynamicBody@ overloadedConstructor = DynamicBody(ShapeType::Box, position);\n"
        "    NativeValue value(7);\n"
        "    int nativeValue = value.getValue();\n"
        "    TestNamespace::OverloadedFactory@ integerFactory = TestNamespace::OverloadedFactory(7);\n"
        "    TestNamespace::OverloadedFactory@ floatFactory = TestNamespace::OverloadedFactory(7.5f);\n"
        "    TestNamespace::ExplicitDefaultFactory@ explicitDefault = TestNamespace::ExplicitDefaultFactory();\n"
        "    TestNamespace::ForwardFactoryReference@ reference = TestNamespace::ForwardFactoryReference(1);\n"
        "    TestNamespace::DefaultArgumentFactory@ defaultArgument = TestNamespace::DefaultArgumentFactory();\n"
        "    TestNamespace::DefaultArgumentFactory@ configuredArgument = TestNamespace::DefaultArgumentFactory(reference, 4, 2.0f);\n"
        "    TestNamespace::SyntheticDefaultFactory@ syntheticDefault = TestNamespace::SyntheticDefaultFactory();\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto capsuleOffset = source.find("ShapeType::Capsule") + std::string("ShapeType::").size();
    const auto capsuleLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + capsuleOffset, '\n'));
    const auto capsuleLineStart = source.rfind('\n', capsuleOffset) + 1;
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(capsuleLine) + ",\"character\":" +
        std::to_string(capsuleOffset - capsuleLineStart) + "}}}");
    const auto boxOffset = source.find("ShapeType::Box") + std::string("ShapeType::").size();
    const auto boxLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + boxOffset, '\n'));
    const auto boxLineStart = source.rfind('\n', boxOffset) + 1;
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(boxLine) + ",\"character\":" +
        std::to_string(boxOffset - boxLineStart) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    REQUIRE(output.find("No matching signatures") == std::string::npos);
    REQUIRE(output.find("ShapeType::Capsule = 5") != std::string::npos);
    CHECK(output.find("ShapeType::Box = 4") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP preserves matched external shared declarations", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-external-shared-test-");
    const auto engine = root / "engine";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(engine);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream provider(engine / "engine.as");
        provider << "shared class ImportedData { int value; }\n"
                    "shared int Imported(int value) { return value; }\n";
    }
    const std::string source =
        "external shared class ImportedData;\n"
        "external shared int Imported(int value);\n"
        "void use() { ImportedData@ data = ImportedData(); int value = Imported(1); }\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"engine\",\"path\":\"engine\"},{\"name\":\"game\",\"path\":\"scripts\",\"dependsOn\":[\"engine\"]}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("AngelScript module 'engine' compiled successfully") != std::string::npos);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    REQUIRE(output.find("No matching symbol") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP reports missing and mismatched external shared providers", "[angelscript][lsp]")
{
    const auto analyze = [](const std::string& providerSource)
    {
        const auto root = UniqueTempPath("coppercube-angelscript-lsp-external-shared-provider-test-");
        const auto engine = root / "engine";
        const auto scripts = root / "scripts";
        const auto sourcePath = scripts / "main.as";
        std::filesystem::create_directories(engine);
        std::filesystem::create_directories(scripts);
        if (!providerSource.empty())
        {
            std::ofstream provider(engine / "engine.as");
            provider << providerSource;
        }
        const std::string source =
            "external shared int Imported(int value);\n"
            "void use() { int value = Imported(1); }\n";
        {
            std::ofstream script(sourcePath);
            script << source;
        }

        const auto uri = FileUri(sourcePath);
        std::ostringstream input;
        input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
            FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"engine\",\"path\":\"engine\"},{\"name\":\"game\",\"path\":\"scripts\",\"dependsOn\":[\"engine\"]}]}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        std::istringstream protocolInput(input.str());
        std::ostringstream protocolOutput;
        REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
        const auto output = protocolOutput.str();
        std::filesystem::remove_all(root);
        return output;
    };

    const auto missingProvider = analyze("");
    REQUIRE(missingProvider.find("AngelScript module 'game' failed to compile") != std::string::npos);

    const auto mismatchedProvider = analyze("shared int Imported(float value) { return 1; }\n");
    REQUIRE(mismatchedProvider.find("AngelScript module 'game' failed to compile") != std::string::npos);
}

TEST_CASE("AngelScript LSP does not mask incomplete external shared declarations", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-incomplete-external-shared-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "int Imported(int value);\n";
    }
    const std::string source = "external shared int Imported(int value)";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("AngelScript module 'game' failed to compile") != std::string::npos);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP skips comments before external shared declarations", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-external-shared-comment-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "int Imported(int value);\n";
    }
    const std::string source =
        "// external shared int Imported(int value\n"
        "external shared int Imported(int value);\n"
        "void use() { int value = Imported(1); }\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    CHECK(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP rejects calls that do not match native reference constructors", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-invalid-native-factory-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "class NativeFactory { NativeFactory(int value); }\n";
    }
    const std::string source = "void use() { NativeFactory@ value = NativeFactory(true); }\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("No matching signatures to 'NativeFactory(const bool)'") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript native API restores generic metadata and no-handle types", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-native-metadata-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "class NativeAny {\n"
                      "    void store(?&in);\n"
                      "    bool retrieve(?&out) const;\n"
                      "}\n"
                      "class NativeObject { int getValue() const; }\n"
                      "[as_nohandle]\n"
                      "class NoHandleValue { void touch(); }\n"
                      "namespace NativeNamespace {\n"
                      "    typedef uint Counter;\n"
                      "    Counter globalCounter;\n"
                      "    const uint globalReadOnlyCounter;\n"
                      "    NativeObject@ globalObject;\n"
                      "    NoHandleValue globalNoHandle;\n"
                      "}\n";
    }
    const std::string source =
        "void useNativeApi() {\n"
        "    NativeAny@ any = NativeAny();\n"
        "    int count = 7;\n"
        "    any.store(count);\n"
        "    any.retrieve(count);\n"
        "    NativeNamespace::Counter counter = NativeNamespace::globalCounter;\n"
        "    uint readOnlyCounter = NativeNamespace::globalReadOnlyCounter;\n"
        "    NativeObject@ object = NativeNamespace::globalObject;\n"
        "    NativeNamespace::globalNoHandle.touch();\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    REQUIRE(output.find("No matching signatures") == std::string::npos);
    REQUIRE(output.find("Identifier 'Counter' is not a data type") == std::string::npos);
    REQUIRE(output.find("Identifier 'globalCounter' is not declared") == std::string::npos);
    REQUIRE(output.find("Identifier 'globalObject' is not declared") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP rejects handles to no-handle native types", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-nohandle-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "[as_nohandle] class NoHandleValue { void touch(); }\n";
    }
    const std::string source = "void use() { NoHandleValue@ value; }\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("Object handle is not supported for this type") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP reports invalid native typedef declarations", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-invalid-typedef-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "typedef MissingNativeType InvalidAlias;\n";
    }
    {
        std::ofstream script(sourcePath);
        script << "void use() {}\n";
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"void use() {}\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    REQUIRE(protocolOutput.str().find("Could not register typedef") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP registers callback funcdefs before native methods", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-callback-method-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "as.predefined");
        predefined << "class CollisionEvent {}\n"
                      "class TriggerEvent {}\n"
                      "class PhysicsWorld {\n"
                      "    void setContactBeginCallback(OnContactCallback@);\n"
                      "    void setTriggerEnterCallback(OnTriggerCallback@);\n"
                      "}\n"
                      "funcdef void OnContactCallback(const CollisionEvent&in);\n"
                      "funcdef void OnTriggerCallback(const TriggerEvent&in);\n";
    }
    const std::string source =
        "void use(PhysicsWorld@ world) {\n"
        "    world.setContactBeginCallback(null);\n"
        "    world.setTriggerEnterCallback(null);\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("Identifier 'OnContactCallback' is not a data type") == std::string::npos);
    REQUIRE(output.find("Identifier 'OnTriggerCallback' is not a data type") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP semantic tokens use reflection, not name heuristics", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-semantic-tokens-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class DynamicBody { void update() {} }\n"
        "array<DynamicBody@> SpawnPositions;\n"
        "void use() { DynamicBody@ body = null; int DynamicBody = 1; body.update(); }\n";
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"id\":2,\"result\":{\"data\":[") != std::string::npos);
    REQUIRE(output.find(",11,9,0") != std::string::npos);
    const auto tokens = ReadSemanticTokens(output, 2);
    const auto* method = FindSemanticToken(tokens, 0, source.find("update"));
    REQUIRE(method);
    CHECK(method->type == 15);
    CHECK(method->modifiers == 0);
    const auto localDeclarationOffset = source.find("DynamicBody", source.find("int DynamicBody"));
    REQUIRE(localDeclarationOffset != std::string::npos);
    const auto useLineStart = source.find("void use()");
    const auto* localDeclaration = FindSemanticToken(tokens, 2, localDeclarationOffset - useLineStart);
    REQUIRE(localDeclaration);
    CHECK(localDeclaration->type == 3);
    REQUIRE(output.find(",14,3,0") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript reference parameters and namespace imports", "[angelscript][lsp][semantic-tokens]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-reference-parameter-tokens-");
    const auto sourcePath = root / "scripts" / "main.as";
    std::filesystem::create_directories(sourcePath.parent_path());
    const std::string source =
        "namespace irrlicht { namespace Nodes { struct NativeNodeInformation { int Type; } } }\n"
        "namespace IrrAPI { namespace Time {} }\n"
        "using namespace irrlicht::Nodes;\n"
        "using namespace IrrAPI::Time;\n"
        "void deserialize(NativeNodeInformation &in nodeInfo, int &out output, int &inout total, "
        "int plain, int, int optional = 0) {\n"
        "    nodeInfo.Type;\n"
        "    output + total + plain;\n"
        "}\n";
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    const std::string incomplete = source + "void unfinished(int &in missing, ";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(incomplete) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto tokens = ReadSemanticTokens(output, 2);
    const auto tokenAt = [&](const std::size_t offset) -> const SemanticToken* {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset == 0 ? 0 : offset - 1);
        return FindSemanticToken(tokens, line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1));
    };
    for (const auto& parameter : {std::string("nodeInfo"), std::string("output"), std::string("total"), std::string("plain")}) {
        const auto declaration = source.find(parameter, source.find("void deserialize"));
        REQUIRE(declaration != std::string::npos);
        const auto* declarationToken = tokenAt(declaration);
        REQUIRE(declarationToken);
        CHECK(declarationToken->type == 14);
        const auto use = source.find(parameter, declaration + parameter.size());
        REQUIRE(use != std::string::npos);
        const auto* useToken = tokenAt(use);
        REQUIRE(useToken);
        CHECK(useToken->type == 14);
    }
    const auto optionalOffset = source.find("optional", source.find("void deserialize"));
    REQUIRE(optionalOffset != std::string::npos);
    const auto* optionalToken = tokenAt(optionalOffset);
    REQUIRE(optionalToken);
    CHECK(optionalToken->type == 14);
    for (const auto& importedName : {std::string("irrlicht"), std::string("Nodes"), std::string("IrrAPI"), std::string("Time")}) {
        const auto import = source.find(importedName, source.find("using namespace"));
        REQUIRE(import != std::string::npos);
        const auto* namespaceToken = tokenAt(import);
        REQUIRE(namespaceToken);
        CHECK(namespaceToken->type == 16);
    }
    const auto incompleteTokens = ReadSemanticTokens(output, 3);
    const auto nodeInfoOffset = source.find("nodeInfo", source.find("void deserialize"));
    const auto nodeInfoLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + nodeInfoOffset, '\n'));
    const auto nodeInfoLineStart = source.rfind('\n', nodeInfoOffset == 0 ? 0 : nodeInfoOffset - 1);
    const auto* editedParameter = FindSemanticToken(incompleteTokens, nodeInfoLine,
        nodeInfoOffset - (nodeInfoLineStart == std::string::npos ? 0 : nodeInfoLineStart + 1));
    REQUIRE(editedParameter);
    CHECK(editedParameter->type == 14);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript semantic tokens refresh after edits", "[angelscript][lsp][semantic-tokens]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-semantic-token-edit-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    const auto typeSourcePath = scripts / "types.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "class NativeTokenType { void nativeCall(); }\n";
    }
    {
        std::ofstream typeSource(typeSourcePath, std::ios::binary);
        typeSource << "class ScriptTokenType { ScriptTokenType() {} void scriptCall() {} }\n";
    }
    const std::string source =
        "void use() { int emoji = 0; /*😀*/ ScriptTokenType script; NativeTokenType native; "
        "ScriptTokenType(); script.scriptCall(); native.nativeCall(); }\r\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const std::string editedSource = "// edited 😀\r\n" + source;
    const auto positionAt = [](const std::string &text, const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        const auto start = lineStart == std::string::npos ? 0 : lineStart + 1;
        const auto end = text.find('\n', offset);
        const auto lineText = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        return std::pair{line, Utf16Column(lineText, offset - start)};
    };
    const auto scriptCallOffset = editedSource.find("scriptCall", editedSource.find("script.scriptCall"));
    const auto nativeCallOffset = editedSource.find("nativeCall", editedSource.find("native.nativeCall"));
    const auto scriptTypeOffset = editedSource.find("ScriptTokenType script");
    const auto nativeTypeOffset = editedSource.find("NativeTokenType native");
    const auto scriptConstructorOffset = editedSource.find("ScriptTokenType();");
    REQUIRE(scriptCallOffset != std::string::npos);
    REQUIRE(nativeCallOffset != std::string::npos);
    REQUIRE(scriptTypeOffset != std::string::npos);
    REQUIRE(nativeTypeOffset != std::string::npos);
    REQUIRE(scriptConstructorOffset != std::string::npos);
    const auto scriptCallPosition = positionAt(editedSource, scriptCallOffset);
    const auto nativeCallPosition = positionAt(editedSource, nativeCallOffset);
    const auto scriptTypePosition = positionAt(editedSource, scriptTypeOffset);
    const auto nativeTypePosition = positionAt(editedSource, nativeTypeOffset);
    const auto scriptConstructorPosition = positionAt(editedSource, scriptConstructorOffset);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[\"api\"],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(editedSource) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto tokens = ReadSemanticTokens(output, 3);
    const auto *scriptMethod = FindSemanticToken(tokens, scriptCallPosition.first, scriptCallPosition.second);
    const auto *nativeMethod = FindSemanticToken(tokens, nativeCallPosition.first, nativeCallPosition.second);
    REQUIRE(scriptMethod);
    REQUIRE(nativeMethod);
    CHECK(scriptMethod->type == 15);
    CHECK(nativeMethod->type == 15);
    CHECK(scriptMethod->length == std::string("scriptCall").size());
    CHECK(nativeMethod->length == std::string("nativeCall").size());
    const auto *scriptType = FindSemanticToken(tokens, scriptTypePosition.first, scriptTypePosition.second);
    const auto *nativeType = FindSemanticToken(tokens, nativeTypePosition.first, nativeTypePosition.second);
    const auto *scriptConstructor = FindSemanticToken(tokens, scriptConstructorPosition.first,
        scriptConstructorPosition.second);
    REQUIRE(scriptType);
    REQUIRE(nativeType);
    REQUIRE(scriptConstructor);
    CHECK(scriptType->type == 9);
    CHECK(nativeType->type == 9);
    CHECK(scriptConstructor->type == 9);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP tokens distinguish classes and native interfaces", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-reflected-token-kinds-test-");
    const auto scripts = root / "scripts";
    const auto api = root / "api.predefined";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    {
        std::ofstream apiFile(api);
        apiFile << "interface ISerializable {\n"
                   "    void serialize();\n"
                   "}\n";
        std::ofstream source(sourcePath);
        source << "class Animator {}\n"
                  "class AnimatorSourceMovement : Animator, ISerializable {}\n";
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api.predefined\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"class Animator {}\\nclass AnimatorSourceMovement : Animator, ISerializable {}\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":1,\"character\":45}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"tokenTypes\":[\"keyword\",\"type\",\"function\",\"variable\",\"property\",\"number\",\"string\",\"comment\",\"operator\",\"class\",\"interface\"") != std::string::npos);
    REQUIRE(output.find(",22,9,0") != std::string::npos);
    REQUIRE(output.find(",8,9,0") != std::string::npos);
    REQUIRE(output.find(",13,10,1") != std::string::npos);
    REQUIRE(output.find("interface ISerializable") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP marks receiver-resolved native API semantics", "[angelscript][lsp][highlight]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-native-highlight-test-");
    const auto scripts = root / "scripts";
    const auto api = root / "api";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::filesystem::create_directories(api);
    {
        std::ofstream apiFile(api / "native.asapi");
        apiFile << "namespace IrrAPI::Rendering {\n"
                   "class Material { bool ZWriteEnable; void apply(); }\n"
                   "enum EMaterialFlags { ZWriteEnable }\n"
                   "}\n"
                   "namespace Other { class IrrAPI {} }\n"
                   "namespace NativeNamespace { void nativeFunction(); }\n";
    }
    const std::string source =
        "using namespace NativeNamespace;\n"
        "using namespace IrrAPI::Rendering;\n"
        "class ScriptMaterial { int ZWriteEnable; void scriptMethod() {} }\n"
        "array<Material@> Materials;\n"
        "void scriptOnly() {}\n"
        "void use() {\n"
        "    Material material;\n"
        "    bool direct = material.ZWriteEnable;\n"
        "    material.apply();\n"
        "    bool indexed = Materials[0].ZWriteEnable;\n"
        "    EMaterialFlags flag = EMaterialFlags::ZWriteEnable;\n"
        "    IrrAPI::Rendering::Material fullyQualified;\n"
        "    ScriptMaterial script;\n"
        "    script.scriptMethod();\n"
        "    int local = script.ZWriteEnable;\n"
        "    { Material scoped; }\n"
        "    scoped.ZWriteEnable;\n"
        "    unknown.ZWriteEnable;\n"
        "    NativeNamespace::nativeFunction();\n"
        "}\n";
    {
        std::ofstream script(sourcePath, std::ios::binary);
        script << source;
    }

    const auto positionAt = [&](std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset == 0 ? 0 : offset - 1);
        const auto character = offset - (lineStart == std::string::npos ? 0 : lineStart + 1);
        return std::pair<std::size_t, std::size_t>{line, character};
    };
    const auto tokenPosition = [&](const std::string& context, const std::string& token)
    {
        const auto contextOffset = source.find(context);
        REQUIRE(contextOffset != std::string::npos);
        const auto tokenOffset = source.find(token, contextOffset);
        REQUIRE(tokenOffset != std::string::npos);
        return positionAt(tokenOffset);
    };

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto [directLine, directCharacter] = tokenPosition("material.ZWriteEnable", "ZWriteEnable");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(directLine) + ",\"character\":" +
        std::to_string(directCharacter) + "}}}");
    const auto indexedAccess = source.find("Materials[0].ZWriteEnable");
    REQUIRE(indexedAccess != std::string::npos);
    const auto [indexedLine, indexedCharacter] = positionAt(indexedAccess + std::string("Materials[0].").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(indexedLine) + ",\"character\":" +
        std::to_string(indexedCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    const auto [scriptPropertyLine, scriptPropertyCharacter] = tokenPosition("script.ZWriteEnable", "ZWriteEnable");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(scriptPropertyLine) + ",\"character\":" +
        std::to_string(scriptPropertyCharacter) + "}}}");
    const auto [unknownLine, unknownCharacter] = tokenPosition("unknown.ZWriteEnable", "ZWriteEnable");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(unknownLine) + ",\"character\":" +
        std::to_string(unknownCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    const auto directResponse = FindResponse(output, 2);
    REQUIRE(directResponse.has<jsonxx::Object>("result"));
    const auto directResult = directResponse.get<jsonxx::Object>("result");
    REQUIRE(directResult.has<jsonxx::Object>("contents"));
    const auto directContents = directResult.get<jsonxx::Object>("contents");
    REQUIRE(directContents.has<jsonxx::String>("value"));
    const auto directHover = directContents.get<jsonxx::String>("value");
    const auto indexedResponse = FindResponse(output, 3);
    REQUIRE(indexedResponse.has<jsonxx::Object>("result"));
    const auto indexedResult = indexedResponse.get<jsonxx::Object>("result");
    REQUIRE(indexedResult.has<jsonxx::Object>("contents"));
    const auto indexedContents = indexedResult.get<jsonxx::Object>("contents");
    REQUIRE(indexedContents.has<jsonxx::String>("value"));
    const auto indexedHover = indexedContents.get<jsonxx::String>("value");
    CHECK(directHover.find("bool ZWriteEnable") != std::string::npos);
    CHECK(indexedHover.find("bool ZWriteEnable") != std::string::npos);
    CHECK(directHover.find("EMaterialFlags::ZWriteEnable") == std::string::npos);
    CHECK(indexedHover.find("EMaterialFlags::ZWriteEnable") == std::string::npos);
    const auto scriptPropertyResponse = FindResponse(output, 6);
    REQUIRE(scriptPropertyResponse.has<jsonxx::Object>("result"));
    const auto scriptPropertyResult = scriptPropertyResponse.get<jsonxx::Object>("result");
    REQUIRE(scriptPropertyResult.has<jsonxx::Object>("contents"));
    const auto scriptPropertyContents = scriptPropertyResult.get<jsonxx::Object>("contents");
    REQUIRE(scriptPropertyContents.has<jsonxx::String>("value"));
    CHECK(scriptPropertyContents.get<jsonxx::String>("value").find("int ZWriteEnable") != std::string::npos);
    CHECK(!FindResponse(output, 7).has<jsonxx::Object>("result"));

    const auto tokens = ReadSemanticTokens(output, 4);
    const auto [usingLine, usingCharacter] = tokenPosition("using namespace", "using");
    const auto [namespaceKeywordLine, namespaceKeywordCharacter] = tokenPosition("using namespace", "namespace");
    const auto [nativeTypeLine, nativeTypeCharacter] = tokenPosition("Material material;", "Material");
    const auto [scriptTypeLine, scriptTypeCharacter] = tokenPosition("ScriptMaterial script;", "ScriptMaterial");
    const auto [nativePropertyLine, nativePropertyCharacter] = tokenPosition("material.ZWriteEnable", "ZWriteEnable");
    const auto [nativeMethodLine, nativeMethodCharacter] = tokenPosition("material.apply", "apply");
    const auto [scriptMethodLine, scriptMethodCharacter] = tokenPosition("script.scriptMethod", "scriptMethod");
    const auto [nativeFunctionLine, nativeFunctionCharacter] = tokenPosition("NativeNamespace::nativeFunction", "nativeFunction");
    const auto [namespaceNameLine, namespaceNameCharacter] = tokenPosition("using namespace", "NativeNamespace");
    const auto [collidingNamespaceLine, collidingNamespaceCharacter] = tokenPosition("using namespace IrrAPI", "IrrAPI");
    const auto [scopedLine, scopedCharacter] = tokenPosition("scoped.ZWriteEnable", "ZWriteEnable");
    const auto [enumLine, enumCharacter] = tokenPosition("EMaterialFlags::ZWriteEnable", "ZWriteEnable");
    const auto [qualifiedNamespaceLine, qualifiedNamespaceCharacter] = tokenPosition("IrrAPI::Rendering::Material fullyQualified", "IrrAPI");
    const auto [qualifiedTypeLine, qualifiedTypeCharacter] = tokenPosition("IrrAPI::Rendering::Material fullyQualified", "Material");
    const auto* usingToken = FindSemanticToken(tokens, usingLine, usingCharacter);
    const auto* namespaceKeywordToken = FindSemanticToken(tokens, namespaceKeywordLine, namespaceKeywordCharacter);
    const auto* nativeTypeToken = FindSemanticToken(tokens, nativeTypeLine, nativeTypeCharacter);
    const auto* scriptTypeToken = FindSemanticToken(tokens, scriptTypeLine, scriptTypeCharacter);
    const auto* nativePropertyToken = FindSemanticToken(tokens, nativePropertyLine, nativePropertyCharacter);
    const auto* nativeMethodToken = FindSemanticToken(tokens, nativeMethodLine, nativeMethodCharacter);
    const auto* scriptMethodToken = FindSemanticToken(tokens, scriptMethodLine, scriptMethodCharacter);
    const auto* nativeFunctionToken = FindSemanticToken(tokens, nativeFunctionLine, nativeFunctionCharacter);
    const auto* scriptPropertyToken = FindSemanticToken(tokens, scriptPropertyLine, scriptPropertyCharacter);
    const auto* enumToken = FindSemanticToken(tokens, enumLine, enumCharacter);
    const auto* qualifiedNamespaceToken = FindSemanticToken(tokens, qualifiedNamespaceLine, qualifiedNamespaceCharacter);
    const auto* qualifiedTypeToken = FindSemanticToken(tokens, qualifiedTypeLine, qualifiedTypeCharacter);
    CHECK(usingToken);
    CHECK(namespaceKeywordToken);
    CHECK(nativeTypeToken);
    CHECK(scriptTypeToken);
    CHECK(nativePropertyToken);
    CHECK(nativeMethodToken);
    CHECK(scriptMethodToken);
    CHECK(nativeFunctionToken);
    CHECK(scriptPropertyToken);
    CHECK(enumToken);
    CHECK(qualifiedNamespaceToken);
    CHECK(qualifiedTypeToken);
    CHECK_FALSE(FindSemanticToken(tokens, scopedLine, scopedCharacter));
    CHECK_FALSE(FindSemanticToken(tokens, unknownLine, unknownCharacter));
    if (scriptPropertyToken)
    {
        CHECK(scriptPropertyToken->type == 4);
        CHECK(scriptPropertyToken->modifiers == 0);
    }
    if (enumToken) CHECK(enumToken->type == 13);
    if (qualifiedNamespaceToken)
    {
        CHECK(qualifiedNamespaceToken->type == 16);
        CHECK(qualifiedNamespaceToken->modifiers == 0);
    }
    if (qualifiedTypeToken)
    {
        CHECK(qualifiedTypeToken->type == 9);
        CHECK(qualifiedTypeToken->modifiers == 1);
    }
    if (usingToken) CHECK(usingToken->type == 0);
    if (namespaceKeywordToken) CHECK(namespaceKeywordToken->type == 0);
    if (nativeTypeToken)
    {
        CHECK(nativeTypeToken->type == 9);
        CHECK(nativeTypeToken->modifiers == 1);
    }
    if (scriptTypeToken)
    {
        CHECK(scriptTypeToken->type == 9);
        CHECK(scriptTypeToken->modifiers == 0);
    }
    if (nativePropertyToken)
    {
        CHECK(nativePropertyToken->type == 4);
        CHECK(nativePropertyToken->modifiers == 1);
    }
    if (nativeMethodToken)
    {
        CHECK(nativeMethodToken->type == 15);
        CHECK(nativeMethodToken->modifiers == 1);
    }
    if (scriptMethodToken)
    {
        CHECK(scriptMethodToken->type == 15);
        CHECK(scriptMethodToken->modifiers == 0);
    }
    if (nativeFunctionToken)
    {
        CHECK(nativeFunctionToken->type == 2);
        CHECK(nativeFunctionToken->modifiers == 1);
    }
    if (const auto* namespaceToken = FindSemanticToken(tokens, namespaceNameLine, namespaceNameCharacter))
        CHECK(namespaceToken->modifiers == 0);
    if (const auto* namespaceToken = FindSemanticToken(tokens, collidingNamespaceLine, collidingNamespaceCharacter))
        CHECK(namespaceToken->modifiers == 0);
    const auto tokenModifiers = FindResponse(output, 1).get<jsonxx::Object>("result").get<jsonxx::Object>("capabilities")
        .get<jsonxx::Object>("semanticTokensProvider").get<jsonxx::Object>("legend")
        .get<jsonxx::Array>("tokenModifiers");
    CHECK(tokenModifiers.size() == 1);
    if (tokenModifiers.size() == 1)
        CHECK(tokenModifiers.get<jsonxx::String>(0) == "nativeApi");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP uses compiled local type deduction for auto receivers", "[angelscript][lsp][highlight]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-auto-receiver-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source = "class Thing { bool Value; } class Other { int Value; }\n"
                               "void other() { Other thing; auto inferred = thing; } "
                               "void use() { Thing thing; auto inferred = thing; bool result = inferred.Value; }\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto member = source.find("inferred.Value") + std::string("inferred.").size();
    const auto lineStart = source.rfind('\n', member) + 1;
    auto changedSource = source;
    const std::string originalLocal = "Thing thing; auto inferred = thing; bool result";
    const auto localOffset = changedSource.find(originalLocal);
    REQUIRE(localOffset != std::string::npos);
    changedSource.replace(localOffset, originalLocal.size(), "Other thing; auto inferred = thing; int result");
    const auto changedMember = changedSource.find("inferred.Value") + std::string("inferred.").size();
    const auto changedLineStart = changedSource.rfind('\n', changedMember) + 1;
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":1,\"character\":" + std::to_string(member - lineStart) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":1,\"character\":" + std::to_string(member - lineStart) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(changedSource) + "\"}]}}");
    const auto changedHover = "{\"textDocument\":{\"uri\":\"" + uri + "\"},\"position\":{\"line\":1,\"character\":" +
        std::to_string(changedMember - changedLineStart) + "}}";
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/hover\",\"params\":" + changedHover + "}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didSave\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/hover\",\"params\":" + changedHover + "}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    const auto hover = FindResponse(output, 2);
    REQUIRE(hover.has<jsonxx::Object>("result"));
    CHECK(hover.get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value").find("bool Value") != std::string::npos);
    const auto tokens = ReadSemanticTokens(output, 3);
    const auto* token = FindSemanticToken(tokens, 1, member - lineStart);
    REQUIRE(token);
    CHECK(token->type == 4);
    CHECK(token->modifiers == 0);
    const auto completion = FindResponse(output, 5).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool foundValue = false;
    for (unsigned int index = 0; index < completion.size(); ++index)
        if (completion.has<jsonxx::Object>(index) &&
            completion.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "Value") foundValue = true;
    CHECK(foundValue);
    CHECK_FALSE(FindResponse(output, 6).has<jsonxx::Object>("result"));
    const auto savedHover = FindResponse(output, 7);
    REQUIRE(savedHover.has<jsonxx::Object>("result"));
    CHECK(savedHover.get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value").find("int Value") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP worker completes array element members in receiver context", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-members-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    {
        std::ofstream source(sourcePath, std::ios::binary);
        source << "class Particle { int ParticleValue; }\n"
                  "class Other { int OtherValue; }\n"
                  "array<Particle@> ParticleObjects;\n"
                  "void use() { ParticleObjects[0]. }\n";
    }
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"class Particle { int ParticleValue; }\\nclass Other { int OtherValue; }\\narray<Particle@> ParticleObjects;\\nvoid use() { ParticleObjects[0]. }\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":3,\"character\":32}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"label\":\"ParticleValue\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"OtherValue\"") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP converts UTF-8 columns and clears closed diagnostics", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-utf16-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string emoji = "\xf0\x9f\x98\x80";
    const std::string source = "void use() { int label = 1; int value; value = int; }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto invalidValue = source.find("int;", source.find("value ="));
    REQUIRE(invalidValue != std::string::npos);
    const auto invalidValueCharacter = Utf16Column(source.substr(0, source.find('\n')), invalidValue);
    const std::string change = "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"range\":{\"start\":{\"line\":0,\"character\":" +
        std::to_string(invalidValueCharacter) + "},\"end\":{\"line\":0,\"character\":" +
        std::to_string(invalidValueCharacter + 3) + "}},\"rangeLength\":3,\"text\":\"1\"}]}}";
    input << Frame(change);
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didClose\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    const auto diagnosticToken = source.find(';', source.find("value = int"));
    REQUIRE(diagnosticToken != std::string::npos);
    const auto expectedCharacter = Utf16Column(source.substr(0, source.find('\n')), diagnosticToken);
    REQUIRE(output.find("\"message\":\"Expected '('") != std::string::npos);
    REQUIRE(output.find("\"start\":{\"line\":0,\"character\":" + std::to_string(expectedCharacter) + "}") != std::string::npos);
    REQUIRE(output.find("\"uri\":\"" + uri + "\",\"diagnostics\":[]") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP keeps receiver completion in incomplete methods", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-local-receiver-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source = "class First { int wanted; }\n"
        "class Second { int unrelated; }\n"
        "string fake = \"class Bogus { int phantom; }\"; // class Hidden { int ghost; }\n"
        "void use() { First value; value.wa }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":3,\"character\":34}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"label\":\"wanted\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"unrelated\"") == std::string::npos);
    REQUIRE(output.find("\"name\":\"Bogus\"") == std::string::npos);
    REQUIRE(output.find("\"name\":\"Hidden\"") == std::string::npos);
    REQUIRE(output.find("\"name\":\"phantom\"") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP worker compiles configured native APIs and dependent modules", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-configured-api-test-");
    const auto apiDirectory = root / "api_native";
    const auto pluginDirectory = root / "plugin";
    const auto gameDirectory = root / "game";
    const auto gamePath = gameDirectory / "main.as";
    std::filesystem::create_directories(apiDirectory);
    std::filesystem::create_directories(pluginDirectory);
    std::filesystem::create_directories(gameDirectory);
    {
        std::ofstream workspaceConfig(root / ".angelscript-lsp.json", std::ios::binary);
        workspaceConfig << "{\"apiDirectories\":[\"api_native\"],\"modules\":["
            "{\"name\":\"plugin\",\"path\":\"plugin\"},{\"name\":\"game\",\"path\":\"game\",\"dependsOn\":[\"plugin\"]}]}";
        std::ofstream api(apiDirectory / "native.asapi", std::ios::binary);
        api << "int nativeAmount();\n";
        std::ofstream plugin(pluginDirectory / "plugin.as", std::ios::binary);
        plugin << "shared int pluginValue() { return 7; }\n";
    }
    const std::string source = "int gameValue() { return nativeAmount(); }\n";
    {
        std::ofstream game(gamePath, std::ios::binary);
        game << source;
    }

    const auto uri = FileUri(gamePath);
    const auto callOffset = source.find("nativeAmount");
    REQUIRE(callOffset != std::string::npos);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":" + std::to_string(callOffset + std::string("nativeAmount").size()) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":" + std::to_string(callOffset) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"pluginValue\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"severity\":8") == std::string::npos);
    REQUIRE(output.find("\"label\":\"nativeAmount\"") != std::string::npos);
    REQUIRE(output.find("\"name\":\"pluginValue\"") != std::string::npos);
    REQUIRE(output.find("pluginValue") != std::string::npos);
    REQUIRE(output.find("\"contents\"") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP isolates analysis from failed dependencies", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-module-failure-test-");
    const auto brokenDirectory = root / "broken";
    const auto dependentDirectory = root / "dependent";
    const auto independentDirectory = root / "independent";
    std::filesystem::create_directories(brokenDirectory);
    std::filesystem::create_directories(dependentDirectory);
    std::filesystem::create_directories(independentDirectory);
    const auto brokenPath = brokenDirectory / "main.as";
    {
        std::ofstream broken(brokenPath, std::ios::binary);
        broken << "int broken() { return missingName; }\n";
        std::ofstream dependent(dependentDirectory / "main.as", std::ios::binary);
        dependent << "int usesBroken() { return missingExport(); }\n";
        std::ofstream independent(independentDirectory / "main.as", std::ios::binary);
        independent << "int independentFunction() { return 7; }\n";
    }

    const auto brokenUri = FileUri(brokenPath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":["
        "{\"name\":\"broken\",\"path\":\"broken\"},{\"name\":\"dependent\",\"path\":\"dependent\",\"dependsOn\":[\"broken\"]},"
        "{\"name\":\"independent\",\"path\":\"independent\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        brokenUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"int broken() { return missingName; }\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"independentFunction\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find(brokenUri) != std::string::npos);
    REQUIRE(output.find("missingName") != std::string::npos);
    REQUIRE(output.find("missingExport") == std::string::npos);
    REQUIRE(output.find("\"name\":\"independentFunction\"") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP worker resolves unqualified members in the enclosing class", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-class-context-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class First {\n"
        "    int sharedValue;\n"
        "    int firstOnly;\n"
        "    int readValue() { return sharedValue; }\n"
        "    void complete() { first }\n"
        "}\n"
        "class Second {\n"
        "    string sharedValue;\n"
        "    int firstOther;\n"
        "}\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto hoverOffset = source.find("sharedValue", source.find("readValue"));
    const auto completionOffset = source.find("first }");
    REQUIRE(hoverOffset != std::string::npos);
    REQUIRE(completionOffset != std::string::npos);
    const auto position = [&](std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        return std::pair<std::size_t, std::size_t>{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto hoverPosition = position(hoverOffset);
    const auto completionPosition = position(completionOffset + std::string("first").size());

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(hoverPosition.first) + ",\"character\":" +
        std::to_string(hoverPosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(hoverPosition.first) + ",\"character\":" +
        std::to_string(hoverPosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(completionPosition.first) + ",\"character\":" +
        std::to_string(completionPosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("int sharedValue") != std::string::npos);
    REQUIRE(output.find("string sharedValue") == std::string::npos);
    REQUIRE(output.find("\"start\":{\"line\":1,\"character\":8}") != std::string::npos);
    REQUIRE(output.find("\"label\":\"firstOnly\"") != std::string::npos);
    REQUIRE(output.find("\"label\":\"firstOther\"") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves qualified definitions to the matching owner", "[angelscript][lsp][resolution]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-qualified-policy-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "namespace First {\n"
        "    void choose() {}\n"
        "}\n"
        "namespace Second {\n"
        "    void choose() {}\n"
        "}\n"
        "void run() { First::choose(); Second::choose(); }\n"
        "// Unknown::choose\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto referenceOffset = source.find("First::choose", source.find("void run")) + std::string("First::").size();
    REQUIRE(referenceOffset != std::string::npos);
    const auto secondReferenceOffset = source.find("Second::choose", source.find("void run")) + std::string("Second::").size();
    REQUIRE(secondReferenceOffset != std::string::npos);
    const auto commentReferenceOffset = source.find("Unknown::choose") + std::string("Unknown::").size();
    REQUIRE(commentReferenceOffset != std::string::npos);
    const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + referenceOffset, '\n'));
    const auto lineStart = source.rfind('\n', referenceOffset);
    const auto character = referenceOffset - (lineStart == std::string::npos ? 0 : lineStart + 1);
    const auto secondLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + secondReferenceOffset, '\n'));
    const auto secondLineStart = source.rfind('\n', secondReferenceOffset);
    const auto secondCharacter = secondReferenceOffset - (secondLineStart == std::string::npos ? 0 : secondLineStart + 1);
    const auto commentLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + commentReferenceOffset, '\n'));
    const auto commentLineStart = source.rfind('\n', commentReferenceOffset);
    const auto commentCharacter = commentReferenceOffset - (commentLineStart == std::string::npos ? 0 : commentLineStart + 1);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
        std::to_string(character) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
        std::to_string(character) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(secondLine) + ",\"character\":" +
        std::to_string(secondCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(commentLine) + ",\"character\":" +
        std::to_string(commentCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(commentLine) + ",\"character\":" +
        std::to_string(commentCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hoverResponse = FindResponse(output, 2);
    REQUIRE(hoverResponse.has<jsonxx::Object>("result"));
    const auto hover = hoverResponse.get<jsonxx::Object>("result").get<jsonxx::Object>("contents");
    CHECK(hover.get<jsonxx::String>("value").find("First::choose") != std::string::npos);
    const auto definitionResponse = FindResponse(output, 3);
    REQUIRE(definitionResponse.has<jsonxx::Array>("result"));
    const auto definition = definitionResponse.get<jsonxx::Array>("result");
    REQUIRE(definition.size() == 1);
    const auto location = definition.get<jsonxx::Object>(0).get<jsonxx::Object>("range");
    const auto start = location.get<jsonxx::Object>("start");
    CHECK(start.get<jsonxx::Number>("line") == 1);
    const auto secondDefinition = FindResponse(output, 4).get<jsonxx::Array>("result");
    REQUIRE(secondDefinition.size() == 1);
    CHECK(secondDefinition.get<jsonxx::Object>(0).get<jsonxx::Object>("range").get<jsonxx::Object>("start").get<jsonxx::Number>("line") == 4);
    CHECK(output.find("\"id\":5,\"result\":null") != std::string::npos);
    CHECK(output.find("\"id\":6,\"result\":[]") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP rejects unknown member fallbacks", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-unknown-class-member-test-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class First { void use() { int value = ghost; } }\n"
        "class Second { int ghost; }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto ghostOffset = source.find("ghost");
    REQUIRE(ghostOffset != std::string::npos);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":" + std::to_string(ghostOffset) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":" + std::to_string(ghostOffset) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"id\":2,\"result\":null") != std::string::npos);
    REQUIRE(output.find("\"id\":3,\"result\":[]") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves reflected types without text matches", "[angelscript][lsp][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-reflected-type-lookup-test-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi", std::ios::binary);
        predefined << "namespace NativeNamespace {\n"
                      "    class NativeThing {}\n"
                      "    funcdef void NativeCallback(int callbackArgument);\n"
                      "}\n";
    }
    const std::string source =
        "NativeNamespace::NativeThing value;\n"
        "void use() { callbackArgument; }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto position = [&](const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        return std::pair<std::size_t, std::size_t>{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto addPositionRequest = [&](const int id, const std::string& method, const std::size_t offset)
    {
        const auto [line, character] = position(offset);
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + method +
            "\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"},\"position\":{\"line\":" +
            std::to_string(line) + ",\"character\":" + std::to_string(character) + "}}}");
    };
    addPositionRequest(2, "textDocument/hover", source.find("NativeNamespace"));
    addPositionRequest(3, "textDocument/definition", source.find("NativeNamespace"));
    addPositionRequest(4, "textDocument/hover", source.find("callbackArgument"));
    addPositionRequest(5, "textDocument/definition", source.find("callbackArgument"));
    addPositionRequest(6, "textDocument/hover", source.find("NativeThing"));
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    CHECK(output.find("\"id\":2,\"result\":null") != std::string::npos);
    CHECK(output.find("\"id\":3,\"result\":[]") != std::string::npos);
    CHECK(output.find("\"id\":4,\"result\":null") != std::string::npos);
    CHECK(output.find("\"id\":5,\"result\":[]") != std::string::npos);
    CHECK(output.find("\"id\":6,\"result\":{\"contents\"") != std::string::npos);
    CHECK(output.find("NativeThing") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP clears diagnostics for removed module files", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-stale-diagnostics-test-");
    const auto oldDirectory = root / "old";
    const auto newDirectory = root / "new";
    const auto oldPath = oldDirectory / "main.as";
    std::filesystem::create_directories(oldDirectory);
    std::filesystem::create_directories(newDirectory);
    {
        std::ofstream oldSource(oldPath, std::ios::binary);
        oldSource << "int broken() { return missingName; }\n";
        std::ofstream newSource(newDirectory / "main.as", std::ios::binary);
        newSource << "int valid() { return 1; }\n";
    }

    const auto oldUri = FileUri(oldPath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"old\",\"path\":\"old\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"broken\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeConfiguration\",\"params\":{\"settings\":{\"coppercubeAngelScript\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"new\",\"path\":\"new\"}]}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"uri\":\"" + oldUri + "\",\"diagnostics\":[{") != std::string::npos);
    REQUIRE(output.find("\"uri\":\"" + oldUri + "\",\"diagnostics\":[]") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP orders workspace modules by dependency", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-workspace-test-");
    const auto engine = root / "engine";
    const auto game = root / "game";
    const auto plugin = root / "plugins";
    std::filesystem::create_directories(engine);
    std::filesystem::create_directories(game);
    std::filesystem::create_directories(plugin);
    {
        std::ofstream manifest(root / ".asworkspace");
        manifest << R"({"apiDirectories":[],"modules":[
            {"name":"engine","path":"engine"},
            {"name":"game","path":"game","dependsOn":["engine"]},
            {"name":"plugins","path":"plugins","dependsOn":["game"]}
        ]})";
        std::ofstream engineSource(engine / "engine.as");
        engineSource << "class EngineValue { int value; }\n";
        std::ofstream gameSource(game / "game.as");
        gameSource << "EngineValue makeValue() { EngineValue result; return result; }\n";
        std::ofstream pluginSource(plugin / "plugin.as");
        pluginSource << "EngineValue makePluginValue() { return makeValue(); }\n";
    }

    const auto uri = FileUri(plugin / "plugin.as");
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"EngineValue makePluginValue() { return makeValue(); }\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"makePluginValue\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"name\":\"makePluginValue\"") != std::string::npos);
    REQUIRE(output.find("\"severity\":8") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP honors workspace API overrides", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-default-api-test-");
    const auto scripts = root / "scripts";
    const auto defaultApi = root / "embedded" / "as.predefined";
    const auto overrideApi = root / "project" / "as.predefined";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::filesystem::create_directories(defaultApi.parent_path());
    std::filesystem::create_directories(overrideApi.parent_path());
    {
        std::ofstream file(defaultApi);
        file << "int embeddedSdkValue();\n";
        std::ofstream file2(overrideApi);
        file2 << "int projectSdkValue();\n";
        std::ofstream source(sourcePath);
        source << "int useSdk() { return projectSdkValue(); }\n";
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"defaultApiDirectories\":[\"" +
        JsonEscape(defaultApi.generic_string()) + "\"]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"int useSdk() { return projectSdkValue(); }\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"embeddedSdkValue\"}}");
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeConfiguration\",\"params\":{\"settings\":{\"coppercubeAngelScript\":{\"apiDirectories\":[\"") +
        JsonEscape(overrideApi.generic_string()) + "\"]}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"projectSdkValue\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"id\":2") != std::string::npos);
    REQUIRE(output.find("\"id\":3") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP applies native API type flags", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-flags-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto invalidScripts = root / "invalid";
    const auto apiPath = api / "flags.predefined";
    const auto sourcePath = scripts / "main.as";
    const auto scopedHandlePath = invalidScripts / "scoped.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    std::filesystem::create_directories(invalidScripts);
    {
        std::ofstream declarations(apiPath);
        declarations << "[as_value]\n"
                        "[as_pod]\n"
                        "class LspVector {\n"
                        "    LspVector();\n"
                        "    LspVector opAdd(const LspVector&in other) const;\n"
                        "}\n"
                        "[as_nohandle]\n"
                        "class LspResource {\n"
                        "}\n"
                        "[as_value]\n"
                        "[as_ashandle]\n"
                        "class LspValueHandle {\n"
                        "    LspValueHandle();\n"
                        "    LspValueHandle(int value);\n"
                        "    ~LspValueHandle();\n"
                        "}\n"
                        "[as_scoped]\n"
                        "class LspScoped {\n"
                        "    LspScoped();\n"
                        "}\n"
                        "[as_implicit_handle]\n"
                        "class LspImplicitHandle {\n"
                        "}\n"
                        "[as_gc]\n"
                        "class LspGarbageCollected {\n"
                        "}\n";
        std::ofstream source(sourcePath);
        source << "void use(LspValueHandle@ valueHandle) {\n"
                  "    LspImplicitHandle implicitHandle = null;\n"
                  "    LspScoped scoped;\n"
                  "    LspGarbageCollected@ gc = null;\n"
                  "}\n";
        std::ofstream scopedHandleSource(scopedHandlePath);
        scopedHandleSource << "void invalidScopedHandle(LspScoped@ value) {}\n";
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"" +
        JsonEscape(api.generic_string()) + "\"],\"modules\":[{\"name\":\"flags\",\"path\":\"scripts\"},{\"name\":\"scoped-handles\",\"path\":\"invalid\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"void use(LspValueHandle@ valueHandle) {\\n    LspImplicitHandle implicitHandle = null;\\n    LspScoped scoped;\\n    LspGarbageCollected@ gc = null;\\n}\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"LspVector\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"LspResource\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"id\":2") != std::string::npos);
    REQUIRE(output.find("\"id\":3") != std::string::npos);
    REQUIRE(output.find("RegisterObjectMethod") == std::string::npos);
    REQUIRE(output.find("asINVALID_DECLARATION") == std::string::npos);
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("AngelScript module 'flags' compiled successfully") != std::string::npos);
    REQUIRE(output.find("AngelScript module 'scoped-handles' failed to compile") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP accepts predefined templates without add-ons", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-generic-predefined-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const auto api = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "lsp";
    {
        std::ofstream source(sourcePath);
        source << "class Derived : IEmptyBridge {}\n"
                  "void use() { string value = \"ok\"; }\n";
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"" +
        JsonEscape(api.generic_string()) + "\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"class Derived : IEmptyBridge {}\\nvoid use() { string value = \\\"ok\\\"; }\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("AngelScript analysis engine started successfully") != std::string::npos);
    REQUIRE(output.find("AngelScript module 'game' compiled successfully") != std::string::npos);
    REQUIRE(output.find("Invalid configuration. Verify the registered application interface.") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves script types independent of source file order", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-source-order-");
    const auto scripts = root / "scripts";
    std::filesystem::create_directories(scripts);
    {
        std::ofstream consumer(scripts / "a_consumer.as");
        consumer << "class Consumer { Provider@ getProvider() { return null; } }\n";
        std::ofstream provider(scripts / "z_provider.as");
        provider << "class Provider {}\n";
    }

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"workspace\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("AngelScript module 'workspace' compiled successfully") != std::string::npos);
    REQUIRE(output.find("not a data type") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP preserves module context for clean open files", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-module-context-");
    const auto scripts = root / "scripts";
    const auto basePath = scripts / "base.as";
    const auto derivedPath = scripts / "derived.as";
    std::filesystem::create_directories(scripts);
    {
        std::ofstream base(basePath);
        base << "class Base {}\n"
                "void broken() { int value = ; }\n";
        std::ofstream derived(derivedPath);
        derived << "class Derived : Base {}\n";
    }

    const auto uri = FileUri(derivedPath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"workspace\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"class Derived : Base {}\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Identifier 'Base' is not a data type") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP reports the exact invalid predefined declaration", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-invalid-predefined-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto apiPath = api / "as.predefined";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream declarations(apiPath);
        declarations << "int validApiValue();\n"
                        "int invalidApiValue(? value);\n";
        std::ofstream source(sourcePath);
        source << "void use() {}\n";
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"" +
        JsonEscape(api.generic_string()) + "\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"void use() {}\\n\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") != std::string::npos);
    REQUIRE(output.find("register global function") != std::string::npos);
    REQUIRE(output.find("as.predefined:2") != std::string::npos);
    REQUIRE(output.find("int invalidApiValue(? value)") != std::string::npos);
    REQUIRE(output.find("window/showMessage") != std::string::npos);
    constexpr char environmentNotification[] =
        "AngelScript engine environment has errors. See the Problems window for more information.";
    std::size_t notificationCount = 0;
    for (std::size_t position = output.find(environmentNotification);
         position != std::string::npos;
         position = output.find(environmentNotification, position + 1))
        ++notificationCount;
    REQUIRE(notificationCount == 1);
    REQUIRE(output.find("\"method\":\"textDocument/publishDiagnostics\"") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP accepts the generated project native API", "[angelscript][lsp]")
{
    const auto sourceApi = std::filesystem::path(__FILE__).parent_path() / "fixtures" /
        "coppercube-native-api" / "as.predefined";
    REQUIRE(std::filesystem::exists(sourceApi));

    const auto root = UniqueTempPath("coppercube-angelscript-lsp-project-api-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "empty.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    std::filesystem::copy_file(sourceApi, api / "as.predefined");
    {
        std::ofstream source(sourcePath);
        source << "void use(ISceneNode@ node) {\n"
                  "    array<IAnimator@>@ animators = node.getAllAnimators();\n"
                  "    array<int> values;\n"
                  "    int pathType = int(NodeType::Path);\n"
                  "}\n"
                  "void useConst(const ISceneNode@ node) {\n"
                  "    const array<const IAnimator@>@ animators = node.getAllAnimators();\n"
                  "}\n"
                  "interface IPathSceneNode { void touch(); }\n"
                  "void usePath(ISceneNode@ node) {\n"
                  "    IPathSceneNode@ path = cast<IPathSceneNode@>(node);\n"
                  "}\n"
                  "DynamicBody@ makeBody(ShapeType type, vector3df position) {\n"
                  "    return DynamicBody(type, position, vector3df(0), vector3df(1), 1.0f, true);\n"
                  "}\n"
                  "class ScriptedNode {\n"
                  "    array<IAnimator@>@ getAllAnimators() {\n"
                  "        return cast<ISceneNode@>(this).getAllAnimators();\n"
                  "    }\n"
                  "    const array<const IAnimator@>@ getAllAnimators() const {\n"
                  "        return cast<const ISceneNode@>(this).getAllAnimators();\n"
                  "    }\n"
                  "}\n";
    }

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"" +
        JsonEscape(api.generic_string()) + "\"],\"modules\":[{\"name\":\"workspace\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("Native API registration failed") == std::string::npos);
    REQUIRE(output.find("Invalid configuration") == std::string::npos);
    REQUIRE(output.find("AngelScript module 'workspace' compiled successfully") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP worker provides hover details for script declarations", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-script-hover-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "enum AnimatorKind { AnimatorRotation, AnimatorScale }\n"
        "class ScriptAnimator { int speed; }\n"
        "ScriptAnimator@ createAnimator(AnimatorKind kind) { return null; }\n"
        "void use() { AnimatorKind type = AnimatorRotation; ScriptAnimator@ animator = createAnimator(type); }\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto position = [&](const std::string& token)
    {
        const auto offset = source.find(token);
        REQUIRE(offset != std::string::npos);
        const auto line = static_cast<int>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset == 0 ? 0 : offset - 1);
        return std::pair<int, int>{line, static_cast<int>(offset - (lineStart == std::string::npos ? 0 : lineStart + 1))};
    };
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"capabilities\":{\"textDocument\":{\"hover\":{\"contentFormat\":[\"markdown\"]}}},"
        "\"initializationOptions\":{\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    int id = 2;
    for (const auto& token : {"AnimatorRotation", "ScriptAnimator", "animator", "createAnimator"})
    {
        const auto [line, character] = position(token);
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id++) +
            ",\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" + uri +
            "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
            std::to_string(character) + "}}}");
    }
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("AnimatorKind::AnimatorRotation") != std::string::npos);
    REQUIRE(output.find("class ScriptAnimator") != std::string::npos);
    REQUIRE(output.find("```angelscript\\n") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP uses inferred locals for hover and member completion", "[angelscript][lsp][completion][hover]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-inferred-local-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string initialSource =
        "class HintThing { int value; void touch() {} }\n"
        "class HintOther { int otherValue; }\n"
        "class HintOwner {\n"
        "  HintOwner() {\n"
        "    auto@ Zarray = HintThing();\n"
        "    Zarray.value;\n"
        "  }\n"
        "}\n";
    {
        std::ofstream file(sourcePath);
        file << initialSource;
    }

    const auto positionAt = [](const std::string& text, const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        const auto character = offset - (lineStart == std::string::npos ? 0 : lineStart + 1);
        return std::pair<std::size_t, std::size_t>{line, character};
    };
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(initialSource) + "\"}}}");
    const auto declarationOffset = initialSource.find("Zarray");
    REQUIRE(declarationOffset != std::string::npos);
    const auto [initialHoverLine, initialHoverCharacter] = positionAt(initialSource, declarationOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(initialHoverLine) + ",\"character\":" +
        std::to_string(initialHoverCharacter) + "}}}");

    const std::string incompleteSource =
        "class HintThing { int value; void touch() {} }\n"
        "class HintOther { int otherValue; }\n"
        "class HintOwner {\n"
        "  HintOwner() {\n"
        "    auto@ Zarray = HintThing();\n"
        "    Zarray.\n"
        "  }\n"
        "}\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(incompleteSource) + "\"}]}}");
    const auto incompleteAccess = incompleteSource.find("Zarray.");
    REQUIRE(incompleteAccess != std::string::npos);
    const auto [completionLine, completionCharacter] = positionAt(incompleteSource, incompleteAccess + std::string("Zarray.").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(completionLine) + ",\"character\":" +
        std::to_string(completionCharacter) + "}}}");
    const auto incompleteDeclaration = incompleteSource.find("Zarray");
    const auto [incompleteHoverLine, incompleteHoverCharacter] = positionAt(incompleteSource, incompleteDeclaration);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(incompleteHoverLine) + ",\"character\":" +
        std::to_string(incompleteHoverCharacter) + "}}}");

    const std::string changedInitializerSource =
        "class HintThing { int value; void touch() {} }\n"
        "class HintOther { int otherValue; }\n"
        "class HintOwner {\n"
        "  HintOwner() {\n"
        "    auto@ Zarray = HintOther();\n"
        "    Zarray.\n"
        "  }\n"
        "}\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(changedInitializerSource) + "\"}]}}");
    const auto changedAccess = changedInitializerSource.find("Zarray.");
    REQUIRE(changedAccess != std::string::npos);
    const auto [changedLine, changedCharacter] = positionAt(changedInitializerSource,
        changedAccess + std::string("Zarray.").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(changedLine) + ",\"character\":" +
        std::to_string(changedCharacter) + "}}}");
    const auto changedDeclaration = changedInitializerSource.find("Zarray");
    const auto [changedHoverLine, changedHoverCharacter] = positionAt(changedInitializerSource, changedDeclaration);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(changedHoverLine) + ",\"character\":" +
        std::to_string(changedHoverCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto initialHover = FindResponse(output, 2).get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value");
    CHECK(initialHover.find("HintThing@ Zarray") != std::string::npos);
    CHECK(initialHover.find("property of HintOwner") == std::string::npos);

    const auto completionItems = FindResponse(output, 3).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool hasValue = false;
    bool hasTouch = false;
    for (unsigned int index = 0; index < completionItems.size(); ++index)
    {
        if (!completionItems.has<jsonxx::Object>(index)) continue;
        const auto label = completionItems.get<jsonxx::Object>(index).get<jsonxx::String>("label");
        hasValue = hasValue || label == "value";
        hasTouch = hasTouch || label == "touch";
    }
    CHECK(hasValue);
    CHECK(hasTouch);
    const auto incompleteHover = FindResponse(output, 4).get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value");
    CHECK(incompleteHover.find("HintThing@ Zarray") != std::string::npos);

    const auto changedItems = FindResponse(output, 5).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    for (unsigned int index = 0; index < changedItems.size(); ++index)
    {
        if (!changedItems.has<jsonxx::Object>(index)) continue;
        const auto label = changedItems.get<jsonxx::Object>(index).get<jsonxx::String>("label");
        CHECK(label != "value");
        CHECK(label != "touch");
    }
    const auto changedHover = FindResponse(output, 6).get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value");
    CHECK(changedHover.find("HintThing@ Zarray") == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP refreshes lexical completion after edits without analysis", "[angelscript][lsp][completion]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-lexical-index-refresh-");
    const auto sourcePath = root / "main.as";
    std::filesystem::create_directories(root);
    const std::string initialSource =
        "class OldItem { int oldMember; }\n"
        "void use() { OldItem item; item. }\n";
    {
        std::ofstream file(sourcePath);
        file << initialSource;
    }

    const auto uri = FileUri(sourcePath);
    const auto positionAt = [](const std::string& text, const std::string& access)
    {
        const auto offset = text.find(access);
        REQUIRE(offset != std::string::npos);
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        const auto character = offset + access.size() - (lineStart == std::string::npos ? 0 : lineStart + 1);
        return std::pair<std::size_t, std::size_t>{line, character};
    };

    const std::string changedSource =
        "class NewItem { int newMember; }\n"
        "void use() { NewItem item; item. }\n";
    const auto [initialLine, initialCharacter] = positionAt(initialSource, "item.");
    const auto [changedLine, changedCharacter] = positionAt(changedSource, "item.");
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(initialSource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(initialLine) + ",\"character\":" +
        std::to_string(initialCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(changedSource) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(changedLine) + ",\"character\":" +
        std::to_string(changedCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto labels = [&](const int id)
    {
        std::set<std::string> result;
        const auto items = FindResponse(output, id).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
        for (unsigned int index = 0; index < items.size(); ++index)
            if (items.has<jsonxx::Object>(index))
                result.insert(items.get<jsonxx::Object>(index).get<jsonxx::String>("label"));
        return result;
    };
    CHECK(labels(2).contains("oldMember"));
    CHECK(labels(3).contains("newMember"));
    CHECK_FALSE(labels(3).contains("oldMember"));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves inferred array receivers for hover and completion", "[angelscript][lsp][completion][hover]")
{
    const auto sourceApi = std::filesystem::path(__FILE__).parent_path() / "fixtures" /
        "coppercube-native-api" / "as.predefined";
    REQUIRE(std::filesystem::exists(sourceApi));
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-inferred-array-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    std::filesystem::copy_file(sourceApi, api / "as.predefined");

    const std::string source =
        "class HintThing { int value; void touch() {} }\n"
        "class HintOwner {\n"
        "  HintOwner() {\n"
        "    auto@ Zarray = array<HintThing@>();\n"
        "    Zarray.resize(1);\n"
        "    Zarray[0].touch();\n"
        "  }\n"
        "}\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }
    const auto positionAt = [](const std::string& text, const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        return std::pair<std::size_t, std::size_t>{line,
            offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto declaration = source.find("Zarray");
    REQUIRE(declaration != std::string::npos);
    const auto [hoverLine, hoverCharacter] = positionAt(source, declaration);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(hoverLine) + ",\"character\":" +
        std::to_string(hoverCharacter) + "}}}");

    const std::string arrayMemberSource =
        "class HintThing { int value; void touch() {} }\n"
        "class HintOwner {\n"
        "  HintOwner() {\n"
        "    auto@ Zarray = array<HintThing@>();\n"
        "    Zarray.\n"
        "  }\n"
        "}\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(arrayMemberSource) + "\"}]}}");
    const auto arrayAccess = arrayMemberSource.find("Zarray.");
    REQUIRE(arrayAccess != std::string::npos);
    const auto [arrayLine, arrayCharacter] = positionAt(arrayMemberSource, arrayAccess + std::string("Zarray.").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(arrayLine) + ",\"character\":" +
        std::to_string(arrayCharacter) + "}}}");

    const std::string elementMemberSource =
        "class HintThing { int value; void touch() {} }\n"
        "class HintOwner {\n"
        "  HintOwner() {\n"
        "    auto@ Zarray = array<HintThing@>();\n"
        "    Zarray[0].\n"
        "  }\n"
        "}\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(elementMemberSource) + "\"}]}}");
    const auto elementAccess = elementMemberSource.find("Zarray[0].");
    REQUIRE(elementAccess != std::string::npos);
    const auto [elementLine, elementCharacter] = positionAt(elementMemberSource,
        elementAccess + std::string("Zarray[0].").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(elementLine) + ",\"character\":" +
        std::to_string(elementCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hover = FindResponse(output, 2).get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value");
    CHECK(hover.find("array<HintThing@>@ Zarray") != std::string::npos);
    const auto arrayItems = FindResponse(output, 3).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool hasResize = false;
    for (unsigned int index = 0; index < arrayItems.size(); ++index)
        if (arrayItems.has<jsonxx::Object>(index) &&
            arrayItems.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "resize") hasResize = true;
    CHECK(hasResize);
    const auto elementItems = FindResponse(output, 4).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool hasValue = false;
    bool hasTouch = false;
    for (unsigned int index = 0; index < elementItems.size(); ++index)
    {
        if (!elementItems.has<jsonxx::Object>(index)) continue;
        const auto label = elementItems.get<jsonxx::Object>(index).get<jsonxx::String>("label");
        hasValue = hasValue || label == "value";
        hasTouch = hasTouch || label == "touch";
    }
    CHECK(hasValue);
    CHECK(hasTouch);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP provides compiler-inferred inlay hints", "[angelscript][lsp][inlay]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-inlay-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class HintThing { int value; }\n"
        "void infer() { /* 😀 */ auto count = 42; { auto nested = true; } auto thing = HintThing(); }\n"
        "void inferInt() { auto value = 1; }\n"
        "void inferObject() { auto objectValue = HintThing(); }\n"
        "// auto ignored = 1\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto lineStart = source.find("void infer");
    const auto countStart = source.find("count =", lineStart);
    const auto countEnd = countStart + std::string("count").size();
    const auto countLine = source.substr(lineStart, source.find('\n', lineStart) - lineStart);
    const auto countEndCharacter = Utf16Column(countLine, countEnd - lineStart);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":5,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":" +
        std::to_string(countEndCharacter + 1) + "}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":" +
        std::to_string(countEndCharacter) + "}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"void infer() { auto count = 43; }\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":5,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeConfiguration\",\"params\":{\"settings\":{\"coppercubeAngelScript\":{\"analyzeOnChange\":true}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"void infer() { auto count = ; }\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":1,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    const auto initialize = FindResponse(output, 1);
    REQUIRE(initialize.has<jsonxx::Object>("result"));
    const auto initializeResult = initialize.get<jsonxx::Object>("result");
    REQUIRE(initializeResult.has<jsonxx::Object>("capabilities"));
    REQUIRE(initializeResult.get<jsonxx::Object>("capabilities").has<jsonxx::Boolean>("inlayHintProvider"));
    REQUIRE(initializeResult.get<jsonxx::Object>("capabilities").get<jsonxx::Boolean>("inlayHintProvider"));

    INFO(output);
    const auto hints = ResponseArray(output, 2);
    REQUIRE(hints.size() == 5);
    REQUIRE(hints.get<jsonxx::Object>(0).get<jsonxx::String>("label") == ": int");
    REQUIRE(hints.get<jsonxx::Object>(1).get<jsonxx::String>("label") == ": bool");
    REQUIRE(hints.get<jsonxx::Object>(2).get<jsonxx::String>("label") == ": HintThing@");
    REQUIRE(hints.get<jsonxx::Object>(3).get<jsonxx::String>("label") == ": int");
    REQUIRE(hints.get<jsonxx::Object>(4).get<jsonxx::String>("label") == ": HintThing@");
    const auto countHint = hints.get<jsonxx::Object>(0);
    REQUIRE(countHint.get<jsonxx::Object>("position").get<jsonxx::Number>("line") == 1);
    REQUIRE(countHint.get<jsonxx::Object>("position").get<jsonxx::Number>("character") == countEndCharacter);
    REQUIRE(hints.get<jsonxx::Object>(1).get<jsonxx::Object>("position").get<jsonxx::Number>("line") == 1);
    REQUIRE(hints.get<jsonxx::Object>(3).get<jsonxx::Object>("position").get<jsonxx::Number>("line") == 2);
    REQUIRE(hints.get<jsonxx::Object>(4).get<jsonxx::Object>("position").get<jsonxx::Number>("line") == 3);

    const auto rangedHints = ResponseArray(output, 3);
    REQUIRE(rangedHints.size() == 1);
    REQUIRE(rangedHints.get<jsonxx::Object>(0).get<jsonxx::String>("label") == ": int");
    CHECK(ResponseArray(output, 7).empty());
    REQUIRE(ResponseArray(output, 4).size() == 0);
    REQUIRE(ResponseArray(output, 5).size() == 0);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP provides inlay hints in constructors and destructors", "[angelscript][lsp][inlay]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-behavior-inlay-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class HintThing { int value; }\n"
        "class HintOwner {\n"
        "  HintOwner() { auto count = 42; auto@ object = HintThing(); }\n"
        "  HintOwner(int seed) { auto initialized = seed; }\n"
        "  ~HintOwner() { auto destroyed = true; }\n"
        "}\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":6,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hints = ResponseArray(output, 2);
    REQUIRE(hints.size() == 4);
    REQUIRE(hints.get<jsonxx::Object>(0).get<jsonxx::String>("label") == ": int");
    REQUIRE(hints.get<jsonxx::Object>(1).get<jsonxx::String>("label") == ": HintThing@");
    REQUIRE(hints.get<jsonxx::Object>(2).get<jsonxx::String>("label") == ": int");
    REQUIRE(hints.get<jsonxx::Object>(3).get<jsonxx::String>("label") == ": bool");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP provides inlay hints in inherited and overridden methods", "[angelscript][lsp][inlay]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-method-inlay-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class HintThing { int value; }\n"
        "class HintBase { void inherited() { auto inheritedCount = 1; } void overridden() { auto baseValue = 2; } }\n"
        "class HintDerived : HintBase { void derived() { auto@ object = HintThing(); } void overridden() { auto overrideValue = true; } }\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":4,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hints = ResponseArray(output, 2);
    REQUIRE(hints.size() == 4);
    REQUIRE(hints.get<jsonxx::Object>(0).get<jsonxx::String>("label") == ": int");
    REQUIRE(hints.get<jsonxx::Object>(1).get<jsonxx::String>("label") == ": int");
    REQUIRE(hints.get<jsonxx::Object>(2).get<jsonxx::String>("label") == ": HintThing@");
    REQUIRE(hints.get<jsonxx::Object>(3).get<jsonxx::String>("label") == ": bool");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves inherited methods in hover", "[angelscript][lsp][hover]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-inherited-hover-");
    const auto validScripts = root / "scripts" / "game";
    const auto brokenScripts = root / "scripts" / "broken";
    const auto validPath = validScripts / "main.as";
    const auto brokenPath = brokenScripts / "recovery.as";
    std::filesystem::create_directories(validScripts);
    std::filesystem::create_directories(brokenScripts);
    const std::string validSource =
        "class PositionBase { void setPosition(int pos) {} }\n"
        "class PositionMiddle : PositionBase {}\n"
        "class PositionLeaf : PositionMiddle { void inheritedCall() { setPosition(1); } }\n"
        "class PositionOverride : PositionLeaf {\n"
        "    void setPosition(int pos) {}\n"
        "    void overrideCall() { setPosition(2); }\n"
        "}\n"
        "void use(PositionLeaf@ receiver) { receiver.setPosition(3); }\n";
    const std::string brokenSource =
        "class RecoveryBase { void inheritedPosition(int pos) {} }\n"
        "class RecoveryMiddle : RecoveryBase {}\n"
        "class RecoveryDerived : RecoveryMiddle {\n"
        "    void inheritedCall() { inheritedPosition(4); missingFunction(); }\n"
        "}\n"
        "class RecoveryEmpty { void unrelatedCall() { inheritedPosition(5); } }\n"
        "namespace Left {\n"
        "    class SharedBase { void leftOnly() {} }\n"
        "    class SharedDerived : SharedBase { void call() { leftOnly(); } }\n"
        "}\n"
        "namespace Right {\n"
        "    class SharedBase { void rightOnly() {} }\n"
        "    class SharedDerived : SharedBase { void call() { rightOnly(); } }\n"
        "}\n"
        "class CycleOne : CycleTwo { void cycleCall() { cycleMethod(); } }\n"
        "class CycleTwo : CycleOne { void cycleMethod() {} }\n";
    {
        std::ofstream file(validPath);
        file << validSource;
    }
    {
        std::ofstream file(brokenPath);
        file << brokenSource;
    }

    const auto validUri = FileUri(validPath);
    const auto brokenUri = FileUri(brokenPath);
    const auto positionAt = [](const std::string& source, const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        return std::pair{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto requestHover = [](const int id, const std::string& uri, const std::size_t line,
                                 const std::size_t character) {
        return Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                     ",\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
                     uri + "\"},\"position\":{\"line\":" + std::to_string(line) +
                     ",\"character\":" + std::to_string(character) + "}}}");
    };
    const auto inheritedUse = validSource.find("setPosition", validSource.find("inheritedCall"));
    const auto receiverCall = validSource.find("receiver.setPosition");
    REQUIRE(receiverCall != std::string::npos);
    const auto receiverUse = receiverCall + std::string("receiver.").size();
    const auto overrideUse = validSource.find("setPosition", validSource.find("overrideCall"));
    const auto recoveryUse = brokenSource.find("inheritedPosition", brokenSource.find("inheritedCall"));
    const auto unrelatedUse = brokenSource.find("inheritedPosition", recoveryUse + 1);
    const auto ambiguousUse = brokenSource.find("rightOnly", brokenSource.find("namespace Right"));
    const auto cyclicUse = brokenSource.find("cycleMethod", brokenSource.find("cycleCall"));
    REQUIRE(inheritedUse != std::string::npos);
    REQUIRE(receiverUse != std::string::npos);
    REQUIRE(overrideUse != std::string::npos);
    REQUIRE(recoveryUse != std::string::npos);
    REQUIRE(unrelatedUse != std::string::npos);
    REQUIRE(ambiguousUse != std::string::npos);
    REQUIRE(cyclicUse != std::string::npos);
    const auto [inheritedLine, inheritedCharacter] = positionAt(validSource, inheritedUse);
    const auto [receiverLine, receiverCharacter] = positionAt(validSource, receiverUse);
    const auto [overrideLine, overrideCharacter] = positionAt(validSource, overrideUse);
    const auto [recoveryLine, recoveryCharacter] = positionAt(brokenSource, recoveryUse);
    const auto [unrelatedLine, unrelatedCharacter] = positionAt(brokenSource, unrelatedUse);
    const auto [ambiguousLine, ambiguousCharacter] = positionAt(brokenSource, ambiguousUse);
    const auto [cyclicLine, cyclicCharacter] = positionAt(brokenSource, cyclicUse);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"modules\":[{\"name\":\"game\",\"path\":\"scripts/game\"},"
        "{\"name\":\"broken\",\"path\":\"scripts/broken\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        validUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(validSource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        brokenUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(brokenSource) + "\"}}}");
    input << requestHover(2, validUri, inheritedLine, inheritedCharacter);
    input << requestHover(3, validUri, receiverLine, receiverCharacter);
    input << requestHover(4, validUri, overrideLine, overrideCharacter);
    input << requestHover(5, brokenUri, recoveryLine, recoveryCharacter);
    input << requestHover(6, brokenUri, unrelatedLine, unrelatedCharacter);
    input << requestHover(7, brokenUri, ambiguousLine, ambiguousCharacter);
    input << requestHover(8, brokenUri, cyclicLine, cyclicCharacter);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hoverContents = [&](const int id) {
        const auto response = FindResponse(output, id);
        if (!response.has<jsonxx::Object>("result")) return std::string{};
        const auto result = response.get<jsonxx::Object>("result");
        if (!result.has<jsonxx::Object>("contents")) return std::string{};
        return result.get<jsonxx::Object>("contents").get<jsonxx::String>("value");
    };
    CHECK(hoverContents(2).find("PositionBase") != std::string::npos);
    CHECK(hoverContents(3).find("PositionBase") != std::string::npos);
    CHECK(hoverContents(4).find("PositionOverride") != std::string::npos);
    CHECK(hoverContents(5).find("RecoveryBase") != std::string::npos);
    CHECK(FindResponse(output, 6).has<jsonxx::Null>("result"));
    CHECK(FindResponse(output, 7).has<jsonxx::Null>("result"));
    CHECK(hoverContents(8).find("CycleTwo") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves indexed class fields declared after use", "[angelscript][lsp][hover]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-indexed-field-hover-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "input.asapi");
        predefined << "namespace InputHandler { void KeyboardKeyDown(int keyCode); }\n"
                      "class array<T> { T& opIndex(int index); }\n";
    }
    const std::string source =
        "class KeyMapEntry { int keyCode; }\n"
        "class LocalKeyMapEntry { bool keyCode; }\n"
        "class InputConsumer {\n"
        "    void call() {\n"
        "        InputHandler::KeyboardKeyDown(KeyMap[4].keyCode);\n"
        "        array<LocalKeyMapEntry> KeyMap;\n"
        "        InputHandler::KeyboardKeyDown(KeyMap[4].keyCode);\n"
        "        InputHandler::KeyboardKeyDown(UnknownMap[4].keyCode);\n"
        "        missingFunction();\n"
        "    }\n"
        "    array<KeyMapEntry> KeyMap;\n"
        "}\n";
    {
        std::ofstream script(sourcePath);
        script << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto hoverPosition = [&](const std::string &needle, const std::size_t searchStart = 0) {
        const auto offset = source.find(needle, searchStart);
        REQUIRE(offset != std::string::npos);
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        const auto character = offset - (lineStart == std::string::npos ? 0 : lineStart + 1);
        return std::pair{line, character};
    };
    const auto functionPosition = hoverPosition("KeyboardKeyDown");
    const auto fieldUse = source.find("KeyMap[4].keyCode");
    const auto localUse = source.find("KeyMap[4].keyCode", fieldUse + 1);
    REQUIRE(fieldUse != std::string::npos);
    REQUIRE(localUse != std::string::npos);
    const auto fieldPosition = hoverPosition("keyCode", fieldUse);
    const auto localPosition = hoverPosition("keyCode", localUse);
    const auto completionOffset = fieldUse + std::string("KeyMap[4].").size();
    const auto completionLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + completionOffset, '\n'));
    const auto completionLineStart = source.rfind('\n', completionOffset);
    const auto completionPosition = std::pair{completionLine,
        completionOffset - (completionLineStart == std::string::npos ? 0 : completionLineStart + 1)};
    const auto unknownPosition = hoverPosition("keyCode", source.find("UnknownMap[4].keyCode"));

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto requestHover = [&](const int id, const std::pair<std::size_t, std::size_t> &position) {
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
            ",\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" + uri +
            "\"},\"position\":{\"line\":" + std::to_string(position.first) +
            ",\"character\":" + std::to_string(position.second) + "}}}");
    };
    requestHover(2, functionPosition);
    requestHover(3, fieldPosition);
    requestHover(4, localPosition);
    requestHover(8, unknownPosition);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(completionPosition.first) +
        ",\"character\":" + std::to_string(completionPosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(fieldPosition.first) +
        ",\"character\":" + std::to_string(fieldPosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"KeyMap\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hoverContents = [&](const int id) {
        const auto response = FindResponse(output, id);
        if (!response.has<jsonxx::Object>("result")) return std::string{};
        const auto result = response.get<jsonxx::Object>("result");
        if (!result.has<jsonxx::Object>("contents")) return std::string{};
        return result.get<jsonxx::Object>("contents").get<jsonxx::String>("value");
    };
    CHECK(hoverContents(2).find("KeyboardKeyDown") != std::string::npos);
    CHECK(hoverContents(3).find("int keyCode") != std::string::npos);
    CHECK(hoverContents(3).find("KeyMapEntry") != std::string::npos);
    CHECK(hoverContents(4).find("bool keyCode") != std::string::npos);
    CHECK(hoverContents(4).find("LocalKeyMapEntry") != std::string::npos);
    CHECK(FindResponse(output, 8).has<jsonxx::Null>("result"));
    const auto completion = FindResponse(output, 7).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool hasKeyCodeCompletion = false;
    for (unsigned int index = 0; index < completion.size(); ++index)
        if (completion.has<jsonxx::Object>(index) &&
            completion.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "keyCode")
            hasKeyCodeCompletion = true;
    CHECK(hasKeyCodeCompletion);
    CHECK(FindResponse(output, 6).get<jsonxx::Array>("result").size() > 0);
    const auto definition = FindResponse(output, 9).get<jsonxx::Array>("result");
    REQUIRE(definition.size() == 1);
    const auto definitionStart = definition.get<jsonxx::Object>(0).get<jsonxx::Object>("range").get<jsonxx::Object>("start");
    CHECK(definitionStart.get<jsonxx::Number>("line") == 0);
    CHECK(output.find("Module 'game' failed") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP compiles the real engine module and a dependent game module", "[angelscript][lsp][integration]")
{
    const std::filesystem::path repository = std::filesystem::path(__FILE__).parent_path() /
        "fixtures" / "workspace";
    const auto enginePath = repository / "Engine";
    const auto sharedPath = repository / "shared";

    const auto gameRoot = UniqueTempPath("coppercube-angelscript-lsp-real-game-");
    std::filesystem::create_directories(gameRoot);
    const auto gamePath = gameRoot / "main.as";
    const std::string source =
        "shared class AnimatorRotation;\n"
        "shared IAnimator@ createFlaceAnimator(const int type, IrrAPI::SceneSystem::SceneManager@ newManager);\n"
        "void useEngineAnimator() { AnimatorRotation@ animator = null; IAnimator@ base = createFlaceAnimator(100, null); }\n";
    {
        std::ofstream file(gamePath);
        file << source;
    }

    const auto uri = FileUri(gamePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(repository) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"engine\",\"paths\":[\"" +
        JsonEscape(sharedPath.generic_string()) + "\",\"" + JsonEscape(enginePath.generic_string()) +
        "\"]},{\"name\":\"game\",\"path\":\"" + JsonEscape(gameRoot.generic_string()) +
        "\",\"dependsOn\":[\"engine\"]}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":1,\"character\":28}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    REQUIRE(output.find("\"id\":2,\"result\":{\"contents\"") != std::string::npos);
    REQUIRE(output.find("createFlaceAnimator") != std::string::npos);
    REQUIRE(output.find("\"id\":3,\"result\":{\"data\":[") != std::string::npos);
    std::filesystem::remove_all(gameRoot);
}

TEST_CASE("AngelScript signature help tracks overloads and nested arguments", "[angelscript][lsp][signature]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-signature-overloads-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class Overloaded { void hit(int first) {} void hit(int first, int second) {} }\n"
        "class OtherOverload { void hit(double only) {} }\n"
        "int nested(int first, int second) { return first + second; }\n"
        "void use(Overloaded@ thing, OtherOverload@ other, int value) { thing.hit(value, nested(1, 2)); }\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto positionAt = [](const std::string &text, const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        const auto byteColumn = offset - (lineStart == std::string::npos ? 0 : lineStart + 1);
        const auto lineText = text.substr(lineStart == std::string::npos ? 0 : lineStart + 1,
            text.find('\n', offset) == std::string::npos ? std::string::npos :
            text.find('\n', offset) - (lineStart == std::string::npos ? 0 : lineStart + 1));
        return std::pair<std::size_t, std::size_t>{line, Utf16Column(lineText, byteColumn)};
    };
    const auto uri = FileUri(sourcePath);
    const auto nestedCall = source.find("nested(1, 2)");
    REQUIRE(nestedCall != std::string::npos);
    const auto innerPosition = positionAt(source, nestedCall + std::string("nested(1, ").size());
    const auto outerPosition = positionAt(source, nestedCall + std::string("nested(1, 2)").size());
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/signatureHelp\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(innerPosition.first) + ",\"character\":" +
        std::to_string(innerPosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/signatureHelp\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(outerPosition.first) + ",\"character\":" +
        std::to_string(outerPosition.second) + "}}}");
    const auto unknownSource = source + "void unknown() { missing(1); }\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(unknownSource) + "\"}]}}");
    const auto unknownCall = unknownSource.find("missing(");
    REQUIRE(unknownCall != std::string::npos);
    const auto unknownPosition = positionAt(unknownSource, unknownCall + std::string("missing(").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/signatureHelp\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(unknownPosition.first) + ",\"character\":" +
        std::to_string(unknownPosition.second) + "}}}");
    const auto incompleteSource = source + "void unfinished(Overloaded@ thing, int value) { thing.hit(value, ";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(incompleteSource) + "\"}]}}");
    const auto incompletePosition = positionAt(incompleteSource, incompleteSource.size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/signatureHelp\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(incompletePosition.first) + ",\"character\":" +
        std::to_string(incompletePosition.second) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto innerResponse = FindResponse(output, 2).get<jsonxx::Object>("result");
    REQUIRE(innerResponse.has<jsonxx::Array>("signatures"));
    const auto innerSignatures = innerResponse.get<jsonxx::Array>("signatures");
    REQUIRE(innerSignatures.size() == 1);
    CHECK(innerResponse.get<jsonxx::Number>("activeParameter") == 1);
    const auto outerResponse = FindResponse(output, 3).get<jsonxx::Object>("result");
    REQUIRE(outerResponse.has<jsonxx::Array>("signatures"));
    const auto outerSignatures = outerResponse.get<jsonxx::Array>("signatures");
    REQUIRE(outerSignatures.size() == 2);
    CHECK(outerResponse.get<jsonxx::Number>("activeParameter") == 1);

    std::vector<std::size_t> parameterCounts;
    bool hasFirstParameter = false;
    bool hasSecondParameter = false;
    for (unsigned int index = 0; index < outerSignatures.size(); ++index)
    {
        const auto signature = outerSignatures.get<jsonxx::Object>(index);
        const auto label = signature.get<jsonxx::String>("label");
        hasFirstParameter = hasFirstParameter || label.find("first") != std::string::npos;
        hasSecondParameter = hasSecondParameter || label.find("second") != std::string::npos;
        REQUIRE(signature.has<jsonxx::Array>("parameters"));
        const auto parameters = signature.get<jsonxx::Array>("parameters");
        parameterCounts.push_back(parameters.size());
        for (unsigned int parameterIndex = 0; parameterIndex < parameters.size(); ++parameterIndex) {
            REQUIRE(parameters.has<jsonxx::Object>(parameterIndex));
            const auto parameter = parameters.get<jsonxx::Object>(parameterIndex);
            REQUIRE(parameter.has<jsonxx::String>("label"));
            CHECK_FALSE(parameter.get<jsonxx::String>("label").empty());
        }
    }
    CHECK(hasFirstParameter);
    CHECK(hasSecondParameter);
    std::ranges::sort(parameterCounts);
    CHECK(parameterCounts == std::vector<std::size_t>{1, 2});
    CHECK(FindResponse(output, 4).get<jsonxx::Value>("result").is<jsonxx::Null>());
    const auto incomplete = FindResponse(output, 5).get<jsonxx::Object>("result");
    REQUIRE(incomplete.has<jsonxx::Array>("signatures"));
    CHECK(incomplete.get<jsonxx::Number>("activeParameter") == 1);
    CHECK(incomplete.get<jsonxx::Array>("signatures").size() == 2);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP signature help renders reflected parameter modifiers", "[angelscript][lsp][signature]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-signature-modifiers-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "namespace NativeSignatures { void send(int count, const int &in value); }\n";
    }
    const std::string source =
        "class Modifier {}\n"
        "void update(const Modifier &in input, Modifier &out output, Modifier &inout total, int fallback = 7) {}\n"
        "void use() { Modifier modifier; Modifier value; update(modifier, value, value, 7); "
        "NativeSignatures::send(1, 2); }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto callStart = source.find("update(modifier");
    REQUIRE(callStart != std::string::npos);
    const auto callOffset = callStart + std::string("update(").size();
    const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + callOffset, '\n'));
    const auto lineStart = source.rfind('\n', callOffset);
    const auto character = callOffset - (lineStart == std::string::npos ? 0 : lineStart + 1);
    const auto nativeCall = source.find("NativeSignatures::send(");
    REQUIRE(nativeCall != std::string::npos);
    const auto nativeOffset = nativeCall + std::string("NativeSignatures::send(1, ").size();
    const auto nativeLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + nativeOffset, '\n'));
    const auto nativeLineStart = source.rfind('\n', nativeOffset);
    const auto nativeCharacter = nativeOffset - (nativeLineStart == std::string::npos ? 0 : nativeLineStart + 1);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/signatureHelp\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
        std::to_string(character) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/signatureHelp\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(nativeLine) + ",\"character\":" +
        std::to_string(nativeCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto result = FindResponse(output, 2).get<jsonxx::Object>("result");
    REQUIRE(result.has<jsonxx::Array>("signatures"));
    const auto signatures = result.get<jsonxx::Array>("signatures");
    REQUIRE(signatures.size() >= 1);
    const auto signature = signatures.get<jsonxx::Object>(0);
    REQUIRE(signature.has<jsonxx::Array>("parameters"));
    const auto parameters = signature.get<jsonxx::Array>("parameters");
    REQUIRE(parameters.size() == 4);
    const auto labelAt = [&](const unsigned int index) {
        REQUIRE(parameters.has<jsonxx::Object>(index));
        return parameters.get<jsonxx::Object>(index).get<jsonxx::String>("label");
    };
    CHECK(labelAt(0) == "const Modifier &in input");
    CHECK(labelAt(1) == "Modifier &out output");
    CHECK(labelAt(2) == "Modifier &inout total");
    CHECK(labelAt(3) == "int fallback = 7");

    const auto nativeResult = FindResponse(output, 3).get<jsonxx::Object>("result");
    REQUIRE(nativeResult.has<jsonxx::Array>("signatures"));
    const auto nativeSignatures = nativeResult.get<jsonxx::Array>("signatures");
    REQUIRE(nativeSignatures.size() == 1);
    CHECK(nativeResult.get<jsonxx::Number>("activeParameter") == 1);
    const auto nativeParameters = nativeSignatures.get<jsonxx::Object>(0).get<jsonxx::Array>("parameters");
    REQUIRE(nativeParameters.size() == 2);
    CHECK(nativeParameters.get<jsonxx::Object>(0).get<jsonxx::String>("label") == "int count");
    CHECK(nativeParameters.get<jsonxx::Object>(1).get<jsonxx::String>("label") == "const int &in value");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP suggests target types for implicit numeric conversions", "[angelscript][lsp][inlay]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-conversion-inlay-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "void convert(int source) {\n"
        "    float converted = source;\n"
        "    int unchanged = source;\n"
        "}\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto rhsOffset = source.find("= source") + 2;
    const auto lineStart = source.rfind('\n', rhsOffset);
    const auto rhsLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + rhsOffset, '\n'));
    const auto rhsCharacter = Utf16Column(source.substr(lineStart + 1, source.find('\n', rhsOffset) - lineStart - 1),
        rhsOffset - lineStart - 1);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":4,\"character\":0}}}}");
    const std::string incomplete = "void convert(int source) { float converted = ; }\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(incomplete) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":2,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hints = ResponseArray(output, 2);
    REQUIRE(hints.size() == 1);
    const auto castHint = hints.get<jsonxx::Object>(0);
    CHECK(castHint.get<jsonxx::String>("label") == "(float)");
    CHECK(castHint.get<jsonxx::Boolean>("paddingRight"));
    CHECK(castHint.get<jsonxx::Object>("position").get<jsonxx::Number>("line") == rhsLine);
    CHECK(castHint.get<jsonxx::Object>("position").get<jsonxx::Number>("character") == rhsCharacter);
    CHECK(ResponseArray(output, 3).empty());
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP reports compiler-observed implicit conversions", "[angelscript][lsp][inlay]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-compiler-conversion-inlay-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "float globalConverted = 1;\n"
        "void take(float value) {}\n"
        "void take(float value, int tag) {}\n"
        "void takeBase(BaseNode@ value) {}\n"
        "void takeBaseRef(BaseNode &in value) {}\n"
        "void takeInterface(IMarker@ value) {}\n"
        "void takeObjectTarget(ObjectTarget@ value) {}\n"
        "float convertReturn(int returnValue) { return returnValue; }\n"
        "void convertAll(int source) {\n"
        "    take(source);\n"
        "    float assigned = source;\n"
        "    float arithmetic = source + 1.0f;\n"
        "    float explicitCast = float(source);\n"
        "}\n"
        "class Convertible { float opImplConv() const { return 1.0f; } }\n"
        "float convertObject(Convertible value) { return value; }\n"
        "class Box { Box(float value) {} }\n"
        "Box convertPrimitive(float value) { return value; }\n"
        "class BaseNode {}\n"
        "interface IMarker {}\n"
        "class DerivedNode : BaseNode, IMarker { void registerSelf() { takeBase(@this); } }\n"
        "class ObjectTarget {}\n"
        "class ObjectCast { ObjectTarget@ opImplCast() { return ObjectTarget(); } }\n"
        "class ObjectHolder { ObjectCast@ value; }\n"
        "class BodyObject {}\n"
        "class ParticleObject { BodyObject@ body; }\n"
        "class NumericHolder { int amount; }\n"
        "void meaningfulConversions(int source, int64 wide, float fraction, DerivedNode@ derived, "
        "DerivedNode &in derivedRef, ObjectCast@ objectCast, ObjectHolder@ holder, ParticleObject@ particle, "
        "BodyObject@ body, NumericHolder@ numericHolder) {\n"
        "    uint signedToUnsigned = source;\n"
        "    float integerToFloat = source;\n"
        "    int narrowed = wide;\n"
        "    int64 widened = source;\n"
        "    double widenedFloat = fraction;\n"
        "    const int constantSource = source;\n"
        "    uint constantVariableConversion = constantSource;\n"
        "    float propertyConversion = numericHolder.amount;\n"
        "    uint literalUnsigned = 10;\n"
        "    float literalFloat = 10;\n"
        "    float literalExpression = 1 + 2;\n"
        "    takeBase(derived);\n"
        "    takeBaseRef(derivedRef);\n"
        "    takeInterface(derived);\n"
        "    takeObjectTarget(objectCast);\n"
        "    takeObjectTarget(holder.value);\n"
        "    @particle.body = body;\n"
        "}\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto boundaryOffset = source.find("source", source.find("float assigned"));
    REQUIRE(boundaryOffset != std::string::npos);
    const auto boundaryLine = static_cast<std::size_t>(std::count(source.begin(), source.begin() + boundaryOffset, '\n'));
    const auto boundaryLineStart = source.rfind('\n', boundaryOffset);
    const auto boundaryCharacter = Utf16Column(
        source.substr(boundaryLineStart == std::string::npos ? 0 : boundaryLineStart + 1,
                      source.find('\n', boundaryOffset) - (boundaryLineStart == std::string::npos ? 0 : boundaryLineStart + 1)),
        boundaryOffset - (boundaryLineStart == std::string::npos ? 0 : boundaryLineStart + 1));
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":80,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"range\":{\"start\":{\"line\":" + std::to_string(boundaryLine) +
        ",\"character\":0},\"end\":{\"line\":" + std::to_string(boundaryLine) + ",\"character\":" +
        std::to_string(boundaryCharacter) + "}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hints = ResponseArray(output, 2);
    const auto hasHintAt = [&](const std::size_t offset, const std::string& label)
    {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset) == std::string::npos ? 0 : source.rfind('\n', offset) + 1;
        const auto lineEnd = source.find('\n', lineStart);
        const auto character = Utf16Column(source.substr(lineStart, lineEnd - lineStart), offset - lineStart);
        for (unsigned int index = 0; index < hints.size(); ++index)
        {
            const auto hint = hints.get<jsonxx::Object>(index);
            const auto position = hint.get<jsonxx::Object>("position");
            if (position.get<jsonxx::Number>("line") == line &&
                position.get<jsonxx::Number>("character") == character &&
                hint.get<jsonxx::String>("label") == label)
                return true;
        }
        return false;
    };
    const auto hasAnyHintAt = [&](const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset) == std::string::npos ? 0 : source.rfind('\n', offset) + 1;
        const auto lineEnd = source.find('\n', lineStart);
        const auto character = Utf16Column(source.substr(lineStart, lineEnd - lineStart), offset - lineStart);
        for (unsigned int index = 0; index < hints.size(); ++index)
        {
            const auto position = hints.get<jsonxx::Object>(index).get<jsonxx::Object>("position");
            if (position.get<jsonxx::Number>("line") == line &&
                position.get<jsonxx::Number>("character") == character)
                return true;
        }
        return false;
    };

    CHECK_FALSE(hasHintAt(source.find('1', source.find("globalConverted")), "(float)"));
    CHECK(hasHintAt(source.find("source", source.find("take(source)")), "(float)"));
    CHECK(hasHintAt(source.find("source", source.find("float assigned")), "(float)"));
    CHECK(hasHintAt(source.find("returnValue", source.find("return returnValue")), "(float)"));
    CHECK(hasHintAt(source.find("source", source.find("source + 1.0f")), "(float)"));
    CHECK_FALSE(hasHintAt(source.find("value", source.find("return value")), "(float)"));
    CHECK_FALSE(hasHintAt(source.find("value", source.find("return value", source.find("convertPrimitive"))), "(Box)"));
    CHECK_FALSE(hasHintAt(source.find("source", source.find("float(source)")), "(float)"));
    CHECK(hasHintAt(source.find("source;", source.find("uint signedToUnsigned")), "(uint)"));
    CHECK(hasHintAt(source.find("source;", source.find("float integerToFloat")), "(float)"));
    CHECK(hasHintAt(source.find("wide;", source.find("int narrowed")), "(int)"));
    CHECK_FALSE(hasHintAt(source.find("source;", source.find("int64 widened")), "(int64)"));
    CHECK_FALSE(hasHintAt(source.find("fraction;", source.find("double widenedFloat")), "(double)"));
    CHECK(hasHintAt(source.find("constantSource;", source.find("constantVariableConversion")), "(uint)"));
    CHECK(hasHintAt(source.find("numericHolder.amount", source.find("propertyConversion")), "(float)"));
    CHECK_FALSE(hasHintAt(source.find("10", source.find("literalUnsigned")), "(uint)"));
    CHECK_FALSE(hasHintAt(source.find("10", source.find("literalFloat")), "(float)"));
    CHECK_FALSE(hasHintAt(source.find("1", source.find("literalExpression")), "(float)"));
    CHECK(hasHintAt(source.find("derived);", source.find("takeBase(derived)")), "(BaseNode@)"));
    CHECK(hasHintAt(source.find("derivedRef)", source.find("takeBaseRef(derivedRef)")), "(BaseNode)"));
    CHECK(hasHintAt(source.find("derived);", source.find("takeInterface(derived)")), "(IMarker@)"));
    CHECK(hasHintAt(source.find("objectCast);", source.find("takeObjectTarget(objectCast)")), "(ObjectTarget@)"));
    CHECK(hasHintAt(source.find("holder.value", source.find("takeObjectTarget(holder.value)")), "(ObjectTarget@)"));
    CHECK_FALSE(hasHintAt(source.find("particle.body", source.find("@particle.body")), "(BodyObject@)"));
    CHECK_FALSE(hasAnyHintAt(source.find("particle.body", source.find("@particle.body"))));
    const auto thisOffset = source.find("this", source.find("takeBase(@this)"));
    CHECK(hasHintAt(thisOffset, "(BaseNode@)"));
    CHECK_FALSE(hasHintAt(thisOffset, "(DerivedNode@)"));
    CHECK(ResponseArray(output, 4).empty());
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript analysis preserves callable metadata through JSON", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-typed-analysis-");
    const auto scripts = root / "scripts";
    const auto broken = root / "broken";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::filesystem::create_directories(broken);
    const std::string source =
        "int add(int left, int right = 2) { return left + right; }\n"
        "class Modifier {}\n"
        "class ModifierBase {}\n"
        "class ModifierChild : ModifierBase {}\n"
        "void update(const Modifier &in input, Modifier &out output, Modifier &inout total) {}\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }
    {
        std::ofstream file(broken / "main.as");
        file << "void fail() { missingFunction(); }\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.modules = {
        {"game", {"scripts"}, {}},
        {"broken", {"broken"}, {"game"}}
    };
    request.openDocuments.push_back({sourcePath.string(), source});

    AnalysisEngine typedEngine;
    const auto typedResult = AnalyzeAngelScriptRequest(request, &typedEngine);
    std::string diagnosticMessages;
    for (const auto& diagnostic : typedResult.diagnostics)
        diagnosticMessages += diagnostic.message + "\n";
    INFO(diagnosticMessages);
    REQUIRE(typedResult.engineReady);
    REQUIRE(typedResult.modules.size() == 2);
    CHECK(typedResult.modules[0].name == "game");
    CHECK(typedResult.modules[0].success);
    CHECK(typedResult.modules[1].name == "broken");
    CHECK_FALSE(typedResult.modules[1].success);
    CHECK_FALSE(typedResult.modules[1].diagnostics.empty());
    CHECK(typedResult.error == "Module 'broken' failed.");
    CHECK_FALSE(typedResult.modules[1].diagnostics.front().empty());

    const auto function = std::ranges::find_if(typedResult.symbols,
        [](const AnalysisSymbol& symbol) { return symbol.name == "add" && symbol.kind == "function"; });
    REQUIRE(function != typedResult.symbols.end());
    REQUIRE(function->parameters.size() == 2);
    CHECK(function->parameters[0].type == "int");
    CHECK(function->parameters[0].name == "left");
    CHECK(function->parameters[1].type == "int");
    CHECK(function->parameters[1].name == "right");
    CHECK(function->parameters[1].defaultArgument == "2");
    const auto update = std::ranges::find_if(typedResult.symbols,
        [](const AnalysisSymbol& symbol) { return symbol.name == "update" && symbol.kind == "function"; });
    REQUIRE(update != typedResult.symbols.end());
    REQUIRE(update->parameters.size() == 3);
    CHECK((update->parameters[0].flags & 3u) == 1u);
    CHECK((update->parameters[0].flags & 4u) == 4u);
    CHECK((update->parameters[1].flags & 3u) == 2u);
    CHECK((update->parameters[2].flags & 3u) == 3u);
    const auto derivedType = std::ranges::find_if(typedResult.symbols,
    [](const AnalysisSymbol& symbol) { return symbol.name == "ModifierChild" && symbol.kind == "class"; });
    REQUIRE(derivedType != typedResult.symbols.end());
    CHECK(derivedType->baseType == "ModifierBase");

    const auto requestJson = "{\"root\":\"" + JsonEscape(root.string()) +
        "\",\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"},"
        "{\"name\":\"broken\",\"paths\":[\"broken\"],\"dependsOn\":[\"game\"]}],"
        "\"openDocuments\":[{\"path\":\"" + JsonEscape(sourcePath.string()) + "\",\"text\":\"" +
        JsonEscape(source) + "\"}]}";
    AnalysisEngine compatibilityEngine;
    const auto compatibilityResult = AnalyzeAngelScriptRequest(requestJson, &compatibilityEngine);
    CHECK(SerializeAnalysisResult(typedResult) == compatibilityResult);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript result serializer preserves the complete compact wire format", "[angelscript][worker][analysis]")
{
    AnalysisResult result;
    result.diagnostics.push_back({"diag\"\\path", 7, 9, 2, "line\n\t"});

    AnalysisSymbol symbol;
    symbol.name = "na\"me\\\n";
    symbol.kind = "function";
    symbol.detail = "int run()";
    symbol.owner = "Owner";
    symbol.type = "int";
    symbol.returnType = "float";
    symbol.path = "source.as";
    symbol.row = 2;
    symbol.column = 3;
    symbol.nativeApi = true;
    symbol.locals = {{"local", "int"}};
    symbol.parameters.push_back({"float", "value", "1\"x", 5});
    symbol.accessorProperty = true;
    symbol.propertyGetter = true;
    symbol.objectMember = true;
    symbol.baseType = "Base\tType";
    result.symbols.push_back(std::move(symbol));

    result.conversions.push_back({"convert.as", 4294967297ull, "int", "float"});
    result.nativeApiFiles.push_back("api\".asapi");
    result.modules.push_back({"game", true, 0, {"scripts/\"main\n.as"}, {}});
    result.modules.push_back({"broken", false, 1, {}, {"missing\t"}});
    result.status = "error";
    result.error = "failed\n\"";
    result.engineReady = true;

    const std::string expected =
        "{\"diagnostics\":[{\"path\":\"diag\\\"\\\\path\",\"row\":7,\"column\":9,\"severity\":2,\"message\":\"line\\n\\t\"}],"
        "\"symbols\":[{\"name\":\"na\\\"me\\\\\\n\",\"kind\":\"function\",\"detail\":\"int run()\",\"owner\":\"Owner\","
        "\"type\":\"int\",\"returnType\":\"float\",\"path\":\"source.as\",\"row\":2,\"column\":3,\"nativeApi\":true,"
        "\"accessorProperty\":true,\"propertyGetter\":true,\"objectMember\":true,\"baseType\":\"Base\\tType\","
        "\"locals\":[{\"name\":\"local\",\"type\":\"int\"}],\"parameters\":[{\"type\":\"float\",\"name\":\"value\","
        "\"defaultArgument\":\"1\\\"x\",\"flags\":5}]}],\"conversions\":[{\"path\":\"convert.as\",\"offset\":4294967297,"
        "\"sourceType\":\"int\",\"targetType\":\"float\"}],\"nativeApiFiles\":[\"api\\\".asapi\"],"
        "\"modules\":[{\"name\":\"game\",\"success\":true,\"diagnosticCount\":0,\"sources\":[\"scripts/\\\"main\\n.as\"],"
        "\"diagnostics\":[]},{\"name\":\"broken\",\"success\":false,\"diagnosticCount\":1,\"sources\":[],"
        "\"diagnostics\":[\"missing\\t\"]}],\"status\":\"error\",\"error\":\"failed\\n\\\"\",\"engineReady\":true}";
    CHECK(SerializeAnalysisResult(result) == expected);
}

TEST_CASE("AngelScript JSON request compatibility semantics", "[angelscript][worker][analysis]")
{
    AnalysisRequest request;
    const std::string text = R"({
        "root":"workspace",
        "projectFile":"workspace.asproject",
        "apiDirectories":[],
        "defaultApiDirectories":["defaults",7],
        "modules":[
            {"name":"", "path":"ignored", "paths":["scripts",8], "dependsOn":["base",false]},
            "not a module"
        ],
        "openDocuments":[
            {"path":"main.as", "text":"void main() {}"},
            3,
            {"path":4}
        ]
    })";
    REQUIRE(analysis_json::ParseRequest(text, request));
    CHECK(request.root == "workspace");
    CHECK(request.projectFile == "workspace.asproject");
    CHECK(request.apiDirectoriesProvided);
    CHECK(request.apiDirectories.empty());
    CHECK(request.defaultApiDirectories == std::vector<std::string>{"defaults"});
    REQUIRE(request.modules.size() == 1);
    CHECK(request.modules[0].name.empty());
    CHECK(request.modules[0].paths == std::vector<std::string>{"scripts"});
    CHECK(request.modules[0].dependencies == std::vector<std::string>{"base"});
    REQUIRE(request.openDocuments.size() == 2);
    CHECK(request.openDocuments[0].path == "main.as");
    CHECK(request.openDocuments[0].text == "void main() {}");
    CHECK(request.openDocuments[1].path.empty());
    CHECK(request.openDocuments[1].text.empty());

    CHECK_FALSE(analysis_json::ParseRequest("{malformed", request));
    CHECK(request.root == "workspace");
    CHECK(AnalyzeAngelScriptRequest("{malformed", nullptr) ==
          "{\"diagnostics\":[],\"error\":\"Invalid analysis request JSON.\"}");
}

TEST_CASE("AngelScript worker shares source discovery while preserving root policies", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-source-discovery-");
    const auto scripts = root / "scripts";
    const auto excludedScripts = scripts / "test";
    const auto nativeApi = root / "native.asapi";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(excludedScripts);
    {
        std::ofstream file(nativeApi, std::ios::binary);
        file << "int nativeAmount(float value);\n";
    }
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << "int useNativeAmount() { return nativeAmount(); }\n";
    }
    {
        std::ofstream file(excludedScripts / "ignored.as", std::ios::binary);
        file << "int excludedScript() { return missingName; }\n";
    }
    {
        std::ofstream configuration(root / "workspace.asproject", std::ios::binary);
        configuration << "{\"modules\":[{\"paths\":[\"scripts\"]}]}";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.projectFile = "workspace.asproject";
    request.apiDirectoriesProvided = true;
    request.apiDirectories.push_back(nativeApi.string());
    request.openDocuments.push_back({nativeApi.string(), "int nativeAmount();\n"});

    AnalysisEngine engine;
    const auto result = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(result.engineReady);
    REQUIRE(result.modules.size() == 1);
    CHECK(result.modules[0].name == "scripts");
    CHECK(result.modules[0].success);
    REQUIRE(result.modules[0].sources.size() == 1);
    CHECK(std::filesystem::path(result.modules[0].sources.front()).filename() == "main.as");
    REQUIRE(result.nativeApiFiles.size() == 1);
    CHECK(std::filesystem::path(result.nativeApiFiles.front()).filename() == "native.asapi");
    CHECK(std::any_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "nativeAmount" && symbol.kind == "function" && symbol.nativeApi;
    }));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript worker reuses engine state until native API sources change", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-engine-reuse-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    const auto apiPath = api / "native.asapi";
    const auto scriptPath = scripts / "main.as";
    {
        std::ofstream file(apiPath, std::ios::binary);
        file << "int nativeBeforeChange();\n";
    }
    {
        std::ofstream file(scriptPath, std::ios::binary);
        file << "int useNative() { return nativeAfterChange(); }\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.apiDirectoriesProvided = true;
    request.apiDirectories.push_back("api");
    request.modules.push_back({"game", {"scripts"}, {}});

    AnalysisEngine engine;
    const auto beforeChange = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(beforeChange.engineReady);
    REQUIRE(beforeChange.modules.size() == 1);
    CHECK_FALSE(beforeChange.modules.front().success);

    {
        std::ofstream file(apiPath, std::ios::binary | std::ios::trunc);
        file << "int nativeAfterChange();\n";
    }
    const auto afterChange = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(afterChange.engineReady);
    REQUIRE(afterChange.modules.size() == 1);
    CHECK(afterChange.modules.front().success);
    CHECK(std::any_of(afterChange.symbols.begin(), afterChange.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "nativeAfterChange" && symbol.nativeApi;
    }));

    const auto repeated = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(repeated.engineReady);
    REQUIRE(repeated.modules.size() == 1);
    CHECK(repeated.modules.front().success);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript worker masks initialized global declarations by token span", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-global-masking-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto firstPath = scripts / "a.as";
    const auto secondPath = scripts / "b.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream file(api / "native.asapi", std::ios::binary);
        file << "int nativeAmount;\n"
                "int nativeFunction(int value);\n";
    }
    {
        std::ofstream file(firstPath, std::ios::binary);
        file << "external shared int nativeFunction(int value);\n"
                "int afterExternalDeclaration = 6;\n"
                "int duplicateAmount = 1;\n"
                "void useLocal() { int nativeAmount = 2; }\n"
                "namespace Scoped { int nativeAmount = 5; }\n";
    }
    {
        std::ofstream file(secondPath, std::ios::binary);
        file << "    int nativeAmount =\n"
                "        3;\n"
                "    int duplicateAmount =\n"
                "        4;\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.apiDirectoriesProvided = true;
    request.apiDirectories.push_back(api.string());
    request.modules.push_back({"game", {"scripts"}, {}});

    AnalysisEngine engine;
    const auto result = AnalyzeAngelScriptRequest(request, &engine);
    std::string diagnostics;
    for (const auto& diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.engineReady);
    REQUIRE(result.modules.size() == 1);
    CHECK(result.modules.front().success);
    CHECK(std::any_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "afterExternalDeclaration" && symbol.kind == "variable";
    }));
    CHECK(std::any_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "nativeAmount" && symbol.kind == "variable" && symbol.owner == "Scoped";
    }));
    const auto localFunction = std::find_if(result.symbols.begin(), result.symbols.end(),
        [](const AnalysisSymbol& symbol) { return symbol.name == "useLocal" && symbol.kind == "function"; });
    REQUIRE(localFunction != result.symbols.end());
    CHECK(std::any_of(localFunction->locals.begin(), localFunction->locals.end(), [](const auto& local) {
        return local.first == "nativeAmount";
    }));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript worker loads exported native configurations from overlays", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-native-config-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto configPath = api / "native.asconfig";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream file(configPath, std::ios::binary);
        file << "func \"int staleNativeAmount()\"\n";
    }
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << "int useNativeAmount() { return Native::nativeAmount(3.0f); }\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.apiDirectoriesProvided = true;
    request.apiDirectories.push_back(api.string());
    request.modules.push_back({"game", {"scripts"}, {}});
    const auto exportedConfig = "//" + std::string(1200, 'x') +
        "\nnamespace \"Native\"\nfunc \"int nativeAmount(float)\"\nnamespace \"\"\n";
    request.openDocuments.push_back({configPath.string(), exportedConfig});

    AnalysisEngine engine;
    const auto result = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(result.engineReady);
    REQUIRE(result.modules.size() == 1);
    CHECK(result.modules.front().success);
    REQUIRE(result.nativeApiFiles.size() == 1);
    CHECK(std::filesystem::path(result.nativeApiFiles.front()).filename() == "native.asconfig");
    CHECK(std::any_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "nativeAmount" && symbol.nativeApi;
    }));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript worker reports invalid exported native configurations", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-invalid-native-config-");
    const auto api = root / "api";
    std::filesystem::create_directories(api);
    {
        std::ofstream file(api / "native.asconfig", std::ios::binary);
        file << "func \"int invalidNative(\"\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.apiDirectoriesProvided = true;
    request.apiDirectories.push_back(api.string());

    AnalysisEngine engine;
    const auto result = AnalyzeAngelScriptRequest(request, &engine);
    CHECK_FALSE(result.engineReady);
    CHECK(result.status == "error");
    CHECK(result.error.find("native.asconfig") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript worker resolves included files from open-document overlays", "[angelscript][worker][analysis]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-include-overlay-");
    const auto scripts = root / "scripts";
    const auto shared = root / "shared";
    const auto mainPath = scripts / "main.as";
    const auto overlayScriptPath = scripts / "overlay.as";
    const auto includePath = shared / "included.as";
    std::filesystem::create_directories(scripts);
    std::filesystem::create_directories(shared);
    {
        std::ofstream file(mainPath);
        file << "#include \"../shared/included.as\"\n"
                "void callIncluded() { includedFunction(); }\n";
    }
    {
        std::ofstream file(includePath);
        file << "void staleIncludedFunction() { missingFunction(); }\n";
    }
    {
        std::ofstream file(overlayScriptPath);
        file << "void staleOverlayFunction() { missingFunction(); }\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.modules.push_back({"game", {"scripts"}, {}});
    request.openDocuments.push_back({includePath.string(), "void includedFunction() {}\n"});
    request.openDocuments.push_back({overlayScriptPath.string(), ""});

    AnalysisEngine scriptingEngine;
    const auto result = AnalyzeAngelScriptRequest(request, &scriptingEngine);
    REQUIRE(result.engineReady);
    REQUIRE(result.modules.size() == 1);
    CHECK(result.modules[0].success);
    REQUIRE(result.modules[0].sources.size() == 2);
    CHECK(std::any_of(result.modules[0].sources.begin(), result.modules[0].sources.end(), [](const std::string& path) {
        return std::filesystem::path(path).filename() == "overlay.as";
    }));
    CHECK(result.modules[0].diagnostics.empty());
    CHECK(std::any_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "includedFunction" && symbol.kind == "function";
    }));
    CHECK(std::none_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "staleIncludedFunction";
    }));
    CHECK(std::none_of(result.symbols.begin(), result.symbols.end(), [](const AnalysisSymbol& symbol) {
        return symbol.name == "staleOverlayFunction";
    }));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP references and rename follow semantic identity", "[angelscript][lsp]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-identity-test-");
    const auto scripts = root / "scripts";
    const auto mainPath = scripts / "main.as";
    const auto otherPath = scripts / "other.as";
    std::filesystem::create_directories(scripts);
    const std::string mainSource =
        "int sharedValue;\r\n"
        "class FirstOwner { int item; }\r\n"
        "class SecondOwner { int item; }\r\n"
        "void shadows() {\r\n"
        "    /* 😀 */ int local = 1;\r\n"
        "    local++;\r\n"
        "    { int local = 2; local++; }\r\n"
        "    local++;\r\n"
        "}\r\n"
        "void useMembers(FirstOwner@ first, SecondOwner@ second) { first.item++; second.item++; unknown.item++; }\r\n"
        "void useShared() { sharedValue++; }\r\n"
        "void pick(int value) {}\r\n"
        "void pick(float value) {}\r\n"
        "void useOverload() { pick(1); }\r\n";
    const std::string otherSource = "void useSharedElsewhere() { sharedValue++; }\r\n";
    {
        std::ofstream file(mainPath, std::ios::binary);
        file << mainSource;
    }
    {
        std::ofstream file(otherPath, std::ios::binary);
        file << otherSource;
    }

    const auto mainUri = FileUri(mainPath);
    const auto otherUri = FileUri(otherPath);
    const auto positionAt = [](const std::string& source, const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        const auto start = lineStart == std::string::npos ? 0 : lineStart + 1;
        std::size_t character = 0;
        for (auto index = start; index < offset;) {
            const auto lead = static_cast<unsigned char>(source[index]);
            const std::size_t size = (lead & 0x80) == 0 ? 1 : (lead & 0xE0) == 0xC0 ? 2 :
                (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
            character += size == 4 ? 2 : 1;
            index += std::min(size, offset - index);
        }
        return std::pair{line, character};
    };
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        mainUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(mainSource) + "\"}}}");

    const auto outerLocal = mainSource.find("    local++;");
    const auto outerLocalDeclarationStart = mainSource.find("int local = 1");
    const auto firstMemberBase = mainSource.find("first.item");
    const auto unknownMemberBase = mainSource.find("unknown.item");
    const auto sharedDeclaration = mainSource.find("sharedValue");
    const auto overloadUse = mainSource.find("pick(1)");
    REQUIRE(outerLocal != std::string::npos);
    REQUIRE(outerLocalDeclarationStart != std::string::npos);
    const auto outerLocalDeclaration = outerLocalDeclarationStart + std::string("int ").size();
    REQUIRE(firstMemberBase != std::string::npos);
    REQUIRE(unknownMemberBase != std::string::npos);
    REQUIRE(sharedDeclaration != std::string::npos);
    REQUIRE(overloadUse != std::string::npos);
    const auto [localLine, localCharacter] = positionAt(mainSource, outerLocalDeclaration);
    const auto [outerLocalUseLine, outerLocalUseCharacter] = positionAt(mainSource, outerLocal + 4);
    const auto [localDeclarationLine, localDeclarationCharacter] = positionAt(mainSource, outerLocalDeclaration);
    const auto [memberLine, memberCharacter] = positionAt(mainSource, firstMemberBase + std::string("first.").size());
    const auto [unknownLine, unknownCharacter] = positionAt(mainSource, unknownMemberBase + std::string("unknown.").size());
    const auto [sharedLine, sharedCharacter] = positionAt(mainSource, sharedDeclaration);
    const auto [overloadLine, overloadCharacter] = positionAt(mainSource, overloadUse);
    const std::string shiftedMainSource = "// moved after the compiler snapshot\n" + mainSource;
    const auto shiftedSharedDeclaration = shiftedMainSource.find("sharedValue");
    const auto shiftedOuterLocalUse = shiftedMainSource.find("    local++;");
    REQUIRE(shiftedSharedDeclaration != std::string::npos);
    REQUIRE(shiftedOuterLocalUse != std::string::npos);
    const auto [shiftedSharedLine, shiftedSharedCharacter] = positionAt(shiftedMainSource, shiftedSharedDeclaration);
    const auto [shiftedOuterLocalUseLine, shiftedOuterLocalUseCharacter] =
        positionAt(shiftedMainSource, shiftedOuterLocalUse + 4);

    const auto requestPosition = [](const int id, const std::string& method, const std::string& uri,
                                    const std::size_t line, const std::size_t character,
                                    const std::string& extra = {}) {
        return Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + method +
            "\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"},\"position\":{\"line\":" +
            std::to_string(line) + ",\"character\":" + std::to_string(character) + "}" + extra + "}}");
    };
    input << requestPosition(2, "textDocument/references", mainUri, localLine, localCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(3, "textDocument/rename", mainUri, localLine, localCharacter,
                             ",\"newName\":\"renamedLocal\"");
    input << requestPosition(4, "textDocument/references", mainUri, memberLine, memberCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(5, "textDocument/rename", mainUri, memberLine, memberCharacter,
                             ",\"newName\":\"renamedItem\"");
    input << requestPosition(6, "textDocument/references", mainUri, unknownLine, unknownCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(7, "textDocument/rename", mainUri, unknownLine, unknownCharacter,
                             ",\"newName\":\"unsafeRename\"");
    input << requestPosition(8, "textDocument/references", mainUri, sharedLine, sharedCharacter,
                             ",\"context\":{\"includeDeclaration\":false}");
    input << requestPosition(9, "textDocument/references", mainUri, sharedLine, sharedCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(10, "textDocument/references", mainUri, overloadLine, overloadCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(11, "textDocument/rename", mainUri, overloadLine, overloadCharacter,
                             ",\"newName\":\"unsafePick\"");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        mainUri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(shiftedMainSource) + "\"}]}}");
    input << requestPosition(12, "textDocument/references", mainUri, shiftedSharedLine, shiftedSharedCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(13, "textDocument/references", mainUri, shiftedOuterLocalUseLine,
                             shiftedOuterLocalUseCharacter,
                             ",\"context\":{\"includeDeclaration\":true}");
    input << requestPosition(15, "textDocument/rename", mainUri, shiftedSharedLine, shiftedSharedCharacter,
                             ",\"newName\":\"renamedShared\"");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"shutdown\",\"params\":null}");

    std::istringstream requests(input.str());
    std::ostringstream output;
    RunAngelScriptLsp(requests, output);

    CHECK(ResponseArray(output.str(), 2).size() == 3);
    bool foundUtf16DeclarationRange = false;
    const auto localReferences = ResponseArray(output.str(), 2);
    for (unsigned int index = 0; index < localReferences.size(); ++index) {
        if (!localReferences.has<jsonxx::Object>(index)) continue;
        const auto reference = localReferences.get<jsonxx::Object>(index);
        if (reference.get<jsonxx::String>("uri") != mainUri) continue;
        const auto start = reference.get<jsonxx::Object>("range").get<jsonxx::Object>("start");
        if (start.get<jsonxx::Number>("line") == localDeclarationLine &&
            start.get<jsonxx::Number>("character") == localDeclarationCharacter)
            foundUtf16DeclarationRange = true;
    }
    CHECK(foundUtf16DeclarationRange);
    CHECK(FindResponse(output.str(), 3).get<jsonxx::Object>("result").get<jsonxx::Object>("changes")
              .get<jsonxx::Array>(mainUri).size() == 3);
    CHECK(ResponseArray(output.str(), 4).size() == 2);
    CHECK(FindResponse(output.str(), 5).get<jsonxx::Object>("result").get<jsonxx::Object>("changes")
              .get<jsonxx::Array>(mainUri).size() == 2);
    CHECK(ResponseArray(output.str(), 6).empty());
    CHECK(FindResponse(output.str(), 7).has<jsonxx::Null>("result"));
    CHECK(ResponseArray(output.str(), 8).size() == 2);
    CHECK(ResponseArray(output.str(), 9).size() == 3);
    const auto sharedReferences = ResponseArray(output.str(), 9);
    bool foundCrossDocumentReference = false;
    for (unsigned int index = 0; index < sharedReferences.size(); ++index)
        if (sharedReferences.has<jsonxx::Object>(index) &&
            sharedReferences.get<jsonxx::Object>(index).get<jsonxx::String>("uri") == otherUri)
            foundCrossDocumentReference = true;
    CHECK(foundCrossDocumentReference);
    CHECK(ResponseArray(output.str(), 10).empty());
    CHECK(FindResponse(output.str(), 11).has<jsonxx::Null>("result"));
    CHECK(ResponseArray(output.str(), 12).size() == 3);
    CHECK(ResponseArray(output.str(), 13).size() == 3);
    const auto closedFileRename = FindResponse(output.str(), 15).get<jsonxx::Object>("result").get<jsonxx::Object>("changes");
    REQUIRE(closedFileRename.has<jsonxx::Array>(otherUri));
    CHECK(closedFileRename.get<jsonxx::Array>(otherUri).size() == 1);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP hovers script and registered parameters", "[angelscript][lsp][hover]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-parameter-hover-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "native.asapi");
        predefined << "class NativeNodeInformation {\n"
                      "    int nodeId;\n"
                      "    void refresh();\n"
                      "}\n";
    }
    const std::string source =
        "class ScriptNodeInformation { int scriptId; void refresh() {} }\n"
        "void inspect(ScriptNodeInformation &in scriptInfo, NativeNodeInformation &in nodeInfo, "
        "NativeNodeInformation &out outputInfo, NativeNodeInformation &inout totalInfo) {\n"
        "    NativeNodeInformation nativeLocal;\n"
        "    ScriptNodeInformation scriptLocal;\n"
        "    nodeInfo.refresh();\n"
        "    nodeInfo.nodeId;\n"
        "    scriptInfo.refresh();\n"
        "    nativeLocal.refresh();\n"
        "    scriptLocal.refresh();\n"
        "    // unknownReceiver.refresh();\n"
        "}\n";
    {
        std::ofstream file(sourcePath);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const std::string editPrefix = "// changed unsaved buffer\n";
    const auto incompleteSource = editPrefix + source + "void unfinished(";
    const auto positionAt = [](const std::string &text, const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset);
        return std::pair{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto currentPositionAt = [&](const std::size_t sourceOffset) {
        return positionAt(incompleteSource, editPrefix.size() + sourceOffset);
    };
    const auto nthPosition = [&](const std::string &needle, const std::size_t occurrence) {
        auto offset = std::string::npos;
        std::size_t start = 0;
        for (std::size_t index = 0; index <= occurrence; ++index) {
            offset = source.find(needle, start);
            REQUIRE(offset != std::string::npos);
            start = offset + needle.size();
        }
        return currentPositionAt(offset);
    };
    const auto scriptParameter = nthPosition("scriptInfo", 0);
    const auto scriptParameterUse = nthPosition("scriptInfo", 1);
    const auto nativeParameter = nthPosition("nodeInfo", 0);
    const auto nativeParameterUse = nthPosition("nodeInfo", 1);
    const auto outputParameter = nthPosition("outputInfo", 0);
    const auto inoutParameter = nthPosition("totalInfo", 0);
    const auto nativeLocal = nthPosition("nativeLocal", 0);
    const auto nativeLocalUse = nthPosition("nativeLocal", 1);
    const auto scriptLocal = nthPosition("scriptLocal", 0);
    const auto scriptLocalUse = nthPosition("scriptLocal", 1);
    const auto nativeMethod = currentPositionAt(source.find("refresh", source.find("nodeInfo.refresh")));
    const auto scriptMethod = currentPositionAt(source.find("refresh", source.find("scriptInfo.refresh")));
    const auto nativeProperty = currentPositionAt(source.find("nodeId", source.find("nodeInfo.nodeId")));
    const auto unknownMember = currentPositionAt(source.find("refresh", source.find("unknownReceiver.refresh")));
    REQUIRE(source.find("unknownReceiver.refresh") != std::string::npos);
    const auto completionOffset = source.find("nodeInfo.refresh") + std::string("nodeInfo.").size();
    const auto completion = currentPositionAt(completionOffset);
    const auto nativeParameterOffset = source.find("nodeInfo");
    const auto [nativeDeclarationLine, nativeDeclarationCharacter] = currentPositionAt(nativeParameterOffset);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[\"api\"],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(incompleteSource) + "\"}]}}");
    const auto requestPosition = [&](const int id, const std::string &method,
                                     const std::pair<std::size_t, std::size_t> &position,
                                     const std::string &extra = {}) {
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + method +
            "\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"},\"position\":{\"line\":" +
            std::to_string(position.first) + ",\"character\":" + std::to_string(position.second) + "}" + extra + "}}");
    };
    requestPosition(2, "textDocument/hover", nativeParameter);
    requestPosition(3, "textDocument/hover", nativeParameterUse);
    requestPosition(4, "textDocument/hover", scriptParameter);
    requestPosition(5, "textDocument/hover", scriptParameterUse);
    requestPosition(6, "textDocument/hover", nativeLocal);
    requestPosition(7, "textDocument/hover", nativeLocalUse);
    requestPosition(8, "textDocument/hover", scriptLocal);
    requestPosition(9, "textDocument/hover", scriptLocalUse);
    requestPosition(10, "textDocument/hover", nativeMethod);
    requestPosition(11, "textDocument/hover", scriptMethod);
    requestPosition(12, "textDocument/hover", nativeProperty);
    requestPosition(13, "textDocument/hover", unknownMember);
    requestPosition(14, "textDocument/hover", outputParameter);
    requestPosition(15, "textDocument/hover", inoutParameter);
    requestPosition(16, "textDocument/completion", completion);
    requestPosition(17, "textDocument/definition", nativeParameterUse);
    requestPosition(18, "textDocument/references", nativeParameterUse, ",\"context\":{\"includeDeclaration\":true}");
    requestPosition(19, "textDocument/rename", nativeParameterUse, ",\"newName\":\"renamedNodeInfo\"");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hoverContents = [&](const int id) {
        const auto response = FindResponse(output, id);
        if (!response.has<jsonxx::Object>("result")) return std::string{};
        const auto result = response.get<jsonxx::Object>("result");
        if (!result.has<jsonxx::Object>("contents")) return std::string{};
        return result.get<jsonxx::Object>("contents").get<jsonxx::String>("value");
    };
    CHECK(hoverContents(2).find("NativeNodeInformation") != std::string::npos);
    CHECK(hoverContents(2).find("nodeInfo") != std::string::npos);
    CHECK(hoverContents(3).find("NativeNodeInformation") != std::string::npos);
    CHECK(hoverContents(4).find("ScriptNodeInformation") != std::string::npos);
    CHECK(hoverContents(5).find("ScriptNodeInformation") != std::string::npos);
    CHECK(hoverContents(6).find("NativeNodeInformation") != std::string::npos);
    CHECK(hoverContents(7).find("NativeNodeInformation") != std::string::npos);
    CHECK(hoverContents(8).find("ScriptNodeInformation") != std::string::npos);
    CHECK(hoverContents(9).find("ScriptNodeInformation") != std::string::npos);
    CHECK(hoverContents(10).find("refresh") != std::string::npos);
    CHECK(hoverContents(11).find("refresh") != std::string::npos);
    CHECK(hoverContents(12).find("nodeId") != std::string::npos);
    CHECK(FindResponse(output, 13).has<jsonxx::Null>("result"));
    CHECK(hoverContents(14).find("outputInfo") != std::string::npos);
    CHECK(hoverContents(15).find("totalInfo") != std::string::npos);

    bool foundNativeCompletion = false;
    const auto completionItems = FindResponse(output, 16).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    for (unsigned int index = 0; index < completionItems.size(); ++index)
        if (completionItems.has<jsonxx::Object>(index) &&
            completionItems.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "refresh")
            foundNativeCompletion = true;
    CHECK(foundNativeCompletion);

    const auto definition = ResponseArray(output, 17);
    REQUIRE(definition.size() == 1);
    const auto definitionStart = definition.get<jsonxx::Object>(0).get<jsonxx::Object>("range").get<jsonxx::Object>("start");
    CHECK(definitionStart.get<jsonxx::Number>("line") == nativeDeclarationLine);
    CHECK(definitionStart.get<jsonxx::Number>("character") == nativeDeclarationCharacter);
    CHECK(ResponseArray(output, 18).size() == 3);
    const auto renamedEdits = FindResponse(output, 19).get<jsonxx::Object>("result").get<jsonxx::Object>("changes")
        .get<jsonxx::Array>(uri);
    CHECK(renamedEdits.size() == 3);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript completion limits receiver items and uses UTF-16 edits", "[angelscript][lsp][completion]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-completion-limits-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class Target { int memberA; int memberB; int memberC; }\n"
        "class Unrelated { int memberElse; }\n"
        "void use() { string emoji = \"😀\"; Target target; target.mem; }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }

    const auto uri = FileUri(sourcePath);
    const auto prefixStart = source.find("mem;");
    REQUIRE(prefixStart != std::string::npos);
    const auto cursorOffset = prefixStart + 3;
    const auto lineStart = source.rfind('\n', prefixStart) + 1;
    const auto lineEnd = source.find('\n', lineStart);
    const auto lineText = source.substr(lineStart, lineEnd - lineStart);
    const auto cursorCharacter = Utf16Column(lineText, cursorOffset - lineStart);
    const auto expectedStart = Utf16Column(lineText, prefixStart - lineStart);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"maxCompletionItems\":2,"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":2,\"character\":" + std::to_string(cursorCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto items = FindResponse(output, 2).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    REQUIRE(items.size() == 2);
    REQUIRE(items.has<jsonxx::Object>(0));
    REQUIRE(items.has<jsonxx::Object>(1));
    const auto first = items.get<jsonxx::Object>(0);
    const auto second = items.get<jsonxx::Object>(1);
    CHECK(first.get<jsonxx::String>("label") == "memberA");
    CHECK(second.get<jsonxx::String>("label") == "memberB");
    for (const auto &item : {first, second}) {
        const auto textEdit = item.get<jsonxx::Object>("textEdit");
        const auto range = textEdit.get<jsonxx::Object>("range");
        const auto start = range.get<jsonxx::Object>("start");
        const auto end = range.get<jsonxx::Object>("end");
        CHECK(start.get<jsonxx::Number>("line") == 2);
        CHECK(start.get<jsonxx::Number>("character") == expectedStart);
        CHECK(end.get<jsonxx::Number>("line") == 2);
        CHECK(end.get<jsonxx::Number>("character") == cursorCharacter);
        CHECK(textEdit.get<jsonxx::String>("newText") == item.get<jsonxx::String>("label"));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript workspace symbols refresh after edits", "[angelscript][lsp][workspace-symbol]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-workspace-symbol-refresh-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string initialSource = "class OldMarker { int oldField; }\n";
    const std::string editedSource = "class NewMarker { int newField; }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << initialSource;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(initialSource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"OldMark\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(editedSource) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"oldmark\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"NEWMARK\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto initialSymbols = ResponseArray(output, 2);
    REQUIRE(initialSymbols.size() == 1);
    CHECK(initialSymbols.get<jsonxx::Object>(0).get<jsonxx::String>("name") == "OldMarker");
    CHECK(ResponseArray(output, 3).empty());
    const auto editedSymbols = ResponseArray(output, 4);
    REQUIRE(editedSymbols.size() == 1);
    const auto editedSymbol = editedSymbols.get<jsonxx::Object>(0);
    CHECK(editedSymbol.get<jsonxx::String>("name") == "NewMarker");
    CHECK(editedSymbol.get<jsonxx::Object>("location").get<jsonxx::String>("uri") == uri);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript diagnostics follow save configuration and close", "[angelscript][lsp][diagnostics]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-diagnostic-lifecycle-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string validSource = "void use() { int value; value = 1; }\n";
    const std::string invalidSource = "void use() { int value; value = int; }\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << validSource;
    }

    const auto uri = FileUri(sourcePath);
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(invalidSource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(validSource) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didSave\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(invalidSource) + "\"}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didSave\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeConfiguration\",\"params\":{\"settings\":{"
        "\"coppercubeAngelScript\":{\"enableDiagnostics\":false}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeConfiguration\",\"params\":{\"settings\":{"
        "\"coppercubeAngelScript\":{\"enableDiagnostics\":true}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didClose\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto failureV1 = "\"uri\":\"" + uri + "\",\"version\":1,\"diagnostics\":[{";
    const auto clearV2 = "\"uri\":\"" + uri + "\",\"version\":2,\"diagnostics\":[]";
    const auto failureV3 = "\"uri\":\"" + uri + "\",\"version\":3,\"diagnostics\":[{";
    const auto clearWithoutVersion = "\"uri\":\"" + uri + "\",\"diagnostics\":[]";
    const auto initialFailure = output.find(failureV1);
    const auto savedClear = output.find(clearV2);
    const auto savedFailure = output.find(failureV3);
    REQUIRE(initialFailure != std::string::npos);
    REQUIRE(savedClear != std::string::npos);
    REQUIRE(savedFailure != std::string::npos);
    CHECK(initialFailure < savedClear);
    CHECK(savedClear < savedFailure);
    const auto disabledClear = output.find(clearWithoutVersion, savedFailure);
    REQUIRE(disabledClear != std::string::npos);
    const auto reenabledFailure = output.find(failureV3, savedFailure + failureV3.size());
    REQUIRE(reenabledFailure != std::string::npos);
    CHECK(disabledClear < reenabledFailure);
    const auto closeClear = output.find(clearWithoutVersion, disabledClear + clearWithoutVersion.size());
    REQUIRE(closeClear != std::string::npos);
    CHECK(reenabledFailure < closeClear);
    CHECK(output.find(failureV3, closeClear) == std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript highlights separate shadowed declarations and refresh on edits", "[angelscript][lsp][highlight]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-highlight-identity-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const std::string source =
        "class First { int member; }\n"
        "class Second { int member; }\n"
        "void use() {\n"
        "    int value = 1;\n"
        "    value = 2;\n"
        "    { int value = 3; value = 4; }\n"
        "    First first; Second second;\n"
        "    first.member = 5;\n"
        "    second.member = 6;\n"
        "    missing = missing;\n"
        "    // missing\n"
        "}\n";
    const auto uri = FileUri(sourcePath);
    auto positionAt = [](const std::string& text, const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        return std::pair<std::size_t, std::size_t>{line,
            offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto addHighlight = [&](const int id, const std::string& text, const std::string& context,
                                  const std::string& name)
    {
        const auto contextOffset = text.find(context);
        REQUIRE(contextOffset != std::string::npos);
        const auto offset = text.find(name, contextOffset);
        REQUIRE(offset != std::string::npos);
        const auto [line, character] = positionAt(text, offset);
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
            ",\"method\":\"textDocument/documentHighlight\",\"params\":{\"textDocument\":{\"uri\":\"" + uri +
            "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
            std::to_string(character) + "}}}");
    };
    addHighlight(2, source, "int value = 1", "value");
    addHighlight(3, source, "int value = 3", "value");
    addHighlight(4, source, "first.member", "member");
    addHighlight(5, source, "second.member", "member");
    addHighlight(6, source, "missing =", "missing");
    addHighlight(7, source, "// missing", "missing");

    const std::string edited = "void updated() { int fresh; fresh = 2; }\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"" + JsonEscape(edited) + "\"}]}}");
    addHighlight(8, edited, "int fresh", "fresh");
    const std::string incomplete = "void unfinished() { int partial";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":3},\"contentChanges\":[{\"text\":\"" + JsonEscape(incomplete) + "\"}]}}");
    addHighlight(9, incomplete, "int partial", "partial");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    for (const int id : {2, 3, 4, 5, 6, 8}) CHECK(ResponseArray(output, id).size() == 2);
    CHECK(ResponseArray(output, 7).empty());
    REQUIRE(ResponseArray(output, 9).size() == 1);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves native cast receivers", "[angelscript][lsp][hover]")
{
    const auto projectRoot = std::filesystem::path(__FILE__).parent_path() / "testproject";
    const auto sourcePath = projectRoot / "Engine" / "nodes" / "BaseScriptedSceneNode.as";
    REQUIRE(std::filesystem::exists(projectRoot / ".vscode" / "settings.json"));
    std::ifstream sourceFile(sourcePath, std::ios::binary);
    REQUIRE(sourceFile);
    std::ostringstream sourceBuffer;
    sourceBuffer << sourceFile.rdbuf();
    const auto source = sourceBuffer.str();
    const auto uri = FileUri(sourcePath);
    const auto childSourcePath = projectRoot / "Engine" / "nodes" / "ccb" / "PathSceneNode.as";
    std::ifstream childSourceFile(childSourcePath, std::ios::binary);
    REQUIRE(childSourceFile);
    std::ostringstream childSourceBuffer;
    childSourceBuffer << childSourceFile.rdbuf();
    const auto childSource = childSourceBuffer.str();
    const auto childUri = FileUri(childSourcePath);
    const auto hooksSourcePath = projectRoot / "Engine" / "EngineNativeHooks.as";
    std::ifstream hooksSourceFile(hooksSourcePath, std::ios::binary);
    REQUIRE(hooksSourceFile);
    std::ostringstream hooksSourceBuffer;
    hooksSourceBuffer << hooksSourceFile.rdbuf();
    const auto hooksSource = hooksSourceBuffer.str();
    const auto hooksUri = FileUri(hooksSourcePath);
    const auto inlayPath = projectRoot / "Engine" / "nodes" / "LspPropertyInteractionRegression.as";
    const auto inlayUri = FileUri(inlayPath);
    const std::string inlaySource = "void inspectProperty(PathSceneNode@ node) {\n    auto box = node.BoundingBox;\n}\n";
    const auto receiverEdgePath = projectRoot / "Engine" / "nodes" / "LspReceiverEdgeCases.as";
    const auto receiverEdgeUri = FileUri(receiverEdgePath);
    const std::string receiverEdgeSource = "void inspectReceivers(ISceneNode@ node) {\n"
        "    (node).getNodeBoundingBox();\n"
        "    cast<const ISceneNode@>(node).getNodeBoundingBox();\n"
        "}\n";
    const auto incompleteCastPath = projectRoot / "LspIncompleteCast.as";
    const auto incompleteCastUri = FileUri(incompleteCastPath);
    const std::string incompleteCastSource = "void incompleteCast() {\n    cast<const ISceneNode@>(\n}\n";
    const auto positionAt = [](const std::string& text, const std::size_t offset)
    {
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto lineStart = text.rfind('\n', offset == 0 ? 0 : offset - 1);
        return std::pair<std::size_t, std::size_t>{line,
            offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(projectRoot) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[\"NativeAPI\"],"
        "\"modules\":[{\"name\":\"ASRuntimeHelpers\",\"path\":\"Engine\"},{\"name\":\"game\",\"paths\":[\"shared\",\"game\"],"
        "\"dependsOn\":[\"ASRuntimeHelpers\"]}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        childUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(childSource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        hooksUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(hooksSource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        inlayUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(inlaySource) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        receiverEdgeUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(receiverEdgeSource) + "\"}}}");
    const auto addHover = [&](const int id, const std::string& context, const std::string& method)
    {
        const auto contextOffset = source.find(context);
        REQUIRE(contextOffset != std::string::npos);
        const auto offset = source.find(method, contextOffset);
        REQUIRE(offset != std::string::npos);
        const auto [line, character] = positionAt(source, offset);
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
            ",\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" + uri +
            "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
            std::to_string(character) + "}}}");
    };
    addHover(2, "cast<const ISceneNode@>(this).getNodeBoundingBox", "getNodeBoundingBox");
    addHover(3, "cast<ISceneNode@>(this).setNodeBoundingBox", "setNodeBoundingBox");
    addHover(4, "cast<const ISceneNode@>(this).getName", "getName");
    const auto getterCall = source.find("cast<const ISceneNode@>(this).getNodeBoundingBox");
    REQUIRE(getterCall != std::string::npos);
    const auto completionOffset = getterCall + std::string("cast<const ISceneNode@>(this).").size();
    const auto [completionLine, completionCharacter] = positionAt(source, completionOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":" + std::to_string(completionLine) + ",\"character\":" +
        std::to_string(completionCharacter) + "}}}");
    const auto parenthesizedMethod = receiverEdgeSource.find("getNodeBoundingBox");
    REQUIRE(parenthesizedMethod != std::string::npos);
    const auto [parenthesizedLine, parenthesizedCharacter] = positionAt(receiverEdgeSource, parenthesizedMethod);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        receiverEdgeUri + "\"},\"position\":{\"line\":" + std::to_string(parenthesizedLine) + ",\"character\":" +
        std::to_string(parenthesizedCharacter) + "}}}");
    const auto edgeCast = receiverEdgeSource.find("cast<const ISceneNode@>(node).");
    REQUIRE(edgeCast != std::string::npos);
    const auto edgeCompletionOffset = edgeCast + std::string("cast<const ISceneNode@>(node).").size();
    const auto [edgeCompletionLine, edgeCompletionCharacter] = positionAt(receiverEdgeSource, edgeCompletionOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        receiverEdgeUri + "\"},\"position\":{\"line\":" + std::to_string(edgeCompletionLine) + ",\"character\":" +
        std::to_string(edgeCompletionCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        incompleteCastUri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" +
        JsonEscape(incompleteCastSource) + "\"}}}");
    const auto incompleteCast = incompleteCastSource.find("cast<const ISceneNode@>(\n");
    REQUIRE(incompleteCast != std::string::npos);
    const auto incompleteCastOffset = incompleteCast + std::string("cast<const ISceneNode@>(").size();
    const auto [incompleteCastLine, incompleteCastCharacter] = positionAt(incompleteCastSource, incompleteCastOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        incompleteCastUri + "\"},\"position\":{\"line\":" + std::to_string(incompleteCastLine) + ",\"character\":" +
        std::to_string(incompleteCastCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":17,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        hooksUri + "\"}}}");
    const auto childPropertyContext = childSource.find("serializer.WriteBox(BoundingBox)");
    REQUIRE(childPropertyContext != std::string::npos);
    const auto childPropertyOffset = childSource.find("BoundingBox", childPropertyContext);
    REQUIRE(childPropertyOffset != std::string::npos);
    const auto [childPropertyLine, childPropertyCharacter] = positionAt(childSource, childPropertyOffset);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/references\",\"params\":{\"textDocument\":{\"uri\":\"" +
        childUri + "\"},\"position\":{\"line\":" + std::to_string(childPropertyLine) + ",\"character\":" +
        std::to_string(childPropertyCharacter) + "},\"context\":{\"includeDeclaration\":true}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":\"" +
        childUri + "\"},\"position\":{\"line\":" + std::to_string(childPropertyLine) + ",\"character\":" +
        std::to_string(childPropertyCharacter) + "},\"newName\":\"RenamedBoundingBox\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"textDocument/documentHighlight\",\"params\":{\"textDocument\":{\"uri\":\"" +
        childUri + "\"},\"position\":{\"line\":" + std::to_string(childPropertyLine) + ",\"character\":" +
        std::to_string(childPropertyCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"" +
        inlayUri + "\"},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":100,\"character\":0}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
        childUri + "\"},\"position\":{\"line\":" + std::to_string(childPropertyLine) + ",\"character\":" +
        std::to_string(childPropertyCharacter) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"BoundingBox\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    for (const int id : {2, 3, 4})
    {
        const auto result = FindResponse(output, id).get<jsonxx::Object>("result");
        REQUIRE(result.has<jsonxx::Object>("contents"));
        const auto contents = result.get<jsonxx::Object>("contents").get<jsonxx::String>("value");
        CHECK(contents.find("ISceneNode") != std::string::npos);
    }
    const auto completions = FindResponse(output, 5).get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool foundNativeCompletion = false;
    for (unsigned int index = 0; index < completions.size(); ++index)
    {
        if (completions.has<jsonxx::Object>(index) &&
            completions.get<jsonxx::Object>(index).has<jsonxx::String>("label") &&
            completions.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "getNodeBoundingBox")
            foundNativeCompletion = true;
    }
    CHECK(foundNativeCompletion);
    const auto parenthesizedResponse = FindResponse(output, 14);
    REQUIRE(parenthesizedResponse.has<jsonxx::Object>("result"));
    const auto parenthesizedHover = parenthesizedResponse.get<jsonxx::Object>("result").get<jsonxx::Object>("contents")
        .get<jsonxx::String>("value");
    CHECK(parenthesizedHover.find("ISceneNode") != std::string::npos);
    const auto edgeCompletionResponse = FindResponse(output, 15);
    REQUIRE(edgeCompletionResponse.has<jsonxx::Object>("result"));
    const auto edgeCompletions = edgeCompletionResponse.get<jsonxx::Object>("result").get<jsonxx::Array>("items");
    bool foundEdgeNativeCompletion = false;
    for (unsigned int index = 0; index < edgeCompletions.size(); ++index)
    {
        if (edgeCompletions.has<jsonxx::Object>(index) &&
            edgeCompletions.get<jsonxx::Object>(index).has<jsonxx::String>("label") &&
            edgeCompletions.get<jsonxx::Object>(index).get<jsonxx::String>("label") == "getNodeBoundingBox")
            foundEdgeNativeCompletion = true;
    }
    CHECK(foundEdgeNativeCompletion);
    CHECK(FindResponse(output, 16).has<jsonxx::Value>("result"));
    const auto propertyDeclaration = source.find("aabb3df BoundingBox");
    REQUIRE(propertyDeclaration != std::string::npos);
    const auto propertyOffset = propertyDeclaration + std::string("aabb3df ").size();
    const auto [propertyLine, propertyCharacter] = positionAt(source, propertyOffset);
    const auto semanticTokens = ReadSemanticTokens(output, 6);
    const auto propertyToken = FindSemanticToken(semanticTokens, propertyLine, propertyCharacter);
    REQUIRE(propertyToken);
    CHECK(propertyToken->length == std::string("BoundingBox").size());
    const auto hooksTokens = ReadSemanticTokens(output, 17);
    const auto hooksTokenAt = [&](const std::size_t offset) -> const SemanticToken*
    {
        const auto [line, character] = positionAt(hooksSource, offset);
        return FindSemanticToken(hooksTokens, line, character);
    };
    const auto animatorFactory = hooksSource.find("createFlaceAnimator");
    REQUIRE(animatorFactory != std::string::npos);
    for (const auto& constructor : {std::string("AnimatorRotation"), std::string("AnimatorFlyStraight"),
             std::string("AnimatorFlyCircle"), std::string("AnimatorCollisionResponse"),
             std::string("AnimatorCameraFPS"), std::string("AnimatorFollowPath"), std::string("AnimatorTimer"),
             std::string("AnimatorOnKeyPress"), std::string("AnimatorGameAI"),
             std::string("AnimatorThirdPersonCamera"), std::string("AnimatorKeyboardControlled"),
             std::string("OnFirstFrameAnimator"), std::string("AnimatorRigidPhysicsBody")})
    {
        const auto constructorOffset = hooksSource.find(constructor + "(", animatorFactory);
        REQUIRE(constructorOffset != std::string::npos);
        const auto* constructorToken = hooksTokenAt(constructorOffset);
        REQUIRE(constructorToken);
        CHECK(constructorToken->type == 9);
    }
    const auto vectorTypeOffset = hooksSource.find("vector3df(", animatorFactory);
    REQUIRE(vectorTypeOffset != std::string::npos);
    const auto* vectorTypeToken = hooksTokenAt(vectorTypeOffset);
    REQUIRE(vectorTypeToken);
    CHECK(vectorTypeToken->type == 9);
    const auto nativeTypeOffset = hooksSource.find("ISceneNode@ DeserializeSceneNode");
    REQUIRE(nativeTypeOffset != std::string::npos);
    const auto* nativeTypeToken = hooksTokenAt(nativeTypeOffset);
    REQUIRE(nativeTypeToken);
    CHECK(nativeTypeToken->type == 9);
    const auto qualifiedTypeOffset = hooksSource.find("SceneManager@ newManager");
    REQUIRE(qualifiedTypeOffset != std::string::npos);
    const auto* qualifiedTypeToken = hooksTokenAt(qualifiedTypeOffset);
    REQUIRE(qualifiedTypeToken);
    CHECK(qualifiedTypeToken->type == 9);
    const auto qualifiedNamespaceOffset = hooksSource.find("IrrAPI::SceneSystem::SceneManager", animatorFactory);
    REQUIRE(qualifiedNamespaceOffset != std::string::npos);
    const auto* qualifiedNamespaceToken = hooksTokenAt(qualifiedNamespaceOffset);
    REQUIRE(qualifiedNamespaceToken);
    CHECK(qualifiedNamespaceToken->type == 16);
    const auto nestedNamespaceOffset = hooksSource.find("SceneSystem::SceneManager", qualifiedNamespaceOffset);
    REQUIRE(nestedNamespaceOffset != std::string::npos);
    const auto* nestedNamespaceToken = hooksTokenAt(nestedNamespaceOffset);
    REQUIRE(nestedNamespaceToken);
    CHECK(nestedNamespaceToken->type == 16);
    const auto functionOffset = hooksSource.find("createFlaceAnimator(");
    REQUIRE(functionOffset != std::string::npos);
    const auto* functionToken = hooksTokenAt(functionOffset);
    REQUIRE(functionToken);
    CHECK(functionToken->type == 2);
    const auto localOffset = hooksSource.find("animator = null", animatorFactory);
    REQUIRE(localOffset != std::string::npos);
    const auto* localToken = hooksTokenAt(localOffset);
    REQUIRE(localToken);
    CHECK(localToken->type == 3);
    const auto references = ResponseArray(output, 7);
    CHECK(references.size() >= 5);
    const auto renameResponse = FindResponse(output, 8);
    REQUIRE(renameResponse.has<jsonxx::Object>("result"));
    const auto edits = renameResponse.get<jsonxx::Object>("result").get<jsonxx::Object>("changes");
    REQUIRE(edits.has<jsonxx::Array>(childUri));
    CHECK(edits.get<jsonxx::Array>(childUri).size() >= 5);
    REQUIRE(edits.has<jsonxx::Array>(uri));
    CHECK(edits.get<jsonxx::Array>(uri).size() >= 1);
    CHECK(ResponseArray(output, 9).size() >= 5);
    bool foundPropertyTypeHint = false;
    const auto hints = ResponseArray(output, 10);
    for (unsigned int index = 0; index < hints.size(); ++index)
    {
        if (hints.has<jsonxx::Object>(index) && hints.get<jsonxx::Object>(index).has<jsonxx::String>("label") &&
            hints.get<jsonxx::Object>(index).get<jsonxx::String>("label") == ": aabb3df")
            foundPropertyTypeHint = true;
    }
    CHECK(foundPropertyTypeHint);
    const auto definition = ResponseArray(output, 11);
    REQUIRE(definition.size() >= 1);
    CHECK(definition.get<jsonxx::Object>(0).get<jsonxx::String>("uri") == uri);
    CHECK(definition.get<jsonxx::Object>(0).get<jsonxx::Object>("range").get<jsonxx::Object>("start")
              .get<jsonxx::Number>("line") == propertyLine);
    const auto workspaceSymbols = ResponseArray(output, 12);
    bool foundPropertyWorkspaceSymbol = false;
    for (unsigned int index = 0; index < workspaceSymbols.size(); ++index)
    {
        const auto symbol = workspaceSymbols.get<jsonxx::Object>(index);
        if (symbol.has<jsonxx::String>("name") && symbol.get<jsonxx::String>("name") == "BoundingBox" &&
            symbol.has<jsonxx::String>("containerName") &&
            symbol.get<jsonxx::String>("containerName") == "BaseScriptedSceneNode" &&
            symbol.has<jsonxx::Object>("location") &&
            symbol.get<jsonxx::Object>("location").has<jsonxx::String>("uri") &&
            symbol.get<jsonxx::Object>("location").get<jsonxx::String>("uri") == uri)
            foundPropertyWorkspaceSymbol = true;
    }
    CHECK(foundPropertyWorkspaceSymbol);
}

TEST_CASE("AngelScript lifecycle rejects invalid requests and handles abnormal exits", "[angelscript][lsp][protocol]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-protocol-lifecycle-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary).close();
    const auto uri = FileUri(sourcePath);
    const auto initializeParams = JsonObject({
        {"rootUri", JsonValue(FileUri(root))},
        {"initializationOptions", JsonValue(JsonObject({
            {"apiDirectories", JsonValue(JsonArray({}))},
            {"modules", JsonValue(JsonArray({JsonValue(JsonObject({
                {"name", JsonValue("game")},
                {"path", JsonValue("scripts")}
            }))}))}
        }))}
    });
    const auto initialize = JsonRpcRequest(2, "initialize", JsonValue(initializeParams)).json();
    std::ostringstream input;
    input << Frame("{invalid");
    input << Frame(JsonRpcRequest(1, "textDocument/hover", JsonValue(JsonObject({}))));
    input << "content-length: " << initialize.size() << "\r\nX-Test: frame-boundary\r\n\r\n" << initialize;
    input << Frame(JsonRpcRequest(3, "initialize", JsonValue(JsonObject({}))));
    input << Frame(JsonRpcRequest(4, "custom/notImplemented", JsonValue(JsonObject({}))));
    input << Frame(JsonRpcRequest(5, "shutdown", JsonValue(jsonxx::Null{})));
    input << Frame(JsonRpcRequest(6, "workspace/symbol", JsonValue(JsonObject({
        {"query", JsonValue("anything")}
    }))));
    const auto brokenDocument = JsonObject({
        {"uri", JsonValue(uri)},
        {"version", JsonValue(1)},
        {"text", JsonValue("void broken() { int value = ; }")}
    });
    input << Frame(JsonRpcNotification("textDocument/didOpen", JsonValue(JsonObject({
        {"textDocument", JsonValue(brokenDocument)}
    }))));
    input << Frame(JsonRpcNotification("exit", JsonValue(JsonObject({}))));

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    CHECK(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    CHECK(output.find("\"id\":null,\"error\":{\"code\":-32700") != std::string::npos);
    CHECK(FindResponse(output, 1).get<jsonxx::Object>("error").get<jsonxx::Number>("code") == -32002);
    CHECK(FindResponse(output, 2).has<jsonxx::Object>("result"));
    CHECK(FindResponse(output, 3).get<jsonxx::Object>("error").get<jsonxx::Number>("code") == -32600);
    CHECK(FindResponse(output, 4).get<jsonxx::Object>("error").get<jsonxx::Number>("code") == -32601);
    CHECK(FindResponse(output, 5).get<jsonxx::Value>("result").is<jsonxx::Null>());
    CHECK(FindResponse(output, 6).get<jsonxx::Object>("error").get<jsonxx::Number>("code") == -32600);
    CHECK(output.find("\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" + uri + "\"") ==
        std::string::npos);

    std::istringstream earlyExit(Frame(JsonRpcRequest(1, "initialize", JsonValue(JsonObject({})))) +
        Frame(JsonRpcNotification("exit", JsonValue(JsonObject({})))));
    std::ostringstream earlyOutput;
    CHECK(RunAngelScriptLsp(earlyExit, earlyOutput) != 0);
    std::istringstream truncated("Content-Length: 20\r\n\r\n{}");
    std::ostringstream truncatedOutput;
    CHECK(RunAngelScriptLsp(truncated, truncatedOutput) != 0);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript analysis engine re-registers changed native API sources", "[angelscript][worker]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-engine-reuse-");
    const auto apiDirectory = root / "api";
    std::filesystem::create_directories(apiDirectory);
    const auto apiFile = apiDirectory / "native.asapi";
    {
        std::ofstream file(apiFile, std::ios::binary);
        file << "void FirstNativeApi();\n";
    }

    AnalysisRequest request;
    request.root = root.string();
    request.apiDirectoriesProvided = true;
    request.apiDirectories = {"api"};
    AnalysisEngine engine;
    const auto firstResult = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(firstResult.status == "ok");
    CHECK(std::ranges::any_of(firstResult.symbols, [](const auto& symbol) {
        return symbol.name == "FirstNativeApi";
    }));

    {
        std::ofstream file(apiFile, std::ios::binary | std::ios::trunc);
        file << "void SecondNativeApi();\n";
    }
    const auto secondResult = AnalyzeAngelScriptRequest(request, &engine);
    REQUIRE(secondResult.status == "ok");
    CHECK(std::ranges::none_of(secondResult.symbols, [](const auto& symbol) {
        return symbol.name == "FirstNativeApi";
    }));
    CHECK(std::ranges::any_of(secondResult.symbols, [](const auto& symbol) {
        return symbol.name == "SecondNativeApi";
    }));
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP resolves chained calls and inherited symbols",
          "[angelscript][lsp][resolution]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-lsp-bytecode-resolution-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "class Base { int value; }\n"
        "class Derived : Base {}\n"
        "class B { void run() {} }\n"
        "class C { void run() {} }\n"
        "B makeB() { return B(); }\n"
        "void pick(int value) {}\n"
        "void pick(float value) {}\n"
        "void pick(int left, int right) {}\n"
        "void use() {\n"
        "    makeB().run();\n"
        "    pick(1);\n"
        "    pick(1.0f);\n"
        "    pick(1, 2);\n"
        "    Derived derived;\n"
        "    derived.value++;\n"
        "    counter++;\n"
        "}\n"
        "int counter;\n";
    {
        std::ofstream file(sourcePath, std::ios::binary);
        file << source;
    }
    const auto uri = FileUri(sourcePath);
    const auto positionAt = [&](const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        return std::pair{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto chainedCall = source.find("makeB().run") + std::string("makeB().").size();
    const auto oneArgumentCall = source.find("pick(1)", source.find("void use"));
    const auto floatArgumentCall = source.find("pick(1.0f)");
    const auto twoArgumentCall = source.find("pick(1, 2)");
    const auto inheritedField = source.find("derived.value") + std::string("derived.").size();
    const auto globalUse = source.find("counter++");
    REQUIRE(chainedCall != std::string::npos);
    REQUIRE(oneArgumentCall != std::string::npos);
    REQUIRE(floatArgumentCall != std::string::npos);
    REQUIRE(twoArgumentCall != std::string::npos);
    REQUIRE(inheritedField != std::string::npos);
    REQUIRE(globalUse != std::string::npos);
    const auto [chainedLine, chainedCharacter] = positionAt(chainedCall);
    const auto [oneArgumentLine, oneArgumentCharacter] = positionAt(oneArgumentCall);
    const auto [floatArgumentLine, floatArgumentCharacter] = positionAt(floatArgumentCall);
    const auto [twoArgumentLine, twoArgumentCharacter] = positionAt(twoArgumentCall);
    const auto [inheritedLine, inheritedCharacter] = positionAt(inheritedField);
    const auto [globalLine, globalCharacter] = positionAt(globalUse);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto request = [&](const int id, const std::string& method, const std::size_t line,
                             const std::size_t character, const std::string& extra = {}) {
        return Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + method +
            "\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"},\"position\":{\"line\":" +
            std::to_string(line) + ",\"character\":" + std::to_string(character) + "}" + extra + "}}");
    };
    input << request(2, "textDocument/definition", chainedLine, chainedCharacter);
    input << request(3, "textDocument/references", chainedLine, chainedCharacter,
                     ",\"context\":{\"includeDeclaration\":true}");
    input << request(4, "textDocument/definition", oneArgumentLine, oneArgumentCharacter);
    input << request(5, "textDocument/references", oneArgumentLine, oneArgumentCharacter,
                     ",\"context\":{\"includeDeclaration\":true}");
    input << request(6, "textDocument/definition", floatArgumentLine, floatArgumentCharacter);
    input << request(7, "textDocument/references", floatArgumentLine, floatArgumentCharacter,
                     ",\"context\":{\"includeDeclaration\":true}");
    input << request(8, "textDocument/definition", twoArgumentLine, twoArgumentCharacter);
    input << request(9, "textDocument/references", twoArgumentLine, twoArgumentCharacter,
                     ",\"context\":{\"includeDeclaration\":true}");
    input << request(10, "textDocument/definition", inheritedLine, inheritedCharacter);
    input << request(11, "textDocument/rename", inheritedLine, inheritedCharacter,
                     ",\"newName\":\"renamedValue\"");
    input << request(12, "textDocument/hover", chainedLine, chainedCharacter);
    input << request(13, "textDocument/definition", globalLine, globalCharacter);
    input << request(14, "textDocument/references", globalLine, globalCharacter,
                     ",\"context\":{\"includeDeclaration\":true}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream requests(input.str());
    std::ostringstream output;
    REQUIRE(RunAngelScriptLsp(requests, output) == 0);

    const auto checkDefinition = [&](const int id, const int expectedLine, const int nameLength) {
        const auto definitions = ResponseArray(output.str(), id);
        REQUIRE(definitions.size() == 1);
        const auto range = definitions.get<jsonxx::Object>(0).get<jsonxx::Object>("range");
        const auto start = range.get<jsonxx::Object>("start");
        const auto end = range.get<jsonxx::Object>("end");
        CHECK(start.get<jsonxx::Number>("line") == expectedLine);
        CHECK(end.get<jsonxx::Number>("character") - start.get<jsonxx::Number>("character") == nameLength);
    };
    checkDefinition(2, 2, 3);
    checkDefinition(4, 5, 4);
    checkDefinition(6, 6, 4);
    checkDefinition(8, 7, 4);
    checkDefinition(10, 0, 5);
    checkDefinition(13, 17, 7);
    const auto hasReferenceAt = [&](const int id, const std::size_t line) {
        const auto references = ResponseArray(output.str(), id);
        for (unsigned int index = 0; index < references.size(); ++index) {
            const auto range = references.get<jsonxx::Object>(index).get<jsonxx::Object>("range");
            if (range.get<jsonxx::Object>("start").get<jsonxx::Number>("line") == line) return true;
        }
        return false;
    };
    CHECK(ResponseArray(output.str(), 3).size() == 2);
    CHECK(hasReferenceAt(3, 2));
    CHECK(hasReferenceAt(3, chainedLine));
    CHECK_FALSE(hasReferenceAt(3, 3));
    CHECK(ResponseArray(output.str(), 5).size() == 2);
    CHECK(hasReferenceAt(5, 5));
    CHECK(hasReferenceAt(5, oneArgumentLine));
    CHECK_FALSE(hasReferenceAt(5, floatArgumentLine));
    CHECK_FALSE(hasReferenceAt(5, twoArgumentLine));
    CHECK(ResponseArray(output.str(), 7).size() == 2);
    CHECK(hasReferenceAt(7, 6));
    CHECK(hasReferenceAt(7, floatArgumentLine));
    CHECK_FALSE(hasReferenceAt(7, oneArgumentLine));
    CHECK_FALSE(hasReferenceAt(7, twoArgumentLine));
    CHECK(ResponseArray(output.str(), 9).size() == 2);
    CHECK(hasReferenceAt(9, 7));
    CHECK(hasReferenceAt(9, twoArgumentLine));
    CHECK_FALSE(hasReferenceAt(9, oneArgumentLine));
    CHECK_FALSE(hasReferenceAt(9, floatArgumentLine));
    CHECK(ResponseArray(output.str(), 14).size() == 2);
    CHECK(hasReferenceAt(14, globalLine));
    CHECK(hasReferenceAt(14, 17));
    const auto renamed = FindResponse(output.str(), 11).get<jsonxx::Object>("result").get<jsonxx::Object>("changes");
    REQUIRE(renamed.has<jsonxx::Array>(uri));
    CHECK(renamed.get<jsonxx::Array>(uri).size() == 2);
    const auto hoverContents = FindResponse(output.str(), 12).get<jsonxx::Object>("result")
                                   .get<jsonxx::Object>("contents").get<jsonxx::String>("value");
    CHECK(hoverContents.find("B::run") != std::string::npos);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP cancels waiting requests and flushes debounced diagnostics", "[angelscript][lsp][protocol]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-analysis-cancel-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary) << "void test() {}\n";
    const auto uri = FileUri(sourcePath);

    std::ostringstream cancellationInput;
    cancellationInput << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analysisDebounceMs\":3000,\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"void test() {}\\n\"}}}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"void test() { int value = 1; }\\n\"}]}}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"test\"}}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"$/cancelRequest\",\"params\":{\"id\":7}}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"shutdown\",\"params\":null}");
    cancellationInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream cancellationProtocolInput(cancellationInput.str());
    std::ostringstream cancellationProtocolOutput;
    CHECK(RunAngelScriptLsp(cancellationProtocolInput, cancellationProtocolOutput) == 0);
    const auto cancellationResponse = FindResponse(cancellationProtocolOutput.str(), 7);
    CHECK(cancellationResponse.get<jsonxx::Object>("error").get<jsonxx::Number>("code") == -32800);

    std::ostringstream debounceInput;
    debounceInput << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analysisDebounceMs\":3000,\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    debounceInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    debounceInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"void test() {}\\n\"}}}");
    debounceInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":2},\"contentChanges\":[{\"text\":\"void broken() { int value = ; }\\n\"}]}}");
    debounceInput << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"shutdown\",\"params\":null}");
    debounceInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream debounceProtocolInput(debounceInput.str());
    std::ostringstream debounceProtocolOutput;
    CHECK(RunAngelScriptLsp(debounceProtocolInput, debounceProtocolOutput) == 0);
    const auto output = debounceProtocolOutput.str();
    const auto lastDiagnostics = output.rfind("\"method\":\"textDocument/publishDiagnostics\"");
    REQUIRE(lastDiagnostics != std::string::npos);
    const auto diagnosticArray = output.find("\"diagnostics\":[", lastDiagnostics);
    REQUIRE(diagnosticArray != std::string::npos);
    CHECK(output[diagnosticArray + std::string("\"diagnostics\":[").size()] != ']');
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP coalesces startup analysis without auto-change",
          "[angelscript][lsp][protocol]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-startup-coalescing-");
    const auto scripts = root / "scripts";
    std::filesystem::create_directories(scripts);
    std::vector<std::pair<std::filesystem::path, std::string>> documents;
    for (int index = 0; index < 3; ++index) {
        const auto path = scripts / ("restored" + std::to_string(index) + ".as");
        std::ofstream(path, std::ios::binary) << "void restored() {}\n";
        documents.emplace_back(path, FileUri(path));
    }

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"analysisDebounceMs\":3000,"
        "\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    for (const auto &[path, uri] : documents) {
        static_cast<void>(path);
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"void broken() { int value = ; }\\n\"}}}");
    }
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    for (const auto &[path, uri] : documents) {
        static_cast<void>(path);
        const auto notification = "\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
                                  JsonEscape(uri) + "\"";
        std::size_t count = 0;
        for (auto position = output.find(notification); position != std::string::npos;
             position = output.find(notification, position + notification.size()))
            ++count;
        CHECK(count == 1);
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP handles semantic tokens and symbol lookup on a large document",
          "[angelscript][lsp][semantic-tokens]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-large-semantic-document-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    std::ofstream(sourcePath, std::ios::binary) << "";
    std::string source;
    constexpr int symbolCount = 600;
    for (int index = 0; index < symbolCount; ++index)
        source += "int generatedValue" + std::to_string(index) + ";\n";
    const auto uri = FileUri(sourcePath);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"analyzeOnChange\":false,\"apiDirectories\":[],"
        "\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"generatedValue599\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    const auto tokens = ReadSemanticTokens(output, 2);
    CHECK(tokens.size() >= symbolCount);
    const auto symbols = ResponseArray(output, 3);
    REQUIRE(symbols.size() == 1);
    CHECK(symbols.get<jsonxx::Object>(0).get<jsonxx::String>("name") == "generatedValue599");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP exposes standard editor features over the protocol", "[angelscript][lsp][features]")
{
    const auto root = UniqueTempPath("angelscript-lsp-standard-features-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    const auto includePath = scripts / "extra.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    std::ofstream(api / "as.predefined", std::ios::binary) << "[as_value]\nvoid nativeFunction(int value);\n";
    std::ofstream(includePath, std::ios::binary) << "void includedFunction() {}\n";
    const std::string source =
        "#include \"extra.as\"\n"
        "interface IRunner { void run(); }\n"
        "class Runner : IRunner { void run() {} }\n"
        "int target(int input) { return input; }\n"
        "void caller(){\n"
        "int value=1;\n"
        "target(value);\n"
        "nativeFunction(value);\n"
        "float converted = value;\n"
        "float compound = value + 1;\n"
        "}\n";
    std::ofstream(sourcePath, std::ios::binary) << source;
    const auto uri = FileUri(sourcePath);
    const auto quoted = [](const std::string &value) { return "\"" + JsonEscape(value) + "\""; };
    const auto positionAt = [&](const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset == 0 ? 0 : offset - 1);
        return std::pair{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto requestPosition = [&](const int id, const std::string &method, const std::size_t offset) {
        const auto [line, character] = positionAt(offset);
        return Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":" +
                     quoted(method) + ",\"params\":{\"textDocument\":{\"uri\":" + quoted(uri) +
                     "},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
                     std::to_string(character) + "}}}");
    };

    const auto valueUse = source.find("target(value)") + std::string("target(").size();
    const auto runnerDeclaration = source.find("class Runner") + std::string("class ").size();
    const auto interfaceMethod = source.find("run();");
    const auto targetDeclaration = source.find("int target") + std::string("int ").size();
    const auto callerDeclaration = source.find("void caller") + std::string("void ").size();
    const auto targetCall = source.find("target(value)");
    const auto nativeCall = source.find("nativeFunction(value)");
    REQUIRE(valueUse != std::string::npos);
    REQUIRE(runnerDeclaration != std::string::npos);
    REQUIRE(interfaceMethod != std::string::npos);
    REQUIRE(targetDeclaration != std::string::npos);
    REQUIRE(callerDeclaration != std::string::npos);
    REQUIRE(targetCall != std::string::npos);
    REQUIRE(nativeCall != std::string::npos);

    const auto [targetRow, targetColumn] = positionAt(targetDeclaration);
    const auto [callerRow, callerColumn] = positionAt(callerDeclaration);
    const auto sourcePathJson = quoted(sourcePath.string());
    std::ostringstream input;
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"file:///unused-root\","
                   "\"workspaceFolders\":[{\"uri\":" + quoted(FileUri(root)) + ",\"name\":\"workspace\"}],"
                   "\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + ",\"languageId\":\"angelscript\",\"version\":1,\"text\":" +
                   quoted(source) + "}}}");
    input << requestPosition(2, "textDocument/prepareRename", valueUse);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/formatting\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "},\"options\":{\"tabSize\":2,\"insertSpaces\":true}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/rangeFormatting\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "},\"range\":{\"start\":{\"line\":6,\"character\":0},\"end\":{\"line\":6,\"character\":20}},"
                   "\"options\":{\"tabSize\":2,\"insertSpaces\":true}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/codeAction\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "},\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":11,\"character\":0}},"
                   "\"context\":{\"diagnostics\":[]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/documentLink\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/semanticTokens/range\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "},\"range\":{\"start\":{\"line\":6,\"character\":0},\"end\":{\"line\":6,\"character\":20}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "}}}");
    input << requestPosition(10, "typeHierarchy/prepare", runnerDeclaration);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"typeHierarchy/supertypes\",\"params\":{\"item\":{\"data\":{\"path\":" +
                   sourcePathJson + ",\"name\":\"Runner\",\"kind\":\"class\"}}}}");
    input << requestPosition(12, "textDocument/implementation", interfaceMethod);
    input << requestPosition(13, "textDocument/prepareCallHierarchy", targetCall);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"callHierarchy/outgoingCalls\",\"params\":{\"item\":{\"data\":{\"path\":" +
                   sourcePathJson + ",\"name\":\"caller\",\"kind\":\"function\",\"row\":" +
                   std::to_string(callerRow + 1) + ",\"column\":" + std::to_string(callerColumn + 1) + "}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"callHierarchy/incomingCalls\",\"params\":{\"item\":{\"data\":{\"path\":" +
                   sourcePathJson + ",\"name\":\"target\",\"kind\":\"function\",\"row\":" +
                   std::to_string(targetRow + 1) + ",\"column\":" + std::to_string(targetColumn + 1) + "}}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"completionItem/resolve\",\"params\":{\"label\":\"resolved\",\"detail\":\"kept\"}}");
    input << requestPosition(18, "textDocument/prepareRename", nativeCall);
    const auto [nativeLine, nativeCharacter] = positionAt(nativeCall);
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":19,\"method\":\"textDocument/rename\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "},\"position\":{\"line\":" + std::to_string(nativeLine) +
                   ",\"character\":" + std::to_string(nativeCharacter) + "},\"newName\":\"renamedNative\"}}");
    input << requestPosition(20, "textDocument/declaration", targetCall);
    input << requestPosition(21, "textDocument/typeDefinition", runnerDeclaration);
    const auto editedSource = source + "int extraGlobal;\n";
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + ",\"version\":2},\"contentChanges\":[{\"text\":" + quoted(editedSource) + "}]}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"textDocument/semanticTokens/full/delta\",\"params\":{\"textDocument\":{\"uri\":" +
                   quoted(uri) + "},\"previousResultId\":\"st-1\"}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":17,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto capabilities = FindResponse(output, 1).get<jsonxx::Object>("result").get<jsonxx::Object>("capabilities");
    CHECK(capabilities.has<jsonxx::Object>("renameProvider"));
    CHECK(capabilities.has<jsonxx::Boolean>("documentFormattingProvider"));
    CHECK(capabilities.has<jsonxx::Boolean>("documentRangeFormattingProvider"));
    CHECK(capabilities.has<jsonxx::Object>("codeActionProvider"));
    CHECK(capabilities.has<jsonxx::Boolean>("callHierarchyProvider"));
    const auto preparedRename = FindResponse(output, 2).get<jsonxx::Object>("result");
    CHECK(preparedRename.get<jsonxx::String>("placeholder") == "value");
    const auto formatted = ResponseArray(output, 3);
    REQUIRE(formatted.size() >= 3);
    CHECK(formatted.get<jsonxx::Object>(0).get<jsonxx::String>("newText") == "  ");
    CHECK(ResponseArray(output, 4).size() == 1);
    const auto codeActions = ResponseArray(output, 5);
    REQUIRE(codeActions.size() == 1);
    CHECK(codeActions.get<jsonxx::Object>(0).get<jsonxx::String>("kind") == "quickfix");
    CHECK(codeActions.get<jsonxx::Object>(0).get<jsonxx::Object>("edit").json().find(
              "cast<float>( value)") != std::string::npos);
    const auto links = ResponseArray(output, 6);
    REQUIRE(links.size() == 1);
    const auto link = links.get<jsonxx::Object>(0);
    CHECK(link.get<jsonxx::String>("target") == FileUri(includePath));
    const auto linkRange = link.get<jsonxx::Object>("range");
    const auto linkStart = linkRange.get<jsonxx::Object>("start");
    const auto linkEnd = linkRange.get<jsonxx::Object>("end");
    const auto includeStart = source.find("extra.as");
    CHECK(linkStart.get<jsonxx::Number>("line") == 0);
    CHECK(linkStart.get<jsonxx::Number>("character") == includeStart);
    CHECK(linkEnd.get<jsonxx::Number>("line") == 0);
    CHECK(linkEnd.get<jsonxx::Number>("character") == includeStart + std::string("extra.as").size());
    CHECK(ReadSemanticTokens(output, 7).size() > 0);
    CHECK(FindResponse(output, 8).get<jsonxx::Object>("result").has<jsonxx::String>("resultId"));
    const auto delta = FindResponse(output, 9).get<jsonxx::Object>("result");
    CHECK(delta.has<jsonxx::Array>("edits"));
    CHECK(ResponseArray(output, 10).size() == 1);
    CHECK(ResponseArray(output, 11).size() == 1);
    CHECK(ResponseArray(output, 12).size() == 1);
    CHECK(ResponseArray(output, 13).size() == 1);
    CHECK(ResponseArray(output, 14).size() == 1);
    CHECK(ResponseArray(output, 15).size() == 1);
    CHECK(FindResponse(output, 16).get<jsonxx::Object>("result").get<jsonxx::String>("label") == "resolved");
    CHECK(output.find("\"id\":18,\"result\":null") != std::string::npos);
    CHECK(output.find("\"id\":19,\"result\":null") != std::string::npos);
    CHECK(ResponseArray(output, 20).size() == 1);
    CHECK(ResponseArray(output, 21).size() == 1);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP enriches completion and hover",
          "[angelscript][lsp][completion][hover]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-completion-hover-quality-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(api / "as.predefined", std::ios::binary);
        predefined << "[as_string]\n"
                      "class string {\n"
                      "    string& opAssign(const string&in);\n"
                      "}\n";
    }
    const std::string source =
        "/** Adds two numbers.\n"
        " * Returns their sum.\n"
        " */\n"
        "int add(int left, int right) { return left + right; }\n"
        "class Base {\n"
        "    /// Invokes the base implementation.\n"
        "    void inheritedCall(int amount) {}\n"
        "}\n"
        "class Derived : Base {}\n"
        "void use(Derived@ value) {\n"
        "    value.inheritedCall(1);\n"
        "    add(1, 2);\n"
        "    string literal = \"add\";\n"
        "    // add in a comment\n"
        "}\n";
    std::ofstream(sourcePath, std::ios::binary) << source;
    const auto uri = FileUri(sourcePath);
    const auto positionAt = [&](const std::size_t offset) {
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        return std::pair{line, offset - (lineStart == std::string::npos ? 0 : lineStart + 1)};
    };
    const auto inherited = source.find("inheritedCall(1)");
    const auto addCall = source.find("add(1, 2)");
    const auto returnKeyword = source.find("return left");
    const auto stringContent = source.find("\"add\"") + 2;
    const auto commentContent = source.find("// add") + 5;
    REQUIRE(inherited != std::string::npos);
    REQUIRE(addCall != std::string::npos);
    REQUIRE(returnKeyword != std::string::npos);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"capabilities\":{\"textDocument\":{\"hover\":{\"contentFormat\":[\"markdown\"]},"
        "\"completion\":{\"completionItem\":{\"snippetSupport\":true,\"documentationFormat\":[\"markdown\"]}}}},"
        "\"initializationOptions\":{\"maxCompletionItems\":1,\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    const auto request = [&](const int id, const std::string &method, const std::size_t offset) {
        const auto [line, character] = positionAt(offset);
        return Frame("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + method +
            "\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"},\"position\":{\"line\":" +
            std::to_string(line) + ",\"character\":" + std::to_string(character) + "}}}");
    };
    input << request(2, "textDocument/hover", addCall + 1);
    input << request(3, "textDocument/completion", inherited + std::string("inheritedCall").size());
    input << request(4, "textDocument/completion", addCall + 3);
    input << request(5, "textDocument/completion", stringContent);
    input << request(6, "textDocument/completion", commentContent);
    input << request(7, "textDocument/completion", source.size());
    input << request(8, "textDocument/completion", returnKeyword + std::string("return").size());
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hover = FindResponse(output, 2).get<jsonxx::Object>("result")
                           .get<jsonxx::Object>("contents").get<jsonxx::String>("value");
    CHECK(FindResponse(output, 2).get<jsonxx::Object>("result")
              .get<jsonxx::Object>("contents").get<jsonxx::String>("kind") == "markdown");
    CHECK(hover.find("Adds two numbers.") != std::string::npos);
    CHECK(hover.find("Returns their sum.") != std::string::npos);

    const auto completionItems = [&](const int id) {
        const auto result = FindResponse(output, id).get<jsonxx::Object>("result");
        return result.get<jsonxx::Array>("items");
    };
    const auto findItem = [&](const jsonxx::Array &items, const std::string &label) -> const jsonxx::Object * {
        for (unsigned int index = 0; index < items.size(); ++index)
            if (items.has<jsonxx::Object>(index) && items.get<jsonxx::Object>(index).has<jsonxx::String>("label") &&
                items.get<jsonxx::Object>(index).get<jsonxx::String>("label") == label)
                return &items.get<jsonxx::Object>(index);
        return nullptr;
    };

    const auto inheritedItems = completionItems(3);
    const auto *inheritedItem = findItem(inheritedItems, "inheritedCall");
    REQUIRE(inheritedItem != nullptr);
    CHECK_FALSE(inheritedItem->has<jsonxx::Object>("documentation"));
    REQUIRE(inheritedItem->has<jsonxx::Object>("data"));
    CHECK(findItem(inheritedItems, "class") == nullptr);

    std::ostringstream resolveInput;
    resolveInput << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"capabilities\":{\"textDocument\":{\"completion\":{\"completionItem\":{\"documentationFormat\":[\"markdown\"]}}}},"
        "\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    resolveInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    resolveInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    resolveInput << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"completionItem/resolve\",\"params\":" +
        inheritedItem->json() + "}");
    resolveInput << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
    resolveInput << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    std::istringstream resolveProtocolInput(resolveInput.str());
    std::ostringstream resolveProtocolOutput;
    REQUIRE(RunAngelScriptLsp(resolveProtocolInput, resolveProtocolOutput) == 0);
    const auto resolvedItem = FindResponse(resolveProtocolOutput.str(), 2).get<jsonxx::Object>("result");
    CHECK(resolvedItem.get<jsonxx::Object>("documentation").get<jsonxx::String>("value") ==
          "Invokes the base implementation.");

    const auto addItems = completionItems(4);
    const auto *addItem = findItem(addItems, "add");
    REQUIRE(addItem != nullptr);
    CHECK(addItem->get<jsonxx::Object>("textEdit").get<jsonxx::String>("newText") == "add");
    CHECK_FALSE(addItem->has<jsonxx::Number>("insertTextFormat"));

    CHECK(completionItems(5).empty());
    CHECK(completionItems(6).empty());
    CHECK(FindResponse(output, 7).get<jsonxx::Object>("result").get<jsonxx::Boolean>("isIncomplete"));
    CHECK_FALSE(FindResponse(output, 8).get<jsonxx::Object>("result").get<jsonxx::Boolean>("isIncomplete"));
    CHECK(findItem(completionItems(8), "return") != nullptr);
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP only emits callable snippets for capable clients",
          "[angelscript][lsp][completion]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-completion-snippet-capabilities-");
    const auto scripts = root / "scripts";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(scripts);
    const std::string source =
        "int add(int left, int right) { return left + right; }\n"
        "void use() { add; }\n";
    std::ofstream(sourcePath, std::ios::binary) << source;
    const auto uri = FileUri(sourcePath);
    const auto completionFor = [&](const bool snippets) {
        const auto offset = source.find("add;") + 3;
        const auto line = static_cast<std::size_t>(std::count(source.begin(), source.begin() + offset, '\n'));
        const auto lineStart = source.rfind('\n', offset);
        const auto character = offset - (lineStart == std::string::npos ? 0 : lineStart + 1);
        std::ostringstream input;
        input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
            FileUri(root) + "\",\"capabilities\":{\"textDocument\":{\"completion\":{\"completionItem\":{\"snippetSupport\":" +
            (snippets ? "true" : "false") + "}}}},\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\"},\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" +
            std::to_string(character) + "}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"shutdown\",\"params\":null}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        std::istringstream protocolInput(input.str());
        std::ostringstream protocolOutput;
        REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
        const auto response = FindResponse(protocolOutput.str(), 2).get<jsonxx::Object>("result");
        const auto items = response.get<jsonxx::Array>("items");
        for (unsigned int index = 0; index < items.size(); ++index) {
            const auto &item = items.get<jsonxx::Object>(index);
            if (item.has<jsonxx::String>("label") && item.get<jsonxx::String>("label") == "add") return item;
        }
        return jsonxx::Object{};
    };

    const auto snippetItem = completionFor(true);
    REQUIRE(snippetItem.has<jsonxx::Object>("textEdit"));
    CHECK(snippetItem.get<jsonxx::Number>("insertTextFormat") == 2);
    CHECK(snippetItem.get<jsonxx::Object>("textEdit").get<jsonxx::String>("newText") ==
          "add(${1:left}, ${2:right})$0");
    const auto plainItem = completionFor(false);
    REQUIRE(plainItem.has<jsonxx::Object>("textEdit"));
    CHECK_FALSE(plainItem.has<jsonxx::Number>("insertTextFormat"));
    CHECK(plainItem.get<jsonxx::Object>("textEdit").get<jsonxx::String>("newText") == "add");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP reads documentation from native API declarations",
          "[angelscript][lsp][completion][hover][native-api]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-native-docs-");
    const auto api = root / "api";
    const auto scripts = root / "scripts";
    const auto apiPath = api / "native.asapi";
    const auto sourcePath = scripts / "main.as";
    std::filesystem::create_directories(api);
    std::filesystem::create_directories(scripts);
    {
        std::ofstream predefined(apiPath, std::ios::binary);
        predefined << "/// Native API documentation.\n"
                      "int nativeDocumented(int count);\n";
    }
    const std::string source = "void use() { nativeDocumented(1); }\n";
    std::ofstream(sourcePath, std::ios::binary) << source;
    const auto uri = FileUri(sourcePath);
    const auto call = source.find("nativeDocumented");
    REQUIRE(call != std::string::npos);

    std::ostringstream input;
    input << Frame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"") +
        FileUri(root) + "\",\"initializationOptions\":{\"apiDirectories\":[\"api\"],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\",\"version\":1,\"text\":\"" + JsonEscape(source) + "\"}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":" + std::to_string(call + 2) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"" +
        uri + "\"},\"position\":{\"line\":0,\"character\":" + std::to_string(call + std::string("nativeDocumented").size()) + "}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"completionItem/resolve\",\"params\":{\"label\":\"nativeDocumented\",\"data\":{\"path\":\"" +
        JsonEscape(apiPath.string()) + "\",\"name\":\"nativeDocumented\",\"kind\":\"function\",\"owner\":\"\",\"row\":2,\"column\":1}}}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"shutdown\",\"params\":null}");
    input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

    std::istringstream protocolInput(input.str());
    std::ostringstream protocolOutput;
    REQUIRE(RunAngelScriptLsp(protocolInput, protocolOutput) == 0);
    const auto output = protocolOutput.str();
    INFO(output);
    const auto hover = FindResponse(output, 2).get<jsonxx::Object>("result")
                           .get<jsonxx::Object>("contents").get<jsonxx::String>("value");
    CHECK(FindResponse(output, 2).get<jsonxx::Object>("result")
              .get<jsonxx::Object>("contents").get<jsonxx::String>("kind") == "plaintext");
    CHECK(hover.find("Native API documentation.") != std::string::npos);
    const auto completionResult = FindResponse(output, 3).get<jsonxx::Object>("result");
    const auto completion = completionResult.get<jsonxx::Array>("items");
    bool foundDocumentedItem = false;
    for (unsigned int index = 0; index < completion.size(); ++index) {
        const auto &item = completion.get<jsonxx::Object>(index);
        if (!item.has<jsonxx::String>("label") || item.get<jsonxx::String>("label") != "nativeDocumented")
            continue;
        CHECK(item.has<jsonxx::Object>("data"));
        CHECK_FALSE(item.has<jsonxx::Object>("documentation"));
        foundDocumentedItem = true;
    }
    CHECK(foundDocumentedItem);
    const auto resolved = FindResponse(output, 4).get<jsonxx::Object>("result");
    REQUIRE(resolved.has<jsonxx::Object>("documentation"));
    CHECK(resolved.get<jsonxx::Object>("documentation").get<jsonxx::String>("kind") == "plaintext");
    CHECK(resolved.get<jsonxx::Object>("documentation").get<jsonxx::String>("value") ==
          "Native API documentation.");
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript source index maps UTF-8 and UTF-16 positions", "[angelscript][source-index][encoding]")
{
    auto engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    REQUIRE(engine);
    const std::string source = "a\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80" "z\r\nnext";
    const auto index = angelscript_lsp::source_index::Build(
        *engine, source, {.parserMode = angelscript_lsp::source_index::ParserMode::None});
    const auto utf8Index = angelscript_lsp::source_index::Build(
        *engine, source, {.parserMode = angelscript_lsp::source_index::ParserMode::None, .utf8Positions = true});
    const std::string characters = "a\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80" "z";
    CHECK(angelscript_lsp::source_index::CharacterLength(characters, false) == 6);
    CHECK(angelscript_lsp::source_index::CharacterLength(characters, true) == 11);
    const std::vector<std::pair<std::size_t, std::size_t>> boundaries = {
        {0, 0}, {1, 1}, {3, 2}, {6, 3}, {10, 5}, {11, 6}
    };
    for (const auto& [offset, utf16] : boundaries) {
        INFO(offset);
        const auto position = angelscript_lsp::source_index::PositionAt(index, offset);
        CHECK(position.line == 0);
        CHECK(position.character == utf16);
        CHECK(angelscript_lsp::source_index::OffsetAt(index, {0, utf16}) == offset);
    }
    CHECK(angelscript_lsp::source_index::OffsetAt(index, {0, 4}) == 6);
    CHECK(angelscript_lsp::source_index::OffsetAt(index, {0, 999}) == 11);
    CHECK(angelscript_lsp::source_index::PositionAt(index, 13).line == 1);
    CHECK(angelscript_lsp::source_index::OffsetAt(index, {1, 2}) == 15);
    CHECK(angelscript_lsp::source_index::OffsetAt(source, {0, 4}, false) == 6);
    CHECK(angelscript_lsp::source_index::OffsetAt(source, {1, 2}, false) == 15);
    for (const auto& [offset, utf16] : boundaries) {
        static_cast<void>(utf16);
        CHECK(angelscript_lsp::source_index::PositionAt(utf8Index, offset).character == offset);
        CHECK(angelscript_lsp::source_index::OffsetAt(utf8Index, {0, offset}) == offset);
    }
    CHECK(angelscript_lsp::source_index::OffsetAt(utf8Index, {0, 999}) == 11);
    CHECK(angelscript_lsp::source_index::OffsetAt(utf8Index, {1, 2}) == 15);
    CHECK(angelscript_lsp::source_index::OffsetAt(source, {0, 10}, true) == 10);
    engine->Release();
}

TEST_CASE("AngelScript path keys normalize identity using platform case rules", "[angelscript][path-utils]")
{
    namespace path_utils = angelscript_lsp::path_utils;
    const std::string path = "Folder/inner/../\xc3\xa9.as";
    const std::string normalized = "Folder/\xc3\xa9.as";
    const auto roundTrippedPath = path_utils::ToUtf8(path_utils::FromUtf8(path));
    const auto absolutePath = path_utils::TryAbsolute(path_utils::FromUtf8(path));
    REQUIRE(absolutePath);
    CHECK(absolutePath->is_absolute());
    CHECK(path_utils::Key(*absolutePath) ==
          path_utils::Key(std::filesystem::current_path() / path_utils::FromUtf8(normalized)));
    CHECK(path_utils::Key(std::string_view(path)) == path_utils::Key(std::string_view(normalized)));
    CHECK(path_utils::Key(path_utils::FromUtf8(path)) == path_utils::Key(std::string_view(path)));
    CHECK(path_utils::Key(std::string_view(roundTrippedPath)) == path_utils::Key(std::string_view(path)));
    const auto uri = path_utils::UriFromPath("folder with space/file#name.as");
    CHECK(uri == "file:///folder%20with%20space/file%23name.as");
#ifdef _WIN32
    CHECK(path_utils::PathFromUri(uri) == "\\folder with space\\file#name.as");
#else
    CHECK(path_utils::PathFromUri(uri) == "/folder with space/file#name.as");
#endif
    CHECK(path_utils::Key(std::string_view("Folder/one.as")) != path_utils::Key(std::string_view("Folder/two.as")));
    CHECK(path_utils::IsDescendant(std::filesystem::path("Folder/inner/file.as"), std::filesystem::path("Folder")));
    CHECK_FALSE(path_utils::IsDescendant(std::filesystem::path("Folder"), std::filesystem::path("Folder")));
    CHECK_FALSE(path_utils::IsDescendant(std::filesystem::path("Folder/"), std::filesystem::path("Folder")));
    CHECK_FALSE(path_utils::IsDescendant(std::filesystem::path("Folder-old/file.as"), std::filesystem::path("Folder")));
#ifdef _WIN32
    CHECK(path_utils::Key(std::string_view("Folder/Script.as")) == path_utils::Key(std::string_view("folder/script.as")));
    CHECK(path_utils::Key(std::string_view("Folder\\Script.as")) == path_utils::Key(std::string_view("folder/script.as")));
    CHECK(path_utils::IsDescendant(std::filesystem::path("folder/inner/file.as"), std::filesystem::path("Folder")));
#else
    CHECK(path_utils::Key(std::string_view("Folder/Script.as")) != path_utils::Key(std::string_view("folder/script.as")));
#endif
}

TEST_CASE("AngelScript protocol preserves JSON envelopes and byte framing", "[angelscript][lsp][protocol]")
{
    namespace protocol = angelscript_lsp::lsp_protocol;
    for (const std::string& id : {std::string("null"), std::string("\"request \\\"one\\\"\""), std::string("42")}) {
        INFO(id);
        jsonxx::Object response;
        REQUIRE(response.parse(protocol::Response(id, R"({"text":"a b","items":[1,true]})")));
        CHECK(response.get<jsonxx::String>("jsonrpc") == "2.0");
        REQUIRE(response.has<jsonxx::Value>("id"));
        if (id == "null") CHECK(response.get<jsonxx::Value>("id").is<jsonxx::Null>());
        else if (id == "42") CHECK(response.get<jsonxx::Number>("id") == 42);
        else CHECK(response.get<jsonxx::String>("id") == "request \"one\"");
        REQUIRE(response.has<jsonxx::Object>("result"));
        CHECK(response.get<jsonxx::Object>("result").get<jsonxx::String>("text") == "a b");

        jsonxx::Object error;
        REQUIRE(error.parse(protocol::Error(id, -32600, "bad \"request\"\nline")));
        REQUIRE(error.has<jsonxx::Value>("id"));
        if (id == "null") CHECK(error.get<jsonxx::Value>("id").is<jsonxx::Null>());
        else if (id == "42") CHECK(error.get<jsonxx::Number>("id") == 42);
        else CHECK(error.get<jsonxx::String>("id") == "request \"one\"");
        REQUIRE(error.has<jsonxx::Object>("error"));
        CHECK(error.get<jsonxx::Object>("error").get<jsonxx::Number>("code") == -32600);
        CHECK(error.get<jsonxx::Object>("error").get<jsonxx::String>("message") == "bad \"request\"\nline");
    }
    jsonxx::Object notification;
    REQUIRE(notification.parse(protocol::Notification("custom/notice", R"({"value":"a b"})")));
    CHECK_FALSE(notification.has<jsonxx::Value>("id"));
    CHECK(notification.get<jsonxx::String>("method") == "custom/notice");
    CHECK(notification.get<jsonxx::Object>("params").get<jsonxx::String>("value") == "a b");

    const std::string first = "{\"text\":\"\xc3\xa9\xf0\x9f\x98\x80\"}";
    const std::string second = R"({"next":true})";
    std::ostringstream written;
    protocol::WriteMessage(written, first);
    protocol::WriteMessage(written, second);
    CHECK(written.str() == Frame(first) + Frame(second));
    std::istringstream input(written.str());
    std::string payload;
    REQUIRE(protocol::ReadMessage(input, payload));
    CHECK(payload == first);
    REQUIRE(protocol::ReadMessage(input, payload));
    CHECK(payload == second);
    CHECK_FALSE(protocol::ReadMessage(input, payload));
    std::istringstream alternate("content-length: 2\r\nX-Test: yes\r\n\r\n{}");
    REQUIRE(protocol::ReadMessage(alternate, payload));
    CHECK(payload == "{}");
    std::istringstream emptyFrame("Content-Length: 0\r\n\r\n");
    REQUIRE(protocol::ReadMessage(emptyFrame, payload));
    CHECK(payload.empty());
    for (const std::string& invalid : {std::string("X-Test: yes\r\n\r\n{}"),
            std::string("Content-Length: -1\r\n\r\n"), std::string("Content-Length: 2x\r\n\r\n{}"),
            std::string("Content-Length: 67108865\r\n\r\n"),
            std::string("Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}"),
            std::string("Content-Length: 2\r\n"), std::string("Content-Length: 3\r\n\r\n{}")}) {
        INFO(invalid);
        std::istringstream malformed(invalid);
        CHECK_FALSE(protocol::ReadMessage(malformed, payload));
    }
}

TEST_CASE("AngelScript LSP negotiates client position encodings", "[angelscript][lsp][encoding]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-encoding-negotiation-");
    std::filesystem::create_directories(root);
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"{}", "utf-16"},
        {R"({"general":{"positionEncodings":[]}})", "utf-16"},
        {R"({"general":{"positionEncodings":["utf-32"]}})", "utf-16"},
        {R"({"general":{"positionEncodings":["utf-32",null,"utf-8","utf-16"]}})", "utf-8"},
        {R"({"general":{"positionEncodings":["utf-16","utf-8"]}})", "utf-16"},
        {R"({"general":{"positionEncodings":["utf-8"]}})", "utf-8"}
    };
    for (const auto& [capabilities, expected] : cases) {
        INFO(capabilities);
        std::ostringstream input;
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"" +
            FileUri(root) + "\",\"capabilities\":" + capabilities +
            ",\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[]}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        std::istringstream requests(input.str());
        std::ostringstream output;
        REQUIRE(RunAngelScriptLsp(requests, output) == 0);
        const auto response = FindResponse(output.str(), 1);
        REQUIRE(response.has<jsonxx::Object>("result"));
        const auto result = response.get<jsonxx::Object>("result");
        REQUIRE(result.has<jsonxx::Object>("capabilities"));
        const auto serverCapabilities = result.get<jsonxx::Object>("capabilities");
        REQUIRE(serverCapabilities.has<jsonxx::String>("positionEncoding"));
        CHECK(serverCapabilities.get<jsonxx::String>("positionEncoding") == expected);
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("AngelScript LSP respects negotiated positions across features",
          "[angelscript][lsp][encoding]")
{
    const auto root = UniqueTempPath("coppercube-angelscript-encoding-positions-");
    const auto sourcePath = root / "scripts" / "main.as";
    std::filesystem::create_directories(sourcePath.parent_path());
    const std::string firstLine = "/*\xc3\xa9\xf0\x9f\x98\x80*/ int target() { return 1; }";
    const std::string initialLine = "void use() { /*\xc3\xa9\xf0\x9f\x98\x80*/ int value; value = targXX(); }";
    const std::string intermediateLine = "void use() { /*\xc3\xa9\xe4\xb8\xad*/ int value; value = targXX(); }";
    const std::string editedLine = "void use() { /*\xc3\xa9\xe4\xb8\xad*/ int value; value = target(); }";
    const std::string brokenLine = "void use() { /*\xc3\xa9\xe4\xb8\xad*/ int value; value = int; }";
    const std::string initial = firstLine + "\r\n" + initialLine + "\r\n";
    std::ofstream(sourcePath, std::ios::binary) << initial;
    const auto uri = FileUri(sourcePath);
    for (const bool utf8 : {false, true}) {
        INFO((utf8 ? "utf-8" : "utf-16"));
        const auto column = [utf8](const std::string& line, const std::size_t offset) {
            return utf8 ? offset : Utf16Column(line, offset);
        };
        const auto emoji = initialLine.find("\xf0\x9f\x98\x80");
        const auto badName = intermediateLine.find("targXX");
        const auto call = editedLine.find("target()");
        const auto declaration = firstLine.find("target()");
        const auto diagnostic = brokenLine.find(";", brokenLine.find("value = int"));
        REQUIRE(emoji != std::string::npos);
        REQUIRE(badName != std::string::npos);
        REQUIRE(call != std::string::npos);
        REQUIRE(declaration != std::string::npos);
        REQUIRE(diagnostic != std::string::npos);
        const auto range = [&](const std::size_t start, const std::size_t end) {
            return "{\"start\":{\"line\":1,\"character\":" + std::to_string(start) +
                "},\"end\":{\"line\":1,\"character\":" + std::to_string(end) + "}}";
        };
        const auto change = [&](const std::string& r, const std::string& text) {
            return "{\"range\":" + r + ",\"text\":\"" + JsonEscape(text) + "\"}";
        };
        const auto changeDocument = [&](const int version, const std::string& changes) {
            return Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"" +
                uri + "\",\"version\":" + std::to_string(version) + "},\"contentChanges\":[" + changes + "]}}");
        };
        std::ostringstream input;
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"rootUri\":\"" +
            FileUri(root) + "\",\"capabilities\":{\"general\":{\"positionEncodings\":[\"" +
            (utf8 ? "utf-8" : "utf-16") + "\"]}},\"initializationOptions\":{\"apiDirectories\":[],\"modules\":[{\"name\":\"game\",\"path\":\"scripts\"}]}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\",\"languageId\":\"angelscript\",\"version\":1,\"text\":\"" + JsonEscape(initial) + "\"}}}");
        input << changeDocument(2,
            change(range(column(initialLine, emoji), column(initialLine, emoji + 4)), "\xe4\xb8\xad") + "," +
            change(range(column(intermediateLine, badName + 4), column(intermediateLine, badName + 6)), "et"));
        const auto requestPosition = "{\"line\":1,\"character\":" + std::to_string(column(editedLine, call + 1)) + "}";
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\"},\"position\":" + requestPosition + "}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/references\",\"params\":{\"textDocument\":{\"uri\":\"" +
            uri + "\"},\"position\":" + requestPosition + ",\"context\":{\"includeDeclaration\":true}}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"" + uri + "\"}}}");
        input << changeDocument(3, change(range(column(editedLine, call), column(editedLine, call + 8)), "int"));
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
        const auto badExpression = brokenLine.find("int;", brokenLine.find("value ="));
        REQUIRE(badExpression != std::string::npos);
        input << changeDocument(4, change(range(column(brokenLine, badExpression), column(brokenLine, badExpression + 3)), "target()"));
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"workspace/symbol\",\"params\":{\"query\":\"use\"}}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\",\"params\":null}");
        input << Frame("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        std::istringstream requests(input.str());
        std::ostringstream output;
        REQUIRE(RunAngelScriptLsp(requests, output) == 0);
        const auto result = output.str();
        INFO(result);
        const auto definitions = ResponseArray(result, 2);
        REQUIRE(definitions.size() == 1);
        const auto definition = definitions.get<jsonxx::Object>(0);
        CHECK(definition.get<jsonxx::String>("uri") == uri);
        const auto definitionRange = definition.get<jsonxx::Object>("range");
        CHECK(definitionRange.get<jsonxx::Object>("start").get<jsonxx::Number>("line") == 0);
        CHECK(definitionRange.get<jsonxx::Object>("start").get<jsonxx::Number>("character") == column(firstLine, declaration));
        CHECK(definitionRange.get<jsonxx::Object>("end").get<jsonxx::Number>("character") == column(firstLine, declaration + 6));
        const auto references = ResponseArray(result, 3);
        REQUIRE(references.size() == 2);
        bool foundCall = false;
        bool foundDeclaration = false;
        for (unsigned int i = 0; i < references.size(); ++i) {
            const auto reference = references.get<jsonxx::Object>(i);
            CHECK(reference.get<jsonxx::String>("uri") == uri);
            const auto referenceRange = reference.get<jsonxx::Object>("range");
            const auto start = referenceRange.get<jsonxx::Object>("start");
            const auto end = referenceRange.get<jsonxx::Object>("end");
            if (start.get<jsonxx::Number>("line") == 1 && start.get<jsonxx::Number>("character") == column(editedLine, call)) {
                CHECK(end.get<jsonxx::Number>("line") == 1);
                CHECK(end.get<jsonxx::Number>("character") == column(editedLine, call + 6));
                foundCall = true;
            }
            if (start.get<jsonxx::Number>("line") == 0 && start.get<jsonxx::Number>("character") == column(firstLine, declaration)) {
                CHECK(end.get<jsonxx::Number>("line") == 0);
                CHECK(end.get<jsonxx::Number>("character") == column(firstLine, declaration + 6));
                foundDeclaration = true;
            }
        }
        CHECK(foundCall);
        CHECK(foundDeclaration);
        const auto tokens = ReadSemanticTokens(result, 4);
        const auto* declarationToken = FindSemanticToken(tokens, 0, column(firstLine, declaration));
        const auto* callToken = FindSemanticToken(tokens, 1, column(editedLine, call));
        REQUIRE(declarationToken);
        REQUIRE(callToken);
        CHECK(declarationToken->length == 6);
        CHECK(callToken->length == 6);
        CHECK(declarationToken->type == 2);
        CHECK(callToken->type == 2);

        bool foundDiagnostic = false;
        bool clearedDiagnostics = false;
        std::istringstream messages(result);
        std::string payload;
        while (angelscript_lsp::lsp_protocol::ReadMessage(messages, payload)) {
            jsonxx::Object message;
            REQUIRE(message.parse(payload));
            if (!message.has<jsonxx::String>("method") ||
                message.get<jsonxx::String>("method") != "textDocument/publishDiagnostics" ||
                !message.has<jsonxx::Object>("params")) continue;
            const auto params = message.get<jsonxx::Object>("params");
            if (!params.has<jsonxx::String>("uri") || params.get<jsonxx::String>("uri") != uri ||
                !params.has<jsonxx::Number>("version") || !params.has<jsonxx::Array>("diagnostics")) continue;
            const auto version = params.get<jsonxx::Number>("version");
            const auto diagnostics = params.get<jsonxx::Array>("diagnostics");
            if (version == 4 && diagnostics.empty()) clearedDiagnostics = true;
            if (version != 3) continue;
            for (unsigned int i = 0; i < diagnostics.size(); ++i) {
                const auto item = diagnostics.get<jsonxx::Object>(i);
                if (!item.has<jsonxx::String>("message") || item.get<jsonxx::String>("message") != "Expected '('") continue;
                const auto diagnosticRange = item.get<jsonxx::Object>("range");
                const auto start = diagnosticRange.get<jsonxx::Object>("start");
                const auto end = diagnosticRange.get<jsonxx::Object>("end");
                CHECK(start.get<jsonxx::Number>("line") == 1);
                CHECK(start.get<jsonxx::Number>("character") == column(brokenLine, diagnostic));
                CHECK(end.get<jsonxx::Number>("character") == column(brokenLine, diagnostic + 1));
                foundDiagnostic = true;
            }
        }
        CHECK(foundDiagnostic);
        CHECK(clearedDiagnostics);
    }
    std::filesystem::remove_all(root);
}
