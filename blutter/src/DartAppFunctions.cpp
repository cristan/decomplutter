#include "pch.h"
#include "DartApp.h"
#include "DartClosures.h"
PRAGMA_WARNING(push, 0)
#include <vm/stub_code.h>
PRAGMA_WARNING(pop)
#include <algorithm>
#include <format>
#include <iostream>
#include <ranges>
#include <span>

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
	all.insert(all.end(), mergedMembers.begin(), mergedMembers.end());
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

// Copies of one stub can load the same constant from different places in the object pool.
static uint32_t withoutPoolOffset(uint32_t instruction)
{
	// `ldr x?, [PP, #offset]`
	constexpr uint32_t offsetBits = 0xfff << 10;
	const bool loadsFromPool = (instruction & 0xffc00000) == 0xf9400000 && ((instruction >> 5) & 0x1f) == dart::PP;
	return loadsFromPool ? instruction & ~offsetBits : instruction;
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
			const std::span instructions((const uint32_t*)entry_point, stub_size / sizeof(uint32_t));
			size_t maxMatch = 0;
			for (auto stub : candidateStubs) {
				const auto matches = static_cast<size_t>(std::ranges::count_if(std::views::iota(size_t{ 0 }, instructions.size()), [&](size_t index) {
					return withoutPoolOffset(instructions[index]) == withoutPoolOffset(((const uint32_t*)stub->MemAddress())[index]);
				}));
				if (matches > maxMatch) {
					candidateStub = stub;
					maxMatch = matches;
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

	const auto restoredMethods = restoreLostMethods(funcPtrs);
	funcPtrs.insert(funcPtrs.end(), restoredMethods.begin(), restoredMethods.end());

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

std::vector<uint64_t> DartApp::directlyCalledAddrs(uint64_t callerAddr, int64_t callerSize) const
{
	constexpr uint32_t branchWithLink = 0x25;
	const auto* instructions = reinterpret_cast<const uint32_t*>(base() + callerAddr);
	std::vector<uint64_t> addrs;
	for (int64_t i = 0; i < callerSize / 4; ++i)
		if (instructions[i] >> 26 == branchWithLink) {
			const int64_t offset = (int32_t)(instructions[i] << 6) >> 4;
			addrs.push_back(callerAddr + i * 4 + offset);
		}
	return addrs;
}

void DartApp::findDirectCalls()
{
	for (auto* dartFn : functions | std::views::values) {
		for (const auto calledAddr : directlyCalledAddrs(dartFn->Address(), dartFn->Size()))
			if (const auto called = functions.find(calledAddr); called != functions.end()) {
				++called->second->directCallCount;
				dartFn->makesDirectCallOrCreatesObject = true;
			}
			else if (const auto stub = stubs.find(calledAddr); stub != stubs.end() && stub->second->kind == DartStub::AllocateUserObjectStub)
				dartFn->makesDirectCallOrCreatesObject = true;
		for (auto* sharingFn : dartFn->callableFunctionsWithItsCode)
			sharingFn->makesDirectCallOrCreatesObject = dartFn->makesDirectCallOrCreatesObject;
	}
}

void DartApp::FindOverridingClasses()
{
	for (const auto* dartCls : classes)
		for (const auto* cls = dartCls != nullptr ? dartCls->Parent() : nullptr; cls != nullptr; cls = cls->Parent())
			for (auto* method : cls->Functions())
				if (!method->IsStatic() && !isNonImplicitClosure(*method) && method->Kind() != DartFunction::CONSTRUCTOR && dartCls->HasOwnVersionOf(*method))
					method->overridingClasses.push_back(dartCls);
}

void DartApp::loadParameters(const std::vector<DartFunction*>& dartFunctions)
{
	// extract function parameters
	// Note: Signature is dropped in most function
	auto& func = dart::Function::Handle();
	for (auto* dartFn : dartFunctions) {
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

DartApp::InstructionsTableEntries DartApp::instructionsTableEntries() const
{
	auto store = dart::Isolate::Current()->group()->object_store();
	const auto& tables = dart::GrowableObjectArray::Handle(store->instructions_tables());
	InstructionsTableEntries entries;
	if (tables.IsNull())
		return entries;

	auto& table = dart::InstructionsTable::Handle();
	for (intptr_t i = 0; i < tables.Length(); i++) {
		table = dart::InstructionsTable::RawCast(tables.At(i));
		const auto rodata = table.rodata();
		for (uint32_t entryIndex = 0; entryIndex + 1 < rodata->length; entryIndex++) {
			const auto epOffset = table.EntryPointAt(entryIndex) - base();
			const auto size = (int64_t)(table.EntryPointAt(entryIndex + 1) - table.EntryPointAt(entryIndex));
			entries.sizeByEntryPoint[epOffset] = size;
			if (entryIndex < rodata->first_entry_with_code)
				entries.discardedEntries.emplace_back(epOffset, size);
		}
	}
	return entries;
}

void DartApp::loadCodeSizesFromInstructionsTable()
{
	auto [sizeByEntryPoint, discardedEntries] = instructionsTableEntries();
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

void DartApp::AddMergedMembers()
{
	for (const auto& merged : dispatchTable.MergedMembers()) {
		auto* dartFn = classes[merged.cls->Id()]->AddFunction(merged.namesake, *FunctionStartingAt(merged.addr)->AsFunction(), merged.isNameCertain);
		dispatchTable.AddSelectorOffset(*dartFn, merged.offset);
		mergedMembers.push_back(dartFn);
	}
	loadParameters(mergedMembers);
}

DartFunction& DartApp::AddFunctionAt(uint64_t addr)
{
	const auto& functionAtAddress = *FunctionStartingAt(addr)->AsFunction();
	auto& dartFn = *recoveredLibrary().topClass->AddFunction(addr, functionAtAddress.Size());
	dartFn.argumentsFromCallers = functionAtAddress.argumentsFromCallers;
	if (functionAtAddress.HasFunctionObject())
		dartFn.namedFunction = &functionAtAddress;
	return dartFn;
}
