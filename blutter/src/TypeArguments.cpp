#include "pch.h"
#include "TypeArguments.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartStub.h"
#include "FunctionContexts.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <ranges>
#include <span>
#include <vector>

namespace {

// The value that matters of the two that a branch chooses between,
// and the instructions around that choice, which need no Dart of their own.
struct ChosenValue {
	SsaValue* value;
	std::set<uint64_t> instructionAddrs;
};

bool onlyLoadsAndMoves(const FunctionInstructions& code, int block) {
	return std::ranges::all_of(code.InstructionsIn(block), [&](const auto& il) {
		return il->Kind() == ILInstr::LoadValue || il->Kind() == ILInstr::MoveReg || il->Kind() == ILInstr::LoadFrameSlot
			|| (il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il.get())->machineInstr.id == ARM64_INS_B);
	});
}

// Returns the block that runs when the function is called without type arguments, if the given one ends with a branch on that.
std::optional<int> blockForMissingTypeArguments(const FunctionInstructions& code, int branchBlock) {
	const auto& condition = code.Cfg().Blocks()[branchBlock].branch;
	if (!condition || !condition->resolved)
		return std::nullopt;
	const auto* branch = static_cast<ConditionalBranchInstr*>(code.InstructionAt(condition->terminatorAddr));
	if (branch->form != ConditionalBranchInstr::Form::Cbz && branch->form != ConditionalBranchInstr::Form::Cbnz)
		return std::nullopt;
	const auto* tested = code.ValueReadAt(branch->Start(), branch->reg);
	return tested != nullptr && code.IsTypeArgumentCount(tested) ? std::optional(code.BlockOf(branch->form == ConditionalBranchInstr::Form::Cbz ? branch->trueTarget : branch->falseTarget)) : std::nullopt;
}

bool joinsTwoPaths(const FunctionInstructions& code, const SsaValue* value) {
	return value->kind == SsaValue::Phi && value->operands.size() == 2 && code.Cfg().ReachablePreds(value->block).size() == 2;
}

// A function called without type arguments uses defaults, such as `<dynamic, Widget>` for `<T, W extends Widget>`.
std::optional<ChosenValue> typeArgumentsBeforeDefaults(const FunctionInstructions& code, const SsaValue* value) {
	if (!joinsTwoPaths(code, value))
		return std::nullopt;
	const auto& cfg = code.Cfg();
	const int branchBlock = cfg.Idom()[value->block];
	const auto preds = cfg.ReachablePreds(value->block);
	const auto blockWithDefaults = blockForMissingTypeArguments(code, branchBlock);
	const bool isChoice = std::ranges::all_of(preds, [&](int pred) { return pred == branchBlock || (cfg.ReachablePreds(pred) == std::vector{ branchBlock } && onlyLoadsAndMoves(code, pred)); });
	const auto defaultsPred = blockWithDefaults ? std::ranges::find(preds, *blockWithDefaults) : preds.end();
	if (!isChoice || defaultsPred == preds.end())
		return std::nullopt;
	const auto index = defaultsPred - preds.begin();
	const auto* defaults = finalReplacement(value->operands[index]);
	const auto* constant = code.LoadedConstant(defaults);
	if (constant == nullptr || constant->RawTypeId() != dart::kTypeArgumentsCid)
		return std::nullopt;
	return ChosenValue{ finalReplacement(value->operands[1 - index]), { defaults->defAddr, cfg.Blocks()[branchBlock].branch->terminatorAddr } };
}

CallInstr* instantiationOf(const FunctionInstructions& code, const SsaValue* value) {
	auto* definition = code.DefinitionOf(value);
	auto* stub = definition != nullptr && definition->Kind() == ILInstr::Call ? static_cast<CallInstr*>(definition)->GetFunction() : nullptr;
	return stub != nullptr && stub->IsStub() && stub->Name().starts_with("InstantiateTypeArguments") ? static_cast<CallInstr*>(definition) : nullptr;
}

// Instantiating types such as `T?` from null gives only `dynamic`, which is null again.
// The compiled code then skips the call and uses null.
std::optional<ChosenValue> instantiationSkippedForNull(const FunctionInstructions& code, const SsaValue* value) {
	if (!joinsTwoPaths(code, value))
		return std::nullopt;
	const auto operands = value->operands | std::views::transform(finalReplacement);
	const auto instantiated = std::ranges::find_if(operands, [&](const SsaValue* operand) { return instantiationOf(code, operand) != nullptr; });
	if (instantiated == operands.end())
		return std::nullopt;
	const auto index = instantiated - operands.begin();
	const auto* null = code.LoadedConstant(operands[1 - index]);
	if (null == nullptr || null->RawTypeId() != dart::kNullCid)
		return std::nullopt;
	const auto& cfg = code.Cfg();
	const auto* call = instantiationOf(code, *instantiated);
	const int callBlock = code.BlockOf(call->Start());
	const auto blocksBeforeCall = cfg.ReachablePreds(callBlock);
	const auto preds = cfg.ReachablePreds(value->block);
	ChosenValue chosen{ *instantiated, { call->Start() } };
	for (const int block : blocksBeforeCall) {
		const auto branch = code.EqualityBranchAtEndOf(block);
		if (!branch)
			return std::nullopt;
		const auto isNull = [&](const CompareInstr::Operand& operand) {
			const auto* constant = operand.kind == CompareInstr::Operand::Reg ? code.ConstantReadAt(branch->compare->Start(), operand.reg) : nullptr;
			return operand.IsNull() || (constant != nullptr && constant->RawTypeId() == dart::kNullCid);
		};
		const auto isInstantiatedFrom = [&](const CompareInstr::Operand& operand) {
			const auto* compared = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(branch->compare->Start(), operand.reg) : nullptr;
			return compared != nullptr && (compared == code.ValueReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kInstantiatorTypeArgumentsReg })
				|| compared == code.ValueReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kFunctionTypeArgumentsReg }));
		};
		const auto& [lhs, rhs] = std::pair{ branch->compare->lhs, branch->compare->rhs };
		if (!(isNull(rhs) && (isNull(lhs) || isInstantiatedFrom(lhs))) || code.BlockOf(branch->targetWhereEqual) == callBlock)
			return std::nullopt;
		chosen.instructionAddrs.insert({ branch->compare->Start(), cfg.Blocks()[block].branch->terminatorAddr });
	}
	return preds[index] == callBlock && std::ranges::count(blocksBeforeCall, preds[1 - index]) != 0 ? std::optional(chosen) : std::nullopt;
}

std::string inAngleBrackets(std::span<const std::string> names) {
	std::string text;
	for (const auto& name : names)
		text += (text.empty() ? "<" : ", ") + name;
	return text + ">";
}

}  // namespace

bool HoldsOwnTypeArguments(const FunctionInstructions& code, const SsaValue* value, std::set<uint64_t>& instructionAddrs) {
	const auto& params = code.Params();
	if (!params.typeArguments || value == nullptr)
		return false;
	if (const auto passed = typeArgumentsBeforeDefaults(code, value)) {
		// Without names, the declaration can't show the defaults.
		if (params.typeArguments->parameterNames.empty() || !HoldsOwnTypeArguments(code, passed->value, instructionAddrs))
			return false;
		instructionAddrs.insert(passed->instructionAddrs.begin(), passed->instructionAddrs.end());
		return true;
	}
	const auto isImplicitParameter = [&](const SsaValue* candidate, const std::string& name) {
		return candidate != nullptr && candidate->kind == SsaValue::Param && params.implicitParamName == name && !params.ArgNumber(candidate->paramIndex);
	};
	if (value->kind == SsaValue::Param)
		return isImplicitParameter(value, "typeArguments");
	if (const auto* load = code.FieldLoadOf(value)) {
		if ((int32_t)load->offset + dart::kHeapObjectTag != params.typeArguments->offsetInClosure || !isImplicitParameter(code.ValueReadAt(load->Start(), load->objReg), "closure"))
			return false;
		instructionAddrs.insert(load->Start());
		return true;
	}
	return value->kind == SsaValue::LiveIn && (value->var.slot ? value->var.offset == params.typeArguments->localOffset : value->var.reg == (int)params.typeArguments->reg);
}

const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code) {
	if (code.Params().defaultTypeArguments)
		return static_cast<const VarTypeArgument*>(code.Params().defaultTypeArguments.get());
	for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block) {
		const auto blockWithDefaults = code.Cfg().Idom()[block] != -1 ? blockForMissingTypeArguments(code, block) : std::nullopt;
		if (!blockWithDefaults)
			continue;
		for (const auto& il : code.InstructionsIn(*blockWithDefaults))
			if (il->Kind() == ILInstr::LoadValue)
				if (const auto* constant = static_cast<LoadValueInstr*>(il.get())->val.Value(); constant != nullptr && constant->RawTypeId() == dart::kTypeArgumentsCid)
					return static_cast<const VarTypeArgument*>(constant);
	}
	return nullptr;
}

std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, Consumed& consumed) {
	if (!HoldsOwnTypeArguments(code, value, consumed.instructions))
		return std::nullopt;
	const auto& names = code.Params().typeArguments->parameterNames;
	return names.empty() ? "typeArguments" : inAngleBrackets(names);
}

PassedTypeArguments::PassedTypeArguments(const FunctionInstructions& code, FunctionContexts& contexts, const RegisterRead& read, size_t first, size_t count)
	: code(code), contexts(contexts), read(read), first(first), count(count), value(code.ValueOf(read)), constant(code.ConstantOf(read)) {}

std::optional<std::string> PassedTypeArguments::Names(const ClassNameWriter& writeClassName, Consumed& consumed) const {
	if (constant != nullptr)
		return TypeArgumentsText(*constant, count, writeClassName, consumed, first);
	if (value == nullptr)
		return std::nullopt;
	const auto textOfNames = [&](const std::vector<std::string>& names) {
		const auto written = names | std::views::drop(first) | std::views::take(count);
		return written.size() == count && std::ranges::none_of(written, &std::string::empty) ? std::optional(inAngleBrackets(written)) : std::nullopt;
	};
	auto& addrs = consumed.instructions;
	if (HoldsOwnTypeArguments(code, value, addrs))
		return textOfNames(code.Params().typeArguments->parameterNames);
	const auto* thisClass = contexts.ThisClass();
	const bool isThisClassCommented = thisClass != nullptr && isCommentedInDartFolder(*thisClass, code.App().IsObfuscated());
	const auto holdsTypeArgumentsOfThis = [&](const SsaValue* held) {
		const auto* load = held != nullptr && thisClass != nullptr ? code.FieldLoadOf(held) : nullptr;
		if (load == nullptr || (int32_t)load->offset + dart::kHeapObjectTag != thisClass->TypeArgumentsOffset() || !contexts.IsThis(code.ValueReadAt(load->Start(), load->objReg)))
			return false;
		addrs.insert(load->Start());
		return true;
	};
	if (holdsTypeArgumentsOfThis(value)) {
		const auto& parameters = dart::TypeParameters::Handle(dart::Class::Handle(thisClass->Ptr()).type_parameters());
		// The type arguments of superclasses come first and have no name.
		std::vector<std::string> names(thisClass->FirstTypeParameterIndex());
		for (uint32_t i = 0; i < thisClass->NumTypeParameters(); ++i)
			names.push_back(isThisClassCommented ? std::format("X{}", i) : TypeParameterName(parameters, i));
		return textOfNames(names);
	}
	const auto chosen = instantiationSkippedForNull(code, value);
	if (chosen)
		addrs.insert(chosen->instructionAddrs.begin(), chosen->instructionAddrs.end());
	const auto* call = instantiationOf(code, chosen ? chosen->value : value);
	const auto* uninstantiated = call != nullptr ? code.ConstantReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kUninstantiatedTypeArgumentsReg }) : nullptr;
	if (uninstantiated == nullptr)
		return std::nullopt;
	addrs.insert(call->Start());
	DartTypeScope scope;
	if (holdsTypeArgumentsOfThis(code.ValueReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kInstantiatorTypeArgumentsReg }))) {
		scope.cls = isThisClassCommented ? nullptr : thisClass;
		scope.namesByIndex = isThisClassCommented;
	}
	if (HoldsOwnTypeArguments(code, code.ValueReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kFunctionTypeArgumentsReg }), addrs))
		scope.functionTypeParams = code.Params().typeArguments->parameterNames;
	return TypeArgumentsText(*uninstantiated, count, writeClassName, consumed, first, scope);
}

std::optional<DartText> PassedTypeArguments::Comment(const ValueWriter& writeValue, Consumed& consumed) const {
	const auto object = writeValue(read.addr, read.reg, consumed);
	return object ? std::optional("/* <" + object->text + "> */") : std::nullopt;
}

std::optional<std::string> PassedTypeArguments::WriteForNewObject(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	Consumed namesConsumed;
	if (auto text = Names(writeClassName, namesConsumed)) {
		consumed.merge(namesConsumed);
		return text;
	}
	const auto comment = Comment(writeValue, consumed);
	return comment ? (*TypeArgumentsText(VarNull(), count, writeClassName, consumed) + *comment).String() : std::nullopt;
}

std::vector<SsaValue*> PassedTypeArguments::ReadValues() const {
	Consumed ignored;
	const auto nameOf = [](const DartClass& cls, Consumed&) { return cls.Name(); };
	return value == nullptr || Names(nameOf, ignored) ? std::vector<SsaValue*>{} : std::vector{ value };
}

std::optional<PassedTypeArguments> TypeArgumentsOfObjectAllocatedAt(const FunctionInstructions& code, FunctionContexts& contexts, uint64_t addr, const DartClass& cls) {
	const RegisterRead read{ addr, A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg } };
	return cls.NumTypeParameters() != 0 ? std::optional(PassedTypeArguments(code, contexts, read, cls.FirstTypeParameterIndex(), cls.NumTypeParameters())) : std::nullopt;
}
