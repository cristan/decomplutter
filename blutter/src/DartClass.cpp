#include "pch.h"
#include "DartClass.h"
#include "DartClosures.h"
#include "DartLibrary.h"
#include "DartFunction.h"
#include "DartSignature.h"
#include "Util.h"
#include <algorithm>
#include <numeric>

DartClass::DartClass(const DartLibrary& lib_, const dart::Class& cls) :
	lib(&lib_), unboxed_fields_bitmap(0), superCls(nullptr), ptr(cls.ptr()), declarationType(nullptr), type(CLASS), 
	num_type_arguments(0), num_type_parameters(0), mixin(nullptr), is_const_constructor(false), is_transformed_mixin(false)
{
	auto zone = dart::Thread::Current()->zone();

	ASSERT(cls.is_type_finalized());

	id = (uint32_t)cls.id();
	// empty string for top class (default is "::")
	if (!cls.IsTopLevel()) {
		// Note: Dart use "Object" as instance name because it is parent of all class
		name = cls.ScrubbedNameCString();
	}
	// Dart 3.11 and later have a library for these classes. In older apps that aren't obfuscated,
	// they are named after what they combine, like `_ScreenshotState&State&TickerProviderStateMixin`.
	combinesClasses = lib_.IsMixinDeduplication() || name.find('&') != std::string::npos;

	// host_instance_size() is allocated size from heap (need alignment)
	// we need only exact size to know the offset of subclass members
	size = (int32_t)cls.host_next_field_offset();
	type_argument_offset = (int32_t)cls.host_type_arguments_field_offset();

	// sizeof(UntaggedObject) == sizeof(uword);  // 32 or 64 bits depended on architecture
	// UntaggedObject.HeapSize() includes sizeof(UntaggedObject)

	if (cls.is_abstract())
		type = ABSTRACT;
	else if (cls.is_enum_class())
		type = ENUM;

	if (!cls.is_loaded() || id <= dart::kLastInternalOnlyCid) {
		// can assume the class is native type (also no parent class)
		// there is no info (except class name) for native type.
		return;
	}

	if (!dart::ClassTable::IsTopLevelCid(id)) {
		auto supClsPtr = cls.SuperClass();
		
		auto superCid = supClsPtr.untag()->id();
		if (superCid > 0 && (intptr_t)supClsPtr == (intptr_t)dart::Object::null())
			superCid = 0;
		if (superCid)
			superCls = (DartClass*)(intptr_t)superCid; // temporary save class id as pointer. it will be set correctly after all classes are loaded

		if (cls.is_const())
			is_const_constructor = true;
		// from "vm/class_finalizer.cc":"markImplemented()"
		// For a class used as an interface marks this class and all its superclasses implemented.
		// Note: mixin is a interface too
		// 
		// the class is auto generated from user class with mixin(s)
		// to find the real parent class (after "extends" keyword),
		//   we have to follow up the parent class until class has no mixin
		// the last usage class has no mixin
		// Note: the name of this class is prefixed with "_<child class name>&<extends>&<mixin>"
		is_transformed_mixin = cls.is_transformed_mixin_application();

		num_type_parameters = (uint32_t)cls.NumTypeParameters();
		num_type_arguments = (uint32_t)cls.NumTypeArguments();
		// parent class is needed to generete subvector type parameters of its parent, delay until superCls is set
	}
	// interfaces reference to other types. wait until all classes are loaded

	// where is nested class?
	{
		const auto& fields = dart::Array::Handle(zone, cls.fields());
		intptr_t num = fields.Length();
		for (intptr_t i = 0; i < num; i++) {
			auto fieldPtr = fields.At(i);
			AddField(fieldPtr);
		}
	}

	{
		const auto& funcs = dart::Array::Handle(zone, cls.functions());
		intptr_t num_funcs = funcs.Length();
		for (intptr_t i = 0; i < num_funcs; i++) {
			auto funcPtr = funcs.At(i);
			AddFunction(funcPtr);
		}
	}
}

DartClass::DartClass(const DartLibrary& lib)
	: lib(&lib), unboxed_fields_bitmap(0), id(0), superCls(nullptr), ptr(dart::Class::null()), declarationType(nullptr),
	name(""), type(CLASS), num_type_arguments(0), num_type_parameters(0), mixin(nullptr),
	type_argument_offset(0), size(0), is_const_constructor(false), is_transformed_mixin(false)
{
}

bool DartClass::IsTopClass() const
{
	return this == lib->topClass;
}

DartClass::~DartClass()
{
	for (auto field : fields) {
		delete field;
	}
	for (auto func : functions) {
		delete func;
	}
}

DartFunction* DartClass::AddFunction(const dart::ObjectPtr funcPtr)
{
	auto dartFn = new DartFunction(*this, dart::Function::RawCast(funcPtr));
	functions.push_back(dartFn);
	return dartFn;
}

DartFunction* DartClass::AddFunction(const dart::FunctionPtr namesake, const DartFunction& withSameCode, bool isNameCertain)
{
	auto dartFn = new DartFunction(*this, namesake, withSameCode, isNameCertain);
	functions.push_back(dartFn);
	return dartFn;
}

DartFunction* DartClass::AddFunction(const dart::Code& code)
{
	auto dartFn = new DartFunction(*this, code);
	functions.push_back(dartFn);
	return dartFn;
}

DartFunction* DartClass::AddFunction(uint64_t epOffset, uint64_t sz)
{
	auto dartFn = new DartFunction(*this, epOffset, sz);
	functions.push_back(dartFn);
	return dartFn;
}

DartField* DartClass::AddField(const dart::ObjectPtr fieldPtr)
{
	auto dartField = new DartField(*this, dart::Field::RawCast(fieldPtr));
	fields.push_back(dartField);
	return dartField;
}

DartField* DartClass::AddField(intptr_t offset, DartAbstractType* type)
{
	auto dartField = FindField(offset);
	if (dartField == nullptr) {
		dartField = new DartField(*this, (uint32_t)offset, type);
		fields.push_back(dartField);
	}
	dartField->AddValueType(type);
	return dartField;
}

const DartField* DartClass::InstanceField(int32_t offset) const
{
	const auto field = std::ranges::find_if(fields, [&](const DartField* field) { return !field->IsStatic() && (int32_t)field->Offset() == offset; });
	return field != fields.end() ? *field : nullptr;
}

std::optional<DartClass::UnboxedType> DartClass::TypeOfUnboxedField(int32_t offset) const
{
	const auto* sourceField = SourceField(offset);
	if (sourceField != nullptr && isDoubleInSource(sourceField->type))
		return UnboxedType::Double;
	if (sourceField != nullptr && (sourceField->type == "int" || sourceField->type == "int?"))
		return UnboxedType::Int;
	const auto& types = classDeclaringFieldAt(*this, offset).accessedTypesOfUnboxedField;
	const auto known = types.find(offset);
	return known != types.end() && known->second.size() == 1 ? std::optional(*known->second.begin()) : std::nullopt;
}

std::set<const DartClass*> DartClass::TypesStoredInField(int32_t offset) const
{
	const auto& classes = classDeclaringFieldAt(*this, offset).typesStoredInFields;
	const auto stored = classes.find(offset);
	return stored != classes.end() ? stored->second : std::set<const DartClass*>{};
}

int32_t DartClass::firstOwnFieldOffset() const
{
	return superCls != nullptr ? superCls->Size() : (int32_t)dart::Instance::NextFieldOffset();
}

bool DartClass::startsUnboxedField(int32_t offset) const
{
	const intptr_t fieldWord = offset / dart::kCompressedWordSize;
	intptr_t word = dart::Instance::NextFieldOffset() / dart::kCompressedWordSize;
	while (word < fieldWord)
		word += unboxed_fields_bitmap.Get(word) ? sizeof(int64_t) / dart::kCompressedWordSize : 1;
	return word == fieldWord && unboxed_fields_bitmap.Get(word);
}

bool DartClass::HoldsDroppedField(int32_t offset) const
{
	return offset >= firstOwnFieldOffset() && offset < size && offset != type_argument_offset && InstanceField(offset) == nullptr
		&& (!unboxed_fields_bitmap.Get(offset / dart::kCompressedWordSize) || startsUnboxedField(offset));
}

std::vector<int32_t> DartClass::DroppedFieldOffsets() const
{
	std::vector<int32_t> offsets;
	for (int32_t offset = firstOwnFieldOffset(); offset < size; offset += dart::kCompressedWordSize)
		if (HoldsDroppedField(offset))
			offsets.push_back(offset);
	return offsets;
}

void DartClass::SetSourceClass(const SourceClass& sourceCls)
{
	sourceClass = &sourceCls;
	offsetsOfSourceFields.assign(sourceCls.fields.size(), std::nullopt);
}

bool DartClass::mayBeSourceField(int32_t offset, const SourceClass::Variable& field) const
{
	const auto* known = InstanceField(offset);
	if (known != nullptr && known->Ptr() != nullptr)
		return known->Name() == field.name;
	if (startsUnboxedField(offset)) {
		static const std::set<std::string> typesOfNumbers{ "double", "int", "num", "Comparable", "Object" };
		return !field.holdsFunction && !field.isOfMissingClass && (field.cls == nullptr || typesOfNumbers.contains(field.cls->Name()));
	}
	const auto mayBeObjectOf = [&](const DartClass* valueClass) { return field.MayHoldObjectOf(*valueClass); };
	const auto mayHoldValueOfType = [&](const DartClass* type) { return field.MayHoldValueOf(*type); };
	const auto values = classesOfFieldValues.find(offset);
	return (values == classesOfFieldValues.end() || std::ranges::all_of(values->second, mayBeObjectOf)) && std::ranges::all_of(TypesStoredInField(offset), mayHoldValueOfType);
}

void DartClass::FindSourceFields()
{
	if (sourceClass == nullptr)
		return;
	const auto& sourceFields = sourceClass->fields;
	std::vector<int32_t> offsets;
	for (int32_t offset = firstOwnFieldOffset(); offset < size; offset += dart::kCompressedWordSize)
		if (offset != type_argument_offset && (!unboxed_fields_bitmap.Get(offset / dart::kCompressedWordSize) || startsUnboxedField(offset)))
			offsets.push_back(offset);
	// The order stays the same, so a field is certain when the first and last source field that it can be are equal.
	std::vector<size_t> firstPossibleFields;
	for (size_t field = 0; field < sourceFields.size() && firstPossibleFields.size() < offsets.size(); ++field)
		if (mayBeSourceField(offsets[firstPossibleFields.size()], sourceFields[field]))
			firstPossibleFields.push_back(field);
	if (firstPossibleFields.size() < offsets.size())
		return;
	for (size_t field = sourceFields.size(); !offsets.empty();) {
		if (!mayBeSourceField(offsets.back(), sourceFields[--field]))
			continue;
		if (field == firstPossibleFields[offsets.size() - 1])
			offsetsOfSourceFields[field] = offsets.back();
		offsets.pop_back();
	}
}

bool DartClass::MayBeUnfoundSourceField(int32_t offset, const SourceClass::Variable& field) const
{
	return offset >= firstOwnFieldOffset() && offset < size && std::ranges::find(offsetsOfSourceFields, offset) == offsetsOfSourceFields.end() && mayBeSourceField(offset, field);
}

const SourceClass::Variable* DartClass::OwnSourceField(int32_t offset) const
{
	if (sourceClass == nullptr)
		return nullptr;
	if (const auto found = std::ranges::find(offsetsOfSourceFields, offset); found != offsetsOfSourceFields.end())
		return &sourceClass->fields[found - offsetsOfSourceFields.begin()];
	const auto* known = InstanceField(offset);
	const auto named = known != nullptr ? std::ranges::find(sourceClass->fields, known->Name(), &SourceClass::Variable::name) : sourceClass->fields.end();
	return named != sourceClass->fields.end() ? &*named : nullptr;
}

const SourceClass::Variable* DartClass::SourceField(int32_t offset) const
{
	for (const DartClass* cls = this; cls != nullptr; cls = cls->superCls)
		if (const auto* field = cls->OwnSourceField(offset))
			return field;
	return nullptr;
}

const DartClass* DartClass::DeclaredClassOfField(int32_t offset) const
{
	for (const DartClass* cls = this; cls != nullptr; cls = cls->superCls)
		if (const auto* field = cls->InstanceField(offset); field != nullptr && field->DeclaredClass() != nullptr)
			return field->DeclaredClass();
	const auto* field = SourceField(offset);
	return field != nullptr ? field->cls : nullptr;
}

const SourceClass::Method* DartClass::SourceMethod(const std::string& name) const
{
	if (sourceClass == nullptr)
		return nullptr;
	const auto method = sourceClass->methods.find(name);
	return method != sourceClass->methods.end() ? &method->second : nullptr;
}

std::optional<std::string> DartClass::DeclaredFieldName(int32_t offset) const
{
	if (type == ENUM)
		return std::nullopt;
	const auto* field = InstanceField(offset);
	if (field == nullptr && !HoldsDroppedField(offset))
		return std::nullopt;
	const auto fieldName = field != nullptr && field->Ptr() != nullptr ? field->Name() : std::format("field_{:x}", offset);
	return Util::IsDartIdentifier(fieldName) ? std::optional(fieldName) : std::nullopt;
}

std::optional<std::string> DartClass::FieldParameterName(int32_t offset) const
{
	for (const DartClass* cls = this; cls != nullptr; cls = cls->superCls)
		if (const auto fieldName = cls->DeclaredFieldName(offset))
			return fieldName->starts_with('_') ? std::nullopt : fieldName;
	return std::nullopt;
}

DartField* DartClass::FindField(intptr_t offset)
{
	auto it = std::find_if(fields.begin(), fields.end(), [offset](const DartField* field) { return field->Offset() == offset; });
	if (it == fields.end())
		return nullptr;
	return *it;
}

const std::string& DartClass::NameInLibrary(const DartLibrary* library) const
{
	if (library == lib || aliasName.empty())
		return name;
	if (name.starts_with('_') || (library != nullptr && std::ranges::find(library->classes, name, &DartClass::Name) != library->classes.end()))
		return aliasName;
	return name;
}

void DartClass::Rename(const std::string& newName)
{
	nameBeforeRenaming = name;
	for (auto* dartFn : functions)
		if (isNamedAfterItsClass(*dartFn))
			dartFn->name.replace(0, name.size(), newName);
	name = newName;
}

bool DartClass::IsInternal() const
{
	return lib->isInternal || (lib->IsMixinDeduplication() && mixin != nullptr && mixin->IsInternal());
}

const DartClass& DartClass::DeclaringClass() const
{
	return lib->IsMixinDeduplication() && IsInternal() ? *mixin : *this;
}

dart::TypeArgumentsPtr DartClass::TypeArgumentsOfObjects() const
{
	return dart::Class::Handle(ptr).GetDeclarationInstanceTypeArguments();
}

bool DartClass::IsMadeForMixin() const
{
	return mixin != nullptr && CombinesClasses();
}

DartClass* DartClass::ExtendedClass() const
{
	auto* superclass = superCls;
	while (superclass != nullptr && superclass->IsMadeForMixin())
		superclass = superclass->superCls;
	return superclass;
}

std::vector<const DartClass*> DartClass::TypesOfObjects() const
{
	std::vector<const DartClass*> types{ this };
	for (size_t i = 0; i < types.size(); ++i) {
		const auto* type = types[i];
		std::vector<const DartClass*> supertypes{ type->superCls, type->mixin };
		supertypes.insert(supertypes.end(), type->interfaces.begin(), type->interfaces.end());
		std::ranges::copy_if(supertypes, std::back_inserter(types), [&](const DartClass* supertype) { return supertype != nullptr && std::ranges::find(types, supertype) == types.end(); });
	}
	return types;
}

bool DartClass::IsSubclassOf(const DartClass& other) const
{
	for (const DartClass* cls = superCls; cls != nullptr; cls = cls->superCls)
		if (cls == &other)
			return true;
	return false;
}

const SourceClass::PublicFactory* DartClass::PublicFactoryFor(const std::string& constructorName) const
{
	if (sourceClass == nullptr)
		return nullptr;
	const auto factory = sourceClass->publicFactories.find(constructorName);
	return factory != sourceClass->publicFactories.end() && factory->second.cls != nullptr ? &factory->second : nullptr;
}

bool DartClass::IsSubtypeOf(const DartClass& type) const
{
	const auto types = TypesOfObjects();
	return std::ranges::find(types, &type) != types.end();
}

bool DartClass::HasOwnVersionOf(const DartFunction& method) const
{
	return this != &method.Class() && !method.Class().IsSubclassOf(*this) && std::ranges::any_of(functions, [&](const DartFunction* function) { return !isNonImplicitClosure(*function) && function->Name() == method.Name() && function->Address() != method.Address(); });
}

bool DartClass::HasOrInherits(const DartFunction& method) const
{
	const auto& declaring = method.Class();
	if (this == &declaring || IsSubclassOf(declaring))
		return true;
	// The app can have the method of a mixin under any of the classes that use the mixin.
	const auto* mixin = declaring.Mixin();
	for (const DartClass* cls = this; mixin != nullptr && cls != nullptr; cls = cls->superCls)
		if (cls == mixin || cls->Mixin() == mixin)
			return true;
	return false;
}

bool DartClass::MayRun(const DartFunction& method) const
{
	return HasOrInherits(method) || method.Class().IsSubclassOf(*this);
}

bool DartClass::ValuesOfTypeMayRun(const DartFunction& method) const
{
	return concreteSubtypes.empty() || std::ranges::any_of(concreteSubtypes, [&](const DartClass* cls) { return cls->MayRun(method); });
}

std::string DartClass::FullNameWithPackage() const
{
	return "[" + lib->url + "] " + name + typeVectorName;
}

void DartClass::PrintHead(std::ostream& of)
{
	if (superCls == NULL) {
		of << std::format("class {};\n", name.c_str());
		return;
	}

	std::string cls_prefix;
	if (type == DartClass::CLASS)
		cls_prefix = "class";
	else if (type == DartClass::ABSTRACT)
		cls_prefix = "abstract class";
	else if (type == DartClass::ENUM)
		cls_prefix = "enum";
	else
		cls_prefix = "maybe_class";

	of << cls_prefix << " ";

	of << name << typeVectorName;

	of << " extends " << superCls->name << parentTypeVectorName;;

	// if there is a mixin, the last one is mixin
	if (!interfaces.empty() || mixin) {
		of << "\n    ";
		if (!interfaces.empty()) {
			of << "implements ";
			of << std::accumulate(interfaces.begin() + 1, interfaces.end(), interfaces[0]->FullName(),
				[](std::string x, DartClass* y) {
					return x + ", " + y->FullName();
				}
			);
		}
		if (mixin) {
			of << " with " << mixin->FullName();
		}
	}
	
	of << "\n";
}
