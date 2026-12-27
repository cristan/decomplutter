#pragma once
#include "Operation.h"
#include "SourceClasses.h"
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>

class DartClass;
class FunctionInstructions;
struct SsaValue;

struct FieldStore {
	uint64_t addr;
	A64::Register reg;
	// Null when the SSA doesn't track the register.
	SsaValue* value;
	std::optional<int64_t> constantInt;
};

// The class is null when it isn't known.
std::string zeroInUnboxedField(const DartClass* cls, int32_t offset);
std::optional<Expression> storedValue(const DartClass& cls, int32_t offset, const FieldStore& store, const ValueWriter& writeValue, Consumed& consumed);
std::map<int32_t, FieldValue> fieldValuesOf(const FunctionInstructions& code, const DartClass& cls, const std::map<int32_t, FieldStore>& storeOfField,
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);
