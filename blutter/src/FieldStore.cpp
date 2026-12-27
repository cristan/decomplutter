#include "pch.h"
#include "FieldStore.h"
#include "DartClass.h"
#include "FunctionInstructions.h"
#include "VarValue.h"

// The zero bits don't show whether the field's type is int or double.
std::string zeroInUnboxedField(const DartClass* cls, int32_t offset) {
	const auto type = cls != nullptr ? cls->TypeOfUnboxedField(offset) : std::nullopt;
	return !type ? "0 /* or 0.0 */" : type == DartClass::UnboxedType::Double ? "0.0" : "0";
}

std::optional<Expression> storedValue(const DartClass& cls, int32_t offset, const FieldStore& store, const ValueWriter& writeValue, Consumed& consumed) {
	if (store.constantInt)
		return literal(std::to_string(*store.constantInt));
	if (store.reg != A64::Register::ZR)
		return writeValue(store.addr, store.reg, consumed);
	return literal(cls.UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize) ? zeroInUnboxedField(&cls, offset) : "0");
}

std::map<int32_t, FieldValue> fieldValuesOf(const FunctionInstructions& code, const DartClass& cls, const std::map<int32_t, FieldStore>& storeOfField,
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	std::map<int32_t, FieldValue> valueOfField;
	for (const auto& [offset, store] : storeOfField) {
		const bool isUnboxedDouble = cls.UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize) && cls.TypeOfUnboxedField(offset) == DartClass::UnboxedType::Double;
		const VarDouble zero(0);
		const VarInteger smiZero(0, dart::kSmiCid);
		const VarNull null;
		const VarInteger constantInt(store.constantInt.value_or(0), VarValue::NativeInt);
		const VarValue* constant = store.constantInt ? &constantInt : store.reg == A64::NULL_REG ? &null : store.reg != A64::Register::ZR ? code.ConstantReadAt(store.addr, store.reg)
			: isUnboxedDouble ? static_cast<const VarValue*>(&zero) : &smiZero;
		valueOfField.emplace(offset, FieldValue{ sourceConstantText(constant, fieldsConstructorOfClassId), store.value });
	}
	return valueOfField;
}
