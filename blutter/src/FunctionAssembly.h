#pragma once
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>

class AnalyzedFnData;
class FunctionCfg;
class FunctionContexts;
class FunctionInstructions;
class GdtCallInstr;
class ILInstr;
struct AsmText;
struct DispatchedMember;
struct SsaAnnotations;

class FunctionAssembly {
public:
	FunctionAssembly(AnalyzedFnData& analyzed, const FunctionInstructions& code, FunctionContexts& contexts,
		std::function<std::string(const AsmText&)> annotationOf, std::function<std::set<DispatchedMember>(const GdtCallInstr*)> dispatchedMembersOf)
		: analyzed(analyzed), code(code), contexts(contexts), annotationOf(std::move(annotationOf)), dispatchedMembersOf(std::move(dispatchedMembersOf)) {}

	std::string TextOf(ILInstr* il) const;
	std::string Listing(const FunctionCfg& cfg, const SsaAnnotations& ssa, const std::unordered_map<uint64_t, std::string>& expressionAt,
		const std::unordered_map<uint64_t, std::string>& anchorsByAddress) const;

private:
	AnalyzedFnData& analyzed;
	const FunctionInstructions& code;
	FunctionContexts& contexts;
	const std::function<std::string(const AsmText&)> annotationOf;
	const std::function<std::set<DispatchedMember>(const GdtCallInstr*)> dispatchedMembersOf;

	std::string methodNamesOf(ILInstr* il) const;
	std::string variableOf(ILInstr* il) const;
	std::string ilBodyOf(ILInstr* il) const;
};
