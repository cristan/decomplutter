#include "pch.h"
#include "DartApp.h"
#include "ElfHelper.h"
#include "DartLoader.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartLiterals.h"
#include "DartSignature.h"
PRAGMA_WARNING(push, 0)
#include <vm/field_table.h>
#include <vm/stub_code.h>
#include <vm/heap/safepoint.h>
#include <vm/dispatch_table.h>
PRAGMA_WARNING(pop)
#include "ObfuscatedNames.h"
#include "Util.h"
#include <format>
#include <fstream>
#include <map>
#include <ranges>
#include <unordered_set>
#include <iostream> // for debugging purpose

DartApp::DartApp(const char* path) : ppool(NULL), nativeLib(0xdeadead)
{
	auto libInfo = ElfHelper::MapLibAppSo(path);
	lib_base = libInfo.lib;

	isolate = reinterpret_cast<dart::Isolate*>(DartLoader::Load(libInfo));

	heap_base_ = dart::Thread::Current()->heap_base();
	inScope = false;

	DartFnBase::SetLibBase(base());

	dartIntCid = 0;
	dartFutureCid = 0;
}

DartApp::~DartApp()
{
	ExitScope();
	DartLoader::Unload();

	for (auto lib : libs) {
		delete lib;
	}
	// classes are just reference. owners are in libraries. DO NOT delete here

	for (auto& stub : stubs) {
		delete stub.second;
	}
}

void DartApp::EnterScope()
{
	if (!inScope) {
		inScope = true;
		Dart_EnterScope();
		// exit safepoint so new symbols can be created
		//dart::Thread::Current()->SetAtSafepoint(false);
		isolate->safepoint_handler()->ExitSafepointUsingLock(dart::Thread::Current());
		
		ppool = reinterpret_cast<dart::ObjectPool*>(dart::VMHandles::AllocateHandle(dart::Thread::Current()->zone()));
		*ppool = isolate->group()->object_store()->global_object_pool();
	}
}

void DartApp::ExitScope()
{
	if (inScope) {
		inScope = false;
		Dart_ExitScope();
		ppool = NULL;
	}
}

DartClass* DartApp::GetClass(intptr_t cid) const
{
	if ((size_t)cid >= classes.size()) {
		// assume top level class
		return topClasses.at(dart::ClassTable::IndexFromTopLevelCid(cid));
	}
	return classes.at(cid);
}

DartFnBase* DartApp::GetFunction(uint64_t addr)
{
	auto fn = functions.find(addr);
	if (fn != functions.end()) {
		return fn->second;
	}

	auto stub = stubs.find(addr);
	if (stub != stubs.end()) {
		return stub->second;
	}
	// another possible is duplicated stubs in one big stub
	for (auto& [ep_addr, stub] : stubs) {
		if (stub->Address() < addr && addr < stub->AddressEnd()) {
			auto newStub = stub->Split(addr);
			stubs[addr] = newStub;
			return newStub;
		}
	}
	return nullptr;
}

DartFnBase* DartApp::FunctionStartingAt(uint64_t addr) const
{
	if (const auto fn = functions.find(addr); fn != functions.end())
		return fn->second;
	if (const auto stub = stubs.find(addr); stub != stubs.end())
		return stub->second;
	return nullptr;
}

DartFnBase* DartApp::FunctionOf(const dart::Function& func) const
{
	if (const auto dartFn = functionsAtTakenAddresses.find((intptr_t)func.ptr()); dartFn != functionsAtTakenAddresses.end())
		return dartFn->second;
	return FunctionStartingAt(func.entry_point() - base());
}

std::vector<DartFunction*> DartApp::AllFunctions() const
{
	std::vector<DartFunction*> all;
	for (const auto& [_, dartFn] : functions)
		all.push_back(dartFn);
	for (const auto& [_, dartFn] : functionsAtTakenAddresses)
		all.push_back(dartFn);
	return all;
}

std::optional<int64_t> DartApp::SelectorOffset(const DartFunction& dartFn) const
{
	if (const auto offset = selectorOffsets.find(&dartFn); offset != selectorOffsets.end())
		return offset->second;
	return std::nullopt;
}

static bool isSameOrSubclass(const DartClass* cls, int64_t ancestorId)
{
	for (; cls != nullptr; cls = cls->Parent())
		if ((int64_t)cls->Id() == ancestorId)
			return true;
	return false;
}

static DispatchedMember memberOf(const dart::Function& method)
{
	return { method.UserVisibleNameCString(), method.IsGetterFunction() || method.IsImplicitGetterFunction() || method.IsMethodExtractor() };
}

const DispatchTargets& DartApp::DispatchTargetsAt(int64_t offset) const
{
	const auto [known, isNew] = dispatchTargetsAtOffset.try_emplace(offset);
	auto& targets = known->second;
	if (!isNew)
		return targets;
	std::unordered_set<const dart::UntaggedFunction*> checked;
	for (const auto* receiverClass : classes) {
		const auto addr = receiverClass != nullptr ? dispatchEntryAddress(offset, receiverClass->Id()) : std::nullopt;
		if (!addr || dart::Class::Handle(receiverClass->Ptr()).is_abstract())
			continue;
		const auto methods = methodsOfCode.find(*addr);
		if (methods == methodsOfCode.end()) {
			auto* registered = FunctionStartingAt(*addr);
			const bool hasFunction = registered != nullptr && !registered->IsStub() && registered->AsFunction()->Ptr() != dart::Function::null();
			targets.hasUnknownMethod |= !hasFunction && !isDispatchTableNullError(*addr);
			continue;
		}
		for (const auto methodPtr : methods->second) {
			const auto& method = dart::Function::Handle(methodPtr);
			if (!isSameOrSubclass(receiverClass, method.Owner().untag()->id()) || !checked.insert(methodPtr.untag()).second || !selectorFitsOffset(method, offset))
				continue;
			targets.methods[memberOf(method)].push_back(methodPtr);
		}
	}
	return targets;
}

std::set<DartFnBase*> DartApp::DispatchEntriesAt(int64_t offset) const
{
	std::unordered_set<uint64_t> addrs;
	for (const auto* receiverClass : classes) {
		const auto addr = receiverClass != nullptr ? dispatchEntryAddress(offset, receiverClass->Id()) : std::nullopt;
		if (addr && !addrs.contains(*addr) && !dart::Class::Handle(receiverClass->Ptr()).is_abstract())
			addrs.insert(*addr);
	}
	std::set<DartFnBase*> entries;
	for (const auto addr : addrs)
		if (!isDispatchTableNullError(addr))
			entries.insert(FunctionStartingAt(addr));
	return entries;
}

// The selector at offset 0 is `==`, which every class has.
bool DartApp::UnrelatedMethodsOftenShare(int64_t dispatchOffset)
{
	return dispatchOffset != 0 && dispatchOffset <= dart::DispatchTable::kLargestSmallOffset - dart::DispatchTable::kOriginElement;
}

const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& DartApp::DispatchedMembersAt(int64_t offset) const
{
	const auto [known, isNew] = dispatchedMembersAtOffset.try_emplace(offset);
	const auto& targets = DispatchTargetsAt(offset);
	// A call at an offset that unrelated methods share can reach one without a name.
	if (!isNew || (UnrelatedMethodsOftenShare(offset) && targets.hasUnknownMethod))
		return known->second;
	for (const auto& [member, methods] : targets.methods)
		for (const auto method : methods)
			if (isLikeliestOffset(member, method, offset))
				known->second[member].push_back(method);
	return known->second;
}

// Methods can share code and so fit offsets of other selectors.
// The offset of their own selector is most likely the one that fits most methods with their name.
bool DartApp::isLikeliestOffset(const DispatchedMember& member, dart::FunctionPtr method, int64_t offset) const
{
	const auto [known, isNew] = fittingOffsetsOfMember.try_emplace(member);
	auto& [offsetsOfMethod, methodCountAtOffset] = known->second;
	if (isNew)
		for (const auto methodPtr : methodsOfMember.at(member)) {
			auto offsets = offsetsThatFit(dart::Function::Handle(methodPtr));
			for (const int64_t fitting : offsets)
				++methodCountAtOffset[fitting];
			offsetsOfMethod.emplace(methodPtr.untag(), std::move(offsets));
		}
	return std::ranges::all_of(offsetsOfMethod.at(method.untag()), [&](int64_t other) { return other == offset || methodCountAtOffset.at(other) < methodCountAtOffset.at(offset); });
}

std::vector<int64_t> DartApp::offsetsThatFit(const dart::Function& method) const
{
	std::vector<int64_t> offsets;
	const auto indexes = dispatchIndexesOfCode.find(method.entry_point() - base());
	if (indexes == dispatchIndexesOfCode.end())
		return offsets;
	const int64_t lowestOffset = -dart::DispatchTable::kOriginElement - (int64_t)classes.size();
	std::vector<bool> isChecked(dispatchEntries.size() + classes.size());
	std::vector<uint32_t> pending{ (uint32_t)method.Owner().untag()->id() };
	while (!pending.empty()) {
		const auto cid = pending.back();
		pending.pop_back();
		if (!dart::Class::Handle(classes[cid]->Ptr()).is_abstract())
			for (const int64_t index : indexes->second) {
				const int64_t offset = index - cid;
				if (isChecked[offset - lowestOffset])
					continue;
				isChecked[offset - lowestOffset] = true;
				if (selectorFitsOffset(method, offset))
					offsets.push_back(offset);
			}
		if (const auto subclasses = directSubclassIds.find(cid); subclasses != directSubclassIds.end())
			pending.insert(pending.end(), subclasses->second.begin(), subclasses->second.end());
	}
	return offsets;
}

// A selector's offset puts a method of its name at the entry of each concrete class that inherits the method:
// the method itself, or one that overrides it, which can be a method that blutter has no Function object of.
bool DartApp::selectorFitsOffset(const dart::Function& method, int64_t offset) const
{
	const std::string name = method.UserVisibleNameCString();
	std::vector<uint32_t> pending{ (uint32_t)method.Owner().untag()->id() };
	while (!pending.empty()) {
		const auto cid = pending.back();
		pending.pop_back();
		if (const auto subclasses = directSubclassIds.find(cid); subclasses != directSubclassIds.end())
			pending.insert(pending.end(), subclasses->second.begin(), subclasses->second.end());
		if (dart::Class::Handle(classes[cid]->Ptr()).is_abstract())
			continue;
		const auto addr = dispatchEntryAddress(offset, cid);
		if (!addr)
			return false;
		const auto methods = methodsOfCode.find(*addr);
		if (methods == methodsOfCode.end()) {
			if (isDispatchTableNullError(*addr))
				return false;
			continue;
		}
		if (std::ranges::none_of(methods->second, [&](dart::FunctionPtr atEntry) { return dart::Function::Handle(atEntry).UserVisibleNameCString() == name; }))
			return false;
	}
	return true;
}

std::optional<uint64_t> DartApp::dispatchEntryAddress(int64_t offset, int64_t cid) const
{
	const int64_t index = offset + cid + dart::DispatchTable::kOriginElement;
	if (index < 0 || index >= (int64_t)dispatchEntries.size())
		return std::nullopt;
	return dispatchEntries[index] - base();
}

bool DartApp::isDispatchTableNullError(uint64_t addr) const
{
	const auto* stub = FunctionStartingAt(addr);
	return stub != nullptr && stub->IsStub() && stub->Name() == "DispatchTableNullError";
}

void DartApp::addFunctionsOf(const DartClass& dartCls)
{
	for (auto* dartFn : dartCls.functions) {
		auto*& atAddress = functions[dartFn->Address()];
		if (atAddress != nullptr && !atAddress->Class().IsInternal())
			functionsAtTakenAddresses.emplace((intptr_t)atAddress->Ptr(), atAddress);
		atAddress = dartFn;
	}
}

DartLibrary* DartApp::addLibraryClass(const dart::Library& library, const dart::Class& cls)
{
	const auto topCid = library.toplevel_class().untag()->id();
	const auto idx = dart::ClassTable::IndexFromTopLevelCid(topCid);
	auto dartCls = topClasses[idx];
	DartLibrary* dartLib;
	if (dartCls == NULL) {
		dartLib = addLibrary(library);
	}
	else {
		dartLib = const_cast<DartLibrary*>(&dartCls->lib);
	}

	// Note: this function is called only when the cls is missing
	// library always contains top level class and it is automatically add when adding Library
	if (!cls.IsTopLevel()) {
		auto dartCls = dartLib->AddClass(cls);

		classes[dartCls->id] = dartCls;
		addFunctionsOf(*dartCls);
	}
	return dartLib;
}

DartLibrary* DartApp::addLibrary(const dart::Library& library)
{
	auto lib = new DartLibrary(library);
	libs.push_back(lib);

	// add classes and functions for mapping from address
	for (const auto dartCls : lib->classes) {
		if (dartCls == lib->topClass)
			topClasses[dart::ClassTable::IndexFromTopLevelCid(dartCls->id)] = dartCls;
		else
			classes[dartCls->id] = dartCls;
		addFunctionsOf(*dartCls);
	}

	return lib;
}

void DartApp::RestoreNames(const std::filesystem::path& sourceClasses)
{
	restoredNames = RestoreObfuscatedNames(sourceClasses);
}

std::string DartApp::RestoredName(const std::string& name) const
{
	const auto restored = restoredNames.find(name);
	return restored != restoredNames.end() ? restored->second : name;
}

void DartApp::LoadInfo()
{
	auto ig = dart::Isolate::Current()->group();

	loadFromClassTable(ig);
	findConcreteSubtypes();

	auto store = ig->object_store();

	// load pre-defined stub
	loadStubs(store);

	// getting hidden functions from InstructionsTable are not compatible against old Dart version
	// find all Code object in heap is a work around for getting all functions
	findFunctionInHeap();

	loadFromObjectPool();

	loadFieldsFromHeap();

	addStaticFieldsWithoutFieldObject();

	finalizeFunctionsInfo();

	loadCodeSizesFromInstructionsTable();

#ifndef NO_CODE_ANALYSIS
	if (const auto* table = ig->dispatch_table())
		loadSelectorOffsets(*table);
#endif

	// there are instruction tables in vm isolate but their code are not called from Dart code (can be skipped)
	//dart::Dart::vm_isolate_group();
}

void DartApp::loadFromClassTable(dart::IsolateGroup* ig)
{
	auto table = ig->class_table();
	const auto num_cids = table->NumCids();
	const auto num_top_cids = table->NumTopLevelCids();
	classes.resize(num_cids);
	topClasses.resize(num_top_cids);
	libs.reserve(num_top_cids);

	auto& library = dart::Library::Handle();
	auto& cls = dart::Class::Handle();

	// https://github.com/dart-lang/sdk/issues/52310
	// New version of Dart, information for classes in libraries and methods in classes are missing.
	//   But there are information about the methods owner and classes owner.
	//   So, we can work backward to fill the libraries and classes information

	// iterate from toplevel class table to genreate libraries
	for (intptr_t i = 0; i < num_top_cids; i++) {
		const auto topCid = dart::ClassTable::CidFromTopLevelIndex(i);
		auto clsPtr = table->At(topCid);
		if (clsPtr == nullptr)
			continue;

		cls = clsPtr;
		library = cls.library();
		addLibrary(library);
	}

	// load from class table
	for (intptr_t i = 0; i < num_cids; i++) {
		auto clsPtr = table->At(i);
		if (clsPtr == nullptr) {
			ASSERT(!classes[i]);
			continue;
		}

		if (classes[i] == nullptr) {
			cls = clsPtr;
			library = cls.library();
			if (library.IsNull()) {
				auto dartCls = nativeLib.AddClass(cls);
				classes[i] = dartCls;
			}
			else {
				addLibraryClass(library, cls);
			}
		}

		classes[i]->unboxed_fields_bitmap = table->GetUnboxedFieldsMapAt(i);
	}

	// post process of classes
	// map super class and native type class ids
	for (auto dartCls : classes) {
		if (dartCls == NULL)
			continue;

		if (dartCls->superCls)
			dartCls->superCls = classes[(intptr_t)dartCls->superCls];

		// Dart create a new class for int, double, ... (do not know why built-in is not used)
		if (dartCls->name == "int") dartIntCid = dartCls->id;
		else if (dartCls->name == "Future") dartFutureCid = dartCls->id;
	}

	typeDb = std::unique_ptr<DartTypeDb>(new DartTypeDb(classes));

	// complete the class info after super class is set
	auto zone = dart::Thread::Current()->zone();
	auto& interfaces = dart::Array::Handle(zone);
	auto& type = dart::Type::Handle(zone);
	for (auto dartCls : classes) {
		if (dartCls == nullptr || (dartCls->superCls == nullptr && dartCls->id != dart::kInstanceCid))
			continue;

		cls = dartCls->ptr;
		auto dartType = typeDb->FindOrAdd(cls.DeclarationType());
		dartCls->declarationType = dartType;
		ASSERT(dartType->AsType()->Class().Id() == dartCls->Id());
		// Note: below subvector type might be wrong for complicated generic type
		if (dartCls->num_type_parameters > 0) {
			dartCls->typeVectorName = dartType->Arguments().SubvectorName(dartCls->num_type_parameters);
		}
		if (dartCls->superCls != nullptr && dartCls->superCls->num_type_parameters > 0) {
			dartCls->parentTypeVectorName = dartType->Arguments().SubvectorName(dartCls->superCls->num_type_parameters);
		}

		// if there is a mixin, the last one is mixin
		// TODO: correct multiple interfaces or mixins because compiler generate dummy classes for "extends" and "with" 1 class
		interfaces = cls.interfaces();
		auto interfaces_len = interfaces.Length();
		if (dartCls->is_transformed_mixin) {
			type ^= interfaces.At(--interfaces_len);
			dartCls->mixin = classes[type.type_class_id()];
			ASSERT(dartCls->mixin);
		}
		for (auto i = 0; i < interfaces_len; i++) {
			type ^= interfaces.At(i);
			dartCls->interfaces.push_back(classes[type.type_class_id()]);
		}
	}
}

static bool isConcrete(const DartClass* dartCls)
{
	return dartCls != nullptr && !dart::Class::Handle(dartCls->Ptr()).is_abstract();
}

void DartApp::findConcreteSubtypes()
{
	for (const auto* dartCls : classes)
		if (isConcrete(dartCls))
			for (const auto* type : dartCls->TypesOfObjects())
				classes.at(type->Id())->concreteSubtypes.push_back(dartCls);
}

ClassesInIdRanges DartApp::ClassesWithIds(const std::vector<ClassIdRange>& ranges) const
{
	std::vector<const DartClass*> tested;
	for (const auto& [firstId, lastId] : ranges) {
		if (firstId < 0 || firstId > lastId || lastId >= (int64_t)classes.size())
			return {};
		tested.insert(tested.end(), classes.begin() + firstId, classes.begin() + lastId + 1);
	}
	std::erase_if(tested, [](const DartClass* dartCls) { return !isConcrete(dartCls); });
	if (tested.empty())
		return {};
	auto types = tested.front()->TypesOfObjects();
	std::erase_if(types, [&](const DartClass* type) { return type->concreteSubtypes.size() != tested.size(); });
	for (const auto* dartCls : tested) {
		const auto typesOfClass = dartCls->TypesOfObjects();
		std::erase_if(types, [&](const DartClass* type) { return std::ranges::find(typesOfClass, type) == typesOfClass.end(); });
	}
	return { std::move(types), tested.size() == 1 ? tested.front() : nullptr };
}

void DartApp::loadStubs(dart::ObjectStore* store)
{
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	// Dart 3.13: the object store no longer keeps stub references and
	// OBJECT_STORE_STUB_CODE_LIST is gone. Every stub now lives in VM_STUB_CODE_LIST
	// and is fetched through StubCode.
	(void)store;
	uint64_t ep_addr;
	DartStub* stub;

#define DO(name) { \
		const auto& code = dart::StubCode::name(); \
		ep_addr = code.EntryPoint() - base(); \
		if (!stubs.contains(ep_addr)) { \
			stub = new DartStub(code.ptr(), DartStub::name ## Stub, ep_addr, code.Size(), #name); \
			stubs[ep_addr] = stub; \
			auto it = functions.find(ep_addr); \
			if (it != functions.end()) { \
				auto dartFn = it->second; \
				std::erase(dartFn->Class().functions, dartFn); \
				functions.erase(it); \
			} \
		} \
	}
	VM_STUB_CODE_LIST(DO);
#undef DO
#else
	dart::CodePtr ptr;
	auto& code = dart::Code::Handle();
	uint64_t ep_addr;
	DartStub* stub;

	// Note: some stub might contain multiple of duplicated stubs
	// these stubs are called "_iso_stub_" in runtime/vm/stub_code.cc
#define DO(member, name) \
	ptr = store->member(); \
	code = ptr; \
	ep_addr = code.EntryPoint() - base(); \
	stub = new DartStub(ptr, DartStub::name ## Stub, ep_addr, code.Size(), #name); \
	ASSERT(!stubs.contains(ep_addr)); \
	stubs[ep_addr] = stub;
	OBJECT_STORE_STUB_CODE_LIST(DO);
#ifndef NO_METHOD_EXTRACTOR_STUB
	DO(build_nongeneric_method_extractor_code, BuildNonGenericMethodExtractor);
	DO(build_generic_method_extractor_code, BuildGenericMethodExtractor);
#endif
#undef DO

	// load VM stub code
	// the dart entry point "static void main()" is a LazyCompileVMStub which call "main" stub (a real main)
	ASSERT(dart::StubCode::HasBeenInitialized());
#define DO(name) {\
		const auto& code = dart::StubCode::name(); \
		ep_addr = code.EntryPoint() - base(); \
		if (stubs.contains(ep_addr)) { \
			ASSERT(stubs[ep_addr]->Name() == #name); \
		} \
		else { \
			stub = new DartStub(code.ptr(), DartStub::name ## VMStub, ep_addr, code.Size(), #name); \
			stubs[ep_addr] = stub; \
			auto it = functions.find(ep_addr); \
			if (it != functions.end()) { \
				auto dartFn = it->second; \
				std::erase(dartFn->Class().functions, dartFn); \
				functions.erase(it); \
			} \
		} \
	}
	VM_STUB_CODE_LIST(DO);
#undef DO
#endif
}

DartClass& DartApp::findOrAddClassOf(const dart::Function& func)
{
	const auto cls_ptr = func.Owner();
	const auto cid = cls_ptr.untag()->id();
	DartClass* cls;
	if (dart::ClassTable::IsTopLevelCid(cid)) {
		const auto idx = dart::ClassTable::IndexFromTopLevelCid(cid);
		cls = topClasses[idx];
		if (cls == NULL) {
			// new library
			const auto& clsHandle = dart::Class::Handle(cls_ptr);
			const auto& library = dart::Library::Handle(clsHandle.library());
			cls = addLibrary(library)->topClass;
		}
	}
	else {
		cls = classes[cid];
		if (cls == NULL) {
			auto msg = std::format("found invalid class id: {}", cid);
			throw std::runtime_error(msg);
		}
	}
	return *cls;
}

DartFunction* DartApp::addFunctionNoCheck(const dart::Function& func)
{
	// find its class or library, then add it
	return findOrAddClassOf(func).AddFunction(func.ptr());
}

void DartApp::addFunction(uintptr_t ep_addr, const dart::Function& func)
{
	auto& dartCls = findOrAddClassOf(func);
	const auto functionAtAddress = functions.find(ep_addr);
	if (functionAtAddress == functions.end()) {
		auto dartFn = dartCls.AddFunction(func.ptr());
		functions[dartFn->Address()] = dartFn;
	}
	else if (functionAtAddress->second->Ptr() != func.ptr() && !functionsAtTakenAddresses.contains((intptr_t)func.ptr()) && !dartCls.IsInternal())
		functionsAtTakenAddresses.emplace((intptr_t)func.ptr(), dartCls.AddFunction(func.ptr()));
}

class HeapCodeVisitor : public dart::ObjectVisitor {
public:
	HeapCodeVisitor(std::vector<dart::CodePtr>& codePtrs, std::vector<dart::FunctionPtr>& funcPtrs)
		: codePtrs(codePtrs), funcPtrs(funcPtrs) {}
	virtual ~HeapCodeVisitor() {}

	// Invoked for each object.
	virtual void VisitObject(dart::ObjectPtr obj) {
		if (obj->IsCode())
			codePtrs.push_back(dart::Code::RawCast(obj));
		else if (obj->IsFunction())
			funcPtrs.push_back(dart::Function::RawCast(obj));
	}

private:
	std::vector<dart::CodePtr>& codePtrs;
	std::vector<dart::FunctionPtr>& funcPtrs;
};

// The compiler replaces a call of an implicit getter or setter by a field access.
static bool canBeCalledDirectly(const dart::Function& func)
{
	switch (func.kind()) {
	case dart::UntaggedFunction::kRegularFunction:
	case dart::UntaggedFunction::kGetterFunction:
	case dart::UntaggedFunction::kSetterFunction:
	case dart::UntaggedFunction::kConstructor:
		return func.HasCode();
	default:
		return false;
	}
}

void DartApp::findFunctionInHeap()
{
	std::vector<dart::CodePtr> codePtrs;
	std::vector<dart::FunctionPtr> funcPtrs;
	dart::HeapIterationScope heap_iteration_scope(dart::Thread::Current());
	HeapCodeVisitor visitor(codePtrs, funcPtrs);
	heap_iteration_scope.IterateOldObjects(&visitor);

	auto zone = dart::Thread::Current()->zone();
	auto& code = dart::Code::Handle(zone);
	auto& obj = dart::Object::Handle(zone);

	for (dart::CodePtr code_ptr : codePtrs) {
		code = code_ptr;
		const auto entry_point = code.EntryPoint();
		const auto ep_offset = entry_point - base();

		auto owner = code.owner();
		if ((intptr_t)owner == (intptr_t)dart::Object::null()) {
			ASSERT(code.IsStubCode());
			if (!stubs.contains(ep_offset)) {
				//std::cout << std::format("unknown stub at: {:#x}, {}, size: {}\n", ep_offset, code.ToCString(), code.Size());
				auto stub_size = code.Size();
				DartStub* candidateStub = nullptr;
				std::vector<DartStub*> candidateStubs;
				for (auto const& [stubEp, stub] : stubs) {
					if (stub->kind < DartStub::SharedStub && stub->Size() == (int64_t)stub_size) {
						if (memcmp((void*)stub->MemAddress(), (void*)entry_point, stub_size) == 0) {
							// exact match
							candidateStub = stub;
							break;
						}
						candidateStubs.push_back(stub);
					}
				}
				if (candidateStub == nullptr) {
					RELEASE_ASSERT(!candidateStubs.empty());
					if (candidateStubs.size() == 1) {
						candidateStub = candidateStubs[0];
					}
					else {
						uint32_t maxMatch = 0;
						for (auto stub : candidateStubs) {
							auto tmpCode = (uint8_t*)stub->MemAddress();
							uint32_t cnt = 0;
							for (size_t i = 0; i < stub_size; i++) {
								if (((uint8_t*)entry_point)[i] == tmpCode[i])
									cnt++;
							}
							if (cnt > maxMatch) {
								candidateStub = stub;
								maxMatch = cnt;
							}
						}
					}
				}
				//std::cout << std::format("unknown stub at: {:#x}, map to {}\n", ep_offset, candidateStub->Name());
				ASSERT(candidateStub);
				stubs[ep_offset] = new DartStub(code_ptr, candidateStub->kind, ep_offset, stub_size, candidateStub->Name());
			}
			continue;
		}

		obj = owner;
		if (obj.IsClass()) {
			// stub of user class
			if (stubs.contains(ep_offset)) {
				throw std::runtime_error("not allocate stub for user class");
			}
			auto astub = new DartAllocateStub(code_ptr, ep_offset, code.Size(), *classes[dart::Class::Cast(obj).id()], dart::Class::Cast(obj).NumTypeArguments() != 0);
			stubs[ep_offset] = astub;
		}
		else if (obj.IsAbstractType()) {
			// Type test stub (seen use case: cast with "as" - xx as String)
			// this MUST be kTypeCid or kRecordTypeCid
			if (!obj.IsType()) {
				if (!obj.IsRecordType()) {
					std::cerr << std::format("TestType is not for Type or RecordType, but for {}\n", classes[obj.GetClassId()]->Name());
				}
			}
			if (stubs.contains(ep_offset))
				throw std::runtime_error("duplitcate stub entry point");
			auto dartType = typeDb->FindOrAdd(dart::AbstractType::Cast(obj).ptr());
			auto tstub = new DartTypeStub(code_ptr, ep_offset, code.Size(), *dartType);
			stubs[ep_offset] = tstub;
		}
		else if (obj.IsFunction()) {
			ASSERT(code.is_optimized());
			// functions might not be in from Libraries
			// they might be closure, indirect call, ... (know only closure usage)
			addFunction(ep_offset, dart::Function::Cast(obj));
		}
		else if (obj.IsSmi()) {
			// this case is only seen in obfuscated app
			auto ownerClassId = code.OwnerClassId();
			ASSERT(ownerClassId == dart::kFunctionCid);
			if (!functions.contains(ep_offset)) {
				auto dartFn = recoveredLibrary().topClass->AddFunction(code);
				functions[dartFn->Address()] = dartFn;
			}
		}
		else {
			auto msg = std::format("[!] unknown code at: {:#x}, {}\n", ep_offset, obj.ToCString());
			std::cout << msg;
			std::cout << "  !!! Unhandle case. Please report with your APK\n";
			//throw std::runtime_error(msg);
		}
	}

	// Implicit field accessors and field initializers are reachable in the heap but
	// absent from Class::functions(), and their instructions share image pages with no
	// owning Code object, so neither the Code scan above nor the library walk reaches
	// them. Register the ones that carry code, so a field read only through its own
	// accessor or initializer still resolves to a named function.
	auto& func = dart::Function::Handle(zone);
	for (dart::FunctionPtr func_ptr : funcPtrs) {
		func = func_ptr;
		if (!(func.IsImplicitGetterOrSetter() || func.IsFieldInitializer()) || !func.HasCode())
			continue;
		const auto ep_offset = func.entry_point() - base();
		if (stubs.contains(ep_offset))
			continue;
		const auto owner_cid = func.Owner().untag()->id();
		if (!dart::ClassTable::IsTopLevelCid(owner_cid) &&
			(owner_cid < 0 || (size_t)owner_cid >= classes.size() || classes[owner_cid] == nullptr))
			continue;
		addFunction(ep_offset, func);
	}

	for (dart::FunctionPtr func_ptr : funcPtrs) {
		func = func_ptr;
		if (func.kind() != dart::UntaggedFunction::kFfiTrampoline && func.IsDynamicFunction() && func.HasCode()) {
			methodsOfCode[func.entry_point() - base()].push_back(func_ptr);
			methodsOfMember[memberOf(func)].push_back(func_ptr);
		}
		if (canBeCalledDirectly(func)) {
			const auto ep_offset = func.entry_point() - base();
			callableFunctionsOfCode[ep_offset].push_back(func_ptr);
			if (!stubs.contains(ep_offset))
				addFunction(ep_offset, func);
		}
	}
}

class HeapFieldVisitor : public dart::ObjectVisitor {
public:
	explicit HeapFieldVisitor(std::vector<dart::FieldPtr>& fieldPtrs) : fieldPtrs(fieldPtrs) {}

	virtual void VisitObject(dart::ObjectPtr obj) {
		if (obj->IsField())
			fieldPtrs.push_back(dart::Field::RawCast(obj));
	}

private:
	std::vector<dart::FieldPtr>& fieldPtrs;
};

DartField* DartApp::addField(const dart::Field& field)
{
	auto* dartField = GetClass(field.Owner().untag()->id())->AddField(field.ptr());
	if (const auto& type = dart::AbstractType::Handle(field.type()); type.IsType())
		dartField->SetDeclaredClass(classes.at(type.type_class_id()));
	return dartField;
}

void DartApp::loadFieldsFromHeap()
{
	std::vector<dart::FieldPtr> fieldPtrs;
	dart::HeapIterationScope heapIteration(dart::Thread::Current());
	HeapFieldVisitor visitor(fieldPtrs);
	heapIteration.IterateOldObjects(&visitor);

	auto& field = dart::Field::Handle();
	for (const auto fieldPtr : fieldPtrs) {
		field = fieldPtr;
		auto dartCls = GetClass(field.Owner().untag()->id());
		auto dartField = dartCls->FindField(field.TargetOffset());
		if (dartField == nullptr)
			dartField = addField(field);
		if (dartField->IsStatic())
			staticFields.emplace(dartField->Offset(), dartField);
	}
}

void DartApp::finalizeFunctionsInfo()
{
	auto& parentFn = dart::Function::Handle();
	std::unordered_map<uint64_t, DartFunction*> pending_functions;
	for (auto* dartFn : AllFunctions()) {
		// update parent pointer
		if (dartFn->parent) {
			parentFn = dart::FunctionPtr((intptr_t)dartFn->parent);
			const auto ep_addr = parentFn.entry_point() - base();
			if (stubs.contains(ep_addr)) {
				dartFn->parent = nullptr;
			}
			else if (auto* knownParent = FunctionOf(parentFn)) {
				dartFn->parent = knownParent->AsFunction();
			}
			else if (pending_functions.contains(ep_addr)) {
				dartFn->parent = pending_functions[ep_addr];
			}
			else {
				auto newDartFn = addFunctionNoCheck(parentFn);
				pending_functions[ep_addr] = newDartFn;
				dartFn->parent = newDartFn;
			}
		}

		// TODO: handle function result type and paramters type
	}

	std::unordered_map<uint64_t, DartFunction*> new_functions;
	while (!pending_functions.empty()) {
		for (auto& [dartFn_ep, dartFn] : pending_functions) {
			if (dartFn->parent) {
				parentFn = dart::FunctionPtr((intptr_t)dartFn->parent);
				const auto ep_addr = parentFn.entry_point() - base();
				if (stubs.contains(ep_addr)) {
					dartFn->parent = nullptr;
				}
				else if (auto* knownParent = FunctionOf(parentFn)) {
					dartFn->parent = knownParent->AsFunction();
				}
				else if (pending_functions.contains(ep_addr)) {
					dartFn->parent = pending_functions[ep_addr];
				}
				else if (new_functions.contains(ep_addr)) {
					dartFn->parent = new_functions[ep_addr];
				}
				else {
					auto newDartFn = addFunctionNoCheck(parentFn);
					new_functions[ep_addr] = newDartFn;
					dartFn->parent = newDartFn;
				}
			}
			functions[dartFn_ep] = dartFn;
		}
		pending_functions.clear();
		pending_functions = std::move(new_functions);
		new_functions.clear();
	}

	// null self parent
	for (auto* dartFn : AllFunctions()) {
		// update parent pointer
		if (dartFn->parent == dartFn) {
			dartFn->parent = nullptr;
		}
	}

	for (const auto& [addr, funcPtrs] : callableFunctionsOfCode) {
		const auto registered = functions.find(addr);
		if (registered == functions.end())
			continue;
		for (const auto funcPtr : funcPtrs) {
			const auto& callable = dart::Function::Handle(funcPtr);
			auto* sharingFn = FunctionOf(callable)->AsFunction();
			if (sharingFn->Ptr() != funcPtr) {
				sharingFn = new DartFunction(findOrAddClassOf(callable), funcPtr);
				sharingFn->argumentsFromCallers = registered->second->argumentsFromCallers;
			}
			registered->second->callableFunctionsWithItsCode.push_back(sharingFn);
		}
	}

	for (const auto* dartCls : classes)
		for (const auto* cls = dartCls != nullptr ? dartCls->Parent() : nullptr; cls != nullptr; cls = cls->Parent())
			for (auto* method : cls->Functions())
				if (!method->IsStatic() && !isNonImplicitClosure(*method) && method->Kind() != DartFunction::CONSTRUCTOR && dartCls->HasOwnVersionOf(*method))
					method->overridingClasses.push_back(dartCls);

	// extract function parameters
	// Note: Signature is dropped in most function
	auto& func = dart::Function::Handle();
	for (auto* dartFn : AllFunctions()) {
		func = dartFn->ptr;
		const auto sigPtr = func.signature();
		if (!sigPtr.IsHeapObject())
			continue;
		const auto& sig = dart::FunctionType::Handle(sigPtr);
		if (!sig.IsNull()) {
			const intptr_t num_params = sig.NumParameters();
			const intptr_t num_fixed_params = sig.num_fixed_parameters();
			const intptr_t num_opt_pos_params = sig.NumOptionalPositionalParameters();
			const intptr_t num_opt_named_params = sig.NumOptionalNamedParameters();
			const intptr_t num_opt_params = num_opt_pos_params + num_opt_named_params;
			dartFn->Signature().numOptionalParam = (int)num_opt_params;

			auto& dname = dart::String::Handle();
			for (intptr_t i = 0; i < num_params; i++) {
				std::string name;

				if (num_opt_named_params > 0 && i >= num_fixed_params) {
					dname = sig.ParameterNameAt(i);
					name = dname.ToCString();
				}

				dartFn->Signature().params.push_back(FnParam{ std::move(name) });
			}
		}
	}
}

void DartApp::loadCodeSizesFromInstructionsTable()
{
	auto store = dart::Isolate::Current()->group()->object_store();
	const auto& tables = dart::GrowableObjectArray::Handle(store->instructions_tables());
	if (tables.IsNull())
		return;

	std::unordered_map<uint64_t, int64_t> sizeByEntryPoint;
	std::vector<std::pair<uint64_t, int64_t>> discardedEntries;
	auto& table = dart::InstructionsTable::Handle();
	for (intptr_t i = 0; i < tables.Length(); i++) {
		table = dart::InstructionsTable::RawCast(tables.At(i));
		const auto rodata = table.rodata();
		for (uint32_t entryIndex = 0; entryIndex + 1 < rodata->length; entryIndex++) {
			const auto epOffset = table.EntryPointAt(entryIndex) - base();
			const auto size = (int64_t)(table.EntryPointAt(entryIndex + 1) - table.EntryPointAt(entryIndex));
			sizeByEntryPoint[epOffset] = size;
			if (entryIndex < rodata->first_entry_with_code)
				discardedEntries.emplace_back(epOffset, size);
		}
	}

	for (auto* dartFn : AllFunctions()) {
		if (dartFn->Size() > 0)
			continue;
		auto it = sizeByEntryPoint.find(dartFn->Address());
		if (it != sizeByEntryPoint.end())
			dartFn->SetPayload(dartFn->Address(), it->second);
	}

	// A bare-instructions snapshot drops the Code object of a function that is only ever called
	// directly (a static, a closure, a private helper), so the heap scan, which finds a function
	// through its Code object, never reaches it. The instructions table lists these before
	// first_entry_with_code; the entries from there on keep their Code and were already found.
	std::vector<uint64_t> knownEntryPoints;
	knownEntryPoints.reserve(functions.size() + stubs.size());
	for (const auto& [addr, _] : functions)
		knownEntryPoints.push_back(addr);
	for (const auto& [addr, _] : stubs)
		knownEntryPoints.push_back(addr);
	std::sort(knownEntryPoints.begin(), knownEntryPoints.end());

	// discardedEntries interleaves entries from different instruction tables
	std::sort(discardedEntries.begin(), discardedEntries.end());
	for (const auto& [epOffset, size] : discardedEntries) {
		// The heap scan may already have this function through its Function object, which it keys
		// at the entry point -- a few bytes into the instructions, past the monomorphic check. Skip
		// an entry whose range covers a known entry point so the named function keeps its place.
		const auto knownAtOrAfter = std::lower_bound(knownEntryPoints.begin(), knownEntryPoints.end(), epOffset);
		if (knownAtOrAfter != knownEntryPoints.end() && *knownAtOrAfter < epOffset + (uint64_t)size)
			continue;
		auto dartFn = recoveredLibrary().topClass->AddFunction(epOffset, (uint64_t)size);
		functions[dartFn->Address()] = dartFn;
	}
}

// The dispatch table holds a method at its selector's offset from the id of each class that runs it:
// its own class and the subclasses that don't override it.
// A method's offset is taken when exactly one offset puts every entry holding the method at its class or a subclass.
// Code without a Function object is left out, as the class made up for it would match any entry.
void DartApp::loadSelectorOffsets(const dart::DispatchTable& table)
{
	const auto* entries = table.ArrayOrigin() - dart::DispatchTable::kOriginElement;
	dispatchEntries = std::span(entries, table.length());
	for (intptr_t i = 0; i < table.length(); i++)
		dispatchIndexesOfCode[entries[i] - base()].push_back(i - dart::DispatchTable::kOriginElement);
	std::unordered_map<const DartFunction*, std::vector<int64_t>> indexesOf;
	for (intptr_t i = 0; i < table.length(); i++)
		if (auto* fn = FunctionStartingAt(entries[i] - base()); fn != nullptr && !fn->IsStub() && fn->AsFunction()->Ptr() != dart::Function::null())
			indexesOf[fn->AsFunction()].push_back(i - dart::DispatchTable::kOriginElement);

	for (const auto* dartCls : classes)
		if (dartCls != nullptr && dartCls->Parent() != nullptr)
			directSubclassIds[dartCls->Parent()->Id()].push_back(dartCls->Id());
	std::unordered_map<uint32_t, std::unordered_set<int64_t>> classAndSubclassIdsOf;
	const auto classAndSubclassIds = [&](uint32_t cid) -> const std::unordered_set<int64_t>& {
		if (const auto ids = classAndSubclassIdsOf.find(cid); ids != classAndSubclassIdsOf.end())
			return ids->second;
		std::unordered_set<int64_t> ids;
		std::vector<uint32_t> pending{ cid };
		while (!pending.empty()) {
			const auto id = pending.back();
			pending.pop_back();
			ids.insert(id);
			if (const auto subclasses = directSubclassIds.find(id); subclasses != directSubclassIds.end())
				pending.insert(pending.end(), subclasses->second.begin(), subclasses->second.end());
		}
		return classAndSubclassIdsOf.emplace(cid, std::move(ids)).first->second;
	};

	for (const auto& [dartFn, indexes] : indexesOf) {
		const auto& cids = classAndSubclassIds(dartFn->Class().Id());
		const auto first = std::ranges::min(indexes);
		std::vector<int64_t> offsets;
		for (const auto cid : cids) {
			const auto offset = first - cid;
			if (std::ranges::all_of(indexes, [&](int64_t index) { return cids.contains(index - offset); }))
				offsets.push_back(offset);
		}
		if (offsets.size() == 1)
			selectorOffsets.emplace(dartFn, offsets.front());
	}
}

void DartApp::LoadSdkFactories(const std::filesystem::path& path)
{
	const auto classAndConstructor = [](const std::string& constructor) {
		const auto dot = constructor.find('.');
		return std::pair{ constructor.substr(0, dot), dot == std::string::npos ? "" : constructor.substr(dot + 1) };
	};
	std::ifstream file(path);
	for (std::string libraryUrl, privateConstructor, publicFactory, addedArgument;
		std::getline(file, libraryUrl, '\t') && std::getline(file, privateConstructor, '\t') && std::getline(file, publicFactory, '\t') && std::getline(file, addedArgument);) {
		const auto library = std::ranges::find(libs, libraryUrl, &DartLibrary::url);
		// dart/ can't import a public class from the SDK's private libraries.
		if (library == libs.end() || libraryUrl.starts_with("dart:_"))
			continue;
		const auto [privateName, privateConstructorName] = classAndConstructor(privateConstructor);
		const auto [publicName, factoryName] = classAndConstructor(publicFactory);
		const auto privateCls = std::ranges::find((*library)->classes, privateName, &DartClass::Name);
		const auto publicCls = std::ranges::find((*library)->classes, publicName, &DartClass::Name);
		if (privateCls != (*library)->classes.end() && publicCls != (*library)->classes.end() && (*publicCls)->NumTypeParameters() == (*privateCls)->NumTypeParameters())
			(*privateCls)->publicFactoryOfConstructor.emplace(privateConstructorName, DartClass::PublicFactory{ *publicCls, factoryName, addedArgument });
	}
}

void DartApp::LoadSourceClasses(const std::filesystem::path& path)
{
	sourceClasses = readSourceClasses(path);
	auto sourceNames = readSourceNames(path);
	for (auto* dartLib : libs)
		dartLib->sourceNames = std::move(sourceNames[dartLib->url]);
	for (auto* dartCls : classes) {
		if (dartCls == nullptr)
			continue;
		classesWithName[dartCls->Name()].push_back(dartCls);
		const auto& declaring = dartCls->Mixin() != nullptr ? *dartCls->Mixin() : *dartCls;
		if (const auto sourceClass = sourceClasses.find({ declaring.Library().url, declaring.Name() }); sourceClass != sourceClasses.end())
			dartCls->SetSourceClass(sourceClass->second);
	}
	for (const auto* dartCls : classes) {
		if (dartCls == nullptr)
			continue;
		if (dartCls->mixin != nullptr)
			dartCls->mixin->isImplementedByOthers = true;
		for (auto* interface : dartCls->interfaces)
			for (; interface != nullptr && !dartCls->IsSubclassOf(*interface); interface = interface->superCls)
				interface->isImplementedByOthers = true;
	}
	for (auto& [libraryAndName, sourceClass] : sourceClasses) {
		const auto classOfObjects = [&](const std::string& type) -> const DartClass* {
			const auto library = sourceClass.libraryOfType.find(type.substr(0, type.find_first_of("<?")));
			return library != sourceClass.libraryOfType.end() && type.find(" Function(") == std::string::npos ? FindClass(library->second, library->first) : nullptr;
		};
		for (auto& field : sourceClass.fields)
			field.cls = classOfObjects(field.type);
		for (auto& method : std::views::values(sourceClass.methods))
			method.returnedClass = classOfObjects(method.returnType);
	}
}

const DartClass* DartApp::FindClass(const std::string& libraryUrl, const std::string& name) const
{
	const auto found = classesWithName.find(name);
	if (found == classesWithName.end())
		return nullptr;
	const DartClass* only = nullptr;
	for (const auto* dartCls : found->second) {
		if (dartCls->Library().url != libraryUrl)
			continue;
		if (only != nullptr)
			return nullptr;
		only = dartCls;
	}
	return only;
}

void DartApp::PickClassNames()
{
	renameClassesWithUnusableNames();
	pickTypeAliasNames();
}

// The obfuscator renames most library URLs to names without a scheme, like LocalSend's `AJk`.
// The library of recovered functions has none either.
bool DartApp::IsObfuscated() const
{
	return std::ranges::any_of(libs, [](const DartLibrary* dartLib) { return dartLib->ptr != nullptr && dartLib->url.find(':') == std::string::npos; });
}

// Obfuscated classes can share a name or be called `is`.
// In other apps, classes made for a `with` have a `&` in their name.
void DartApp::renameClassesWithUnusableNames()
{
	for (auto* dartCls : classes)
		if (dartCls != nullptr && !dartCls->IsInternal() && dartCls->Name().find('&') != std::string::npos) {
			auto newName = dartCls->Name();
			std::ranges::replace(newName, '&', '_');
			dartCls->Rename(newName);
		}
	if (!IsObfuscated())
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
		if ((namesOfEarlierClasses.insert(dartCls->name).second && !Util::IsKeyword(dartCls->name)) || (dartCls->IsInternal() && hasSourceName(*dartCls, true)))
			continue;
		const auto newName = Util::FreePublicName(dartCls->name, [&](const std::string& name) { return takenNames.contains(name); });
		dartCls->Rename(newName);
		takenNames.insert(newName);
	}
}

// Picks the typedef name of each private class dart/ declares, unique among all classes, top-level members and typedefs.
void DartApp::pickTypeAliasNames()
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
	const bool isObfuscated = IsObfuscated();
	for (const auto* dartLib : libs) {
		for (auto* dartCls : dartLib->classes) {
			if (!dartCls->Name().starts_with('_') || !isDeclaredInDartFolder(*dartCls, isObfuscated))
				continue;
			dartCls->aliasName = Util::FreePublicName(dartCls->Name(), [&](const std::string& name) { return takenNames.contains(name); });
			takenNames.insert(dartCls->aliasName);
		}
	}
}

void DartApp::addStaticFieldsWithoutFieldObject()
{
	const auto& recoveredClass = *recoveredLibrary().topClass;
	const auto& initialValues = *isolate->group()->initial_field_table();
	for (intptr_t id = 0; id < initialValues.NumFieldIds(); ++id) {
		// The offset is half of the one that the code loads the field from.
		const auto offset = (uint32_t)(id * dart::kWordSize / 2);
		if (staticFields.contains(offset))
			continue;
		if (const auto literal = DartLiteral(dart::Object::Handle(initialValues.At(id))))
			staticFields[offset] = new DartField(recoveredClass, offset, std::format("static_{:x}", offset), *literal);
	}
}

DartField* DartApp::StaticFieldAt(uint32_t offset) const
{
	const auto field = staticFields.find(offset);
	return field != staticFields.end() ? field->second : nullptr;
}

DartFunction& DartApp::AddFunctionWithoutName(uint64_t addr)
{
	const auto& functionAtAddress = *FunctionStartingAt(addr)->AsFunction();
	auto& dartFn = *recoveredLibrary().topClass->AddFunction(addr, functionAtAddress.Size());
	dartFn.argumentsFromCallers = functionAtAddress.argumentsFromCallers;
	return dartFn;
}

DartLibrary& DartApp::recoveredLibrary()
{
	if (recoveredLib == nullptr) {
		recoveredLib = new DartLibrary((intptr_t)0xdeadc0de);
		recoveredLib->isInternal = false;
		recoveredLib->url = "recovered";
		recoveredLib->topClass = new DartClass(*recoveredLib);
		recoveredLib->classes.push_back(recoveredLib->topClass);
		libs.push_back(recoveredLib);
	}
	return *recoveredLib;
}

void DartApp::walkObject(dart::Object& obj)
{
	auto cid = obj.GetClassId();
	if (cid < dart::kNumPredefinedCids) {
		// objects in array, map, set
		if (obj.IsArray()) {
			const auto& arr = dart::Array::Cast(obj);
			const auto arr_len = arr.Length();
			if (arr_len > 0) {
				auto arrPtr = dart::Array::DataOf(arr.ptr());
				for (intptr_t i = 0; i < arr_len; i++) {
					if (arrPtr->IsHeapObject()) {
						obj = arrPtr->Decompress(heap_base());
						walkObject(obj);
					}
					arrPtr++;
				}
			}
		}
		else if (cid == dart::kConstMapCid || cid == dart::kMapCid) {
			auto& map = dart::Map::Cast(obj);
			dart::Map::Iterator iter(map);
			auto& obj2 = dart::Object::Handle();
			while (iter.MoveNext()) {
				obj2 = iter.CurrentKey();
				walkObject(obj2);
				obj2 = iter.CurrentValue();
				walkObject(obj2);
			}
		}
		else if (cid == dart::kConstSetCid || cid == dart::kSetCid) {
			auto& set = dart::Set::Cast(obj);
			dart::Set::Iterator iter(set);
			auto& obj2 = dart::Object::Handle();
			while (iter.MoveNext()) {
				obj2 = iter.CurrentKey();
				walkObject(obj2);
			}
		}
		else if (obj.IsTypeArguments()) {
			typeDb->FindOrAdd(dart::TypeArguments::RawCast(obj.ptr()));
		}
		else if (obj.IsType()) {
			typeDb->FindOrAdd(dart::Type::RawCast(obj.ptr()));
		}
		else if (obj.IsTypeParameter()) {
			typeDb->FindOrAdd(dart::TypeParameter::RawCast(obj.ptr()));
		}
		else if (obj.IsFunctionType()) {
			typeDb->FindOrAdd(dart::FunctionType::RawCast(obj.ptr()));
		}
		else if (obj.IsFunction()) {
			const auto& func = dart::Function::Cast(obj);
			const auto ep_addr = func.entry_point() - base();
			addFunction(ep_addr, func);
		}
		else if (obj.IsClosure()) {
			const auto& closure = dart::Closure::Cast(obj);
			const auto ep_addr = closure.entry_point() - base();
			const auto& func = dart::Function::Handle(closure.function());
			addFunction(ep_addr, func);
		}
		return;
	}

	ASSERT(obj.IsInstance());

	auto dartCls = classes[cid];
	ASSERT(dartCls);
	typeDb->FindOrAdd(*dartCls, dart::Instance::Cast(obj));

	const auto bitmap = dartCls->unboxed_fields_bitmap;
	auto offset = dart::Instance::NextFieldOffset();
	const auto ptr = dart::UntaggedObject::ToAddr(obj.ptr());
	// from InstanceDeserializationCluster::ReadFill() in app_snapshot.cc
	while (offset < dartCls->size) {
		if (bitmap.Get(offset / dart::kCompressedWordSize)) {
			// AOT uses native integer if it is less than 31 bits (compressed pointer)
			// integer (4/8 bytes) or double (8 bytes)
			if (dart::kCompressedWordSize == 4) {
				RELEASE_ASSERT(bitmap.Get((offset + dart::kCompressedWordSize) / dart::kCompressedWordSize));
			}
			const auto bits = dart::LoadUnaligned(reinterpret_cast<uint64_t*>(ptr + offset));
			// it is rare to find integer that larger than 0x1000_0000_0000_0000
			//   while double is very common because of exponent value
			// to know exact type (int or double), we have to check from register type in assembly
			if (bits == 0) {
				dartCls->AddField(offset, typeDb->Get(dart::kNumberCid));
			}
			else if (bits <= 0x1000000000000000 || bits >= 0xffffffffffff0000) {
				dartCls->AddField(offset, typeDb->Get(dart::kMintCid));
			}
			else {
				dartCls->AddField(offset, typeDb->Get(dart::kDoubleCid));
			}
			//std::cout << std::format("    offset_{:x} : int({:#x})\n", offset, bits);
			offset += dart::kCompressedWordSize * 2;
		}
		else {
			auto p = reinterpret_cast<dart::CompressedObjectPtr*>(ptr + offset);
			if (!p->IsHeapObject()) {
				// SMI. assume Mint but the value is small
				dartCls->AddField(offset, typeDb->Get(dart::kMintCid));
			}
			else {
				const auto objPtr2 = p->Decompress(heap_base());
				if (objPtr2.GetClassId() != dart::kNullCid) {
					if (offset == dartCls->TypeArgumentsOffset()) {
						ASSERT(objPtr2.GetClassId() == dart::kTypeArgumentsCid);
						typeDb->FindOrAdd(dart::TypeArguments::RawCast(objPtr2));
					}
					else {
						// compressed object ptr
						const auto fieldCid = objPtr2.GetClassId();
						const auto fieldCls = classes[fieldCid];
						if (fieldCls) {
							obj = objPtr2;
							dartCls->AddField(offset, typeDb->FindOrAdd(*fieldCls, dart::Instance::Cast(obj)));
							// walk this object recursively
							walkObject(obj);
						}
						else {
							//dart::kCallSiteDataCid;
						}
					}
				}
				else {
					dartCls->AddNullValue(offset);
				}
			}
			offset += dart::kCompressedWordSize;
		}
	}

}

void DartApp::loadFromObjectPool()
{
	const auto& pool = GetObjectPool();
	intptr_t num = pool.Length();

	auto& obj = dart::Object::Handle();

	for (intptr_t i = 0; i < num; i++) {
		const auto objType = pool.TypeAt(i);
		if (objType == dart::ObjectPool::EntryType::kTaggedObject) {
			obj = pool.ObjectAt(i);
			if (obj.IsField()) {
				const auto& field = dart::Field::Cast(obj);
				auto dartCls = GetClass(field.Owner().untag()->id());
				const auto existingField = std::ranges::find(dartCls->Fields(), field.ptr(), &DartField::Ptr);
				auto dartField = existingField != dartCls->Fields().end() ? *existingField : addField(field);
				if (dartField->IsStatic()) {
					ASSERT(!staticFields.contains(dartField->Offset()));
					staticFields[dartField->Offset()] = dartField;
				}
			}
			walkObject(obj);
		}
		else if (objType == dart::ObjectPool::EntryType::kImmediate) {
			// just immediate. no info
		}
		else if (objType == dart::ObjectPool::EntryType::kNativeFunction) {
			// normally, it is only used in internal library (can be ignored)
		}
		else {
			throw std::runtime_error("Unknown Object Pool entry type");
		}
	}
}
