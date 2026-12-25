#include "pch.h"
#include "DartClassNames.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "Util.h"
#include <algorithm>
#include <unordered_set>

// Obfuscated classes can share a name or be called `is`.
// In other apps, classes made for a `with` have a `&` in their name.
static void renameClassesWithUnusableNames(const std::vector<DartClass*>& classes, const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	for (auto* dartCls : classes)
		if (dartCls != nullptr && !dartCls->IsInternal() && dartCls->Name().find('&') != std::string::npos) {
			auto newName = dartCls->Name();
			std::ranges::replace(newName, '&', '_');
			dartCls->Rename(newName);
		}
	if (!isObfuscated)
		return;
	std::vector<DartClass*> publicClasses;
	std::unordered_set<std::string> takenNames;
	for (const auto* dartLib : libs)
		for (auto* dartCls : dartLib->classes) {
			takenNames.insert(dartCls->Name());
			if (!dartCls->Name().starts_with('_') && !dartCls->IsTopClass())
				publicClasses.push_back(dartCls);
		}
	std::ranges::stable_sort(publicClasses, {}, [](const DartClass* dartCls) {
		return !dartCls->IsInternal() ? 1 : hasSourceName(*dartCls, true) ? 0 : 2;
	});
	std::unordered_set<std::string> namesOfEarlierClasses;
	for (auto* dartCls : publicClasses) {
		if ((namesOfEarlierClasses.insert(dartCls->Name()).second && !Util::IsKeyword(dartCls->Name())) || (dartCls->IsInternal() && hasSourceName(*dartCls, true)))
			continue;
		const auto newName = Util::FreePublicName(dartCls->Name(), [&](const std::string& name) { return takenNames.contains(name); });
		dartCls->Rename(newName);
		takenNames.insert(newName);
	}
}

// Picks the typedef name of each private class dart/ declares, unique among all classes, top-level members and typedefs.
static void pickTypeAliasNames(const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	std::unordered_set<std::string> takenNames;
	for (const auto* dartLib : libs) {
		for (const auto* dartCls : dartLib->classes)
			takenNames.insert(dartCls->Name());
		for (const auto* field : dartLib->topClass->Fields())
			takenNames.insert(field->Name());
		for (const auto* fn : dartLib->topClass->Functions())
			if (fn->Size() > 0)
				takenNames.insert(fn->Name());
	}
	for (const auto* dartLib : libs) {
		for (auto* dartCls : dartLib->classes) {
			if (!dartCls->Name().starts_with('_') || !isDeclaredInDartFolder(*dartCls, isObfuscated))
				continue;
			dartCls->SetNameInOtherLibraries(Util::FreePublicName(dartCls->Name(), [&](const std::string& name) { return takenNames.contains(name); }));
			takenNames.insert(dartCls->NameInOtherLibraries());
		}
	}
}

void pickClassNames(const std::vector<DartClass*>& classes, const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	renameClassesWithUnusableNames(classes, libs, isObfuscated);
	pickTypeAliasNames(libs, isObfuscated);
}
