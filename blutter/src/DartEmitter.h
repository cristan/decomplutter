#pragma once
#include "ConstructorFields.h"
#include "DartText.h"
#include "DeferredImport.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class DartClass;
class DartField;
class DartFnBase;
class DartFunction;
class DartLibrary;
class FunctionCfg;
class FunctionInstructions;
class FunctionStatements;
class Operations;
struct MachineInstr;
struct ReturnValueRender;
struct VarInstance;

// Boxed up to Record are counted per return statement, the others per function.
enum class EmitterOutcome {
	Real, WithBranches, Boxed, Field, Literal, Double, String, Param, ReturnedCall, JoinedValue, Closure, Record, WithCalls, WithStores,
	RejectUnreachableCode, RejectIrreducible,
};

// The outcomes of writing one function as Dart, for the statistics that a run ends with.
struct EmitterStats {
	std::vector<EmitterOutcome> outcomes;
	// The kinds of code that keep the function from being complete Dart. Also empty when outcomes has a Reject.
	std::set<std::string> unwrittenKinds;
};

// The constructor that takes the fields of a class's objects as named parameters, such as `AnyhowException` or `FR.fromFields`.
// dart/ declares it, except for classes of Flutter and the Dart SDK.
struct FieldsConstructor {
	const DartClass* cls;
	std::string name;

	// Returns the name with the type arguments, such as `ValueKey<String>.fromFields`, in code that names the class className.
	std::string WithTypeArguments(const std::string& className, const std::string& typeArguments) const;
};

// The arguments that a class's constructor passes on to the constructor of a superclass.
struct SuperArguments {
	const DartFunction* constructor;
	int positionalCount;
	std::set<std::string> names;
};

// A call of a class's FieldsConstructor, with the offsets of the fields it passes and the arguments for the superclass.
struct FieldsConstructorCall {
	const DartClass* cls;
	std::set<int32_t> passedFields;
	std::optional<SuperArguments> superArguments = {};
};

// A getter or setter that dart/ declares for a private field, because code of another library reads or sets the field.
struct FieldAccessor {
	const DartField* field;
	bool isSetter;

	auto operator<=>(const FieldAccessor&) const = default;
};

// A direct call shows that the field's value is a valueClass, and comparing that value with null shows the field may hold null.
struct FieldValueClass {
	const DartClass* cls;
	int32_t offset;
	const DartClass* valueClass;
	bool isComparedWithNull;

	auto operator<=>(const FieldValueClass&) const = default;
};

// A method whose name the app has lost, because the compiler merged it with a function that has the same code.
struct LostMethod {
	DartFunction* functionWithItsCode;
	const DartClass* receiverClass;

	auto operator<=>(const LostMethod&) const = default;
};

// The Dart statements of a function's body, and the classes, top-level functions and top-level variables they name.
struct DecompiledBody {
	std::vector<DartText> statements;
	std::set<int> argNumbers;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
	std::set<DeferredImport> deferredImports;
	std::set<const DartLibrary*> prefixedLibraries;
	bool usesMathLibrary = false;
	std::set<FieldAccessor> fieldAccessors;
	std::set<FieldValueClass> fieldValueClasses;
	std::set<const DartClass*> aliasedClasses;
	// The closures that have to be written where they are used, as they use variables that are declared before that.
	std::set<CreatedClosure> capturingClosures;
	// For a generative constructor whose code is all written as Dart.
	std::optional<FieldsOfConstructor> fieldsOfConstructor;
	// What a constructor runs before its body, such as `$meta = arg1` and `super(arg0)`.
	std::vector<std::string> initializers;
};

// Returns the Dart statements of one function's body,
// or nothing when part of the function can't be written as Dart. Adds the outcomes to stats.
std::optional<DecompiledBody> EmitFunctionDart(const FunctionInstructions& code, const Operations& operations, FunctionStatements& functionStatements, EmitterStats& stats);

std::string UnimplementedStatement(uint64_t fnAddr);
