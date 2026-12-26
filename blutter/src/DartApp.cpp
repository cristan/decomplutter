#include "pch.h"
#include "DartApp.h"
#include "ElfHelper.h"
#include "DartLoader.h"
#include "DartClassNames.h"
#include "DartClosures.h"
#include "DartLiterals.h"
PRAGMA_WARNING(push, 0)
#include <vm/field_table.h>
#include <vm/stub_code.h>
#include <vm/heap/safepoint.h>
PRAGMA_WARNING(pop)
#include "ObfuscatedNames.h"
#include <format>
#include <fstream>
#include <ranges>
#include <iostream>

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
	if (auto* known = FunctionStartingAt(addr))
		return known;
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

const DartClass* DartApp::ClassOfReturnType(const dart::Function& method) const
{
	if (method.IsImplicitGetterFunction()) {
		const auto& type = dart::AbstractType::Handle(dart::Field::Handle(method.accessor_field()).type());
		return type.IsType() ? classes.at(type.type_class_id()) : nullptr;
	}
	auto* fn = FunctionOf(method);
	if (fn == nullptr || fn->IsStub())
		return nullptr;
	const auto& sharing = fn->AsFunction()->CallableFunctionsWithItsCode();
	const auto own = std::ranges::find(sharing, method.ptr(), &DartFunction::Ptr);
	return own != sharing.end() ? (*own)->ClassOfReturnType() : nullptr;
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

std::string DartApp::ObfuscatedName(const std::string& restoredName) const
{
	const auto restored = std::ranges::find(restoredNames, restoredName, [](const auto& names) { return names.second; });
	return restored != restoredNames.end() ? restored->first : restoredName;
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

	linkParentFunctions();
	linkFunctionsThatShareCode();
	findOverridingClasses();
	loadParameters();

	loadCodeSizesFromInstructionsTable();
	findDirectCalls();

#ifndef NO_CODE_ANALYSIS
	if (const auto* table = ig->dispatch_table())
		dispatchTable.Load(*table);
#endif

	// there are instruction tables in vm isolate but their code are not called from Dart code (can be skipped)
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
	return dartCls != nullptr && !dartCls->IsAbstract();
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

const DartStub* DartApp::stubMostLike(const dart::Code& code) const
{
	const auto entry_point = code.EntryPoint();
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
	ASSERT(candidateStub);
	return candidateStub;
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
				const auto* candidateStub = stubMostLike(code);
				stubs[ep_offset] = new DartStub(code_ptr, candidateStub->kind, ep_offset, code.Size(), candidateStub->Name());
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
		if (func.kind() != dart::UntaggedFunction::kFfiTrampoline && func.IsDynamicFunction() && func.HasCode())
			dispatchTable.RegisterMethod(func);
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

void DartApp::linkParentFunctions()
{
	auto& parentFn = dart::Function::Handle();
	auto allFunctions = AllFunctions();
	for (size_t i = 0; i < allFunctions.size(); ++i) {
		auto* dartFn = allFunctions[i];
		if (dartFn->parent == nullptr)
			continue;
		parentFn = dart::FunctionPtr((intptr_t)dartFn->parent);
		dartFn->parent = nullptr;
		const auto ep_addr = parentFn.entry_point() - base();
		if (stubs.contains(ep_addr))
			continue;
		auto* parent = FunctionOf(parentFn);
		if (parent == nullptr) {
			parent = functions[ep_addr] = findOrAddClassOf(parentFn).AddFunction(parentFn.ptr());
			allFunctions.push_back(functions[ep_addr]);
		}
		if (parent != dartFn)
			dartFn->parent = parent->AsFunction();
	}
}

void DartApp::linkFunctionsThatShareCode()
{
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
}

void DartApp::findDirectCalls()
{
	constexpr uint32_t branchWithLink = 0x25;
	for (auto* dartFn : functions | std::views::values) {
		const auto* instructions = reinterpret_cast<const uint32_t*>(dartFn->MemAddress());
		for (int64_t i = 0; i < dartFn->Size() / 4; ++i)
			if (instructions[i] >> 26 == branchWithLink) {
				const int64_t offset = (int32_t)(instructions[i] << 6) >> 4;
				const auto calledAddr = dartFn->Address() + i * 4 + offset;
				if (const auto called = functions.find(calledAddr); called != functions.end()) {
					++called->second->directCallCount;
					dartFn->makesDirectCallOrCreatesObject = true;
				}
				else if (const auto stub = stubs.find(calledAddr); stub != stubs.end() && stub->second->kind == DartStub::AllocateUserObjectStub)
					dartFn->makesDirectCallOrCreatesObject = true;
			}
		for (auto* sharingFn : dartFn->callableFunctionsWithItsCode)
			sharingFn->makesDirectCallOrCreatesObject = dartFn->makesDirectCallOrCreatesObject;
	}
}

void DartApp::findOverridingClasses()
{
	for (const auto* dartCls : classes)
		for (const auto* cls = dartCls != nullptr ? dartCls->Parent() : nullptr; cls != nullptr; cls = cls->Parent())
			for (auto* method : cls->Functions())
				if (!method->IsStatic() && !isNonImplicitClosure(*method) && method->Kind() != DartFunction::CONSTRUCTOR && dartCls->HasOwnVersionOf(*method))
					method->overridingClasses.push_back(dartCls);
}

void DartApp::loadParameters()
{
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
	for (auto* topClass : topClasses)
		if (topClass != nullptr)
			if (const auto sourceClass = sourceClasses.find({ topClass->Library().url, "" }); sourceClass != sourceClasses.end())
				topClass->SetSourceClass(sourceClass->second);
	for (const auto* dartCls : classes) {
		if (dartCls == nullptr)
			continue;
		if (dartCls->mixin != nullptr)
			dartCls->mixin->isImplementedByOthers = true;
		for (auto* interface : dartCls->interfaces)
			for (; interface != nullptr && !dartCls->IsSubclassOf(*interface); interface = interface->superCls)
				interface->isImplementedByOthers = true;
	}
	const bool isObfuscated = IsObfuscated();
	for (auto& [libraryAndName, sourceClass] : sourceClasses) {
		const auto nameAndLibrary = [&](const std::string& type) {
			const auto library = sourceClass.libraryOfType.find(type.substr(0, type.find_first_of("<?")));
			const bool isClass = library != sourceClass.libraryOfType.end() && !library->second.empty() && type.find(" Function(") == std::string::npos;
			return isClass ? *library : std::pair<const std::string, std::string>{};
		};
		for (auto& field : sourceClass.fields) {
			const auto [name, library] = nameAndLibrary(field.type);
			field.cls = FindClass(library, name);
			field.isOfMissingClass = !name.empty() && !isObfuscated && classesNamed(library, name).empty();
		}
		for (auto& method : std::views::values(sourceClass.methods)) {
			const auto [name, library] = nameAndLibrary(method.returnType);
			method.returnedClass = FindClass(library, name);
		}
		for (auto& member : std::views::values(sourceClass.publicMembers))
			member.cls = FindClass(libraryAndName.first, member.className);
	}
}

void DartApp::LoadInlinedMembers(const std::filesystem::path& path)
{
	const std::function<bool(InlinedMember::Part&)> findClasses = [&](InlinedMember::Part& part) {
		if (part.kind != InlinedMember::Part::Argument && part.kind != InlinedMember::Part::Constant) {
			const auto library = std::ranges::find(libs, part.member.libraryUrl, &DartLibrary::url);
			part.cls = !part.member.className.empty() ? FindClass(part.member.libraryUrl, part.member.className) : library != libs.end() ? (*library)->topClass : nullptr;
			if (part.cls == nullptr)
				return false;
		}
		return std::ranges::all_of(part.parts, findClasses);
	};
	const auto isOverriddenByApp = [&](const InlinedMember& getter) {
		return std::ranges::any_of(classes, [&](const DartClass* dartCls) {
			if (dartCls == nullptr || dartCls->Source() != nullptr || std::ranges::none_of(dartCls->Functions(), [&](const auto* fn) { return fn->Name() == getter.name; }))
				return false;
			const auto types = dartCls->TypesOfObjects();
			return std::ranges::find(types, getter.cls) != types.end();
		});
	};
	for (auto& member : readInlinedMembers(path)) {
		member.cls = FindClass(member.libraryUrl, member.className);
		if (member.cls == nullptr || !findClasses(member.object) || (!member.isGetter && member.cls->NumTypeParameters() != member.object.cls->NumTypeParameters()))
			continue;
		member.isOverriddenByApp = member.isGetter && isOverriddenByApp(member);
		inlinedMembersOfClass[member.object.cls].push_back(std::move(member));
	}
}

const std::vector<InlinedMember>& DartApp::InlinedMembersCreating(const DartClass& cls) const
{
	static const std::vector<InlinedMember> none;
	const auto members = inlinedMembersOfClass.find(&cls);
	return members != inlinedMembersOfClass.end() ? members->second : none;
}

std::vector<const DartClass*> DartApp::classesNamed(const std::string& libraryUrl, const std::string& name) const
{
	std::vector<const DartClass*> classesOfLibrary;
	if (const auto found = classesWithName.find(name); found != classesWithName.end())
		std::ranges::copy_if(found->second, std::back_inserter(classesOfLibrary), [&](const DartClass* dartCls) { return dartCls->Library().url == libraryUrl; });
	return classesOfLibrary;
}

const DartClass* DartApp::FindClass(const std::string& libraryUrl, const std::string& name) const
{
	const auto found = classesNamed(libraryUrl, name);
	return found.size() == 1 ? found.front() : nullptr;
}

void DartApp::PickClassNames()
{
	pickClassNames(classes, libs, IsObfuscated());
}

// The obfuscator renames most library URLs to names without a scheme, like LocalSend's `AJk`.
// The library of recovered functions has none either.
bool DartApp::IsObfuscated() const
{
	return std::ranges::any_of(libs, [](const DartLibrary* dartLib) { return dartLib->ptr != nullptr && dartLib->url.find(':') == std::string::npos; });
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
		const auto& initialValue = dart::Object::Handle(initialValues.At(id));
		if (const auto literal = DartLiteral(initialValue))
			staticFields[offset] = new DartField(recoveredClass, offset, std::format("static_{:x}", offset), *literal, initialValue.IsDouble());
	}
}

DartField* DartApp::StaticFieldAt(uint32_t offset) const
{
	const auto field = staticFields.find(offset);
	return field != staticFields.end() ? field->second : nullptr;
}

DartFunction& DartApp::AddFunctionAt(uint64_t addr)
{
	const auto& functionAtAddress = *FunctionStartingAt(addr)->AsFunction();
	auto& dartFn = *recoveredLibrary().topClass->AddFunction(addr, functionAtAddress.Size());
	dartFn.argumentsFromCallers = functionAtAddress.argumentsFromCallers;
	if (functionAtAddress.Ptr() != dart::Function::null())
		dartFn.namedFunction = &functionAtAddress;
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
	dartCls->hasConstantObject = true;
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
			offset += dart::kCompressedWordSize * 2;
		}
		else {
			auto p = reinterpret_cast<dart::CompressedObjectPtr*>(ptr + offset);
			if (const auto* valueClass = classes[p->IsHeapObject() ? p->Decompress(heap_base()).GetClassId() : dart::kMintCid])
				dartCls->AddClassOfFieldValue((int32_t)offset, *valueClass);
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
