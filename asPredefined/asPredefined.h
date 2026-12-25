//
// Created by donov on 9/28/2025.
//

#ifndef COPPERCUBE_CUSTOM_ASPREDEFINED_H
#define COPPERCUBE_CUSTOM_ASPREDEFINED_H

#include <cassert>
#include "utils/Format.h"
#include <fstream>
#include <string>
#include <string_view>

#include "angelscript.h"

bool IsValidPredefinedTypeName(std::string_view name);

/// @brief Generate 'as.predefined' file, which contains all defined symbols in C++. It is used by the language server.
void GenerateScriptPredefined(const asIScriptEngine* engine, const std::string& path);


#endif //COPPERCUBE_CUSTOM_ASPREDEFINED_H
