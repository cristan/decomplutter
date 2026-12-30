#pragma once
#include "DartText.h"
#include "DeferredImport.h"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

class DartClass;
class DartField;
class DartFnBase;
class DartFunction;
class DartType;
class DartTypeDb;
struct DartTypeScope;

// Dart code, the classes of the types it was written from, the top-level functions it calls, and the top-level variables it reads.
struct DartCode {
	std::string text;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
	std::set<DeferredImport> deferredImports;
	std::set<const DartLibrary*> prefixedLibraries;
	bool usesMathLibrary = false;

	void AddReferencesOf(const DartCode& other);
};

struct Parameter {
	DartCode type;
	// Such as `this.name` for one that sets a field. The type is empty then.
	std::string name;
	DartCode defaultValueSuffix;
	bool isRequired = true;
	bool isNamed = false;
};

// The fields can be empty for a function that isn't an instance member.
struct FunctionDeclaration : DartCode {
	FunctionDeclaration() = default;
	FunctionDeclaration(DartCode code) : DartCode(std::move(code)) {}

	std::string returnType;
	std::string typeParameters;
	std::vector<Parameter> parameters;
};

struct EnumDeclarations {
	// The last value has no `,` or `;` after it.
	std::vector<DartCode> values;
	std::vector<DartCode> fields;
};

// A function's Dart source without indentation, in the parts that sourceWithClosures puts together.
struct DartFunctionSource {
	DartFunction* dartFn;
	int creationNumber;
	// Starts with a newline, such as `\n// 0x40 bytes at 0x1234\n`.
	std::string comments;
	// For a field initializer, such as `offset: 0xbb8`.
	std::string fieldComment;
	std::string declaration;
	// For a closure, such as `(int arg0)`.
	std::string declarationWithoutReturnType;
	// What follows the declaration on its line, such as ` async {`.
	std::string opening;
	std::string declarationsAboveClosures;
	DartText body;
	// Whether the body has statements besides its closures and declarationsAboveClosures.
	bool hasBodyStatements;
	// Has no text, only what the declaration and body refer to.
	DartCode references;
	std::set<CreatedClosure> capturingClosures;
	// For a field initializer whose Dart only returns a value: the declaration of the field with that value,
	// such as `static late DateTimeEncoding encodingMode = DateTimeEncoding.utcIso8601String; // offset: 0xbb8`.
	std::optional<DartText> declarationWithValue;
	std::vector<DartFunctionSource> closures;
	std::map<CreatedClosure, std::string> nameOfClosure;
};

std::optional<DartCode> dartType(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope);
DartCode dartTypeOrDynamic(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope);
DartCode dartCodeOf(std::string text, std::initializer_list<DartCode> parts);
bool hasPrivateName(const DartCode& type);
// Returns the public type of a private class of the SDK, such as `Function` for `_Closure`, or null.
const std::string* publicTypeNameOfClass(const DartClass& dartCls);
DartCode dartTypeOfValue(const DartType& type);
bool isNullableType(const std::string& typeText);
