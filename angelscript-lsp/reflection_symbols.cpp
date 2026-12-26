#include "reflection_symbols.h"
#include "path_utils.h"
#include "string_utils.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace angelscript_lsp::reflection {
    namespace {
        namespace fs = std::filesystem;
        namespace path_utils = angelscript_lsp::path_utils;

        void InitializeVariableSymbol(ReflectedSymbol& symbol, const std::string_view name,
                                      const std::string_view kind, const std::string_view owner,
                                      const std::string_view type) {
            symbol.name.assign(name.data(), name.size());
            symbol.kind.assign(kind.data(), kind.size());
            symbol.owner.assign(owner.data(), owner.size());
            symbol.type.assign(type.data(), type.size());
        }

        bool SetDeclaredLocation(const asIScriptFunction* function, ReflectedSymbol& symbol) {
            const char* section = nullptr;
            if (function->GetDeclaredAt(&section, &symbol.row, &symbol.column) >= 0 && section && symbol.row > 0) {
                symbol.path = path_utils::ToUtf8(path_utils::FromUtf8(section).lexically_normal());
                return true;
            }
            symbol.row = 0;
            symbol.column = 0;
            return false;
        }

        std::string AccessorPropertyKey(const ReflectedSymbol& symbol) {
            return symbol.name + '\n' + symbol.owner;
        }

        void InitializeAccessorPropertyIndex(const std::vector<ReflectedSymbol>& symbols,
                                             AccessorPropertyIndex& accessorPropertyIndex) {
            if (accessorPropertyIndex.initialized) return;
            accessorPropertyIndex.positions.reserve(symbols.size());
            for (std::size_t index = 0; index < symbols.size(); ++index)
                if (symbols[index].accessorProperty)
                    accessorPropertyIndex.positions.emplace(AccessorPropertyKey(symbols[index]), index);
            accessorPropertyIndex.initialized = true;
        }

        void AddReflectedSymbol(std::vector<ReflectedSymbol>& symbols, ReflectedSymbol symbol,
                                AccessorPropertyIndex& accessorPropertyIndex) {
            if (symbol.accessorProperty) {
                const auto key = AccessorPropertyKey(symbol);
                const auto existing = accessorPropertyIndex.positions.find(key);
                if (existing != accessorPropertyIndex.positions.end()) {
                    auto& existingSymbol = symbols[existing->second];
                    if (symbol.propertyGetter && !existingSymbol.propertyGetter)
                        existingSymbol = std::move(symbol);
                    return;
                }
                accessorPropertyIndex.positions.emplace(key, symbols.size());
            }
            symbols.push_back(std::move(symbol));
        }

        void AddFunctionSymbol(const asIScriptFunction* function, const asIScriptEngine* engine,
                               std::vector<ReflectedSymbol>& symbols,
                               AccessorPropertyIndex& accessorPropertyIndex,
                               const char* nameOverride = nullptr) {
            if (!function || !engine || !function->GetName() || !function->GetDeclaration()) return;
            const asITypeInfo* objectType = function->GetObjectType();
            if (function->IsProperty()) {
                const std::string functionName = function->GetName();
                const bool getter = functionName.compare(0, 4, "get_") == 0;
                const bool setter = functionName.compare(0, 4, "set_") == 0;
                if ((!getter && !setter) || functionName.size() == 4) return;

                int propertyTypeId = getter ? function->GetReturnTypeId() : 0;
                if (setter && function->GetParamCount() > 0)
                    function->GetParam(function->GetParamCount() - 1, &propertyTypeId, nullptr, nullptr);
                const char* propertyType = propertyTypeId ? engine->GetTypeDeclaration(propertyTypeId, true) : nullptr;
                ReflectedSymbol property;
                property.name = functionName.substr(4);
                property.kind = "property";
                property.owner = objectType
                    ? QualifiedName(objectType->GetName(), objectType->GetNamespace())
                    : (function->GetNamespace() ? function->GetNamespace() : "");
                property.type = propertyType ? propertyType : "";
                property.returnType = property.type;
                property.detail = (property.type.empty() ? std::string{} : property.type + " ") +
                    (property.owner.empty() ? property.name : property.owner + "::" + property.name);
                property.accessorProperty = true;
                property.propertyGetter = getter;
                property.objectMember = objectType != nullptr;
                if (SetDeclaredLocation(function, property))
                    property.column += 4;
                AddReflectedSymbol(symbols, std::move(property), accessorPropertyIndex);
                return;
            }

            ReflectedSymbol symbol;
            symbol.name = nameOverride && *nameOverride ? nameOverride : function->GetName();
            symbol.kind = objectType ? "method" : "function";
            symbol.detail = function->GetDeclaration(true, true, true);
            symbol.owner = objectType
                ? QualifiedName(objectType->GetName(), objectType->GetNamespace())
                : (function->GetNamespace() ? function->GetNamespace() : "");
            const int returnTypeId = function->GetReturnTypeId();
            if (returnTypeId != asTYPEID_VOID)
                if (const char* returnType = engine->GetTypeDeclaration(returnTypeId, true))
                    symbol.returnType = returnType;
            if (objectType) symbol.type = symbol.owner;

            const bool scriptFunction = function->GetFuncType() == asFUNC_SCRIPT;
            std::vector<std::size_t> parameterLocalIndices;
            for (asUINT index = 0; index < function->GetParamCount(); ++index) {
                int typeId = 0;
                asDWORD flags = 0;
                const char* name = nullptr;
                const char* defaultArgument = nullptr;
                if (function->GetParam(index, &typeId, &flags, &name, &defaultArgument) < 0) continue;
                const char* type = engine->GetTypeDeclaration(typeId, true);
                symbol.parameters.push_back({type ? type : "", name ? name : "",
                                             defaultArgument ? defaultArgument : "", flags});
                if (scriptFunction && name && *name && type)
                    parameterLocalIndices.push_back(symbol.parameters.size() - 1);
            }

            SetDeclaredLocation(function, symbol);
            if (scriptFunction) {
                for (asUINT index = 0; index < function->GetVarCount(); ++index) {
                    const char* name = nullptr;
                    int typeId = 0;
                    if (function->GetVar(index, &name, &typeId) < 0 || !name || !*name) continue;
                    if (const char* type = engine->GetTypeDeclaration(typeId, true))
                        symbol.locals.emplace_back(name, type);
                }
                for (const std::size_t index : parameterLocalIndices) {
                    const auto& parameter = symbol.parameters[index];
                    symbol.locals.emplace_back(parameter.name, parameter.type);
                }
            }
            AddReflectedSymbol(symbols, std::move(symbol), accessorPropertyIndex);
        }

        bool IsScriptInterface(const asITypeInfo* type) {
            if (!type || type->GetMethodCount() == 0) return false;
            for (asUINT index = 0; index < type->GetMethodCount(); ++index)
                if (const auto method = type->GetMethodByIndex(index); !method ||
                    method->GetFuncType() != asFUNC_INTERFACE)
                    return false;
            return true;
        }

        void AddTypeSymbol(const asIScriptEngine* engine, const asITypeInfo* type,
                           const std::set<std::string>& nativeInterfaces,
                           std::vector<ReflectedSymbol>& symbols,
                           AccessorPropertyIndex& accessorPropertyIndex) {
            if (!engine || !type || !type->GetName()) return;

            const std::string qualifiedName = QualifiedName(type->GetName(), type->GetNamespace());
            const asQWORD flags = type->GetFlags();
            ReflectedSymbol typeSymbol;
            typeSymbol.name = type->GetName();
            typeSymbol.owner = type->GetNamespace() ? type->GetNamespace() : "";
            typeSymbol.type = qualifiedName;
            if (const auto baseType = type->GetBaseType())
                typeSymbol.baseType = QualifiedName(baseType->GetName(), baseType->GetNamespace());
            if (flags & asOBJ_ENUM) {
                typeSymbol.kind = "enum";
                typeSymbol.detail = "enum " + qualifiedName;
            } else if (flags & asOBJ_FUNCDEF) {
                typeSymbol.kind = "funcdef";
                const asIScriptFunction* signature = type->GetFuncdefSignature();
                typeSymbol.detail = signature && signature->GetDeclaration(true, true, true)
                    ? signature->GetDeclaration(true, true, true)
                    : "funcdef " + qualifiedName;
            } else if (flags & asOBJ_TYPEDEF) {
                typeSymbol.kind = "typedef";
                typeSymbol.detail = "typedef " + qualifiedName;
            } else if (nativeInterfaces.contains(qualifiedName) || IsScriptInterface(type)) {
                typeSymbol.kind = "interface";
                typeSymbol.detail = "interface " + qualifiedName;
            } else {
                typeSymbol.kind = "class";
                typeSymbol.detail = "class " + qualifiedName;
            }
            AddReflectedSymbol(symbols, std::move(typeSymbol), accessorPropertyIndex);

            if (flags & asOBJ_ENUM) {
                for (asUINT index = 0; index < type->GetEnumValueCount(); ++index) {
                    asINT64 value = 0;
                    const char* valueName = type->GetEnumValueByIndex(index, &value);
                    if (!valueName) continue;
                    ReflectedSymbol enumValue;
                    enumValue.name = valueName;
                    enumValue.kind = "enumValue";
                    enumValue.owner = qualifiedName;
                    enumValue.type = qualifiedName;
                    enumValue.detail = qualifiedName + "::" + valueName + " = " + std::to_string(value);
                    AddReflectedSymbol(symbols, std::move(enumValue), accessorPropertyIndex);
                }
            }

            for (asUINT index = 0; index < type->GetMethodCount(); ++index)
                AddFunctionSymbol(type->GetMethodByIndex(index, false), engine, symbols, accessorPropertyIndex);

            for (asUINT index = 0; index < type->GetBehaviourCount(); ++index) {
                asEBehaviours behaviour = asBEHAVE_MAX;
                const asIScriptFunction* function = type->GetBehaviourByIndex(index, &behaviour);
                if (!function || function->GetFuncType() != asFUNC_SCRIPT ||
                    (behaviour != asBEHAVE_CONSTRUCT && behaviour != asBEHAVE_DESTRUCT))
                    continue;
                AddFunctionSymbol(function, engine, symbols, accessorPropertyIndex, type->GetName());
            }

            for (asUINT index = 0; index < type->GetPropertyCount(); ++index) {
                const char* name = nullptr;
                int typeId = 0;
                if (type->GetProperty(index, &name, &typeId) < 0 || !name) continue;
                const char* declaration = type->GetPropertyDeclaration(index, true);
                const std::string propertyDeclaration = declaration ? declaration : name;
                const char* typeName = engine->GetTypeDeclaration(typeId, true);
                ReflectedSymbol property;
                InitializeVariableSymbol(property, name, "property", qualifiedName, typeName ? typeName : "");
                property.detail = propertyDeclaration;
                property.objectMember = true;
                AddReflectedSymbol(symbols, std::move(property), accessorPropertyIndex);
            }
        }

        template <typename Count, typename Getter, typename Accept>
        void VisitTypes(Count&& count, Getter&& get, Accept&& accept) {
            for (asUINT index = 0; index < count(); ++index)
                if (const asITypeInfo* type = get(index))
                    accept(type);
        }

        auto ReflectedSymbolKey(const ReflectedSymbol& symbol) {
            return std::tie(symbol.name, symbol.kind, symbol.detail, symbol.owner, symbol.path, symbol.row);
        }

        bool ReflectedSymbolLess(const ReflectedSymbol& left, const ReflectedSymbol& right) {
            return ReflectedSymbolKey(left) < ReflectedSymbolKey(right);
        }

        bool SameReflectedSymbol(const ReflectedSymbol& left, const ReflectedSymbol& right) {
            return ReflectedSymbolKey(left) == ReflectedSymbolKey(right);
        }
    }

    std::string QualifiedName(const std::string_view name, const std::string_view nameSpace) {
        return angelscript_lsp::string_utils::JoinNamespace(nameSpace, name);
    }

    void ForEachGlobalProperty(const asIScriptEngine* engine,
                               const std::function<void(const char*, const char*, int)>& visitor) {
        if (!engine) return;
        for (asUINT index = 0; index < engine->GetGlobalPropertyCount(); ++index) {
            const char* name = nullptr;
            const char* nameSpace = nullptr;
            int typeId = 0;
            if (engine->GetGlobalPropertyByIndex(index, &name, &nameSpace, &typeId) >= 0 && name)
                visitor(name, nameSpace, typeId);
        }
    }

    void ReflectEngineSymbols(asIScriptEngine* engine, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols) {
        if (!engine) return;
        AccessorPropertyIndex accessorPropertyIndex;
        InitializeAccessorPropertyIndex(symbols, accessorPropertyIndex);
        for (asUINT index = 0; index < engine->GetGlobalFunctionCount(); ++index)
            AddFunctionSymbol(engine->GetGlobalFunctionByIndex(index), engine, symbols, accessorPropertyIndex);

        ForEachGlobalProperty(engine, [&](const char* name, const char* nameSpace, const int typeId) {
            const char* typeName = engine->GetTypeDeclaration(typeId, true);
            ReflectedSymbol property;
            InitializeVariableSymbol(property, name, "variable", nameSpace ? nameSpace : "",
                                     typeName ? typeName : "");
            property.detail = (typeName ? std::string(typeName) + " " : std::string{}) + name;
            AddReflectedSymbol(symbols, std::move(property), accessorPropertyIndex);
        });

        VisitTypes([engine] { return engine->GetObjectTypeCount(); },
                   [engine](const asUINT index) { return engine->GetObjectTypeByIndex(index); },
                   [&](const asITypeInfo* type) {
                       if (!type->GetModule()) AddTypeSymbol(engine, type, nativeInterfaces, symbols,
                                                            accessorPropertyIndex);
                   });
        VisitTypes([engine] { return engine->GetEnumCount(); },
                   [engine](const asUINT index) { return engine->GetEnumByIndex(index); },
                   [&](const asITypeInfo* type) {
                       if (!type->GetModule()) AddTypeSymbol(engine, type, nativeInterfaces, symbols,
                                                            accessorPropertyIndex);
                   });
        VisitTypes([engine] { return engine->GetFuncdefCount(); },
                   [engine](const asUINT index) { return engine->GetFuncdefByIndex(index); },
                   [&](const asITypeInfo* type) {
                       if (!type->GetModule()) AddTypeSymbol(engine, type, nativeInterfaces, symbols,
                                                            accessorPropertyIndex);
                   });
        VisitTypes([engine] { return engine->GetTypedefCount(); },
                   [engine](const asUINT index) { return engine->GetTypedefByIndex(index); },
                   [&](const asITypeInfo* type) {
                       if (!type->GetModule()) AddTypeSymbol(engine, type, nativeInterfaces, symbols,
                                                            accessorPropertyIndex);
                   });
    }

    void ReflectModuleSymbols(const asIScriptModule* module, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols,
                              AccessorPropertyIndex& accessorPropertyIndex) {
        if (!module) return;
        InitializeAccessorPropertyIndex(symbols, accessorPropertyIndex);
        const asIScriptEngine* engine = module->GetEngine();
        for (asUINT index = 0; index < module->GetFunctionCount(); ++index)
            AddFunctionSymbol(module->GetFunctionByIndex(index), engine, symbols, accessorPropertyIndex);

        for (asUINT index = 0; index < module->GetGlobalVarCount(); ++index) {
            const char* name = nullptr;
            const char* nameSpace = nullptr;
            int typeId = 0;
            if (module->GetGlobalVar(index, &name, &nameSpace, &typeId) < 0 || !name) continue;
            const char* declaration = module->GetGlobalVarDeclaration(index, true);
            const char* typeName = engine->GetTypeDeclaration(typeId, true);
            ReflectedSymbol variable;
            InitializeVariableSymbol(variable, name, "variable", nameSpace ? nameSpace : "",
                                     typeName ? typeName : "");
            variable.detail = declaration ? declaration : name;
            AddReflectedSymbol(symbols, std::move(variable), accessorPropertyIndex);
        }

        VisitTypes([module] { return module->GetObjectTypeCount(); },
                   [module](const asUINT index) { return module->GetObjectTypeByIndex(index); },
                   [&](const asITypeInfo* type) {
                       AddTypeSymbol(engine, type, nativeInterfaces, symbols, accessorPropertyIndex);
                   });
        VisitTypes([module] { return module->GetEnumCount(); },
                   [module](const asUINT index) { return module->GetEnumByIndex(index); },
                   [&](const asITypeInfo* type) {
                       AddTypeSymbol(engine, type, nativeInterfaces, symbols, accessorPropertyIndex);
                   });
        VisitTypes([module] { return module->GetTypedefCount(); },
                   [module](const asUINT index) { return module->GetTypedefByIndex(index); },
                   [&](const asITypeInfo* type) {
                       AddTypeSymbol(engine, type, nativeInterfaces, symbols, accessorPropertyIndex);
                   });
    }

    void SortAndUniqueSymbols(std::vector<ReflectedSymbol>& symbols) {
        std::ranges::sort(symbols, ReflectedSymbolLess);
        symbols.erase(std::ranges::unique(symbols, SameReflectedSymbol).begin(), symbols.end());
    }

    std::vector<ReflectedSymbol> MergeSortedUniqueSymbols(std::vector<ReflectedSymbol> sortedSymbols,
                                                          std::vector<ReflectedSymbol> otherSymbols) {
        SortAndUniqueSymbols(otherSymbols);
        std::vector<ReflectedSymbol> merged;
        merged.reserve(sortedSymbols.size() + otherSymbols.size());
        std::merge(std::make_move_iterator(sortedSymbols.begin()), std::make_move_iterator(sortedSymbols.end()),
                   std::make_move_iterator(otherSymbols.begin()), std::make_move_iterator(otherSymbols.end()),
                   std::back_inserter(merged), ReflectedSymbolLess);
        merged.erase(std::ranges::unique(merged, SameReflectedSymbol).begin(), merged.end());
        return merged;
    }
}