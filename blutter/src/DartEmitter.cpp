#include "pch.h"
#include "DartEmitter.h"
#include "ExprDag.h"
#include "FunctionCfg.h"
#include "Ssa.h"
#include "Structure.h"
#include "il.h"
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

enum class IlClass { Allowed, Call, Unmodeled, Effectful };

IlClass classifyIl(ILInstr* il) {
	switch (il->Kind()) {
	// Frame scaffolding that produces no statement, and pure value defs that fold into an expression.
	case ILInstr::EnterFrame:
	case ILInstr::LeaveFrame:
	case ILInstr::AllocateStack:
	case ILInstr::CheckStackOverflow:
	case ILInstr::SaveRegister:
	case ILInstr::RestoreRegister:
	case ILInstr::SetupParameters:
	case ILInstr::DecompressPointer:
	case ILInstr::Return:
	case ILInstr::MoveReg:
	case ILInstr::LoadFrameSlot:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadField:
	case ILInstr::LoadArrayElement:
	case ILInstr::LoadClassId:
	case ILInstr::LoadTaggedClassIdMayBeSmi:
	case ILInstr::LoadInt32:
	case ILInstr::Compare:
	case ILInstr::Select:
	case ILInstr::BinaryOp:
	case ILInstr::UnaryOp:
		return IlClass::Allowed;
	case ILInstr::LoadValue:
		// A real LoadValueInstr defines a register; StoreObjectPoolInstr shares this kind but writes
		// into the pool, so it defines no register and its write would be dropped.
		return il->GetRegisterLoad().reg.IsSet() ? IlClass::Allowed : IlClass::Effectful;
	case ILInstr::Call:
	case ILInstr::GdtCall:
	case ILInstr::ClosureCall:
		return IlClass::Call;
	case ILInstr::Unknown:
		return IlClass::Unmodeled;
	default:
		// Stores, barriers, static-field reads and writes, runtime calls, casts, allocations, boxes,
		// branches and any kind not modelled above: a side effect or value the emitter would drop.
		// StoreStaticField shares ILInstr::LoadStaticField, so neither may move to the allowed set
		// above or a static write would vanish.
		return IlClass::Effectful;
	}
}

// The block whose address range holds addr: the block with the greatest start not past addr.
int blockContaining(const std::vector<CfgBlock>& blocks, uint64_t addr) {
	int found = -1;
	uint64_t best = 0;
	for (int i = 0; i < (int)blocks.size(); ++i)
		if (blocks[i].startAddr <= addr && (found == -1 || blocks[i].startAddr > best)) {
			found = i;
			best = blocks[i].startAddr;
		}
	return found;
}

std::string returnStatement(const std::string& value) {
	return std::format("return {};", value);
}

}  // namespace

std::string UnimplementedStatement(uint64_t fnAddr) {
	return std::format("throw UnimplementedError('decompiled: {:#x}');", fnAddr);
}

// Returns whether d0 rather than r0 was written last on some path to the return at retAddr.
// A function that returns an unboxed double returns it in d0, so r0 then holds something else.
static bool D0WrittenLast(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr) {
	const auto& blocks = cfg.Blocks();
	const auto blockEnd = [&](int block) { return block + 1 < (int)blocks.size() ? blocks[block + 1].startAddr : UINT64_MAX; };
	std::set<int> visited;
	const std::function<bool(int, uint64_t)> lastWriteIsD0 = [&](int block, uint64_t before) {
		for (auto it = std::ranges::lower_bound(machineInstrs, before, {}, &MachineInstr::addr);
			it != machineInstrs.begin() && std::prev(it)->addr >= blocks[block].startAddr; --it) {
			const auto& instr = *std::prev(it);
			if (instr.writes[A64::Register::V0])
				return true;
			if (instr.writes[A64::Register::R0] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
				return false;
		}
		if (!visited.insert(block).second)
			return false;
		return std::ranges::any_of(blocks[block].preds, [&](int pred) { return lastWriteIsD0(pred, blockEnd(pred)); });
	};
	return lastWriteIsD0(blockContaining(blocks, retAddr), retAddr);
}

std::optional<std::string> EmitFunctionDart(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, EmitterStats& stats) {
	if (tree.root == -1) {
		++stats.treeDeclined;
		return std::nullopt;
	}

	bool hasLoop = cfg.LoopCount() != 0;
	bool hasBranch = false;
	for (const auto& region : tree.regions) {
		switch (region.kind) {
		case RegionKind::While:
		case RegionKind::Break:
		case RegionKind::Continue:
			hasLoop = true;
			break;
		case RegionKind::IfThen:
		case RegionKind::IfThenElse:
			hasBranch = true;
			break;
		default:
			break;
		}
	}
	if (hasLoop) {
		++stats.rejectLoop;
		return std::nullopt;
	}
	if (hasBranch) {
		++stats.rejectBranch;
		return std::nullopt;
	}

	// The loop and branch gates passed. A branch-free function has exactly one Return region, and Seq
	// and Block regions emit nothing here, so the whole body is this return.
	const Region* returnRegion = nullptr;
	for (const auto& region : tree.regions)
		if (region.kind == RegionKind::Return) {
			returnRegion = &region;
			break;
		}
	ASSERT(returnRegion != nullptr);

	std::unordered_map<int, uint64_t> retAddrOfBlock;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::Return) {
			const int block = blockContaining(cfg.Blocks(), il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}
	std::optional<uint64_t> retAddr;
	if (const auto it = retAddrOfBlock.find(returnRegion->header); it != retAddrOfBlock.end())
		retAddr = it->second;
	SsaValue* returnValue = nullptr;
	if (retAddr)
		if (const auto it = reaching.returnOf.find(*retAddr); it != reaching.returnOf.end())
			returnValue = it->second;
	const auto interpolation = returnValue != nullptr
		? RenderStringInterpolation(il_insns, reaching, params, isRecovered, returnValue)
		: std::nullopt;

	bool hasCall = false, hasUnmodeled = false, hasEffect = false;
	for (const auto& il : il_insns) {
		const int block = blockContaining(cfg.Blocks(), il->Start());
		if (block < 0 || cfg.Idom()[block] == -1)
			continue;
		if (interpolation && interpolation->instructionAddrs.contains(il->Start()))
			continue;
		switch (classifyIl(il.get())) {
		case IlClass::Call:
			hasCall = true;
			break;
		case IlClass::Unmodeled:
			hasUnmodeled = true;
			break;
		case IlClass::Effectful:
			hasEffect = true;
			break;
		default:
			break;
		}
	}
	if (hasCall) {
		++stats.rejectCall;
		return std::nullopt;
	}
	if (hasUnmodeled) {
		++stats.rejectUnmodeled;
		return std::nullopt;
	}
	if (hasEffect) {
		++stats.rejectEffectful;
		return std::nullopt;
	}

	for (const auto& retAddr : std::views::keys(reaching.returnOf))
		if (D0WrittenLast(cfg, machineInstrs, retAddr)) {
			++stats.rejectReturnUnexpressible;
			return std::nullopt;
		}

	if (!retAddr) {
		++stats.rejectReturnUnrecovered;   // trap or indirect tail, not a ReturnInstr
		return std::nullopt;
	}
	if (returnValue == nullptr) {
		++stats.rejectReturnUnrecovered;
		return std::nullopt;
	}
	if (interpolation) {
		++stats.emittedReal;
		++stats.emittedInterpolation;
		return returnStatement(interpolation->text);
	}

	const ReturnValueRender value = RenderReturnValue(il_insns, reaching, params, isRecovered, returnValue);
	switch (value.kind) {
	case ReturnValueKind::Literal:
		++stats.emittedReal;
		++stats.emittedLiteral;
		return returnStatement(value.text);
	case ReturnValueKind::Param:
		++stats.emittedReal;
		++stats.emittedParam;
		return returnStatement(value.text);
	case ReturnValueKind::Double:
		if (!value.grounded) {
			++stats.rejectDoubleNonRoundtrip;
			return std::nullopt;
		}
		++stats.emittedReal;
		++stats.emittedDouble;
		return returnStatement(value.text);
	case ReturnValueKind::StringLiteral:
		if (!value.grounded) {
			++stats.rejectStringUnencodable;
			return std::nullopt;
		}
		++stats.emittedReal;
		++stats.emittedString;
		return returnStatement(value.text);
	case ReturnValueKind::Computed:
	case ReturnValueKind::ConstObject:
		++stats.rejectReturnUnexpressible;
		return std::nullopt;
	case ReturnValueKind::Unrecovered:
		++stats.rejectReturnUnrecovered;
		return std::nullopt;
	}
	return std::nullopt;
}
