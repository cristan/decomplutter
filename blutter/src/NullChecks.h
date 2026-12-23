#pragma once
#include "FunctionInstructions.h"
#include <cstdint>
#include <map>
#include <set>
#include <vector>

struct Consumed;
class EvaluationOrder;

// The null checks of a function, and whether they can be written as a `!` where the value is read.
class NullChecks {
public:
	NullChecks(const FunctionInstructions& code, const EvaluationOrder& order);

	bool IsChecked(SsaValue* value) const { return checksOf.contains(value); }
	bool IsCheckedWhereRead(SsaValue* value) const;
	bool HasOneCheckBeforeAllReads(SsaValue* value) const;
	bool IsPartOfCheck(uint64_t addr) const { return checkAddrs.contains(addr); }

	void Consume(SsaValue* value, Consumed& consumed) const;
	bool ConsumeCheckOfResult(SsaValue* result, uint64_t statementAddr, Consumed& consumed);
	void Remove(SsaValue* value) { checksOf.erase(value); }

private:
	const FunctionInstructions& code;
	const EvaluationOrder& order;
	std::map<SsaValue*, std::vector<NullCheck>> checksOf;
	std::set<uint64_t> checkAddrs;

	std::vector<uint64_t> addrsWhereDartReads(const SsaValue* value) const;
	std::vector<uint64_t> addrsWhereDartReadsOutsideChecks(SsaValue* value) const;
	bool isReadOnlyAfterChecks(SsaValue* value) const;
	bool reachesAnyBeforeFieldChange(uint64_t from, const std::vector<uint64_t>& addrs) const;
};
