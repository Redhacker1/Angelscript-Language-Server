#pragma once

#include "analysis.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

class asIScriptModule;

namespace angelscript_lsp::compiler
{
    void CollectModuleReferences(asIScriptModule* module,
                                 std::vector<AnalysisStatementReferences>& references,
                                 const std::vector<std::pair<std::string, std::string_view>>& sourceTexts);
}