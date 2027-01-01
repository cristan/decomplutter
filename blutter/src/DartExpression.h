#pragma once
#include "DartEmitter.h"
#include "DartText.h"
#include "DartTypes.h"
#include "DeferredImport.h"
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

class DartTypeDb;
struct SsaValue;
struct VarValue;

constexpr int kAssignmentPrecedence = 1;
constexpr int kConditionalPrecedence = 3;
constexpr int kIfNullPrecedence = 4;
constexpr int kLogicalOrPrecedence = 5;
constexpr int kLogicalAndPrecedence = 6;
constexpr int kEqualityPrecedence = 7;
constexpr int kRelationalPrecedence = 8;
constexpr int kBitwiseOrPrecedence = 9;
constexpr int kBitwiseXorPrecedence = 10;
constexpr int kBitwiseAndPrecedence = 11;
constexpr int kShiftPrecedence = 12;
constexpr int kAdditivePrecedence = 13;
constexpr int kMultiplicativePrecedence = 14;
constexpr int kPrefixPrecedence = 15;
constexpr int kPrimaryPrecedence = 17;

struct TypeTest {
	const SsaValue* value;
	DartText type;
	bool holdsForType;
};

// A Dart expression, and how tightly it binds, numbered as Dart's precedence levels are:
// an operand of an operator that binds tighter needs parentheses.
struct Expression {
	DartText text;
	int precedence;
	bool equalsOnlyItself = false;
	// Its opposite, or empty when that is the text with a `!` in front.
	DartText opposite = {};
	int precedenceOfOpposite = kEqualityPrecedence;
	bool isBool = false;
	// Set when it only tests a type.
	std::optional<TypeTest> typeTest = {};
	// Set for a named argument, whose text starts with it.
	std::string argumentName = {};
	// Set for a field such as `colorScheme._outline`, which `colorScheme.outline` returns unless it's null.
	struct BehindGetter {
		DartText call;
		std::array<DartText, 2> fallbackReads;
	};
	std::optional<BehindGetter> behindGetter = {};
};

// Returns the operand, in parentheses when it binds less tightly than the precedence.
DartText operandText(const Expression& operand, int precedence);

Expression literal(std::string text);
Expression variableRead(std::string name);

// A Dart condition and its opposite, such as `arg0 < 0` and `arg0 >= 0`.
struct Condition {
	DartText text;
	DartText opposite;
	int precedence = kEqualityPrecedence;
	int precedenceOfOpposite = kEqualityPrecedence;
	// What it compares to null, if that is all it does.
	struct NullComparison {
		Expression operand;
		const SsaValue* value;
		bool holdsForNull;
	};
	std::optional<NullComparison> comparedToNull = {};
	// Set when it only tests a type.
	std::optional<TypeTest> typeTest = {};

	Condition Negated() const;
};

Condition isInstanceOf(const DartText& operand, const SsaValue* value, const DartText& type);

Condition comparisonToNull(const Expression& operand, const SsaValue* value, bool holdsForNull);

Condition eitherOf(const Condition& first, const Condition& second);

Condition conditionThat(const Expression& value);

Expression valueOf(const Condition& condition);

Expression choice(const Condition& condition, const Expression& whereTrue, const Expression& whereFalse);

std::optional<Expression> choiceForNull(const Condition::NullComparison& comparison, const Expression& whereTrue, const Expression& whereFalse);

Condition comparison(const DartText& lhs, const std::string& op, const DartText& rhs);

// What the expressions written as Dart take from a function's code:
// the instructions they stand for, the results of calls they read from variables,
// the joined values they read, which are those that depend on the path the code took, and the static fields, top-level variables, functions and classes they name.
struct Consumed {
	std::set<uint64_t> instructions;
	// Branches consumed as part of an expression, keyed by branch address and selected successor.
	std::map<uint64_t, uint64_t> branchTargets;
	// The instructions that read late fields and the objects that have them.
	std::set<uint64_t> instructionsOfLateFields;
	std::set<SsaValue*> results;
	std::set<SsaValue*> joinedValues;
	std::set<SsaValue*> caughtObjects;
	std::set<const DartField*> staticFields;
	std::set<const DartClass*> namedClasses;
	// Has a number for each time the parameter is read.
	std::multiset<int> argNumbers;
	std::set<FieldAccessor> fieldAccessors;
	std::set<FieldValueClass> fieldValueClasses;
	// The private classes of other libraries that the expressions name by their typedef.
	std::set<const DartClass*> aliasedClasses;
	std::set<CreatedClosure> capturingClosures;
	// Those that the expressions name by the public name that dart/ adds.
	std::set<const DartFunction*> privateFunctionsOfOtherLibraries;
	std::set<DartFunction*> namedFunctions;
	std::set<uint64_t> addrsOfFunctionsToAdd;
	std::set<LostMethod> lostMethods;
	std::set<DeferredImport> deferredImports;
	// Libraries that the expressions name by a prefix of an import that isn't deferred.
	std::set<const DartLibrary*> prefixedLibraries;
	bool usesMathLibrary = false;
	bool readsThis = false;
	bool readsNamedParameterOrCapturedVariable = false;

	void add(const ReturnValueRender& render);
	std::set<SsaValue*> VariablesRead() const {
		auto values = results;
		values.insert(caughtObjects.begin(), caughtObjects.end());
		values.insert(joinedValues.begin(), joinedValues.end());
		return values;
	}
	void merge(Consumed& other) {
		instructions.merge(other.instructions);
		branchTargets.merge(other.branchTargets);
		instructionsOfLateFields.merge(other.instructionsOfLateFields);
		results.merge(other.results);
		joinedValues.merge(other.joinedValues);
		caughtObjects.merge(other.caughtObjects);
		staticFields.merge(other.staticFields);
		namedClasses.merge(other.namedClasses);
		argNumbers.merge(other.argNumbers);
		fieldAccessors.merge(other.fieldAccessors);
		fieldValueClasses.merge(other.fieldValueClasses);
		aliasedClasses.merge(other.aliasedClasses);
		capturingClosures.merge(other.capturingClosures);
		privateFunctionsOfOtherLibraries.merge(other.privateFunctionsOfOtherLibraries);
		namedFunctions.merge(other.namedFunctions);
		addrsOfFunctionsToAdd.merge(other.addrsOfFunctionsToAdd);
		lostMethods.merge(other.lostMethods);
		deferredImports.merge(other.deferredImports);
		prefixedLibraries.merge(other.prefixedLibraries);
		usesMathLibrary |= other.usesMathLibrary;
		readsThis |= other.readsThis;
		readsNamedParameterOrCapturedVariable |= other.readsNamedParameterOrCapturedVariable;
	}
};

// Returns the name by which the code names a class, and adds the class to consumed.
using ClassNameWriter = std::function<std::string(const DartClass& cls, Consumed& consumed)>;

// Returns the Dart of an enum value, object, list, map or set, or nothing for other constants and when part of it can't be written.
using ConstantWriter = std::function<std::optional<Expression>(const VarValue& constant, const ClassNameWriter& writeClassName, Consumed& consumed)>;

// Returns the constant's `count` type arguments from `first` on in Dart's syntax, such as `<String, int>`, or nothing when Dart can't write one of them.
// A null constant means that all of them are dynamic.
std::optional<std::string> TypeArgumentsText(const VarValue& typeArguments, size_t count, const ClassNameWriter& writeClassName, Consumed& consumed, size_t first = 0,
	const DartTypeScope& scope = {});
std::optional<std::string> TypeArgumentsText(dart::TypeArgumentsPtr typeArguments, size_t count, DartTypeDb& typeDb, const ClassNameWriter& writeClassName, Consumed& consumed, size_t first = 0,
	const DartTypeScope& scope = {});

// The Dart text of a call, the class of the object it creates, if any,
// and the variable it declares for its result, when a later statement or return reads that result.
struct DartCall {
	DartText text;
	const DartClass* namedClass = nullptr;
	std::optional<std::string> resultVariable;
	size_t timesResultRead = 0;
	int precedence = kPrimaryPrecedence;
	// Set for `==` and `is`, whose opposites are `!=` and `is!`.
	std::optional<Condition> condition;
	// The type of the object it creates, when it calls a constructor or factory, such as `List<WindowListener>`.
	std::optional<std::string> createdType;
	bool isSuperConstructorCall = false;
};

Expression resultOf(const DartCall& call);

// Returns the call, with the declaration of the variable that keeps its result, if any.
DartText withResultVariable(const DartCall& call);

// Returns the name without the characters before its first letter, such as `startTimer` for `_startTimer`.
std::string fromFirstLetter(const std::string& name);

std::string capitalized(std::string name);

std::string newObjectName(const std::string& className);

struct Operator {
	int precedence;
	std::string resultNamePrefix;
	int argumentCount = 1;
};
extern const std::map<std::string, Operator> kOperators;
int callPrecedence(const std::string& calleeName);
// The first argument names the result of `[]`. It is null when it isn't a constant.
std::string callResultName(const std::string& calleeName, const VarValue* firstArgument = nullptr);
std::string callResultName(DartFunction& callee, const VarValue* firstArgument = nullptr);

std::string takeName(const std::string& name, std::set<std::string>& takenNames);
