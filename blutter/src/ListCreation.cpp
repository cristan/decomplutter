#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartClass.h"
#include "il.h"
#include <algorithm>

namespace {

struct ListLength {
	std::optional<int64_t> constant;
	uint64_t readAddr;
	A64::Register reg;
	// Null for a constant.
	SsaValue* value;
	// Whether the instruction that reads the length turns it into a Smi.
	bool isMadeSmi;
};

// The creation of a list with a fixed length, such as `Float64List(16)` or `List<Object?>.filled(8, null)`.
class ListCreation : public Operation {
public:
	ListCreation(CallInstr* call, SsaValue* list, const DartClass& cls, const VarValue* typeArguments, const ListLength& length)
		: Operation({ call->Start() }, call->Start(), list, newObjectName(cls.Name())), cls(cls), typeArguments(typeArguments), length(length) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto lengthText = length.constant ? std::optional(literal(std::to_string(*length.constant))) : writeValue(length.readAddr, length.reg, consumed);
		const auto typesText = typeArguments != nullptr ? TypeArgumentsText(*typeArguments, 1, writeClassName, consumed) : "";
		if (!lengthText || !typesText)
			return std::nullopt;
		if (length.isMadeSmi)
			consumed.instructions.insert(length.readAddr);
		const auto type = writeClassName(cls, consumed) + *typesText;
		return DartCall{ .text = type + (typeArguments != nullptr ? ".filled(" + lengthText->text + ", null)" : "(" + lengthText->text + ")"), .namedClass = &cls, .createdType = type };
	}

	std::vector<SsaValue*> ReadValues() const override { return length.value != nullptr ? std::vector{ length.value } : std::vector<SsaValue*>{}; }

private:
	const DartClass& cls;
	// Null for typed data.
	const VarValue* typeArguments;
	ListLength length;
};

std::optional<ListLength> lengthPassedIn(const FunctionInstructions& code, const CallInstr* call, A64::Register reg) {
	SsaValue* object = code.ValueReadAt(call->Start(), reg);
	if (object == nullptr)
		return std::nullopt;
	if (const auto immediate = Immediate(code.LoadedConstant(object)))
		return ListLength{ *immediate >> dart::kSmiTagSize, call->Start(), reg, nullptr, false };
	const auto* shift = object->kind == SsaValue::Def ? code.InstructionOfKindAt<BinaryOpInstr>(object->defAddr, ILInstr::BinaryOp) : nullptr;
	SsaValue* number = shift != nullptr && shift->op == BinaryOpInstr::Op::Shl && shift->rhs.kind == CompareInstr::Operand::Imm && shift->rhs.imm == dart::kSmiTagSize ? code.ValueReadAt(shift->Start(), shift->lhs.reg) : nullptr;
	return number != nullptr ? ListLength{ std::nullopt, shift->Start(), shift->lhs.reg, number, true } : ListLength{ std::nullopt, call->Start(), reg, object, false };
}

bool canHoldNull(const VarValue& typeArguments) {
	if (typeArguments.RawTypeId() == dart::kNullCid)
		return true;
	return typeArguments.RawTypeId() == dart::kTypeArgumentsCid && static_cast<const VarTypeArgument&>(typeArguments).typeArgs.At(0).IsNullable();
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

std::unique_ptr<Operation> FindListCreation(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	const auto classId = classIdOfListCreatedBy(call);
	const bool isTypedData = dart::IsTypedDataClassId(classId);
	const auto privateClass = isTypedData || classId == dart::kArrayCid ? fieldsConstructorOfClassId.find((uint32_t)classId) : fieldsConstructorOfClassId.end();
	if (privateClass == fieldsConstructorOfClassId.end())
		return nullptr;
	const auto types = privateClass->second.cls->TypesOfObjects();
	const auto publicClass = std::ranges::find_if(types, [&](const DartClass* type) { return "_" + type->Name() == privateClass->second.cls->Name(); });
	const auto* typeArguments = isTypedData ? nullptr : code.ConstantReadAt(call->Start(), A64::Register::R1);
	const auto length = lengthPassedIn(code, call, isTypedData ? A64::Register::R4 : A64::Register::R2);
	if (publicClass == types.end() || !length || (!isTypedData && (typeArguments == nullptr || !canHoldNull(*typeArguments))))
		return nullptr;
	SsaValue* list = code.ResultOfCallAt(call->Start());
	if (holdsPartsOfLiteral(code, list))
		return nullptr;
	return std::make_unique<ListCreation>(call, list, **publicClass, typeArguments, *length);
}
