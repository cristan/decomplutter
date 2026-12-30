#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

class DartClass;
namespace source { class DartSource; }
struct FieldsConstructor;
struct VarValue;

// A class that Flutter or the Dart SDK declares. Equal constants have equal texts, such as `BorderStyle.solid`, and unknown ones an empty text.
struct SourceClass {
	// A field or parameter.
	struct Variable {
		std::string name;
		std::string type;
		// Whether it never holds null.
		bool alwaysHoldsObject;
		// Whether its type is a function type, such as `VoidCallback?`.
		bool holdsFunction;
		// The app's class for the type, or null when it has none or the type isn't a class of Flutter or the Dart SDK.
		const DartClass* cls = nullptr;
		// Whether its type is a class that the app doesn't have. Always false in obfuscated apps, whose class names don't show it.
		bool isOfMissingClass = false;

		bool MayHoldObjectOf(const DartClass& valueClass) const;
		// A value of the type can be an object of a subtype.
		bool MayHoldValueOf(const DartClass& type) const;
	};
	// A getter that only returns a field, such as State's `widget` for its field `_widget`.
	struct Getter {
		std::string name;
		// Whether it returns the field with a null check, such as `T get widget => _widget!;`.
		bool checksNull;
		// What it returns while the field is null, such as ColorScheme's `onSecondary` for `onSecondaryContainer`.
		std::string fallback = {};
	};
	// The only public static member that just forwards to a static member that is private or in a private class.
	struct PublicMember {
		std::string className;
		std::string name;
		bool isGetter;
		int parameterCount;
		const DartClass* cls = nullptr;
	};
	// A public factory that only passes its parameters to a private constructor, such as `RegExp` for `_RegExp`.
	struct PublicFactory {
		std::string className;
		// Empty for an unnamed one, like RegExp's.
		std::string name;
		// The argument that selects the private constructor, such as `growable: false` for `_List.of`, or empty when it needs none.
		std::string addedArgument;
		// Null when the app doesn't have the class, or has it with other type parameters.
		const DartClass* cls = nullptr;
	};
	// A public constant that holds an object of the class, such as `FontWeight.w400`.
	struct PublicConstant {
		std::string className;
		std::string name;
		// Null when the app doesn't have the class that declares the constant.
		const DartClass* cls = nullptr;
	};
	struct MethodParameter : Variable {
		bool isNamed;
		std::string libraryOfClass;
		std::string className;
		// The fields that its value ends up in, such as `ButtonStyle.padding`, or `.padding` for one of `this`.
		// Has no value when not all are known.
		std::optional<std::set<std::string>> reachedFields;
	};
	struct Method {
		bool isStatic;
		bool isAbstract;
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
		// Whether the type is `int`, which Dart can pass as the int itself rather than as an object.
		bool isInt = false;
	};
	struct Constructor {
		std::string name;
		bool isConst;
		// Whether it stands for the calls that pass only these parameters, such as `Duration(microseconds: n)`, whose field also depends on the other parameters.
		bool hasOnlySomeParameters;
		std::vector<Parameter> parameters;
		// What each field gets, those of the superclass first: a constant, `argument child` for the parameter `child`,
		// or `bits value 24 255 255` for `(value >> 24 & 255) / 255` with the parameter `value`.
		std::vector<std::string> fieldValues;
	};
	// A method, getter, setter or field that a call through the dispatch table can reach.
	struct InstanceMember {
		std::string name;
		bool isGetter;
		bool isGeneric;
		// Shared by members that override each other or implement the same declaration.
		// `Iterable.contains of dart:core`, for example.
		std::string selector;
		bool isAbstract;
		// Whether its body only throws, like `_ConstSet.add`.
		bool onlyThrows;
		enum class ResultType { Bool, MayBeBool, NotBool } resultType;
	};
	std::vector<Variable> fields;
	// Only filled in for classes of the Dart SDK, like the libraries and names below.
	std::vector<InstanceMember> instanceMembers;
	std::vector<std::pair<std::string, std::string>> supertypes;
	// The classes and mixins that its objects get their members from, with the class itself last.
	std::vector<std::pair<std::string, std::string>> layers;
	// By the name of the field or private getter, and a superclass can declare it: `width` of Size returns `_dx` of OffsetBase.
	std::map<std::string, Getter> getterOfField;
	std::map<std::string, Getter> getterWithFallbackOfField;
	// The getters that only return whether a field isn't null, such as State's `mounted` for its field `_element`.
	std::map<std::string, Getter> notNullGetterOfField;
	// The methods, getters, setters and constructors, by their name, which ends in `=` for a setter.
	std::map<std::string, Method> methods;
	// By the name of the static member that it stands for, such as `MediaQuery.of` for `_of` of MediaQuery.
	std::map<std::string, PublicMember> publicMembers;
	// By the name of the private constructor.
	std::map<std::string, PublicFactory> publicFactories;
	// By the text of the object, such as `FontWeight(3, 400)`.
	std::map<std::string, PublicConstant> publicConstants;
	// The library of each name in the types above, which is empty for one that isn't a class of Flutter or the Dart SDK.
	std::map<std::string, std::string> libraryOfType;
	std::vector<Constructor> constructors;
};

bool isDoubleInSource(const std::string& type);

// The key is the library and name of a class.
std::map<std::pair<std::string, std::string>, SourceClass> sourceClassesOf(const source::DartSource& source);

// The texts of constants and of other values that the constructors of a SourceClass give fields.
inline const std::string kArgumentPrefix = "argument ";
inline const std::string kBitsPrefix = "bits ";
std::string constantText(double value);
// Returns an empty text for a string that would need escapes.
std::string constantText(const std::string& value);

struct FieldValue {
	// Empty when the value isn't a known constant.
	std::string constantText;
	// Equal for two fields that hold the same value.
	const void* identity;
	// Whether the function only sets the field after it creates the object, so that nothing shows what the constructor sets it to.
	bool isSetLater = false;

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
		// Empty when the argument is the value of the field at the offset.
		std::string calculatedText;
	};
	std::string constructorName;
	std::vector<Argument> arguments;
	std::vector<std::string> unknownRequiredArguments;
	// Whether the constructor gives every field its value.
	bool isExact = true;

	// Such as `/* unknown arguments: child */`, or empty.
	std::string UnknownArgumentsComment() const;
};

// Has `field_c: value` for a field that no parameter is known to set.
// Returns nothing when no constructor fits the values.
std::optional<SourceConstructorCall> sourceConstructorCall(const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField, bool isConstant);

// Returns arguments such as `child: field_c` for the class's constructor without a name.
// Returns nothing when that constructor can't be called with the fields.
std::optional<std::string> superArgumentsFromFields(const DartClass& superclass, const std::map<int32_t, std::string>& valueOfField, bool isConst);
