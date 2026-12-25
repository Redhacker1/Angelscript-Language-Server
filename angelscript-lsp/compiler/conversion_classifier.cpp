#include "conversion_classifier.h"

#include <string_view>

namespace angelscript_lsp::compiler {
    bool IsRelevantImplicitConversion(const asSImplicitConversionFacts& facts) {
        const auto* sourceObject = facts.sourceObjectType;
        const auto* targetObject = facts.targetObjectType;
        const bool hierarchyConversion = sourceObject && targetObject &&
            (sourceObject->DerivesFrom(targetObject) || sourceObject->Implements(targetObject));

        bool implicitCastOperator = false;
        if (sourceObject && targetObject) {
            for (asUINT index = 0; index < sourceObject->GetMethodCount(); ++index) {
                const auto* method = sourceObject->GetMethodByIndex(index, false);
                if (!method || !method->GetName() || std::string_view(method->GetName()) != "opImplCast" ||
                    method->GetParamCount() != 0)
                    continue;
                const auto returnTypeId = method->GetReturnTypeId();
                const auto* returnType = method->GetEngine()->GetTypeInfoById(returnTypeId);
                if (returnType == targetObject && (!facts.sourceObjectIsConst || method->IsReadOnly())) {
                    implicitCastOperator = true;
                    break;
                }
            }
        }

        bool lossyNumericConversion = false;
        if (facts.sourceIsMathType && facts.targetIsMathType) {
            const bool sourceInteger = facts.sourceIsIntegerType || facts.sourceIsUnsignedType;
            const bool targetInteger = facts.targetIsIntegerType || facts.targetIsUnsignedType;
            const bool sourceFloating = facts.sourceIsFloatType || facts.sourceIsDoubleType;
            const bool targetFloating = facts.targetIsFloatType || facts.targetIsDoubleType;
            if (sourceInteger && targetInteger) {
                lossyNumericConversion = facts.sourceIsIntegerType != facts.targetIsIntegerType ||
                    facts.targetSizeInBytes < facts.sourceSizeInBytes;
            } else if (sourceInteger && targetFloating) {
                const int sourcePrecision = facts.sourceSizeInBytes * 8 - (facts.sourceIsIntegerType ? 1 : 0);
                const int targetPrecision = facts.targetIsFloatType ? 24 : 53;
                lossyNumericConversion = sourcePrecision > targetPrecision;
            } else if (sourceFloating && targetInteger) {
                lossyNumericConversion = true;
            } else if (sourceFloating && targetFloating) {
                lossyNumericConversion = facts.targetSizeInBytes < facts.sourceSizeInBytes;
            }
        }

        const bool nonLiteralSource = !facts.sourceIsConstant || facts.sourceIsVariable;
        return hierarchyConversion || implicitCastOperator || (lossyNumericConversion && nonLiteralSource);
    }
}