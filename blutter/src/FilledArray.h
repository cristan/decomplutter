#pragma once
#include "DartLiterals.h"
#include "Disassembler.h"
#include <cstdint>
#include <optional>
#include <set>
#include <vector>

class FunctionInstructions;
class ILInstr;
struct FnParams;
struct SsaValue;

// An array that a function fills, with one store for each element, and then uses once.
// instructionAddrs are the addresses of the instructions that allocate it, fill it and use it.
struct FilledArray {
	struct Element {
		uint64_t storeAddr;
		A64::Register reg;
		// Null when the SSA doesn't track the register it is stored from.
		SsaValue* value;
		ReturnValueRender render;
	};
	std::vector<Element> elements;
	std::set<uint64_t> instructionAddrs;
};

// Returns what the instruction at the address stores in a list, given the register it stores.
FilledArray::Element StoredElement(const FunctionInstructions& code, FnParams& params, bool isRecovered, uint64_t storeAddr, A64::Register valReg);

// Returns the array that the call takes as its last stack argument, when the function does nothing else with it but fill it.
std::optional<FilledArray> FilledArrayPassedTo(const FunctionInstructions& code, FnParams& params, bool isRecovered, const ILInstr* call);

// Returns the array, when the instruction at useAddr is the only one that does something else with it than fill it.
std::optional<FilledArray> FilledArrayUsedAt(const FunctionInstructions& code, FnParams& params, bool isRecovered, SsaValue* array, uint64_t useAddr);
