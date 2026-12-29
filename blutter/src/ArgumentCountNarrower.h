#pragma once
#include "CodeAnalyzer.h"
#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class DartApp;
class DartFunction;

struct ArgumentRegisterOrder {
	std::vector<A64::Register> registers;
	int ArgumentsInRegisters::* maxArguments;
	std::set<int> ArgumentsInRegisters::* indexesWithArgument;
};

const std::array<ArgumentRegisterOrder, 2>& argumentRegisterOrders();

// Narrows down how many arguments functions and dispatch table calls take in registers by what the called code does with those registers.
class ArgumentCountNarrower {
public:
	ArgumentCountNarrower(DartApp& app, const std::set<DartFunction*>& calledFunctionsWithoutAnalysis, std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall);

	// Counts each register that a function reads, or passes on untouched in a direct call to one that reads it,
	// and all registers before it.
	void AddReadArguments();
	// Lowers the highest possible counts to what the declared parameters leave room for.
	void LimitToDeclaredParameters(const DartApp& app);
	// Adds the arguments that a function ignores, which only the arguments descriptors of its calls count.
	static void AddDescribedArguments(const std::map<DartFunction*, int>& registerCountsInDescriptors);
	// Lowers the highest possible counts, for registers that no called code reads. Returns whether any changed.
	bool RemoveUnreadArguments();

private:
	struct DispatchedCode {
		std::vector<DartFunction*> functions;
		bool hasUnknownCode = false;
		std::vector<ArgumentsInRegisters*> calls;
		std::set<int> registersMaybeRead;
	};
	struct DispatchCall {
		const ArgumentsInRegisters* passed;
		const DispatchedCode* called;
	};
	struct Use {
		DartFunction* fn;
		const ArgumentRegisterOrder* order;
		int index;
		bool mayBeRead;
		bool isReadUnchanged;
		bool isPassedToUnknownCode;
		std::vector<DartFunction*> callees;
		std::vector<DispatchCall> dispatchCalls;

		int Register() const { return (int)order->registers[index]; }
	};

	std::vector<DartFunction*> functions;
	std::unordered_set<DartFunction*> functionsWithReadCode;
	std::map<int64_t, DispatchedCode> dispatchedCodeAtOffset;
	std::vector<Use> uses;

	void findUses(const DartApp& app, DartFunction& fn, const std::vector<MachineInstr>& code, std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall);
	bool mayRead(DartFunction& fn, const ArgumentRegisterOrder& order, int index) const;
	static bool mayRead(const DispatchCall& call, const ArgumentRegisterOrder& order, int index);
};
