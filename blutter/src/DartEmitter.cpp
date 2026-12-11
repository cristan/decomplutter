#include "pch.h"
#include "DartEmitter.h"
#include "ExprDag.h"
#include "FunctionCfg.h"
#include "Ssa.h"
#include "Structure.h"
#include "il.h"
#include "DartFunction.h"
#include "DartClass.h"
#include "Util.h"
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

enum class IlClass { Allowed, Call, SpStore, Unmodeled, Effectful };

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
	case ILInstr::LoadStackSlot:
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
	case ILInstr::MoveArgument:
		return IlClass::SpStore;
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

// Returns whether a block is the slow path of the stack-overflow check:
// only the call to a StackOverflow stub and the jump back.
bool isStackOverflowSlowPath(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns, int block) {
	for (const auto& il : il_insns) {
		if (blockContaining(cfg.Blocks(), il->Start()) != block)
			continue;
		if (il->Kind() == ILInstr::Call) {
			auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
			if (callee != nullptr && callee->IsStub() && callee->Name().find("StackOverflow") != std::string::npos)
				continue;
		}
		if (il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il.get())->machineInstr.id == ARM64_INS_B)
			continue;
		return false;
	}
	return true;
}

// The Dart text of a call, and the class or top-level function it names, if any.
struct DartCall {
	std::string text;
	const DartClass* namedClass = nullptr;
	DartFunction* namedFunction = nullptr;
};

// Returns the Dart of a call to a top-level function, a static method or a function without a name,
// such as `TaskbarHelper.clearProgressBar()` or `fn_0x4c7068(/* unknown arguments */)`, with the class of a static method
// or the function of the others.
// Which registers and stack slots hold the arguments depends on compile-time data the app doesn't contain,
// so the arguments are only written for a callee that takes none.
std::optional<DartCall> dartCall(DartFnBase* callee) {
	if (callee == nullptr || callee->IsStub())
		return std::nullopt;
	auto* fn = static_cast<DartFunction*>(callee);
	if (fn->Name() == "__unknown_function__")
		return DartCall{ std::format("fn_{:#x}({})", fn->Address(), UnknownArguments), nullptr, fn };
	const auto& func = dart::Function::Handle(fn->Ptr());
	if (func.kind() != dart::UntaggedFunction::kRegularFunction || !func.is_static() || func.is_extension_member())
		return std::nullopt;
	const auto& cls = fn->Class();
	if (!Util::IsDartIdentifier(fn->Name()) || (!cls.IsTopClass() && !Util::IsDartIdentifier(cls.Name())))
		return std::nullopt;
	const auto& sig = dart::FunctionType::Handle(func.signature());
	const auto args = !sig.IsNull() && sig.NumParameters() == 0 && !func.IsGeneric() ? std::string_view() : UnknownArguments;
	if (cls.IsTopClass())
		return DartCall{ std::format("{}({})", fn->Name(), args), nullptr, fn };
	return DartCall{ std::format("{}.{}({})", cls.Name(), fn->Name(), args), &cls };
}

// Returns the Dart text of a direct call to an instance method on `this` or a parameter, such as `arg0.toJson()`,
// or nothing when it can't write the call.
// valueInR1 gives the value in r1 at the call.
// As for dartCall, the arguments are only written for a method that takes none.
std::optional<std::string> dartInstanceCall(DartFnBase* callee, const std::function<ReturnValueRender()>& valueInR1) {
	if (callee == nullptr || callee->IsStub())
		return std::nullopt;
	auto* fn = static_cast<DartFunction*>(callee);
	const auto& func = dart::Function::Handle(fn->Ptr());
	if (func.kind() != dart::UntaggedFunction::kRegularFunction || func.is_static() || func.is_extension_member() || !Util::IsDartIdentifier(fn->Name()))
		return std::nullopt;
	auto* analyzed = fn->GetAnalyzedData();
	if (analyzed == nullptr || analyzed->params.empty() || analyzed->params[0].paramReg != A64::Register::R1)
		return std::nullopt;
	const auto receiver = valueInR1();
	if (receiver.kind != ReturnValueKind::Param)
		return std::nullopt;
	const auto& sig = dart::FunctionType::Handle(func.signature());
	const auto args = !sig.IsNull() && sig.NumParameters() == sig.num_implicit_parameters() && !func.IsGeneric() ? std::string_view() : UnknownArguments;
	return std::format("{}.{}({})", receiver.text, fn->Name(), args);
}

}  // namespace

std::string UnimplementedStatement(uint64_t fnAddr) {
	return std::format("throw UnimplementedError('decompiled: {:#x}');", fnAddr);
}

bool D0WrittenLast(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr) {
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

std::optional<DecompiledBody> EmitFunctionDart(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, const std::function<bool(const DartClass&)>& isNameable, EmitterStats& stats) {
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
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !isStackOverflowSlowPath(cfg, il_insns, block)) {
			++stats.rejectUnreachableCode;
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

	struct Call {
		uint64_t addr;
		DartCall dart;
	};
	std::vector<Call> calls;
	bool hasCall = false, hasSpStore = false, hasUnmodeled = false, hasEffect = false;
	for (const auto& il : il_insns) {
		const int block = blockContaining(cfg.Blocks(), il->Start());
		if (block < 0 || cfg.Idom()[block] == -1)
			continue;
		if (interpolation && interpolation->instructionAddrs.contains(il->Start()))
			continue;
		switch (classifyIl(il.get())) {
		case IlClass::Call:
			if (il->Kind() == ILInstr::Call) {
				const auto valueInR1 = [&]() -> ReturnValueRender {
					const auto use = reaching.useOf.find({ il->Start(), A64::Register::R1 });
					if (use == reaching.useOf.end())
						return { "", false, ReturnValueKind::Unrecovered };
					return RenderReturnValue(il_insns, reaching, params, isRecovered, use->second);
				};
				auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
				auto dart = dartCall(callee);
				if (!dart)
					if (const auto instanceCall = dartInstanceCall(callee, valueInR1))
						dart = DartCall{ *instanceCall };
				if (dart) {
					calls.push_back({ il->Start(), *dart });
					break;
				}
			}
			hasCall = true;
			break;
		case IlClass::SpStore:
			hasSpStore = true;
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
	if (hasUnmodeled || (hasSpStore && calls.empty())) {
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

	DecompiledBody body;
	for (const auto& call : calls) {
		body.statements.push_back(call.dart.text + ";");
		if (call.dart.namedClass != nullptr)
			body.namedClasses.insert(call.dart.namedClass);
		if (call.dart.namedFunction != nullptr)
			body.namedFunctions.insert(call.dart.namedFunction);
	}
	const auto allNameable = [&](const std::set<const DartClass*>& classes) {
		return std::ranges::all_of(classes, [&](const DartClass* dartCls) { return isNameable(*dartCls); });
	};
	if (!allNameable(body.namedClasses)) {
		++stats.rejectUnnameableClass;
		return std::nullopt;
	}
	const auto finish = [&](const std::string& value) {
		body.statements.push_back(returnStatement(value));
		++stats.emittedReal;
		if (!calls.empty())
			++stats.emittedWithCalls;
		return body;
	};

	const auto returnedCall = std::find_if(calls.begin(), calls.end(), [&](const Call& call) {
		return returnValue->kind == SsaValue::Def && returnValue->var.reg == 0 && returnValue->defAddr == call.addr;
	});
	if (returnedCall != calls.end()) {
		// Without variables, a call's result can only be returned when nothing runs after it.
		if (returnedCall != calls.end() - 1) {
			++stats.rejectReturnUnexpressible;
			return std::nullopt;
		}
		body.statements.pop_back();
		++stats.emittedReturnedCall;
		return finish(returnedCall->dart.text);
	}
	if (interpolation) {
		++stats.emittedInterpolation;
		return finish(interpolation->text);
	}

	const ReturnValueRender value = RenderReturnValue(il_insns, reaching, params, isRecovered, returnValue);
	switch (value.kind) {
	case ReturnValueKind::Literal:
		if (!allNameable(value.namedClasses)) {
			++stats.rejectUnnameableClass;
			return std::nullopt;
		}
		++stats.emittedLiteral;
		body.namedClasses.insert(value.namedClasses.begin(), value.namedClasses.end());
		return finish(value.text);
	case ReturnValueKind::Param:
		++stats.emittedParam;
		return finish(value.text);
	case ReturnValueKind::Double:
		if (!value.grounded) {
			++stats.rejectDoubleNonRoundtrip;
			return std::nullopt;
		}
		++stats.emittedDouble;
		return finish(value.text);
	case ReturnValueKind::StringLiteral:
		if (!value.grounded) {
			++stats.rejectStringUnencodable;
			return std::nullopt;
		}
		++stats.emittedString;
		return finish(value.text);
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
