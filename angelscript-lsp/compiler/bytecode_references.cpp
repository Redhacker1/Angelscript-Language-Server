#include "bytecode_references.h"

#include "as_module.h"
#include "as_namespace.h"
#include "as_objecttype.h"
#include "as_property.h"
#include "as_scriptengine.h"
#include "as_scriptfunction.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <tuple>
#include <unordered_map>

namespace angelscript_lsp::compiler
{
    namespace
    {
        struct LineEntry
        {
            std::string path;
            int row = 0;
            int column = 0;
            asUINT byteCodeOffset = 0;
            std::size_t pathIndex = 0;
        };

        struct SourceLines
        {
            std::string_view text;
            std::vector<std::size_t> starts;
        };

        std::string QualifiedName(const char* name, const char* nameSpace)
        {
            if (!name)
                return {};
            if (!nameSpace || !*nameSpace)
                return name;
            return std::string(nameSpace) + "::" + name;
        }

        template<typename Predicate>
        int FindPropertyIndex(asCObjectType* type, Predicate predicate)
        {
            if (!type)
                return -1;
            for (asUINT index = 0; index < type->properties.GetLength(); ++index)
            {
                const auto* property = type->properties[index];
                if (property && predicate(property))
                    return static_cast<int>(index);
            }
            return -1;
        }

        void CopyDeclaredLocation(asCScriptFunction* function, AnalysisReferenceTarget& target)
        {
            if (!function)
                return;
            const char* section = nullptr;
            function->GetDeclaredAt(&section, &target.row, &target.column);
            if (section)
                target.path = section;
        }

        AnalysisReferenceTarget FunctionTarget(asCScriptFunction* function)
        {
            AnalysisReferenceTarget target;
            target.name = function->GetName() ? function->GetName() : "";
            if (const auto* declaration = function->GetDeclaration(true, true, false))
                target.detail = declaration;
            target.paramCount = static_cast<int>(function->GetParamCount());
            target.requiredParams = target.paramCount;
            for (asUINT index = 0; index < function->GetParamCount(); ++index)
            {
                const char* defaultArgument = nullptr;
                function->GetParam(index, nullptr, nullptr, nullptr, &defaultArgument);
                if (defaultArgument && *defaultArgument)
                    target.requiredParams = std::min(target.requiredParams, static_cast<int>(index));
            }

            auto* objectType = function->GetObjectType();
            if (function->IsProperty())
            {
                target.kind = "property";
                if (target.name.starts_with("get_") || target.name.starts_with("set_"))
                    target.name.erase(0, 4);
            }
            else if (objectType)
                target.kind = "method";
            else
                target.kind = "function";

            if (objectType)
                target.owner = QualifiedName(objectType->GetName(), objectType->GetNamespace());
            else
                target.owner = function->GetNamespace() ? function->GetNamespace() : "";

            target.nativeApi = function->GetFuncType() != asFUNC_SCRIPT;
            CopyDeclaredLocation(function, target);
            return target;
        }

        asCScriptFunction* ResolveVirtualFunction(asCScriptFunction* function, asCObjectType* receiverType)
        {
            if (!function || function->GetFuncType() != asFUNC_VIRTUAL || !receiverType)
                return function;
            auto* declaringType = static_cast<asCObjectType*>(function->GetObjectType());
            if (!declaringType || function->vfTableIdx >= receiverType->virtualFunctionTable.GetLength())
                return function;
            auto* baseType = receiverType;
            while (baseType && baseType != declaringType)
                baseType = baseType->derivedFrom;
            if (!baseType)
                return function;
            auto* implementation = receiverType->virtualFunctionTable[function->vfTableIdx];
            return implementation ? implementation : function;
        }

        bool IsImplicitMethodCall(const std::unordered_map<std::string, SourceLines>& sourceTexts,
                                  const std::string& path, const int row, const int column,
                                  const char* methodName)
        {
            if (!methodName || !*methodName || row <= 0 || column <= 0)
                return false;
            const auto source = sourceTexts.find(path);
            if (source == sourceTexts.end())
                return false;
            const auto lineIndex = static_cast<std::size_t>(row - 1);
            if (lineIndex >= source->second.starts.size()) return false;
            const auto lineStart = source->second.starts[lineIndex];
            const auto lineEnd = lineIndex + 1 < source->second.starts.size()
                                     ? source->second.starts[lineIndex + 1] - 1
                                     : source->second.text.size();
            const auto lineLength = lineEnd - lineStart;
            const auto searchStart = std::min(lineLength, static_cast<std::size_t>(column - 1));
            const std::string_view line(source->second.text.data() + lineStart, lineLength);
            auto namePosition = line.find(methodName, searchStart);
            while (namePosition != std::string_view::npos)
            {
                const auto nameEnd = namePosition + std::char_traits<char>::length(methodName);
                const auto isIdentifierCharacter = [](const unsigned char character)
                {
                    return std::isalnum(character) || character == '_';
                };
                const bool startsIdentifier = namePosition == 0 ||
                    !isIdentifierCharacter(static_cast<unsigned char>(line[namePosition - 1]));
                const bool endsIdentifier = nameEnd == line.size() ||
                    !isIdentifierCharacter(static_cast<unsigned char>(line[nameEnd]));
                if (startsIdentifier && endsIdentifier)
                {
                    auto previous = namePosition;
                    while (previous > 0 && std::isspace(static_cast<unsigned char>(line[previous - 1])))
                        --previous;
                    return previous == 0 || (line[previous - 1] != '.' && line[previous - 1] != ':');
                }
                namePosition = line.find(methodName, nameEnd);
            }
            return false;
        }

        bool IsCallInstruction(const asBYTE opcode)
        {
            return opcode == asBC_CALL || opcode == asBC_CALLSYS || opcode == asBC_CALLBND ||
                   opcode == asBC_CALLINTF || opcode == asBC_Thiscall1;
        }

        bool IsGlobalReferenceInstruction(const asBYTE opcode)
        {
            return opcode == asBC_PGA || opcode == asBC_PshGPtr || opcode == asBC_LDG ||
                   opcode == asBC_PshG4 || opcode == asBC_LdGRdR4 || opcode == asBC_SetG4 ||
                   opcode == asBC_CpyVtoG4 || opcode == asBC_CpyGtoV4;
        }

        bool IsObjectPropertyInstruction(const asBYTE opcode)
        {
            return opcode == asBC_ADDSi || opcode == asBC_LoadThisR || opcode == asBC_LoadRObjR ||
                   opcode == asBC_LoadVObjR;
        }

        AnalysisReferenceTarget GlobalTarget(asCModule* module, asCScriptEngine* engine, void* address)
        {
            AnalysisReferenceTarget target;
            if (!address)
                return target;
            auto moduleGlobals = module->m_scriptGlobals.List();
            while (moduleGlobals)
            {
                auto* property = *moduleGlobals;
                if (property && property->GetAddressOfValue() == address)
                {
                    target.kind = "variable";
                    target.name = property->name.AddressOf();
                    target.owner = property->nameSpace ? property->nameSpace->name.AddressOf() : "";
                    target.nativeApi = false;
                    if (auto* initializer = property->GetInitFunc())
                        CopyDeclaredLocation(initializer, target);
                    return target;
                }
                moduleGlobals++;
            }

            const auto* publicEngine = static_cast<asIScriptEngine*>(engine);
            for (asUINT index = 0; index < engine->globalProperties.GetLength(); ++index)
            {
                auto* property = engine->globalProperties[index];
                if (!property || property->GetAddressOfValue() != address)
                    continue;
                const char* name = nullptr;
                const char* nameSpace = nullptr;
                void* propertyAddress = nullptr;
                if (publicEngine->GetGlobalPropertyByIndex(index, &name, &nameSpace, nullptr, nullptr,
                                                           nullptr, &propertyAddress) < 0)
                    return target;
                if (propertyAddress != address)
                    return target;
                target.kind = "variable";
                target.name = name ? name : "";
                target.owner = nameSpace ? nameSpace : "";
                target.nativeApi = true;
                return target;
            }
            return target;
        }

        AnalysisReferenceTarget ObjectPropertyTarget(asCScriptEngine* engine, const int typeId,
                                                      const int byteOffset)
        {
            AnalysisReferenceTarget target;
            auto* typeInfo = engine->GetTypeInfoById(typeId);
            auto* objectType = typeInfo ? static_cast<asCObjectType*>(typeInfo) : nullptr;
            if (!objectType) return target;
            asCObjectProperty* property = nullptr;
            auto* declaringType = objectType;
            while (declaringType && !property)
            {
                const auto propertyIndex = FindPropertyIndex(declaringType, [byteOffset](const auto* candidate)
                {
                    return candidate->byteOffset == byteOffset;
                });
                if (propertyIndex >= 0)
                    property = declaringType->properties[static_cast<asUINT>(propertyIndex)];
                else
                    declaringType = declaringType->derivedFrom;
            }
            if (!property) return target;

            while (property->isInherited && declaringType->derivedFrom)
            {
                auto* baseType = declaringType->derivedFrom;
                const auto inheritedIndex = FindPropertyIndex(baseType, [property](const auto* candidate)
                {
                    return candidate->name == property->name && candidate->byteOffset == property->byteOffset;
                });
                if (inheritedIndex < 0)
                    break;
                declaringType = baseType;
                property = declaringType->properties[static_cast<asUINT>(inheritedIndex)];
            }

            target.kind = "property";
            target.name = property->name.AddressOf();
            target.owner = QualifiedName(declaringType->GetName(), declaringType->GetNamespace());
            const auto propertyIndex = FindPropertyIndex(declaringType, [property](const auto* candidate)
            {
                return candidate == property;
            });
            if (propertyIndex >= 0)
                target.detail = declaringType->GetPropertyDeclaration(static_cast<asUINT>(propertyIndex), true);
            return target;
        }

        bool SameTarget(const AnalysisReferenceTarget& left, const AnalysisReferenceTarget& right)
        {
            return std::tie(left.kind, left.name, left.owner, left.detail, left.path, left.row, left.column) ==
                   std::tie(right.kind, right.name, right.owner, right.detail, right.path, right.row, right.column);
        }

        void AddTarget(AnalysisStatementReferences& references, AnalysisReferenceTarget target)
        {
            if (target.kind.empty() || target.name.empty())
                return;
            if (std::ranges::none_of(references.targets, [&](const AnalysisReferenceTarget& existing)
            {
                return SameTarget(existing, target);
            }))
                references.targets.push_back(std::move(target));
        }
    }

    void CollectModuleReferences(asIScriptModule* scriptModule,
                                 std::vector<AnalysisStatementReferences>& references,
                                 const std::vector<std::pair<std::string, std::string_view>>& sourceTexts)
    {
        auto* module = scriptModule ? static_cast<asCModule*>(scriptModule) : nullptr;
        auto* engine = module ? static_cast<asCScriptEngine*>(module->GetEngine()) : nullptr;
        if (!module || !engine)
            return;

        std::unordered_map<std::string, SourceLines> indexedSources;
        indexedSources.reserve(sourceTexts.size());
        for (const auto& [path, text] : sourceTexts)
        {
            SourceLines lines;
            lines.text = text;
            lines.starts.push_back(0);
            for (std::size_t offset = 0; offset < text.size(); ++offset)
                if (text[offset] == '\n') lines.starts.push_back(offset + 1);
            indexedSources.emplace(path, std::move(lines));
        }

        std::unordered_map<std::string, std::size_t> statementPathIndices;
        std::vector<std::string> statementPaths;
        const auto internStatementPath = [&](const std::string& path)
        {
            const auto [found, inserted] = statementPathIndices.try_emplace(path, statementPaths.size());
            if (inserted)
                statementPaths.push_back(path);
            return found->second;
        };
        std::map<std::tuple<std::size_t, int, int>, AnalysisStatementReferences> statements;
        for (asUINT functionIndex = 0; functionIndex < module->m_scriptFunctions.GetLength(); ++functionIndex)
        {
            auto* function = module->m_scriptFunctions[functionIndex];
            if (!function || function->GetFuncType() != asFUNC_SCRIPT || !function->scriptData ||
                function->GetLineEntryCount() <= 0)
                continue;
            auto* objectType = function->GetObjectType();
            if (function->traits.GetTrait(asTRAIT_CONSTRUCTOR) ||
                (objectType && function->GetName() && objectType->GetName() &&
                 std::string(function->GetName()) == objectType->GetName()))
                continue;

            asUINT byteCodeLength = 0;
            asDWORD* byteCode = function->GetByteCode(&byteCodeLength);
            if (!byteCode || !byteCodeLength)
                continue;

            std::vector<LineEntry> lines;
            lines.reserve(static_cast<std::size_t>(function->GetLineEntryCount()));
            for (int lineIndex = 0; lineIndex < function->GetLineEntryCount(); ++lineIndex)
            {
                int row = 0;
                int column = 0;
                const char* path = nullptr;
                const asDWORD* lineByteCode = nullptr;
                if (function->GetLineEntry(static_cast<asUINT>(lineIndex), &row, &column, &path, &lineByteCode) < 0 ||
                    !path || !lineByteCode || lineByteCode < byteCode ||
                    lineByteCode >= byteCode + byteCodeLength)
                    continue;
                lines.push_back({path, row, column, static_cast<asUINT>(lineByteCode - byteCode),
                                 internStatementPath(path)});
            }
            if (lines.empty())
                continue;

            for (asUINT offset = 0; offset < byteCodeLength;)
            {
                const auto opcode = *reinterpret_cast<const asBYTE*>(&byteCode[offset]);
                if (opcode >= asBC_MAXBYTECODE)
                    break;
                const int instructionSize = asBCTypeSize[asBCInfo[opcode].type];
                if (instructionSize <= 0 || offset + static_cast<asUINT>(instructionSize) > byteCodeLength)
                    break;

                auto line = std::upper_bound(lines.begin(), lines.end(), offset,
                                             [](const asUINT position, const LineEntry& entry)
                                             {
                                                 return position < entry.byteCodeOffset;
                                             });
                if (line != lines.begin())
                {
                    --line;
                    const auto key = std::tuple<std::size_t, int, int>{line->pathIndex, line->row, line->column};
                    auto [statement, inserted] = statements.try_emplace(key);
                    if (inserted)
                    {
                        statement->second.path = statementPaths[line->pathIndex];
                        statement->second.row = line->row;
                        statement->second.column = line->column;
                        statement->second.endRow = line->row + 1;
                        statement->second.endColumn = 1;
                        const auto lineIndex = static_cast<std::size_t>(line - lines.begin());
                        for (std::size_t next = lineIndex + 1; next < lines.size(); ++next)
                        {
                            if (lines[next].path != line->path)
                                continue;
                            if (lines[next].row > line->row ||
                                (lines[next].row == line->row && lines[next].column > line->column))
                            {
                                statement->second.endRow = lines[next].row;
                                statement->second.endColumn = lines[next].column;
                                break;
                            }
                        }
                    }

                    auto& targets = statement->second;
                    const auto* instruction = &byteCode[offset];
                    if (IsCallInstruction(opcode))
                    {
                        if (auto* calledFunction = function->GetCalledFunction(offset))
                        {
                            auto* receiverType = static_cast<asCObjectType*>(function->GetObjectType());
                            if (IsImplicitMethodCall(indexedSources, line->path, line->row, line->column,
                                                     calledFunction->GetName()))
                                calledFunction = ResolveVirtualFunction(calledFunction, receiverType);
                            if (!calledFunction->traits.GetTrait(asTRAIT_CONSTRUCTOR))
                                AddTarget(targets, FunctionTarget(calledFunction));
                        }
                    }
                    else if (opcode == asBC_FuncPtr)
                    {
                        auto* referencedFunction = reinterpret_cast<asCScriptFunction*>(asBC_PTRARG(instruction));
                        if (referencedFunction && !referencedFunction->traits.GetTrait(asTRAIT_CONSTRUCTOR))
                            AddTarget(targets, FunctionTarget(referencedFunction));
                    }
                    else if (IsObjectPropertyInstruction(opcode))
                    {
                        const bool optimizedObjectAccess = opcode == asBC_LoadRObjR || opcode == asBC_LoadVObjR;
                        const int typeId = static_cast<int>(asBC_DWORDARG(
                            optimizedObjectAccess ? instruction + 1 : instruction));
                        const int byteOffset = optimizedObjectAccess ? asBC_SWORDARG1(instruction)
                                                                     : asBC_SWORDARG0(instruction);
                        AddTarget(targets, ObjectPropertyTarget(engine, typeId, byteOffset));
                    }
                    else if (IsGlobalReferenceInstruction(opcode))
                        AddTarget(targets, GlobalTarget(module, engine,
                                                        reinterpret_cast<void*>(asBC_PTRARG(instruction))));
                }
                offset += static_cast<asUINT>(instructionSize);
            }
        }

        for (auto& [key, statement] : statements)
        {
            static_cast<void>(key);
            if (!statement.targets.empty())
                references.push_back(std::move(statement));
        }
    }
}