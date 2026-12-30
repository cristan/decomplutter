#pragma once
#include "DartText.h"
#include "FunctionCfg.h"
#include "Loops.h"
#include "Ssa.h"
#include "il.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <vector>

class AnalyzedFnData;
class DartApp;
class DartClass;
class DartFunction;
struct FnParams;

// Returns whether the instruction calls the stub that allocates an object of a class that the VM doesn't predefine, which only fills it with null.
bool allocatesObject(ILInstr* il);
DartFunction* calledFunction(ILInstr* il);

bool allocatesClosure(ILInstr* il);

bool allocatesContext(ILInstr* il);

bool allocatesRecord(ILInstr* il);

bool clonesContext(ILInstr* il);

// Returns kIllegalCid when the instruction doesn't create a list.
intptr_t classIdOfListCreatedBy(ILInstr* il);

int64_t listElementSize(intptr_t classId);

// Calls that only allocate don't count, as those can't change a field.
bool callsOrStoresField(ILInstr* il);

// The compare whose two values the branch at the end of a block tests for equality, and the address where the code goes on when they are equal.
struct EqualityBranch {
	CompareInstr* compare;
	uint64_t targetWhereEqual;
};

// A comparison of an index with a length, after which the code throws a RangeError when the index is negative or too large.
struct IndexComparison {
	const CompareInstr* compare;
	ILInstr* branch;
	ILInstr* throwingCall;
};

// A check that typed data isn't unmodifiable, which code does before it writes an element.
struct WritableCheck {
	SsaValue* object;
	std::set<uint64_t> instructionAddrs;
};

// Whether an object's class id is in a range, such as the ids of int's classes for `x is int`.
struct ClassIdTest {
	const LoadClassIdInstr* load;
	const ILInstr* classIdReader;
	int64_t firstId;
	int64_t lastId;
	bool holdsOutsideRange;
};

struct NullCheck {
	SsaValue* value;
	uint64_t compareAddr;
	std::set<uint64_t> instructionAddrs;
};

// The int that a `switch` jumps on, and the one that belongs to the table's first entry.
struct SwitchedInt {
	SsaValue* value;
	int64_t first;
	// The instructions that turn the int into an index in the table.
	std::set<uint64_t> instructionAddrs;
};

// A check whether an int is at least or at most a constant.
struct RangeCheck {
	// The lowest and the highest int for which it holds.
	int64_t first;
	int64_t last;
	std::set<uint64_t> instructionAddrs;
};

// An object that a function allocates, and the stores that always set its fields before the function uses the object for anything else.
struct InitializedObject {
	SsaValue* object;
	// By the offsets of the fields.
	std::map<int32_t, StoreFieldInstr*> storeOfField;
	// The addresses of the allocation, the stores and their write barriers.
	std::set<uint64_t> instructionAddrs;
	// The offsets of the fields that the function sets after another use or on some paths, even if storeOfField has them too.
	std::set<int32_t> offsetsSetLater;

	bool HasFieldOnlySetLater() const { return std::ranges::any_of(offsetsSetLater, [&](int32_t offset) { return !storeOfField.contains(offset); }); }
};

// An instruction that reads a register, such as a call or the store that puts an argument on the stack.
struct RegisterRead {
	uint64_t addr;
	A64::Register reg;
};

// Returns the values and, for each that depends on the path, what it can be on each path.
std::set<SsaValue*> PossibleValuesOf(std::vector<SsaValue*> values);

struct ListLength {
	std::optional<int64_t> constant;
	A64::Register reg;
	// Null for a constant.
	SsaValue* value;
};

// A function with its instructions, what can run between them, and the values and constants they read from registers and the stack.
class FunctionInstructions {
public:
	FunctionInstructions(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const SsaReachingDefs& reaching);

	DartFunction& Function() const;
	const FnParams& Params() const;
	const DartApp& App() const;
	const AnalyzedFnData& AnalyzedData() const { return analyzed; }

	const FunctionCfg& Cfg() const { return cfg; }
	// Leaves out blocks that need no Dart, such as slow paths.
	const std::vector<ILInstr*>& All() const { return instructionsWithDart; }
	const SsaReachingDefs& Reaching() const { return reaching; }
	const Loops& AllLoops() const { return loops; }

	int BlockOf(uint64_t addr) const { return cfg.BlockOf(addr); }

	// Returns whether the value is the number of type arguments that the function was called with, as its arguments descriptor gives it.
	bool IsTypeArgumentCount(const SsaValue* value) const;

	// Returns null when no instruction starts at the address.
	ILInstr* InstructionAt(uint64_t addr) const;
	ILInstr* InstructionContaining(uint64_t addr) const;
	// Returns whether the instruction can throw, other than because the app is out of memory or stack space.
	bool MayThrow(ILInstr* il) const;
	std::optional<int> CatchBlockAfterErrorIn(const ILInstr* il) const;

	template <typename T>
	T* InstructionOfKindAt(uint64_t addr, ILInstr::ILKind kind) const {
		ILInstr* il = InstructionAt(addr);
		return il != nullptr && il->Kind() == kind ? static_cast<T*>(il) : nullptr;
	}

	ILInstr* DefinitionOf(const SsaValue* value) const;
	// Returns the instruction that loads the value from a field of an object, or null when the value comes from something else.
	LoadFieldInstr* FieldLoadOf(const SsaValue* value) const;
	LoadStaticFieldInstr* StaticFieldLoadOf(const SsaValue* value) const;
	// Returns whether the instruction loads the length of a string, list or typed data.
	bool ReadsLength(const LoadFieldInstr& load) const;
	// Objects of other classes can have an unboxed double where a boxed double has its value.
	static bool MayUnboxDouble(const LoadFieldInstr& load);
	StoreFieldInstr* StoreInBoxedDouble(const SsaValue* value) const;
	bool IsUnreadBoxedDouble(const SsaValue* value) const;
	// Returns whether the value is an object that the function makes for a double, or a constant double.
	bool IsBoxedDouble(const SsaValue* value) const;
	bool IsBoxedDoubleAt(uint64_t addr, A64::Register reg) const;
	SsaValue* ObjectWithClassReadBy(const ILInstr* il) const;
	bool ReadsClassOf(const SsaValue* object) const;

	// Returns the value that the instruction at the address reads from the register, or null when the SSA doesn't track that read.
	SsaValue* ValueReadAt(uint64_t addr, A64::Register reg) const;
	// Throws when no call that can run is at the address.
	SsaValue* ResultOfCallAt(uint64_t addr) const;
	const VarValue* LoadedConstant(const SsaValue* value) const;
	// Returns the value that an instruction boxed or unboxed to make this one, or else the value itself.
	SsaValue* WithoutIntConversion(SsaValue* value) const;
	// For a value that depends on the path, includes what it can be on each path.
	std::set<SsaValue*> ReturnedValues() const;
	// Returns null when the instruction creates no object, or one of a class that the VM predefines. The instruction can be null.
	DartClass* ClassOfObjectCreatedBy(ILInstr* il) const;
	// Returns null when the first argument of the call isn't an object that the function creates.
	DartClass* ClassOfObjectConstructedBy(CallInstr* call) const;
	// Returns kIllegalCid when the object isn't a list that the function creates.
	intptr_t ClassIdOfCreatedList(const SsaValue* object) const;
	std::optional<ListLength> LengthOfListCreatedBy(ILInstr* il) const;
	// Returns nothing unless every record that the value can be is a constant or created by this function, all with the same shape.
	std::optional<dart::RecordShape> ShapeOfRecord(SsaValue* value) const;
	dart::RecordShape ShapeOfRecordCreatedBy(CallInstr* allocation) const;
	// Returns false for a store in typed data, where 32 bits can be part of an unboxed int.
	bool StoresObject(const StoreFieldInstr& store) const;
	// With compressed pointers, returns whether the value comes from a field that holds an address or a number instead of an object.
	bool IsReadFromUnboxedField(const SsaValue* value) const;
	bool ReadsLengthOfTypedData(const SsaValue* object) const;
	// Returns the int that the store puts in the field or list when the code loads it as an immediate.
	std::optional<int64_t> ConstantIntStoredBy(const StoreFieldInstr& store) const;
	std::optional<int64_t> ConstantIntStoredBy(const StoreArrayElementInstr& store) const;
	// The class is kIllegalCid when it isn't known.
	std::optional<int64_t> ConstantIntStoredInTypedData(uint64_t storeAddr, A64::Register valReg, uint32_t size, intptr_t classId) const;
	// Returns null when the instruction creates no closure or when the closure isn't known.
	const VarFunctionObject* FunctionOfClosure(ILInstr* il) const;
	// Returns `tornOffCode` of the closure that the instruction creates, or null.
	const DartFunction* MethodTornOffBy(ILInstr* il) const;
	bool CapturesContext(ILInstr* closureAllocation) const;
	// Returns nothing when the instruction creates no closure or when the closure isn't known.
	std::optional<CreatedClosure> ClosureCreatedBy(ILInstr* il) const;
	// Returns the register in which the function gets the value from its callers, unset when it gets it in no register.
	A64::Register ArgumentRegisterOf(const SsaValue& value) const;
	// Returns the value that the register has when the function is called, or null when it isn't known.
	SsaValue* ArgumentIn(const ILInstr* call, A64::Register reg) const { return ValueOf({ call->Start(), reg }); }
	SsaValue* ValueOf(const RegisterRead& read) const;
	bool IsOnlyUsedBy(const SsaValue* value, const std::set<uint64_t>& instructionAddrs) const;
	// Returns whether no other call or store runs between the first and the last instruction, and whether both always run together.
	bool RunsNothingElseBetween(const std::set<uint64_t>& instructionAddrs) const;
	// Returns the value of the call's first argument, such as the receiver, or null when it isn't known.
	SsaValue* FirstArgument(ILInstr* call) const;
	// Dart before 3.13 passes them as the first argument.
	std::optional<RegisterRead> ReadOfFactoryTypeArguments(const ILInstr* call) const;

	// A field store that is part of an operation counts as a use of the object.
	InitializedObject ObjectAllocatedBy(const CallInstr* allocation, const std::function<bool(uint64_t)>& isInOperation = [](uint64_t) { return false; }) const;

	// Returns the constant that the register holds at the address, when the instruction that last wrote the register loaded one.
	VarValue* ConstantReadAt(uint64_t addr, A64::Register reg) const;
	// Like ConstantReadAt, but also returns null and 0 from the registers that always hold them.
	const VarValue* ConstantOf(const RegisterRead& read) const;
	// Returns the store of the call's stack argument in the slot, counted in words above SP.
	std::optional<RegisterRead> ReadOfStackArgument(const ILInstr* call, int slot) const;
	// Counts the receiver as an argument.
	std::optional<RegisterRead> ReadOfArgument(const ILInstr* call, int index) const;
	const VarValue* ArgumentConstant(const ILInstr* call, int index) const;
	// Returns the constant the call takes as the stack argument in the slot, counted in words above SP.
	const VarValue* StackArgumentConstant(const ILInstr* call, int slot) const;
	std::optional<int64_t> ImmediateReadAt(uint64_t addr, const CompareInstr::Operand& operand) const;

	std::span<const std::unique_ptr<ILInstr>> InstructionsBetween(uint64_t start, uint64_t end) const;
	std::span<const std::unique_ptr<ILInstr>> InstructionsIn(int block) const { return InstructionsBetween(blocks[block].startAddr, cfg.BlockEnd(block)); }

	// By address, except that a block comes after all blocks that lead to it from outside its loop.
	std::vector<ILInstr*> InExecutionOrder() const;
	std::span<const MachineInstr> MachineInstructionsOf(const ILInstr* il) const;
	bool IsReachable(uint64_t addr) const { return BlockOf(addr) >= 0 && cfg.Idom()[BlockOf(addr)] != -1; }
	bool MayReturnValue(ILInstr* il) const;
	bool MayReturnDoubleIn(A64::Register reg, ILInstr* il) const { return reg == A64::Register::V0 && MayReturnValue(il); }
	bool ReadsFlags(const ILInstr* il) const;
	// Calls of Dart and runtime functions count as writers. Null stands for the function's caller, or the runtime before a catch block.
	std::set<ILInstr*> LastWritersBefore(uint64_t addr, const std::function<bool(ILInstr*)>& writes) const;
	std::set<ILInstr*> LastWritersOf(A64::Register reg, uint64_t addr) const;
	bool WritesRegister(ILInstr* il, A64::Register reg) const;
	bool AlwaysRunsBefore(uint64_t addr, uint64_t laterAddr) const;
	bool AlwaysRunTogether(int earlierBlock, int laterBlock) const;
	bool MarksLateFieldAsNotSet(const StoreFieldInstr& store) const;
	bool ComparesWithSentinel(const CompareInstr& compare) const;
	// Returns false when no single store sets the field on every path.
	bool IsFieldAlwaysSetAfter(const StoreFieldInstr& store) const;

	// Returns whether an instruction for which the predicate holds can run after the one at `from` last ran and before the one at `to` does.
	bool AnyInstructionBetween(uint64_t from, uint64_t to, const std::function<bool(ILInstr*)>& predicate) const;
	bool HasStackArguments(const ILInstr* call) const;
	// Returns null when the call doesn't pass one.
	dart::ArrayPtr ArgumentsDescriptor(const ILInstr* call) const;
	// Returns the slot, counted in words above SP, in which the call passes its receiver.
	std::optional<int> SlotOfReceiver(const GdtCallInstr* call) const;
	// Returns the slot, counted in words above SP, of the first argument that the call passes on the stack.
	// Type arguments, which come in the slot above it, don't count.
	std::optional<int> SlotOfFirstStackArgument(const ILInstr* call) const;
	// Returns the slot of the type arguments of a call to a generic function, which takes all its arguments on the stack.
	std::optional<int> SlotOfTypeArguments(const ILInstr* call) const;

	// Returns the instruction that last wrote the register before the address, on every path to it,
	// or nothing when paths differ or a call may have changed the register.
	// A register a block saves on the stack and restores keeps its value across what runs in between.
	const MachineInstr* LastWriteOfRegister(A64::Register reg, uint64_t addr) const;
	// A load from the stack counts between a class id load and its dispatch table call.
	// Elsewhere, it counts only when HoldsValueMadeFor returns true.
	bool IsWrittenOnlyFor(const ILInstr* call, A64::Register reg) const;
	// Returns whether only the call can read the register's value,
	// and compiled code wouldn't make it for nothing, unlike a move or a lone constant.
	bool HoldsValueMadeFor(const ILInstr* call, A64::Register reg) const;
	// Returns whether the register still holds a value that code before the call read,
	// and that was copied to another register to pass it.
	bool IsLeftoverOfCopiedArgument(const ILInstr* call, A64::Register reg) const;
	// Returns whether every path to the instruction may leave a value in the register, such as a double that the last call returned.
	bool MayHoldValueWrittenSinceCall(A64::Register reg, uint64_t addr, bool heldAtEntry) const;

	CompareInstr* CompareReadBy(const ILInstr* il) const;
	LoadClassIdInstr* ClassIdLoadReadAt(uint64_t addr, A64::Register reg) const;
	std::optional<ClassIdTest> ClassIdTestReadBy(const ILInstr* il, arm64_cc cc) const;
	// Returns whether the object is a number after a class check, such as `is num`, or null when the code can reach the address without one.
	std::optional<bool> IsCheckedToBeNumber(const SsaValue* object, uint64_t addr) const;
	CompareDoubleInstr* DoubleCompareReadBy(const ILInstr* il) const;
	bool IsNestedSelect(const SelectInstr* select) const;
	// Returns the first operand of the branch's condition, followed by what each was loaded, converted or calculated from.
	std::vector<SsaValue*> ValuesInFirstOperand(const ConditionalBranchInstr* branch) const;
	// Returns nothing when the block doesn't end in a branch on whether two values are equal.
	std::optional<EqualityBranch> EqualityBranchAtEndOf(int block) const;
	std::optional<NullCheck> NullCheckAtEndOf(int block) const;
	std::vector<uint64_t> NullComparisonsOf(const SsaValue* value) const;
	std::optional<IndexComparison> IndexComparisonAtEndOf(int block) const;
	std::optional<WritableCheck> WritableCheckAtEndOf(int block) const;
	SwitchedInt IntSwitchedOnBy(const JumpThroughTableInstr* jump) const;
	// Returns the range that the int must be in for the block to continue to `next`, if the block ends in such a check.
	std::optional<RangeCheck> RangeCheckAtEndOf(int block, int next, SsaValue* number) const;

private:
	const AnalyzedFnData& analyzed;
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const std::vector<MachineInstr>& machineInstrs;
	const SsaReachingDefs& reaching;
	Loops loops;
	std::vector<ILInstr*> instructionsWithDart;
	std::unordered_map<uint64_t, ILInstr*> ilAt;
	// The index in machineInstrs of each block's first instruction, and after those, the number of instructions.
	std::vector<size_t> firstIndexOfBlock;
	mutable std::map<int, std::vector<bool>> knownBlocksAfter;
	mutable std::map<std::pair<int, int>, std::vector<bool>> knownBlocksBefore;
	mutable std::map<std::pair<int, int>, bool> knownCanRepeatWithout;
	std::unordered_map<const SsaValue*, StoreFieldInstr*> storeInBoxedDouble;
	std::unordered_set<uint64_t> addrsOfLengthLoadsInIndexChecks;

	void findBoxedDoubles();
	void findLengthLoadsInIndexChecks();
	std::optional<int64_t> constantIntStoredAt(uint64_t storeAddr, A64::Register objReg, A64::Register valReg, uint32_t size) const;

	const std::vector<bool>& blocksAfter(int start) const;
	const std::vector<bool>& blocksBefore(int end, int stopBlock) const;
	bool canRepeatWithout(int block, int other) const;
	size_t indexOf(uint64_t addr) const;
	bool isReadDirectlyOrThroughPhis(const SsaValue* value) const;
	bool canOnlyBeReadBy(const ILInstr* call, A64::Register reg, const ILInstr* writer) const;
	ILInstr* flagsSetterReadBy(const ILInstr* il) const;
	const MachineInstr* lastWriteOfRegister(A64::Register reg, int block, size_t endIndex, std::map<int, const MachineInstr*>& writeReachingBlock) const;
};

bool ReturnsInR0(const std::vector<MachineInstr>& code);
