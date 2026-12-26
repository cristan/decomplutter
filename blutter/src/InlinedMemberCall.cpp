#include "pch.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "FieldStore.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "LateFieldRead.h"
#include "Operation.h"
#include "SourceClasses.h"
#include "VarValue.h"
#include "il.h"
#include <ranges>

namespace {

class InlinedMemberCall : public Operation {
public:
	struct Argument {
		FieldValue value;
		SsaValue* readValue;
		std::function<std::optional<Expression>(const ValueWriter&, Consumed&)> write;
	};

	InlinedMemberCall(const InlinedMember& member, SsaValue* object, const VarValue* typeArguments, std::map<std::string, Argument> argumentOfParameter,
		std::map<const SsaValue*, std::string> fieldsOfResult, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, member.isGetter ? callResultName(member.name) : newObjectName(member.className)),
		member(member), typeArguments(typeArguments), argumentOfParameter(std::move(argumentOfParameter)), fieldsOfResult(std::move(fieldsOfResult)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		DartText arguments;
		for (const auto* parameter : passedParameters()) {
			const auto value = argumentOfParameter.at(parameter->name).write(writeValue, consumed);
			if (!value)
				return std::nullopt;
			// Inlined, `super.reversed` is the same code as `reversed`, which can run the app's override.
			if (member.isGetter)
				return DartCall{ operandText(*value, kPrimaryPrecedence) + "." + member.name + (member.isOverriddenByApp ? " /* " + member.className + "." + member.name + " */" : "") };
			arguments += (arguments == "" ? "" : ", ") + (parameter->isNamed ? parameter->name + ": " : "") + value->text;
		}
		const auto typeCount = member.cls->NumTypeParameters();
		const auto typesText = typeCount == 0 ? "" : TypeArgumentsText(*typeArguments, typeCount, writeClassName, consumed, member.object.cls->FirstTypeParameterIndex());
		if (!typesText)
			return std::nullopt;
		const auto type = writeClassName(*member.cls, consumed) + *typesText;
		return DartCall{ .text = type + (member.name.empty() ? "" : "." + member.name) + "(" + arguments + ")", .namedClass = member.cls, .createdType = type };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		for (const auto* parameter : passedParameters())
			if (SsaValue* value = argumentOfParameter.at(parameter->name).readValue)
				values.push_back(value);
		return values;
	}

	std::map<const SsaValue*, std::string> FieldsOfResult() const override { return fieldsOfResult; }

private:
	const InlinedMember& member;
	// Only used for a constructor of a generic class.
	const VarValue* typeArguments;
	std::map<std::string, Argument> argumentOfParameter;
	std::map<const SsaValue*, std::string> fieldsOfResult;

	std::vector<const SourceClass::Parameter*> passedParameters() const {
		std::vector<const SourceClass::Parameter*> passed, omittedPositional;
		for (const auto& parameter : member.parameters) {
			const bool isDefault = !parameter.isRequired && argumentOfParameter.at(parameter.name).value.constantText == parameter.defaultValue && !parameter.defaultValue.empty();
			if (isDefault && !parameter.isNamed)
				omittedPositional.push_back(&parameter);
			if (isDefault)
				continue;
			if (!parameter.isNamed)
				std::ranges::move(std::exchange(omittedPositional, {}), std::back_inserter(passed));
			passed.push_back(&parameter);
		}
		return passed;
	}
};

// Returns the offsets of the fields in the source, the superclass's first, or nothing for a dropped field or one whose offset isn't certain.
std::optional<std::vector<std::optional<int32_t>>> offsetsOfSourceFields(const DartClass& cls) {
	if (cls.Parent() == nullptr)
		return std::vector<std::optional<int32_t>>{};
	auto offsets = offsetsOfSourceFields(*cls.Parent());
	if (!offsets || (cls.Source() == nullptr && cls.Size() == cls.Parent()->Size()))
		return offsets;
	if (cls.Source() == nullptr)
		return std::nullopt;
	offsets->insert(offsets->end(), cls.OffsetsOfSourceFields().begin(), cls.OffsetsOfSourceFields().end());
	return offsets;
}

class InlinedMemberFinder {
public:
	InlinedMemberFinder(const FunctionInstructions& code, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts, const InlinedMember& member)
		: code(code), fieldsConstructorOfClassId(fieldsConstructorOfClassId), contexts(contexts), member(member) {}

	std::unique_ptr<Operation> CallCreating(SsaValue* object) {
		if (!isObject(object, member.object) || !std::ranges::all_of(valuesUsedOnlyByMember, [&](const SsaValue* value) { return isUsedOnlyByMember(value); }))
			return nullptr;
		if (!member.isGetter && !std::ranges::all_of(typeArguments, [&](const VarValue* types) { return types != nullptr && types->ToString() == typeArguments.front()->ToString(); }))
			return nullptr;
		if (member.isGetter && isGetterItself())
			return nullptr;
		if (member.nullMember)
			addReadOfNullMember();
		const uint64_t first = *instructionAddrs.begin(), last = *instructionAddrs.rbegin();
		const auto isOther = [&](ILInstr* il) { return !instructionAddrs.contains(il->Start()) && callsOrStoresField(il); };
		if (!code.AlwaysRunTogether(code.BlockOf(first), code.BlockOf(last)) || code.AnyInstructionBetween(first, last, isOther))
			return nullptr;
		if (!std::ranges::all_of(std::views::keys(fieldsOfResult), [&](const SsaValue* value) { return isOnlyUsedAfter(last, value); }))
			return nullptr;
		return std::make_unique<InlinedMemberCall>(member, object, typeArguments.empty() ? nullptr : typeArguments.front(), std::move(argumentOfParameter), std::move(fieldsOfResult), instructionAddrs);
	}

private:
	const FunctionInstructions& code;
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId;
	FunctionContexts& contexts;
	const InlinedMember& member;
	std::set<uint64_t> instructionAddrs;
	std::vector<const SsaValue*> valuesUsedOnlyByMember;
	std::map<const SsaValue*, std::string> fieldsOfResult;
	// Those of each generic object, which are null when they aren't constant.
	std::vector<const VarValue*> typeArguments;
	std::map<std::string, InlinedMemberCall::Argument> argumentOfParameter;

	bool isObject(const SsaValue* value, const InlinedMember::Part& part) {
		ILInstr* allocation = code.DefinitionOf(value);
		if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != part.cls->Id())
			return false;
		const auto initialized = code.ObjectAllocatedBy(static_cast<CallInstr*>(allocation));
		const auto offsets = offsetsOfSourceFields(*part.cls);
		if (!initialized || !offsets || offsets->size() != part.parts.size())
			return false;
		if (part.cls->NumTypeParameters() != 0)
			typeArguments.push_back(code.ConstantReadAt(allocation->Start(), A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg }));
		instructionAddrs.insert(initialized->instructionAddrs.begin(), initialized->instructionAddrs.end());
		std::map<int32_t, FieldStore> storeOfField;
		for (const auto& [offset, store] : initialized->storeOfField)
			storeOfField[offset] = { store->Start(), store->valReg, code.ValueReadAt(store->Start(), store->valReg), code.ConstantIntStoredBy(*store) };
		auto valueOfField = fieldValuesOf(code, *part.cls, storeOfField, fieldsConstructorOfClassId);
		for (size_t i = 0; i < offsets->size(); ++i) {
			const auto offset = (*offsets)[i];
			// The compiler drops a field that always holds the same value, and the offset of another can be uncertain.
			if (!offset && part.parts[i].kind != InlinedMember::Part::Constant)
				return false;
			if (!offset)
				continue;
			const auto store = storeOfField.find(*offset);
			const auto write = [store = store != storeOfField.end() ? std::optional(store->second) : std::nullopt, offset = *offset, cls = part.cls](const ValueWriter& writeValue, Consumed& consumed) {
				return store ? storedValue(*cls, offset, *store, writeValue, consumed) : literal("null");
			};
			const auto stored = valueOfField.extract(*offset);
			if (!isValue({ stored.empty() ? FieldValue{ "null", nullptr } : stored.mapped(), store != storeOfField.end() ? store->second.value : nullptr, write }, part.parts[i]))
				return false;
		}
		return std::ranges::all_of(valueOfField, [](const auto& unexplained) { return unexplained.second.constantText == "null"; });
	}

	bool isValue(const InlinedMemberCall::Argument& argument, const InlinedMember::Part& part) {
		if (part.kind == InlinedMember::Part::Argument)
			return argumentOfParameter.try_emplace(part.text, argument).first->second.value.Equals(argument.value);
		if (part.kind == InlinedMember::Part::Constant)
			return argument.value.constantText == part.text;
		if (argument.readValue == nullptr)
			return false;
		if (part.kind == InlinedMember::Part::StaticField) {
			const auto lateRead = FindLateFieldRead(code, argument.readValue);
			const auto* load = lateRead ? static_cast<LoadStaticFieldInstr*>(lateRead->load->Kind() == ILInstr::LoadStaticField ? lateRead->load : nullptr) : code.StaticFieldLoadOf(argument.readValue);
			const auto* field = load != nullptr ? code.App().StaticFieldAt(load->fieldOffset) : nullptr;
			if (field == nullptr || &field->cls != part.cls || field->Name() != part.member.name)
				return false;
			if (!isUsedOnlyByMember(argument.readValue))
				return true;
			instructionAddrs.insert(load->Start());
			if (lateRead)
				for (const auto& il : code.InstructionsBetween(load->Start(), lateRead->end))
					instructionAddrs.insert(il->Start());
			return true;
		}
		if (part.kind == InlinedMember::Part::Object && !part.fieldName.empty())
			fieldsOfResult.emplace(argument.readValue, part.fieldName);
		else
			valuesUsedOnlyByMember.push_back(argument.readValue);
		return part.kind == InlinedMember::Part::Object ? isObject(argument.readValue, part) : isResultOfCall(argument.readValue, part);
	}

	bool isResultOfCall(const SsaValue* value, const InlinedMember::Part& part) {
		ILInstr* call = code.DefinitionOf(value);
		auto* callee = calledFunction(call);
		if (callee == nullptr || &callee->Class() != part.cls || callee->Name() != part.member.name)
			return false;
		const auto read = readOfOnlyArgument(call, *callee);
		if (!read)
			return false;
		instructionAddrs.insert(call->Start());
		const auto [addr, reg] = *read;
		SsaValue* passed = kPassesArgumentsInRegisters ? code.ArgumentIn(call, reg) : code.ValueReadAt(addr, reg);
		const auto write = [addr, reg](const ValueWriter& writeValue, Consumed& consumed) { return writeValue(addr, reg, consumed); };
		return isValue({ { sourceConstantText(code.ConstantReadAt(addr, reg), fieldsConstructorOfClassId), passed }, passed, write }, part.parts.front());
	}

	std::optional<std::pair<uint64_t, A64::Register>> readOfOnlyArgument(const ILInstr* call, DartFunction& callee) const {
		if (kPassesArgumentsInRegisters) {
			const auto& fromCallers = callee.ArgumentsFromCallers();
			const bool isInFirstRegister = fromCallers.maxInCpuRegisters != 0 && fromCallers.maxInFpuRegisters == 0;
			return isInFirstRegister ? std::optional(std::pair{ call->Start(), A64::Register{ A64::Register::R1 } }) : std::nullopt;
		}
		const auto slot = code.SlotOfFirstStackArgument(call);
		if (!slot)
			return std::nullopt;
		const auto [addr, reg] = code.Reaching().stackArgumentAtCall.at({ call->Start(), *slot });
		return std::pair{ addr, A64::Register{ A64::Register::Value(reg) } };
	}

	bool isUsedOnlyByMember(const SsaValue* value) const {
		const auto isOtherUse = [&](const auto& use) { return use.second == value && !instructionAddrs.contains(use.first.first); };
		return std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) == 0 && std::ranges::none_of(code.Reaching().useOf, isOtherUse) && std::ranges::none_of(code.Reaching().registerAtCall, isOtherUse)
			&& std::ranges::none_of(code.Reaching().returnOf, [&](const auto& returned) { return returned.second == value; });
	}

	bool isOnlyUsedAfter(uint64_t addr, const SsaValue* value) const {
		const auto isUsedBefore = [&](const auto& use) { return use.second == value && !instructionAddrs.contains(use.first.first) && !code.AlwaysRunsBefore(addr, use.first.first); };
		const auto isJoinedBefore = [&](const SsaValue* joined) {
			const auto ends = code.Cfg().EndsOfPathsInto(joined->block);
			for (size_t i = 0; i < ends.size(); ++i)
				if (finalReplacement(joined->operands[i]) == value && !code.AlwaysRunsBefore(addr, ends[i]))
					return true;
			return false;
		};
		return std::ranges::none_of(code.Reaching().useOf, isUsedBefore) && std::ranges::none_of(code.Reaching().registerAtCall, isUsedBefore)
			&& std::ranges::all_of(value->users, [&](const SsaValue* user) { return user->replacedBy != nullptr || (user->kind == SsaValue::Phi && !isJoinedBefore(user)); });
	}

	bool isGetterItself() const {
		SsaValue* receiver = argumentOfParameter.at("this").readValue;
		return code.Function().Name() == member.name && receiver != nullptr && contexts.IsThis(receiver);
	}

	// There is no such call when the compiler inlined the read or left it out.
	void addReadOfNullMember() {
		ILInstr* lastCall = nullptr;
		for (const auto& il : code.InstructionsIn(code.BlockOf(*instructionAddrs.begin())))
			if (il->Start() < *instructionAddrs.begin() && callsOrStoresField(il.get()))
				lastCall = il.get();
		const auto* callee = calledFunction(lastCall);
		if (callee != nullptr && callee->Class().Name() == member.nullMember->className && callee->Name() == member.nullMember->name && callee->Class().Library().url == member.nullMember->libraryUrl
			&& isUsedOnlyByMember(code.ResultOfCallAt(lastCall->Start())))
			instructionAddrs.insert(lastCall->Start());
	}
};

}  // namespace

std::unique_ptr<Operation> FindInlinedMemberCall(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	const auto* cls = allocatesObject(call) ? code.App().GetClass(call->GetFunction()->ReturnType()) : nullptr;
	if (cls == nullptr)
		return nullptr;
	const InlinedMember* member = nullptr;
	std::unique_ptr<Operation> inlinedCall;
	for (const auto& candidate : code.App().InlinedMembersCreating(*cls)) {
		auto found = InlinedMemberFinder(code, fieldsConstructorOfClassId, contexts, candidate).CallCreating(code.ResultOfCallAt(call->Start()));
		if (found == nullptr)
			continue;
		if (member != nullptr && (member->name != candidate.name || (!candidate.isGetter && member->className != candidate.className)))
			return nullptr;
		if (member == nullptr || candidate.isOverriddenByApp) {
			member = &candidate;
			inlinedCall = std::move(found);
		}
	}
	return inlinedCall;
}
