#pragma once
#include <set>
#include <string>
#include "DartTypes.h"
#include "ProcessResults.h"

class DartClass;

// Set in the place of a static field in the table of shared fields, which counts from 0 like the other table.
constexpr uint32_t kSharedFieldTable = 0x80000000;

class DartField
{
public:
	DartField(const DartClass& cls, dart::FieldPtr ptr);
	DartField(const DartClass& cls, uint32_t offset, DartAbstractType* type);
	// A static field that the app kept no Field object of, only its place in the static field table and its initial value.
	DartField(const DartClass& cls, uint32_t offset, std::string name, std::string initialValue, bool holdsDouble);
	DartField() = delete;
	DartField(const DartField&) = delete;
	DartField(DartField&&) = delete;
	DartField& operator=(const DartField&) = delete;

	void Print(std::ostream& of) const;
	// Returns the name that other libraries use: for a private field of a library dart/ writes, that of its accessor, like `state` for `_state`.
	std::string NameInOtherLibraries() const;

	dart::FieldPtr Ptr() const { return ptr; }
	const std::string& Name() const { return name; }
	std::string NameInExtension() const { return name.substr(name.find('.') + 1); }
	uint32_t Offset() const { return offset; }
	uint32_t TablePlace() const { return is_shared ? offset | kSharedFieldTable : offset; }
	bool IsStatic() const { return is_static; }
	bool IsLate() const { return is_late; }
	bool IsFinal() const { return is_final; }

	// The Dart of the value that a static field without a Field object starts with.
	const std::string& InitialValue() const { return initialValue; }
	bool HoldsDouble() const { return holdsDouble; }
	void SetHoldsDouble() { holdsDouble = true; }

	// The types of the values that constant objects hold in the field.
	const std::set<DartAbstractType*>& ValueTypes() const { return valueTypes; }
	void AddValueType(DartAbstractType* valueType) { valueTypes.insert(valueType); }

	// The class of the declared type, or null when that is unknown or isn't a class, such as a function type.
	const DartClass* DeclaredClass() const { return declaredClass; }
	void SetDeclaredClass(const DartClass* dartCls) { declaredClass = dartCls; }

	const DartClass& cls;

private:
	const DartClass* declaredClass = nullptr;
	DartAbstractType* type;
	std::set<DartAbstractType*> valueTypes;
	dart::FieldPtr ptr;
	dart::AbstractTypePtr typePtr;
	std::string typeName;
	std::string name;
	std::string initialValue;
	bool holdsDouble = false;
	uint32_t offset;
	bool is_static;
	bool is_late;
	bool is_final;
	bool is_const;
	bool is_shared = false;
	//bool is_covariant;
	MadeInFirstProcess madeInFirstProcess;
};

