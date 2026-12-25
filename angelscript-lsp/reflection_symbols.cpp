#include "reflection_symbols.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>

namespace angelscript_lsp::reflection {
    namespace {
        namespace fs = std::filesystem;

        std::string ToUtf8(const fs::path& path) {
            const auto value = path.u8string();
            return {reinterpret_cast<const char*>(value.data()), value.size()};
        }

        fs::path FromUtf8(const std::string& value) {
            return fs::u8path(value);
        }

        std::string QualifiedName(const char* name, const char* nameSpace) {
            const std::string value = name ? name : "";
            const std::string prefix = nameSpace ? nameSpace : "";
            return prefix.empty() ? value : prefix + "::" + value;
        }

        void AddReflectedSymbol(std::vector<ReflectedSymbol>& symbols, ReflectedSymbol symbol) {
            if (symbol.accessorProperty) {
                const auto existing = std::ranges::find_if(symbols, [&](const ReflectedSymbol& candidate) {
                    return candidate.accessorProperty && candidate.name == symbol.name &&
                           candidate.owner == symbol.owner;
                });
                if (existing != symbols.end()) {
                    if (symbol.propertyGetter && !existing->propertyGetter)
                        *existing = std::move(symbol);
                    return;
                }
            }
            symbols.push_back(std::move(symbol));
        }

        void AddFunctionSymbol(const asIScriptFunction* function, const asIScriptEngine* engine,
                               std::vector<ReflectedSymbol>& symbols, const char* nameOverride = nullptr) {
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
                const char* section = nullptr;
                if (function->GetDeclaredAt(&section, &property.row, &property.column) >= 0 && section && property.row > 0) {
                    property.path = ToUtf8(FromUtf8(section).lexically_normal());
                    property.column += 4;
                } else {
                    property.row = 0;
                    property.column = 0;
                }
                AddReflectedSymbol(symbols, std::move(property));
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

            for (asUINT index = 0; index < function->GetParamCount(); ++index) {
                int typeId = 0;
                asDWORD flags = 0;
                const char* name = nullptr;
                const char* defaultArgument = nullptr;
                if (function->GetParam(index, &typeId, &flags, &name, &defaultArgument) < 0) continue;
                const char* type = engine->GetTypeDeclaration(typeId, true);
                symbol.parameters.push_back({type ? type : "", name ? name : "",
                                             defaultArgument ? defaultArgument : "", flags});
            }

            const char* section = nullptr;
            if (function->GetDeclaredAt(&section, &symbol.row, &symbol.column) >= 0 && section && symbol.row > 0)
                symbol.path = ToUtf8(FromUtf8(section).lexically_normal());
            else {
                symbol.row = 0;
                symbol.column = 0;
            }
            if (function->GetFuncType() == asFUNC_SCRIPT) {
                for (asUINT index = 0; index < function->GetVarCount(); ++index) {
                    const char* name = nullptr;
                    int typeId = 0;
                    if (function->GetVar(index, &name, &typeId) < 0 || !name || !*name) continue;
                    if (const char* type = engine->GetTypeDeclaration(typeId, true))
                        symbol.locals.emplace_back(name, type);
                }
                for (asUINT index = 0; index < function->GetParamCount(); ++index) {
                    const char* name = nullptr;
                    int typeId = 0;
                    if (function->GetParam(index, &typeId, nullptr, &name) < 0 || !name || !*name) continue;
                    if (const char* type = engine->GetTypeDeclaration(typeId, true))
                        symbol.locals.emplace_back(name, type);
                }
            }
            AddReflectedSymbol(symbols, std::move(symbol));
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
                           std::vector<ReflectedSymbol>& symbols) {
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
            AddReflectedSymbol(symbols, std::move(typeSymbol));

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
                    AddReflectedSymbol(symbols, std::move(enumValue));
                }
            }

            for (asUINT index = 0; index < type->GetMethodCount(); ++index)
                AddFunctionSymbol(type->GetMethodByIndex(index, false), engine, symbols);

            for (asUINT index = 0; index < type->GetBehaviourCount(); ++index) {
                asEBehaviours behaviour = asBEHAVE_MAX;
                const asIScriptFunction* function = type->GetBehaviourByIndex(index, &behaviour);
                if (!function || function->GetFuncType() != asFUNC_SCRIPT ||
                    (behaviour != asBEHAVE_CONSTRUCT && behaviour != asBEHAVE_DESTRUCT))
                    continue;
                AddFunctionSymbol(function, engine, symbols, type->GetName());
            }

            for (asUINT index = 0; index < type->GetPropertyCount(); ++index) {
                const char* name = nullptr;
                int typeId = 0;
                if (type->GetProperty(index, &name, &typeId) < 0 || !name) continue;
                const char* declaration = type->GetPropertyDeclaration(index, true);
                ReflectedSymbol property;
                property.name = name;
                property.kind = "property";
                property.detail = declaration ? declaration : name;
                property.owner = qualifiedName;
                property.type = engine->GetTypeDeclaration(typeId, true) ?
                    engine->GetTypeDeclaration(typeId, true) : "";
                property.objectMember = true;
                AddReflectedSymbol(symbols, std::move(property));
            }
        }

        bool ReflectedSymbolLess(const ReflectedSymbol& left, const ReflectedSymbol& right) {
            if (left.name != right.name) return left.name < right.name;
            if (left.kind != right.kind) return left.kind < right.kind;
            if (left.detail != right.detail) return left.detail < right.detail;
            if (left.owner != right.owner) return left.owner < right.owner;
            if (left.path != right.path) return left.path < right.path;
            return left.row < right.row;
        }

        bool SameReflectedSymbol(const ReflectedSymbol& left, const ReflectedSymbol& right) {
            return left.name == right.name && left.kind == right.kind && left.detail == right.detail &&
                   left.owner == right.owner && left.path == right.path && left.row == right.row;
        }
    }

    void ReflectEngineSymbols(asIScriptEngine* engine, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols) {
        if (!engine) return;
        for (asUINT index = 0; index < engine->GetGlobalFunctionCount(); ++index)
            AddFunctionSymbol(engine->GetGlobalFunctionByIndex(index), engine, symbols);

        for (asUINT index = 0; index < engine->GetGlobalPropertyCount(); ++index) {
            const char* name = nullptr;
            const char* nameSpace = nullptr;
            int typeId = 0;
            if (engine->GetGlobalPropertyByIndex(index, &name, &nameSpace, &typeId) < 0 || !name) continue;
            const char* typeName = engine->GetTypeDeclaration(typeId, true);
            ReflectedSymbol property;
            property.name = name;
            property.kind = "variable";
            property.type = typeName ? typeName : "";
            property.owner = nameSpace ? nameSpace : "";
            property.detail = (typeName ? std::string(typeName) + " " : std::string{}) + name;
            AddReflectedSymbol(symbols, std::move(property));
        }

        for (asUINT index = 0; index < engine->GetObjectTypeCount(); ++index)
            if (const asITypeInfo* type = engine->GetObjectTypeByIndex(index); type && !type->GetModule())
                AddTypeSymbol(engine, type, nativeInterfaces, symbols);
        for (asUINT index = 0; index < engine->GetEnumCount(); ++index)
            if (const asITypeInfo* type = engine->GetEnumByIndex(index); type && !type->GetModule())
                AddTypeSymbol(engine, type, nativeInterfaces, symbols);
        for (asUINT index = 0; index < engine->GetFuncdefCount(); ++index)
            if (const asITypeInfo* type = engine->GetFuncdefByIndex(index); type && !type->GetModule())
                AddTypeSymbol(engine, type, nativeInterfaces, symbols);
        for (asUINT index = 0; index < engine->GetTypedefCount(); ++index)
            if (const asITypeInfo* type = engine->GetTypedefByIndex(index); type && !type->GetModule())
                AddTypeSymbol(engine, type, nativeInterfaces, symbols);
    }

    void ReflectModuleSymbols(const asIScriptModule* module, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols) {
        if (!module) return;
        const asIScriptEngine* engine = module->GetEngine();
        for (asUINT index = 0; index < module->GetFunctionCount(); ++index)
            AddFunctionSymbol(module->GetFunctionByIndex(index), engine, symbols);

        for (asUINT index = 0; index < module->GetGlobalVarCount(); ++index) {
            const char* name = nullptr;
            const char* nameSpace = nullptr;
            int typeId = 0;
            if (module->GetGlobalVar(index, &name, &nameSpace, &typeId) < 0 || !name) continue;
            const char* declaration = module->GetGlobalVarDeclaration(index, true);
            const char* typeName = engine->GetTypeDeclaration(typeId, true);
            ReflectedSymbol variable;
            variable.name = name;
            variable.kind = "variable";
            variable.detail = declaration ? declaration : name;
            variable.owner = nameSpace ? nameSpace : "";
            variable.type = typeName ? typeName : "";
            AddReflectedSymbol(symbols, std::move(variable));
        }

        for (asUINT index = 0; index < module->GetObjectTypeCount(); ++index)
            AddTypeSymbol(engine, module->GetObjectTypeByIndex(index), nativeInterfaces, symbols);
        for (asUINT index = 0; index < module->GetEnumCount(); ++index)
            AddTypeSymbol(engine, module->GetEnumByIndex(index), nativeInterfaces, symbols);
        for (asUINT index = 0; index < module->GetTypedefCount(); ++index)
            AddTypeSymbol(engine, module->GetTypedefByIndex(index), nativeInterfaces, symbols);
    }

    void SortAndUniqueSymbols(std::vector<ReflectedSymbol>& symbols) {
        std::ranges::sort(symbols, ReflectedSymbolLess);
        symbols.erase(std::ranges::unique(symbols, SameReflectedSymbol).begin(), symbols.end());
    }
}