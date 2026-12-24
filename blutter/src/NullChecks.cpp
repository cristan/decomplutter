#include "pch.h"
#include "NullChecks.h"
#include "EvaluationOrder.h"
#include "DartExpression.h"
#include <algorithm>
#include <iterator>

NullChecks::NullChecks(const FunctionInstructions& code, const EvaluationOrder& order) : code(code), order(order) {
	for (const int block : code.Cfg().PostOrder())
		if (const auto check = code.NullCheckAtEndOf(block)) {
			checksOf[check->value].push_back(*check);
			checkAddrs.insert(check->instructionAddrs.begin(), check->instructionAddrs.end());
		}
}

bool NullChecks::HasOneCheckBeforeAllReads(SsaValue* value) const {
	return checksOf.at(value).size() == 1 && isReadOnlyAfterChecks(value);
}

void NullChecks::Consume(SsaValue* value, Consumed& consumed) const {
	for (const auto& check : checksOf.at(value))
		consumed.instructions.insert(check.instructionAddrs.begin(), check.instructionAddrs.end());
}

bool NullChecks::ConsumeCheckOfResult(SsaValue* result, uint64_t statementAddr, Consumed& consumed) {
	const auto checks = checksOf.find(result);
	if (checks == checksOf.end() || checks->second.size() != 1)
		return false;
	if (!order.ReachesAnyBeforeFieldChange(statementAddr, { checks->second.front().compareAddr }))
		return false;
	Consume(result, consumed);
	checksOf.erase(checks);
	return true;
}

std::vector<uint64_t> NullChecks::addrsWhereDartReads(const SsaValue* value) const {
	const auto& reaching = code.Reaching();
	std::vector<uint64_t> addrs;
	for (const uint64_t use : order.UseAddrs(value)) {
		ILInstr* il = code.InstructionAt(use);
		switch (il->Kind()) {
		case ILInstr::MoveReg:
		case ILInstr::StoreFrameSlot:
			break;
		case ILInstr::MoveArgument:
			for (const auto& [callAndSlot, store] : reaching.stackArgumentAtCall)
				if (store.first == use)
					addrs.push_back(callAndSlot.first);
			break;
		case ILInstr::LoadField:
		case ILInstr::LoadClassId:
			if (const auto loaded = reaching.defOf.lower_bound({ use, 0 }); loaded != reaching.defOf.end() && loaded->first.first == use)
				std::ranges::copy(addrsWhereDartReads(loaded->second), std::back_inserter(addrs));
			break;
		default:
			addrs.push_back(use);
		}
	}
	for (const auto* user : value->users)
		if (user->kind == SsaValue::Phi && user->replacedBy == nullptr) {
			const auto preds = code.Cfg().ReachablePreds(user->block);
			for (size_t i = 0; i < preds.size(); ++i)
				if (finalReplacement(user->operands[i]) == value)
					addrs.push_back(code.Cfg().BlockEnd(preds[i]) - 1);
		}
	return addrs;
}

std::vector<uint64_t> NullChecks::addrsWhereDartReadsOutsideChecks(SsaValue* value) const {
	auto addrs = addrsWhereDartReads(value);
	std::erase_if(addrs, [&](uint64_t addr) { return std::ranges::count(checksOf.at(value), addr, &NullCheck::compareAddr) != 0; });
	return addrs;
}

bool NullChecks::isReadOnlyAfterChecks(SsaValue* value) const {
	return std::ranges::all_of(addrsWhereDartReadsOutsideChecks(value), [&](uint64_t addr) {
		const int block = code.BlockOf(addr);
		return std::ranges::any_of(checksOf.at(value), [&](const NullCheck& check) {
			const int checkBlock = code.BlockOf(check.compareAddr);
			return checkBlock == block ? check.compareAddr < addr : code.Cfg().Dominates(checkBlock, block);
		});
	});
}

bool NullChecks::IsCheckedWhereRead(SsaValue* value) const {
	auto* load = code.FieldLoadOf(value);
	if (!isReadOnlyAfterChecks(value) || (load != nullptr && order.MayChangeBeforeRead(value, load, std::nullopt)))
		return false;
	const auto addrs = addrsWhereDartReadsOutsideChecks(value);
	return std::ranges::all_of(checksOf.at(value), [&](const NullCheck& check) { return order.ReachesAnyBeforeFieldChange(check.compareAddr, addrs); });
}
