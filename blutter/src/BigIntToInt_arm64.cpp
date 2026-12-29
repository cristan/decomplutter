#include "pch.h"
#include "DartFunction.h"
#include "Disassembler_arm64.h"
#include "FunctionAnalyzer_arm64.h"
#include "il.h"
#include <map>
#include <set>

#ifndef NO_CODE_ANALYSIS

namespace {

using Values = std::map<int, std::string>;   // what each register holds

int registerOf(const AsmOperand& operand) {
	return (int)A64::Register{ operand.reg };
}

// Adds each path's checks and final resultReg to `paths`, or returns false at an instruction it doesn't run.
bool runPaths(AsmIterator insn, uint64_t end, int resultReg, Values values, std::string checks, std::string compared, std::multiset<std::string>& paths) {
	static const std::map<std::pair<std::string, int32_t>, std::string> fields{ { { "bigInt", 0xf }, "used" }, { { "bigInt", 7 }, "isNegative" },
		{ { "bigInt", 0xb }, "digits" }, { { "digits", 0x13 }, "length" }, { { "digits", 0x17 }, "digit0" }, { { "digits", 0x1b }, "digit1" } };
	while (insn.address() != end) {
		const auto source = [&](int operandIndex) {
			const auto& operand = insn.ops(operandIndex);
			if (operand.type == ARM64_OP_IMM)
				return std::to_string(operand.imm);
			return operand.reg == ARM64_REG_XZR ? std::string("0") : values[registerOf(operand)];
		};
		std::string result;
		switch (insn.id()) {
		case ARM64_INS_LDUR: {
			const auto field = fields.find({ values[(int)A64::Register{ insn.ops(1).mem.base }], insn.ops(1).mem.disp });
			if (field == fields.end())
				return false;
			result = field->second;
			break;
		}
		case ARM64_INS_ADD:
			if (!decompressesPointer(insn))
				return false;
			result = source(1);
			break;
		case ARM64_INS_MOV:
		case ARM64_INS_MOVZ:
		case ARM64_INS_SBFX:
		case ARM64_INS_UBFX:
			result = source(1);
			break;
		case ARM64_INS_NEG:
			result = "-" + source(1);
			break;
		case ARM64_INS_LSL:
			result = source(1) + "<<" + source(2);
			break;
		case ARM64_INS_ORR:
			result = source(1) == "0" ? source(2) : source(1) + "|" + source(2);
			break;
		case ARM64_INS_CMP:
			compared = source(0) + " " + source(1);
			++insn;
			continue;
		case ARM64_INS_CBNZ:
		case ARM64_INS_TBNZ:
		case ARM64_INS_B: {
			// Jumps to the range error of a list index.
			if (insn.IsBranch(ARM64_CC_HS)) {
				++insn;
				continue;
			}
			const auto target = (uint64_t)insn.ops(insn.op_count() - 1).imm;
			if (target <= insn.address() || target > end)
				return false;
			if (insn.IsBranch()) {
				insn = AsmIterator(insn, target);
				continue;
			}
			std::string check;
			if (insn.id() == ARM64_INS_CBNZ)
				check = source(0) + " != 0";
			else if (insn.id() == ARM64_INS_TBNZ && insn.ops(1).imm == dart::kBoolValueBitPosition)
				check = "not " + source(0);
			else if (insn.IsBranch(ARM64_CC_NE))
				check = "not equal " + compared;
			else if (insn.IsBranch(ARM64_CC_GE))
				check = "at least " + compared;
			else
				return false;
			if (!runPaths(AsmIterator(insn, target), end, resultReg, values, checks + check + ", ", compared, paths))
				return false;
			checks += "no " + check + ", ";
			++insn;
			continue;
		}
		default:
			return false;
		}
		values[registerOf(insn.ops(0))] = result;
		++insn;
	}
	paths.insert(checks + values[resultReg]);
	return true;
}

}  // namespace

std::unique_ptr<ToIntInstr> FunctionAnalyzer::processBigIntToIntInstr(AsmIterator& insn)
{
	// _BigIntImpl.toInt(), which the compiler inlines.
	// The match starts after the load of _used, whose value later code can reuse.
	if (insn.id() != ARM64_INS_CBNZ || insn.address() == dartFn->Address())
		return nullptr;
	auto load = insn;
	--load;
	if (load.id() != ARM64_INS_LDUR || load.ops(1).mem.disp != 0xf || A64::Register{ load.ops(0).reg } != A64::Register{ insn.ops(0).reg })
		return nullptr;
	const A64::Register bigInt{ load.ops(1).mem.base };
	const A64::Register used{ load.ops(0).reg };
	const auto start = insn.address();
	InsnMarker marker(insn);
	++insn;
	if (!insn.IsMovz() || insn.ops(1).imm != 0)
		return nullptr;
	const A64::Register result{ insn.ops(0).reg };
	++insn;
	if (!insn.IsBranch())
		return nullptr;
	const auto end = (uint64_t)insn.ops(0).imm;
	if (end <= insn.address() || end >= dartFn->AddressEnd())
		return nullptr;

	static const std::multiset<std::string> pathsOfToInt{
		"no used != 0, 0",
		"used != 0, no not equal used 1, no not isNegative, -digit0",
		"used != 0, no not equal used 1, not isNegative, digit0",
		"used != 0, not equal used 1, no not equal used 2, no at least digit1 2147483648, no not isNegative, -digit1<<32|digit0",
		"used != 0, not equal used 1, no not equal used 2, no at least digit1 2147483648, not isNegative, digit1<<32|digit0",
		"used != 0, not equal used 1, no not equal used 2, at least digit1 2147483648, no not isNegative, -9223372036854775808",
		"used != 0, not equal used 1, no not equal used 2, at least digit1 2147483648, not isNegative, 9223372036854775807",
		"used != 0, not equal used 1, not equal used 2, no not isNegative, -9223372036854775808",
		"used != 0, not equal used 1, not equal used 2, not isNegative, 9223372036854775807",
	};
	std::multiset<std::string> paths;
	if (!runPaths(AsmIterator(insn, start), end, (int)result, { { (int)bigInt, "bigInt" }, { (int)used, "used" } }, "", "", paths) || paths != pathsOfToInt)
		return nullptr;
	insn = AsmIterator(insn, end);
	marker.Take();
	return std::make_unique<ToIntInstr>(insn.Wrap(start), "toInt", result, bigInt);
}
#endif // NO_CODE_ANALYSIS
