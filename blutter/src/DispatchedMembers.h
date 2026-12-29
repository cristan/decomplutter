#pragma once
#include "CodeAnalyzer.h"
#include "DartDispatchTable.h"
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
	bool isRegularMethodOutsideSdk;
	std::optional<int> count;
	std::optional<int> highestCount;
	std::vector<A64::Register> readRegisters;
	bool isSetter;
	bool isKnownToReturnVoid;
};

// Returns the most arguments that the function can take, `this` or a factory's type arguments included, or nothing when that isn't known.
std::optional<int> HighestArgumentCount(dart::FunctionPtr function, const DartApp& app);

// Both counts include `this`.
struct MemberArgumentCount {
	std::optional<int> exact;
	// The compiler can drop parameters that the source declares.
	std::optional<int> highest;
};

struct PassedArgumentCounts {
	bool haveDescriptor;
	bool haveTypeArguments;
	int minCount;
	int maxCount;
	int maxInCpuRegisters;
	int maxInFpuRegisters;
};

std::optional<PassedArgumentCounts> argumentsPassedBy(const GdtCallInstr* call, const FunctionInstructions& code, const ArgumentsInRegisters& inRegisters);

// A member of the Dart SDK that the app only kept the code of.
struct SdkMember {
	DispatchedMember member;
	// Such as `Iterable.contains of dart:core`.
	std::string qualifiedName;
	MemberArgumentCount argumentCount;
	// The addresses of the calls at its offset in the dispatch table that don't fit the member.
	std::set<uint64_t> callsThatDoNotFit;
};

class DispatchedMembers {
public:
	explicit DispatchedMembers(DartApp& app) : app(app) {}

	// Returns the methods that the call can reach, or none when the method called likely lost its name.
	// argumentsInRegisters has what each call in reachable code passes.
	std::set<DispatchedMember> Of(const GdtCallInstr* call, const FunctionInstructions& code, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsInRegisters) const;

	MemberArgumentCount ArgumentCountOf(const DispatchedMember& member, int64_t offset) const;

private:
	DartApp& app;
	mutable std::unordered_map<int64_t, std::map<DispatchedMember, std::vector<MethodArguments>>> argumentsOfMembersAtOffset;

	const std::map<DispatchedMember, std::vector<MethodArguments>>& argumentsOfMembersAt(int64_t offset) const;
};
