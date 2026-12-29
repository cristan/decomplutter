#include "pch.h"
#include "DartField.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "Util.h"

DartField::DartField(const DartClass& cls_, dart::FieldPtr ptr_) : cls(cls_), type(nullptr), ptr(ptr_)
{
	ASSERT(!ptr_.IsRawNull());
	auto zone = dart::Thread::Current()->zone();
	const auto& field = dart::Field::Handle(ptr_);
	name = field.UserVisibleNameCString();
	// static field has no offset in object. it is offset of static list
	offset = (uint32_t)field.TargetOffset();
	is_static = field.is_static();
	is_late = field.is_late();
	is_final = field.is_final();
	is_const = field.is_const();
#ifndef NO_SHARED_FIELD_TABLE
	is_shared = field.is_shared();
#endif
	//field.is_covariant();

	typePtr = field.type();
	const auto& abType = dart::AbstractType::Handle(typePtr);
	dart::ZoneTextBuffer buffer(zone);
	abType.PrintName(dart::Object::kScrubbedName, &buffer);
	typeName = buffer.buffer();
}

DartField::DartField(const DartClass& cls, uint32_t offset, DartAbstractType* type) :
	cls(cls), type(type), offset(offset), is_static(false), is_late(false), is_final(false), is_const(false)
{
}

DartField::DartField(const DartClass& cls, uint32_t offset, std::string name, std::string initialValue, bool holdsDouble) :
	cls(cls), type(nullptr), name(std::move(name)), initialValue(std::move(initialValue)), holdsDouble(holdsDouble), offset(offset), is_static(true), is_late(false), is_final(false), is_const(false)
{
}

void DartField::Print(std::ostream& of) const
{
	if (ptr == nullptr) {
		// use concrete type
		ASSERT(type);
		of << type->ToString();
		of << std::format(" field_{:x};", offset);
	}
	else {
		if (is_static)
			of << "static ";
		if (is_late)
			of << "late ";
		if (is_final)
			of << "final ";
		if (is_const)
			of << "const ";
		of << typeName << " " << name;
		of << std::format("; // offset: {:#x}", offset);
	}
}

std::string DartField::NameInOtherLibraries() const
{
	if (!name.starts_with('_') || cls.IsInternal())
		return name;
	return Util::FreePublicName(name, [&](const std::string& candidate) {
		for (const DartClass* dartCls = &cls; dartCls != nullptr; dartCls = dartCls->Parent())
			if (std::ranges::any_of(dartCls->Fields(), [&](const DartField* field) { return field->Name() == candidate; })
				|| std::ranges::any_of(dartCls->Functions(), [&](const DartFunction* fn) { return fn->Size() > 0 && (fn->Name() == candidate || fn->Name() == candidate + "="); }))
				return true;
		return false;
	});
}
