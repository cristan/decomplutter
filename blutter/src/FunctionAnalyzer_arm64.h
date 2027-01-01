#pragma once
#include "CodeAnalyzer.h"
#include "VarValue.h"
#include <source_location>
#include <unordered_set>

// auto revert ASM iterator to the current when pattern does not match or an exception occurs
class InsnMarker
{
public:
	explicit InsnMarker(AsmIterator& insn) : insn(insn), mark(insn.Current()) {}
	~InsnMarker() {
		if (mark)
			insn.SetCurrent(mark);
	}

	int64_t Take() {
		auto res = mark->address;
		mark = nullptr;
		return res;
	}

	cs_insn* Insn() {
		return mark;
	}

private:
	AsmIterator& insn;
	cs_insn* mark;
};

class InsnException
{
public:
	explicit InsnException(const char* cond, AsmIterator& insn, const std::source_location& location = std::source_location::current())
		: cond{ cond }, insn{ insn.Current() }, location{ location } {}

	std::string cond;
	cs_insn* insn;
	std::source_location location;
};

#define INSN_ASSERT(cond) \
  do {                    \
	if (!(cond)) throw InsnException(#cond, insn); \
  } while (false)

class FunctionAnalyzer
{
public:
	FunctionAnalyzer(AnalyzedFnData* fnInfo, DartFunction* dartFn, AsmInstructions& asm_insns, DartApp& app, CodeAnalyzer& codeAnalyzer)
		: fnInfo{ fnInfo }, dartFn{ dartFn }, asm_insns{ asm_insns }, app{ app }, codeAnalyzer{ codeAnalyzer } {}

	void asm2il();
	void joinInstanceOfTestsWithCache();
	void joinInstanceOfTestsWithClassIdRanges();
	const DartAbstractType* typeOfClassIds(const std::vector<ClassIdRange>& ranges, bool isNullable) const;

	// returns an instruction after the prologue
	void handlePrologue(AsmIterator& insItr, uint64_t endPrologueAddr);
	std::tuple<A64::Register, A64::Register> unboxParam(AsmIterator& insn, A64::Register expectedSrcReg = A64::Register{});
	struct StackArgumentLoad {
		arm64_reg dstReg;
		int offset;
	};
	StackArgumentLoad handleStackArgumentLoad(AsmIterator& insn, arm64_reg indexReg);
	void handleFixedParameters(AsmIterator& insn, arm64_reg paramCntReg, int paramCnt);
	void handleOptionalPositionalParameters(AsmIterator& insn, arm64_reg optionalParamCntReg);
	void handleOptionalNamedParameters(AsmIterator& insn, arm64_reg paramCntReg);
	void nameRequiredNamedParameters();
	void handleArgumentsDescriptorTypeArguments(AsmIterator& insn);
	void handleParameterRegisters(AsmIterator& insn);
	void addRegisterParameters(std::vector<FnParamInfo> params);
	void addParametersReadAtEntry();
	std::vector<A64::Register> parameterRegistersReadAtEntry();

	std::unique_ptr<StoreFrameSlotInstr> handleStoreLocal(AsmIterator& insn, A64::Register expectedSrcReg = A64::Register{});

	void handleVariableInitialization(AsmIterator& insn);
#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
	void handleClosureContext(AsmIterator& insn, arm64_reg firstParamReg);
	void handleDelayedTypeArguments(AsmIterator& insn, arm64_reg firstParamReg);
#endif
	void handleParameterMovesAndStores(AsmIterator& insn);
	void setFinalParameterLocations();
	std::unique_ptr<SetupParametersInstr> processPrologueParametersInstr(AsmIterator& insn, uint64_t endPrologueAddr);

	std::unique_ptr<EnterFrameInstr> processEnterFrameInstr(AsmIterator& insn);
	std::unique_ptr<LeaveFrameInstr> processLeaveFrameInstr(AsmIterator& insn);
	std::unique_ptr<AllocateStackInstr> processAllocateStackInstr(AsmIterator& insn);
	std::unique_ptr<CheckStackOverflowInstr> processCheckStackOverflowInstr(AsmIterator& insn);
	std::unique_ptr<AssertBooleanInstr> processAssertBooleanInstr(AsmIterator& insn);
	std::unique_ptr<ILInstr> processCallLeafRuntime(AsmIterator& insn);
	std::unique_ptr<ILInstr> processObjectPoolInstr(AsmIterator& insn);
	std::unique_ptr<LoadValueInstr> processLoadValueNoObjectPoolInstr(AsmIterator& insn);
	std::unique_ptr<LoadValueInstr> processLoadValueInstr(AsmIterator& insn);
	std::unique_ptr<ClosureCallInstr> processClosureCallInstr(AsmIterator& insn);
	std::unique_ptr<DynamicCallInstr> processDynamicCallInstr(AsmIterator& insn);
	std::unique_ptr<MoveRegInstr> processMoveRegInstr(AsmIterator& insn);
	std::unique_ptr<DecompressPointerInstr> processDecompressPointerInstr(AsmIterator& insn);
	std::unique_ptr<SaveRegisterInstr> processSaveRegisterInstr(AsmIterator& insn);
	std::unique_ptr<RestoreRegisterInstr> processLoadSavedRegisterInstr(AsmIterator& insn);
	std::unique_ptr<ILInstr> processFrameSlotInstr(AsmIterator& insn);
	std::unique_ptr<MoveArgumentInstr> processMoveArgumentInstr(AsmIterator& insn);
	std::unique_ptr<LoadStackSlotInstr> processLoadStackSlotInstr(AsmIterator& insn);
	std::unique_ptr<MoveRegInstr> processMoveValueInstr(AsmIterator& insn);
	std::unique_ptr<FfiCallInstr> processFfiCallInstr(AsmIterator& insn);
	std::unique_ptr<CallMathFunctionInstr> processPowInstr(AsmIterator& insn);
	std::unique_ptr<ToIntInstr> processDoubleToIntInstr(AsmIterator& insn);
	std::unique_ptr<ToIntInstr> processBigIntToIntInstr(AsmIterator& insn);
	std::unique_ptr<Int64ToDoubleInstr> processSmiToDoubleInstr(AsmIterator& insn);
	std::unique_ptr<ILInstr> processDoubleInstr(AsmIterator& insn);
	std::unique_ptr<InitAsyncInstr> processInitAsyncInstr(AsmIterator& insn);
	std::unique_ptr<CallInstr> processCallInstr(AsmIterator& insn);
	std::unique_ptr<CallInstr> processCallThroughLrInstr(AsmIterator& insn);
	std::unique_ptr<ThrowRuntimeErrorInstr> processThrowRuntimeErrorInstr(AsmIterator& insn);
	std::unique_ptr<GdtCallInstr> processGdtCallInstr(AsmIterator& insn);
	std::unique_ptr<ReturnInstr> processReturnInstr(AsmIterator& insn);
	std::unique_ptr<TestTypeInstr> processTestTypeInstr(AsmIterator& insn);
	std::unique_ptr<BranchIfSmiInstr> processBranchIfSmiInstr(AsmIterator& insn);
	std::unique_ptr<LoadClassIdInstr> processLoadClassIdInstr(AsmIterator& insn);
	std::unique_ptr<BoxInt64Instr> processBoxInt64Instr(AsmIterator& insn);
	static std::unique_ptr<LoadInt32Instr> processLoadInt32FromBoxOrSmiInstrFromSrcReg(AsmIterator& insn, A64::Register expectedSrcReg = A64::Register{});
	std::unique_ptr<LoadInt32Instr> processLoadInt32FromBoxOrSmiInstr(AsmIterator& insn);
	std::unique_ptr<LoadTaggedClassIdMayBeSmiInstr> processLoadTaggedClassIdMayBeSmiInstr(AsmIterator& insn);
	std::unique_ptr<ILInstr> processLoadFieldTableInstr(AsmIterator& insn);
	std::unique_ptr<AllocateObjectInstr> processTryAllocateObject(AsmIterator& insn);
	std::unique_ptr<WriteBarrierInstr> processWriteBarrierInstr(AsmIterator& insn);
	std::unique_ptr<StoreArrayElementInstr> processStoreConstantInListInstr(AsmIterator& insn);
	std::unique_ptr<StoreArrayElementInstr> processStoreInListInstr(AsmIterator& insn);
	std::unique_ptr<ILInstr> processElementAtRegisterIndex(AsmIterator& insn);
	std::unique_ptr<ILInstr> processAccessAtFixedOffset(AsmIterator& insn);
	std::unique_ptr<ILInstr> processElementAtDataPointer(AsmIterator& insn);
	std::unique_ptr<ILInstr> processLoadStore(AsmIterator& insn);
	bool isDataPointer(AsmIterator& insn, uint64_t accessAddr, A64::Register reg);
	std::unique_ptr<CompareInstr> processNullableIntComparison(AsmIterator& insn);
	std::unique_ptr<CompareInstr> processIdenticalInstr(AsmIterator& insn);
	std::unique_ptr<CompareInstr> processCompareInstr(AsmIterator& insn);
	std::unique_ptr<ConditionalBranchInstr> processConditionalBranchInstr(AsmIterator& insn);
	std::unique_ptr<BinaryOpInstr> processBinaryOpInstr(AsmIterator& insn);
	std::unique_ptr<UnaryOpInstr> processUnaryOpInstr(AsmIterator& insn);
	std::unique_ptr<SelectInstr> processSelectInstr(AsmIterator& insn);
	intptr_t guardedClassId(AsmIterator& insn, uint64_t accessAddr, A64::Register objReg);

	// The class of the list that an allocation stub put in a register, when the access reading it can
	// only have been reached from that allocation.
	intptr_t classIdOfNewList(AsmIterator& insn, uint64_t accessAddr, A64::Register objReg);
	const std::unordered_set<uint64_t>& branchTargets();
	std::unordered_set<uint64_t> branchTargetAddrs;
	bool branchTargetsBuilt{ false };

	struct ObjectPoolInstr {
		// dstReg is srcReg when isWrite is true
		A64::Register dstReg;
		VarItem item{};
		bool isWrite;
		bool IsSet() const { return dstReg.IsSet(); }
	};

private:
	void setAsmTextDataPool(uint64_t addr, uint64_t offset) {
		auto& asm_text = fnInfo->asmTexts.AtAddr(addr);
		asm_text.dataType = AsmText::PoolOffset;
		asm_text.poolOffset = offset;
	}
	void setAsmTextDataBoolean(uint64_t addr, bool b) {
		auto& asm_text = fnInfo->asmTexts.AtAddr(addr);
		asm_text.dataType = AsmText::Boolean;
		asm_text.boolVal = b;
	}
	bool isJumpOutOfFunction(const AsmIterator& insn) const;
	void setCallTarget(uint64_t addr, uint64_t callAddress) {
		auto& asm_text = fnInfo->asmTexts.AtAddr(addr);
		asm_text.dataType = AsmText::Call;
		asm_text.callAddress = callAddress;
		fnInfo->MachineInstrAt(addr).branchTarget = callAddress;
	}

	ObjectPoolInstr getObjectPoolInstruction(AsmIterator& insn);
	std::unique_ptr<JumpThroughTableInstr> processJumpThroughTableInstr(AsmIterator& insn, uint64_t loadAddr, const ObjectPoolInstr& tableLoad);
	DartFnBase* getBranchLinkTarget(AsmIterator& insn);
	void printInsnException(InsnException& e);

	AnalyzedFnData* fnInfo;
	DartFunction* dartFn;
	AsmInstructions& asm_insns;
	DartApp& app;
	CodeAnalyzer& codeAnalyzer;
	uint64_t firstJumpBackTarget{ 0 }; // 0 when no instruction jumps back
};

std::unique_ptr<VarValue> ObjectInPool(DartApp& app, intptr_t index);
bool isThreadLoad(const AsmIterator& insn, std::string_view threadField);
bool decompressesPointer(const AsmIterator& insn);
void handleDecompressPointer(AsmIterator& insn, arm64_reg reg);
bool isRegisterMove(const AsmIterator& insn);
bool writesFirstOperand(const AsmIterator& i);
