#include "pch.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "IntCalculation.h"
#include "LateFieldRead.h"
#include "ListAccess.h"
#include "Operation.h"
#include "TypeArguments.h"
#include "VarValue.h"
#include "il.h"
#include <ranges>

namespace {

std::optional<Expression> objectText(const FunctionInstructions& code, const RegisterRead& read, const ValueWriter& writeValue, Consumed& consumed) {
	const auto smi = Immediate(code.ConstantOf(read));
	return smi ? std::optional(literal(std::to_string(*smi >> dart::kSmiTagSize))) : writeValue(read.addr, read.reg, consumed);
}

// `map[key] = value`, or `set.add(key)` without a value.
class HashedKeyInsertion : public Operation {
public:
	HashedKeyInsertion(const FunctionInstructions& code, CallInstr* call, const RegisterRead& collection, const RegisterRead& key, std::optional<RegisterRead> value, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, call->Start(), value ? nullptr : code.ResultOfCallAt(call->Start()), callResultName("add")), code(code), collection(collection), key(key), value(value) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto collectionText = writeValue(collection.addr, collection.reg, consumed);
		const auto keyText = objectText(code, key, writeValue, consumed);
		const auto valueText = value ? objectText(code, *value, writeValue, consumed) : std::nullopt;
		if (!collectionText || !keyText || (value && !valueText))
			return std::nullopt;
		const auto receiver = operandText(*collectionText, kPrimaryPrecedence);
		return DartCall{ value ? receiver + "[" + keyText->text + "] = " + valueText->text : receiver + ".add(" + keyText->text + ")" };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values{ code.ValueOf(collection), code.ValueOf(key) };
		if (value)
			values.push_back(code.ValueOf(*value));
		std::erase(values, nullptr);
		return values;
	}

private:
	const FunctionInstructions& code;
	RegisterRead collection;
	RegisterRead key;
	std::optional<RegisterRead> value;
};

// Such as `List<String>.unmodifiable(names)` or `Future<bool>.value(true)`.
class FactoryCall : public Operation {
public:
	FactoryCall(const FunctionInstructions& code, uint64_t statementAddr, SsaValue* object, const DartClass& cls, const char* constructorName, const PassedTypeArguments& typeArguments, const RegisterRead& argument, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, statementAddr, object, newObjectName(cls.Name())), code(code), cls(cls), constructorName(constructorName), typeArguments(typeArguments), argument(argument) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto typesText = typeArguments.WriteForNewObject(writeValue, writeClassName, consumed);
		const auto argumentText = objectText(code, argument, writeValue, consumed);
		if (!typesText || !argumentText)
			return std::nullopt;
		const auto type = writeClassName(cls, consumed) + *typesText;
		return DartCall{ .text = type + "." + constructorName + "(" + argumentText->text + ")", .namedClass = &cls, .createdType = type };
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments.ReadValues();
		if (SsaValue* value = code.ValueOf(argument))
			values.push_back(value);
		return values;
	}

private:
	const FunctionInstructions& code;
	const DartClass& cls;
	const char* constructorName;
	PassedTypeArguments typeArguments;
	RegisterRead argument;
};

class PublicMemberUse : public Operation {
public:
	PublicMemberUse(const FunctionInstructions& code, uint64_t statementAddr, SsaValue* result, std::optional<RegisterRead> receiver, const char* name, std::optional<RegisterRead> argument, const std::set<uint64_t>& instructionAddrs, bool standsForNotNull = false)
		: Operation(instructionAddrs, statementAddr, result, callResultName(name)), code(code), receiver(receiver), name(name), argument(argument), standsForNotNull(standsForNotNull) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto receiverText = receiver ? writeValue(receiver->addr, receiver->reg, consumed) : std::nullopt;
		const auto argumentText = argument ? objectText(code, *argument, writeValue, consumed) : std::nullopt;
		if ((receiver && !receiverText) || (argument && !argumentText))
			return std::nullopt;
		auto text = receiver ? operandText(*receiverText, kPrimaryPrecedence) + "." + name : DartText(name);
		if (argument)
			text = text + "(" + argumentText->text + ")";
		return DartCall{ std::move(text) };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		for (const auto& read : { receiver, argument })
			if (SsaValue* value = read ? code.ValueOf(*read) : nullptr)
				values.push_back(value);
		return values;
	}

	bool IsTrueWhenResultIsNotNull() const override { return standsForNotNull; }

private:
	const FunctionInstructions& code;
	std::optional<RegisterRead> receiver;
	const char* name;
	std::optional<RegisterRead> argument;
	bool standsForNotNull;
};

std::optional<RegisterRead> readOfArgument(const FunctionInstructions& code, const ILInstr* call, int index) {
	if (const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(call)); !descriptor.IsNull()) {
		const dart::ArgumentsDescriptor arguments(descriptor);
		if (index >= arguments.Count() - arguments.Size())
			return code.ReadOfStackArgument(call, (int)arguments.Count() - 1 - index);
	}
	else if (const auto slot = code.SlotOfFirstStackArgument(call))
		return code.ReadOfStackArgument(call, *slot - index);
	return kPassesArgumentsInRegisters ? std::optional(RegisterRead{ (uint64_t)call->Start(), A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[index] } }) : std::nullopt;
}

bool readSameValue(const FunctionInstructions& code, const std::optional<RegisterRead>& read, const std::optional<RegisterRead>& other) {
	if (!read || !other)
		return false;
	const auto *constant = code.ConstantOf(*read), *otherConstant = code.ConstantOf(*other);
	return constant != nullptr && otherConstant != nullptr ? constant->ToString() == otherConstant->ToString() : code.ValueOf(*read) != nullptr && code.ValueOf(*read) == code.ValueOf(*other);
}

// The SDK passes `_set` and `_add` the hash code of the key.
std::unique_ptr<Operation> findHashedKeyInsertion(const FunctionInstructions& code, CallInstr* call, bool hasValue) {
	const auto collection = readOfArgument(code, call, 0), key = readOfArgument(code, call, 1), value = hasValue ? readOfArgument(code, call, 2) : std::nullopt;
	const auto readOfHash = readOfArgument(code, call, hasValue ? 3 : 2);
	SsaValue* passedHash = readOfHash ? code.ValueOf(*readOfHash) : nullptr;
	if (!collection || !key || (hasValue && !value) || passedHash == nullptr)
		return nullptr;
	SsaValue* hash = code.WithoutIntConversion(passedHash);
	const auto* hashCall = code.DefinitionOf(hash);
	if (hashCall == nullptr || (hashCall->Kind() != ILInstr::Call && hashCall->Kind() != ILInstr::GdtCall))
		return nullptr;
	const auto hashed = readOfArgument(code, hashCall, 0);
	if (!readSameValue(code, hashed, key) && !(readSameValue(code, hashed, collection) && readSameValue(code, readOfArgument(code, hashCall, 1), key)))
		return nullptr;
	const std::set<uint64_t> instructionAddrs{ hashCall->Start(), passedHash->defAddr, call->Start() };
	if (!code.IsOnlyUsedBy(hash, instructionAddrs) || !code.IsOnlyUsedBy(passedHash, instructionAddrs) || !code.RunsNothingElseBetween(instructionAddrs))
		return nullptr;
	return std::make_unique<HashedKeyInsertion>(code, call, *collection, *key, value, instructionAddrs);
}

std::unique_ptr<Operation> findUnmodifiableList(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts) {
	const auto list = readOfArgument(code, call, 0);
	SsaValue* fixedLengthList = list ? code.ValueOf(*list) : nullptr;
	ILInstr* copy = fixedLengthList != nullptr ? code.DefinitionOf(fixedLengthList) : nullptr;
	const auto* cls = code.App().FindClass("dart:core", "List");
	if (cls == nullptr || copy == nullptr || !IsCallTo(copy, "[dart:core] List::List.from"))
		return nullptr;
	const auto elements = readOfArgument(code, copy, code.SlotOfTypeArguments(copy) ? 0 : 1);
	const auto typesOfCopy = code.ReadOfFactoryTypeArguments(copy), types = code.ReadOfFactoryTypeArguments(call);
	const std::set<uint64_t> instructionAddrs{ copy->Start(), list->addr, call->Start() };
	if (!elements || !readSameValue(code, typesOfCopy, types) || !code.IsOnlyUsedBy(fixedLengthList, instructionAddrs) || !code.RunsNothingElseBetween(instructionAddrs))
		return nullptr;
	return std::make_unique<FactoryCall>(code, call->Start(), code.ResultOfCallAt(call->Start()), *cls, "unmodifiable", PassedTypeArguments(code, contexts, *types, 0, 1), *elements, instructionAddrs);
}

std::unique_ptr<Operation> findCompletedFuture(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts) {
	SsaValue* future = code.FirstArgument(call);
	const auto value = readOfArgument(code, call, 1);
	auto* allocation = future != nullptr ? code.DefinitionOf(future) : nullptr;
	const auto* createdClass = code.ClassOfObjectCreatedBy(allocation);
	const auto* cls = code.App().FindClass("dart:async", "Future");
	if (cls == nullptr || createdClass != &calledFunction(call)->Class() || !value)
		return nullptr;
	const auto initialized = code.ObjectAllocatedBy(static_cast<CallInstr*>(allocation));
	auto instructionAddrs = initialized.instructionAddrs;
	instructionAddrs.insert(call->Start());
	bool usesCurrentZone = false;
	for (const auto* store : initialized.storeOfField | std::views::values) {
		if (store->valReg == A64::Register::ZR)
			continue;
		SsaValue* zone = code.ValueReadAt(store->Start(), store->valReg);
		auto read = zone != nullptr ? FindStaticFieldRead(code, zone) : std::nullopt;
		if (!read || read->field->Name() != "_current" || read->field->cls.Name() != "Zone")
			return nullptr;
		usesCurrentZone = true;
		if (code.IsOnlyUsedBy(zone, instructionAddrs))
			instructionAddrs.merge(read->instructionAddrs);
	}
	if (!usesCurrentZone || initialized.HasFieldOnlySetLater() || !code.RunsNothingElseBetween(instructionAddrs))
		return nullptr;
	return std::make_unique<FactoryCall>(code, call->Start(), future, *cls, "value", *TypeArgumentsOfObjectAllocatedAt(code, contexts, allocation->Start(), *createdClass), *value, instructionAddrs);
}

}  // namespace

std::unique_ptr<Operation> FindIdentityHashCode(const FunctionInstructions& code, CallInstr* call) {
	const auto* callee = calledFunction(call);
	if (callee == nullptr || !callee->HasFunctionObject() || callee->Class().Library().url != "dart:core" || callee->Name() != "_getHash")
		return nullptr;
	const auto object = readOfArgument(code, call, 0);
	return object ? std::make_unique<PublicMemberUse>(code, call->Start(), code.ResultOfCallAt(call->Start()), std::nullopt, "identityHashCode", object, std::set<uint64_t>{ (uint64_t)call->Start() }) : nullptr;
}

namespace {

// `hasMatch` only tests whether `_ExecuteMatch` returns null.
std::unique_ptr<Operation> findHasMatch(const FunctionInstructions& code, CallInstr* call) {
	const auto regExp = readOfArgument(code, call, 0), input = readOfArgument(code, call, 1), start = readOfArgument(code, call, 2);
	SsaValue* match = code.ResultOfCallAt(call->Start());
	if (!regExp || !input || !start || match == nullptr || Immediate(code.ConstantOf(*start)) != 0)
		return nullptr;
	const auto comparisons = code.NullComparisonsOf(match);
	if (comparisons.empty() || !code.IsOnlyUsedBy(match, { comparisons.begin(), comparisons.end() }))
		return nullptr;
	return std::make_unique<PublicMemberUse>(code, call->Start(), match, regExp, "hasMatch", input, std::set<uint64_t>{ (uint64_t)call->Start() }, true);
}

// `startsWith` compares at 0, and `endsWith` at the difference of the lengths.
std::unique_ptr<Operation> findStartOrEndComparison(const FunctionInstructions& code, CallInstr* call) {
	const auto text = readOfArgument(code, call, 0), start = readOfArgument(code, call, 1), other = readOfArgument(code, call, 2);
	if (!text || !start || !other)
		return nullptr;
	const auto comparison = [&](const char* name, const std::set<uint64_t>& instructionAddrs) {
		return std::make_unique<PublicMemberUse>(code, call->Start(), code.ResultOfCallAt(call->Start()), text, name, other, instructionAddrs);
	};
	std::set<uint64_t> instructionAddrs{ (uint64_t)call->Start() };
	if (Immediate(code.ConstantOf(*start)) == 0)
		return comparison("startsWith", instructionAddrs);
	SsaValue* index = code.ValueOf(*start);
	const auto* suffix = code.ConstantOf(*other);
	if (index == nullptr || suffix == nullptr || suffix->RawTypeId() != dart::kStringCid)
		return nullptr;
	const auto binaryDefining = [&](const SsaValue* value) {
		ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
		return definition != nullptr && definition->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(definition) : nullptr;
	};
	SsaValue* number = code.WithoutIntConversion(index);
	const auto* tag = binaryDefining(number);
	const bool isTagged = tag != nullptr && MayMakeSmi(tag);
	const auto* subtraction = binaryDefining(isTagged ? code.ValueReadAt(tag->Start(), tag->lhs.reg) : number);
	if (subtraction == nullptr || subtraction->op != BinaryOpInstr::Op::Sub || subtraction->rhs.kind != CompareInstr::Operand::Imm
		|| subtraction->rhs.imm != (int64_t)static_cast<const VarString*>(suffix)->str.size())
		return nullptr;
	SsaValue* length = code.ValueReadAt(subtraction->Start(), subtraction->lhs.reg);
	const auto* load = LengthLoadOf(code, length, dart::String::length_offset());
	if (load == nullptr || code.ValueReadAt(load->Start(), load->objReg) != code.ValueOf(*text))
		return nullptr;
	if (code.IsOnlyUsedBy(index, instructionAddrs)) {
		instructionAddrs.insert({ index->defAddr, subtraction->Start() });
		if (isTagged)
			instructionAddrs.insert(tag->Start());
		if (code.IsOnlyUsedBy(length, instructionAddrs))
			instructionAddrs.insert(load->Start());
	}
	return code.RunsNothingElseBetween(instructionAddrs) ? comparison("endsWith", instructionAddrs) : nullptr;
}

}  // namespace

std::unique_ptr<Operation> FindInlinedSdkCall(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts) {
	const auto* callee = calledFunction(call);
	if (callee == nullptr || !callee->HasFunctionObject())
		return nullptr;
	const auto& library = callee->Class().Library().url;
	const auto name = callee->Name();
	if (library == "dart:_compact_hash" && (name == "_set" || name == "_add"))
		return findHashedKeyInsertion(code, call, name == "_set");
	if (library == "dart:_internal" && name == "makeFixedListUnmodifiable")
		return findUnmodifiableList(code, call, contexts);
	if (library == "dart:async" && name == "_asyncComplete")
		return findCompletedFuture(code, call, contexts);
	if (library == "dart:core" && name == "_ExecuteMatch")
		return findHasMatch(code, call);
	if (library == "dart:core" && name == "_substringMatches")
		return findStartOrEndComparison(code, call);
	return nullptr;
}

std::unique_ptr<Operation> FindDatePartRead(const FunctionInstructions& code, const ListAccess& access, uint64_t statementAddr, SsaValue* element, std::set<uint64_t> instructionAddrs) {
	static constexpr const char* kPartNames[] = { "microsecond", "millisecond", "second", "minute", "hour", "day", "weekday", "month", "year" };
	ILInstr* definition = code.DefinitionOf(access.array);
	auto* call = definition != nullptr && definition->Kind() == ILInstr::Call ? static_cast<CallInstr*>(definition) : nullptr;
	const auto* callee = call != nullptr ? calledFunction(call) : nullptr;
	const auto index = access.index.constant;
	if (callee == nullptr || !callee->HasFunctionObject() || callee->Class().Library().url != "dart:core" || callee->Name() != "_parts"
		|| !index || *index < 0 || *index >= (int64_t)std::size(kPartNames))
		return nullptr;
	const auto date = readOfArgument(code, call, 0);
	instructionAddrs.insert(call->Start());
	if (const auto* load = access.check ? LengthLoadOf(code, access.check->length, access.list.LengthOffset()) : nullptr)
		instructionAddrs.insert(load->Start());
	if (!date || !code.IsOnlyUsedBy(access.array, instructionAddrs))
		return nullptr;
	return std::make_unique<PublicMemberUse>(code, statementAddr, element, date, kPartNames[*index], std::nullopt, instructionAddrs);
}
