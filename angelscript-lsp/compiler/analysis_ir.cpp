#include "analysis_ir.h"

#include <algorithm>
#include <utility>

namespace angelscript_lsp::compiler
{
AnalysisIR::AnalysisIR(std::string moduleName)
	: moduleName_(std::move(moduleName))
{
}

const std::string& AnalysisIR::ModuleName() const
{
	return moduleName_;
}

const std::vector<SourceUnit>& AnalysisIR::Sources() const
{
	return sources_;
}

const std::vector<Operation>& AnalysisIR::Operations() const
{
	return operations_;
}

void AnalysisIR::AddSource(std::string path, std::string text)
{
	sources_.push_back({std::move(path), std::move(text)});
}

void AnalysisIR::AddImplicitConversion(std::string sourcePath, const std::size_t byteOffset,
	                                   std::string sourceType, std::string targetType)
{
	operations_.push_back({OperationKind::ImplicitConversion, std::move(sourcePath), byteOffset,
	                        std::move(sourceType), std::move(targetType)});
}

std::optional<std::string_view> AnalysisIR::EmitSource(const std::string_view path) const
{
	const auto source = std::find_if(sources_.begin(), sources_.end(),
		[&](const SourceUnit& candidate) { return candidate.path == path; });
	if (source == sources_.end())
		return std::nullopt;
	return source->text;
}

std::vector<Operation> AnalysisIR::QueryOperations(const std::string_view path,
	                                                const std::size_t start,
	                                                const std::size_t end) const
{
	std::vector<Operation> result;
	if (start >= end)
		return result;
	for (const auto& operation : operations_)
		if (operation.sourcePath == path && operation.byteOffset >= start && operation.byteOffset < end)
			result.push_back(operation);
	return result;
}
}