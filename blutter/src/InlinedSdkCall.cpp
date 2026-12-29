#include "pch.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "VarValue.h"
#include "il.h"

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

}  // namespace

std::unique_ptr<Operation> FindInlinedSdkCall(const FunctionInstructions& code, CallInstr* call) {
	const auto* callee = calledFunction(call);
	if (callee == nullptr || !callee->HasFunctionObject())
		return nullptr;
	const auto& library = callee->Class().Library().url;
	const auto name = callee->Name();
	if (library == "dart:_compact_hash" && (name == "_set" || name == "_add"))
		return findHashedKeyInsertion(code, call, name == "_set");
	return nullptr;
}
