#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace dart {
class DispatchTable;
}

class DartApp;
class DartClass;
class DartFnBase;
class DartFunction;

struct DispatchedMember {
	std::string name;
	bool isGetterOrTearOff = false;

	auto operator<=>(const DispatchedMember&) const = default;
};

struct DispatchTargets {
	std::map<DispatchedMember, std::vector<dart::FunctionPtr>> methods;
	// Whether an entry runs code of which the app kept no Function object.
	bool hasUnknownMethod = false;
};

class DartDispatchTable {
public:
	DartDispatchTable(const DartApp& app, const std::vector<DartClass*>& classes) : app(app), classes(classes) {}

	void RegisterMethod(const dart::Function& method);
	void Load(const dart::DispatchTable& table);

	// Returns the offset that a dispatch table call through the method's selector adds to the class id,
	// like the 0x5cd3 of LocalSend's `GDT[cid_x0 + 0x5cd3]()` for toString, when the dispatch table shows exactly one.
	std::optional<int64_t> SelectorOffset(const DartFunction& dartFn) const;
	// Returns the methods at the offset of the dispatch table:
	// for each concrete class, the method that its entry runs when the class inherits it and the method's selector fits the offset.
	const DispatchTargets& DispatchTargetsAt(int64_t offset) const;
	// Returns the code that concrete classes run at this dispatch table offset, null for unknown code.
	// Entries that only throw a null error are skipped.
	std::set<DartFnBase*> DispatchEntriesAt(int64_t offset) const;
	static bool UnrelatedMethodsOftenShare(int64_t dispatchOffset);
	// Returns the methods at the offset by name,
	// or none when a call with the offset likely reaches one that lost its name.
	const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& DispatchedMembersAt(int64_t offset) const;

private:
	bool selectorFitsOffset(const dart::Function& method, int64_t offset) const;
	std::vector<int64_t> offsetsThatFit(const dart::Function& method) const;
	bool isLikeliestOffset(const DispatchedMember& member, dart::FunctionPtr method, int64_t offset) const;
	std::optional<uint64_t> dispatchEntryAddress(int64_t offset, int64_t cid) const;
	bool isDispatchTableNullError(uint64_t addr) const;

	const DartApp& app;
	const std::vector<DartClass*>& classes;
	std::unordered_map<const DartFunction*, int64_t> selectorOffsets;
	std::unordered_map<uint64_t, std::vector<dart::FunctionPtr>> methodsOfCode;
	std::map<DispatchedMember, std::vector<dart::FunctionPtr>> methodsOfMember;
	std::span<const uintptr_t> dispatchEntries;
	std::unordered_map<uint64_t, std::vector<int64_t>> dispatchIndexesOfCode;
	std::unordered_map<uint32_t, std::vector<uint32_t>> directSubclassIds;
	struct FittingOffsets {
		std::unordered_map<const dart::UntaggedFunction*, std::vector<int64_t>> offsetsOfMethod;
		std::map<int64_t, size_t> methodCountAtOffset;
	};
	mutable std::map<DispatchedMember, FittingOffsets> fittingOffsetsOfMember;
	mutable std::unordered_map<int64_t, DispatchTargets> dispatchTargetsAtOffset;
	mutable std::unordered_map<int64_t, std::map<DispatchedMember, std::vector<dart::FunctionPtr>>> dispatchedMembersAtOffset;
};
