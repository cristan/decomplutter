#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include "DartField.h"
#include "ProcessResults.h"
#include "SourceClasses.h"

class DartLibrary;
class DartFunction;

class DartClass;

struct ClassIdRange {
	int64_t firstId;
	int64_t lastId;
};

struct ClassesInIdRanges {
	// The types that an object has exactly when its class id is in one of the ranges, the most specific one first.
	std::vector<const DartClass*> types;
	// The only class in the ranges that objects can have, or null when there are none or several.
	const DartClass* onlyClass = nullptr;
};

class DartClass
{
public:
	enum ClassType {
		CLASS,    // [normal] class
		ABSTRACT, // abstract class
		ENUM,     // enum (parent class is _Enum)
	};
	explicit DartClass(const DartLibrary& lib, const dart::Class& cls);
	// for creating dummy class (only used for obfuscated app)
	explicit DartClass(const DartLibrary& lib);
	DartClass() = delete;
	DartClass(const DartClass&) = delete;
	DartClass(DartClass&&) = delete;
	DartClass& operator=(const DartClass&) = delete;
	~DartClass();

	DartFunction* AddFunction(const dart::ObjectPtr funcPtr);
	DartFunction* AddFunction(const dart::FunctionPtr namesake, const DartFunction& withSameCode, bool isNameCertain);
	DartFunction* AddFunction(const dart::Code& code);
	DartFunction* AddFunction(uint64_t epOffset, uint64_t sz);
	DartField* AddField(const dart::ObjectPtr fieldPtr);
	DartField* AddField(intptr_t offset, DartAbstractType* type);
	DartField* FindField(intptr_t offset);

	bool IsTopClass() const;
	void Rename(const std::string& newName);
	bool HasConstConstructor() const { return is_const_constructor; }
	bool HasConstantObject() const { return hasConstantObject; }
	uint32_t Id() const { return id; }
	const DartLibrary& Library() const { return *lib; }
	// Whether the Dart SDK or Flutter declares it or, for a class in dart:mixin_deduplication, its mixin.
	bool IsInternal() const;
	// Returns the mixin of the Dart SDK or Flutter that the compiler copied its functions from, or the class itself.
	const DartClass& DeclaringClass() const;
	dart::ClassPtr Ptr() const { return ptr; }
	bool IsAbstract() const { return type == ABSTRACT; }
	DartClass* Parent() const { return superCls; }
	// Returns the mixin of a class that the compiler made for a `with`, or of a `class A = B with C`, or null for other classes.
	const DartClass* Mixin() const { return mixin; }
	// Returns whether the compiler made the class for a `with`, or for an `on` with more than one type.
	bool CombinesClasses() const { return combinesClasses; }
	// Returns whether the compiler made the class for a `with`.
	bool IsMadeForMixin() const;
	// Returns the superclass, without the classes that the compiler made for a `with` in between.
	DartClass* ExtendedClass() const;
	// Returns the class and the classes that it extends, mixes in or implements, the nearest first.
	std::vector<const DartClass*> TypesOfObjects() const;
	const std::vector<DartClass*>& Interfaces() const { return interfaces; }

	DartType* DeclarationType() { return declarationType; }

	const std::string& Name() const { return name; }
	// The class's name in the app when dart/ gives it another one, otherwise empty.
	const std::string& NameBeforeRenaming() const { return nameBeforeRenaming; }
	// Returns the name that other libraries use: for a private class dart/ declares, that of the typedef dart/ declares for them.
	const std::string& NameInOtherLibraries() const { return aliasName.empty() ? name : aliasName; }
	void SetNameInOtherLibraries(const std::string& newName) { aliasName = newName; }
	std::string FullName() const { return name + typeVectorName; }
	std::string FullNameWithPackage() const;

	uint32_t NumTypeParameters() const { return num_type_parameters; }
	uint32_t FirstTypeParameterIndex() const { return num_type_arguments - num_type_parameters; }
	int32_t TypeArgumentsOffset() const { return type_argument_offset; }
	// Returns the type arguments that its objects hold, with those of superclasses first, such as `<List<E>, E>` for a `LabeledList<E> extends Labeled<List<E>>`.
	dart::TypeArgumentsPtr TypeArgumentsOfObjects() const;

	int32_t Size() const { return size; }
	dart::UnboxedFieldBitmap UnboxedFieldsBitmap() const { return unboxed_fields_bitmap; }

	std::vector<DartField*>& Fields() { return fields; }
	const std::vector<DartField*>& Fields() const { return fields; }
	const DartField* InstanceField(int32_t offset) const;
	void AddNullValue(intptr_t offset) { nullValueOffsets.insert((int32_t)offset); }
	// Returns whether a constant object of the class holds null at the offset.
	bool HasNullValue(int32_t offset) const { return nullValueOffsets.contains(offset); }
	const std::set<int32_t>& NullValueOffsets() const { return nullValueOffsets; }
	enum class UnboxedType { Int, Double };
	void AddUnboxedFieldAccess(int32_t offset, UnboxedType type) { classDeclaringFieldAt(*this, offset).accessedTypesOfUnboxedField[offset].insert(type); }
	// The type in the source, or else the one that all known uses of the field agree on, if any.
	std::optional<UnboxedType> TypeOfUnboxedField(int32_t offset) const;
	void AddClassOfFieldValue(int32_t offset, const DartClass& valueClass) { classDeclaringFieldAt(*this, offset).classesOfFieldValues[offset].insert(&valueClass); }
	void AddTypeStoredInField(int32_t offset, const DartClass& storedType) { classDeclaringFieldAt(*this, offset).typesStoredInFields[offset].insert(&storedType); }
	// Returns the types of the values that functions are seen to store in the field. It can hold values of other types too.
	std::set<const DartClass*> TypesStoredInField(int32_t offset) const;
	// Whether the class that declares the field is generic, so that the type of the field can differ per object.
	bool IsFieldOfGenericClass(int32_t offset) const { return classDeclaringFieldAt(*this, offset).num_type_parameters != 0; }
	// Returns whether a field whose Field object the compiler dropped is at the offset, such as field_8 and field_c of LocalSend's PersistenceService:
	// an offset in the part of its objects that the class adds, that holds an object other than the type arguments or starts an unboxed int or double,
	// and that no field blutter knows is at.
	bool HoldsDroppedField(int32_t offset) const;
	std::vector<int32_t> DroppedFieldOffsets() const;
	// Returns the name dart/ declares the instance field at the offset under, or nothing when it doesn't declare one in this class.
	std::optional<std::string> DeclaredFieldName(int32_t offset) const;
	// Returns the name of the constructor parameter that sets the field at the offset: the field's name in this class or the superclass that declares it.
	// Returns nothing for a private name, which a named parameter can't have before Dart 3.12.
	std::optional<std::string> FieldParameterName(int32_t offset) const;
	// The declaration in the source of Flutter or the Dart SDK, which is that of the mixin for a class such as `_ThemeData&Object&Diagnosticable`.
	const SourceClass* Source() const { return sourceClass; }
	void SetSourceClass(const SourceClass& sourceCls);
	// Finds the offsets of the fields in the source. Call it after adding everything that shows what the fields hold.
	void FindSourceFields();
	// The offset of each field in the source, or nothing when the compiler dropped it or its offset isn't certain.
	const std::vector<std::optional<int32_t>>& OffsetsOfSourceFields() const { return offsetsOfSourceFields; }
	// Whether the field at the offset isn't matched with one in the source, but may be the given one.
	bool MayBeUnfoundSourceField(int32_t offset, const SourceClass::Variable& field) const;
	const SourceClass::Variable* OwnSourceField(int32_t offset) const;
	// Includes the fields of superclasses.
	const SourceClass::Variable* SourceField(int32_t offset) const;
	const DartClass* DeclaredClassOfField(int32_t offset) const;
	const SourceClass::Method* SourceMethod(const std::string& name) const;
	// Such as `_ThemeData&Object&Diagnosticable`, whose constructors only call those of its superclass.
	bool IsMixinApplication() const { return is_transformed_mixin; }
	// Whether an object of the type can have its fields elsewhere, because a class that isn't a subclass implements it or mixes it in.
	bool IsImplementedByOthers() const { return isImplementedByOthers; }
	const SourceClass::PublicFactory* PublicFactoryFor(const std::string& constructorName) const;
	std::vector<DartFunction*>& Functions() { return functions; };
	const std::vector<DartFunction*>& Functions() const { return functions; };
	bool IsSubclassOf(const DartClass& other) const;
	// Also true for the class itself and for types that it mixes in or implements.
	bool IsSubtypeOf(const DartClass& type) const;
	bool HasOwnVersionOf(const DartFunction& method) const;
	bool HasOrInherits(const DartFunction& method) const;
	// Returns whether an object of the class or one of its subclasses can run the method.
	bool MayRun(const DartFunction& method) const;
	// Like MayRun, for a value declared as this type, so it includes classes that implement it.
	// True when no concrete class is known.
	bool ValuesOfTypeMayRun(const DartFunction& method) const;
	const std::vector<const DartClass*>& ConcreteSubtypes() const { return concreteSubtypes; }

	void PrintHead(std::ostream& of);

private:
	const DartLibrary* lib;
	dart::UnboxedFieldBitmap unboxed_fields_bitmap;
	uint32_t id; // class id
	//uint32_t superCid; // parent class id
	DartClass* superCls; // super class, initialized as NULL, set after all classes are loaded

	template <typename Class>
	static Class& classDeclaringFieldAt(Class& cls, int32_t offset) {
		return cls.superCls != nullptr && offset < cls.superCls->size ? classDeclaringFieldAt<Class>(*cls.superCls, offset) : cls;
	}
	int32_t firstOwnFieldOffset() const;
	bool startsUnboxedField(int32_t offset) const;
	bool mayBeSourceField(int32_t offset, const SourceClass::Variable& field) const;
	const dart::ClassPtr ptr;
	DartType* declarationType;
	std::string name;
	std::string nameBeforeRenaming;
	std::string aliasName;
	std::string typeVectorName; // <type parameters>
	std::string parentTypeVectorName; // <type parameters> of parent class for this class
	ClassType type;
	// The number of type arguments, including those of the parent class.
	uint32_t num_type_arguments;
	// The number of type parameters of this class itself.
	uint32_t num_type_parameters;
	std::vector<DartClass*> interfaces;
	DartClass* mixin;
	int32_t type_argument_offset;
	int32_t size;
	bool is_const_constructor;
	bool is_transformed_mixin;
	bool combinesClasses = false;
	bool hasConstantObject = false;
	std::vector<DartField*> fields;
	std::set<int32_t> nullValueOffsets;
	std::map<int32_t, std::set<UnboxedType>> accessedTypesOfUnboxedField;
	std::map<int32_t, std::set<const DartClass*>> typesStoredInFields;
	std::map<int32_t, std::set<const DartClass*>> classesOfFieldValues;
	const SourceClass* sourceClass = nullptr;
	std::vector<std::optional<int32_t>> offsetsOfSourceFields;
	bool isImplementedByOthers = false;
	// The classes that objects of the type can have, which is empty for types such as `dynamic`.
	std::vector<const DartClass*> concreteSubtypes;
	std::vector<DartFunction*> functions;
	MadeInFirstProcess madeInFirstProcess;

	friend class DartApp;
};

