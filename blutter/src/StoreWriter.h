#pragma once
#include "DartExpression.h"
#include "il.h"
#include <cstdint>
#include <optional>
#include <string>

class DartNames;
class FunctionContexts;
class FunctionInstructions;
class FunctionValues;
struct LateFinalAssignment;
struct SsaValue;

// Such as `this.member` and the value that a store sets it to.
struct FieldAssignment {
	DartText field;
	DartText value;
};

enum class CapturedVariableDeclarations { InBody, AboveClosures };

// Writes stores to fields, lists and captured variables, such as `this.isOpen = true`.
class StoreWriter {
public:
	StoreWriter(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names, FunctionValues& values, CapturedVariableDeclarations capturedVariableDeclarations)
		: code(code), contexts(contexts), names(names), values(values), capturedVariableDeclarations(capturedVariableDeclarations) {}

	std::optional<FieldAssignment> FieldStore(StoreFieldInstr* store, Consumed& consumed);
	// Returns whether the store sets a field that the class declares, other than a late one, of `this`.
	bool SetsOwnField(StoreFieldInstr* store);
	std::optional<DartText> ArrayStore(StoreArrayElementInstr* store, Consumed& consumed);
	std::optional<DartText> CreatedListStore(StoreArrayElementInstr* store, Consumed& consumed);
	// Returns a comment for a store that leaves a late field unset, empty when the field's declaration already says that it is late.
	std::optional<DartText> UnsetLateFieldComment(StoreFieldInstr* store, Consumed& consumed);
	// Returns for example ` /* late final _token */`, or nothing when the field's declaration already says so.
	std::string LateFinalComment(const LateFinalAssignment& assignment);
	std::optional<DartText> CapturedVariableStore(StoreFieldInstr* store, Consumed& consumed);
	// Returns the Dart of a store to a static field or top-level variable, such as `AppConfig.config = newMap`, when both the field and the value can be written.
	// Final fields are left out, because the code that initializes one also checks that it isn't set yet.
	std::optional<DartText> StaticFieldStore(StoreStaticFieldInstr* store, Consumed& consumed);
	std::optional<DartText> VariablesStartingAsNull(ILInstr* il) const;

private:
	const FunctionInstructions& code;
	FunctionContexts& contexts;
	const DartNames& names;
	FunctionValues& values;
	CapturedVariableDeclarations capturedVariableDeclarations;

	std::optional<DartText> storedValue(const StoreFieldInstr& store, Consumed& consumed);
	std::optional<DartText> storedValue(uint64_t storeAddr, A64::Register valReg, Consumed& consumed);
	bool mayBeTypedData(SsaValue* object);
};
