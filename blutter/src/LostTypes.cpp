#include "pch.h"
#include "LostTypes.h"
#include "DartApp.h"
#include "DartCode.h"
#include "DartTypes.h"
#include "FunctionInstructions.h"
#include "InheritedSignature.h"
#include "IntCalculation.h"
#include "TypeArguments.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

// What produced a value a function returns, as far as it shows the value's type.
struct ReturnedValue {
	enum Kind { Constant, CallResult, Int, UnboxedDouble, Bool, Unknown } kind;
	VarValue* constant = nullptr;
	DartFnBase* callee = nullptr;

	bool IsNull() const { return constant != nullptr && constant->RawTypeId() == dart::kNullCid; }
};

void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
	std::vector<ReturnedValue>& out);

// Returns whether a branch on the only way to the next block rules out null, as in `value ?? false`.
bool isKnownNotNullBetween(const FunctionInstructions& code, const SsaValue* value, int block, int nextBlock) {
	for (;;) {
		const auto branch = code.EqualityBranchAtEndOf(block);
		if (branch && branch->compare->rhs.IsNull() && code.BlockOf(branch->targetWhereEqual) != nextBlock
			&& code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg) == value)
			return true;
		const auto preds = code.Cfg().ReachablePreds(block);
		if (preds.size() != 1)
			return false;
		nextBlock = block;
		block = preds.front();
	}
}

void collectReturnedValues(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*>& seen, std::vector<ReturnedValue>& out);

// Changes only a copy of `seen`, as another path may still return a null that is left out here.
void collectReturnedValuesExceptNull(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*> seen, std::vector<ReturnedValue>& out) {
	std::vector<ReturnedValue> returned;
	collectReturnedValues(code, value, seen, returned);
	std::ranges::remove_copy_if(returned, std::back_inserter(out), &ReturnedValue::IsNull);
}

void collectReturnedValues(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*>& seen, std::vector<ReturnedValue>& out) {
	value = finalReplacement(value);
	if (!seen.insert(value).second)
		return;
	if (value->kind == SsaValue::Phi) {
		const auto preds = code.Cfg().ReachablePreds(value->block);
		for (size_t i = 0; i < value->operands.size(); ++i) {
			SsaValue* operand = finalReplacement(value->operands[i]);
			const bool isFromThrowingCall = i >= preds.size();
			if (!isFromThrowingCall && isKnownNotNullBetween(code, operand, preds[i], value->block))
				collectReturnedValuesExceptNull(code, operand, seen, out);
			else
				collectReturnedValues(code, operand, seen, out);
		}
		return;
	}
	ILInstr* il = code.DefinitionOf(value);
	if (il == nullptr) {
		out.push_back({ ReturnedValue::Unknown });
		return;
	}
	if (il->Kind() != ILInstr::Call && A64::Register{ (A64::Register::Value)value->var.reg }.IsDecimal()) {
		out.push_back({ ReturnedValue::UnboxedDouble });
		return;
	}
	switch (il->Kind()) {
	case ILInstr::LoadValue:
		out.push_back({ ReturnedValue::Constant, static_cast<LoadValueInstr*>(il)->GetValue().Value() });
		return;
	case ILInstr::Call:
		out.push_back({ ReturnedValue::CallResult, nullptr, static_cast<CallInstr*>(il)->GetFunction() });
		return;
	case ILInstr::BoxInt64:
	case ILInstr::ToInt:
		out.push_back({ ReturnedValue::Int });
		return;
	case ILInstr::InstanceOf:
		out.push_back({ ReturnedValue::Bool });
		return;
	case ILInstr::Select: {
		auto* select = static_cast<SelectInstr*>(il);
		if (select->form != SelectInstr::Form::Csel) {
			out.push_back({ ReturnedValue::Unknown });
			return;
		}
		for (const auto& operand : { select->trueVal, select->falseVal })
			collectSelectedValues(code, select, operand, seen, out);
		return;
	}
	case ILInstr::BinaryOp:
		out.push_back({ MayMakeSmi(il) || CalculatedInt(code, il) != nullptr ? ReturnedValue::Int : ReturnedValue::Unknown });
		return;
	default:
		out.push_back({ ReturnedValue::Unknown });
	}
}

// A select often chooses between constants loaded into scratch registers right before it,
// such as `r16 = true; r17 = false; r1 = (eq) ? r16 : r17`, which SSA doesn't track.
void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
	std::vector<ReturnedValue>& out) {
	if (operand.kind != CompareInstr::Operand::Reg) {
		out.push_back({ ReturnedValue::Unknown });
		return;
	}
	if (SsaValue* value = code.ValueReadAt(select->Start(), operand.reg)) {
		collectReturnedValues(code, value, seen, out);
		return;
	}
	const auto& il_insns = code.All();
	auto it = std::find_if(il_insns.begin(), il_insns.end(), [&](const auto& il) { return il == select; });
	while (it != il_insns.begin() && (*std::prev(it))->Kind() == ILInstr::LoadValue) {
		--it;
		const auto load = (*it)->GetRegisterLoad();
		if (load.reg == operand.reg) {
			out.push_back({ ReturnedValue::Constant, load.value });
			return;
		}
	}
	out.push_back({ ReturnedValue::Unknown });
}

// Returns what can produce value, following phis, and selects between two registers, to every value that flows into it.
std::vector<ReturnedValue> returnedValues(const FunctionInstructions& code, SsaValue* value) {
	std::set<SsaValue*> seen;
	std::vector<ReturnedValue> out;
	collectReturnedValues(code, value, seen, out);
	return out;
}

// Returns the Dart type of what produced a returned value, such as `String` for a string literal,
// or nothing when that doesn't show a type.
std::optional<DartCode> returnedValueType(const ReturnedValue& returned, DartTypeDb& typeDb)
{
	switch (returned.kind) {
	case ReturnedValue::Constant:
		if (returned.constant == nullptr)
			return std::nullopt;
		switch (returned.constant->RawTypeId()) {
		case dart::kNullCid: return DartCode{ "Null" };
		case dart::kBoolCid: return DartCode{ "bool" };
		case dart::kIntegerCid: return DartCode{ "int" };
		case dart::kDoubleCid: return DartCode{ "double" };
		case dart::kStringCid: return DartCode{ "String" };
		}
		return std::nullopt;
	case ReturnedValue::Int:
		return DartCode{ "int" };
	case ReturnedValue::UnboxedDouble:
		return DartCode{ "double" };
	case ReturnedValue::Bool:
		return DartCode{ "bool" };
	case ReturnedValue::CallResult: {
		if (returned.callee == nullptr || returned.callee->IsStub())
			return std::nullopt;
		const auto& sig = signatureOf(*returned.callee->AsFunction());
		// A type parameter in the callee's return type stands for a type argument of the object it is called on or of the call,
		// which the caller's code can't name.
		const auto type = dartTypeOrDynamic(sig.result_type(), typeDb, DartTypeScope{});
		return type.text == "dynamic" || hasPrivateName(type) ? std::nullopt : std::optional<DartCode>(type);
	}
	case ReturnedValue::Unknown:
		break;
	}
	return std::nullopt;
}

}  // namespace

bool canOverrideWithAnyReturnType(const DartCode& inheritedType)
{
	return inheritedType.text == "void" || inheritedType.text == "dynamic";
}

std::optional<ReturnedTypes> returnedTypes(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs, DartTypeDb& typeDb)
{
	std::set<uint64_t> callAddrs;
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::InitAsync) {
			const auto& type = static_cast<InitAsyncInstr*>(il)->ReturnType();
			const auto text = type.ToDartSyntax(DartTypeScope{});
			return text ? std::optional(ReturnedTypes{ .classesOfType = { { *text, type.NamedClasses() } } }) : std::nullopt;
		}
		if (IsInitAsyncCall(il))
			return std::nullopt;
		if (il->Kind() == ILInstr::Call)
			callAddrs.insert(il->Start());
	}
	// A call made by a jump returns the callee's result straight to this function's caller.
	for (const auto& instr : machineInstrs)
		if (instr.id == ARM64_INS_B && callAddrs.contains(instr.addr))
			return std::nullopt;

	ReturnedTypes types;
	for (const auto& il : code.All()) {
		if (il->Kind() != ILInstr::Return)
			continue;
		const auto returnValue = code.Reaching().returnOf.find(il->Start());
		if (returnValue == code.Reaching().returnOf.end())
			return std::nullopt;
		for (const auto& returned : returnedValues(code, returnValue->second)) {
			if (returned.callee != nullptr && !returned.callee->IsStub() && signatureOf(*returned.callee->AsFunction()).IsNull()) {
				types.callees.insert(returned.callee->AsFunction());
				continue;
			}
			auto type = returnedValueType(returned, typeDb);
			if (!type)
				return std::nullopt;
			if (type->text == "Null")
				types.includesNull = true;
			else
				types.classesOfType[type->text].merge(type->namedClasses);
		}
	}
	return types;
}

static std::optional<DartCode> sharedType(ReturnedTypes types, const ReturnTypeOfFunction& returnTypesOfCallees)
{
	for (const auto* callee : types.callees) {
		const auto type = returnTypesOfCallees.find(callee);
		if (type == returnTypesOfCallees.end())
			return std::nullopt;
		types.classesOfType[type->second.text].insert(type->second.namedClasses.begin(), type->second.namedClasses.end());
	}
	if (types.classesOfType.size() != 1)
		return std::nullopt;
	const auto& [type, classes] = *types.classesOfType.begin();
	return DartCode{ types.includesNull && !type.ends_with('?') && type != "void" ? type + "?" : type, classes };
}

static std::set<const DartFunction*> calleesWithoutSignature(const std::unordered_map<const DartFunction*, ReturnedTypes>& returnedByFunction)
{
	std::set<const DartFunction*> callees;
	for (const auto& returned : returnedByFunction | std::views::values)
		callees.insert(returned.callees.begin(), returned.callees.end());
	const auto hasSignature = [](const DartFunction* fn) { return !signatureOf(*fn).IsNull(); };
	std::erase_if(callees, [&](const DartFunction* callee) { return std::ranges::any_of(callee->CallableFunctionsWithItsCode(), hasSignature); });
	return callees;
}

// A call of merged code can be meant for any of the functions that share it.
static std::optional<DartCode> inheritedReturnType(const DartFunction& callee, const DartApp& app, bool isObfuscated)
{
	std::optional<DartCode> type;
	for (const auto* fn : callee.CallableFunctionsWithItsCode()) {
		const auto inherited = overriddenSignature(*fn, app, isObfuscated);
		const bool mayNameTypeParameterOfClass = fn->Class().NumTypeParameters() != 0;
		if (!inherited || !inherited->returnType || mayNameTypeParameterOfClass || canOverrideWithAnyReturnType(*inherited->returnType))
			return std::nullopt;
		if (type && type->text != inherited->returnType->text)
			return std::nullopt;
		type = inherited->returnType;
	}
	return type;
}

ReturnTypeOfFunction returnTypesOfCallees(const std::unordered_map<const DartFunction*, ReturnedTypes>& returnedByFunction, const DartApp& app, bool isObfuscated)
{
	ReturnTypeOfFunction returnTypes;
	const auto addType = [&](const DartFunction* callee, const std::optional<DartCode>& type) {
		if (type && type->text != "Object?" && !hasPrivateName(*type))
			returnTypes.emplace(callee, *type);
	};
	const auto callees = calleesWithoutSignature(returnedByFunction);
	for (const auto* callee : callees)
		addType(callee, inheritedReturnType(*callee, app, isObfuscated));
	size_t knownBefore;
	do {
		knownBefore = returnTypes.size();
		for (const auto* callee : callees)
			if (const auto returned = returnedByFunction.find(callee); returned != returnedByFunction.end())
				addType(callee, sharedType(returned->second, returnTypes));
	} while (returnTypes.size() > knownBefore);
	return returnTypes;
}

// Returns the type of the values a function returns, nullable when one of them is null,
// or for an async function or a generator, the type that its call of InitAsync, InitAsyncStar or InitSyncStar sets up.
std::optional<DartCode> inferredReturnType(const FunctionInstructions& code, FunctionContexts& contexts, const std::vector<MachineInstr>& machineInstrs, const ReturnTypeOfFunction& returnTypesOfCallees, DartTypeDb& typeDb)
{
	if (const auto call = std::ranges::find_if(code.All(), IsInitAsyncCall); call != code.All().end()) {
		const auto returned = ReturnTypeSetUpByInitAsyncCall(code, contexts, static_cast<CallInstr*>(*call));
		return returned ? std::optional(returned->type) : std::nullopt;
	}
	const auto returned = returnedTypes(code, machineInstrs, typeDb);
	return returned ? sharedType(*returned, returnTypesOfCallees) : std::nullopt;
}
