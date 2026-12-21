#pragma once
#include "FunctionInstructions.h"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

class DartClass;
class DartFnBase;
class AnalyzedFnData;

// The offsets of the fields that lead from one object to another, such as {0xc, 0x10} for `context.field_c.field_10`.
using FieldPath = std::vector<int32_t>;

// Where a closure's context holds the `this` of the method around it: the method's class, and the paths from the context.
struct CapturedThis {
	const DartClass* cls = nullptr;
	std::set<FieldPath> paths;
};

// The fields of contexts that a function and the closures it creates store to.
struct ContextWrites {
	bool createsUnknownClosure = false;
	// The paths from the function's own context.
	std::set<FieldPath> ofOwnContext;
	// The offsets of the fields of objects that can be any context.
	std::set<int32_t> offsetsInUnknownContexts;
};

// Type arguments that a closure stores move its context to a later offset.
bool HasContextAtFixedOffset(const FunctionInstructions& code, const ILInstr* allocation);

// The contexts that a function reads and writes: its own context, if it is a closure, the contexts it allocates, and their parents.
class FunctionContexts {
public:
	// pathsToCapturedThis has the paths from the function's own context.
	FunctionContexts(const FunctionInstructions& code, AnalyzedFnData& analyzed, bool isRecovered, const std::set<FieldPath>& pathsToCapturedThis,
		const std::function<ContextWrites(const DartFnBase*)>& writesOfClosure);

	const ContextWrites& Writes() const { return writes; }

	// Returns the paths from the value to the `this` of the method around it. The empty path means the value is `this`.
	std::set<FieldPath> PathsToThis(SsaValue* value);

private:
	// allocation is null for the function's own context and its parents, and parents counts the steps up from its own context.
	struct ContextRef {
		SsaValue* allocation;
		int parents;
	};

	std::optional<ContextRef> contextOf(SsaValue* value);
	std::optional<ContextRef> parentOf(SsaValue* allocation);
	bool isOwnContext(SsaValue* value) const;
	bool isParam(const std::string& name, SsaValue* value) const;
	bool mayBeContext(SsaValue* value);
	void addClosureWrite(std::optional<ContextRef> context, const FieldPath& path);
	std::set<FieldPath> pathsToThisFrom(ContextRef context);

	const FunctionInstructions& code;
	AnalyzedFnData& analyzed;
	bool isRecovered;
	std::set<FieldPath> pathsToCapturedThis;
	ContextWrites writes;
	std::map<SsaValue*, std::optional<ContextRef>> contextOfValue;
	std::map<SsaValue*, std::map<int32_t, std::vector<StoreFieldInstr*>>> storesOfAllocation;
	std::map<SsaValue*, std::set<int32_t>> closureWritesOfAllocation;
	std::map<SsaValue*, std::set<FieldPath>> pathsOfValue;
};
