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

// What produced a value, as far as it shows the value's type.
struct ValueOrigin {
	enum Kind { Constant, CallResult, AwaitedCallResult, Parameter, Int, UnboxedDouble, Bool, Unknown } kind;
	VarValue* constant = nullptr;
	DartFnBase* callee = nullptr;
	int argNumber = 0;
	bool isNotNull = false;

	bool IsNull() const { return constant != nullptr && constant->RawTypeId() == dart::kNullCid; }
};

void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
	std::vector<ValueOrigin>& out);

// Returns whether the end of the first block only continues to the second when the value isn't null.
bool isNullRuledOutBetween(const FunctionInstructions& code, const SsaValue* value, int block, int nextBlock) {
	const auto branch = code.EqualityBranchAtEndOf(block);
	return branch && branch->compare->rhs.IsNull() && code.BlockOf(branch->targetWhereEqual) != nextBlock
		&& code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg) == value;
}

bool isNullRuledOutIn(const FunctionInstructions& code, const SsaValue* value, int block) {
	const auto& idom = code.Cfg().Idom();
	for (; block != idom[block]; block = idom[block]) {
		const auto preds = code.Cfg().ReachablePreds(block);
		if (preds.size() == 1 && isNullRuledOutBetween(code, value, preds.front(), block))
			return true;
	}
	return false;
}

bool isNullRuledOutOnEdge(const FunctionInstructions& code, const SsaValue* value, int block, int nextBlock) {
	return isNullRuledOutBetween(code, value, block, nextBlock) || isNullRuledOutIn(code, value, block);
}

void collectOrigins(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*>& seen, std::vector<ValueOrigin>& out);

// Changes only a copy of `seen`, as another path may still give a null that is left out here.
void collectOriginsExceptNull(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*> seen, std::vector<ValueOrigin>& out) {
	std::vector<ValueOrigin> origins;
	collectOrigins(code, value, seen, origins);
	for (auto& origin : origins)
		if (!origin.IsNull()) {
			origin.isNotNull = true;
			out.push_back(origin);
		}
}

ValueOrigin originOfParameter(const FunctionInstructions& code, const SsaValue* parameter) {
	const auto& params = code.Params();
	const bool isNamed = params.isNamedParam && parameter->paramIndex >= params.numFixedParam;
	const auto number = isNamed ? std::nullopt : params.ArgNumber(parameter->paramIndex);
	return number ? ValueOrigin{ .kind = ValueOrigin::Parameter, .argNumber = *number } : ValueOrigin{ ValueOrigin::Unknown };
}

ValueOrigin originOfCallResult(const FunctionInstructions& code, CallInstr* call) {
	if (!IsAwait(call))
		return { ValueOrigin::CallResult, nullptr, call->GetFunction() };
	SsaValue* awaited = code.ValueReadAt(call->Start(), A64::Register::R0);
	auto* callee = awaited != nullptr ? calledFunction(code.DefinitionOf(finalReplacement(awaited))) : nullptr;
	return callee != nullptr ? ValueOrigin{ ValueOrigin::AwaitedCallResult, nullptr, callee } : ValueOrigin{ ValueOrigin::Unknown };
}

void collectOrigins(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*>& seen, std::vector<ValueOrigin>& out) {
	value = finalReplacement(value);
	if (!seen.insert(value).second)
		return;
	// After a check such as `value is String`, the value can have a narrower type than its origin.
	if (code.ReadsClassOf(value)) {
		out.push_back({ ValueOrigin::Unknown });
		return;
	}
	if (value->kind == SsaValue::Phi) {
		const auto preds = code.Cfg().ReachablePreds(value->block);
		for (size_t i = 0; i < value->operands.size(); ++i) {
			SsaValue* operand = finalReplacement(value->operands[i]);
			const bool isFromThrowingCall = i >= preds.size();
			if (!isFromThrowingCall && isNullRuledOutOnEdge(code, operand, preds[i], value->block))
				collectOriginsExceptNull(code, operand, seen, out);
			else
				collectOrigins(code, operand, seen, out);
		}
		return;
	}
	if (value->kind == SsaValue::Param) {
		out.push_back(originOfParameter(code, value));
		return;
	}
	ILInstr* il = code.DefinitionOf(value);
	if (il == nullptr) {
		out.push_back({ ValueOrigin::Unknown });
		return;
	}
	if (il->Kind() != ILInstr::Call && A64::Register{ (A64::Register::Value)value->var.reg }.IsDecimal()) {
		out.push_back({ ValueOrigin::UnboxedDouble });
		return;
	}
	switch (il->Kind()) {
	case ILInstr::LoadValue:
		out.push_back({ ValueOrigin::Constant, static_cast<LoadValueInstr*>(il)->GetValue().Value() });
		return;
	case ILInstr::Call:
		out.push_back(originOfCallResult(code, static_cast<CallInstr*>(il)));
		return;
	case ILInstr::BoxInt64:
	case ILInstr::ToInt:
		out.push_back({ ValueOrigin::Int });
		return;
	case ILInstr::InstanceOf:
		out.push_back({ ValueOrigin::Bool });
		return;
	case ILInstr::Select: {
		auto* select = static_cast<SelectInstr*>(il);
		if (select->form != SelectInstr::Form::Csel) {
			out.push_back({ ValueOrigin::Unknown });
			return;
		}
		for (const auto& operand : { select->trueVal, select->falseVal })
			collectSelectedValues(code, select, operand, seen, out);
		return;
	}
	case ILInstr::BinaryOp:
		out.push_back({ MayMakeSmi(il) || CalculatedInt(code, il) != nullptr ? ValueOrigin::Int : ValueOrigin::Unknown });
		return;
	default:
		out.push_back({ ValueOrigin::Unknown });
	}
}

// A select often chooses between constants loaded into scratch registers right before it,
// such as `r16 = true; r17 = false; r1 = (eq) ? r16 : r17`, which SSA doesn't track.
void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
	std::vector<ValueOrigin>& out) {
	if (operand.kind != CompareInstr::Operand::Reg) {
		out.push_back({ ValueOrigin::Unknown });
		return;
	}
	if (SsaValue* value = code.ValueReadAt(select->Start(), operand.reg)) {
		collectOrigins(code, value, seen, out);
		return;
	}
	const auto& il_insns = code.All();
	auto it = std::find_if(il_insns.begin(), il_insns.end(), [&](const auto& il) { return il == select; });
	while (it != il_insns.begin() && (*std::prev(it))->Kind() == ILInstr::LoadValue) {
		--it;
		const auto load = (*it)->GetRegisterLoad();
		if (load.reg == operand.reg) {
			out.push_back({ ValueOrigin::Constant, load.value });
			return;
		}
	}
	out.push_back({ ValueOrigin::Unknown });
}

// Returns the origins of every value that can flow into `value` through phis and selects between two registers.
// Leaves out null when `reader` only runs if the value isn't null.
std::vector<ValueOrigin> originsOf(const FunctionInstructions& code, SsaValue* value, const ILInstr* reader) {
	std::set<SsaValue*> seen;
	std::vector<ValueOrigin> origins;
	if (isNullRuledOutIn(code, finalReplacement(value), code.BlockOf(reader->Start())))
		collectOriginsExceptNull(code, value, seen, origins);
	else
		collectOrigins(code, value, seen, origins);
	return origins;
}

// Returns the Dart type of a constant, such as `String` for a string literal, or nothing when that doesn't show a type.
std::optional<DartCode> typeOfConstant(const VarValue* constant)
{
	if (constant == nullptr)
		return std::nullopt;
	switch (constant->RawTypeId()) {
	case dart::kBoolCid: return DartCode{ "bool" };
	case dart::kIntegerCid: return DartCode{ "int" };
	case dart::kDoubleCid: return DartCode{ "double" };
	case dart::kStringCid: return DartCode{ "String" };
	}
	return std::nullopt;
}

std::optional<DartCode> typeForOtherFunctions(const dart::AbstractType& type, DartTypeDb& typeDb)
{
	// The scope is empty, as other functions can't name the type parameters of the function or class that declares the type.
	const auto dartType = dartTypeOrDynamic(type.ptr(), typeDb, DartTypeScope{});
	return dartType.text == "dynamic" || hasPrivateName(dartType) ? std::nullopt : std::optional(dartType);
}

std::optional<DartCode> declaredType(const ResultOrParameter& value, DartTypeDb& typeDb)
{
	const auto& signature = signatureOf(*value.dartFn);
	if (!value.argNumber)
		return typeForOtherFunctions(dart::AbstractType::Handle(signature.result_type()), typeDb);
	const int index = *value.argNumber + signature.num_implicit_parameters();
	return index < signature.num_fixed_parameters() ? typeForOtherFunctions(dart::AbstractType::Handle(signature.ParameterTypeAt(index)), typeDb) : std::nullopt;
}

std::optional<DartCode> awaitedType(const DartCode& type)
{
	constexpr std::string_view future = "Future<";
	if (!type.text.starts_with(future) || !type.text.ends_with('>'))
		return std::nullopt;
	DartCode awaited{ type.text.substr(future.size(), type.text.size() - future.size() - 1), type.namedClasses };
	if (awaited.text.find("Future") == std::string::npos)
		std::erase_if(awaited.namedClasses, [](const DartClass* cls) { return cls->Name() == "Future"; });
	return awaited;
}

std::optional<DartCode> typeAfterAwaitAndNullCheck(const std::optional<DartCode>& type, bool isAwaited, bool isNotNull)
{
	auto used = type && isAwaited ? awaitedType(*type) : type;
	if (used && isNotNull && used->text.ends_with('?'))
		used->text.pop_back();
	return used;
}

}  // namespace

bool canOverrideWithAnyReturnType(const DartCode& inheritedType)
{
	return inheritedType.text == "void" || inheritedType.text == "dynamic";
}

void PossibleTypes::addType(const std::optional<DartCode>& type)
{
	if (type)
		classesOfType[type->text].insert(type->namedClasses.begin(), type->namedClasses.end());
	else
		includesUnknown = true;
}

void PossibleTypes::AddValue(const FunctionInstructions& code, SsaValue* value, const ILInstr* reader, DartTypeDb& typeDb)
{
	for (const auto& origin : originsOf(code, value, reader)) {
		const auto addFrom = [&](const ResultOrParameter& source) {
			const bool isAwaited = origin.kind == ValueOrigin::AwaitedCallResult;
			if (signatureOf(*source.dartFn).IsNull())
				withLostType.insert({ source, isAwaited, origin.isNotNull });
			else
				addType(typeAfterAwaitAndNullCheck(declaredType(source, typeDb), isAwaited, origin.isNotNull));
		};
		switch (origin.kind) {
		case ValueOrigin::Constant:
			if (origin.IsNull())
				includesNull = true;
			else
				addType(typeOfConstant(origin.constant));
			break;
		case ValueOrigin::CallResult:
		case ValueOrigin::AwaitedCallResult:
			if (origin.callee == nullptr || origin.callee->IsStub())
				includesUnknown = true;
			else
				addFrom({ origin.callee->AsFunction(), std::nullopt });
			break;
		case ValueOrigin::Parameter: addFrom({ &code.Function(), origin.argNumber }); break;
		case ValueOrigin::Int: addType(DartCode{ "int" }); break;
		case ValueOrigin::UnboxedDouble: addType(DartCode{ "double" }); break;
		case ValueOrigin::Bool: addType(DartCode{ "bool" }); break;
		case ValueOrigin::Unknown: includesUnknown = true; break;
		}
	}
}

std::optional<DartCode> PossibleTypes::SharedType(const TypeOfResultOrParameter& inferredTypes) const
{
	auto all = *this;
	for (const auto& [source, isAwaited, isNotNull] : withLostType) {
		const auto found = inferredTypes.find(source);
		all.addType(typeAfterAwaitAndNullCheck(found != inferredTypes.end() ? std::optional(found->second) : std::nullopt, isAwaited, isNotNull));
	}
	if (all.includesUnknown || all.classesOfType.size() != 1)
		return std::nullopt;
	const auto& [type, classes] = *all.classesOfType.begin();
	return DartCode{ includesNull && !type.ends_with('?') && type != "void" ? type + "?" : type, classes };
}

static PossibleTypes returnedTypes(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs, DartTypeDb& typeDb)
{
	std::set<uint64_t> callAddrs;
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::InitAsync) {
			const auto& type = static_cast<InitAsyncInstr*>(il)->ReturnType();
			const auto text = type.ToDartSyntax(DartTypeScope{});
			return text ? PossibleTypes{ .classesOfType = { { *text, type.NamedClasses() } } } : PossibleTypes{ .includesUnknown = true };
		}
		if (IsInitAsyncCall(il))
			return { .includesUnknown = true };
		if (il->Kind() == ILInstr::Call)
			callAddrs.insert(il->Start());
	}
	// A call made by a jump returns the callee's result straight to this function's caller.
	for (const auto& instr : machineInstrs)
		if (instr.id == ARM64_INS_B && callAddrs.contains(instr.addr))
			return { .includesUnknown = true };

	PossibleTypes types;
	for (const auto& il : code.All()) {
		if (il->Kind() != ILInstr::Return)
			continue;
		const auto returnValue = code.Reaching().returnOf.find(il->Start());
		if (returnValue == code.Reaching().returnOf.end())
			return { .includesUnknown = true };
		types.AddValue(code, returnValue->second, il, typeDb);
	}
	return types;
}

// A call of merged code can be meant for any of the functions that share it.
static bool hasLostSignature(const DartFunction& dartFn)
{
	return signatureOf(dartFn).IsNull() && std::ranges::all_of(dartFn.CallableFunctionsWithItsCode(), [](const DartFunction* fn) { return signatureOf(*fn).IsNull(); });
}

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

void LostTypes::AddFunction(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs)
{
	possibleTypes[{ &code.Function(), std::nullopt }] = returnedTypes(code, machineInstrs, *app.TypeDb());
	for (auto* il : code.All())
		if (auto* callee = calledFunction(il)) {
			++callCount[callee];
			if (hasLostSignature(*callee))
				addArguments(code, il, *callee);
		}
}

void LostTypes::addArguments(const FunctionInstructions& code, const ILInstr* call, DartFunction& callee)
{
	const auto* analyzed = callee.GetAnalyzedData();
	if (analyzed == nullptr)
		return;
	const auto& params = analyzed->params;
	for (int index = 0; index < params.NumParam(); ++index) {
		const auto number = params.ArgNumber(index);
		if (!number)
			continue;
		auto& types = possibleTypes[{ &callee, number }];
		SsaValue* argument = params[index].paramReg.IsSet() ? code.ArgumentIn(call, params[index].paramReg) : nullptr;
		if (argument != nullptr)
			types.AddValue(code, argument, call, *app.TypeDb());
		else
			types.includesUnknown = true;
	}
}

bool LostTypes::hasUnknownCallers(const DartFunction& dartFn) const
{
	const auto count = callCount.find(&dartFn);
	return dartFn.IsClosure() || app.DispatchTable().Contains(dartFn) || count == callCount.end() || count->second != dartFn.DirectCallCount();
}

TypeOfResultOrParameter LostTypes::Infer(bool isObfuscated) const
{
	std::set<ResultOrParameter> wanted;
	for (const auto& [value, types] : possibleTypes) {
		if (value.argNumber && !hasUnknownCallers(*value.dartFn))
			wanted.insert(value);
		for (const auto& lost : types.withLostType)
			if (!lost.source.argNumber && hasLostSignature(*lost.source.dartFn))
				wanted.insert(lost.source);
	}
	TypeOfResultOrParameter found;
	const auto addType = [&](const ResultOrParameter& value, const std::optional<DartCode>& type) {
		if (type && type->text != "Object?" && !hasPrivateName(*type))
			found.emplace(value, *type);
	};
	for (const auto& value : wanted)
		if (!value.argNumber)
			addType(value, inheritedReturnType(*value.dartFn, app, isObfuscated));
	size_t knownBefore;
	do {
		knownBefore = found.size();
		for (const auto& value : wanted)
			if (const auto types = possibleTypes.find(value); types != possibleTypes.end())
				addType(value, types->second.SharedType(found));
	} while (found.size() > knownBefore);
	return found;
}

std::map<int, DartCode> typeByArgNumber(const DartFunction& dartFn, const TypeOfResultOrParameter& inferredTypes)
{
	std::map<int, DartCode> typeOfArg;
	for (auto found = inferredTypes.lower_bound({ &dartFn, 0 }); found != inferredTypes.end() && found->first.dartFn == &dartFn; ++found)
		typeOfArg.emplace(*found->first.argNumber, found->second);
	return typeOfArg;
}

// Returns the type of the values a function returns, nullable when one of them is null,
// or for an async function or a generator, the type that its call of InitAsync, InitAsyncStar or InitSyncStar sets up.
std::optional<DartCode> inferredReturnType(const FunctionInstructions& code, FunctionContexts& contexts, const std::vector<MachineInstr>& machineInstrs, const TypeOfResultOrParameter& inferredTypes, DartTypeDb& typeDb)
{
	if (const auto call = std::ranges::find_if(code.All(), IsInitAsyncCall); call != code.All().end()) {
		const auto returned = ReturnTypeSetUpByInitAsyncCall(code, contexts, static_cast<CallInstr*>(*call));
		return returned ? std::optional(returned->type) : std::nullopt;
	}
	return returnedTypes(code, machineInstrs, typeDb).SharedType(inferredTypes);
}
