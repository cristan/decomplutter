#pragma once
#include "ExprDag.h"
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

// A variable that a function shares with the closures it creates. The code keeps it in a context.
struct CapturedVariable {
	std::string name;
	// Whether its only value is stored before every creation of a closure that captures it.
	bool isFinal;

	bool operator==(const CapturedVariable&) const = default;
};

// What a closure captures, by the paths from its context: the `this` of the method around it, with the method's class, and variables.
struct Captures {
	const DartClass* cls = nullptr;
	std::set<FieldPath> pathsToThis;
	std::map<FieldPath, CapturedVariable> variables;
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
	FunctionContexts(const FunctionInstructions& code, AnalyzedFnData& analyzed, bool isRecovered, const Captures& captures,
		const std::set<std::string>& namesInClosures, const std::function<ContextWrites(const DartFnBase*)>& writesOfClosure);

	const ContextWrites& Writes() const { return writes; }

	// Returns the paths from the value to the `this` of the method around it. The empty path means the value is `this`.
	std::set<FieldPath> PathsToThis(SsaValue* value);

	bool IsContext(SsaValue* value) { return contextOf(value).has_value(); }

	// Code gets a context from a closure, from another context's parent field, or by allocating or cloning one.
	bool MayBeContext(SsaValue* value) const;

	std::map<FieldPath, CapturedVariable> VariablesIn(SsaValue* context);

	std::optional<CapturedVariable> VariableAt(ILInstr* il);

	bool StoresParentOrThis(StoreFieldInstr* store);

	bool IsDeclaration(const StoreFieldInstr* store) const;

	std::vector<std::string> UndeclaredVariables(SsaValue* allocation) const;

	std::set<std::string> VariablesOfNewContexts() const;

	std::set<int> CapturedArgNumbers() const;

	std::set<std::string> VariableNames() const;

private:
	// allocation is null for the function's own context and its parents, and parents counts the steps up from its own context.
	struct ContextRef {
		SsaValue* allocation;
		int parents;
	};

	struct NewVariable : CapturedVariable {
		bool isParameter;
		// Named parameters have none.
		std::optional<int> argNumber;
		const StoreFieldInstr* declaration;
	};

	std::optional<ContextRef> contextOf(SsaValue* value);
	std::optional<ContextRef> parentOf(SsaValue* allocation);
	bool isOwnContext(SsaValue* value) const;
	bool isParam(const std::string& name, SsaValue* value) const;
	void addClosureWrite(std::optional<ContextRef> context, const FieldPath& path);
	std::set<FieldPath> pathsToThisFrom(ContextRef context);
	std::map<FieldPath, CapturedVariable> variablesFrom(ContextRef context);
	bool runsBetween(const SsaValue* allocation, const StoreFieldInstr* store, const std::function<bool(ILInstr*)>& predicate) const;
	bool isFinal(SsaValue* allocation, int32_t offset, const std::vector<StoreFieldInstr*>& stores);
	bool mayLeadTo(SsaValue* context, SsaValue* allocation);
	void nameVariables(const std::set<std::string>& namesInClosures);
	std::optional<ReturnValueRender> parameter(SsaValue* value) const;
	std::string nameOfValue(SsaValue* value) const;

	const FunctionInstructions& code;
	AnalyzedFnData& analyzed;
	bool isRecovered;
	const Captures& captures;
	ContextWrites writes;
	std::map<SsaValue*, std::optional<ContextRef>> contextOfValue;
	std::map<SsaValue*, std::map<int32_t, std::vector<StoreFieldInstr*>>> storesOfAllocation;
	std::map<SsaValue*, std::set<int32_t>> closureWritesOfAllocation;
	std::map<SsaValue*, std::set<FieldPath>> pathsOfValue;
	std::map<SsaValue*, std::map<int32_t, NewVariable>> newVariables;
};
