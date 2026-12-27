#pragma once
#include "DartLiterals.h"
#include "Disassembler.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <vector>

class FunctionInstructions;
class ILInstr;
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
FilledArray::Element StoredElement(const FunctionInstructions& code, uint64_t storeAddr, A64::Register valReg);

// Returns the array that the call takes as its last stack argument, when the function does nothing else with it but fill it.
std::optional<FilledArray> FilledArrayPassedTo(const FunctionInstructions& code, const ILInstr* call);

// Returns the array, when only the instruction at useAddr does more than fill it, apart from uses that the Dart doesn't show.
std::optional<FilledArray> FilledArrayUsedAt(const FunctionInstructions& code, SsaValue* array, uint64_t useAddr, const std::function<bool(uint64_t)>& isHiddenFromDart);
