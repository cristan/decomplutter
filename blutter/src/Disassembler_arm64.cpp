#include "pch.h"
#include "Disassembler.h"

namespace A64 {
const char* Register::RegisterNames[] = {
	"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9",
	"r10", "r11", "r12", "r13", "r14", "rSP", "r16", "r17", "r18", "r19",
	"r20", "r21", "rNULL", "r23", "r24", "r25", "rTHR", "rPP", "rHEAP", "rFP",
	"r30", "r31",
	"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "d8", "d9",
	"d10", "d11", "d12", "d13", "d14", "d15", "d16", "d17", "d18", "d19",
	"d20", "d21", "d22", "d23", "d24", "d25", "d26", "d27", "d28", "d29", "d30", "d31",
	"rCSP", "rZR", "NZCV",
};
}

// singleton of capstone handle. use for global resolve instruction names of aarch64
static csh g_cshandle;
const char* GetCsInstructionName(arm64_insn instruction)
{
	if (g_cshandle == 0)
		cs_open(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, &g_cshandle);
	return cs_insn_name(g_cshandle, instruction);
}

Disassembler::Disassembler()
{
	if (cs_open(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, &cshandle) != CS_ERR_OK)
		throw std::runtime_error("Cannot open capstone engine");

	cs_option(cshandle, CS_OPT_DETAIL, CS_OPT_ON);
}

MachineInstr Disassembler::Decode(const cs_insn& insn) const
{
	const auto& detail = insn.detail->arm64;
	MachineInstr machineInstr{ .addr = insn.address, .id = insn.id, .cc = detail.cc, .writesFlags = detail.update_flags };
	if (cs_insn_group(cshandle, &insn, CS_GRP_BRANCH_RELATIVE)) {
		const auto& lastOperand = detail.operands[detail.op_count - 1];
		if (lastOperand.type == ARM64_OP_IMM)
			machineInstr.branchTarget = lastOperand.imm;
	}
	// Capstone 5 reports that `stlr` only reads memory, so its access flags can't tell.
	machineInstr.mayStoreToMemory = !std::string_view(insn.mnemonic).starts_with("ld")
		&& std::any_of(detail.operands, detail.operands + detail.op_count, [](const cs_arm64_op& operand) { return operand.type == ARM64_OP_MEM; });
	cs_regs reads, writes;
	uint8_t readCount, writeCount;
	cs_regs_access(cshandle, &insn, reads, &readCount, writes, &writeCount);
	const auto toSet = [](const cs_regs& regs, uint8_t count) {
		std::bitset<A64::Register::kNumberOfRegisters> set;
		for (int i = 0; i < count; ++i) {
			const auto csReg = (arm64_reg)regs[i];
			const auto reg = A64::Register{ csReg };
			if (csReg != ARM64_REG_SP && reg.IsSet() && reg < A64::Register::kNumberOfRegisters)
				set.set(reg);
		}
		return set;
	};
	machineInstr.reads = toSet(reads, readCount);
	machineInstr.writes = toSet(writes, writeCount);

	// Capstone 5 reports the first operand of these compares as written, and that of these shifts, extensions and moves as read too.
	switch (insn.id) {
	case ARM64_INS_CMP:
	case ARM64_INS_CMN:
	case ARM64_INS_TST:
		machineInstr.reads |= machineInstr.writes;
		machineInstr.writes.reset();
		break;
	case ARM64_INS_ASR:
	case ARM64_INS_FMOV:
	case ARM64_INS_LSL:
	case ARM64_INS_LSR:
	case ARM64_INS_SBFIZ:
	case ARM64_INS_SBFX:
	case ARM64_INS_SXTB:
	case ARM64_INS_SXTH:
	case ARM64_INS_SXTW:
	case ARM64_INS_UBFIZ:
	case ARM64_INS_UBFX:
	case ARM64_INS_UXTB:
	case ARM64_INS_UXTH:
		machineInstr.reads &= ~machineInstr.writes;
		for (int i = 1; i < detail.op_count; ++i)
			if (detail.operands[i].type == ARM64_OP_REG && A64::Register{ detail.operands[i].reg } == A64::Register{ detail.operands[0].reg })
				machineInstr.reads |= machineInstr.writes;
		break;
	case ARM64_INS_EOR:
		// Dart zeroes a register by xoring it with itself.
		if (detail.operands[2].type == ARM64_OP_REG && detail.operands[2].shift.type == ARM64_SFT_INVALID && detail.operands[1].reg == detail.operands[2].reg)
			machineInstr.reads.reset();
		break;
	}
	return machineInstr;
}
