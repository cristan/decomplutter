#pragma once
#include "CodeAnalyzer.h"
#include "DartFunction.h"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

class DartApp;
class FunctionInstructions;
class GdtCallInstr;

// What is known of a method's arguments, `this` included, and of its result.
struct MethodArguments {
	std::optional<bool> haveNoOptionalOrTypeParameters;
	bool mayReadDescriptor;
	std::optional<bool> areOnStack;
	// Set for private methods outside the SDK. Wrong for one that native code can call.
	bool needDescriptorWhenOnStack;
	std::optional<int> count;
	std::vector<A64::Register> readRegisters;
	bool isKnownToReturnVoid;
};

// Returns the most arguments that the method can take, `this` included, or nothing when that isn't known.
std::optional<int> HighestArgumentCount(dart::FunctionPtr method, const DartApp& app);

class DispatchedMembers {
public:
	explicit DispatchedMembers(const DartApp& app) : app(app) {}

	// Returns the methods that the call can reach, or none when the method called likely lost its name.
	// argumentsInRegisters has what each call in reachable code passes.
	std::set<DispatchedMember> Of(const GdtCallInstr* call, const FunctionInstructions& code, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsInRegisters);

private:
	const DartApp& app;
	std::unordered_map<int64_t, std::map<DispatchedMember, std::vector<MethodArguments>>> argumentsOfMembersAtOffset;

	const std::map<DispatchedMember, std::vector<MethodArguments>>& argumentsOfMembersAt(int64_t offset);
};
