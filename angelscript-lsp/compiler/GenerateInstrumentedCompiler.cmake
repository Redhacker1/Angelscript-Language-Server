if(NOT DEFINED INPUT OR NOT DEFINED OUTPUT)
	message(FATAL_ERROR "INPUT and OUTPUT are required to generate the LSP compiler adapter.")
endif()

file(READ "${INPUT}" source)
string(FIND "${source}" "asRecordImplicitConversion" existing_observer)
if(NOT existing_observer EQUAL -1)
	message(FATAL_ERROR "The AngelScript compiler source already contains an observer hook; refusing to instrument it twice.")
endif()

set(function_start_marker "asUINT asCCompiler::ImplicitConversion(asCExprContext *ctx, const asCDataType &to, asCScriptNode *node, EImplicitConv convType, bool generateCode, bool allowObjectConstruct)")
set(function_end_marker "asUINT asCCompiler::ImplicitConvObjectToPrimitive(")
string(FIND "${source}" "${function_start_marker}" function_start)
string(FIND "${source}" "${function_end_marker}" function_end)
if(function_start EQUAL -1 OR function_end EQUAL -1 OR function_end LESS_EQUAL function_start)
	message(FATAL_ERROR "AngelScript ImplicitConversion anchors changed; the LSP compiler adapter must be reviewed.")
endif()

math(EXPR function_length "${function_end} - ${function_start}")
string(SUBSTRING "${source}" ${function_start} ${function_length} conversion_function)
string(REGEX MATCHALL "return asCC_NO_CONV" no_conversion_returns "${conversion_function}")
list(LENGTH no_conversion_returns no_conversion_return_count)
if(NOT no_conversion_return_count EQUAL 5)
	message(FATAL_ERROR "Expected five ImplicitConversion failure returns, found ${no_conversion_return_count}; review the LSP adapter.")
endif()

set(assertion_anchor "\t\t      ctx->IsAnonymousInitList() );")
string(FIND "${conversion_function}" "${assertion_anchor}" assertion_end)
if(assertion_end EQUAL -1)
	message(FATAL_ERROR "The ImplicitConversion assertion anchor changed; the LSP compiler adapter must be reviewed.")
endif()
string(LENGTH "${assertion_anchor}" assertion_length)
math(EXPR insertion_point "${assertion_end} + ${assertion_length}")
string(SUBSTRING "${conversion_function}" 0 ${insertion_point} function_prefix)
string(SUBSTRING "${conversion_function}" ${insertion_point} -1 function_suffix)
	set(observer_code [=[

	asCDataType fromType = ctx->type.dataType;
	const bool fromIsConstant = ctx->type.isConstant;
	const bool fromIsVariable = ctx->type.isVariable;
	auto finishConversion = [&](asUINT cost) -> asUINT
	{
		if (!generateCode || convType != asIC_IMPLICIT_CONV || !node || !script || cost == asCC_NO_CONV ||
			fromType.IsEqualExceptRefAndConst(to))
			return cost;
		if (!asGImplicitConversionObserver || !asGImplicitConversionObserver->callback)
			return cost;

		asCObjectType *sourceObject = CastToObjectType(fromType.GetTypeInfo());
		asCObjectType *targetObject = CastToObjectType(to.GetTypeInfo());
		asSImplicitConversionFacts facts{
			script->name.AddressOf(), ctx->exprNode ? ctx->exprNode->tokenPos : node->tokenPos,
			sourceObject ? static_cast<asITypeInfo *>(sourceObject) : nullptr,
			targetObject ? static_cast<asITypeInfo *>(targetObject) : nullptr,
			fromIsConstant, fromIsVariable, fromType.IsObjectConst(),
			fromType.IsMathType(), fromType.IsIntegerType(), fromType.IsUnsignedType(),
			fromType.IsFloatType(), fromType.IsDoubleType(), fromType.GetSizeInMemoryBytes(),
			to.IsMathType(), to.IsIntegerType(), to.IsUnsignedType(), to.IsFloatType(), to.IsDoubleType(),
			to.GetSizeInMemoryBytes()
		};
		if (!asShouldRecordImplicitConversion(facts))
			return cost;
		asCString sourceType = fromType.Format(outFunc->nameSpace);
		asCDataType targetValueType = to;
		targetValueType.MakeReference(false);
		targetValueType.MakeReadOnly(false);
		asCString targetType = targetValueType.Format(outFunc->nameSpace);
		asRecordImplicitConversion(facts, sourceType.AddressOf(), targetType.AddressOf());
		return cost;
	};
]=])
set(conversion_function "${function_prefix}${observer_code}${function_suffix}")

string(REPLACE "return asCC_NO_CONV" "return finishConversion(asCC_NO_CONV)" conversion_function "${conversion_function}")
string(REPLACE "return ImplicitConvLambdaToFunc(ctx, to, node, convType, generateCode)" "return finishConversion(ImplicitConvLambdaToFunc(ctx, to, node, convType, generateCode))" conversion_function "${conversion_function}")
string(REPLACE "return asCC_VARIABLE_CONV" "return finishConversion(asCC_VARIABLE_CONV)" conversion_function "${conversion_function}")
string(REPLACE "return ImplicitConvObjectToPrimitive(ctx, to, node, convType, generateCode)" "return finishConversion(ImplicitConvObjectToPrimitive(ctx, to, node, convType, generateCode))" conversion_function "${conversion_function}")
string(REPLACE "return ImplicitConvPrimitiveToPrimitive(ctx, to, node, convType, generateCode)" "return finishConversion(ImplicitConvPrimitiveToPrimitive(ctx, to, node, convType, generateCode))" conversion_function "${conversion_function}")
string(REPLACE "return ImplicitConvPrimitiveToObject(ctx, to, node, convType, generateCode, allowObjectConstruct)" "return finishConversion(ImplicitConvPrimitiveToObject(ctx, to, node, convType, generateCode, allowObjectConstruct))" conversion_function "${conversion_function}")
string(REPLACE "return ImplicitConvObjectToObject(ctx, to, node, convType, generateCode, allowObjectConstruct)" "return finishConversion(ImplicitConvObjectToObject(ctx, to, node, convType, generateCode, allowObjectConstruct))" conversion_function "${conversion_function}")

foreach(unwrapped_return
 "return asCC_NO_CONV"
 "return ImplicitConvLambdaToFunc(ctx, to, node, convType, generateCode)"
 "return asCC_VARIABLE_CONV"
 "return ImplicitConvObjectToPrimitive(ctx, to, node, convType, generateCode)"
 "return ImplicitConvPrimitiveToPrimitive(ctx, to, node, convType, generateCode)"
 "return ImplicitConvPrimitiveToObject(ctx, to, node, convType, generateCode, allowObjectConstruct)"
 "return ImplicitConvObjectToObject(ctx, to, node, convType, generateCode, allowObjectConstruct)")
	string(FIND "${conversion_function}" "${unwrapped_return}" remaining_return)
	if(NOT remaining_return EQUAL -1)
		message(FATAL_ERROR "An ImplicitConversion return was not instrumented; review the LSP compiler adapter.")
	endif()
endforeach()

string(SUBSTRING "${source}" 0 ${function_start} source_prefix)
string(SUBSTRING "${source}" ${function_end} -1 source_suffix)
set(instrumented_source "${source_prefix}${conversion_function}${source_suffix}")
set(include_anchor "#include \"as_context.h\"  // as_powi()")
string(FIND "${instrumented_source}" "${include_anchor}" include_position)
if(include_position EQUAL -1)
	message(FATAL_ERROR "The AngelScript compiler include anchor changed; the LSP compiler adapter must be reviewed.")
endif()
string(REPLACE "${include_anchor}" "${include_anchor}\n#include \"implicit_conversion_observer.h\"" instrumented_source "${instrumented_source}")
string(FIND "${instrumented_source}" "asRecordImplicitConversion" adapter_marker)
if(adapter_marker EQUAL -1)
	message(FATAL_ERROR "The generated compiler is missing its observer hook.")
endif()

get_filename_component(output_directory "${OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${output_directory}")
file(WRITE "${OUTPUT}" "${instrumented_source}")