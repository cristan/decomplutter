#pragma once
#include "CapturedThis.h"
#include "CodeAnalyzer.h"
#include "DartEmitter.h"
#include "DartSignature.h"
#include "DispatchedMembers.h"
#include "Ssa.h"
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>

// What decompiling a function reads about the whole app, and what it works out that other functions need too.
struct DecompilationContext {
	bool isObfuscated;
	std::unordered_map<uint64_t, std::string> anchorsByAddress;
	UnboxedRecordReturns unboxedRecordReturns;
	std::unordered_map<const DartFunction*, ArgumentCounts> argumentCountsOfFunction;
	std::unordered_map<uint64_t, ArgumentsInRegisters> argumentsOfDispatchCall;
	std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructorOfClassId;
	std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries;
	std::unordered_map<const DartFunction*, std::unordered_map<const DartFnBase*, std::string>> closureNamesOfFunction;
	std::unordered_map<DartFunction*, std::set<DartFunction*>> closureLoaders;
	std::unordered_map<const DartFunction*, Captures> capturesOfClosure;
	std::unordered_map<const DartFunction*, std::unordered_multimap<const DartFnBase*, Captures>> capturesOfCreatedClosures;
	std::unordered_map<const DartFnBase*, ContextWrites> contextWritesOfClosure;
	DispatchedMembers dispatchedMembers;
};
