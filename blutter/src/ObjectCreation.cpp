#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "il.h"
#include <ranges>

namespace {

// An object the function creates, written as a call of its FieldsConstructor: the call that allocates it, and the stores that set its fields.
// The object is complete after its last store, and nothing uses it before.
class ObjectCreation : public Operation {
public:
	struct FieldStore {
		uint64_t addr;
		A64::Register reg;
		// Null when the SSA doesn't track the register.
		SsaValue* value;
	};

	ObjectCreation(SsaValue* object, const FieldsConstructor& constructor, const VarValue* typeArguments, std::map<int32_t, FieldStore> storeOfField, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(constructor.cls->Name())), constructor(constructor), typeArguments(typeArguments), storeOfField(std::move(storeOfField)) {}

	// Fields that are null are left out, as the compiler doesn't store most of them: the allocation fills the object with null.
	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		DartText arguments;
		std::set<int32_t> passedFields;
		for (const auto& [offset, store] : storeOfField) {
			if (store.reg == A64::NULL_REG)
				continue;
			const auto name = constructor.cls->FieldParameterName(offset);
			// The zero bits that the compiler stores in an unboxed field don't show whether its type is int or double.
			const bool isUnboxed = constructor.cls->UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize);
			const auto value = store.reg == A64::Register::ZR ? (isUnboxed ? std::nullopt : std::optional(literal("0")))
				: writeValue(store.addr, store.reg, consumed);
			if (!name || !value)
				return std::nullopt;
			arguments += (arguments == "" ? "" : ", ") + *name + ": " + value->text;
			passedFields.insert(offset);
		}
		const auto typesText = typeArguments != nullptr ? TypeArgumentsText(*typeArguments, constructor.cls->NumTypeParameters(), consumed) : "";
		if (!typesText)
			return std::nullopt;
		const auto className = writeClassName(*constructor.cls, consumed);
		return DartCall{ .text = constructor.WithTypeArguments(className, *typesText) + "(" + arguments + ")", .namedClass = constructor.cls,
			.fieldsConstructorCall = FieldsConstructorCall{ constructor.cls, std::move(passedFields) }, .createdType = className + *typesText };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		for (const auto& store : std::views::values(storeOfField))
			if (store.value != nullptr)
				values.push_back(store.value);
		return values;
	}

private:
	const FieldsConstructor& constructor;
	// Null when the class isn't generic.
	const VarValue* typeArguments;
	// The stores that set the fields, by the fields' offsets.
	std::map<int32_t, FieldStore> storeOfField;
};

}  // namespace

std::unique_ptr<Operation> FindObjectCreation(const FunctionInstructions& code, ILInstr* il, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	const auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	const auto constructor = callee != nullptr ? fieldsConstructorOfClassId.find(callee->ReturnType()) : fieldsConstructorOfClassId.end();
	if (constructor == fieldsConstructorOfClassId.end())
		return nullptr;
	const bool isGeneric = constructor->second.cls->NumTypeParameters() != 0;
	const auto* typeArguments = isGeneric ? code.ConstantReadAt(il->Start(), A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg }) : nullptr;
	if (isGeneric && typeArguments == nullptr)
		return nullptr;
	const auto initialized = code.ObjectAllocatedBy(static_cast<CallInstr*>(il));
	if (!initialized)
		return nullptr;
	std::map<int32_t, ObjectCreation::FieldStore> storeOfField;
	for (const auto& [offset, store] : initialized->storeOfField) {
		// The sentinel marks a late field that the constructor leaves unset, which the source doesn't pass.
		if (const auto* constant = code.ConstantReadAt(store->Start(), store->valReg); constant != nullptr && constant->RawTypeId() == dart::kSentinelCid)
			continue;
		storeOfField[offset] = { store->Start(), store->valReg, code.ValueReadAt(store->Start(), store->valReg) };
	}
	return std::make_unique<ObjectCreation>(initialized->object, constructor->second, typeArguments, std::move(storeOfField), initialized->instructionAddrs);
}

SsaValue* ConstructedObject(const FunctionInstructions& code, CallInstr* call) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return nullptr;
	auto* fn = static_cast<DartFunction*>(call->GetFunction());
	if (fn->Ptr() == dart::Function::null() || !dart::Function::Handle(fn->Ptr()).IsGenerativeConstructor())
		return nullptr;
	SsaValue* object = code.ArgumentIn(call, A64::Register::R1);
	ILInstr* allocation = object != nullptr && object->kind == SsaValue::Def ? code.InstructionAt(object->defAddr) : nullptr;
	if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != fn->Class().Id())
		return nullptr;
	return object;
}
