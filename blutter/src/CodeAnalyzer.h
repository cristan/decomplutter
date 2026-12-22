#pragma once
#include "Disassembler.h"
#include "il.h"
#include <algorithm>
#include <array>
#include <optional>

// forward declaration
class DartApp;
class DartFunction;

struct AsmText {
	enum DataType : uint8_t {
		None,
		ThreadOffset,
		PoolOffset,
		Boolean,
		Call,
	};

	uint64_t addr;
	char text[71]; // first 16 bytes are for mnemonic and spaces, after that is operands
	uint8_t dataType;
	union {
		uint64_t threadOffset;
		uint64_t poolOffset;
		bool boolVal;
		uint64_t callAddress;
	};
};

class AsmTexts {
public:
	AsmTexts(std::vector<AsmText> asm_texts, uint64_t first_stack_limit_addr, int max_param_stack_offset)
		: first_addr{ asm_texts.front().addr }, last_addr{ asm_texts.back().addr }, first_stack_limit_addr{ first_stack_limit_addr }, 
		  max_param_stack_offset{ max_param_stack_offset }, asm_texts{ std::move(asm_texts) } {}

	std::vector<AsmText>& Data() { return asm_texts; }

	size_t AtIndex(uint64_t addr) {
		ASSERT(addr >= first_addr && addr <= last_addr);
		// TODO: below is specific to arm64
		// estimate index (normally 4 bytes per instruction for arm64)
		auto idx = (addr - first_addr) / 4;
		while (asm_texts[idx].addr < addr)
			++idx;
		return idx;
	}

	AsmText& AtAddr(uint64_t addr) { return asm_texts[AtIndex(addr)]; }

	uint64_t FirstStackLimitAddress() const { return first_stack_limit_addr; }

	int MaxParamStackOffset() const { return max_param_stack_offset; }

private:
	uint64_t first_addr;
	uint64_t last_addr;
	uint64_t first_stack_limit_addr;
	int max_param_stack_offset;
	std::vector<AsmText> asm_texts;
};

struct FnParamInfo {
	A64::Register paramReg; // when parameter is passed with register
	int32_t paramOffset{ 0 }; // offset from FP (first param offset is 0x10. if it is optional param, value is 0)
	A64::Register valReg;
	int32_t localOffset{ 0 }; // offset from FP (local variable)
	DartType* type{ nullptr };
	std::string name;
	// Whether it is a required named parameter, whose name the function never compares with those in the arguments descriptor.
	bool isRequired{ false };
	std::unique_ptr<VarValue> val;
	// The parameter's place in the declaration, counting from 0 at the first explicit parameter, so implicit ones are negative.
	// Without a Function object, whether the first parameter is implicit is unknown, and it counts as explicit.
	// Named parameters have no place, and are counted on from the last fixed parameter that the function loads.
	// Not set for a parameter on the stack of a function without optional ones,
	// nor when a fixed parameter comes in a register and the function has a floating-point parameter or no Function object.
	std::optional<int> position;

	explicit FnParamInfo() {}
	explicit FnParamInfo(A64::Register paramReg, A64::Register valReg, int32_t localOffset) : paramReg(paramReg), valReg(valReg), localOffset(localOffset) {}
	explicit FnParamInfo(A64::Register valReg) : valReg(valReg) {}
	explicit FnParamInfo(A64::Register valReg, int32_t localOffset) : valReg(valReg), localOffset(localOffset) {}
	explicit FnParamInfo(A64::Register valReg, std::unique_ptr<VarValue> val) : valReg(valReg), val(std::move(val)) {}
	explicit FnParamInfo(A64::Register valReg, int32_t localOffset, DartType* type, std::string name, std::unique_ptr<VarValue> val)
		: valReg(valReg), localOffset(localOffset), type(type), name(std::move(name)), val(std::move(val)) {}
	explicit FnParamInfo(A64::Register valReg, std::string name) : valReg(valReg), name(std::move(name)) {}
	explicit FnParamInfo(std::string name) : name(std::move(name)) {}

	std::string ToString() const;
};

struct FnParams {
	int NumParam() const { return params.size(); }
	int NumOptionalParam() const { return params.size() - numFixedParam; }
	bool empty() const { return params.empty(); }
	void add(FnParamInfo&& param) { params.push_back(std::move(param)); }
	void addFixedParam(FnParamInfo&& param) { params.push_back(std::move(param)); numFixedParam++; }
	FnParamInfo& back() { return params.back(); }
	FnParamInfo& operator[](int i) { return params[i]; }

	FnParamInfo* findValReg(A64::Register reg);
	// The registers a caller passes arguments in: those the function reads its parameters from,
	// and those before them in kCpuRegistersForArgs or kFpuRegistersForArgs, as Dart gives the arguments the registers of each in order.
	std::vector<A64::Register> ArgumentRegisters() const;
	// Returns the name of the parameter at this index for callers that don't use the parameter's own name.
	// For a parameter with a position, the name is argN with N that position, or the implicit parameter's name.
	// Otherwise it's argN with N the index, except for a parameter without a paramReg of a function with an implicitParamName:
	// index 0 is the implicit parameter, and N is one less than the index, which is the parameter's place among the explicit ones
	// when the index is its place in the declaration, as it is for stack slots.
	std::string ArgName(int index) const {
		const auto number = ArgNumber(index);
		return number ? "arg" + std::to_string(*number) : *implicitParamName;
	}
	std::optional<int> ArgNumber(int index) const {
		if (index < NumParam() && params[index].position)
			return *params[index].position < 0 ? std::nullopt : params[index].position;
		if ((index < NumParam() && params[index].paramReg.IsSet()) || !implicitParamName)
			return index;
		return index == 0 ? std::nullopt : std::optional(index - 1);
	}
	bool movValReg(A64::Register dstReg, A64::Register srcReg);
	std::string ToString() const;

	uint8_t numFixedParam{ 0 };
	// Unlike numFixedParam, it counts the fixed parameters that the function doesn't read.
	int numSubtractedFixedParam{ 0 };
	// The name of the implicit parameter, when the function has one.
	// A Dart function has at most one: the receiver, a factory's type arguments, or the closure object.
	std::optional<std::string> implicitParamName;
	bool isNamedParam{ false };
	std::vector<FnParamInfo> params;
};

// Returns whether an array has the shape of an arguments descriptor: four counts first and null last.
bool IsArgumentsDescriptor(const dart::Array& array);
// Returns the arguments descriptor that a loaded constant is, or null when it is none.
dart::ArrayPtr ArgumentsDescriptorIn(const VarValue* value);

// Returns the registers that callers pass the function's arguments in, or nothing when they aren't known.
std::optional<std::vector<A64::Register>> ArgumentRegistersOf(DartFunction& fn);

// Returns the register of each explicit parameter that dart/ declares for a function whose type the app lost: arg0, arg1 and so on.
// Returns nothing when the function wasn't analyzed, or when a parameter it is known to read comes in a floating-point register or on the stack.
std::optional<std::vector<A64::Register>> ExplicitParameterRegisters(DartFunction& fn);

// Returns the registers in which an analyzed function may take more arguments than its known parameters:
// it can read them, or still hold them when it calls a function whose parameters aren't known,
// like the key in `String? valueAt(Map map, String key) => map[key]`.
std::vector<A64::Register> PossibleFurtherArgumentRegisters(DartFunction& fn);

// Returns how many parameters dart/ declares before the optional ones it declares from a function's prologue,
// or nothing when it doesn't declare those.
std::optional<int> DeclaredFixedParameterCount(DartFunction& fn);

class AnalyzingState {
public:
	AnalyzingState(uint32_t stackSize) : local_vars{ stackSize / sizeof(void*), nullptr } { regs.fill(nullptr); }

	void SetRegister(A64::Register reg, VarValue* val) { regs[reg] = val; }
	void ClearRegister(A64::Register reg) { regs[reg] = nullptr; }
	VarValue* MoveRegister(A64::Register dstReg, A64::Register srcReg) {
		auto val = regs[srcReg];
		if (dstReg != srcReg) {
			regs[dstReg] = val;
			regs[srcReg] = nullptr; // normally, Dart moves register for freeing the src register
		}
		return val;
	}
	VarValue* GetValue(A64::Register reg) { return regs[reg]; }

	static int localOffsetToIndex(int offset) { ASSERT(offset < 0);  return (-offset - sizeof(void*)) / sizeof(void*); }
	static int indexToLocalOffset(int idx) { return -(idx + 1) * sizeof(void*); }
	void SetLocal(int offset, VarValue* val) { local_vars[localOffsetToIndex(offset)] = val; }
	VarValue* GetLocal(int offset) { return local_vars[localOffsetToIndex(offset)]; }

//private:
	// variable storage. only reference here.
	std::array<VarValue*, A64::Register::kNumberOfRegisters> regs;
	std::vector<VarValue*> local_vars;
	std::vector<VarValue*> callee_args;
};

class AnalyzingVars {
public:
	AnalyzingVars() : valArgsDesc(std::make_unique<VarValue>(VarValue::ArgsDesc)), valCurrNumNameParam(std::make_unique<VarValue>(VarValue::CurrNumNameParam)) {}

	VarValue* ValParam(int idx) {
		if (idx >= valParams.size()) {
			int i = (int)valParams.size();
			valParams.resize(idx + 1);
			for (; i < idx + 1; i++)
				valParams[i] = std::make_unique<VarParam>(i);
		}
		return valParams[idx].get();
	}
	VarValue* ValArgsDesc() const { return valArgsDesc.get(); }

	// we need it to suppress an error about use without define.
	VarValue* ValCurrNumNameParam() const { return valCurrNumNameParam.get(); }

	// pending load value ILs for variables initialization in prologue
	std::vector<std::unique_ptr<ILInstr>> pending_ils;
private:
	// VarValue of function parameter owner
	std::vector<std::unique_ptr<VarValue>> valParams;
	std::unique_ptr<VarValue> valArgsDesc;
	std::unique_ptr<VarValue> valCurrNumNameParam;
};

class AnalyzedFnData {
public:
	AnalyzedFnData(DartApp& app, DartFunction& dartFn, AsmTexts asmTexts, std::vector<MachineInstr> machineInstrs);
	void AddIL(std::unique_ptr<ILInstr> insn) {
		il_insns.push_back(std::move(insn));
	}

	ILInstr* LastIL() {
		return il_insns.back().get();
	}

	MachineInstr& MachineInstrAt(uint64_t addr) {
		return *std::ranges::lower_bound(machineInstrs, addr, {}, &MachineInstr::addr);
	}

	void RemoveLastIL() {
		il_insns.pop_back();
	}

	DartApp& app;
	DartFunction& dartFn;
	AsmTexts asmTexts;
	std::vector<MachineInstr> machineInstrs;
	cs_insn* last_ret{ nullptr };
	uint32_t stackSize{ 0 }; // for local variables (this includes space for call arguments)
	bool useFramePointer{ false };
	uint64_t firstCheckStackOverflowAddr{ 0 };
	FnParams params;
	std::vector<std::unique_ptr<ILInstr>> il_insns;
	DartType* returnType{ nullptr };

	//int firstParamOffset{ 0 };
	// TODO: initialization list in prologue, type argument (from ArgumentsDescriptor or Closure)
	A64::Register closureContextReg;
	int32_t closureContextLocalOffset{ 0 }; // offset from FP (local variable)
	// type argument from ArgumentsDescriptor
	A64::Register typeArgumentReg;
	int32_t typeArgumentLocalOffset{ 0 };

	void InitState() { state = std::make_unique<AnalyzingState>(stackSize); }
	void DestroyState() { state.release(); }
	AnalyzingState* State() const { return state.get(); }
	void InitVars() { vars = std::make_unique<AnalyzingVars>(); }
	void DestroyVars() { vars.release(); }
	AnalyzingVars* Vars() const { return vars.get(); }

private:
	std::unique_ptr<AnalyzingVars> vars;
	std::unique_ptr<AnalyzingState> state;

	friend class CodeAnalyzer;
};

class CodeAnalyzer
{
public:
	CodeAnalyzer(DartApp& app) : app(app) {};

	void AnalyzeAll();
	// Analyzes a function with code in a library that isn't internal, unless its analysis has started.
	void Analyze(DartFunction& dartFn);

private:
	static AsmTexts convertAsm(AsmInstructions& asm_insns);
	
	// implementation is specific to architecture
	void asm2il(DartFunction* dartFn, AsmInstructions& asm_insns);

	DartApp& app;
	Disassembler disasmer;
};
