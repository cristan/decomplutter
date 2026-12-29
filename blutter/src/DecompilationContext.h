#pragma once
#include "CodeAnalyzer.h"
#include "DartEmitter.h"
#include "DartSignature.h"
#include "DispatchedMembers.h"
#include "FunctionContexts.h"
#include "Ssa.h"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

// What decompiling a function reads about the whole app, and what it works out that other functions need too.
struct DecompilationContext {
	bool isObfuscated;
	// The closures that dart/ writes inside each function.
	const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures;
	// The names of each enum's values, by class id and then by index, without the values that the compiler dropped.
	std::unordered_map<intptr_t, std::map<int64_t, std::string>> enumValueNames;
	std::unordered_map<uint64_t, std::string> anchorsByAddress;
	UnboxedRecordReturns unboxedRecordReturns;
	std::unordered_map<const DartFunction*, ArgumentCounts> argumentCountsOfFunction;
	std::unordered_map<uint64_t, ArgumentsInRegisters> argumentsOfDispatchCall;
	// The key is an offset in the dispatch table, the member called when unrelated methods may share the offset, and an argument register.
	std::map<std::tuple<int64_t, std::optional<DispatchedMember>, int>, IntEvidence> evidenceOfDispatchedArgument;
	std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructorOfClassId;
	std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries;
	std::unordered_map<const DartFunction*, std::unordered_map<const DartFnBase*, std::string>> closureNamesOfFunction;
	std::unordered_map<const DartFnBase*, ContextWrites> contextWritesOfClosure;
	DispatchedMembers dispatchedMembers;
	// By offset in the dispatch table, the member of the Dart SDK that is called there, when the app lost its name.
	std::map<int64_t, SdkMember> sdkMemberAtOffset;

	int TypeArgumentCountFromCallers(const DartFunction& fn) const {
		const auto counts = argumentCountsOfFunction.find(&fn);
		return counts != argumentCountsOfFunction.end() ? counts->second.typeArguments : 0;
	}
	std::set<DispatchedMember> MembersCalledBy(const GdtCallInstr* call, const FunctionInstructions& code) const { return dispatchedMembers.Of(call, code, argumentsOfDispatchCall); }
	const SdkMember* SdkMemberCalledBy(const GdtCallInstr* call) const {
		const auto member = sdkMemberAtOffset.find(call->Offset());
		return member != sdkMemberAtOffset.end() && !member->second.callsThatDoNotFit.contains(call->Start()) ? &member->second : nullptr;
	}
};
