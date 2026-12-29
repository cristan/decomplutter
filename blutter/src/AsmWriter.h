#pragma once
#include "DartExpression.h"
#include "Disassembler.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

class FunctionContexts;
class FunctionInstructions;
class FunctionValues;
class ILInstr;
struct SsaValue;

struct ShownAssembly {
	std::set<uint64_t> addrs;
	std::function<std::string(ILInstr*)> textOf;
};

struct AsmInput {
	// Such as `r1`, or `sp8` for the slot at [SP, #8].
	std::string name;
	A64::Register reg;
	// The address of the machine instruction that reads the register, which for a stack slot is the store that fills it.
	uint64_t readAddr;
	// Null when the SSA doesn't track the register.
	SsaValue* value;
};

// Returns whether the instruction boxes an int or takes it out of its object.
bool ConvertsInt(const ILInstr* il);
bool LoadsUnboxedInt(const ILInstr* il);

// Such as `callerD0`, for what the caller of the function left in d0.
std::string CallerRegisterName(A64::Register reg);
inline constexpr const char* kReturnedDouble = "returnedD0";

DartText WithIntConversion(const ILInstr& definition, const DartText& number);

// Writes such as `asm("cmp w1, w2", r1: arg0, r2: submitResult)`.
class AsmWriter {
public:
	AsmWriter(const FunctionInstructions& code, FunctionValues& values, FunctionContexts& contexts, const ShownAssembly& shown)
		: code(code), values(values), contexts(contexts), shown(shown) {}

	bool MixesInAssembly() const { return shown.textOf != nullptr; }
	bool Shows(uint64_t addr) const { return shown.addrs.contains(addr); }
	bool JoinsConvertedInt(const SsaValue* value) const;
	std::optional<DartText> Write(ILInstr* il, Consumed& consumed);
	std::vector<SsaValue*> UnwritableValuesReadBy(ILInstr* il);
	std::set<ILInstr*> WritersOfUnlistedRegisters(ILInstr* il);

private:
	const FunctionInstructions& code;
	FunctionValues& values;
	FunctionContexts& contexts;
	const ShownAssembly& shown;

	std::vector<AsmInput> inputsOf(ILInstr* il) const;
	bool mayReturnDoubleIn(A64::Register reg, ILInstr* writer) const;
	SsaValue* valueLeftIn(A64::Register reg, ILInstr* writer) const;
	std::set<ILInstr*> writersOf(const AsmInput& input) const;
	// Returns a comment such as `  // calls NullCastErrorSharedWithoutFPURegsStub when equal`, when the branch after the comparison throws or sets a late field.
	std::string callWhenEqual(ILInstr* compare) const;
	// Returns a comment such as `  // compares with 47`, when the immediate is twice that, or `  // compares with class _OneByteString`.
	std::string comparedNumberOrClass(ILInstr* il);
	std::string inputOfFunction(A64::Register reg, Consumed& consumed) const;
	std::optional<DartText> classIdText(SsaValue* value, Consumed& consumed);
	std::optional<DartText> textOf(const AsmInput& input, Consumed& consumed);
	// Returns what each path leaves in the register, like `callerD0 /* or returnedD0 */`, when that can be a leftover.
	std::optional<DartText> possibleTextsOf(const AsmInput& input, Consumed& consumed);
	bool joinsConvertedInt(const SsaValue* value, std::set<const SsaValue*>& visited) const;
	bool isUnboxedParameter(const SsaValue* value) const;
};
