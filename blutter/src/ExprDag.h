#pragma once
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <memory>

class ILInstr;
struct SsaReachingDefs;
struct SsaValue;
struct FnParams;

// Recovered Dart expressions for one function, keyed by the address of the IL instruction whose
// line carries the annotation. Empty when SSA was declined (so a declined function is untouched).
// contradictions collects the per-function invariant violations; it stays empty on a faithful dump.
std::unordered_map<uint64_t, std::string> BuildExpressions(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, uint64_t fnAddr, std::vector<std::string>& contradictions);

enum class ReturnValueKind {
	Literal,        // int, bool or null literal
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
};

ReturnValueRender RenderReturnValue(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* returnValue);

// text is the Dart string interpolation, and instructionAddrs the addresses of the instructions
// that build it: the array allocation, its element stores, the argument store and the call.
struct StringInterpolation {
	std::string text;
	std::set<uint64_t> instructionAddrs;
};

// The string interpolation that value is the result of, or nothing when this does not recognise one.
std::optional<StringInterpolation> RenderStringInterpolation(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* value);
