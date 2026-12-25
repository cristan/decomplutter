#pragma once
#include "DartLibrary.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "DartStub.h"
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>

namespace dart {
class DispatchTable;
}

class DartApp
{
public:
	explicit DartApp(const char* path);
	DartApp() = delete;
	~DartApp();

	void EnterScope();
	void ExitScope();

	// Has to come before LoadInfo, which reads the names.
	void RestoreNames(const std::filesystem::path& sourceClasses);
	// Returns the name in the Dart SDK for an obfuscated name that RestoreNames restored, and other names unchanged.
	std::string RestoredName(const std::string& name) const;
	void LoadInfo();
	// Links the private constructors of the SDK to the public factories that are the same as them, from the list of sdk_factories.py that blutter.py writes.
	void LoadSdkFactories(const std::filesystem::path& path);
	// Links the classes of Flutter and the Dart SDK to their declarations in the source, from the file that source_classes.py writes.
	void LoadSourceClasses(const std::filesystem::path& path);
	// Has to come after the two above, which find classes by their name in the source.
	void PickClassNames();
	// Returns null unless exactly one class has the name.
	const DartClass* FindClass(const std::string& libraryUrl, const std::string& name) const;

	intptr_t base() const { return (intptr_t)lib_base; }
	uintptr_t heap_base() const { return heap_base_; }

	bool IsObfuscated() const;
	DartClass* GetClass(intptr_t cid) const;
	DartFnBase* GetFunction(uint64_t addr);
	DartFnBase* FunctionStartingAt(uint64_t addr) const;
	DartFnBase* FunctionOf(const dart::Function& func) const;
	std::vector<DartFunction*> AllFunctions() const;
	bool IsAtTakenAddress(const DartFunction& dartFn) const { return functionsAtTakenAddresses.contains((intptr_t)dartFn.Ptr()); }
	// Returns the offset that a dispatch table call through the method's selector adds to the class id,
	// like the 0x5cd3 of LocalSend's `GDT[cid_x0 + 0x5cd3]()` for toString, when the dispatch table shows exactly one.
	std::optional<int64_t> SelectorOffset(const DartFunction& dartFn) const;
	// Returns the methods at the offset of the dispatch table:
	// for each concrete class, the method that its entry runs when the class inherits it and the method's selector fits the offset.
	const DispatchTargets& DispatchTargetsAt(int64_t offset) const;
	// Returns the code that concrete classes run at this dispatch table offset, null for unknown code.
	// Entries that only throw a null error are skipped.
	std::set<DartFnBase*> DispatchEntriesAt(int64_t offset) const;
	ClassesInIdRanges ClassesWithIds(const std::vector<ClassIdRange>& ranges) const;
	static bool UnrelatedMethodsOftenShare(int64_t dispatchOffset);
	// Returns the methods at the offset by name,
	// or none when a call with the offset likely reaches one that lost its name.
	const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& DispatchedMembersAt(int64_t offset) const;
	// Returns the static field at the offset in the static field table.
	// One that the app kept no Field object of is a top-level variable of the recovered library, named after its offset.
	// Returns null when such a field starts out unset, as one whose initializer isn't a constant does, or with a value that DartLiteral can't write.
	DartField* StaticFieldAt(uint32_t offset) const;
	// Adds a function without a name to the recovered library, even when the app knows others with the same code.
	DartFunction& AddFunctionWithoutName(uint64_t addr);

	dart::ObjectPool& GetObjectPool() const { return *ppool; }
	DartTypeDb* TypeDb() const { return typeDb.get(); }

	intptr_t DartIntCid() const { return dartIntCid; }
	intptr_t DartFutureCid() const { return dartFutureCid; }

private:
	void addFunctionsOf(const DartClass& dartCls);
	DartLibrary* addLibraryClass(const dart::Library& library, const dart::Class& cls);
	DartLibrary* addLibrary(const dart::Library& library);
	void loadFromClassTable(dart::IsolateGroup* ig);
	void countClassesOfTypes();
	DartField* addField(const dart::Field& field);
	void loadStubs(dart::ObjectStore* store);
	DartClass& findOrAddClassOf(const dart::Function& func);
	DartFunction* addFunctionNoCheck(const dart::Function& func);
	void addFunction(uintptr_t ep_addr, const dart::Function& func);
	void findFunctionInHeap();
	void loadFieldsFromHeap();
	void addStaticFieldsWithoutFieldObject();
	void finalizeFunctionsInfo();
	void loadCodeSizesFromInstructionsTable();
	void renameClassesWithUnusableNames();
	void pickTypeAliasNames();
	void loadSelectorOffsets(const dart::DispatchTable& table);
	bool selectorFitsOffset(const dart::Function& method, int64_t offset) const;
	std::vector<int64_t> offsetsThatFit(const dart::Function& method) const;
	bool isLikeliestOffset(const DispatchedMember& member, dart::FunctionPtr method, int64_t offset) const;
	std::optional<uint64_t> dispatchEntryAddress(int64_t offset, int64_t cid) const;
	bool isDispatchTableNullError(uint64_t addr) const;
	// Returns the library for code that no Function object owns and static fields without a Field object, creating it on first use.
	DartLibrary& recoveredLibrary();
	void loadFromObjectPool();
	void walkObject(dart::Object& obj); // to check field types from existed object

	const void* lib_base;

	dart::Isolate* isolate;
	uintptr_t heap_base_;
	dart::ObjectPool* ppool;
	bool inScope;

	// nativeLib contains all classes that has no library
	DartLibrary nativeLib;
	DartLibrary* recoveredLib = nullptr;
	std::vector<DartLibrary*> libs;
	// some class might be null
	std::vector<DartClass*> classes;
	std::vector<DartClass*> topClasses;
	std::unordered_map<const DartClass*, size_t> concreteClassCountOfType;
	std::unordered_map<uint64_t, DartFunction*> functions;
	// Functions of libraries that dart/ writes, by their Function object, that `functions` lacks because another function has their address.
	std::map<intptr_t, DartFunction*> functionsAtTakenAddresses;
	std::unordered_map<uint64_t, DartStub*> stubs;
	std::unordered_map<uint64_t, DartField*> staticFields;
	std::unordered_map<const DartFunction*, int64_t> selectorOffsets;
	std::unordered_map<uint64_t, std::vector<dart::FunctionPtr>> methodsOfCode;
	std::map<DispatchedMember, std::vector<dart::FunctionPtr>> methodsOfMember;
	std::unordered_map<uint64_t, std::vector<dart::FunctionPtr>> callableFunctionsOfCode;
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
	std::unique_ptr<DartTypeDb> typeDb;
	std::map<std::pair<std::string, std::string>, SourceClass> sourceClasses;
	std::unordered_map<std::string, std::vector<const DartClass*>> classesWithName;
	std::unordered_map<std::string, std::string> restoredNames;

	// the dart Bulit-in type class id
	intptr_t dartIntCid;
	intptr_t dartFutureCid;

	friend class CodeAnalyzer;
	friend class DartDumper;
	friend class FridaWriter;
};

