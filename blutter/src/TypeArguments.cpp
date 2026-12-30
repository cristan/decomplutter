#include "pch.h"
#include "TypeArguments.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartFunction.h"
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

// Type arguments made from constant ones, such as `<List<T>>`, by filling in the type arguments of an object and of a function.
struct InstantiatedTypeArguments {
	const VarValue& constant;
	const SsaValue* ofObject;
	// Null when ofObject isn't read from a field.
	const LoadFieldInstr* loadFromObject;
	const SsaValue* ofFunction;
	uint64_t callAddr;
	std::set<uint64_t> instructionAddrs;

	// Returns the object with the type arguments when it is a constant, or null.
	const VarValue* ConstantObject(const FunctionInstructions& code) const {
		const auto* object = loadFromObject != nullptr ? code.ValueReadAt(loadFromObject->Start(), loadFromObject->objReg) : nullptr;
		const auto* constant = object != nullptr ? code.LoadedConstant(object) : nullptr;
		return constant != nullptr && constant->Instance() != dart::Instance::null() ? constant : nullptr;
	}
};

std::optional<InstantiatedTypeArguments> instantiatedTypeArguments(const FunctionInstructions& code, const SsaValue* value) {
	const auto chosen = instantiationSkippedForNull(code, value);
	const auto* call = instantiationOf(code, chosen ? chosen->value : value);
	const auto* constant = call != nullptr ? code.ConstantReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kUninstantiatedTypeArgumentsReg }) : nullptr;
	if (constant == nullptr)
		return std::nullopt;
	const auto* ofObject = code.ValueReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kInstantiatorTypeArgumentsReg });
	InstantiatedTypeArguments instantiated{ *constant, ofObject, ofObject != nullptr ? code.FieldLoadOf(ofObject) : nullptr,
		code.ValueReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kFunctionTypeArgumentsReg }), (uint64_t)call->Start(), { (uint64_t)call->Start() } };
	if (chosen)
		instantiated.instructionAddrs.insert(chosen->instructionAddrs.begin(), chosen->instructionAddrs.end());
	return instantiated;
}

std::string inAngleBrackets(std::span<const std::string> names) {
	std::string text;
	for (const auto& name : names)
		text += (text.empty() ? "<" : ", ") + name;
	return text + ">";
}

std::string nameOf(const DartClass& cls, Consumed&) {
	return cls.Name();
}

}  // namespace

const DartTypeArguments* TypeArgumentsOfThis(const FunctionInstructions& code, const FunctionContexts& contexts) {
	return contexts.ThisClass() != nullptr && code.Function().IsNameCertain() ? code.App().TypeDb()->FindOrAdd(contexts.ThisClass()->TypeArgumentsOfObjects()) : nullptr;
}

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

void AddTypeParametersOfFunction(DartTypeScope& scope, const FunctionInstructions& code, const SsaValue* typeArguments, std::set<uint64_t>& instructionAddrs) {
	if (!code.Params().typeArguments)
		return;
	scope.functionTypeParams = code.Params().typeArguments->parameterNames;
	scope.functionTypeParamsOnlyHide = !HoldsOwnTypeArguments(code, typeArguments, instructionAddrs);
}

const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code) {
	if (code.Params().defaultTypeArguments)
		return static_cast<const VarTypeArgument*>(code.Params().defaultTypeArguments.get());
	// A constant in the zero-count block could be unrelated. Require
	// a single default load into the incoming register and an exact join.
	const auto expectedRegister = code.Params().typeArguments ? code.Params().typeArguments->reg : A64::Register{};
	if (!expectedRegister.IsSet())
		return nullptr;
	for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block) {
		const auto blockWithDefaults = code.Cfg().Idom()[block] != -1 ? blockForMissingTypeArguments(code, block) : std::nullopt;
		if (!blockWithDefaults || *blockWithDefaults < 0 || code.Cfg().ReachablePreds(*blockWithDefaults) != std::vector{ block })
			continue;
		const auto& condition = code.Cfg().Blocks()[block].branch;
		const auto* branch = static_cast<const ConditionalBranchInstr*>(code.InstructionAt(condition->terminatorAddr));
		const auto providedTarget = branch->form == ConditionalBranchInstr::Form::Cbz ? branch->falseTarget : branch->trueTarget;
		const int providedBlock = code.BlockOf(providedTarget);
		if (providedBlock < 0 || providedBlock == *blockWithDefaults || code.Cfg().Ipdom()[block] != providedBlock)
			continue;
		const auto& defaultsBlock = code.Cfg().Blocks()[*blockWithDefaults];
		if (defaultsBlock.succs.size() != 1 || defaultsBlock.succs.front() != providedBlock)
			continue;
		const auto instructions = code.InstructionsIn(*blockWithDefaults);
		if (instructions.size() != 1 || instructions.front()->Kind() != ILInstr::LoadValue)
			continue;
		const auto& load = *static_cast<LoadValueInstr*>(instructions.front().get());
		if (load.dstReg != expectedRegister)
			continue;
		if (const auto* constant = load.val.Value(); constant != nullptr && constant->RawTypeId() == dart::kTypeArgumentsCid)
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

std::optional<DartText> TypeArgumentsHolder::Text(const FunctionInstructions& code, const ValueWriter& writeValue, Consumed& consumed) const {
	if (const auto own = OwnTypeArgumentsText(code, code.ValueOf(read), consumed))
		return own->starts_with("<") ? *own : "<" + *own + ">";
	const auto text = writeValue(read.addr, read.reg, consumed);
	if (!text)
		return std::nullopt;
	return isObject ? text->text : "<" + text->text + ">";
}

std::vector<SsaValue*> TypeArgumentsHolder::ReadValues(const FunctionInstructions& code) const {
	SsaValue* value = code.ValueOf(read);
	std::set<uint64_t> ignoredAddrs;
	return HoldsOwnTypeArguments(code, value, ignoredAddrs) ? std::vector<SsaValue*>{} : std::vector{ value };
}

PassedTypeArguments::PassedTypeArguments(const FunctionInstructions& code, FunctionContexts& contexts, const RegisterRead& read, size_t first, size_t count)
	: code(code), contexts(contexts), read(read), first(first), count(count), value(code.ValueOf(read)), constant(code.ConstantOf(read)) {}

std::optional<std::string> PassedTypeArguments::Names(const ClassNameWriter& writeClassName, Consumed& consumed) const {
	if (constant != nullptr)
		return TypeArgumentsText(*constant, count, writeClassName, consumed, first);
	if (value == nullptr)
		return std::nullopt;
	auto& addrs = consumed.instructions;
	if (HoldsOwnTypeArguments(code, value, addrs)) {
		const auto written = code.Params().typeArguments->parameterNames | std::views::drop(first) | std::views::take(count);
		return written.size() == count && std::ranges::none_of(written, &std::string::empty) ? std::optional(inAngleBrackets(written)) : std::nullopt;
	}
	const auto* thisClass = contexts.ThisClass();
	const bool isThisClassCommented = thisClass != nullptr && isCommentedInDartFolder(*thisClass, code.App().IsObfuscated());
	const auto holdsTypeArgumentsOfThis = [&](const SsaValue* held) {
		const auto* load = held != nullptr && thisClass != nullptr ? code.FieldLoadOf(held) : nullptr;
		if (load == nullptr || (int32_t)load->offset + dart::kHeapObjectTag != thisClass->TypeArgumentsOffset() || !contexts.IsThis(code.ValueReadAt(load->Start(), load->objReg)))
			return false;
		addrs.insert(load->Start());
		return true;
	};
	const DartTypeScope scopeOfThis{ .cls = isThisClassCommented ? nullptr : thisClass, .namesByIndex = isThisClassCommented, .classTypeArguments = TypeArgumentsOfThis(code, contexts) };
	if (holdsTypeArgumentsOfThis(value))
		return first >= thisClass->FirstTypeParameterIndex() || scopeOfThis.classTypeArguments != nullptr
			? TypeArgumentsText(thisClass->TypeArgumentsOfObjects(), count, *code.App().TypeDb(), writeClassName, consumed, first, scopeOfThis) : std::nullopt;
	const auto instantiated = instantiatedTypeArguments(code, value);
	if (!instantiated)
		return std::nullopt;
	addrs.insert(instantiated->instructionAddrs.begin(), instantiated->instructionAddrs.end());
	DartTypeScope scope;
	if (holdsTypeArgumentsOfThis(instantiated->ofObject))
		scope = scopeOfThis;
	if (const auto* object = instantiated->ConstantObject(code)) {
		scope.classTypeArguments = code.App().TypeDb()->FindOrAdd(dart::Instance::Handle(object->Instance()).GetTypeArguments());
		addrs.insert(instantiated->loadFromObject->Start());
	}
	AddTypeParametersOfFunction(scope, code, instantiated->ofFunction, addrs);
	return TypeArgumentsText(instantiated->constant, count, writeClassName, consumed, first, scope);
}

std::optional<PassedTypeArguments::UnnamedSources> PassedTypeArguments::unnamedSources() const {
	const auto instantiated = value != nullptr ? instantiatedTypeArguments(code, value) : std::nullopt;
	if (!instantiated)
		return std::nullopt;
	const auto* load = instantiated->loadFromObject;
	const TypeArgumentsHolder ofObject = load != nullptr ? TypeArgumentsHolder{ { (uint64_t)load->Start(), load->objReg }, true }
		: TypeArgumentsHolder{ { instantiated->callAddr, A64::Register{ dart::InstantiationABI::kInstantiatorTypeArgumentsReg } }, false };
	const TypeArgumentsHolder ofFunction{ { instantiated->callAddr, A64::Register{ dart::InstantiationABI::kFunctionTypeArgumentsReg } }, false };
	for (const auto& [usesObject, usesFunction] : { std::pair{ true, false }, { false, true }, { true, true } }) {
		UnnamedSources sources{ instantiated->constant, { .namesByIndex = usesObject, .functionNamesByIndex = usesFunction, .positionsCountSuperclasses = load == nullptr }, {}, instantiated->instructionAddrs };
		if (usesObject)
			sources.holders.push_back(ofObject);
		if (usesFunction)
			sources.holders.push_back(ofFunction);
		else
			AddTypeParametersOfFunction(sources.scope, code, instantiated->ofFunction, sources.instructionAddrs);
		if (usesObject && load != nullptr)
			sources.instructionAddrs.insert(load->Start());
		const bool haveValues = std::ranges::all_of(sources.holders, [&](const auto& holder) { return code.ValueOf(holder.read) != nullptr; });
		Consumed ignored;
		if (haveValues && TypeArgumentsText(sources.constant, count, nameOf, ignored, first, sources.scope))
			return sources;
	}
	return std::nullopt;
}

std::optional<DartText> PassedTypeArguments::Origin(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	if (const auto sources = unnamedSources()) {
		Consumed sourcesConsumed{ .instructions = sources->instructionAddrs }, typesConsumed;
		DartText origin = *TypeArgumentsText(sources->constant, count, writeClassName, typesConsumed, first, sources->scope);
		sourcesConsumed.aliasedClasses = typesConsumed.aliasedClasses;
		const bool areWritten = std::ranges::all_of(sources->holders, [&](const auto& holder) {
			const auto text = holder.Text(code, writeValue, sourcesConsumed);
			if (text)
				origin += (&holder == &sources->holders.front() ? " of " : " and ") + *text;
			return text.has_value();
		});
		if (areWritten) {
			consumed.merge(sourcesConsumed);
			return origin;
		}
	}
	return TypeArgumentsHolder{ read, false }.Text(code, writeValue, consumed);
}

std::optional<DartText> PassedTypeArguments::Comment(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	const auto origin = Origin(writeValue, writeClassName, consumed);
	return origin ? std::optional(" /* " + *origin + " */ ") : std::nullopt;
}

std::optional<std::string> PassedTypeArguments::WriteForNewObject(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	Consumed namesConsumed;
	if (auto text = Names(writeClassName, namesConsumed)) {
		consumed.merge(namesConsumed);
		return text;
	}
	const auto comment = Comment(writeValue, writeClassName, consumed);
	return comment ? (*TypeArgumentsText(VarNull(), count, writeClassName, consumed) + *comment).String() : std::nullopt;
}

std::vector<SsaValue*> PassedTypeArguments::ReadValues() const {
	Consumed ignored;
	if (value == nullptr || Names(nameOf, ignored))
		return {};
	const auto sources = unnamedSources();
	std::vector<SsaValue*> values;
	for (const auto& holder : sources ? sources->holders : std::vector{ TypeArgumentsHolder{ read, false } })
		std::ranges::copy(holder.ReadValues(code), std::back_inserter(values));
	return values;
}

const VarValue* PassedTypeArguments::ConstantSource() const {
	const auto instantiated = constant == nullptr && value != nullptr ? instantiatedTypeArguments(code, value) : std::nullopt;
	return instantiated ? &instantiated->constant : constant;
}

std::optional<AsyncReturnType> ReturnTypeSetUpByInitAsyncCall(const FunctionInstructions& code, FunctionContexts& contexts, CallInstr* call) {
	Consumed consumed{ .instructions = { (uint64_t)call->Start() } };
	const auto writeOwnName = [](const DartClass& cls, Consumed& named) { named.namedClasses.insert(&cls); return cls.Name(); };
	const auto typeArgument = PassedTypeArguments(code, contexts, { (uint64_t)call->Start(), A64::Register::R0 }, 0, 1).Names(writeOwnName, consumed);
	if (!typeArgument)
		return std::nullopt;
	const auto className = writeOwnName(code.App().ClassReturnedByCallersOf(*call->GetFunction()->AsStub()), consumed);
	return AsyncReturnType{ { className + *typeArgument, consumed.namedClasses }, consumed.instructions };
}

std::optional<std::set<uint64_t>> InstructionsInstantiatingFromObject(const FunctionInstructions& code, const RegisterRead& read, const SsaValue* object) {
	const auto* value = code.ValueOf(read);
	auto instantiated = value != nullptr ? instantiatedTypeArguments(code, value) : std::nullopt;
	if (!instantiated || instantiated->loadFromObject == nullptr)
		return std::nullopt;
	// The compiled code can load a constant object twice.
	const auto* constant = instantiated->ConstantObject(code);
	const auto* constantObject = constant != nullptr && object != nullptr ? code.LoadedConstant(object) : nullptr;
	const bool isSameConstant = constantObject != nullptr && constantObject->Instance() == constant->Instance();
	if (!isSameConstant && code.ValueReadAt(instantiated->loadFromObject->Start(), instantiated->loadFromObject->objReg) != object)
		return std::nullopt;
	// The compiled code can keep the loaded type arguments for a second instantiation.
	if (code.IsOnlyUsedBy(instantiated->ofObject, instantiated->instructionAddrs))
		instantiated->instructionAddrs.insert(instantiated->loadFromObject->Start());
	return instantiated->instructionAddrs;
}

std::optional<InstantiatedTypeArgument> TypeArgumentInstantiatedAt(const FunctionInstructions& code, const SsaValue* value, size_t index) {
	const auto instantiated = value != nullptr ? instantiatedTypeArguments(code, value) : std::nullopt;
	if (!instantiated || instantiated->constant.RawTypeId() != dart::kTypeArgumentsCid)
		return std::nullopt;
	const auto& typeArguments = static_cast<const VarTypeArgument&>(instantiated->constant).typeArgs;
	if (index >= typeArguments.Length())
		return std::nullopt;
	return InstantiatedTypeArgument{ typeArguments.At(index), instantiated->callAddr, instantiated->instructionAddrs };
}

std::optional<PassedTypeArguments> TypeArgumentsOfObjectAllocatedAt(const FunctionInstructions& code, FunctionContexts& contexts, uint64_t addr, const DartClass& cls) {
	const RegisterRead read{ addr, A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg } };
	return cls.NumTypeParameters() != 0 ? std::optional(PassedTypeArguments(code, contexts, read, cls.FirstTypeParameterIndex(), cls.NumTypeParameters())) : std::nullopt;
}
