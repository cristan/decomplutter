#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct DispatchTarget;
class FunctionInstructions;
class ILInstr;
struct MachineInstr;
class Operations;
struct SsaValue;

struct UnwrittenCodeCount {
	int functions = 0;
	int functionsWithoutOtherKinds = 0;
	// The address of one of the functions, without other kinds if there is one.
	uint64_t exampleAddr = 0;
};

using UnwrittenCodeCounts = std::map<std::string, UnwrittenCodeCount>;

void countUnwrittenCode(const std::set<std::string>& kindsInFunction, uint64_t fnAddr, UnwrittenCodeCounts& counts);

std::string unwrittenCodeText(const UnwrittenCodeCounts& counts);

// Finds which kinds of code keep instructions and values from being written as Dart.
// Code that reads an unwritten value has that value's kinds.
class UnwrittenCode {
public:
	UnwrittenCode(const FunctionInstructions& code, const Operations& operations,
		const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
		std::function<bool(SsaValue*)> isWritable)
		: code(code), operations(operations), dispatchTargetsAt(dispatchTargetsAt), isWritable(std::move(isWritable)) {}

	std::set<std::string> KindsOf(ILInstr* il);
	const std::set<std::string>& KindsOf(SsaValue* value);

private:
	const FunctionInstructions& code;
	const Operations& operations;
	const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt;
	std::function<bool(SsaValue*)> isWritable;

	std::map<SsaValue*, std::set<std::string>> kindsOfValue;

	std::string kindOf(ILInstr* il) const;
	std::string kindOfUnknown(const MachineInstr& instr) const;
	std::vector<SsaValue*> valuesReadBy(ILInstr* il) const;
};
