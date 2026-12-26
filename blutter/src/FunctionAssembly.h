#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

class FunctionCfg;
class FunctionContexts;
class FunctionInstructions;
class ILInstr;
struct AsmText;
struct DecompilationContext;
struct SsaAnnotations;

class FunctionAssembly {
public:
	FunctionAssembly(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts,
		std::function<std::string(const AsmText&)> annotationOf)
		: code(code), decompilationContext(decompilationContext), contexts(contexts), annotationOf(std::move(annotationOf)) {}

	std::string TextOf(ILInstr* il) const;
	std::string Listing(const FunctionCfg& cfg, const SsaAnnotations& ssa, const std::unordered_map<uint64_t, std::string>& expressionAt,
		const std::unordered_map<uint64_t, std::string>& anchorsByAddress) const;

private:
	const FunctionInstructions& code;
	const DecompilationContext& decompilationContext;
	FunctionContexts& contexts;
	const std::function<std::string(const AsmText&)> annotationOf;

	std::string methodNamesOf(ILInstr* il) const;
	std::string variableOf(ILInstr* il) const;
	std::string ilBodyOf(ILInstr* il) const;
};
