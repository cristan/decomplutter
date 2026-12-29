#pragma once
#include "DartDispatchTable.h"
#include "il.h"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

class DartClass;
class DartNames;
class EvaluationOrder;
class FunctionContexts;
class FunctionInstructions;
class Operations;
struct DecompilationContext;
struct PassedArgument;
struct SsaReachingDefs;
struct SsaValue;

struct ClassIdBranch {
	int64_t firstId;
	int64_t lastId;
	int blockWhereInRange;
	int blockWhereOutsideRange;
};

// Works out what a function's values are: the class of an object, and whether a value is an int, a bool or a double.
class ValueTypes {
public:
	ValueTypes(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const Operations& operations, const EvaluationOrder& order);

	const DartClass* ClassOfThisOrCreatedObject(SsaValue* value);
	// Returns the object's class or one of its supertypes, or null when none is known.
	const DartClass* ClassOf(SsaValue* value);
	// Uses the types that the app kept, those in the source of Flutter and the Dart SDK, and the objects that called functions return.
	const DartClass* DeclaredClassOf(SsaValue* value);
	const DartClass* ClassWithFieldsOf(SsaValue* object);
	// Like ClassWithFieldsOf, but when that class lacks the field, returns the one that earlier class checks leave.
	const DartClass* ClassWithFieldAt(SsaValue* object, int32_t offset, uint64_t addr);
	bool NeedsCastTo(const DartClass& cls, SsaValue* object, bool isInPromotableVariable, uint64_t addr, const DartNames& names);
	// Like ClassOf, but also knows the class of ints and constants.
	const DartClass* ClassOfArgument(SsaValue* value);
	// Leaves out the members that the receiver's class or the arguments rule out.
	std::set<DispatchedMember> MembersCalledBy(const GdtCallInstr* call);

	bool HasSignature() const { return !signature.IsNull(); }
	bool IsKnownClosure(SsaValue* value) const;
	std::optional<dart::RecordShape> ShapeOfRecordParameter(SsaValue* value) const;
	bool IsKnownInt(SsaValue* value) const;
	bool IsIntOnSomePath(SsaValue* value) const;
	bool IsKnownBool(SsaValue* value) const {
		std::set<SsaValue*> visited;
		return isKnownBool(value, visited);
	}
	std::string StaticTypeOfInt(SsaValue* value, std::set<SsaValue*> joinedInts) const;
	bool MayBeUnboxedInt(const CompareInstr* compare, const CompareInstr::Operand& operand) const;
	// Returns null when the value isn't a constant int, or when it isn't known whether that is a Smi.
	std::optional<int64_t> ReturnedInt(const SsaValue* value) const;
	// Returns the int that a path sets a joined value to, or null when that isn't known.
	std::optional<int64_t> AssignedInt(SsaValue* joinedValue, const SsaValue* assigned) const;
	// Writes `4 /* or 2 */` when it isn't known whether the register holds the int itself or an object, which holds twice the int.
	std::string ConstantIntAt(uint64_t addr, A64::Register reg, SsaValue* value, int64_t constant);
	bool UnboxesDouble(const LoadFieldInstr& load);
	// Returns whether it isn't known if this reads a field or the number of a double.
	bool ReadsFieldOrDouble(const LoadFieldInstr& load);

private:
	const FunctionInstructions& code;
	const SsaReachingDefs& reaching;
	const dart::FunctionType& signature;
	std::set<SsaValue*> returnedValues;
	const DecompilationContext& decompilationContext;
	FunctionContexts& contexts;
	const Operations& operations;
	const EvaluationOrder& order;
	std::map<SsaValue*, const DartClass*> classOfJoinedValues;
	// By object, and by the block that ends with the branch.
	const std::map<const SsaValue*, std::map<int, ClassIdBranch>> classIdBranches;
	std::map<const SsaValue*, std::vector<std::set<int64_t>>> possibleIdRangesOf;
	std::map<std::pair<const SsaValue*, int>, const DartClass*> remainingClassInBlock;

	bool isKnownBool(SsaValue* value, std::set<SsaValue*>& visited) const;
	const DartClass* classOfJoinedValue(SsaValue* joinedValue);
	std::vector<std::set<int64_t>> possibleIdRangesInBlocks(const std::map<int, ClassIdBranch>& branches) const;
	// Returns the closest shared superclass of the classes that earlier branches leave, or null when they rule out none.
	const DartClass* remainingClassAt(SsaValue* object, uint64_t addr);
	const DartClass* classWithFieldReadBy(const LoadFieldInstr& load);
	const DartClass* classOfReceiver(const GdtCallInstr* call);
	std::set<DispatchedMember> membersCalledOn(const DartClass* receiverClass, const GdtCallInstr* call);
	std::vector<PassedArgument> argumentsAfterReceiver(const GdtCallInstr* call);
	const DartClass* declaredClassOfResult(const GdtCallInstr* call);
	const dart::AbstractType& declaredParameterType(int argNumber) const;
	const dart::AbstractType& declaredTypeOfParameter(SsaValue* value) const;
	bool isDoubleInSomeCall(SsaValue* object);
	// Returns whether they are the same value or from the same field, and the function doesn't check the class of either.
	bool haveSameDeclaredType(const SsaValue* value, const SsaValue* other) const;
	// Returns the types that this function stores in the field.
	// When the object's class is known and the one that declares the field isn't generic, those of all functions.
	std::set<const DartClass*> typesStoredInFieldReadBy(const LoadFieldInstr& load);
	bool isElementOfConstantDoubleList(SsaValue* object) const;
};
