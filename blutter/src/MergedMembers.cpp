#include "pch.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartDispatchTable.h"
#include "DartField.h"
#include "DartFunction.h"
#include <algorithm>
#include <functional>
#include <ranges>

namespace {

// Prefers a declared method over a field's implicit getter or setter. Returns null when there are only others, such as tear-offs.
dart::FunctionPtr mostExplicitOf(const std::vector<dart::FunctionPtr>& methods)
{
	auto implicit = dart::Function::null();
	for (const auto method : methods) {
		const auto& func = dart::Function::Handle(method);
		if (func.IsRegularFunction() || func.IsGetterFunction() || func.IsSetterFunction())
			return method;
		if (func.IsImplicitGetterOrSetter())
			implicit = method;
	}
	return implicit;
}

bool hasNamedField(const DartClass& cls, const std::string& memberName)
{
	const auto fieldName = memberName.ends_with('=') ? memberName.substr(0, memberName.size() - 1) : memberName;
	for (const auto* declaring = &cls; declaring != nullptr; declaring = declaring->Parent())
		if (std::ranges::any_of(declaring->Fields(), [&](const DartField* field) { return !field->IsStatic() && field->Name() == fieldName; }))
			return true;
	return false;
}

// Returns the closest of a class and its superclasses that is the mixin or has it, or null when there is none.
const DartClass* closestClassWithMixin(const DartClass& cls, const DartClass& mixin)
{
	const auto* closest = &cls;
	while (closest != nullptr && closest != &mixin && closest->Mixin() != &mixin)
		closest = closest->Parent();
	return closest;
}

}  // namespace

std::set<const DartClass*> DartDispatchTable::classesWithMember(const std::string& memberName, const std::vector<dart::FunctionPtr>& methods) const
{
	std::set<const DartClass*> found;
	std::map<const DartClass*, size_t> methodCountOfType;
	for (const auto method : methods)
		for (const auto* type : classes[dart::Function::Handle(method).Owner().untag()->id()]->TypesOfObjects()) {
			if (!mayDeclare(*type, memberName))
				continue;
			++methodCountOfType[type];
			if (hasMemberInSource(*type, memberName))
				found.insert(type->ConcreteSubtypes().begin(), type->ConcreteSubtypes().end());
		}
	// Usually, a type that the classes of all these methods share declares the member.
	std::erase_if(methodCountOfType, [&](const auto& typeAndCount) { return typeAndCount.second != methods.size(); });
	std::map<const DartClass*, size_t> typeCountOfClass;
	for (const auto* type : methodCountOfType | std::views::keys)
		for (const auto* cls : type->ConcreteSubtypes())
			if (++typeCountOfClass[cls] == methodCountOfType.size())
				found.insert(cls);
	return found;
}

// Returns the code that more concrete subclasses of a class run at an offset than any other: its own, when they seldom override it.
uint64_t DartDispatchTable::mostCommonCode(const DartClass& cls, int64_t offset) const
{
	std::map<uint64_t, size_t> classCountOfCode;
	for (const auto* subclass : cls.ConcreteSubtypes())
		if (const auto addr = dispatchEntryAddress(offset, subclass->Id()))
			++classCountOfCode[*addr];
	return std::ranges::max_element(classCountOfCode, {}, &std::pair<const uint64_t, size_t>::second)->first;
}

bool DartDispatchTable::isInherited(const MergedMember& merged, const std::string& memberName) const
{
	for (const auto* superclass = merged.cls->Parent(); superclass != nullptr; superclass = superclass->Parent()) {
		if (!superclass->IsAbstract())
			return dispatchEntryAddress(merged.offset, superclass->Id()) == merged.addr;
		if (hasMemberInSource(*superclass, memberName)) {
			const auto* method = superclass->SourceMethod(memberName);
			return (method == nullptr || !method->isAbstract) && (!merged.isNameCertain || mostCommonCode(*superclass, merged.offset) == merged.addr);
		}
		if (std::ranges::find(superclass->Functions(), memberName, &DartFunction::Name) != superclass->Functions().end())
			return false;
	}
	return false;
}

const DartClass& DartDispatchTable::highestClassWith(const DartClass& cls, int64_t offset, const std::string& memberName, const std::set<const DartClass*>& classesWithIt) const
{
	// Classes seldom write the same `toString`, `==` or `hashCode` twice, so when most subclasses have it, they inherit it.
	const bool isInheritedWhenMostHaveIt = isObfuscated && hasMemberInSource(*classes[dart::kInstanceCid], memberName);
	const auto codeOfObject = dispatchEntryAddress(offset, dart::kInstanceCid);
	const auto inheritsFromObject = [&](const DartClass* subclass) { return dispatchEntryAddress(offset, subclass->Id()) == codeOfObject; };
	const auto* highest = &cls;
	for (const auto* superclass = cls.Parent(); superclass != nullptr && superclass->IsAbstract(); superclass = superclass->Parent()) {
		const auto* declaring = isInheritedWhenMostHaveIt && superclass->IsMadeForMixin() ? superclass->Mixin() : superclass;
		if (std::ranges::find(declaring->Functions(), memberName, &DartFunction::Name) != declaring->Functions().end())
			break;
		const auto& subclasses = declaring->ConcreteSubtypes();
		const size_t countWithIt = std::ranges::count_if(subclasses, [&](const DartClass* subclass) { return classesWithIt.contains(subclass); });
		if (countWithIt > 1 && (isInheritedWhenMostHaveIt ? countWithIt * 2 > subclasses.size() && std::ranges::none_of(subclasses, inheritsFromObject) : countWithIt == subclasses.size() && !declaring->CombinesClasses() && !declaring->IsInternal()))
			highest = declaring;
	}
	return *highest;
}

std::optional<MergedMember> DartDispatchTable::mergedMember(const DartClass& cls, const DispatchedMember& member, dart::FunctionPtr namesake, int64_t offset) const
{
	const auto addr = dispatchEntryAddress(offset, cls.Id());
	const auto* code = addr ? app.FunctionStartingAt(*addr) : nullptr;
	if (code == nullptr || code->IsStub() || hasNamedField(cls, member.name)
		|| entryBelongsToOtherClass(offset, cls, [&](const auto& method, const auto& other, int64_t) { return isSubtypeOfOwner(other, method.ptr()); }))
		return std::nullopt;
	MergedMember merged{ .cls = &cls, .namesake = namesake, .addr = *addr, .offset = offset };
	const auto methodsWithCode = methodsOfCode.find(*addr);
	if (methodsWithCode == methodsOfCode.end())
		return merged;
	for (const auto method : methodsWithCode->second) {
		if (memberOf(method) != member) {
			if (isSubtypeOfOwner(cls, method) && likeliestOffset(dart::Function::Handle(method)) == offset)
				return std::nullopt;
			continue;
		}
		if (isSubtypeOfOwner(cls, method))
			return std::nullopt;
		merged.isNameCertain = true;
		const auto* mixin = classes[dart::Function::Handle(method).Owner().untag()->id()]->Mixin();
		const auto* classWithMixin = mixin != nullptr ? closestClassWithMixin(cls, *mixin) : nullptr;
		if (classWithMixin == nullptr)
			continue;
		if (classWithMixin != mixin)
			return std::nullopt;
		merged.cls = mixin;
	}
	return merged;
}

// A class runs a member at no more than one offset: most likely the one with the most methods.
std::map<const DartClass*, int64_t> DartDispatchTable::likeliestOffsetOfClasses(const std::string& memberName, const std::map<int64_t, std::vector<dart::FunctionPtr>>& methodsAtOffset) const
{
	std::map<const DartClass*, std::vector<int64_t>> offsetsOfClass;
	for (const auto& [offset, methods] : methodsAtOffset)
		for (const auto* cls : classesWithMember(memberName, methods))
			offsetsOfClass[cls].push_back(offset);
	const auto methodCount = [&](int64_t offset) { return methodsAtOffset.at(offset).size(); };
	std::map<const DartClass*, int64_t> likeliestOffsets;
	for (const auto& [cls, offsets] : offsetsOfClass) {
		const auto likeliest = std::ranges::max(offsets, {}, methodCount);
		if (std::ranges::count(offsets, methodCount(likeliest), methodCount) == 1)
			likeliestOffsets.emplace(cls, likeliest);
	}
	return likeliestOffsets;
}

std::vector<MergedMember> DartDispatchTable::MergedMembers() const
{
	std::map<int64_t, std::vector<std::pair<DispatchedMember, MergedMember>>> membersAtIndex;
	for (const auto& [member, methods] : methodsOfMember) {
		std::map<int64_t, std::vector<dart::FunctionPtr>> methodsAtOffset;
		for (const auto method : methods)
			if (const auto offset = likeliestOffset(dart::Function::Handle(method)); offset && !offsetOfRestoredMethod.contains(method.untag()))
				methodsAtOffset[*offset].push_back(method);
		for (const auto& [cls, offset] : likeliestOffsetOfClasses(member.name, methodsAtOffset))
			if (const auto namesake = mostExplicitOf(methodsAtOffset.at(offset)); namesake != dart::Function::null())
				if (auto merged = mergedMember(*cls, member, namesake, offset)) {
					merged->hasOwnEntry = std::ranges::any_of(methodsAtOffset.at(offset), [&](dart::FunctionPtr method) { return isSubtypeOfOwner(*cls, method); });
					membersAtIndex[offset + cls->Id()].push_back({ member, *merged });
				}
	}

	std::map<std::tuple<DispatchedMember, int64_t, uint64_t>, std::vector<MergedMember>> membersWithSameCode;
	for (auto& members : membersAtIndex | std::views::values) {
		for (const auto evidence : { &MergedMember::isNameCertain, &MergedMember::hasOwnEntry }) {
			const auto hasEvidence = [&](const auto& memberAndMerged) { return memberAndMerged.second.*evidence; };
			if (std::ranges::any_of(members, hasEvidence))
				std::erase_if(members, std::not_fn(hasEvidence));
		}
		const auto& [member, merged] = members.front();
		if (members.size() == 1 && !merged.cls->IsInternal() && !isInherited(merged, member.name))
			membersWithSameCode[{ member, merged.offset, merged.addr }].push_back(merged);
	}
	std::vector<MergedMember> mergedMembers;
	for (const auto& [memberAndCode, withSameCode] : membersWithSameCode) {
		const auto& memberName = std::get<DispatchedMember>(memberAndCode).name;
		std::set<const DartClass*> classesWithIt;
		for (const auto& merged : withSameCode)
			classesWithIt.insert(merged.cls);
		std::set<const DartClass*> added;
		for (auto merged : withSameCode) {
			merged.cls = &highestClassWith(*merged.cls, merged.offset, memberName, classesWithIt);
			if (!merged.cls->IsInternal() && added.insert(merged.cls).second)
				mergedMembers.push_back(merged);
		}
	}
	return mergedMembers;
}
