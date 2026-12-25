#ifndef ANGELSCRIPT_LSP_CONVERSION_CLASSIFIER_H
#define ANGELSCRIPT_LSP_CONVERSION_CLASSIFIER_H

#include "implicit_conversion_observer.h"

namespace angelscript_lsp::compiler {
    bool IsRelevantImplicitConversion(const asSImplicitConversionFacts& facts);
}

#endif