#pragma once
#include "DartText.h"
#include "UnwrittenCode.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// What decompiled Dart writes for the arguments of a call it can't write them for.
inline constexpr std::string_view UnknownArguments = "/* unknown arguments */";
inline constexpr std::string_view UnknownTypeArguments = "/* unknown type arguments */";
inline bool HasUnknownArguments(const DartText& text) { return text.Contains(UnknownArguments) || text.Contains(UnknownTypeArguments); }

class DartClass;
class DartField;
class DartFnBase;
class DartFunction;
struct DispatchTarget;
class DartLibrary;
class FunctionCfg;
class FunctionContexts;
class FunctionInstructions;
struct MachineInstr;
struct FnParams;
struct ReturnValueRender;
struct VarInstance;

// Per-dump tallies of the `// dart:` emitter's outcome, reported once at the end.
// The emitted kinds count return statements, of which a function with branches has several.
struct EmitterStats {
	int emittedReal = 0;
	int emittedWithBranches = 0;
	int emittedBoxed = 0;
	int emittedField = 0;
	int emittedLiteral = 0;
	int emittedDouble = 0;
	int emittedString = 0;
	int emittedParam = 0;
	int emittedReturnedCall = 0;
	int emittedJoinedValue = 0;
	int emittedClosure = 0;
	int emittedRecord = 0;
	int emittedWithCalls = 0;
	int emittedWithStores = 0;
	int rejectUnreachableCode = 0;
	int rejectIrreducible = 0;
	// Without the functions that the two rejects above count.
	UnwrittenCodeCounts unwrittenCode;
};

// The constructor that takes the fields of a class's objects as named parameters, such as `AnyhowException` or `FR.fromFields`.
// dart/ declares it, except for classes of Flutter and the Dart SDK.
struct FieldsConstructor {
	const DartClass* cls;
	std::string name;

	// Returns the name with the type arguments, such as `ValueKey<String>.fromFields`, in code that names the class className.
	std::string WithTypeArguments(const std::string& className, const std::string& typeArguments) const;
};

// A call of a class's FieldsConstructor, with the offsets of the fields it passes.
struct FieldsConstructorCall {
	const DartClass* cls;
	std::set<int32_t> passedFields;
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

// The Dart statements of a function's body, and the classes, top-level functions and top-level variables they name.
struct DecompiledBody {
	std::vector<DartText> statements;
	std::set<int> argNumbers;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
	std::vector<FieldsConstructorCall> fieldsConstructorCalls;
	std::set<FieldAccessor> fieldAccessors;
	std::set<FieldValueClass> fieldValueClasses;
	std::set<const DartClass*> aliasedClasses;
	// The closures that have to be written where they are used, as they use variables that are declared before that.
	std::set<const DartFnBase*> capturingClosures;
};

// Returns the Dart statements of one function's body,
// or nothing when part of the function can't be written as Dart. Tallies the outcome into stats.
// libraryOfPrivateNames is the function's library, or null when the function is written in the file of another library,
// where the private names of its own library don't work.
// nameOfClosure has the names by which the function can refer to the closures written inside it.
std::optional<DecompiledBody> EmitFunctionDart(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs,
	FnParams& params, const dart::FunctionType& signature, bool isRecovered, bool isGenerativeConstructor, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass, const std::function<bool(const DartClass&)>& isNameable,
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject, const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure,
	FunctionContexts& contexts, EmitterStats& stats);

// Returns whether the function may return an unboxed double at retAddr, which it does in d0 instead of r0.
bool ReturnsInD0(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr);

std::string UnimplementedStatement(uint64_t fnAddr);

// The two parts of an extension member's name, such as `FavoriteDevicesExt` and `findDevice`.
struct ExtensionMember {
	std::string extension;
	std::string name;
};

// Returns the parts of an extension member's name, like LocalSend's `FavoriteDevicesExt.findDevice`,
// or nothing when the name has no extension, as in obfuscated apps.
// An extension without a name, which the compiler calls `_extension#0`, `_extension#1` and so on, is named `_Extension0`, `_Extension1`.
std::optional<ExtensionMember> extensionMember(const std::string& name);

// Returns whether dart/ declares a member of an extension as an instance getter, like `dynamic get ref` of refena_flutter's ContextRefExt.
// A getter can't declare type parameters, which a generic extension's members take as their own, so dart/ declares a generic extension's getter as a static method.
bool isDeclaredAsExtensionGetter(DartFunction& fn);

// Returns the function itself, or its tear-off when the app lost the function's type,
// which an AOT app keeps for every closure, like `Frame Function(String)` for the stack_trace package's `Frame.parseVM`.
dart::FunctionPtr functionWithType(const dart::Function& func);

const dart::FunctionType& signatureOf(const DartFunction& fn);
