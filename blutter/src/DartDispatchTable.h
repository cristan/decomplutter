#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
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

// A member of a class that the app only has the code of, because the compiler merged that with equal code of another function.
struct MergedMember {
	const DartClass* cls;
	// A method with the same selector, so with the same name.
	dart::FunctionPtr namesake;
	uint64_t addr;
	int64_t offset;
	// Whether a function that the app still knows has both the code and the name.
	bool isNameCertain = false;
	// Whether the class inherits a known method with the name and offset, so the table has an entry for it.
	bool hasOwnEntry = false;
};

// A method that the app still has a tear-off or a dynamic invocation forwarder of, but no Function object.
struct LostMethodOfClass {
	const DartClass* cls;
	dart::StringPtr name;
	uint64_t addr;
	// The tear-off or forwarder.
	dart::FunctionPtr wrapper;
	// Whether addr may be a function that the method calls, because the compiler inlined the method into its wrapper.
	bool mayBeInlined;
	int64_t offset = 0;
};

class DartDispatchTable {
public:
	DartDispatchTable(const DartApp& app, const std::vector<DartClass*>& classes) : app(app), classes(classes) {}

	void RegisterMethod(const dart::Function& method);
	void Load(const dart::DispatchTable& table);
	// Has to come after Load and after finding all functions.
	void FindSelectorOffsets();
	// Returns the methods with an offset that fits at least three different implementations with the same name.
	std::vector<LostMethodOfClass> LostMethodsWithOffset(const std::vector<LostMethodOfClass>& methods) const;
	void RegisterRestoredMethod(const dart::Function& method, int64_t offset) { offsetOfRestoredMethod.emplace(method.ptr().untag(), offset); }
	void AddSelectorOffset(const DartFunction& dartFn, int64_t offset) { selectorOffsets.emplace(&dartFn, offset); }

	// Returns the offset that a dispatch table call through the method's selector adds to the class id,
	// like the 0x5cd3 of LocalSend's `GDT[cid_x0 + 0x5cd3]()` for toString, when the dispatch table shows exactly one.
	std::optional<int64_t> SelectorOffset(const DartFunction& dartFn) const;
	bool Contains(const DartFunction& dartFn) const;
	// Returns the methods at the offset of the dispatch table:
	// for each concrete class, the method that its entry runs when the class inherits it and the method's selector fits the offset.
	const DispatchTargets& TargetsAt(int64_t offset) const;
	// Returns the class ids of the receivers that a call with the offset can have, each with the address of the code that it runs.
	// Abstract classes and entries that only throw a null error are skipped.
	std::vector<std::pair<uint32_t, uint64_t>> CodeOfClassesAt(int64_t offset) const;
	// Such as `get PointerEvent.timeStamp of package:flutter/src/gestures/events.dart`, with ` or ` between methods that share the code.
	std::string NamesOfCodeAt(uint64_t addr) const;
	// Returns the code that concrete classes run at this dispatch table offset, null for unknown code.
	// Entries that only throw a null error are skipped.
	std::set<DartFnBase*> EntriesAt(int64_t offset) const;
	bool UnrelatedMethodsOftenShare(int64_t offset) const;
	bool MayRunUnrelatedMethodsAt(int64_t offset) const { return UnrelatedMethodsOftenShare(offset) && MembersAt(offset).size() != 1; }
	// Returns the methods at the offset by name,
	// or none when a call with the offset likely reaches one that lost its name.
	const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& MembersAt(int64_t offset) const;
	// Returns the methods with this name that a call with the offset can run on a value of the type,
	// or none when an object of the type may have another member there.
	std::vector<dart::FunctionPtr> MethodsOnType(const DispatchedMember& member, const DartClass& type, int64_t offset) const;
	// Like MethodsOnType, for every type that may declare the member.
	std::vector<dart::FunctionPtr> MethodsOnUnknownType(const DispatchedMember& member, int64_t offset) const;
	// Returns whether a call with the offset may run the member on a value of the type, even when the method it runs lost its name.
	bool ObjectsOfTypeMayHave(const DispatchedMember& member, const DartClass& type, int64_t offset) const;
	bool ObjectsOfTypeMayReceiveCallAt(int64_t offset, const DartClass& type) const;
	// Leaves out members that a class inherits.
	std::vector<MergedMember> MergedMembers() const;

private:
	const DispatchedMember& memberOf(dart::FunctionPtr method) const;
	const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& membersOnType(const DartClass& type, int64_t offset) const;
	bool mayDeclare(const DartClass& type, const std::string& memberName) const;
	bool hasSourceNames(const DartClass& type) const;
	bool hasMemberInSource(const DartClass& type, const std::string& memberName) const;
	// Returns the concrete classes that most likely have or inherit a member with the selector of these methods, which all have the same one.
	std::set<const DartClass*> classesWithMember(const std::string& memberName, const std::vector<dart::FunctionPtr>& methods) const;
	std::map<const DartClass*, int64_t> likeliestOffsetOfClasses(const std::string& memberName, const std::map<int64_t, std::vector<dart::FunctionPtr>>& methodsAtOffset) const;
	std::optional<MergedMember> mergedMember(const DartClass& cls, const DispatchedMember& member, dart::FunctionPtr namesake, int64_t offset) const;
	uint64_t mostCommonCode(const DartClass& cls, int64_t offset) const;
	bool isInherited(const MergedMember& merged, const std::string& memberName) const;
	const DartClass& highestClassWith(const DartClass& cls, int64_t offset, const std::string& memberName, const std::set<const DartClass*>& classesWithIt) const;
	std::set<const DartClass*> typesThatMayDeclare(const std::string& memberName, const std::vector<dart::FunctionPtr>& methods) const;
	bool entryBelongsToOtherClass(int64_t offset, const DartClass& cls, const std::function<bool(const dart::Function& method, const DartClass& other, int64_t ownOffset)>& mayRun) const;
	bool isSubtypeOfOwner(const DartClass& cls, dart::FunctionPtr method) const;
	std::optional<int64_t> likeliestOffset(const dart::Function& method) const;
	struct FittingOffsets {
		std::unordered_map<const dart::UntaggedFunction*, std::vector<int64_t>> offsetsOfMethod;
		std::map<int64_t, size_t> methodCountAtOffset;
	};
	const FittingOffsets& fittingOffsetsOf(const DispatchedMember& member) const;
	std::set<int64_t> offsetsWithEntriesFor(const LostMethodOfClass& method) const;
	std::vector<int64_t> offsetsThatFit(const dart::Function& method) const;
	enum class Overrides { HaveItsName, MayHaveLostItsName, AreOtherMembers };
	Overrides overridesAt(const dart::Function& method, int64_t offset) const;
	std::optional<uint64_t> dispatchEntryAddress(int64_t offset, int64_t cid) const;
	bool isDispatchTableNullError(uint64_t addr) const;

	const DartApp& app;
	const std::vector<DartClass*>& classes;
	std::unordered_map<const DartFunction*, int64_t> selectorOffsets;
	std::unordered_map<const dart::UntaggedFunction*, int64_t> offsetOfRestoredMethod;
	std::unordered_map<uint64_t, std::vector<dart::FunctionPtr>> methodsOfCode;
	std::map<DispatchedMember, std::vector<dart::FunctionPtr>> methodsOfMember;
	std::unordered_map<const dart::UntaggedFunction*, DispatchedMember> memberOfMethod;
	bool isObfuscated = false;
	std::span<const uintptr_t> dispatchEntries;
	std::unordered_map<uint64_t, std::vector<int64_t>> dispatchIndexesOfCode;
	std::unordered_map<uint32_t, std::set<int64_t>> classAndSubclassIds;
	mutable std::map<DispatchedMember, FittingOffsets> fittingOffsetsOfMember;
	mutable std::unordered_map<int64_t, DispatchTargets> dispatchTargetsAtOffset;
	mutable std::map<std::pair<const DartClass*, int64_t>, std::map<DispatchedMember, std::vector<dart::FunctionPtr>>> membersOnTypeAtOffset;
	mutable std::map<std::tuple<DispatchedMember, const DartClass*, int64_t>, bool> typeMayHaveMemberAtOffset;
	mutable std::unordered_map<int64_t, std::map<DispatchedMember, std::vector<dart::FunctionPtr>>> dispatchedMembersAtOffset;
};
