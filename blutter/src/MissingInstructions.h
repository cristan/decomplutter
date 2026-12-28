#pragma once
#include "AsmWriter.h"
#include "Disassembler.h"
#include "Ssa.h"
#include <bitset>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

class FunctionInstructions;
class FunctionStatements;
class ILInstr;
class Operations;

class MissingInstructions {
public:
	MissingInstructions(const FunctionInstructions& code, const Operations& operations, const ShownAssembly& shown, FunctionStatements& statements, std::set<uint64_t> written);

	bool IsEmpty() const { return missing.empty(); }
	std::set<uint64_t> NextDefinitionsOf(const std::set<SsaValue*>& values);
	// Showing an instruction names its result, which can make the instructions that read it writable as Dart.
	// While one call in a `try` can't be written, the whole `try` is missing, including code that has Dart.
	std::set<uint64_t> NextToShow();

private:
	using Registers = std::bitset<A64::Register::kNumberOfRegisters>;

	// The registers that are read before they are written.
	struct RegisterReads {
		Registers any;
		Registers byMissing;

		bool operator==(const RegisterReads&) const = default;
	};

	struct Readers {
		bool any;
		bool allShown;
	};

	const FunctionInstructions& code;
	const SsaReachingDefs& reaching;
	const Operations& operations;
	const ShownAssembly& shown;
	FunctionStatements& statements;
	const std::set<uint64_t> written;
	std::unordered_map<const SsaValue*, std::vector<uint64_t>> addrsReading;
	std::set<std::pair<uint64_t, ILInstr*>> missing;
	std::unordered_map<const SsaValue*, bool> knownIsWritable;
	std::map<std::pair<ILInstr*, bool>, std::vector<SsaValue*>> knownUnwritableValuesReadBy;
	bool splitsOperations = false;
	bool showsAllConversions = false;

	// While part of an operation can't be written, its other instructions wait for that part, unless that would be forever.
	std::set<uint64_t> withMoreAssemblyIfNeeded(const std::function<std::set<uint64_t>()>& find);
	std::set<uint64_t> notShownAmong(std::set<uint64_t> addrs) const;
	bool hasDart(const ILInstr* il) const;
	std::set<uint64_t> nextToShowAmong(const std::function<bool(const ILInstr*)>& predicate);
	void eraseShownByReaders();
	std::vector<RegisterReads> registerReadsFromBlocks() const;
	RegisterReads readsAfter(int block, const std::vector<RegisterReads>& readsFromBlock) const;
	bool isUnreadConstant(ILInstr* load, const RegisterReads& laterReads) const;
	bool isShown(ILInstr* il, const RegisterReads& laterReads) const;
	static bool onlySetsStackPointer(const MachineInstr& instr);
	bool isHarmless(ILInstr* il) const;
	bool isShownByReaders(ILInstr* il, const RegisterReads& laterReads) const;
	RegisterReads readsFrom(ILInstr* il, const RegisterReads& laterReads) const;
	Readers readersOf(const SsaValue* value) const;
	bool isResultOfUnwrittenCall(const SsaValue* value) const;
	bool isWritable(SsaValue* value);
	const std::vector<SsaValue*>& unwritableValuesReadBy(ILInstr* il);
	std::vector<SsaValue*> findUnwritableValuesReadBy(ILInstr* il);
	static bool isLoadOrConversion(ILInstr* il);
	bool hasWritableResult(ILInstr* il);
	bool isPartOfOtherStatement(ILInstr* il);
	static bool isAllocation(ILInstr* il);
	void addDefinitions(SsaValue* value, std::set<uint64_t>& addrs, std::set<const SsaValue*>& visited);
};
