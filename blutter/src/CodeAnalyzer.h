#pragma once
#include "Disassembler.h"
#include "TryBlocks.h"
#include "il.h"
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>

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
	AsmTexts(std::vector<AsmText> asm_texts, uint64_t first_stack_limit_addr)
		: first_addr{ asm_texts.front().addr }, last_addr{ asm_texts.back().addr }, first_stack_limit_addr{ first_stack_limit_addr },
		  asm_texts{ std::move(asm_texts) } {}

	const std::vector<AsmText>& Data() const { return asm_texts; }

	size_t AtIndex(uint64_t addr) const {
		ASSERT(addr >= first_addr && addr <= last_addr);
		// TODO: below is specific to arm64
		// estimate index (normally 4 bytes per instruction for arm64)
		auto idx = (addr - first_addr) / 4;
		while (asm_texts[idx].addr < addr)
			++idx;
		return idx;
	}

	AsmText& AtAddr(uint64_t addr) { return asm_texts[AtIndex(addr)]; }
	const AsmText& AtAddr(uint64_t addr) const { return asm_texts[AtIndex(addr)]; }

	uint64_t FirstStackLimitAddress() const { return first_stack_limit_addr; }

private:
	uint64_t first_addr;
	uint64_t last_addr;
	uint64_t first_stack_limit_addr;
	std::vector<AsmText> asm_texts;
};

struct FnParamInfo {
	A64::Register paramReg; // when parameter is passed with register
	A64::Register valReg;
	// The registers besides valReg that hold the parameter after the prologue.
	std::vector<A64::Register> copyRegs;
	int32_t localOffset{ 0 }; // offset from FP (local variable)
	DartType* type{ nullptr };
	std::string name;
	// Whether it is a required named parameter, whose name the function never compares with those in the arguments descriptor.
	bool isRequired{ false };
	std::unique_ptr<VarValue> val;
	// The parameter's place in the declaration, counting from 0 at the first explicit parameter, so implicit ones are negative.
	// Without a Function object, whether the first parameter is implicit is unknown, and it counts as explicit.
	// Named parameters have no place, and are counted on from the last fixed parameter that the function loads.
	// Not set when a fixed parameter comes in a register and the function has a floating-point parameter or no Function object,
	// nor for a parameter on the stack of a function without optional ones, except when that function is async and its number of parameters is known.
	std::optional<int> position;
	// The slot, counted in words above FP, that an async function without optional parameters loads the parameter from.
	std::optional<int> stackSlot;

	explicit FnParamInfo() {}
	explicit FnParamInfo(A64::Register paramReg, A64::Register valReg, int32_t localOffset) : paramReg(paramReg), valReg(valReg), localOffset(localOffset) {}
	explicit FnParamInfo(A64::Register valReg) : valReg(valReg) {}
	explicit FnParamInfo(A64::Register valReg, int32_t localOffset) : valReg(valReg), localOffset(localOffset) {}
	explicit FnParamInfo(A64::Register valReg, std::unique_ptr<VarValue> val) : valReg(valReg), val(std::move(val)) {}
	explicit FnParamInfo(A64::Register valReg, std::string name) : valReg(valReg), name(std::move(name)) {}
	explicit FnParamInfo(std::string name) : name(std::move(name)) {}

	std::string ToString() const;
};

struct IntEvidence {
	bool hasUnboxedInt = false;
	bool hasObject = false;

	std::optional<bool> IsUnboxed() const { return hasUnboxedInt != hasObject ? std::optional(hasUnboxedInt) : std::nullopt; }
	IntEvidence& operator|=(const IntEvidence& other) {
		hasUnboxedInt |= other.hasUnboxedInt;
		hasObject |= other.hasObject;
		return *this;
	}
	bool operator==(const IntEvidence&) const = default;
};

struct ArgumentsInRegisters {
	std::set<int> writtenCpuRegisterIndexes;
	std::set<int> writtenFpuRegisterIndexes;
	int maxInCpuRegisters{ (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs) };
	int maxInFpuRegisters{ (int)std::size(dart::DartCallingConvention::kFpuRegistersForArgs) };
	// How many registers after the first maxInCpuRegisters hold either further arguments or leftovers.
	int possibleLeftoverCount = 0;
	bool hasArgumentInUnknownRegister = false;
	// The most arguments that direct calls can pass, including those that the function ignores.
	int maxPassedInCpuRegisters = 0;
	int maxPassedInFpuRegisters = 0;
	// Whether the direct calls show that the function takes no more arguments than those known to come in registers.
	bool areAllKnown = false;

	// By register: whether the argument is an int or an object, judging by direct callers and the code that gets it.
	std::map<int, IntEvidence> intEvidence;
	std::set<int> withValueMadeForCall;
	// For functions without a name: the length of the shortest constant list that a call passes,
	// as the compiler can pass more than needed.
	std::optional<int> typeArgumentCount;

	// The registers with a possible argument that the function may read or pass on to code that may read it.
	std::set<int> registersMaybeRead;

	int MinInCpuRegisters() const { return writtenCpuRegisterIndexes.empty() ? 0 : *writtenCpuRegisterIndexes.rbegin() + 1; }
	int MinInFpuRegisters() const { return writtenFpuRegisterIndexes.empty() ? 0 : *writtenFpuRegisterIndexes.rbegin() + 1; }
	bool AreCountsKnown() const { return MinInCpuRegisters() == maxInCpuRegisters && MinInFpuRegisters() == maxInFpuRegisters; }
	// Returns nothing when their number isn't known,
	// or when both doubles and other arguments may follow the first one, whose order the registers don't show.
	std::optional<std::vector<A64::Register>> KnownRegisters() const;
	std::vector<A64::Register> PossibleRegisters() const;
	std::vector<A64::Register> CpuRegistersWithPossibleLeftovers() const;
	std::vector<A64::Register> FpuRegisters() const;
	// Returns how many arguments, type arguments included, come before those on the stack, or 0 when that isn't known.
	int CountBeforeStack() const;
};

// The type arguments that a function is called with, and where its prologue leaves them.
struct OwnTypeArguments {
	A64::Register reg;
	int32_t localOffset; // from FP, or 0 when they aren't in the frame
	std::vector<std::string> parameterNames;
	// The offset in the closure object of the type arguments of the function around it, if the closure has no type parameters itself.
	std::optional<int32_t> offsetInClosure;
};

struct FnParams {
	int NumParam() const { return params.size(); }
	int NumOptionalParam() const { return params.size() - numFixedParam; }
	std::span<const FnParamInfo> ParamsBeforeOptionalOnes() const {
		const bool hasOptionalParams = isNamedParam || (NumOptionalParam() > 0 && params.back().position);
		return std::span(params).first(hasOptionalParams ? numFixedParam : params.size());
	}
	bool empty() const { return params.empty(); }
	void add(FnParamInfo&& param) { params.push_back(std::move(param)); }
	void addFixedParam(FnParamInfo&& param) { params.push_back(std::move(param)); numFixedParam++; }
	FnParamInfo& back() { return params.back(); }
	FnParamInfo& operator[](int i) { return params[i]; }
	const FnParamInfo& operator[](int i) const { return params[i]; }

	// The registers a caller passes arguments in: those the function reads its parameters from,
	// and those before them in kCpuRegistersForArgs or kFpuRegistersForArgs, as Dart gives the arguments the registers of each in order.
	std::vector<A64::Register> ArgumentRegisters() const;
	// Returns the name of the parameter at this index for callers that don't use the parameter's own name.
	// For a parameter with a position, the name is NameOfArg(N) with N that position, or the implicit parameter's name.
	// Otherwise it's NameOfArg(N) with N the index, except for a parameter without a paramReg of a function with an implicitParamName:
	// index 0 is the implicit parameter, and N is one less than the index, which is the parameter's place among the explicit ones
	// when the index is its place in the declaration, as it is for stack slots.
	std::string ArgName(int index) const {
		const auto number = ArgNumber(index);
		return number ? NameOfArg(*number) : *implicitParamName;
	}
	std::string NameOfArg(int number) const {
		const auto checked = replacementNameOfArg.find(number);
		return checked != replacementNameOfArg.end() ? checked->second : "arg" + std::to_string(number);
	}
	std::set<std::string> KnownNames() const {
		std::set<std::string> names;
		for (const auto& param : params)
			names.insert(param.name);
		for (const auto& [number, name] : replacementNameOfArg)
			names.insert(name);
		return names;
	}
	std::optional<int> ArgNumber(int index) const {
		if (index < NumParam() && params[index].position)
			return *params[index].position < 0 ? std::nullopt : params[index].position;
		if ((index < NumParam() && params[index].paramReg.IsSet()) || !implicitParamName)
			return index;
		return index == 0 ? std::nullopt : std::optional(index - 1);
	}
	const DartClass* ClassOfParam(int index) const {
		const auto number = ArgNumber(index);
		const auto known = number ? classOfArg.find(*number) : classOfArg.end();
		return known != classOfArg.end() ? known->second : nullptr;
	}
	bool IsUnboxedDouble(int number) const {
		return std::ranges::any_of(std::views::iota(0, NumParam()), [&](int index) { return params[index].paramReg.IsDecimal() && ArgNumber(index) == number; });
	}
	void NumberNamedParams();
	std::string ToString() const;

	uint8_t numFixedParam{ 0 };
	// Is 0 when there are none, or when their number isn't known.
	int stackParamCount{ 0 };
	int firstStackParamIndex{ 0 };
	// Unlike numFixedParam, it counts the fixed parameters that neither the function nor its callers show.
	int numSubtractedFixedParam{ 0 };
	// The name of the implicit parameter, when the function has one.
	// A Dart function has at most one: the receiver, a factory's type arguments, or the closure object.
	std::optional<std::string> implicitParamName;
	std::optional<OwnTypeArguments> typeArguments;
	std::optional<uint64_t> typeArgumentCountLoadAddr;
	std::optional<int32_t> typeArgumentCountLocalOffset; // from FP
	// The bounds that replace missing type arguments, or null when the prologue doesn't replace them.
	std::unique_ptr<VarValue> defaultTypeArguments;
	bool isNamedParam{ false };
	bool mayHaveOtherNamedParams{ false };
	// The names that replace argN, by N.
	std::map<int, std::string> replacementNameOfArg;
	// The classes of the parameters' types, by N of argN.
	std::map<int, const DartClass*> classOfArg;
	// The parameters that are doubles in the member of Flutter that the function overrides, or in some call, by N of argN.
	std::set<int> doubleArgs;
	// Whether the app shows the place of the doubles among the other parameters.
	// If not, they come last or have no number.
	bool isOrderOfDoublesKnown{ true };
	std::vector<FnParamInfo> params;
};

// Returns whether an array has the shape of an arguments descriptor: four counts first and null last.
bool IsArgumentsDescriptor(const dart::Array& array);
// Returns the arguments descriptor that a loaded constant is, or null when it is none.
dart::ArrayPtr ArgumentsDescriptorIn(const VarValue* value);

// What a function does with the value that its caller left in a register.
struct CallerValueUse {
	bool mayBeRead = false;
	// Whether some path reads it before a stub that may change the register.
	bool isReadUnchanged = false;
	// The addresses of the calls of Dart code that can still find the value there.
	std::vector<uint64_t> callAddrs;
};
CallerValueUse UseOfCallerValue(const DartApp& app, const std::vector<MachineInstr>& code, A64::Register reg);

// Returns the registers that callers pass the function's arguments in, or nothing when they aren't known.
std::optional<std::vector<A64::Register>> ArgumentRegistersOf(DartFunction& fn);

// Returns the register of each explicit parameter: arg0, arg1 and so on.
// Returns nothing when the registers aren't known, when a parameter it is known to read comes on the stack,
// or when some are doubles and their place or the last argument is uncertain.
std::optional<std::vector<A64::Register>> ExplicitParameterRegisters(DartFunction& fn);

// Returns the registers in which a function whose argument registers are known may take more arguments than those:
// it can read them, or still hold them when it calls code that may read them,
// like the key in `String? valueAt(Map map, String key) => map[key]`.
std::vector<A64::Register> PossibleFurtherArgumentRegisters(DartFunction& fn);

// Returns the registers with an argument that the function is known to read or pass on.
std::vector<A64::Register> ArgumentRegistersReadBy(DartFunction& fn);
bool ReadsArgumentsDescriptor(DartFunction& fn);
// Returns the registers with an argument that the code itself reads.
std::vector<A64::Register> ArgumentRegistersReadBy(const std::vector<MachineInstr>& code, const DartApp& app);
bool ReadsArgumentsDescriptor(const std::vector<MachineInstr>& code, const DartApp& app);

// Returns the registers that may hold an argument when the function starts.
std::set<int> RegistersWithPossibleArguments(DartFunction& fn);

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
	AnalyzedFnData(const DartApp& app, DartFunction& dartFn, AsmTexts asmTexts, std::vector<MachineInstr> machineInstrs);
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

	// Returns the name that the app keeps for the parameter, if any.
	std::optional<std::string> OwnNameOfParam(int index) const;

	const DartApp& app;
	DartFunction& dartFn;
	AsmTexts asmTexts;
	std::vector<MachineInstr> machineInstrs;
	std::vector<CallInTry> callsInTry;
	std::vector<uint64_t> catchAddrsOfTriesWithoutCalls;
	uint32_t stackSize{ 0 }; // for local variables (this includes space for call arguments)
	bool useFramePointer{ false };
	uint64_t firstCheckStackOverflowAddr{ 0 };
	FnParams params;
	std::vector<std::unique_ptr<ILInstr>> il_insns;

	// TODO: initialization list in prologue, type argument (from ArgumentsDescriptor or Closure)
	A64::Register closureContextReg;
	int32_t closureContextLocalOffset{ 0 }; // offset from FP (local variable)
	// type argument from ArgumentsDescriptor
	A64::Register typeArgumentReg;
	int32_t typeArgumentLocalOffset{ 0 }; // offset from FP (local variable)

	void InitState() { state = std::make_unique<AnalyzingState>(stackSize); }
	void DestroyState() { state.reset(); }
	AnalyzingState* State() const { return state.get(); }
	void InitVars() { vars = std::make_unique<AnalyzingVars>(); }
	void DestroyVars() { vars.reset(); }
	AnalyzingVars* Vars() const { return vars.get(); }

private:
	std::unique_ptr<AnalyzingVars> vars;
	std::unique_ptr<AnalyzingState> state;
};

class CodeAnalyzer
{
public:
	CodeAnalyzer(DartApp& app) : app(app) {};

	void AnalyzeAll();
	// Analyzes a function with code, unless its analysis has started.
	void Analyze(DartFunction& dartFn);

	std::vector<MachineInstr> MachineCodeOf(const DartFunction& dartFn, ArgumentsInRegisters* arguments = nullptr);

private:
	AsmInstructions disassemble(const DartFunction& dartFn);
	std::vector<MachineInstr> machineCodeOf(AsmInstructions& asm_insns) const;
	static AsmTexts convertAsm(AsmInstructions& asm_insns);
	
	// implementation is specific to architecture
	void asm2il(DartFunction* dartFn, AsmInstructions& asm_insns);

	DartApp& app;
	Disassembler disasmer;
};
