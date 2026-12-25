#include "scripthelper_config.h"

// ConfigEngineFromStream from the AngelScript v2.39.0 scripthelper add-on.

#include <cassert>
#include <cstdlib>
#include <sstream>
#include <string>

using namespace std;

BEGIN_AS_NAMESPACE

int ConfigEngineFromStream(asIScriptEngine* engine, istream& strm, const char* configFile,
                           asIStringFactory* stringFactory)
{
	int r;

	struct in
	{
		static asETokenClass GetToken(asIScriptEngine* engine, string& token, const string& text, asUINT& pos)
		{
			asUINT len = 0;
			asETokenClass t = engine->ParseToken(&text[pos], text.length() - pos, &len);
			while ((t == asTC_WHITESPACE || t == asTC_COMMENT) && pos < text.length())
			{
				pos += len;
				t = engine->ParseToken(&text[pos], text.length() - pos, &len);
			}

			token.assign(&text[pos], len);
			pos += len;
			return t;
		}

		static void ReplaceSlashQuote(string& str)
		{
			size_t pos = 0;
			for (;;)
			{
				pos = str.find("\\\"", pos);
				if (pos == string::npos)
					break;
				str.erase(pos, 1);
			}
		}

		static asUINT GetLineNumber(const string& text, asUINT pos)
		{
			asUINT count = 1;
			for (asUINT n = 0; n < pos; n++)
				if (text[n] == '\n')
					count++;
			return count;
		}
	};

	r = engine->SetEngineProperty(asEP_INIT_GLOBAL_VARS_AFTER_BUILD, false);
	assert(r >= 0);

	stringstream configStream;
	configStream << strm.rdbuf();
	const string config = configStream.str();

	asUINT pos = 0;
	while (pos < config.length())
	{
		string token;
		in::GetToken(engine, token, config, pos);
		if (token == "ep")
		{
			string tmp;
			in::GetToken(engine, tmp, config, pos);
			asEEngineProp ep = asEEngineProp(atol(tmp.c_str()));
			if (ep != asEP_COPY_SCRIPT_SECTIONS &&
				ep != asEP_MAX_STACK_SIZE &&
				ep != asEP_INIT_GLOBAL_VARS_AFTER_BUILD &&
				ep != asEP_EXPAND_DEF_ARRAY_TO_TMPL &&
				ep != asEP_AUTO_GARBAGE_COLLECT)
			{
				in::GetToken(engine, tmp, config, pos);
				stringstream s(tmp);
				asPWORD value;
				s >> value;
				engine->SetEngineProperty(ep, value);
			}
		}
		else if (token == "namespace")
		{
			string ns;
			in::GetToken(engine, ns, config, pos);
			ns = ns.substr(1, ns.length() - 2);
			r = engine->SetDefaultNamespace(ns.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to set namespace");
				return -1;
			}
		}
		else if (token == "access")
		{
			string maskStr;
			in::GetToken(engine, maskStr, config, pos);
			asDWORD mask = strtoul(maskStr.c_str(), 0, 16);
			engine->SetDefaultAccessMask(mask);
		}
		else if (token == "objtype")
		{
			string name, flags;
			in::GetToken(engine, name, config, pos);
			name = name.substr(1, name.length() - 2);
			in::GetToken(engine, flags, config, pos);
			r = engine->RegisterObjectType(name.c_str(), (atol(flags.c_str()) & asOBJ_VALUE) ? 1 : 0, atol(flags.c_str()));
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register object type");
				return -1;
			}
		}
		else if (token == "objbeh")
		{
			string name, behaviour, decl;
			in::GetToken(engine, name, config, pos);
			name = name.substr(1, name.length() - 2);
			in::GetToken(engine, behaviour, config, pos);
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			in::ReplaceSlashQuote(decl);
			size_t n = decl.find("$");
			if (n != string::npos)
				decl[n] = ' ';
			asEBehaviours behave = static_cast<asEBehaviours>(atol(behaviour.c_str()));
			if (behave == asBEHAVE_TEMPLATE_CALLBACK)
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_WARNING,
				                    "Cannot register template callback without the actual implementation");
			else
			{
				r = engine->RegisterObjectBehaviour(name.c_str(), behave, decl.c_str(), asFUNCTION(0), asCALL_GENERIC);
				if (r < 0)
				{
					engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register behaviour");
					return -1;
				}
			}
		}
		else if (token == "objmthd")
		{
			string name, decl;
			in::GetToken(engine, name, config, pos);
			name = name.substr(1, name.length() - 2);
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			in::ReplaceSlashQuote(decl);
			r = engine->RegisterObjectMethod(name.c_str(), decl.c_str(), asFUNCTION(0), asCALL_GENERIC);
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register object method");
				return -1;
			}
		}
		else if (token == "objprop")
		{
			string name, decl, compositeOffset = "0", isCompositeIndirect = "0";
			in::GetToken(engine, name, config, pos);
			name = name.substr(1, name.length() - 2);
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			in::GetToken(engine, compositeOffset, config, pos);
			in::GetToken(engine, isCompositeIndirect, config, pos);
			if (!(isCompositeIndirect == "0" || isCompositeIndirect == "1"))
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR,
				                    "Wrong value for composite indirect. Is it an old config version?");
				return -1;
			}
			asITypeInfo* type = engine->GetTypeInfoById(engine->GetTypeIdByDecl(name.c_str()));
			if (type == 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR,
				                    "Type doesn't exist for property registration");
				return -1;
			}
			r = engine->RegisterObjectProperty(name.c_str(), decl.c_str(), type->GetPropertyCount(),
			                                   compositeOffset != "0" ? type->GetPropertyCount() : 0,
			                                   isCompositeIndirect != "0");
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register object property");
				return -1;
			}
		}
		else if (token == "intf")
		{
			string name, size, flags;
			in::GetToken(engine, name, config, pos);
			r = engine->RegisterInterface(name.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register interface");
				return -1;
			}
		}
		else if (token == "intfmthd")
		{
			string name, decl;
			in::GetToken(engine, name, config, pos);
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			in::ReplaceSlashQuote(decl);
			r = engine->RegisterInterfaceMethod(name.c_str(), decl.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register interface method");
				return -1;
			}
		}
		else if (token == "func")
		{
			string decl;
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			in::ReplaceSlashQuote(decl);
			r = engine->RegisterGlobalFunction(decl.c_str(), asFUNCTION(0), asCALL_GENERIC);
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register global function");
				return -1;
			}
		}
		else if (token == "prop")
		{
			string decl;
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			r = engine->RegisterGlobalProperty(decl.c_str(), reinterpret_cast<void*>(asPWORD(engine->GetGlobalPropertyCount() + 1)));
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register global property");
				return -1;
			}
		}
		else if (token == "strfactory")
		{
			string type;
			in::GetToken(engine, type, config, pos);
			type = type.substr(1, type.length() - 2);
			if (stringFactory == 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_WARNING,
				                    "Cannot register string factory without the actual implementation");
				return -1;
			}
			r = engine->RegisterStringFactory(type.c_str(), stringFactory);
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register string factory");
				return -1;
			}
		}
		else if (token == "defarray")
		{
			string type;
			in::GetToken(engine, type, config, pos);
			type = type.substr(1, type.length() - 2);
			r = engine->RegisterDefaultArrayType(type.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR,
				                    "Failed to register the default array type");
				return -1;
			}
		}
		else if (token == "enum")
		{
			string typeName, typeOf;
			in::GetToken(engine, typeName, config, pos);
			in::GetToken(engine, typeOf, config, pos);
			r = engine->RegisterEnum(typeName.c_str(), typeOf.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register enum type");
				return -1;
			}
		}
		else if (token == "enumval")
		{
			string type, name, value;
			in::GetToken(engine, type, config, pos);
			in::GetToken(engine, name, config, pos);
			in::GetToken(engine, value, config, pos);
			r = engine->RegisterEnumValue(type.c_str(), name.c_str(), atoll(value.c_str()));
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register enum value");
				return -1;
			}
		}
		else if (token == "typedef")
		{
			string type, decl;
			in::GetToken(engine, type, config, pos);
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			r = engine->RegisterTypedef(type.c_str(), decl.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register typedef");
				return -1;
			}
		}
		else if (token == "funcdef")
		{
			string decl;
			in::GetToken(engine, decl, config, pos);
			decl = decl.substr(1, decl.length() - 2);
			r = engine->RegisterFuncdef(decl.c_str());
			if (r < 0)
			{
				engine->WriteMessage(configFile, in::GetLineNumber(config, pos), 0, asMSGTYPE_ERROR, "Failed to register funcdef");
				return -1;
			}
		}
	}

	return 0;
}

END_AS_NAMESPACE