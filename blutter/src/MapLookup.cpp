#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartFunction.h"
#include "il.h"
#include <algorithm>

namespace {

struct SentinelLookupGuard {
	CompareInstr* compare;
	uint64_t branchAddr;
	uint64_t normalTarget;
};

// A read of a map by a key, such as `AppConfig.config["theme"]`.
// When Dart inlines it, the code calls `_getValueOrData`, which returns the key's value, or the map's `_data` when the map doesn't have the key.
// Then it compares the result with `_data`, which dataLoad loads, and replaces it with null when they are equal.
// Its instructions leave out the compare, the branch and the load of null, none of which reads the map or the key.
class MapLookup : public Operation {
public:
	MapLookup(const FunctionInstructions& code, CallInstr* call, LoadFieldInstr* dataLoad, const RegisterRead& mapRead, const RegisterRead& keyRead, SsaValue* map, SsaValue* key, SsaValue* value,
		std::optional<int64_t> keyImmediate, std::set<uint64_t> instructionAddrs = {}, std::map<uint64_t, uint64_t> branchTargets = {})
		: code(code), Operation(instructionAddrs.empty() ? (dataLoad != nullptr ? std::set<uint64_t>{ call->Start(), dataLoad->Start() } : std::set<uint64_t>{ call->Start() }) : std::move(instructionAddrs), call->Start(), value, "mapValue"),
		mapRead(mapRead), keyRead(keyRead), map(map), key(key), keyImmediate(keyImmediate), branchTargets(std::move(branchTargets)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto mapText = writeValue(mapRead.addr, mapRead.reg, consumed);
		const auto keyText = keyImmediate ? std::optional(literal(std::to_string(*keyImmediate))) : writeValue(keyRead.addr, keyRead.reg, consumed);
		if (keyImmediate && key != nullptr && key->defAddr != 0)
			consumed.instructions.insert(key->defAddr);
		if (!mapText || !keyText)
			return std::nullopt;
		return DartCall{ operandText(*mapText, kPrimaryPrecedence) + "[" + keyText->text + "]" };
	}

	std::vector<SsaValue*> ReadValues() const override {
		return key != nullptr ? std::vector{ map, key } : std::vector{ map };
	}

	std::map<uint64_t, uint64_t> ConsumedBranchTargets() const override { return branchTargets; }

private:
	const FunctionInstructions& code;
	RegisterRead mapRead;
	RegisterRead keyRead;
	SsaValue* map;
	SsaValue* key;
	std::optional<int64_t> keyImmediate;
	std::map<uint64_t, uint64_t> branchTargets;
};

std::pair<RegisterRead, RegisterRead> readsOfArguments(const FunctionInstructions& code, CallInstr* call) {
	if (kPassesArgumentsInRegisters) {
		const auto registers = *ArgumentRegistersOf(*call->GetFunction()->AsFunction());
		return { { call->Start(), registers[0] }, { call->Start(), registers[1] } };
	}
	const auto readInSlot = [&](int slot) {
		const auto [storeAddr, reg] = code.Reaching().stackArgumentAtCall.at({ call->Start(), slot });
		return RegisterRead{ storeAddr, A64::Register::Value{ reg } };
	};
	return { readInSlot(1), readInSlot(0) };
}

// Some SDK versions use the result of _getValueOrData directly in a guard instead
// of materialising a null Phi. The first branch skips the sentinel path, and a
// later comparison consumes the value on the non-sentinel path. This is safe to
// project only when the later branch shares the first branch's sentinel target.
// That relation excludes containsKey, update and other users whose result is not
// the value returned by a map lookup.
struct BookkeepingStep {
	int kind;
	int first;
	int second;
	const VarValue* constant;
	std::string text;
	bool operator==(const BookkeepingStep&) const = default;
};

struct BookkeepingPath {
	int join;
	std::vector<BookkeepingStep> steps;
};

std::optional<BookkeepingPath> bookkeepingPathToJoin(const FunctionInstructions& code, int start) {
	const auto& cfg = code.Cfg();
	const auto& blocks = cfg.Blocks();
	BookkeepingPath path{ start, {} };
	if (start < 0)
		return std::nullopt;
	if (blocks[start].preds.size() > 1)
		return path;
	std::set<int> visited;
	int block = start;
	while (visited.insert(block).second && !cfg.IsLoopHeader(block) && !cfg.IsCatchBlock(block)) {
		for (const auto& il : code.InstructionsIn(block)) {
			switch (il->Kind()) {
			case ILInstr::LoadFrameSlot: {
				const auto* load = static_cast<const LoadFrameSlotInstr*>(il.get());
				path.steps.push_back({ (int)il->Kind(), load->fpOffset, (int)load->dstReg, nullptr, {} });
				break;
			}
			case ILInstr::LoadValue: {
				const auto load = il->GetRegisterLoad();
				path.steps.push_back({ (int)il->Kind(), (int)load.reg, 0, load.value, {} });
				break;
			}
			case ILInstr::MoveReg: {
				const auto* move = static_cast<const MoveRegInstr*>(il.get());
				path.steps.push_back({ (int)il->Kind(), (int)move->srcReg, (int)move->dstReg, nullptr, {} });
				break;
			}
			case ILInstr::DecompressPointer:
				path.steps.push_back({ (int)il->Kind(), 0, 0, nullptr, il->ToString() });
				break;
			case ILInstr::Unknown:
				if (static_cast<const UnknownInstr*>(il.get())->machineInstr.id != ARM64_INS_B)
					return std::nullopt;
				break;
			default:
				return std::nullopt;
			}
		}
		if (blocks[block].succs.size() != 1)
			return std::nullopt;
		const int next = blocks[block].succs.front();
		if (next < 0 || cfg.IsLoopHeader(next) || cfg.IsCatchBlock(next))
			return std::nullopt;
		if (blocks[next].preds.size() > 1) {
			path.join = next;
			return path;
		}
		block = next;
	}
	return std::nullopt;
}

bool sameBookkeepingOutcome(const FunctionInstructions& code, int firstTarget, int secondTarget) {
	if (firstTarget == secondTarget)
		return true;
	const auto first = bookkeepingPathToJoin(code, firstTarget);
	const auto second = bookkeepingPathToJoin(code, secondTarget);
	return first && second && first->join == second->join && first->steps == second->steps;
}

std::optional<SentinelLookupGuard> directGuardAfterSentinel(const FunctionInstructions& code, CallInstr* call,
	SsaValue* valueOrData, SsaValue* dataValue, CompareInstr* sentinelCompare, uint64_t sentinelTarget) {
	const auto& cfg = code.Cfg();
	const int sentinelBlock = code.BlockOf(sentinelCompare->Start());
	const auto sentinelInstructions = code.InstructionsIn(sentinelBlock);
	const auto* sentinelBranch = sentinelInstructions.empty() ? nullptr
		: code.InstructionOfKindAt<ConditionalBranchInstr>(sentinelInstructions.back()->Start(), ILInstr::ConditionalBranch);
	if (sentinelBranch == nullptr)
		return std::nullopt;
	const int sentinelEqualBlock = code.BlockOf(sentinelTarget);
	const uint64_t normalTarget = sentinelBranch->trueTarget == sentinelTarget ? sentinelBranch->falseTarget : sentinelBranch->trueTarget;
	const int normalBlock = code.BlockOf(normalTarget);
	if (sentinelEqualBlock < 0 || normalBlock < 0 || sentinelEqualBlock == normalBlock)
		return std::nullopt;

	std::optional<SentinelLookupGuard> found;
	for (const auto& il : code.All()) {
		if (il->Start() <= call->Start() || il->Kind() != ILInstr::Compare)
			continue;
		auto* compare = static_cast<CompareInstr*>(il);
		if (compare == sentinelCompare || compare->op != CompareInstr::Op::Cmp)
			continue;
		const bool lhsIsValue = compare->lhs.kind == CompareInstr::Operand::Reg && code.ValueReadAt(compare->Start(), compare->lhs.reg) == valueOrData;
		const bool rhsIsValue = compare->rhs.kind == CompareInstr::Operand::Reg && code.ValueReadAt(compare->Start(), compare->rhs.reg) == valueOrData;
		if (lhsIsValue == rhsIsValue)
			continue;
		const auto other = lhsIsValue ? compare->rhs : compare->lhs;
		if (other.kind == CompareInstr::Operand::Reg && code.ValueReadAt(compare->Start(), other.reg) == dataValue)
			continue;
		if (code.ComparesWithSentinel(*compare))
			continue;
		const VarValue* otherConstant = other.kind == CompareInstr::Operand::Reg ? code.ConstantReadAt(compare->Start(), other.reg) : nullptr;
		const bool comparesWithNull = other.IsNull() || (otherConstant != nullptr && otherConstant->RawTypeId() == dart::kNullCid);
		const bool comparesWithKnownNonNull = other.kind == CompareInstr::Operand::Imm
			|| (otherConstant != nullptr && (Immediate(otherConstant).has_value() || otherConstant->RawTypeId() == dart::kBoolCid
				|| otherConstant->RawTypeId() == dart::kStringCid || otherConstant->RawTypeId() == dart::kDoubleCid
				|| (otherConstant->RawTypeId() == dart::kInstanceCid && !static_cast<const VarInstance*>(otherConstant)->enumValueName.empty())));
		if (!comparesWithNull && !comparesWithKnownNonNull)
			continue;
		const int compareBlock = code.BlockOf(compare->Start());
		const auto branch = code.EqualityBranchAtEndOf(compareBlock);
		if (!branch || branch->compare != compare || !cfg.Dominates(normalBlock, compareBlock) || cfg.Dominates(sentinelEqualBlock, compareBlock))
			continue;
		const auto compareInstructions = code.InstructionsIn(compareBlock);
		const auto* conditional = compareInstructions.empty() ? nullptr
			: code.InstructionOfKindAt<ConditionalBranchInstr>(compareInstructions.back()->Start(), ILInstr::ConditionalBranch);
		if (conditional == nullptr)
			continue;
		const uint64_t otherTarget = conditional->trueTarget == branch->targetWhereEqual ? conditional->falseTarget : conditional->trueTarget;
		if (otherTarget == branch->targetWhereEqual)
			continue;
		const uint64_t targetForMissingLookup = comparesWithNull ? branch->targetWhereEqual : otherTarget;
		const int expectedBlock = code.BlockOf(targetForMissingLookup);
		if (expectedBlock < 0 || !sameBookkeepingOutcome(code, sentinelEqualBlock, expectedBlock))
			continue;
		if (found)
			return std::nullopt;
		found = SentinelLookupGuard{ sentinelCompare, sentinelBranch->Start(), normalTarget };
	}
	return found;
}

bool hasPriorVerifiedMapGuard(const FunctionInstructions& code, const CallInstr* call, const SsaValue* map, const SsaValue* key) {
	for (const auto& il : code.All()) {
		if (il->Start() >= call->Start() || il->Kind() != ILInstr::Call)
			continue;
		auto* prior = static_cast<CallInstr*>(il);
		if (prior->GetFunction() == nullptr || !IsGetValueOrData(prior->GetFunction()->FullName()) || !code.AlwaysRunsBefore(prior->Start(), call->Start()))
			continue;
		const auto [priorMapRead, priorKeyRead] = readsOfArguments(code, prior);
		if (code.ValueReadAt(priorMapRead.addr, priorMapRead.reg) != map || code.ValueReadAt(priorKeyRead.addr, priorKeyRead.reg) != key)
			continue;
		SsaValue* priorValue = code.ResultOfCallAt(prior->Start());
		const int priorBlock = code.BlockOf(prior->Start());
		const auto branch = code.EqualityBranchAtEndOf(priorBlock);
		if (priorValue == nullptr || !branch)
			continue;
		LoadFieldInstr* priorDataLoad = nullptr;
		SsaValue* priorDataValue = nullptr;
		bool comparesResult = false;
		for (const auto& operand : { branch->compare->lhs, branch->compare->rhs }) {
			SsaValue* compared = code.ValueReadAt(branch->compare->Start(), operand.reg);
			if (compared == priorValue)
				comparesResult = true;
			else if (compared != nullptr && compared->kind == SsaValue::Def) {
				priorDataLoad = code.InstructionOfKindAt<LoadFieldInstr>(compared->defAddr, ILInstr::LoadField);
				priorDataValue = compared;
			}
		}
		if (comparesResult && priorDataLoad != nullptr && priorDataLoad->offset == dart::LinkedHashBase::data_offset() - dart::kHeapObjectTag
			&& code.ValueReadAt(priorDataLoad->Start(), priorDataLoad->objReg) == map
			&& directGuardAfterSentinel(code, prior, priorValue, priorDataValue, branch->compare, branch->targetWhereEqual))
			return true;
	}
	return false;
}

}  // namespace

std::unique_ptr<Operation> FindMapLookup(const FunctionInstructions& code, CallInstr* call) {
	if (call->GetFunction() == nullptr || !IsGetValueOrData(call->GetFunction()->FullName()))
		return nullptr;
	const auto [mapRead, keyRead] = readsOfArguments(code, call);
	SsaValue* map = code.ValueReadAt(mapRead.addr, mapRead.reg);
	SsaValue* key = code.ValueReadAt(keyRead.addr, keyRead.reg);
	const auto rawKeyImmediate = Immediate(code.ConstantReadAt(keyRead.addr, keyRead.reg));
	const auto keyImmediate = rawKeyImmediate && *rawKeyImmediate % (1 << dart::kSmiTagSize) == 0
		&& dart::Smi::IsValid(*rawKeyImmediate >> dart::kSmiTagSize) ? std::optional(*rawKeyImmediate >> dart::kSmiTagSize) : std::nullopt;
	SsaValue* valueOrData = code.ResultOfCallAt(call->Start());
	const auto& blocks = code.Cfg().Blocks();
	const int block = code.BlockOf(call->Start());
	const auto branch = code.EqualityBranchAtEndOf(block);
	if (!branch) {
		if (keyImmediate && map != nullptr && valueOrData != nullptr && hasPriorVerifiedMapGuard(code, call, map, key))
			return std::make_unique<MapLookup>(code, call, nullptr, mapRead, keyRead, map, key, valueOrData, keyImmediate);
		return nullptr;
	}
	LoadFieldInstr* dataLoad = nullptr;
	SsaValue* dataValue = nullptr;
	bool comparesResult = false;
	for (const auto& operand : { branch->compare->lhs, branch->compare->rhs }) {
		SsaValue* compared = code.ValueReadAt(branch->compare->Start(), operand.reg);
		if (compared == nullptr || compared->kind != SsaValue::Def)
			return nullptr;
		if (compared == valueOrData)
			comparesResult = true;
		else {
			dataLoad = code.InstructionOfKindAt<LoadFieldInstr>(compared->defAddr, ILInstr::LoadField);
			dataValue = compared;
		}
	}
	if (!comparesResult || dataLoad == nullptr || dataLoad->offset != dart::LinkedHashBase::data_offset() - dart::kHeapObjectTag
		|| code.ValueReadAt(dataLoad->Start(), dataLoad->objReg) != map)
		return nullptr;
	const auto sentinelGuard = directGuardAfterSentinel(code, call, valueOrData, dataValue, branch->compare, branch->targetWhereEqual);
	const int missingBlock = code.BlockOf(branch->targetWhereEqual);
	if (missingBlock >= 0 && blocks[missingBlock].preds == std::vector{ block } && blocks[missingBlock].succs.size() == 1) {
		const auto isNullOfMissingBlock = [&](SsaValue* value) {
			if (value->kind != SsaValue::Def || code.BlockOf(value->defAddr) != missingBlock)
				return false;
			const auto load = code.InstructionAt(value->defAddr)->GetRegisterLoad();
			return load.value != nullptr && load.value->RawTypeId() == dart::kNullCid;
		};
		for (SsaValue* value : valueOrData->users)
			if (value->replacedBy == nullptr && value->operands.size() == 2 && value->block == blocks[missingBlock].succs[0]
				&& std::ranges::any_of(value->operands, isNullOfMissingBlock))
				return std::make_unique<MapLookup>(code, call, dataLoad, mapRead, keyRead, map, key, value, keyImmediate);
	}
	if (sentinelGuard) {
		std::set<uint64_t> instructionAddrs{ call->Start(), dataLoad->Start(), sentinelGuard->compare->Start(), sentinelGuard->branchAddr };
		std::map<uint64_t, uint64_t> branchTargets{ { sentinelGuard->branchAddr, sentinelGuard->normalTarget } };
		return std::make_unique<MapLookup>(code, call, dataLoad, mapRead, keyRead, map, key, valueOrData, keyImmediate, std::move(instructionAddrs), std::move(branchTargets));
	}
	// A second lookup is only projected when an earlier lookup on the same map
	// and key already proved the sentinel guard.
	if (keyImmediate && map != nullptr && valueOrData != nullptr && hasPriorVerifiedMapGuard(code, call, map, key))
		return std::make_unique<MapLookup>(code, call, nullptr, mapRead, keyRead, map, key, valueOrData, keyImmediate);
	return nullptr;
}
