#include "pch.h"
#include "FieldStore.h"
#include "DartClass.h"
#include "FunctionInstructions.h"
#include "VarValue.h"

std::optional<Expression> storedValue(const DartClass& cls, int32_t offset, const FieldStore& store, const ValueWriter& writeValue, Consumed& consumed) {
	if (store.constantInt)
		return literal(std::to_string(*store.constantInt));
	if (store.reg != A64::Register::ZR)
		return writeValue(store.addr, store.reg, consumed);
	if (!cls.UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize))
		return literal("0");
	// The zero bits that the compiler stores in an unboxed field don't show whether its type is int or double.
	const auto type = cls.TypeOfUnboxedField(offset);
	return type ? std::optional(literal(type == DartClass::UnboxedType::Double ? "0.0" : "0")) : std::nullopt;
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
