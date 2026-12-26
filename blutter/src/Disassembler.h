#pragma once
#include <capstone/capstone.h>
#include <bitset>
#include <utility>
#ifdef TARGET_ARCH_ARM64
#include "Disassembler_arm64.h"
#endif


// master of disassmbled instructions from capstone
// do not allow copy because this class must free the instructions
class AsmInstructions {
	cs_insn* insns;
	size_t count;

	AsmInstructions(cs_insn* insns, size_t count) : insns(insns), count(count) {}
public:
	AsmInstructions() = delete;
	AsmInstructions(const AsmInstructions&) = delete;
	AsmInstructions(AsmInstructions&& rhs) noexcept : insns(std::exchange(rhs.insns, nullptr)), count(std::exchange(rhs.count, 0)) {}
	AsmInstructions& operator=(const AsmInstructions&) = delete;
	~AsmInstructions() { if (insns) cs_free(insns, count); }

	size_t Count() const { return count; }
	cs_insn* FirstPtr() { return insns; }
	cs_insn* LastPtr() { return &insns[count - 1]; }

	AsmInstruction At(size_t i) { return AsmInstruction(insns + i); }
	cs_insn* Ptr(size_t i) { return &insns[i]; }

	friend class Disassembler;
};

// What one machine instruction does.
struct MachineInstr {
	uint64_t addr;
	unsigned int id; // an arm64_insn
	arm64_cc cc;
	bool writesFlags;
	bool mayStoreToMemory;
	uint64_t branchTarget; // the address it jumps to or calls, or 0 when it does neither or the address is unknown
	// The registers it reads and writes, indexed by A64::Register, without the stack pointer of native code.
	std::bitset<A64::Register::kNumberOfRegisters> reads;
	std::bitset<A64::Register::kNumberOfRegisters> writes;
};

class Disassembler
{
public:
	Disassembler();
	~Disassembler() { cs_close(&cshandle); }
	Disassembler(const Disassembler&) = delete;
	Disassembler(Disassembler&&) = delete;
	Disassembler& operator=(const Disassembler&) = delete;

	AsmInstructions Disasm(const uint8_t* code, size_t code_size, uint64_t address);
	MachineInstr Decode(const cs_insn& insn) const;

private:
	csh cshandle;
};

