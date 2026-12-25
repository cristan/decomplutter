#pragma once
#include "DartCode.h"
#include "DartEmitter.h"
#include "DartExpression.h"
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class DartApp;
class DartLibrary;
struct VarValue;

// What the FieldsConstructors and fields of the classes of dart/ are written from.
struct ClassesWithFields {
	// For each class, the fields that each call of its FieldsConstructor passes.
	std::unordered_map<const DartClass*, std::vector<std::set<int32_t>>> constructorCallsOfClass;
	std::set<FieldAccessor> fieldAccessors;
	std::set<FieldValueClass> fieldValueClasses;
	std::unordered_set<const DartClass*> declaredClasses;
	// The superclass of each class whose header has it after `extends`.
	std::unordered_map<const DartClass*, DartClass*> superclassOfClass;
	// The classes of declaredClasses that another of them extends.
	std::unordered_set<const DartClass*> declaredSuperclasses;
	DartTypeDb& typeDb;

	// Returns the superclass that the class's header names, or null when dart/ doesn't declare it.
	DartClass* DeclaredSuperclass(const DartClass& dartCls) const {
		const auto superclass = superclassOfClass.find(&dartCls);
		return superclass != superclassOfClass.end() && declaredClasses.contains(superclass->second) ? superclass->second : nullptr;
	}
	const std::vector<std::set<int32_t>>& ConstructorCalls(const DartClass& dartCls) const {
		static const std::vector<std::set<int32_t>> none;
		const auto calls = constructorCallsOfClass.find(&dartCls);
		return calls != constructorCallsOfClass.end() ? calls->second : none;
	}
};

std::string dartFieldComment(const dart::Field& field);
DartCode typeOfConstantValues(const DartField& dartField);
#ifndef NO_CODE_ANALYSIS
std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructors(const std::vector<DartLibrary*>& libs, bool isObfuscated);
#endif
void moveInheritedFields(DartClass& dartCls, const ClassesWithFields& classes);
bool hasUnnamedFieldsConstructor(DartClass& dartCls);
// Returns the object or small int that a constant object holds in a field other than an unboxed int or double.
dart::ObjectPtr constantFieldValue(const dart::Instance& obj, int32_t offset, uintptr_t heapBase);
std::optional<std::string> constantFieldText(const dart::Instance& obj, int32_t offset, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ClassNameWriter& writeClassName, Consumed& consumed);
// Returns the Dart of an enum value, a type or a constant object, list, map, set, or record, such as `const EdgeInsets.all(8.0)`.
std::optional<Expression> ConstantExpression(const VarValue& constant, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ClassNameWriter& writeClassName, Consumed& consumed);
std::vector<DartCode> dartFieldDeclarations(DartClass& dartCls, const std::vector<dart::FieldPtr>& initializedFields, const ClassesWithFields& classes);
