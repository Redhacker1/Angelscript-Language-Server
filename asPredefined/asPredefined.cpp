//
// Created by donov on 9/28/2025.
//

#include "asPredefined.h"

namespace
{
    template <class Stream>
    void printEnumList(const asIScriptEngine* engine, Stream& stream)
    {
        for (int i = 0; i < engine->GetEnumCount(); i++)
        {
            const auto e = engine->GetEnumByIndex(i);
            if (not e) continue;
            const std::string_view ns = e->GetNamespace();
            if (not ns.empty()) stream << util::Format("namespace {0} {{\n", ns);
            stream << util::Format("enum {0} {{\n", e->GetName());
            for (int j = 0; j < e->GetEnumValueCount(); ++j)
            {
                stream << util::Format("\t{0}", e->GetEnumValueByIndex(j, nullptr));
                if (j < e->GetEnumValueCount() - 1) stream << ",";
                stream << "\n";
            }
            stream << "}\n";
            if (not ns.empty()) stream << "}\n";
        }
    }

    template <class Stream>
    void printClassTypeList(const asIScriptEngine* engine, Stream& stream)
    {
        for (int i = 0; i < engine->GetObjectTypeCount(); i++)
        {
            const auto t = engine->GetObjectTypeByIndex(i);
            if (not t) continue;
            if (!IsValidPredefinedTypeName(t->GetName())) continue;

            const std::string_view ns = t->GetNamespace();
            if (not ns.empty()) stream << util::Format("namespace {0} {{\n", ns);

            if ((t->GetFlags() & asOBJ_VALUE) != 0)
                stream << "[as_value]\n";
            if ((t->GetFlags() & asOBJ_POD) != 0)
                stream << "[as_pod]\n";
            if ((t->GetFlags() & asOBJ_NOHANDLE) != 0)
                stream << "[as_nohandle]\n";
            if ((t->GetFlags() & asOBJ_SCOPED) != 0)
                stream << "[as_scoped]\n";
            if ((t->GetFlags() & asOBJ_GC) != 0)
                stream << "[as_gc]\n";
            if ((t->GetFlags() & asOBJ_TEMPLATE) != 0)
                stream << "[as_template]\n";
            if ((t->GetFlags() & asOBJ_ASHANDLE) != 0)
                stream << "[as_ashandle]\n";
            if ((t->GetFlags() & asOBJ_IMPLICIT_HANDLE) != 0)
                stream << "[as_implicit_handle]\n";
            bool isInterface = (t->GetFlags() & asOBJ_SCRIPT_OBJECT) != 0;
            for (int j = 0; isInterface && j < t->GetMethodCount(); ++j)
            {
                const auto method = t->GetMethodByIndex(j);
                isInterface = method && method->GetFuncType() == asFUNC_INTERFACE;
            }
            stream << util::Format("{0} {1}", isInterface ? "interface" : "class", t->GetName());
            if (t->GetSubTypeCount() > 0)
            {
                stream << "<";
                for (int sub = 0; sub < t->GetSubTypeCount(); ++sub)
                {
                    if (sub < t->GetSubTypeCount() - 1) stream << ", ";
                    const auto st = t->GetSubType(sub);
                    stream << st->GetName();
                }

                stream << ">";
            }

            stream << "{\n";
            for (int j = 0; j < t->GetBehaviourCount(); ++j)
            {
                asEBehaviours behaviours;
                const auto f = t->GetBehaviourByIndex(j, &behaviours);
                if (behaviours == asBEHAVE_CONSTRUCT || behaviours == asBEHAVE_DESTRUCT)
                {
                    stream << util::Format("\t{0};\n", f->GetDeclaration(false, true, true));
                }
            }
            for (asUINT j = 0; j < t->GetFactoryCount(); ++j)
            {
                const auto f = t->GetFactoryByIndex(j);
                if (!f) continue;
                const std::string declaration = f->GetDeclaration(false, true, true);
                const auto open = declaration.find('(');
                if (open != std::string::npos)
                    stream << util::Format("\t{0}{1};\n", t->GetName(), declaration.substr(open));
            }
            for (int j = 0; j < t->GetMethodCount(); ++j)
            {
                const auto m = t->GetMethodByIndex(j);
                stream << util::Format("\t{0};\n", m->GetDeclaration(false, true, true));
            }
            for (int j = 0; j < t->GetPropertyCount(); ++j)
            {
                stream << util::Format("\t{0};\n", t->GetPropertyDeclaration(j, true));
            }
            for (int j = 0; j < t->GetChildFuncdefCount(); ++j)
            {
                stream << util::Format("\tfuncdef {0};\n",
                                      t->GetChildFuncdef(j)->GetFuncdefSignature()->GetDeclaration(false));
            }
            stream << "}\n";
            if (not ns.empty()) stream << "}\n";
        }
    }

    template <class Stream>
    void printGlobalFuncdefList(const asIScriptEngine* engine, Stream& stream)
    {
        for (asUINT i = 0; i < engine->GetFuncdefCount(); ++i)
        {
            const auto type = engine->GetFuncdefByIndex(i);
            if (not type) continue;
            const std::string_view ns = type->GetNamespace();
            if (not ns.empty()) stream << "namespace " << ns << " { ";
            stream << util::Format("funcdef {0};", type->GetFuncdefSignature()->GetDeclaration(false));
            if (not ns.empty()) stream << " }";
            stream << "\n";
        }
    }

    template <class Stream>
    void printGlobalFunctionList(const asIScriptEngine* engine, Stream& stream)
    {
        for (int i = 0; i < engine->GetGlobalFunctionCount(); i++)
        {
            const auto f = engine->GetGlobalFunctionByIndex(i);
            if (not f) continue;
            const std::string_view ns = f->GetNamespace();
            if (not ns.empty()) stream << "namespace " << ns << " { ";
            stream << util::Format("{0};", f->GetDeclaration(false, false, true));
            if (not ns.empty()) stream << " }";
            stream << "\n";
        }
    }

    template <class Stream>
    void printGlobalPropertyList(const asIScriptEngine* engine, Stream& stream)
    {
        for (int i = 0; i < engine->GetGlobalPropertyCount(); i++)
        {
            const char* name;
            const char* ns0;
            int type;
            engine->GetGlobalPropertyByIndex(i, &name, &ns0, &type, nullptr, nullptr, nullptr, nullptr);

            const std::string t = engine->GetTypeDeclaration(type, true);
            if (t.empty()) continue;

            std::string_view ns = ns0;
            if (not ns.empty()) stream << "namespace " << ns << " { ";

            stream << util::Format("{0} {1};", t, name);
            if (not ns.empty()) stream << " }";
            stream << "\n";
        }
    }

    template <class Stream>
    void printGlobalTypedef(const asIScriptEngine* engine, Stream& stream)
    {
        for (int i = 0; i < engine->GetTypedefCount(); ++i)
        {
            const auto type = engine->GetTypedefByIndex(i);
            if (not type) continue;
            const std::string_view ns = type->GetNamespace();
            if (not ns.empty()) stream << util::Format("namespace {0} {{\n", ns);
            stream << util::Format(
                "typedef {0} {1};\n", engine->GetTypeDeclaration(type->GetUnderlyingTypeId()), type->GetName());
            if (not ns.empty()) stream << "}\n";
        }
    }
}

bool IsValidPredefinedTypeName(std::string_view name)
{
    return name != "class" && name != "interface" && name != "struct" &&
           name != "enum" && name != "funcdef" && name != "namespace";
}

void GenerateScriptPredefined(const asIScriptEngine *engine, const std::string &path) {
    assert(path.ends_with("as.predefined"));

    std::ofstream stream{path};

    printEnumList(engine, stream);

    printClassTypeList(engine, stream);

    printGlobalFuncdefList(engine, stream);

    printGlobalFunctionList(engine, stream);

    printGlobalPropertyList(engine, stream);

    printGlobalTypedef(engine, stream);
}
