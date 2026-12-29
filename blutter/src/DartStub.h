#pragma once
#include <optional>
#include <string>
#include <vector>
#include "DartClass.h"
#include "DartFnBase.h"
#include "DartTypes.h"
#include "Disassembler.h"
#include <vm/stub_code_list.h>

class DartStub : public DartFnBase
{
public:
	enum Kind : int32_t {
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
		// Dart 3.13: all stubs are consolidated into VM_STUB_CODE_LIST
		// (OBJECT_STORE_STUB_CODE_LIST is gone), so there is only one naming scheme
#define DO(name) name ## Stub,
		VM_STUB_CODE_LIST(DO)
#undef DO
#else
#define DO(member, name) name ## Stub,
		OBJECT_STORE_STUB_CODE_LIST(DO)
#undef DO
		BuildNonGenericMethodExtractorStub,
		BuildGenericMethodExtractorStub,
#define DO(name) name ## VMStub,
		VM_STUB_CODE_LIST(DO)
#undef DO
#endif
		SharedStub,
		AllocateUserObjectStub,
		TypeCheckStub,
	};

	DartStub(const dart::CodePtr ptr, Kind kind, uint64_t addr, int64_t size, std::string name) :
		DartFnBase(addr, size, std::move(name)), ptr(ptr), kind(kind) {}
	DartStub() = delete;
	DartStub(DartStub&&) = delete;
	DartStub& operator=(const DartStub&) = delete;
	virtual ~DartStub() {}

	virtual std::string FullName() const { return name + "Stub"; }
	virtual bool IsStub() const { return true; }
	bool KeepsRegisters() const {
		return name.find("WriteBarrier") != std::string::npos || name.find("SharedWith") != std::string::npos;
	}
	// Returns `async`, `async*` or `sync*` when only functions with that marker call the stub at their start, or an empty text.
	std::string MarkerOfCallers() const;
	bool ThrowsError() const { return name.find("ErrorSharedWith") != std::string::npos; }
	// Returns the general-purpose registers that the stub takes its arguments in, or nothing when they aren't known.
	virtual std::optional<std::vector<A64::Register>> ArgumentRegisters() const;
	bool TakesObjectIn(A64::Register reg) const;
	// Returns the class of the list that the stub creates, or kIllegalCid when it doesn't create one.
	intptr_t CreatedListClassId() const;

	// some stub might contain multiple of duplicated stubs
	// this functionality is needed only for DartStub (no subclasses)
	DartStub* Split(uint64_t another_ep_addr) {
		const auto updateSize = another_ep_addr - ep_addr;
		auto newStub = new DartStub(ptr, kind, another_ep_addr, size - updateSize, name);
		size = updateSize;
		return newStub;
	}

	const dart::CodePtr ptr;
	const Kind kind;
};

// only for non-predefined class
// these stubs just call AllocateObjectStub with their types
//   and call AllocateObjectParameterizedStub if there is a type parameter
class DartAllocateStub : public DartStub {
public:
	DartAllocateStub(const dart::CodePtr ptr, uint64_t addr, int64_t size, const DartClass& dartCls, bool isGeneric) :
		DartStub(ptr, AllocateUserObjectStub, addr, size, ""), dartCls(dartCls), isGeneric(isGeneric) {}
	DartAllocateStub() = delete;
	DartAllocateStub(const DartAllocateStub&) = delete;
	DartAllocateStub(DartAllocateStub&&) = delete;
	DartAllocateStub& operator=(const DartAllocateStub&) = delete;

	virtual std::string Name() const { return dartCls.Name(); }
	virtual std::string FullName() const { return "Allocate" + Name() + "Stub"; }
	virtual uint32_t ReturnType() const { return dartCls.Id(); }
	virtual std::optional<std::vector<A64::Register>> ArgumentRegisters() const {
		return isGeneric ? std::vector{ A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg } } : std::vector<A64::Register>{};
	}

private:
	const DartClass& dartCls;
	const bool isGeneric;
};

// TypeTestStub
class DartTypeStub : public DartStub {
public:
	DartTypeStub(const dart::CodePtr ptr, const uint64_t addr, int64_t size, const DartAbstractType& type) :
		DartStub(ptr, TypeCheckStub, addr, size, ""), type(type) {}
	DartTypeStub() = delete;
	DartTypeStub(const DartTypeStub&) = delete;
	DartTypeStub(DartTypeStub&&) = delete;
	DartTypeStub& operator=(const DartTypeStub&) = delete;

	virtual std::string Name() const { return type.ToString(); }
	virtual std::string FullName() const { return "IsType_" + Name() + "_Stub"; }
	virtual std::optional<std::vector<A64::Register>> ArgumentRegisters() const { return std::nullopt; }

private:
	const DartAbstractType& type;
};
