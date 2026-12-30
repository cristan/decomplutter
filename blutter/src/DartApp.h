#pragma once
#include "DartLibrary.h"
#include "DartClass.h"
#include "DartDispatchTable.h"
#include "DartFunction.h"
#include "DartStub.h"
#include "InlinedMembers.h"
#include <filesystem>
#include <map>
#include <optional>
#include <unordered_map>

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
	std::string ObfuscatedName(const std::string& restoredName) const;
	void LoadInfo();
	// Links the classes of Flutter and the Dart SDK to their declarations in the source, from the file that source_classes.py writes.
	void LoadSourceClasses(const std::filesystem::path& path);
	// Has to come after LoadSourceClasses, because a class that isn't in the source counts as the app's.
	void LoadInlinedMembers(const std::filesystem::path& path);
	// Has to come after those above, which find classes by their name in the source.
	void PickClassNames();
	// Call it after AddMergedMembers, as the members added there need a name too.
	void PickPublicNamesOfFunctions();
	// Has to come after LoadSourceClasses, because the source shows which classes have a member.
	void AddMergedMembers();
	// Has to come after AddMergedMembers, because those can override members too.
	void FindOverridingClasses();
	// Returns null unless exactly one class of the library has the name.
	const DartClass* FindClass(const std::string& libraryUrl, const std::string& name) const;
	const std::vector<InlinedMember>& InlinedMembersCreating(const DartClass& cls) const;
	// Returns those that end in a call of a private function with the name.
	const std::vector<InlinedMember>& InlinedMembersCalling(const std::string& functionName) const;

	intptr_t base() const { return (intptr_t)lib_base; }
	uintptr_t heap_base() const { return heap_base_; }

	bool IsObfuscated() const;
	DartClass* GetClass(intptr_t cid) const;
	const DartLibrary& LibraryOf(dart::LibraryPtr library) const { return **std::ranges::find(libs, library, &DartLibrary::ptr); }
	DartFnBase* GetFunction(uint64_t addr);
	DartFnBase* FunctionStartingAt(uint64_t addr) const;
	DartFnBase* FunctionOf(const dart::Function& func) const;
	std::vector<DartFunction*> AllFunctions() const;
	const DartClass* ClassOfReturnType(const dart::Function& method) const;
	bool IsAtTakenAddress(const DartFunction& dartFn) const { return FunctionStartingAt(dartFn.Address()) != &dartFn; }
	ClassesInIdRanges ClassesWithIds(const std::vector<ClassIdRange>& ranges) const;
	// Returns the static field at the offset in the static field table.
	// One that the app kept no Field object of is a top-level variable of the recovered library, named after its offset.
	// Returns null when such a field starts out unset, as one whose initializer isn't a constant does, or with a value that DartLiteral can't write.
	DartField* StaticFieldAt(uint32_t offset) const;
	// Adds a function named after its address to the recovered library, even when the app knows others with the same code.
	DartFunction& AddFunctionAt(uint64_t addr);

	dart::ObjectPool& GetObjectPool() const { return *ppool; }
	DartTypeDb* TypeDb() const { return typeDb.get(); }
	const DartDispatchTable& DispatchTable() const { return dispatchTable; }

	intptr_t DartIntCid() const { return dartIntCid; }
	// Takes a stub that async functions or generators call at their start. Returns Future, Stream or Iterable.
	const DartClass& ClassReturnedByCallersOf(const DartStub& stub) const;

private:
	void addFunctionsOf(const DartClass& dartCls);
	DartLibrary* addLibraryClass(const dart::Library& library, const dart::Class& cls);
	DartLibrary* addLibrary(const dart::Library& library);
	void loadFromClassTable(dart::IsolateGroup* ig);
	void moveClassesMadeForMixins();
	void findConcreteSubtypes();
	DartField* addField(const dart::Field& field);
	void loadStubs(dart::ObjectStore* store);
	DartClass& findOrAddClassOf(const dart::Function& func);
	void addFunction(uintptr_t ep_addr, const dart::Function& func);
	const DartStub* stubMostLike(const dart::Code& code) const;
	void findFunctionInHeap();
	// Returns new Function objects for methods that the app only has tear-offs or dynamic invocation forwarders of.
	std::vector<dart::FunctionPtr> restoreLostMethods(const std::vector<dart::FunctionPtr>& funcPtrs);
	void loadFieldsFromHeap();
	void addStaticFieldsWithoutFieldObject();
	void linkParentFunctions();
	void linkFunctionsThatShareCode();
	std::vector<uint64_t> directlyCalledAddrs(uint64_t callerAddr, int64_t callerSize) const;
	void findDirectCalls();
	static void loadParameters(const std::vector<DartFunction*>& dartFunctions);
	struct InstructionsTableEntries {
		std::unordered_map<uint64_t, int64_t> sizeByEntryPoint;
		std::vector<std::pair<uint64_t, int64_t>> discardedEntries;
	};
	InstructionsTableEntries instructionsTableEntries() const;
	void loadCodeSizesFromInstructionsTable();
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
	std::unordered_map<uint64_t, DartFunction*> functions;
	// Functions of libraries that dart/ writes, by their Function object, that `functions` lacks because another function has their address.
	std::map<intptr_t, DartFunction*> functionsAtTakenAddresses;
	std::vector<DartFunction*> mergedMembers;
	std::unordered_map<uint64_t, DartStub*> stubs;
	std::unordered_map<uint64_t, DartField*> staticFields;
	std::unordered_map<uint64_t, std::vector<dart::FunctionPtr>> callableFunctionsOfCode;
	DartDispatchTable dispatchTable{ *this, classes };
	std::unique_ptr<DartTypeDb> typeDb;
	std::map<std::pair<std::string, std::string>, SourceClass> sourceClasses;
	// By the class of the object that they create.
	std::unordered_map<const DartClass*, std::vector<InlinedMember>> inlinedMembersOfClass;
	std::unordered_map<std::string, std::vector<InlinedMember>> inlinedMembersOfPrivateFunction;
	std::unordered_map<std::string, std::vector<const DartClass*>> classesWithName;
	std::vector<const DartClass*> classesNamed(const std::string& libraryUrl, const std::string& name) const;
	std::unordered_map<std::string, std::string> restoredNames;

	// the dart Bulit-in type class id
	intptr_t dartIntCid;

	friend class CodeAnalyzer;
	friend class DartDumper;
	friend class FridaWriter;
};

