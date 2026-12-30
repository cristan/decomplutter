#include "pch.h"
#include "FunctionCode.h"
#include "DartFunction.h"
#include <array>
#include <tuple>
#include <variant>

// Lists every member of a struct: leaving one out doesn't compile.
#define MEMBERS_OF(Struct, ...) static auto membersOf(Struct& value) { auto& [__VA_ARGS__] = value; return std::tie(__VA_ARGS__); }
MEMBERS_OF(CalledMember, type, name)
MEMBERS_OF(CreatedClosure, closure, creationNumber)
MEMBERS_OF(DartCode, text, namedClasses, namedFunctions, namedTopLevelVariables, deferredImports, prefixedLibraries, usesMathLibrary)
MEMBERS_OF(DecompiledBody, statements, argNumbers, namedClasses, namedFunctions, namedTopLevelVariables, deferredImports, prefixedLibraries, usesMathLibrary, fieldAccessors, fieldValueClasses, aliasedClasses, capturingClosures, fieldsOfConstructor, initializers)
MEMBERS_OF(DeferredImport, prefix, library)
MEMBERS_OF(EmitterStats, outcomes, unwrittenKinds)
MEMBERS_OF(FieldAccessor, field, isSetter)
MEMBERS_OF(FieldsConstructorCall, cls, passedFields, superArguments)
MEMBERS_OF(FieldValueClass, cls, offset, valueClass, isComparedWithNull)
MEMBERS_OF(FieldReadOnType, type, offset)
MEMBERS_OF(FieldParameter, argNumber, offset, text)
MEMBERS_OF(FieldInitializer, offset, text, isFinal)
MEMBERS_OF(InitializerList, fields, superCall, replacedStatementCount, statementsOfBody)
MEMBERS_OF(FieldsOfConstructor, parameters, fixedValues, assignedOffsets, initializerList)
MEMBERS_OF(FixedFieldValue, offset, text, dependsOnOrder, statementIndexes)
MEMBERS_OF(LostMethod, functionWithItsCode, receiverClass)
MEMBERS_OF(FunctionCode, dartFn, creationNumber, name, asmComments, classesAliasedInComments, staticFieldsInComments, addrsOfFunctionsToAdd, privateFunctionsOfOtherLibraries, declaration, declarationWithoutReturnType, decompiledBody, declarationsAboveClosures, fieldsConstructorCalls, classesWithInlinedConstructor, calledMembers, fieldsReadOnTypes, fieldsOfThis, lostMethods, offsetsOfUnknownMethods, stats, closures)
MEMBERS_OF(Parameter, type, name, defaultValueSuffix, isRequired, isNamed)
static auto membersOf(FunctionDeclaration& value) { return std::tie(static_cast<DartCode&>(value), value.returnType, value.typeParameters, value.parameters); }
MEMBERS_OF(SuperArguments, constructor, positionalCount, names)

std::map<CreatedClosure, std::string> FunctionCode::NameOfClosure() const {
	std::map<CreatedClosure, std::string> nameOfClosure;
	for (const auto& closure : closures)
		if (!closure.name.empty())
			nameOfClosure.emplace(CreatedClosure{ closure.dartFn, closure.creationNumber }, closure.name);
	return nameOfClosure;
}

// The pointers are to objects that have a MadeInFirstProcess.
template <typename Value>
constexpr bool hasSameBytesInEachProcess = std::is_arithmetic_v<Value> || std::is_enum_v<Value>
	|| std::is_same_v<Value, const DartClass*> || std::is_same_v<Value, const DartField*> || std::is_same_v<Value, const DartFnBase*> || std::is_same_v<Value, const DartLibrary*> || std::is_same_v<Value, DartFunction*> || std::is_same_v<Value, const DartFunction*>;

void FunctionCodeBytes::Add(FunctionCode code) {
	readOrWrite(code);
}

FunctionCode FunctionCodeBytes::Next() {
	FunctionCode code;
	readOrWrite(code);
	return code;
}

void FunctionCodeBytes::readOrWriteBytes(void* value, size_t size) {
	if (isReading)
		bytes.copy(static_cast<char*>(value), size, position);
	else
		bytes.append(static_cast<const char*>(value), size);
	position += size;
}

template <typename Value>
void FunctionCodeBytes::readOrWrite(Value& value) {
	if constexpr (hasSameBytesInEachProcess<Value>)
		readOrWriteBytes(&value, sizeof(value));
	else if constexpr (std::is_same_v<Value, std::string>) {
		auto size = value.size();
		readOrWrite(size);
		value.resize(size);
		readOrWriteBytes(value.data(), size);
	}
	else if constexpr (std::is_same_v<Value, DartText::Piece>) {
		auto kind = value.index();
		readOrWrite(kind);
		if (isReading)
			value = std::array<Value, std::variant_size_v<Value>>{ std::string(), CreatedClosure(), UnknownPart() }[kind];
		std::visit([&](auto& piece) { readOrWrite(piece); }, value);
	}
	else if constexpr (requires { value.has_value(); }) {
		bool hasValue = value.has_value();
		readOrWrite(hasValue);
		if (isReading && hasValue)
			value.emplace();
		if (hasValue)
			readOrWrite(*value);
	}
	else if constexpr (requires { value.begin(); }) {
		auto size = value.size();
		readOrWrite(size);
		if (isReading)
			for (; size > 0; --size) {
				typename Value::value_type item{};
				readOrWrite(item);
				value.insert(value.end(), std::move(item));
			}
		else
			for (auto item : value)
				readOrWrite(item);
	}
	else
		std::apply([&](auto&... members) { (readOrWrite(members), ...); }, membersOf(value));
}
