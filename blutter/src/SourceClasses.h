#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class DartClass;
struct FieldsConstructor;
struct VarValue;

// A class that Flutter or the Dart SDK declares. Equal constants have equal texts, such as `BorderStyle.solid`, and unknown ones an empty text.
struct SourceClass {
	struct Field {
		std::string name;
		std::string type;
		// Whether every constructor sets it to something other than null.
		bool alwaysHoldsObject;
		// The getter that only returns the field, if any, such as `widget` for the field `_widget` of State.
		std::string getter;
		// Whether that getter returns the field with a null check, such as `T get widget => _widget!;`.
		bool getterChecksNull;
		// The app's class for the type, or null when it has none or the type isn't a class of Flutter or the Dart SDK.
		const DartClass* cls = nullptr;
	};
	struct MethodParameter {
		std::string name;
		std::string type;
		// Whether the source declaration uses a named parameter.  The old
		// cache format omitted these flags and is read as an unknown optional
		// positional parameter for compatibility.
		bool isNamed = false;
		bool isRequired = false;
	};
	struct Method {
		bool isStatic;
		bool isGeneric = false;
		// Whether it has no type parameters, and no parameters that are optional or named.
		bool hasFixedParameters;
		std::string returnType;
		int usedRequiredParameterCount;
		int usedParameterCount;
		std::vector<MethodParameter> parameters;
		// The same for the return type.
		const DartClass* returnedClass = nullptr;
	};
	struct Parameter {
		std::string name;
		bool isNamed;
		bool isRequired;
		std::string defaultValue;
	};
	struct Constructor {
		std::string name;
		bool isConst;
		// Whether it stands for the calls that pass only these parameters, such as `Duration(microseconds: n)`, whose field also depends on the other parameters.
		bool hasOnlySomeParameters;
		std::vector<Parameter> parameters;
		// What each field of the object gets, those of the superclass first: a constant or, after `argument `, the name of a parameter.
		std::vector<std::string> fieldValues;
	};
	std::vector<Field> fields;
	// The methods, getters, setters and constructors, by their name, which ends in `=` for a setter.
	std::map<std::string, Method> methods;
	// The library of each name in the types above, which is empty for one that isn't a class of Flutter or the Dart SDK.
	std::map<std::string, std::string> libraryOfType;
	std::vector<Constructor> constructors;
};

// Reads the file that source_classes.py writes. The key is the library and name of a class.
std::map<std::pair<std::string, std::string>, SourceClass> readSourceClasses(const std::filesystem::path& path);

// Reads the names in each library's source from the file that source_classes.py writes. The key is the URL of the library.
std::unordered_map<std::string, std::unordered_set<std::string>> readSourceNames(const std::filesystem::path& path);

struct FieldValue {
	// Empty when the value isn't a known constant.
	std::string constantText;
	// Equal for two fields that hold the same value.
	const void* identity;

	bool Equals(const FieldValue& other) const { return constantText.empty() ? identity != nullptr && identity == other.identity : constantText == other.constantText; }
};

std::string sourceConstantText(const dart::Object& value, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);
std::string sourceConstantText(const VarValue* value, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);
std::map<int32_t, FieldValue> fieldValuesOf(const dart::Instance& instance, const DartClass& cls, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);

struct SourceConstructorCall {
	struct Argument {
		// Empty for a positional argument.
		std::string name;
		int32_t offset;
	};
	std::string constructorName;
	std::vector<Argument> arguments;
	// Whether the constructor gives every field its value.
	bool isExact = true;
};

// Has `field_c: value` for a field that no parameter is known to set.
// Returns nothing when no constructor fits the values.
std::optional<SourceConstructorCall> sourceConstructorCall(const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField, bool isConstant);
