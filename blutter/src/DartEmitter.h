#pragma once
#include "DartText.h"
#include <cstdint>
#include <memory>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// What decompiled Dart writes for the arguments of a call it can't write them for.
inline constexpr std::string_view UnknownArguments = "/* unknown arguments */";

class DartClass;
class DartField;
class DartFnBase;
class DartFunction;
struct DispatchTarget;
class DartLibrary;
class FunctionCfg;
class FunctionContexts;
class FunctionInstructions;
class ILInstr;
struct MachineInstr;
struct SsaReachingDefs;
struct FnParams;
struct ReturnValueRender;
struct VarInstance;

// Per-dump tallies of the `// dart:` emitter's outcome, reported once at the end. gate-pass (the
// functions that cleared the structural gate) is emitted-real plus the four reject-return counts and the unnameable-class count.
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
	int emittedInterpolation = 0;
	int emittedReturnedCall = 0;
	int emittedJoinedValue = 0;
	int emittedClosure = 0;
	int emittedWithCalls = 0;
	int emittedWithStores = 0;
	int rejectBranch = 0;
	int rejectCall = 0;
	int rejectLoop = 0;
	int rejectEffectful = 0;
	int rejectUnmodeled = 0;
	int rejectReturnUnrecovered = 0;
	int rejectReturnUnexpressible = 0;
	int rejectDoubleNonRoundtrip = 0;
	int rejectStringUnencodable = 0;
	int rejectUnreachableCode = 0;
	int rejectUnnameableClass = 0;
	int rejectIrreducible = 0;
};

// The constructor that takes the fields of a class's objects as named parameters, such as `AnyhowException` or `FR.fromFields`.
// dart/ declares it, except for classes of Flutter and the Dart SDK.
struct FieldsConstructor {
	const DartClass* cls;
	std::string name;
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
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
	std::vector<FieldsConstructorCall> fieldsConstructorCalls;
	std::set<FieldAccessor> fieldAccessors;
	std::set<FieldValueClass> fieldValueClasses;
	std::set<const DartClass*> aliasedClasses;
};

// Returns the Dart statements of one function's body,
// or nothing when part of the function can't be written as Dart. Tallies the outcome into stats.
// libraryOfPrivateNames is the function's library, or null when the function is written in the file of another library,
// where the private names of its own library don't work.
// nameOfClosure has the names by which the function can refer to the closures written inside it.
std::optional<DecompiledBody> EmitFunctionDart(const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, bool isGenerativeConstructor, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass, const std::function<bool(const DartClass&)>& isNameable,
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
	const std::function<ReturnValueRender(const VarInstance&)>& constantObject, const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure,
	const std::function<FunctionContexts(const FunctionInstructions&)>& contextsOf, EmitterStats& stats);

// Returns whether d0 rather than r0 was written last on some path to the return at retAddr.
// A function that returns an unboxed double returns it in d0, so r0 then holds something else.
bool D0WrittenLast(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr);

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
