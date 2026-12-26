#pragma once
#include "DartText.h"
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
	bool usesMathLibrary = false;

	void AddReferencesOf(const DartCode& other);
};

// A function's Dart source without indentation, split where the source of the closures written inside it goes.
struct DartFunctionSource {
	DartFunction* dartFn;
	int creationNumber;
	std::string head;
	DartText body;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
	bool usesMathLibrary = false;
	std::set<CreatedClosure> capturingClosures;
	// For a field initializer whose Dart only returns a value: its size and address, then the declaration of the field with that value,
	// such as `static late DateTimeEncoding encodingMode = DateTimeEncoding.utcIso8601String; // offset: 0xbb8`.
	std::optional<DartText> declarationWithValue;
	std::vector<DartFunctionSource> closures;
	std::map<CreatedClosure, std::string> nameOfClosure;
};

std::optional<DartCode> dartType(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope);
DartCode dartTypeOrDynamic(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope);
DartCode dartCodeOf(std::string text, std::initializer_list<DartCode> parts);
bool hasPrivateName(const DartCode& type);
DartCode dartTypeOfValue(const DartType& type);
bool isNullableType(const std::string& typeText);
