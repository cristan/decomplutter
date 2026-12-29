#pragma once
#include "CodeAnalyzer.h"
#include "DartDispatchTable.h"
#include <functional>
#include <map>
#include <optional>
#include <set>

class DartApp;
class DartFunction;
class FunctionInstructions;
class GdtCallInstr;
struct DecompilationContext;
struct SsaValue;

class UnboxedIntArguments {
public:
	UnboxedIntArguments(const DartApp& app, DecompilationContext& context) : app(app), context(context) {}

	void AddFunction(const FunctionInstructions& code);
	void AddParametersOfCalleesPassedEvenNumbers(CodeAnalyzer& analyzer);
	void AddEvidenceWherePassedOn();

private:
	IntEvidence* evidenceOfDispatchedArgument(int64_t offset, const std::optional<DispatchedMember>& calledMember, int reg);
	IntEvidence* evidenceOfPassedArgument(const FunctionInstructions& code, ILInstr* call, int reg);

	const DartApp& app;
	DecompilationContext& context;
	std::map<IntEvidence*, std::set<IntEvidence*>> evidenceWherePassedOn;
	std::set<DartFunction*> calleesPassedEvenNumbers;
};

IntEvidence EvidenceOfArgument(ILInstr* call, int reg, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context);
IntEvidence EvidenceOfInt(const FunctionInstructions& code, SsaValue* value, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context);
void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context);
void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context);
