#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "TypeArguments.h"
#include "DartClass.h"
#include "il.h"
#include <algorithm>

namespace {

struct ListLength {
	std::optional<int64_t> constant;
	A64::Register reg;
	// Null for a constant.
	SsaValue* value;
};

// The creation of a list with a fixed length, such as `Float64List(16)` or `List<Object?>.filled(8, null)`.
class ListCreation : public Operation {
public:
	ListCreation(CallInstr* call, SsaValue* list, const DartClass& cls, std::optional<PassedTypeArguments> typeArguments, const ListLength& length)
		: Operation({ call->Start() }, call->Start(), list, newObjectName(cls.Name())), cls(cls), typeArguments(std::move(typeArguments)), length(length) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto lengthText = length.constant ? std::optional(literal(std::to_string(*length.constant))) : writeValue(StatementAddr(), length.reg, consumed);
		const auto typesText = typeArguments ? typeArguments->WriteForNewObject(writeValue, writeClassName, consumed) : "";
		if (!lengthText || !typesText)
			return std::nullopt;
		const auto type = writeClassName(cls, consumed) + *typesText;
		return DartCall{ .text = type + (typeArguments ? ".filled(" + lengthText->text + ", null)" : "(" + lengthText->text + ")"), .namedClass = &cls, .createdType = type };
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments ? typeArguments->ReadValues() : std::vector<SsaValue*>{};
		if (length.value != nullptr)
			values.push_back(length.value);
		return values;
	}

private:
	const DartClass& cls;
	// Has no value for typed data.
	std::optional<PassedTypeArguments> typeArguments;
	ListLength length;
};

std::optional<ListLength> lengthPassedIn(const FunctionInstructions& code, const CallInstr* call, A64::Register reg) {
	SsaValue* object = code.ValueReadAt(call->Start(), reg);
	if (object == nullptr)
		return std::nullopt;
	if (const auto immediate = Immediate(code.LoadedConstant(object)))
		return ListLength{ *immediate >> dart::kSmiTagSize, reg, nullptr };
	return ListLength{ std::nullopt, reg, object };
}

bool canHoldNull(const VarValue* typeArguments) {
	if (typeArguments == nullptr)
		return false;
	return typeArguments->RawTypeId() == dart::kNullCid
		|| (typeArguments->RawTypeId() == dart::kTypeArgumentsCid && static_cast<const VarTypeArgument*>(typeArguments)->typeArgs.At(0).IsNullable());
}

// Returns whether the list only passes the parts of a map literal or string interpolation.
bool holdsPartsOfLiteral(const FunctionInstructions& code, const SsaValue* list) {
	return std::ranges::any_of(code.Reaching().stackArgumentAtCall, [&](const auto& argument) {
		const auto& [callAndSlot, store] = argument;
		ILInstr* call = code.InstructionAt(callAndSlot.first);
		return (IsCallTo(call, kMapFromLiteral) || IsCallTo(call, kInterpolate)) && code.ValueReadAt(store.first, A64::Register::Value(store.second)) == list;
	});
}

}  // namespace

std::unique_ptr<Operation> FindListCreation(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	const auto classId = classIdOfListCreatedBy(call);
	const bool isTypedData = dart::IsTypedDataClassId(classId);
	const auto privateClass = isTypedData || classId == dart::kArrayCid ? fieldsConstructorOfClassId.find((uint32_t)classId) : fieldsConstructorOfClassId.end();
	if (privateClass == fieldsConstructorOfClassId.end())
		return nullptr;
	const auto types = privateClass->second.cls->TypesOfObjects();
	const auto publicClass = std::ranges::find_if(types, [&](const DartClass* type) { return "_" + type->Name() == privateClass->second.cls->Name(); });
	auto typeArguments = isTypedData ? std::nullopt : std::optional(PassedTypeArguments(code, contexts, { (uint64_t)call->Start(), A64::Register::R1 }, 0, 1));
	const auto length = lengthPassedIn(code, call, isTypedData ? A64::Register::R4 : A64::Register::R2);
	if (publicClass == types.end() || !length || (typeArguments && !canHoldNull(typeArguments->ConstantSource())))
		return nullptr;
	SsaValue* list = code.ResultOfCallAt(call->Start());
	if (holdsPartsOfLiteral(code, list))
		return nullptr;
	return std::make_unique<ListCreation>(call, list, **publicClass, std::move(typeArguments), *length);
}
