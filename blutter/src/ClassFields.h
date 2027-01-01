#pragma once
#include "DartCode.h"
#include "DartEmitter.h"
#include "DartExpression.h"
#include <functional>
#include <map>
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
	struct ConstructorCall {
		std::set<int32_t> passedFields;
		bool isInComment;
		std::optional<SuperArguments> superArguments = {};
	};
	std::unordered_map<const DartClass*, std::vector<ConstructorCall>> constructorCallsOfClass;
	std::set<FieldAccessor> fieldAccessors;
	std::set<FieldValueClass> fieldValueClasses;
	std::unordered_set<const DartClass*> declaredClasses;
	// The superclass of each class whose header has it after `extends`.
	std::unordered_map<const DartClass*, DartClass*> superclassOfClass;
	// The classes of declaredClasses that another of them extends.
	std::unordered_set<const DartClass*> declaredSuperclasses;
	// Includes those of the constant objects, which the compiler created.
	std::unordered_set<const DartClass*> classesWithInlinedConstructor;
	DartTypeDb& typeDb;
	bool isObfuscated;

	// Returns the superclass that the class's header names, or null when dart/ doesn't declare it.
	DartClass* DeclaredSuperclass(const DartClass& dartCls) const {
		const auto superclass = superclassOfClass.find(&dartCls);
		return superclass != superclassOfClass.end() && declaredClasses.contains(superclass->second) ? superclass->second : nullptr;
	}
	const std::vector<ConstructorCall>& ConstructorCalls(const DartClass& dartCls) const {
		static const std::vector<ConstructorCall> none;
		const auto calls = constructorCallsOfClass.find(&dartCls);
		return calls != constructorCallsOfClass.end() ? calls->second : none;
	}
};

struct ConstantNameWriters {
	ClassNameWriter className;
	// Empty for default values and fields of enum values, where tear-offs aren't written yet.
	std::function<std::optional<Expression>(const VarValue* tearOff, Consumed& consumed)> tearOff;
};

std::string dartFieldComment(const dart::Field& field);
DartCode typeOfConstantValues(const DartField& dartField);
std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructors(const std::vector<DartLibrary*>& libs);
void moveInheritedFields(DartClass& dartCls, const ClassesWithFields& classes);
bool hasUnnamedFieldsConstructor(DartClass& dartCls);
// Returns whether dart/ declares the class's own field at the offset as final.
bool isDeclaredFinal(DartClass& dartCls, int32_t offset);
// Returns the object or small int that a constant object holds in a field other than an unboxed int or double.
dart::ObjectPtr constantFieldValue(const dart::Instance& obj, int32_t offset, uintptr_t heapBase);
std::optional<std::string> constantFieldText(const dart::Instance& obj, int32_t offset, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed);
// Returns the Dart of an enum value, a type or a constant object, list, map, set or record, such as `const EdgeInsets.all(8.0)`.
std::optional<Expression> ConstantExpression(const VarValue& constant, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed);
// Returns the constructors that create an object of the class and that the app kept as a function.
std::vector<DartFunction*> generativeConstructors(DartClass& dartCls);
// Returns the Dart of the value that every constructor of the class sets a field to, by the field's offset.
std::map<int32_t, std::string> fieldValuesOfAllConstructors(DartClass& dartCls, const std::vector<FieldsOfConstructor>& constructors, const ClassesWithFields& classes);
struct FieldDeclaration {
	DartCode code;
	// Of the instance field that the code declares or gives other libraries access to.
	std::optional<int32_t> offset;
};
std::vector<FieldDeclaration> dartFieldDeclarations(DartClass& dartCls, const std::vector<dart::FieldPtr>& initializedFields, const std::map<int32_t, std::string>& valueOfField, const ClassesWithFields& classes, std::set<int32_t>& nonNullableFields);
