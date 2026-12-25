#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace angelscript_lsp::compiler
{
enum class OperationKind
{
	ImplicitConversion
};

struct SourceUnit
{
	std::string path;
	std::string text;
};

struct Operation
{
	OperationKind kind = OperationKind::ImplicitConversion;
	std::string sourcePath;
	std::size_t byteOffset = 0;
	std::string sourceType;
	std::string targetType;
};

class AnalysisIR final
{
public:
	explicit AnalysisIR(std::string moduleName = {});

	const std::string& ModuleName() const;
	const std::vector<SourceUnit>& Sources() const;
	const std::vector<Operation>& Operations() const;

	void AddSource(std::string path, std::string text);
	void AddImplicitConversion(std::string sourcePath, std::size_t byteOffset,
		                       std::string sourceType, std::string targetType);

	std::optional<std::string_view> EmitSource(std::string_view path) const;
	std::vector<Operation> QueryOperations(std::string_view path, std::size_t start,
	                                      std::size_t end) const;

private:
	std::string moduleName_;
	std::vector<SourceUnit> sources_;
	std::vector<Operation> operations_;
};
}