#include "parser_adapter.h"

#include "as_builder.h"
#include "as_module.h"
#include "as_parser.h"
#include "as_scriptcode.h"
#include "as_scriptengine.h"
#include "as_scriptnode.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace angelscript_lsp::parser_adapter {
    namespace {
        source_structure::NodeKind ConvertNodeKind(const eScriptNode kind) {
            switch (kind) {
                case snScript: return source_structure::NodeKind::Script;
                case snFunction: return source_structure::NodeKind::Function;
                case snStatementBlock: return source_structure::NodeKind::StatementBlock;
                case snDeclaration: return source_structure::NodeKind::Declaration;
                case snClass: return source_structure::NodeKind::Class;
                case snInterface: return source_structure::NodeKind::Interface;
                case snEnum: return source_structure::NodeKind::Enum;
                case snNamespace: return source_structure::NodeKind::Namespace;
                case snVirtualProperty: return source_structure::NodeKind::VirtualProperty;
                case snFunctionCall: return source_structure::NodeKind::Call;
                default: return source_structure::NodeKind::Other;
            }
        }

        const asCScriptNode* FindNode(const asCScriptNode& root, const eScriptNode kind) {
            if (root.nodeType == kind) return &root;
            for (auto* child = root.firstChild; child; child = child->next)
                if (const auto* found = FindNode(*child, kind)) return found;
            return nullptr;
        }

        const asCScriptNode* FindCallIdentifier(const asCScriptNode& root) {
            if (root.nodeType == snIdentifier) return &root;
            for (auto* child = root.firstChild; child; child = child->next)
                if (const auto* found = FindCallIdentifier(*child)) return found;
            return nullptr;
        }

        bool FollowsMemberAccess(const std::string& source, const std::size_t offset) {
            auto previous = offset;
            while (previous > 0 && std::isspace(static_cast<unsigned char>(source[previous - 1]))) --previous;
            return previous > 0 && source[previous - 1] == '.';
        }

        bool CopyNode(const asCScriptNode& sourceNode, const std::string& source, Node& destination) {
            destination.kind = ConvertNodeKind(sourceNode.nodeType);
            if (sourceNode.tokenLength > 0 && sourceNode.tokenPos <= source.size() &&
                sourceNode.tokenLength <= source.size() - sourceNode.tokenPos) {
                destination.hasRange = true;
                destination.range = {sourceNode.tokenPos, sourceNode.tokenPos + sourceNode.tokenLength};
            }

            if (sourceNode.nodeType == snFunction) {
                const asCScriptNode* nameNode = nullptr;
                for (auto* child = sourceNode.firstChild; child && child->nodeType != snParameterList; child = child->next)
                    if (child->nodeType == snIdentifier)
                        nameNode = child;
                if (nameNode && nameNode->tokenLength > 0 && nameNode->tokenPos <= source.size() &&
                    nameNode->tokenLength <= source.size() - nameNode->tokenPos) {
                    destination.nameStart = nameNode->tokenPos;
                    destination.name.assign(source, nameNode->tokenPos, nameNode->tokenLength);
                    destination.hasName = true;
                }
            }

            if (sourceNode.nodeType == snFunctionCall) {
                const auto* name = FindCallIdentifier(sourceNode);
                if (name && name->tokenLength > 0 && name->tokenPos <= source.size() &&
                    name->tokenLength <= source.size() - name->tokenPos) {
                    destination.hasName = true;
                    destination.nameStart = name->tokenPos;
                    destination.name.assign(source, name->tokenPos, name->tokenLength);
                }
                const auto* arguments = FindNode(sourceNode, snArgList);
                if (arguments && arguments->tokenPos <= source.size() &&
                    arguments->tokenLength <= source.size() - arguments->tokenPos) {
                    destination.hasArgumentsRange = true;
                    destination.argumentsRange = {arguments->tokenPos, arguments->tokenPos + arguments->tokenLength};
                }
            }

            if (sourceNode.nodeType == snDeclaration) {
                const auto* dataType = sourceNode.firstChild;
                while (dataType && dataType->nodeType != snDataType) dataType = dataType->next;
                if (dataType && dataType->tokenLength > 0 && dataType->tokenPos <= source.size() &&
                    dataType->tokenLength <= source.size() - dataType->tokenPos) {
                    const auto* firstName = dataType->next;
                    while (firstName && firstName->nodeType != snIdentifier) firstName = firstName->next;
                    auto typeEnd = firstName && firstName->tokenPos >= dataType->tokenPos &&
                                   firstName->tokenPos <= source.size()
                                       ? firstName->tokenPos : dataType->tokenPos + dataType->tokenLength;
                    while (typeEnd > dataType->tokenPos &&
                           std::isspace(static_cast<unsigned char>(source[typeEnd - 1]))) --typeEnd;
                    auto type = source.substr(dataType->tokenPos, typeEnd - dataType->tokenPos);
                    if (type.find("/*") != std::string::npos || type.find("//") != std::string::npos)
                        type = source.substr(dataType->tokenPos, dataType->tokenLength);
                    for (auto* child = sourceNode.firstChild; child; child = child->next) {
                        if (child->nodeType != snIdentifier || child->tokenLength == 0 ||
                            child->tokenPos > source.size() || child->tokenLength > source.size() - child->tokenPos ||
                            FollowsMemberAccess(source, child->tokenPos))
                            continue;
                        Node variable;
                        variable.kind = NodeKind::Variable;
                        variable.hasRange = true;
                        variable.range = {child->tokenPos, child->tokenPos + child->tokenLength};
                        variable.hasName = true;
                        variable.nameStart = child->tokenPos;
                        variable.name.assign(source, child->tokenPos, child->tokenLength);
                        variable.type = type;
                        if (destination.hasRange && destination.range.start <= variable.nameStart &&
                            variable.range.end <= destination.range.end) {
                            variable.hasDeclarationRange = true;
                            variable.declarationRange = destination.range;
                        }
                        destination.children.push_back(std::move(variable));
                    }
                }
                return destination.hasRange;
            }

            for (auto* child = sourceNode.firstChild; child; child = child->next) {
                Node copied;
                CopyNode(*child, source, copied);
                if (sourceNode.nodeType == snArgList && copied.hasRange) copied.kind = NodeKind::Argument;
                destination.children.push_back(std::move(copied));
            }
            if (sourceNode.nodeType == snFunction) {
                const auto block = std::find_if(destination.children.begin(), destination.children.end(),
                    [](const Node& child) { return child.kind == NodeKind::StatementBlock && child.hasRange; });
                if (block != destination.children.end() && block->range.start < source.size() &&
                    source[block->range.start] == '{') {
                    destination.hasBodyRange = true;
                    destination.bodyRange = {block->range.start + 1, block->range.end};
                } else if (destination.hasRange && destination.range.end > 0 &&
                           source[destination.range.end - 1] == ';') {
                    destination.hasBodyRange = true;
                    destination.bodyRange = {destination.range.end, destination.range.end};
                }
            }
            return destination.hasRange;
        }

        void CopyFunctionBodies(const asCScriptNode& sourceNode, Node& destination, asCBuilder& builder,
                                asCScriptCode& script, const std::string& source) {
            if (sourceNode.nodeType == snFunction) {
                const auto* block = FindNode(sourceNode, snStatementBlock);
                if (block) {
                    asCParser bodyParser(&builder);
                    if (bodyParser.ParseStatementBlock(&script, const_cast<asCScriptNode*>(block)) >= 0) {
                        if (auto* parsedBody = bodyParser.GetScriptNode()) {
                            Node copiedBody;
                            CopyNode(*parsedBody, source, copiedBody);
                            std::function<void(Node&, ByteRange)> annotate = [&](Node& node, ByteRange scope) {
                                if (node.kind == NodeKind::StatementBlock && node.hasRange) scope = node.range;
                                if (node.kind == NodeKind::Variable && node.hasName) {
                                    node.hasScopeRange = true;
                                    node.scopeRange = scope;
                                    node.ownerFunction = destination.name;
                                    node.ownerFunctionStart = destination.nameStart;
                                }
                                for (auto& child : node.children) annotate(child, scope);
                            };
                            annotate(copiedBody, copiedBody.hasRange ? copiedBody.range : destination.range);
                            const auto existing = std::find_if(destination.children.begin(), destination.children.end(),
                                [](const Node& child) { return child.kind == NodeKind::StatementBlock; });
                            if (existing != destination.children.end()) *existing = std::move(copiedBody);
                            else destination.children.push_back(std::move(copiedBody));
                        }
                    }
                }
            }

            std::size_t childIndex = 0;
            for (auto* child = sourceNode.firstChild; child && childIndex < destination.children.size();
                 child = child->next, ++childIndex)
                if (child->nodeType != snDeclaration)
                    CopyFunctionBodies(*child, destination.children[childIndex], builder, script, source);
        }

        class ModuleCleanup {
        public:
            ModuleCleanup(asIScriptEngine& engine, std::string name) : engine_(engine), name_(std::move(name)) {}
            ~ModuleCleanup() { engine_.DiscardModule(name_.c_str()); }

        private:
            asIScriptEngine& engine_;
            std::string name_;
        };

        class SilentBuilder final : public asCBuilder {
        public:
            SilentBuilder(asCScriptEngine* engine, asCModule* module) : asCBuilder(engine, module) { silent = true; }
        };
    }

    Document ParseDocument(const asIScriptEngine& engine, const std::string& source, const std::string& sectionName) {
        Document result;
        auto* mutableEngine = const_cast<asIScriptEngine*>(&engine);
        auto* internalEngine = dynamic_cast<asCScriptEngine*>(mutableEngine);
        if (!internalEngine) return result;

        static std::atomic<std::uint64_t> nextModuleId{0};
        const auto moduleName = "__angelscript_lsp_parser_" + std::to_string(nextModuleId.fetch_add(1));
        auto* publicModule = mutableEngine->GetModule(moduleName.c_str(), asGM_ALWAYS_CREATE);
        if (!publicModule) return result;
        ModuleCleanup cleanup(*mutableEngine, moduleName);
        auto* module = dynamic_cast<asCModule*>(publicModule);
        if (!module) return result;

        SilentBuilder builder(internalEngine, module);
        asCScriptCode script;
        if (script.SetCode(sectionName.c_str(), source.data(), source.size(), true) < 0) return result;

        asCParser parser(&builder);
        const auto parseResult = parser.ParseScript(&script);
        if (const auto* root = parser.GetScriptNode()) {
            Node copiedRoot;
            CopyNode(*root, source, copiedRoot);
            CopyFunctionBodies(*root, copiedRoot, builder, script, source);
            result.roots.push_back(std::move(copiedRoot));
            result.parsed = parseResult >= 0;
        }
        return result;
    }

    Document EngineParser::Parse(const source_structure::ParseRequest& request) const {
        return request.engine ? ParseDocument(*request.engine, request.source, request.sectionName) : Document{};
    }

    std::optional<ByteRange> FindFunctionRange(const Document& document, const std::size_t nameStart,
                                               const std::string& name) {
        if (!document.parsed || name.empty()) return std::nullopt;
        const auto* function = source_structure::FindFunction(document, nameStart, name);
        return function && function->hasRange ? std::optional(function->range) : std::nullopt;
    }
}