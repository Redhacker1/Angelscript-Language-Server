#ifndef ANGELSCRIPT_LSP_SCRIPT_HELPER_CONFIG_H
#define ANGELSCRIPT_LSP_SCRIPT_HELPER_CONFIG_H

#include <istream>

#ifndef ANGELSCRIPT_H
#include <angelscript.h>
#endif

BEGIN_AS_NAMESPACE

int ConfigEngineFromStream(asIScriptEngine* engine, std::istream& stream, const char* configFile = "config",
                           asIStringFactory* stringFactory = nullptr);

END_AS_NAMESPACE

#endif