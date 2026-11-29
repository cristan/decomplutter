#include "pch.h"
#include "DartEmitter.h"
#include "ExprDag.h"
#include "FunctionCfg.h"
#include "Ssa.h"
#include "Structure.h"
#include "il.h"
#include <format>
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

std::string returnLine(const std::string& value) {
	return std::format("    // dart: return {};\n", value);
}

}  // namespace

std::string EmitFunctionDart(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, uint64_t fnAddr, EmitterStats& stats) {
	if (tree.root == -1) {
		++stats.treeDeclined;
		return {};
	}

	const std::string stub = std::format("    // dart: throw UnimplementedError('decompiled: {:#x}');\n", fnAddr);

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
		return stub;
	}
	if (hasBranch) {
		++stats.rejectBranch;
		return stub;
	}

	bool hasCall = false, hasUnmodeled = false, hasEffect = false;
	for (const auto& il : il_insns) {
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
		return stub;
	}
	if (hasUnmodeled) {
		++stats.rejectUnmodeled;
		return stub;
	}
	if (hasEffect) {
		++stats.rejectEffectful;
		return stub;
	}

	// The structural gate passed. A branch-free function has exactly one Return region, and Seq and
	// Block regions emit nothing here, so the whole body is this return.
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
	const auto ra = retAddrOfBlock.find(returnRegion->header);
	if (ra == retAddrOfBlock.end()) {
		++stats.rejectReturnUnrecovered;   // trap or indirect tail, not a ReturnInstr
		return stub;
	}
	const auto rv = reaching.returnOf.find(ra->second);
	if (rv == reaching.returnOf.end()) {
		++stats.rejectReturnUnrecovered;
		return stub;
	}

	const ReturnValueRender value = RenderReturnValue(il_insns, reaching, params, isRecovered, rv->second);
	switch (value.kind) {
	case ReturnValueKind::Literal:
		++stats.emittedReal;
		++stats.emittedLiteral;
		return returnLine(value.text);
	case ReturnValueKind::Param:
		++stats.emittedReal;
		++stats.emittedParam;
		return returnLine(value.text);
	case ReturnValueKind::Double:
		if (!value.grounded) {
			++stats.rejectDoubleNonRoundtrip;
			return stub;
		}
		++stats.emittedReal;
		++stats.emittedDouble;
		return returnLine(value.text);
	case ReturnValueKind::StringLiteral:
		if (!value.grounded) {
			++stats.rejectStringUnencodable;
			return stub;
		}
		++stats.emittedReal;
		++stats.emittedString;
		return returnLine(value.text);
	case ReturnValueKind::Computed:
	case ReturnValueKind::ConstObject:
		++stats.rejectReturnUnexpressible;
		return stub;
	case ReturnValueKind::Unrecovered:
		++stats.rejectReturnUnrecovered;
		return stub;
	}
	return stub;
}
