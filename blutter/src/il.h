#pragma once
#include "DartField.h"
#include "Disassembler.h"
#include "VarValue.h"

// forward declaration
struct FnParams;

// The register an instruction loads a value into, with that value. Used to carry a
// constant forward to later reads of the register so a use site can show the value.
// An instruction that loads no value leaves the register unset.
struct RegisterLoad {
	A64::Register reg;
	VarValue* value;
};

// How an instruction affects the constants forwarded to a register's later reads: the
// register whose value to show here (read), the register it overwrites so a stale value
// is not carried on (written), a register it leaves holding a value nothing reads
// (clobbered), and whether it may clobber registers unpredictably (a call, an inline
// allocation).
struct RegisterEffect {
	A64::Register read;
	A64::Register written;
	A64::Register clobbered;
	bool clobbersAll;
};

inline std::string RegisterNames(const std::vector<A64::Register>& regs) {
	std::string names;
	for (const auto reg : regs)
		names += (names.empty() ? "" : ", ") + std::string(reg.Name());
	return names;
}

class ILInstr {
public:
	enum ILKind {
		Unknown = 0,
		EnterFrame,
		LeaveFrame,
		AllocateStack,
		CheckStackOverflow,
		AssertBoolean,
		CallLeafRuntime,
		LoadValue,
		ClosureCall,
		DynamicCall,
		MoveReg,
		DecompressPointer,
		SaveRegister,
		RestoreRegister,
		LoadFrameSlot,
		StoreFrameSlot,
		MoveArgument,
		LoadStackSlot,
		FfiCall,
		SetupParameters,
		InitAsync,
		GdtCall,
		Call,
		Return,
		BranchIfSmi,
		LoadClassId,
		LoadTaggedClassIdMayBeSmi,
		BoxInt64,
		LoadInt32,
		AllocateObject,
		LoadArrayElement,
		StoreArrayElement,
		LoadField,
		StoreField,
		LoadStaticField,
		StoreStaticField,
		WriteBarrier,
		TestType,
		InstanceOf,
		Compare,
		ConditionalBranch,
		JumpThroughTable,
		BinaryOp,
		UnaryOp,
		Select,
		BinaryDoubleOp,
		NegateDouble,
		Int64ToDouble,
		ConvertFloat32,
		CompareDouble,
		CallMathFunction,
		ToInt,
		ThrowRuntimeError,
	};

	ILInstr(const ILInstr&) = delete;
	ILInstr(ILInstr&&) = delete;
	ILInstr& operator=(const ILInstr&) = delete;
	virtual ~ILInstr() {}

	virtual std::string ToString() = 0;
	// The constant this instruction loads and its register, or an unset register when it loads no constant.
	// StoreObjectPool shares ILKind::LoadValue, but loads none.
	virtual RegisterLoad GetRegisterLoad() const { return { A64::Register{}, nullptr }; }
	// See RegisterEffect. Overridden by instructions that read, write, or preserve a
	// register; the conservative default drops every tracked value.
	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = true }; }
	ILKind Kind() const { return kind; }
	// Whether a dump shows it on a line above its assembly, which for the others would say the same.
	bool HasOwnLine() const {
		switch (kind) {
		case Unknown:
		case MoveReg:
		case LoadFrameSlot:
		case StoreFrameSlot:
		case LoadStackSlot:
		case CompareDouble:
			return false;
		default:
			return true;
		}
	}
	uint64_t Start() const { return addrRange.start; }
	uint64_t End() const { return addrRange.end; }
	AddrRange Range() const { return addrRange; }
	void SetStart(uint64_t addr) { addrRange.start = addr; }

protected:
	ILInstr(ILKind kind, AddrRange& addrRange) : addrRange(addrRange), kind(kind) {}
	ILInstr(ILKind kind, cs_insn* insn) : addrRange(insn->address, insn->address + insn->size), kind(kind) {}

	AddrRange addrRange;
	ILKind kind;
};

class UnknownInstr : public ILInstr {
public:
	UnknownInstr(cs_insn* insn, const MachineInstr& machineInstr) : ILInstr(Unknown, insn), machineInstr(machineInstr) {}

	virtual std::string ToString() {
		return "unknown";
	}

	const MachineInstr& machineInstr;
};

class EnterFrameInstr : public ILInstr {
public:
	// 2 assembly instructions (stp lr, fp, [sp, 8]!; mov fp, sp)
	EnterFrameInstr(AddrRange addrRange) : ILInstr(EnterFrame, addrRange) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return "EnterFrame";
	}
};

class LeaveFrameInstr : public ILInstr {
public:
	LeaveFrameInstr(AddrRange addrRange) : ILInstr(LeaveFrame, addrRange) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return "LeaveFrame";
	}
};

class AllocateStackInstr : public ILInstr {
public:
	AllocateStackInstr(AddrRange addrRange, uint32_t allocSize) : ILInstr(AllocateStack, addrRange), allocSize(allocSize) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return std::format("AllocStack({:#x})", allocSize);
	}

protected:
	uint32_t allocSize;
};

class CheckStackOverflowInstr : public ILInstr {
public:
	// 3 assembly instructions (ldr tmp, [THR, stack_limit_offset]; cmp sp, tmp; b.ls #overflow_branch)
	CheckStackOverflowInstr(AddrRange addrRange) : ILInstr(CheckStackOverflow, addrRange) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return "CheckStackOverflow";
	}
};

// Throws on a null condition, which Dart's `if` already does.
class AssertBooleanInstr : public ILInstr {
public:
	AssertBooleanInstr(AddrRange addrRange) : ILInstr(AssertBoolean, addrRange) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return "AssertBoolean";
	}
};

class MoveRegInstr : public ILInstr {
public:
	MoveRegInstr(AddrRange addrRange, A64::Register dstReg, A64::Register srcReg) : ILInstr(MoveReg, addrRange), dstReg(dstReg), srcReg(srcReg) {}

	virtual std::string ToString() {
		return std::format("{} = {}", dstReg.Name(), srcReg.Name());
	}

	A64::Register dstReg;
	A64::Register srcReg;
};

class CallLeafRuntimeInstr : public ILInstr {
public:
	CallLeafRuntimeInstr(AddrRange addrRange, uint64_t thrOffset, std::vector<std::unique_ptr<MoveRegInstr>> movesBeforeCall = {})
		: ILInstr(CallLeafRuntime, addrRange), thrOffset(thrOffset), movesBeforeCall(std::move(movesBeforeCall)) {}

	virtual std::string ToString();

	int32_t thrOffset;
	std::vector<std::unique_ptr<MoveRegInstr>> movesBeforeCall;
};

class LoadValueInstr : public ILInstr {
public:
	LoadValueInstr(AddrRange addrRange, A64::Register dstReg, VarItem val) : ILInstr(LoadValue, addrRange), dstReg(dstReg), val(std::move(val)) {}

	virtual std::string ToString() {
		return std::string(dstReg.Name()) + " = " + val.Name();
	}

	VarItem& GetValue() {
		return val;
	}

	virtual RegisterLoad GetRegisterLoad() const { return { dstReg, val.Value() }; }

	A64::Register dstReg;
	VarItem val;
};

class StoreObjectPoolInstr : public ILInstr {
public:
	StoreObjectPoolInstr(AddrRange addrRange, A64::Register srcReg, int64_t offset) : ILInstr(LoadValue, addrRange), srcReg(srcReg), offset(offset) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return std::format("[PP+{:#x}] = {}", offset, srcReg.Name());
	}

	A64::Register srcReg;
	int64_t offset;
};

class ClosureCallInstr : public ILInstr {
public:
	ClosureCallInstr(AddrRange addrRange, dart::ArrayPtr argumentsDescriptor) : ILInstr(ClosureCall, addrRange), argumentsDescriptor(argumentsDescriptor) {}

	virtual std::string ToString() {
		return "ClosureCall";
	}

	dart::ArrayPtr argumentsDescriptor;
};

class DynamicCallInstr : public ILInstr {
public:
	DynamicCallInstr(AddrRange addrRange, std::string selector, dart::ArrayPtr argumentsDescriptor)
		: ILInstr(DynamicCall, addrRange), selector(std::move(selector)), argumentsDescriptor(argumentsDescriptor) {}

	virtual std::string ToString() {
		return "r0 = dynamic call of " + selector + ", arguments descriptor " + VarArray(argumentsDescriptor).ToString();
	}

	// Such as `toInt`, `get:length`, `set:length`, or `implicit:call` for `callback(1)` on a `dynamic callback`.
	const std::string selector;
	const dart::ArrayPtr argumentsDescriptor;
};

class DecompressPointerInstr : public ILInstr {
public:
	DecompressPointerInstr(AddrRange addrRange, VarStorage dst) : ILInstr(DecompressPointer, addrRange), dst(dst) {}

	virtual std::string ToString() {
		return "DecompressPointer " + dst.Name();
	}

protected:
	VarStorage dst;
};

// Pushes one or two registers on the stack: the last one is at the highest address.
class SaveRegisterInstr : public ILInstr {
public:
	SaveRegisterInstr(AddrRange addrRange, std::vector<A64::Register> srcRegs) : ILInstr(SaveRegister, addrRange), srcRegs(std::move(srcRegs)) {}

	virtual RegisterEffect ForwardingEffect() const { return { .clobbersAll = false }; }

	virtual std::string ToString() {
		return "SaveReg " + RegisterNames(srcRegs);
	}

	std::vector<A64::Register> srcRegs;
};

// Pops one or two registers from the stack: the last one is at the highest address.
class RestoreRegisterInstr : public ILInstr {
public:
	RestoreRegisterInstr(AddrRange addrRange, std::vector<A64::Register> dstRegs) : ILInstr(RestoreRegister, addrRange), dstRegs(std::move(dstRegs)) {}

	virtual RegisterEffect ForwardingEffect() const {
		return { .written = dstRegs.front(), .clobbered = dstRegs.back() };
	}

	virtual std::string ToString() {
		return "RestoreReg " + RegisterNames(dstRegs);
	}

	std::vector<A64::Register> dstRegs;
};

class LoadFrameSlotInstr : public ILInstr {
public:
	LoadFrameSlotInstr(AddrRange addrRange, A64::Register dstReg, int fpOffset)
		: ILInstr(LoadFrameSlot, addrRange), dstReg(dstReg), fpOffset(fpOffset) {}

	virtual std::string ToString() {
		return std::format("LoadFrameSlot: {} = [fp, {:#x}]", dstReg.Name(), fpOffset);
	}

	A64::Register dstReg;
	int fpOffset;
};

class StoreFrameSlotInstr : public ILInstr {
public:
	StoreFrameSlotInstr(AddrRange addrRange, A64::Register srcReg, int fpOffset)
		: ILInstr(StoreFrameSlot, addrRange), srcReg(srcReg), fpOffset(fpOffset) {}

	virtual std::string ToString() {
		return std::format("StoreFrameSlot: [fp, {:#x}] = {}", fpOffset, srcReg.Name());
	}

	A64::Register srcReg;
	int fpOffset;
};

// Stores arguments of a call on the stack: srcRegs[0] in the slot `firstSlot` words above SP,
// and srcRegs[1], when there are two, in the slot above that.
class MoveArgumentInstr : public ILInstr {
public:
	MoveArgumentInstr(AddrRange addrRange, int firstSlot, std::vector<A64::Register> srcRegs)
		: ILInstr(MoveArgument, addrRange), firstSlot(firstSlot), srcRegs(std::move(srcRegs)) {}

	virtual std::string ToString() {
		std::string text = "MoveArgument:";
		for (int i = 0; i < (int)srcRegs.size(); ++i)
			text += std::format("{} SP[{}] = {}", i == 0 ? "" : ",", firstSlot + i, srcRegs[i].Name());
		return text;
	}

	int firstSlot;
	std::vector<A64::Register> srcRegs;
};

// Loads the slot `slot` words above SP.
class LoadStackSlotInstr : public ILInstr {
public:
	LoadStackSlotInstr(AddrRange addrRange, A64::Register dstReg, int slot)
		: ILInstr(LoadStackSlot, addrRange), dstReg(dstReg), slot(slot) {}

	virtual std::string ToString() {
		return std::format("LoadStackSlot: {} = SP[{}]", dstReg.Name(), slot);
	}

	A64::Register dstReg;
	int slot;
};

// Calls native code through FFI. The code may change r0 to r18,
// and returns its result in r0, or in r0 and r1 for a struct of two words.
class FfiCallInstr : public ILInstr {
public:
	FfiCallInstr(AddrRange addrRange, A64::Register targetReg)
		: ILInstr(FfiCall, addrRange), targetReg(targetReg) {}

	virtual std::string ToString() {
		return std::format("r0 = FfiCall({})", targetReg.Name());
	}

	A64::Register targetReg;
};

class SetupParametersInstr : public ILInstr {
public:
	SetupParametersInstr(AddrRange addrRange, FnParams* params) : ILInstr(SetupParameters, addrRange), params(params) {}

	virtual std::string ToString();

	FnParams* params;
};

class InitAsyncInstr : public ILInstr {
public:
	InitAsyncInstr(AddrRange addrRange, const DartStub& stub, DartType* retType) : ILInstr(InitAsync, addrRange), stub(stub), retType(retType) {}

	virtual std::string ToString() {
		return stub.Name() + "() -> " + retType->ToString();
	}

	const DartType& ReturnType() const { return *retType; }

	const DartStub& stub;

protected:
	DartType* retType;
};

class GdtCallInstr : public ILInstr {
public:
	GdtCallInstr(AddrRange addrRange, int64_t offset) : ILInstr(GdtCall, addrRange), offset(offset) {}

	virtual std::string ToString() {
		return std::format("r0 = GDT[cid_x0 + {:#x}]()", offset);
	}

	int64_t Offset() const { return offset; }

protected:
	int64_t offset;
};

class CallInstr : public ILInstr {
public:
	CallInstr(AddrRange addrRange, DartFnBase* fnBase, uint64_t addr) : ILInstr(Call, addrRange), fnBase(fnBase), addr(addr) {}

	virtual std::string ToString() {
		if (fnBase != nullptr)
			return std::format("r0 = {}()", fnBase->Name());
		return std::format("r0 = call {:#x}", addr);
	}

	DartFnBase* GetFunction() {
		return fnBase;
	}

protected:
	DartFnBase* fnBase;
	uint64_t addr;
};

// A call of the Dart runtime to throw an error, such as IntegerDivisionByZeroException.
class ThrowRuntimeErrorInstr : public ILInstr {
public:
	ThrowRuntimeErrorInstr(AddrRange addrRange, std::string runtimeEntry, int argumentCount) : ILInstr(ThrowRuntimeError, addrRange), runtimeEntry(std::move(runtimeEntry)), argumentCount(argumentCount) {}

	virtual std::string ToString() {
		return "throw " + runtimeEntry;
	}

	const std::string runtimeEntry;
	// The code pushes the arguments right before.
	const int argumentCount;
};

inline bool IsCallTo(ILInstr* il, const std::string& fullName) {
	if (il->Kind() != ILInstr::Call)
		return false;
	auto* fn = static_cast<CallInstr*>(il)->GetFunction();
	return fn != nullptr && fn->FullName() == fullName;
}

// Returns whether the instruction is the stub call that `await` compiles to, with the awaited value in r0.
inline bool IsAwait(ILInstr* il) {
	return IsCallTo(il, "AwaitStub") || IsCallTo(il, "AwaitWithTypeCheckStub");
}

inline bool IsInitAsyncCall(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && callee->IsStub() && !callee->AsStub()->MarkerOfCallers().empty();
}

inline bool IsConditionalBranch(const ILInstr* il) {
	return il->Kind() == ILInstr::ConditionalBranch || il->Kind() == ILInstr::BranchIfSmi;
}

inline bool IsThrow(ILInstr* il) {
	return IsCallTo(il, "ThrowStub");
}

inline bool IsRethrow(ILInstr* il) {
	return IsCallTo(il, "ReThrowStub");
}

inline bool IsTrap(ILInstr* il) {
	return il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il)->machineInstr.id == ARM64_INS_BRK;
}

// What a map literal compiles to a call of. It takes its arguments on the stack only.
constexpr const char* kMapFromLiteral = "[dart:core] Map::Map._fromLiteral";

constexpr const char* kInterpolate = "[dart:core] _StringBase::_interpolate";
constexpr const char* kInterpolateSingle = "[dart:core] _StringBase::_interpolateSingle";

// Returns whether the full name is that of the private map lookup helper.
inline bool IsGetValueOrData(const std::string& fullName) {
	return fullName.starts_with("[dart:") && fullName.ends_with("::_getValueOrData");
}

class ReturnInstr : public ILInstr {
public:
	ReturnInstr(AddrRange addrRange, std::string text) : ILInstr(Return, addrRange), text(std::move(text)) {}

	virtual std::string ToString() {
		return text;
	}

private:
	std::string text;
};

class BranchIfSmiInstr : public ILInstr {
public:
	BranchIfSmiInstr(AddrRange addrRange, A64::Register objReg, int64_t branchAddr) : ILInstr(BranchIfSmi, addrRange), objReg(objReg), branchAddr(branchAddr) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = objReg }; }

	virtual std::string ToString() {
		return std::format("branchIfSmi({}, {:#x})", objReg.Name(), branchAddr);
	}

	A64::Register objReg;
	int64_t branchAddr;
};

class LoadClassIdInstr : public ILInstr {
public:
	LoadClassIdInstr(AddrRange addrRange, A64::Register objReg, A64::Register cidReg, bool mayBeSmi) : ILInstr(LoadClassId, addrRange), objReg(objReg), cidReg(cidReg), mayBeSmi(mayBeSmi) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = objReg, .written = cidReg }; }

	virtual std::string ToString() {
		return std::format("{} = LoadClassIdInstr({})", cidReg.Name(), objReg.Name());
	}

	A64::Register objReg;
	A64::Register cidReg;
	bool mayBeSmi;
};

class LoadTaggedClassIdMayBeSmiInstr : public ILInstr {
public:
	LoadTaggedClassIdMayBeSmiInstr(AddrRange addrRange, A64::Register taggedCidReg, A64::Register objReg)
		: ILInstr(LoadTaggedClassIdMayBeSmi, addrRange), taggedCidReg(taggedCidReg), objReg(objReg) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = objReg, .written = taggedCidReg }; }

	virtual std::string ToString() {
		return std::format("{} = LoadTaggedClassIdMayBeSmiInstr({})", taggedCidReg.Name(), objReg.Name());
	}

	A64::Register taggedCidReg;
	A64::Register objReg;
};

class BoxInt64Instr : public ILInstr {
public:
	BoxInt64Instr(AddrRange addrRange, A64::Register objReg, A64::Register srcReg) : ILInstr(BoxInt64, addrRange), objReg(objReg), srcReg(srcReg) {}

	// Allocating a Mint clobbers a scratch register.
	virtual RegisterEffect ForwardingEffect() const { return { .read = srcReg, .written = objReg, .clobbered = MayAllocate() ? tempReg : A64::Register{} }; }

	// An int that the compiler knows to be small takes one instruction, which makes it a Smi.
	bool MayAllocate() const { return addrRange.end - addrRange.start > sizeof(uint32_t); }

	static constexpr A64::Register tempReg{ dart::AllocateMintABI::kTempReg };

	virtual std::string ToString() {
		return std::format("{} = BoxInt64Instr({})", objReg.Name(), srcReg.Name());
	}

	A64::Register objReg;
	A64::Register srcReg;
};

class LoadInt32Instr : public ILInstr {
public:
	LoadInt32Instr(AddrRange addrRange, A64::Register dstReg, A64::Register srcObjReg) : ILInstr(LoadInt32, addrRange), dstReg(dstReg), srcObjReg(srcObjReg) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = srcObjReg, .written = dstReg }; }

	virtual std::string ToString() {
		return std::format("{} = LoadInt32Instr({})", dstReg.Name(), srcObjReg.Name());
	}

	A64::Register dstReg;
	A64::Register srcObjReg;
};

class AllocateObjectInstr : public ILInstr {
public:
	AllocateObjectInstr(AddrRange addrRange, A64::Register dstReg, A64::Register tempReg, DartClass& dartCls)
		: ILInstr(AllocateObject, addrRange), dstReg(dstReg), tempReg(tempReg), dartCls(dartCls){}

	virtual std::string ToString() {
		return std::format("{} = inline_Allocate{}()", dstReg.Name(), dartCls.Name());
	}

	A64::Register dstReg;
	A64::Register tempReg;
	DartClass& dartCls;
};

struct ArrayOp {
	enum ArrayType {
		List,
		TypedUnknown,
		TypedSigned,
		TypedUnsigned,
		String, // OneByteString or TwoByteString, whose payload starts before a TypedData's
		Unknown, // might be Object, List, or TypedUnknown
	};
	uint8_t size;
	bool isLoad; // else isStore
	ArrayType arrType;
	bool hasSmiIndex = false;
	// Whether the index counts bytes, although the elements are larger.
	bool hasUnscaledIndex = false;
	// Whether the array's register holds the address of element 0 instead of the object.
	bool isAtDataPointer = false;

	ArrayOp() : size(0), isLoad(false), arrType(Unknown) {}
	ArrayOp(uint8_t size, bool isLoad, ArrayType arrType) : size(size), isLoad(isLoad), arrType(arrType) {}

	bool IsArrayOp() const { return size != 0; }
	uint8_t SizeLog2() const {
		if (size == 16) return 4;
		if (size == 8) return 3;
		if (size == 4) return 2;
		if (size == 2) return 1;
		if (size == 1) return 0;
		return 255;
	}
	std::string ToString() {
		return typeName() + (hasUnscaledIndex ? ", index in bytes" : "");
	}

private:
	// TODO: correct List type or typed_data type (Int32x4, ...)
	std::string typeName() const {
		switch (arrType) {
		case List: return std::format("List_{}", size);
		case TypedUnknown: return std::format("TypeUnknown_{}", size);
		case TypedSigned: return std::format("TypedSigned_{}", size);
		case TypedUnsigned: return std::format("TypedUnsigned_{}", size);
		case String: return std::format("String_{}", size);
		case Unknown: return std::format("Unknown_{}", size);
		default: return "";
		}
	}
};

class LoadArrayElementInstr : public ILInstr {
public:
	LoadArrayElementInstr(AddrRange addrRange, A64::Register dstReg, A64::Register arrReg, VarStorage idx, ArrayOp arrayOp)
		: ILInstr(LoadArrayElement, addrRange), dstReg(dstReg), arrReg(arrReg), idx(idx), arrayOp(arrayOp) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = arrReg, .written = dstReg }; }

	virtual std::string ToString() {
		return std::format("ArrayLoad: {} = {}[{}]  ; {}", dstReg.Name(), arrReg.Name(), idx.Name(), arrayOp.ToString());
	}

	A64::Register dstReg;
	A64::Register arrReg;
	VarStorage idx;
	ArrayOp arrayOp;
};

class StoreArrayElementInstr : public ILInstr {
public:
	StoreArrayElementInstr(AddrRange addrRange, A64::Register valReg, A64::Register arrReg, VarStorage idx, ArrayOp arrayOp, std::unique_ptr<LoadValueInstr> constantLoad = nullptr, A64::Register addressReg = {})
		: ILInstr(StoreArrayElement, addrRange), valReg(valReg), arrReg(arrReg), idx(idx), arrayOp(arrayOp), constantLoad(std::move(constantLoad)), addressReg(addressReg) {}

	virtual RegisterLoad GetRegisterLoad() const { return constantLoad ? constantLoad->GetRegisterLoad() : ILInstr::GetRegisterLoad(); }

	virtual RegisterEffect ForwardingEffect() const { return { .read = valReg }; }

	virtual std::string ToString() {
		return std::format("ArrayStore: {}[{}] = {}  ; {}", arrReg.Name(), idx.Name(), constantLoad ? constantLoad->val.Name() : valReg.Name(), arrayOp.ToString());
	}

	A64::Register valReg;
	A64::Register arrReg;
	VarStorage idx;
	ArrayOp arrayOp;
	std::unique_ptr<LoadValueInstr> constantLoad;
	A64::Register addressReg;
};

// Returns the `offset` that loads and stores of a generic class's field have. Its first field, number 0, holds its type arguments.
constexpr uint32_t OffsetInGenericClass(int fieldNumber) {
	return dart::kWordSize + fieldNumber * dart::kCompressedWordSize - dart::kHeapObjectTag;
}

class LoadFieldInstr : public ILInstr {
public:
	LoadFieldInstr(AddrRange addrRange, A64::Register dstReg, A64::Register objReg, uint32_t offset, uint8_t size, bool isKnownSmi)
		: ILInstr(LoadField, addrRange), dstReg(dstReg), objReg(objReg), offset(offset), size(size), isKnownSmi(isKnownSmi) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = objReg, .written = dstReg }; }

	virtual std::string ToString() {
		return std::format("LoadField: {} = {}->field_{:x}", dstReg.Name(), objReg.Name(), offset + dart::kHeapObjectTag);
	}

	A64::Register dstReg;
	A64::Register objReg;
	uint32_t offset;
	uint8_t size;
	// Whether the compiler knew that the field holds a Smi, as it does for the length of a string or list.
	bool isKnownSmi;
};

class StoreFieldInstr : public ILInstr {
public:
	StoreFieldInstr(AddrRange addrRange, A64::Register valReg, A64::Register objReg, uint32_t offset, uint32_t size)
		: ILInstr(StoreField, addrRange), valReg(valReg), objReg(objReg), offset(offset), size(size) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = valReg }; }

	virtual std::string ToString() {
		return std::format("StoreField: {}->field_{:x} = {}", objReg.Name(), offset + dart::kHeapObjectTag, valReg.Name());
	}

	A64::Register valReg;
	A64::Register objReg;
	uint32_t offset;
	uint32_t size; // in bytes
};

class LoadStaticFieldInstr : public ILInstr {
public:
	LoadStaticFieldInstr(AddrRange addrRange, A64::Register dstReg, uint32_t fieldOffset)
		: ILInstr(LoadStaticField, addrRange), dstReg(dstReg), fieldOffset(fieldOffset) {}

	virtual RegisterEffect ForwardingEffect() const { return { .written = dstReg }; }

	virtual std::string ToString() {
		return std::format("{} = Load{}StaticField({:#x})", dstReg.Name(), fieldOffset & kSharedFieldTable ? "Shared" : "", fieldOffset & ~kSharedFieldTable);
	}

	A64::Register dstReg;
	uint32_t fieldOffset;
};

class StoreStaticFieldInstr : public ILInstr {
public:
	StoreStaticFieldInstr(AddrRange addrRange, A64::Register valReg, A64::Register fieldTableReg, uint32_t fieldOffset)
		: ILInstr(StoreStaticField, addrRange), valReg(valReg), fieldTableReg(fieldTableReg), fieldOffset(fieldOffset) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = valReg, .written = fieldTableReg }; }

	virtual std::string ToString() {
		return std::format("StoreStaticField({:#x}, {})", fieldOffset, valReg.Name());
	}

	A64::Register valReg;
	A64::Register fieldTableReg;
	uint32_t fieldOffset;
};

class WriteBarrierInstr : public ILInstr {
public:
	WriteBarrierInstr(AddrRange addrRange, A64::Register objReg, A64::Register valReg, bool isArray)
		: ILInstr(WriteBarrier, addrRange), objReg(objReg), valReg(valReg), isArray(isArray) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = valReg }; }

	virtual std::string ToString() {
		return std::format("{}WriteBarrierInstr(obj = {}, val = {})", isArray ? "Array" : "", objReg.Name(), valReg.Name());
	}

	A64::Register objReg;
	A64::Register valReg;
	bool isArray;
};

class TestTypeInstr : public ILInstr {
public:
	TestTypeInstr(AddrRange addrRange, const DartAbstractType& type, std::string valueName)
		: ILInstr(TestType, addrRange), type(type), valueName(std::move(valueName)) {}

	virtual std::string ToString() {
		return std::format("{} as {}{}", instanceReg.Name(), type.ToString(), valueName.empty() ? "" : "  // " + Util::UnescapeWithQuote(valueName));
	}

	static constexpr A64::Register instanceReg{ dart::TypeTestABI::kInstanceReg };
	const DartAbstractType& type;
	// The name that the TypeError gives the value, such as a parameter's or field's name.
	// Empty for a cast.
	std::string valueName;
};

class InstanceOfInstr : public ILInstr {
public:
	InstanceOfInstr(AddrRange addrRange, const DartAbstractType& type) : ILInstr(InstanceOf, addrRange), type(type) {}

	virtual std::string ToString() {
		return std::format("{0} = {0} is {1}", instanceReg.Name(), type.ToString());
	}

	static constexpr A64::Register instanceReg{ dart::TypeTestABI::kInstanceReg };
	const DartAbstractType& type;
};

// A flag-setting compare (cmp/cmn/tst) that no earlier matcher consumed as part of a guard idiom,
// or all of a comparison of nullable ints or of objects that may be numbers.
class CompareInstr : public ILInstr {
public:
	enum class Op { Cmp, Cmn, Tst, CompareNullableInts, Identical };

	struct Operand {
		enum Kind { Reg, Imm } kind;
		A64::Register reg;
		int64_t imm;

		static Operand FromReg(A64::Register reg) { return { Reg, reg, 0 }; }
		static Operand FromImm(int64_t imm) { return { Imm, A64::Register{}, imm }; }
		bool IsNull() const { return kind == Reg && reg == A64::NULL_REG; }
		std::string Name() const {
			if (kind == Imm)
				return imm == 0 ? "0" : std::format("{:#x}", imm);
			if (IsNull())
				return "null";
			return reg.Name();
		}
	};

	CompareInstr(AddrRange addrRange, Op op, uint8_t width, Operand lhs, Operand rhs)
		: ILInstr(Compare, addrRange), op(op), width(width), lhs(lhs), rhs(rhs) {}

	virtual RegisterEffect ForwardingEffect() const {
		RegisterEffect effect{ .read = lhs.kind == Operand::Reg ? lhs.reg : A64::Register{} };
		if (op == Op::CompareNullableInts || op == Op::Identical) {
			effect.written = A64::TMP_REG;
			effect.clobbered = A64::TMP2_REG;
		}
		return effect;
	}

	virtual std::string ToString() {
		const char* mnem = op == Op::Cmp ? "cmp" : op == Op::Cmn ? "cmn" : op == Op::Tst ? "tst" : op == Op::CompareNullableInts ? "CompareNullableInts" : "identical";
		return std::format("{} {}, {}", mnem, lhs.Name(), rhs.Name());
	}

	Op op;
	uint8_t width;
	Operand lhs;
	Operand rhs;
};

inline const char* conditionCodeName(arm64_cc cc) {
	switch (cc) {
	case ARM64_CC_EQ: return "eq"; case ARM64_CC_NE: return "ne";
	case ARM64_CC_HS: return "hs"; case ARM64_CC_LO: return "lo";
	case ARM64_CC_MI: return "mi"; case ARM64_CC_PL: return "pl";
	case ARM64_CC_VS: return "vs"; case ARM64_CC_VC: return "vc";
	case ARM64_CC_HI: return "hi"; case ARM64_CC_LS: return "ls";
	case ARM64_CC_GE: return "ge"; case ARM64_CC_LT: return "lt";
	case ARM64_CC_GT: return "gt"; case ARM64_CC_LE: return "le";
	default: return "??";
	}
}

// A conditional branch (b.<cc>/cbz/cbnz/tbz/tbnz) that no earlier matcher consumed. It
// reads flags (flag form) or a single register (the rest) and writes nothing, so it also
// keeps register-constant forwarding alive. The branch-taken target is trueTarget.
class ConditionalBranchInstr : public ILInstr {
public:
	enum class Form { Flags, Cbz, Cbnz, Tbz, Tbnz };

	ConditionalBranchInstr(AddrRange addrRange, Form form, arm64_cc cc, A64::Register reg, uint8_t bit, uint8_t width,
		uint64_t trueTarget, uint64_t falseTarget)
		: ILInstr(ConditionalBranch, addrRange), form(form), cc(cc), reg(reg), bit(bit), width(width),
		trueTarget(trueTarget), falseTarget(falseTarget) {}

	// Reads flags (flag form) or the tested register, writes no register. The whole map
	// is dropped because the branch ends a basic block: the linear value tracking must not
	// carry a straight-line constant past it into a block that other edges also reach.
	virtual RegisterEffect ForwardingEffect() const {
		return { .read = form == Form::Flags ? A64::Register{} : reg, .clobbersAll = true };
	}

	virtual std::string ToString() {
		switch (form) {
		case Form::Cbz: return std::format("cbz {}, {:#x}", reg.Name(), trueTarget);
		case Form::Cbnz: return std::format("cbnz {}, {:#x}", reg.Name(), trueTarget);
		case Form::Tbz: return std::format("tbz {}, #{}, {:#x}", reg.Name(), bit, trueTarget);
		case Form::Tbnz: return std::format("tbnz {}, #{}, {:#x}", reg.Name(), bit, trueTarget);
		default: return std::format("b.{} {:#x}", ccName(), trueTarget);
		}
	}

	const char* ccName() const { return conditionCodeName(cc); }

	Form form;
	arm64_cc cc;
	A64::Register reg;
	uint8_t bit;
	uint8_t width;
	uint64_t trueTarget;
	uint64_t falseTarget;
};

// The jump of a `switch` to `targets[index]`.
class JumpThroughTableInstr : public ILInstr {
public:
	JumpThroughTableInstr(AddrRange addrRange, A64::Register indexReg, A64::Register tableReg, A64::Register targetReg, std::vector<uint64_t> targets)
		: ILInstr(JumpThroughTable, addrRange), indexReg(indexReg), tableReg(tableReg), targetReg(targetReg), targets(std::move(targets)) {}

	virtual RegisterEffect ForwardingEffect() const { return { .read = indexReg, .clobbersAll = true }; }

	virtual std::string ToString() {
		std::string addresses;
		for (const uint64_t target : targets)
			addresses += std::format("{}{:#x}", addresses.empty() ? "" : ", ", target);
		return std::format("goto [{}][{}]", addresses, indexReg.Name());
	}

	A64::Register indexReg;
	A64::Register tableReg;
	A64::Register targetReg;
	std::vector<uint64_t> targets;
};

// An integer ALU op (add/sub/mul/sdiv/udiv/and/orr/eor and the lsl/lsr/asr shifts) left over
// after the guard matchers above. It writes only its destination register, so like a bare
// compare it keeps register-constant forwarding alive. A shifted or extended source operand is
// left unmatched because dropping the shift would read a different value than the machine does.
class BinaryOpInstr : public ILInstr {
public:
	enum class Op { Add, Sub, Mul, SDiv, UDiv, And, Or, Xor, Shl, LShr, AShr };

	BinaryOpInstr(AddrRange addrRange, Op op, uint8_t width, A64::Register dstReg, CompareInstr::Operand lhs, CompareInstr::Operand rhs)
		: ILInstr(BinaryOp, addrRange), op(op), width(width), dstReg(dstReg), lhs(lhs), rhs(rhs) {}

	virtual RegisterEffect ForwardingEffect() const {
		return { .read = lhs.kind == CompareInstr::Operand::Reg ? lhs.reg : A64::Register{}, .written = dstReg, .clobbersAll = false };
	}

	virtual std::string ToString() {
		if (op == Op::UDiv)
			return std::format("{} = unsignedDivide({}, {})", dstReg.Name(), lhs.Name(), rhs.Name());
		return std::format("{} = {} {} {}", dstReg.Name(), lhs.Name(), infixOperator(), rhs.Name());
	}

	bool combinesBits() const { return op == Op::And || op == Op::Or || op == Op::Xor; }

	// Flipping the bit in which the addresses of `true` and `false` differ negates a bool.
	bool mayNegateBool() const { return op == Op::Xor && width == sizeof(int64_t) && rhs.kind == CompareInstr::Operand::Imm && rhs.imm == dart::kBoolValueMask; }

	const char* infixOperator() const {
		switch (op) {
		case Op::Add: return "+";
		case Op::Sub: return "-";
		case Op::Mul: return "*";
		case Op::SDiv: return "~/";
		case Op::And: return "&";
		case Op::Or: return "|";
		case Op::Xor: return "^";
		case Op::Shl: return "<<";
		case Op::LShr: return ">>>";
		case Op::AShr: return ">>";
		// Dart has no unsigned-division operator, so ToString renders UDiv as a call. Any other
		// op without an infix form belongs there too, not here.
		case Op::UDiv: break;
		}
		return "";
	}

	Op op;
	uint8_t width;
	A64::Register dstReg;
	CompareInstr::Operand lhs;
	CompareInstr::Operand rhs;
};

// A unary integer ALU op (neg/mvn/sxtw) left over after the guard matchers above. Writes only its
// destination register.
class UnaryOpInstr : public ILInstr {
public:
	enum class Op { Neg, Not, SignExtendInt32 };

	UnaryOpInstr(AddrRange addrRange, Op op, uint8_t width, A64::Register dstReg, A64::Register srcReg)
		: ILInstr(UnaryOp, addrRange), op(op), width(width), dstReg(dstReg), srcReg(srcReg) {}

	virtual RegisterEffect ForwardingEffect() const {
		return { .read = srcReg, .written = dstReg, .clobbersAll = false };
	}

	virtual std::string ToString() {
		if (op == Op::SignExtendInt32)
			return std::format("{} = SignExtendInt32({})", dstReg.Name(), srcReg.Name());
		return std::format("{} = ({}{})", dstReg.Name(), op == Op::Neg ? "-" : "~", srcReg.Name());
	}

	Op op;
	uint8_t width;
	A64::Register dstReg;
	A64::Register srcReg;
};

// A predicated select (csel/cset/csetm) left over after the guard matchers above. Writes only
// its destination register. The condition code prints raw; resolving it to a compare expression
// is a later stage's job.
class SelectInstr : public ILInstr {
public:
	enum class Form { Csel, Cset, Csetm };

	SelectInstr(AddrRange addrRange, Form form, arm64_cc cc, A64::Register dstReg,
		CompareInstr::Operand trueVal, CompareInstr::Operand falseVal)
		: ILInstr(Select, addrRange), form(form), cc(cc), dstReg(dstReg), trueVal(trueVal), falseVal(falseVal) {}

	virtual RegisterEffect ForwardingEffect() const {
		return { .read = form == Form::Csel ? trueVal.reg : A64::Register{}, .written = dstReg, .clobbersAll = false };
	}

	virtual std::string ToString() {
		switch (form) {
		case Form::Cset: return std::format("{} = ({}) ? 1 : 0", dstReg.Name(), conditionCodeName(cc));
		case Form::Csetm: return std::format("{} = ({}) ? -1 : 0", dstReg.Name(), conditionCodeName(cc));
		default: return std::format("{} = ({}) ? {} : {}", dstReg.Name(), conditionCodeName(cc), trueVal.Name(), falseVal.Name());
		}
	}

	Form form;
	arm64_cc cc;
	A64::Register dstReg;
	CompareInstr::Operand trueVal;
	CompareInstr::Operand falseVal;
};

class BinaryDoubleOpInstr : public ILInstr {
public:
	BinaryDoubleOpInstr(AddrRange addrRange, char op, A64::Register dstReg, A64::Register lhsReg, A64::Register rhsReg)
		: ILInstr(BinaryDoubleOp, addrRange), op(op), dstReg(dstReg), lhsReg(lhsReg), rhsReg(rhsReg) {}

	virtual std::string ToString() {
		return std::format("{} = {} {} {}", dstReg.Name(), lhsReg.Name(), op, rhsReg.Name());
	}

	char op;
	A64::Register dstReg;
	A64::Register lhsReg;
	A64::Register rhsReg;
};

class NegateDoubleInstr : public ILInstr {
public:
	NegateDoubleInstr(AddrRange addrRange, A64::Register dstReg, A64::Register srcReg)
		: ILInstr(NegateDouble, addrRange), dstReg(dstReg), srcReg(srcReg) {}

	virtual std::string ToString() {
		return std::format("{} = -{}", dstReg.Name(), srcReg.Name());
	}

	A64::Register dstReg;
	A64::Register srcReg;
};

class Int64ToDoubleInstr : public ILInstr {
public:
	Int64ToDoubleInstr(AddrRange addrRange, A64::Register dstReg, A64::Register srcReg, bool isFromSmi)
		: ILInstr(Int64ToDouble, addrRange), dstReg(dstReg), srcReg(srcReg), isFromSmi(isFromSmi) {}

	virtual std::string ToString() {
		return std::format("{} = {}.toDouble()", dstReg.Name(), srcReg.Name());
	}

	A64::Register dstReg;
	A64::Register srcReg;
	bool isFromSmi;
};

// Converts a 32-bit number, such as an element of a Float32List, to a double, or the other way around.
class ConvertFloat32Instr : public ILInstr {
public:
	ConvertFloat32Instr(AddrRange addrRange, A64::Register dstReg, A64::Register srcReg, bool isToFloat32)
		: ILInstr(ConvertFloat32, addrRange), dstReg(dstReg), srcReg(srcReg), isToFloat32(isToFloat32) {}

	virtual std::string ToString() {
		return std::format("fcvt {}{}, {}{}", isToFloat32 ? 's' : 'd', dstReg - A64::Register::V0, isToFloat32 ? 'd' : 's', srcReg - A64::Register::V0);
	}

	A64::Register dstReg;
	A64::Register srcReg;
	bool isToFloat32;
};

class CompareDoubleInstr : public ILInstr {
public:
	CompareDoubleInstr(AddrRange addrRange, A64::Register lhsReg, A64::Register rhsReg)
		: ILInstr(CompareDouble, addrRange), lhsReg(lhsReg), rhsReg(rhsReg) {}

	virtual std::string ToString() {
		return std::format("fcmp {}, {}", lhsReg.Name(), rhsReg.Name());
	}

	A64::Register lhsReg;
	A64::Register rhsReg;
};

struct MathFunction {
	enum class Kind { TopLevel, Method, Operator };

	std::string name;
	Kind kind = Kind::TopLevel;
	// `max(1, 0.5)` returns an int, unlike `max(1.0, 0.5)`.
	bool needsDoubleArguments = false;
};

class CallMathFunctionInstr : public ILInstr {
public:
	CallMathFunctionInstr(AddrRange addrRange, MathFunction function, A64::Register dstReg, std::vector<A64::Register> argumentRegs, bool clobbersRegisters)
		: ILInstr(CallMathFunction, addrRange), function(std::move(function)), dstReg(dstReg), argumentRegs(std::move(argumentRegs)), clobbersRegisters(clobbersRegisters) {}

	virtual std::string ToString() {
		if (function.kind == MathFunction::Kind::Operator)
			return std::format("{} = {} {} {}", dstReg.Name(), argumentRegs[0].Name(), function.name, argumentRegs[1].Name());
		return std::format("{} = {}({})", dstReg.Name(), function.name, RegisterNames(argumentRegs));
	}

	MathFunction function;
	A64::Register dstReg;
	std::vector<A64::Register> argumentRegs;
	bool clobbersRegisters;
};

class ToIntInstr : public ILInstr {
public:
	ToIntInstr(AddrRange addrRange, std::string method, A64::Register dstReg, A64::Register srcReg)
		: ILInstr(ToInt, addrRange), method(std::move(method)), dstReg(dstReg), srcReg(srcReg) {}

	virtual std::string ToString() {
		return std::format("{} = {}.{}()", dstReg.Name(), srcReg.Name(), method);
	}

	std::string method;
	A64::Register dstReg;
	A64::Register srcReg;
};
