#pragma once
#include "DartText.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <memory>

class DartClass;
class DartFnBase;
class ILInstr;
struct SsaReachingDefs;
struct SsaValue;
struct FnParams;
struct VarValue;

// Recovered Dart expressions for one function, keyed by the address of the IL instruction whose
// line carries the annotation. Empty when SSA was declined (so a declined function is untouched).
// contradictions collects the per-function invariant violations; it stays empty on a faithful dump.
std::unordered_map<uint64_t, std::string> BuildExpressions(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, uint64_t fnAddr, std::vector<std::string>& contradictions);

// A double-quoted Dart string literal denoting exactly bytes, verbatim UTF-8 with the quote, escape,
// interpolation and ASCII-control bytes escaped. $ is escaped so interpolation never fires. Returns
// false when the bytes are not valid UTF-8, since then the code units are uncertain.
bool encodeDartString(const std::string& bytes, std::string& out);

// A Dart double literal that strtod parses back to the exact same bits; grounded is cleared when it
// does not round-trip.
std::string renderDartDouble(double val, bool& grounded);

// Returns the Dart literal of null, an int, a bool or a String,
// or nothing for other values, for a String with a NUL and for one that encodeDartString can't write.
std::optional<std::string> DartLiteral(const dart::Object& value);

enum class ReturnValueKind {
	Literal,        // int, bool or null literal, an enum value, or a const list, map or set
	Double,         // double literal
	StringLiteral,  // String literal
	Param,          // a function parameter
	Computed,       // a field read, cast, array load or arithmetic value
	ConstObject,    // a canonicalised const instance, closure, collection or type
	Unrecovered,    // no reaching def, or a value the SSA graph cannot ground
};

// text is the Dart source for value when grounded. grounded is false for a value the emitter must
// not print: an ungrounded SSA value, a double whose decimal does not round-trip, or a String whose
// code units are uncertain. Double and StringLiteral render through their own encoders, never
// VarValue::ToString.
struct ReturnValueRender {
	std::string text;
	bool grounded;
	ReturnValueKind kind;
	// The classes that text names, such as the enum of an enum value.
	std::set<const DartClass*> namedClasses;
	// Whether it is an enum or bool constant, whose own `==` is true only for itself.
	bool equalsOnlyItself = false;
};

ReturnValueRender RenderConstant(VarValue* constant);

ReturnValueRender RenderReturnValue(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* returnValue);

// An array that a function fills, with one store for each element, and then uses once.
// instructionAddrs are the addresses of the instructions that allocate it, fill it and use it.
struct FilledArray {
	struct Element {
		uint64_t storeAddr;
		// Null when the SSA doesn't track the register it is stored from.
		SsaValue* value;
		ReturnValueRender render;
	};
	std::vector<Element> elements;
	std::set<uint64_t> instructionAddrs;
};

// text is the Dart string interpolation, and instructionAddrs the addresses of the instructions
// that build it: the array allocation, its element stores, the argument store and the call.
struct StringInterpolation {
	DartText text;
	std::set<uint64_t> instructionAddrs;
};

// Returns the array that the call takes as its last stack argument, when the function does nothing else with it but fill it.
std::optional<FilledArray> FilledArrayPassedTo(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, const ILInstr* call);

// Returns the array, when the instruction at useAddr is the only one that does something else with it than fill it.
std::optional<FilledArray> FilledArrayUsedAt(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* array, uint64_t useAddr);

// What produced a value a function returns, as far as it shows the value's type:
// a constant, the result of a direct call, or an int the function boxed or tagged itself.
struct ReturnedValue {
	enum Kind { Constant, CallResult, BoxedOrTaggedInt, Unknown } kind;
	VarValue* constant = nullptr;
	DartFnBase* callee = nullptr;
};

// Returns what can produce value, following phis, and selects between two registers, to every value that flows into it.
std::vector<ReturnedValue> ReturnedValues(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, SsaValue* value);

// The string interpolation that value is the result of, or nothing when this does not recognise one.
// otherElement returns the Dart expression of an element that is neither a string constant nor a parameter, when it has one.
std::optional<StringInterpolation> RenderStringInterpolation(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* value, const std::function<std::optional<DartText>(SsaValue*)>& otherElement);
