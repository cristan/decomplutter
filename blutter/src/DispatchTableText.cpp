#include "pch.h"
#include "DispatchTableText.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartLibrary.h"
#include <format>
#include <map>

std::string DispatchTableText(const DartApp& app, const std::set<int64_t>& offsets, const std::map<int64_t, SdkMember>& sdkMemberAtOffset, const std::set<uint64_t>& writtenAddrs, const std::vector<const DartClass*>& classesWithoutWrittenId) {
	std::string text = R"(What `x.method_34bb()`, or `GDT[cid_x0 + 0x34bb]` in assembly, runs is below at 0x34bb + the class id of x.
What `x.method_minus_ff2()` runs is at -0xff2 + the class id.
Assembly calls with a single name, such as "calls `toString`", can be missing.
The class id is that of the object's own class, which can be a subclass of the type that the code gives x.
It is in the comment above the class, or in the list at the end of this file.

A number after the colon is the address of a function in the Dart files, which have `bytes at` and that address above it.
A function that they leave out has its name here instead.
Methods with equal code share one function, so its name can be that of an unrelated method.
Classes that don't have the method have nothing here, or an unrelated function.
)";
	for (const auto& [offset, sdkMember] : sdkMemberAtOffset)
		if (offsets.contains(offset))
			text += std::format("What {} runs is at {:#x} + the class id.\n", sdkMember.qualifiedName, offset);
	text += "\n";
	std::map<int64_t, uint64_t> addrAtIndex;
	for (const auto offset : offsets)
		for (const auto& [classId, addr] : app.DispatchTable().CodeOfClassesAt(offset))
			addrAtIndex.emplace(offset + classId, addr);
	for (const auto& [index, addr] : addrAtIndex)
		text += std::format("{:#x}: {}\n", index, writtenAddrs.contains(addr) ? std::format("{:#x}", addr) : app.DispatchTable().NamesOfCodeAt(addr));
	text += "\nClass ids that the Dart files don't have, except those that no x can have, such as the id of an abstract class:\n";
	for (const auto* dartCls : classesWithoutWrittenId)
		text += std::format("{:#x}: {} of {}\n", dartCls->Id(), dartCls->Name(), dartCls->Library().url);
	return text;
}
