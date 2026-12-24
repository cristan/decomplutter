#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "FlutterClasses.h"
#include "VarValue.h"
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

	ObjectCreation(SsaValue* object, const FieldsConstructor& constructor, const VarValue* typeArguments, std::map<int32_t, FieldStore> storeOfField, std::optional<FlutterConstructorCall> flutterCall,
		const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(constructor.cls->Name())), constructor(constructor), typeArguments(typeArguments), storeOfField(std::move(storeOfField)),
		flutterCall(std::move(flutterCall)) {}

	// Fields that are null are left out, as the compiler doesn't store most of them: the allocation fills the object with null.
	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		DartText arguments;
		std::set<int32_t> passedFields;
		const auto addArgument = [&](const std::optional<std::string>& name, int32_t offset) {
			const auto value = fieldValue(offset, writeValue, consumed);
			if (!name || !value)
				return false;
			arguments += (arguments == "" ? "" : ", ") + *name + (name->empty() ? "" : ": ") + value->text;
			passedFields.insert(offset);
			return true;
		};
		if (flutterCall) {
			for (const auto& [name, offset] : flutterCall->arguments)
				if (!addArgument(name, offset))
					return std::nullopt;
		}
		else {
			for (const auto& [offset, store] : storeOfField)
				if (store.reg != A64::NULL_REG && !addArgument(constructor.cls->FieldParameterName(offset), offset))
					return std::nullopt;
		}
		const auto typesText = typeArguments != nullptr ? TypeArgumentsText(*typeArguments, constructor.cls->NumTypeParameters(), consumed, constructor.cls->FirstTypeParameterIndex()) : "";
		if (!typesText)
			return std::nullopt;
		const auto className = writeClassName(*constructor.cls, consumed);
		const auto calledConstructor = flutterCall ? className + *typesText + (flutterCall->constructorName.empty() ? "" : "." + flutterCall->constructorName) : constructor.WithTypeArguments(className, *typesText);
		return DartCall{ .text = calledConstructor + "(" + arguments + ")", .namedClass = constructor.cls,
			.fieldsConstructorCall = FieldsConstructorCall{ constructor.cls, std::move(passedFields) }, .createdType = className + *typesText };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		if (flutterCall) {
			for (const auto& argument : flutterCall->arguments)
				if (const auto store = storeOfField.find(argument.offset); store != storeOfField.end() && store->second.value != nullptr)
					values.push_back(store->second.value);
			return values;
		}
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
	std::optional<FlutterConstructorCall> flutterCall;

	std::optional<Expression> fieldValue(int32_t offset, const ValueWriter& writeValue, Consumed& consumed) const {
		const auto store = storeOfField.find(offset);
		if (store == storeOfField.end())
			return literal("null");
		if (store->second.reg != A64::Register::ZR)
			return writeValue(store->second.addr, store->second.reg, consumed);
		if (!constructor.cls->UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize))
			return literal("0");
		// The zero bits that the compiler stores in an unboxed field don't show whether its type is int or double.
		const auto* field = constructor.cls->FlutterField(offset);
		return field != nullptr ? std::optional(literal(field->type == "double" ? "0.0" : "0")) : std::nullopt;
	}
};

std::optional<FlutterConstructorCall> flutterCallOf(const FunctionInstructions& code, const DartClass& cls, const std::map<int32_t, ObjectCreation::FieldStore>& storeOfField,
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	std::map<int32_t, FieldValue> valueOfField;
	for (const auto& [offset, store] : storeOfField) {
		const auto* field = cls.FlutterField(offset);
		const bool isUnboxedDouble = field != nullptr && field->type == "double" && cls.UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize);
		const VarDouble zero(0);
		const VarInteger smiZero(0, dart::kSmiCid);
		const VarNull null;
		const VarValue* constant = store.reg == A64::NULL_REG ? &null : store.reg != A64::Register::ZR ? code.ConstantReadAt(store.addr, store.reg)
			: isUnboxedDouble ? static_cast<const VarValue*>(&zero) : &smiZero;
		valueOfField.emplace(offset, FieldValue{ flutterConstantText(constant, fieldsConstructorOfClassId), store.value });
	}
	return flutterConstructorCall(cls, valueOfField, false);
}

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
	auto flutterCall = flutterCallOf(code, *constructor->second.cls, storeOfField, fieldsConstructorOfClassId);
	return std::make_unique<ObjectCreation>(initialized->object, constructor->second, typeArguments, std::move(storeOfField), std::move(flutterCall), initialized->instructionAddrs);
}

SsaValue* ConstructedObject(const FunctionInstructions& code, CallInstr* call) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return nullptr;
	auto* fn = static_cast<DartFunction*>(call->GetFunction());
	if (fn->Ptr() == dart::Function::null() || !dart::Function::Handle(fn->Ptr()).IsGenerativeConstructor())
		return nullptr;
	SsaValue* object = code.ArgumentIn(call, A64::Register::R1);
	ILInstr* allocation = object != nullptr ? code.DefinitionOf(object) : nullptr;
	if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != fn->Class().Id())
		return nullptr;
	return object;
}
