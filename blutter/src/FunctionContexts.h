#pragma once
#include "DartLiterals.h"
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

// The offsets of the fields that lead from one object to another, such as {0xc, 0x10} for `context.field_c.field_10`.
using FieldPath = std::vector<int32_t>;

// A variable that a function shares with the closures it creates. The code keeps it in a context.
struct CapturedVariable {
	std::string name;
	// Whether its only value is stored before every creation of a closure that captures it.
	bool isFinal;
	bool isDouble;
	// The class of its only value, or null when that isn't known or the variable gets several values.
	const DartClass* cls;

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

// The contexts that a function reads and writes: its own context, if it is a closure but not a tear-off, the contexts it allocates, and their parents.
class FunctionContexts {
public:
	FunctionContexts(const FunctionInstructions& code, const Captures& captures,
		const std::set<std::string>& namesInClosures, const std::function<ContextWrites(const DartFnBase*)>& writesOfClosure);

	const ContextWrites& Writes() const { return writes; }

	// Returns the class of `this`, or null when there is none or it isn't known. A closure has that of the method around it.
	const DartClass* ThisClass() const { return thisClass; }
	// Also returns false for a `this` whose class isn't known, so ThisClass isn't null when this returns true.
	bool IsThis(SsaValue* value);

	// Returns the offsets of the fields of `this` that the code reads or sets, except the one with its type arguments.
	std::set<int32_t> FieldsOfThis();

	bool IsContext(SsaValue* value) { return contextOf(value).has_value(); }

	std::optional<std::string> TextOf(SsaValue* value);

	// Code gets a context from a closure, from another context's parent field, or by allocating or cloning one.
	bool MayBeContext(SsaValue* value) const;

	// Returns the captures of a closure that is created with this context.
	Captures CapturesIn(SsaValue* context);

	std::optional<CapturedVariable> VariableAt(ILInstr* il);

	bool StoresParentOrThis(StoreFieldInstr* store);

	bool IsDeclaration(const StoreFieldInstr* store) const;

	std::vector<std::string> UndeclaredVariables(SsaValue* allocation) const;

	std::string DeclarationsOfNewVariables();

	bool IsAllocatedInLoop(const SsaValue* allocation) const;

	std::set<int> CapturedArgNumbers() const;

	std::set<std::string> VariableNames() const;

private:
	// allocation is null for the function's own context and its parents, and parents counts the steps up from its own context.
	struct ContextRef {
		SsaValue* allocation;
		int parents;

		bool operator==(const ContextRef&) const = default;
	};

	struct NewVariable : CapturedVariable {
		bool isParameter;
		// Named parameters have none.
		std::optional<int> argNumber;
		const StoreFieldInstr* declaration;
	};

	// Returns the paths from the value to the `this` of the method around it. The empty path means the value is `this`.
	std::set<FieldPath> pathsToThis(SsaValue* value);
	std::map<FieldPath, CapturedVariable> variablesIn(SsaValue* context);
	std::optional<ContextRef> contextOf(SsaValue* value);
	bool isResultOf(bool (*isWantedCall)(ILInstr*), const SsaValue* value) const;
	std::optional<ContextRef> originalContextOf(SsaValue* value);
	bool isPerIteration(const SsaValue* allocation);
	std::optional<ContextRef> parentOf(SsaValue* allocation);
	bool isTearOff() const;
	bool isInClosureContextField(SsaValue* value) const;
	bool isParam(const std::string& name, SsaValue* value) const;
	void addClosureWrite(std::optional<ContextRef> context, const FieldPath& path);
	std::set<FieldPath> pathsToThisFrom(ContextRef context);
	std::map<FieldPath, CapturedVariable> variablesFrom(ContextRef context);
	bool runsBetween(const SsaValue* allocation, const StoreFieldInstr* store, const std::function<bool(ILInstr*)>& predicate) const;
	bool isFinal(SsaValue* allocation, int32_t offset, const std::vector<StoreFieldInstr*>& stores);
	bool mayLeadTo(SsaValue* context, SsaValue* allocation);
	void nameVariables(const std::set<std::string>& namesInClosures);
	std::optional<ReturnValueRender> parameter(SsaValue* value) const;
	const DartClass* classOf(SsaValue* value) const;
	std::string nameOfValue(SsaValue* value) const;

	const FunctionInstructions& code;
	const Captures& captures;
	const DartClass* thisClass;
	ContextWrites writes;
	std::map<SsaValue*, std::optional<ContextRef>> contextOfValue;
	std::map<SsaValue*, std::map<int32_t, std::vector<StoreFieldInstr*>>> storesOfAllocation;
	std::map<SsaValue*, std::set<int32_t>> closureWritesOfAllocation;
	std::map<SsaValue*, std::set<FieldPath>> pathsOfValue;
	std::map<SsaValue*, std::map<int32_t, NewVariable>> newVariables;
};
