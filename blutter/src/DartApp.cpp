#include "pch.h"
#include "DartApp.h"
#include "ElfHelper.h"
#include "DartLoader.h"
#include "DartClassNames.h"
#include "DartLiterals.h"
#include "sdk_reader/DartSource.h"
PRAGMA_WARNING(push, 0)
#include <vm/field_table.h>
#include <vm/heap/safepoint.h>
PRAGMA_WARNING(pop)
#include "ObfuscatedNames.h"
#include <format>
#include <fstream>
#include <ranges>

DartApp::DartApp(const char* path) : ppool(NULL), nativeLib(0xdeadead)
{
	auto libInfo = ElfHelper::MapLibAppSo(path);
	lib_base = libInfo.lib;

	isolate = reinterpret_cast<dart::Isolate*>(DartLoader::Load(libInfo));

	heap_base_ = dart::Thread::Current()->heap_base();
	inScope = false;

	DartFnBase::SetLibBase(base());

	dartIntCid = 0;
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
		dartLib = const_cast<DartLibrary*>(dartCls->lib);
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

void DartApp::RestoreNames(const source::DartSource& source)
{
	restoredNames = RestoreObfuscatedNames(source);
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

#ifndef NO_CODE_ANALYSIS
	if (const auto* table = ig->dispatch_table())
		dispatchTable.Load(*table);
#endif

	// getting hidden functions from InstructionsTable are not compatible against old Dart version
	// find all Code object in heap is a work around for getting all functions
	findFunctionInHeap();

	loadFromObjectPool();

	loadFieldsFromHeap();

	addStaticFieldsWithoutFieldObject();

	linkParentFunctions();
	linkFunctionsThatShareCode();
	loadParameters(AllFunctions());

	loadCodeSizesFromInstructionsTable();
	findDirectCalls();
	dispatchTable.FindSelectorOffsets();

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
	moveClassesMadeForMixins();
}

// Puts a class that the compiler made for a `with` after its mixin, which declares its members.
void DartApp::moveClassesMadeForMixins()
{
	for (auto* dartCls : classes | std::views::reverse) {
		if (dartCls == nullptr || !dartCls->IsMadeForMixin() || dartCls->mixin->IsInternal())
			continue;
		std::erase(const_cast<DartLibrary*>(dartCls->lib)->classes, dartCls);
		auto* library = const_cast<DartLibrary*>(dartCls->mixin->lib);
		library->classes.insert(std::ranges::find(library->classes, dartCls->mixin) + 1, dartCls);
		dartCls->lib = library;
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
			staticFields.emplace(dartField->TablePlace(), dartField);
	}
}

void DartApp::LoadSourceClasses(const source::DartSource& source)
{
	sourceClasses = sourceClassesOf(source);
	for (auto* dartLib : libs)
		if (const auto* library = source.LibraryAt(dartLib->url))
			dartLib->sourceNames = library->names;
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
	const auto setClass = [&](SourceClass::Variable& variable, const std::string& library, const std::string& name) {
		variable.cls = FindClass(library, name);
		variable.isOfMissingClass = !name.empty() && !isObfuscated && classesNamed(library, name).empty();
	};
	for (auto& [libraryAndName, sourceClass] : sourceClasses) {
		const auto nameAndLibrary = [&](const std::string& type) {
			const auto library = sourceClass.libraryOfType.find(type.substr(0, type.find_first_of("<?")));
			const bool isClass = library != sourceClass.libraryOfType.end() && !library->second.empty() && type.find(" Function(") == std::string::npos;
			return isClass ? *library : std::pair<const std::string, std::string>{};
		};
		for (auto& field : sourceClass.fields) {
			const auto [name, library] = nameAndLibrary(field.type);
			setClass(field, library, name);
		}
		for (auto& method : std::views::values(sourceClass.methods)) {
			const auto [name, library] = nameAndLibrary(method.returnType);
			method.returnedClass = FindClass(library, name);
			for (auto& parameter : method.parameters)
				setClass(parameter, parameter.libraryOfClass, parameter.className);
		}
		for (auto& member : std::views::values(sourceClass.publicMembers))
			member.cls = FindClass(libraryAndName.first, member.className);
		for (auto& constant : std::views::values(sourceClass.publicConstants))
			constant.cls = FindClass(libraryAndName.first, constant.className);
		const auto* cls = FindClass(libraryAndName.first, libraryAndName.second);
		for (auto& factory : std::views::values(sourceClass.publicFactories))
			if (const auto* publicCls = FindClass(libraryAndName.first, factory.className); cls != nullptr && publicCls != nullptr && publicCls->NumTypeParameters() == cls->NumTypeParameters())
				factory.cls = publicCls;
	}
}

void DartApp::LoadInlinedMembers(const source::DartSource& source)
{
	using Part = InlinedMember::Part;
	const std::function<bool(Part&)> findClasses = [&](Part& part) {
		if (part.kind == Part::StaticField || part.kind == Part::Object) {
			const auto library = std::ranges::find(libs, part.member.libraryUrl, &DartLibrary::url);
			part.cls = !part.member.className.empty() ? FindClass(part.member.libraryUrl, part.member.className) : library != libs.end() ? (*library)->topClass : nullptr;
			if (part.cls == nullptr)
				return false;
		}
		return std::ranges::all_of(part.parts, findClasses);
	};
	const auto isOverriddenByApp = [&](const InlinedMember& member) {
		return std::ranges::any_of(classes, [&](const DartClass* dartCls) {
			if (dartCls == nullptr || dartCls->Source() != nullptr || std::ranges::none_of(dartCls->Functions(), [&](const auto* fn) { return fn->Name() == member.name; }))
				return false;
			const auto types = dartCls->TypesOfObjects();
			return std::ranges::find(types, member.cls) != types.end();
		});
	};
	std::unordered_set<std::string> functionNames;
	for (const auto* dartFn : AllFunctions())
		functionNames.insert(dartFn->Name());
	for (auto& member : inlinedMembersOf(source)) {
		const auto* privateCall = member.PrivateCall();
		if (privateCall != nullptr && !functionNames.contains(privateCall->member.name))
			continue;
		member.cls = FindClass(member.libraryUrl, member.className);
		if (!findClasses(member.object) || (member.cls == nullptr && !member.HasReceiver() && !member.className.empty()))
			continue;
		if (privateCall == nullptr && (member.cls == nullptr || (member.kind == InlinedMember::Kind::Constructor && member.cls->NumTypeParameters() != member.object.cls->NumTypeParameters())))
			continue;
		member.isOverriddenByApp = member.HasReceiver() && member.cls != nullptr && isOverriddenByApp(member);
		auto& members = privateCall != nullptr ? inlinedMembersOfPrivateFunction[privateCall->member.name] : inlinedMembersOfClass[member.object.cls];
		members.push_back(std::move(member));
	}
}

const std::vector<InlinedMember>& DartApp::InlinedMembersCreating(const DartClass& cls) const
{
	static const std::vector<InlinedMember> none;
	const auto members = inlinedMembersOfClass.find(&cls);
	return members != inlinedMembersOfClass.end() ? members->second : none;
}

const std::vector<InlinedMember>& DartApp::InlinedMembersCalling(const std::string& functionName) const
{
	static const std::vector<InlinedMember> none;
	const auto members = inlinedMembersOfPrivateFunction.find(functionName);
	return members != inlinedMembersOfPrivateFunction.end() ? members->second : none;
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

const DartClass& DartApp::ClassReturnedByCallersOf(const DartStub& stub) const
{
	const auto marker = stub.MarkerOfCallers();
	const auto* store = dart::IsolateGroup::Current()->object_store();
	const auto returned = marker == "async" ? store->future_class() : marker == "async*" ? store->stream_class() : store->iterable_class();
	return *GetClass(returned.untag()->id());
}

void DartApp::PickClassNames()
{
	pickClassNames(classes, libs, IsObfuscated());
}

void DartApp::PickPublicNamesOfFunctions()
{
	pickPublicNamesOfFunctions(libs, IsObfuscated());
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
					ASSERT(!staticFields.contains(dartField->TablePlace()));
					staticFields[dartField->TablePlace()] = dartField;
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
