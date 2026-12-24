#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"
#include "DartExpression.h"
#include "DartLiterals.h"

#ifndef NO_CODE_ANALYSIS

// Returns the name of the enum value obj, the one String among the fields of dart:core's _Enum,
// which every enum class extends, or nothing when obj isn't an enum value.
static std::string enumValueName(DartApp& app, const dart::Object& obj, const DartClass& cls)
{
	const DartClass* enumCls = &cls;
	while (enumCls != nullptr && !(enumCls->Name() == "_Enum" && enumCls->Library().url == "dart:core"))
		enumCls = enumCls->Parent();
	if (enumCls == nullptr)
		return {};
	const auto ptr = dart::UntaggedObject::ToAddr(obj.ptr());
	const auto bitmap = enumCls->UnboxedFieldsBitmap();
	std::vector<std::string> strings;
	for (intptr_t offset = enumCls->Parent()->Size(); offset < enumCls->Size(); offset += dart::kCompressedWordSize) {
		if (bitmap.Get(offset / dart::kCompressedWordSize))
			continue;
		const auto p = reinterpret_cast<dart::CompressedObjectPtr*>(ptr + offset);
		if (!p->IsHeapObject())
			continue;
		const auto& field = dart::Object::Handle(p->Decompress(app.heap_base()));
		if (field.IsString())
			strings.push_back(field.ToCString());
	}
	return strings.size() == 1 ? strings[0] : std::string();
}

// Returns the type arguments of a const collection in Dart's syntax, such as `<String, String>`, and adds the classes they name,
// or nothing when a list has none, as an arguments descriptor in the object pool doesn't, or when one has no Dart syntax.
static std::optional<std::string> dartTypeArguments(DartApp& app, dart::TypeArgumentsPtr typeArgsPtr, std::set<const DartClass*>& namedClasses)
{
	const auto* typeArgs = app.TypeDb()->FindOrAdd(typeArgsPtr);
	if (typeArgs->Length() == 0)
		return std::nullopt;
	namedClasses.merge(typeArgs->NamedClasses());
	return typeArgs->ToDartSyntax(DartTypeScope{});
}

static std::string constantCommentText(DartApp& app, const dart::Object& obj);

// Returns obj in Dart's syntax when it is a string, number, bool, null or enum value that Dart can write,
// or a const list, map or set of such values or collections whose type arguments Dart can write too,
// like `const <String, String>{"Accept": "*/*"}`, and adds the classes it names to namedClasses.
// An element of a const collection leaves out const, as it is const already. Returns nothing otherwise.
// forComment lets a collection hold elements Dart can't write, as constantCommentText writes them,
// like LocalSend's `const <int, Color>{50: Color{field_8: 1.0, ...}, ...}`, which then isn't Dart.
static std::optional<std::string> dartConstant(DartApp& app, const dart::Object& obj, bool isElement, bool forComment, std::set<const DartClass*>& namedClasses)
{
	const std::string constKeyword = isElement ? "" : "const ";
	const auto elementText = [&](dart::ObjectPtr ptr) -> std::optional<std::string> {
		const auto& elementObject = dart::Object::Handle(ptr);
		return forComment ? constantCommentText(app, elementObject) : dartConstant(app, elementObject, true, false, namedClasses);
	};
	switch (obj.GetClassId()) {
	case dart::kSmiCid:
		return std::to_string(dart::Smi::Cast(obj).Value());
	case dart::kMintCid:
		return std::to_string(MintValue(dart::Mint::Cast(obj)));
	case dart::kDoubleCid: {
		bool grounded;
		auto text = renderDartDouble(dart::Double::Cast(obj).value(), grounded);
		return grounded ? std::optional<std::string>(text) : std::nullopt;
	}
	case dart::kBoolCid:
		return dart::Bool::Cast(obj).value() ? "true" : "false";
	case dart::kNullCid:
		return "null";
	case dart::kOneByteStringCid:
	case dart::kTwoByteStringCid: {
		const auto& str = dart::String::Cast(obj);
		for (intptr_t i = 0; i < str.Length(); ++i)
			if (str.CharAt(i) == 0)
				return std::nullopt;
		std::string text;
		return encodeDartString(str.ToCString(), text) ? std::optional<std::string>(text) : std::nullopt;
	}
	case dart::kImmutableArrayCid: {
		const auto& arr = dart::Array::Cast(obj);
		auto text = dartTypeArguments(app, arr.GetTypeArguments(), namedClasses);
		if (!text)
			return std::nullopt;
		*text = constKeyword + *text + "[";
		for (intptr_t i = 0; i < arr.Length(); i++) {
			const auto item = elementText(arr.At(i));
			if (!item)
				return std::nullopt;
			*text += (i == 0 ? "" : ", ") + *item;
		}
		return *text + "]";
	}
	case dart::kConstMapCid: {
		const auto& map = dart::Map::Cast(obj);
		auto text = dartTypeArguments(app, map.GetTypeArguments(), namedClasses);
		if (!text)
			return std::nullopt;
		*text = constKeyword + *text + "{";
		dart::Map::Iterator iter(map);
		for (bool first = true; iter.MoveNext(); first = false) {
			const auto key = elementText(iter.CurrentKey());
			const auto value = elementText(iter.CurrentValue());
			if (!key || !value)
				return std::nullopt;
			*text += (first ? "" : ", ") + *key + ": " + *value;
		}
		return *text + "}";
	}
	case dart::kConstSetCid: {
		const auto& set = dart::Set::Cast(obj);
		auto text = dartTypeArguments(app, set.GetTypeArguments(), namedClasses);
		if (!text)
			return std::nullopt;
		*text = constKeyword + *text + "{";
		dart::Set::Iterator iter(set);
		for (bool first = true; iter.MoveNext(); first = false) {
			const auto item = elementText(iter.CurrentKey());
			if (!item)
				return std::nullopt;
			*text += (first ? "" : ", ") + *item;
		}
		return *text + "}";
	}
	}
	if (!obj.IsInstance() || obj.GetClassId() < dart::kNumPredefinedCids)
		return std::nullopt;
	auto* cls = app.GetClass(obj.GetClassId());
	const auto name = enumValueName(app, obj, *cls);
	if (name.empty() || !Util::IsDartIdentifier(cls->Name()) || !Util::IsDartIdentifier(name))
		return std::nullopt;
	namedClasses.insert(cls);
	return cls->Name() + "." + name;
}

// Returns a constant object as its type and the values of its fields, like LocalSend's `EdgeInsets{field_8: 10.0, field_10: 20.0, field_18: 10.0, field_20: 20.0}`.
// A field is named by its name when the app kept it, otherwise after its offset, as dart/ names the fields it declares.
// An unboxed value is shown as an int when its bits are at most 0x1000_0000_0000_0000 or within 0x10000 of the top,
// and as a double otherwise, as DartApp types such fields, so 0.0 shows as 0.
// Another value is written as constantCommentText writes it.
static std::string constantObjectText(DartApp& app, const dart::Instance& obj, const DartClass& cls)
{
	const auto ptr = dart::UntaggedObject::ToAddr(obj.ptr());
	const auto bitmap = cls.UnboxedFieldsBitmap();
	std::string fieldsText;
	for (intptr_t offset = dart::Instance::NextFieldOffset(); offset < cls.Size(); offset += dart::kCompressedWordSize) {
		if (offset == cls.TypeArgumentsOffset())
			continue;
		const DartField* field = nullptr;
		for (const DartClass* owner = &cls; owner != nullptr && field == nullptr; owner = owner->Parent())
			field = const_cast<DartClass*>(owner)->FindField(offset);
		const auto name = field != nullptr && field->Ptr() != nullptr && Util::IsDartIdentifier(field->Name())
			? field->Name() : std::format("field_{:x}", offset);
		std::string value;
		if (bitmap.Get(offset / dart::kCompressedWordSize)) {
			const auto bits = *reinterpret_cast<uint64_t*>(ptr + offset);
			const bool isDouble = bits > 0x1000000000000000 && bits < 0xffffffffffff0000;
			bool grounded;
			value = isDouble ? renderDartDouble(std::bit_cast<double>(bits), grounded) : std::to_string((int64_t)bits);
			offset += dart::kCompressedWordSize;
		}
		else {
			const auto slot = reinterpret_cast<dart::CompressedObjectPtr*>(ptr + offset);
			const auto& fieldValue = dart::Object::Handle(slot->IsHeapObject() ? slot->Decompress(app.heap_base()) : slot->DecompressSmi());
			value = constantCommentText(app, fieldValue);
		}
		fieldsText += (fieldsText.empty() ? "" : ", ") + name + ": " + value;
	}
	return app.TypeDb()->FindOrAdd(const_cast<DartClass&>(cls), obj)->ToString() + "{" + fieldsText + "}";
}

// Returns a constant as a comment shows it: as dartConstant writes it for a comment when it can,
// a constant object as constantObjectText writes it, and anything else as the VM shows it.
static std::string constantCommentText(DartApp& app, const dart::Object& obj)
{
	std::set<const DartClass*> namedClasses;
	if (const auto text = dartConstant(app, obj, true, true, namedClasses))
		return *text;
	if (obj.IsInstance() && obj.GetClassId() >= dart::kNumPredefinedCids)
		return constantObjectText(app, dart::Instance::Cast(obj), *app.GetClass(obj.GetClassId()));
	return obj.ToCString();
}

static VarValue* getPoolObject(DartApp& app, intptr_t offset, A64::Register dstReg)
{
	intptr_t idx = dart::ObjectPool::IndexFromOffset(offset);
	auto& pool = app.GetObjectPool();
	auto objType = pool.TypeAt(idx);
	// see how the EntryType is handled from vm/object_service.cc - ObjectPool::PrintJSONImpl()
	if (objType == dart::ObjectPool::EntryType::kTaggedObject) {
		//val = (uintptr_t)pool.ObjectAt(idx);
		auto ptr = pool.ObjectAt(idx);
		// Smi is special case. Have to handle first
		if (!ptr.IsHeapObject()) {
			return new VarInteger(dart::RawSmiValue(dart::Smi::RawCast(ptr)), dart::kSmiCid);
		}

		// A type check loads the cache of its type testing stub, which the pool holds as null, into kSubtypeTestCacheReg.
		// The name of the value it checks, which no code loads, is in the next slot.
		if (ptr.IsRawNull()) {
			if (dstReg != A64::Register{ dart::TypeTestABI::kSubtypeTestCacheReg } || idx + 1 >= pool.Length()
				|| pool.TypeAt(idx + 1) != dart::ObjectPool::EntryType::kTaggedObject)
				return new VarNull();
			const auto& next = dart::Object::Handle(pool.ObjectAt(idx + 1));
			return next.IsString() ? new VarNull(next.ToCString()) : new VarNull();
		}

		auto& obj = dart::Object::Handle(ptr);
		if (obj.IsString()) {
			auto& str = dart::String::Cast(obj);
			bool truncated = false;
			for (intptr_t i = 0, n = str.Length(); i < n; ++i)
				if (str.CharAt(i) == 0) { truncated = true; break; }
			return new VarString(str.ToCString(), truncated);
		}

		// use TypedData or TypedDataBase ?
		if (obj.IsTypedData()) {
			//dart::kTypedDataInt32ArrayCid;
			//auto& data = dart::TypedData::Cast(obj);
			return new VarExpression(std::format("{}", obj.ToCString()));
		}

		switch (obj.GetClassId()) {
		case dart::kSmiCid:
			return new VarInteger(dart::Smi::Cast(obj).Value(), dart::kSmiCid);
		case dart::kMintCid:
			return new VarInteger(MintValue(dart::Mint::Cast(obj)), dart::kMintCid);
		case dart::kDoubleCid:
			return new VarDouble(dart::Double::Cast(obj).value());
		case dart::kBoolCid:
			return new VarBoolean(dart::Bool::Cast(obj).value());
		case dart::kNullCid:
			return new VarNull();
		case dart::kCodeCid: {
			const auto& code = dart::Code::Cast(obj);
			auto stub = app.GetFunction(code.EntryPoint() - app.base());
			ASSERT(stub);
			return new VarFunctionCode(*stub);
		}
		case dart::kFieldCid: {
			const auto& field = dart::Field::Cast(obj);
			auto dartCls = app.GetClass(field.Owner().untag()->id());
			auto dartField = dartCls->FindField(field.TargetOffset());
			ASSERT(dartField);
			return new VarField(*dartField);
		}
		case dart::kArrayCid:
		case dart::kImmutableArrayCid:
		case dart::kConstMapCid:
		case dart::kConstSetCid: {
			std::set<const DartClass*> namedClasses;
			if (const auto text = dartConstant(app, obj, false, false, namedClasses))
				return new VarConstant(*text, std::move(namedClasses));
			if (const auto comment = dartConstant(app, obj, false, true, namedClasses))
				return new VarExpression(*comment);
			if (obj.GetClassId() == dart::kArrayCid || obj.GetClassId() == dart::kImmutableArrayCid)
				return new VarArray(dart::Array::Cast(obj).ptr());
			return new VarExpression(std::format("{}", obj.ToCString()));
		}
		case dart::kFunctionCid:
			return new VarFunctionObject(app.FunctionOf(dart::Function::Cast(obj)), obj.ToCString());
		case dart::kClosureCid: {
			const auto& closure = dart::Closure::Cast(obj);
			const auto& function = dart::Function::Handle(closure.function());
			const auto& target = dart::Function::Handle(function.parent_function());
			const auto functionOf = [&](const dart::Function& func) -> DartFunction* {
				auto* fn = !func.IsNull() && func.HasCode() ? app.FunctionOf(func) : nullptr;
				return fn != nullptr && !fn->IsStub() && fn->AsFunction()->Ptr() == func.ptr() ? fn->AsFunction() : nullptr;
			};
			auto* declaration = functionOf(target);
			if (declaration == nullptr)
				declaration = functionOf(function);
			Consumed typesConsumed;
			const auto typeArguments = function.NumTypeParameters() == 0 || closure.delayed_type_arguments() == dart::Object::empty_type_arguments().ptr() ? ""
				: TypeArgumentsText(closure.delayed_type_arguments(), function.NumTypeParameters(), *app.TypeDb(), typesConsumed);
			return new VarClosure(typeArguments ? declaration : nullptr, typeArguments.value_or(""), std::move(typesConsumed.namedClasses), obj.ToCString());
		}
#ifdef HAS_RECORD_TYPE
		case dart::kRecordCid: {
			// temporary expression for Record object (need full object for analysis)
			//const auto& rec = dart::Record::Cast(obj);
			return new VarExpression(std::format("{}", obj.ToCString()));
		}
#endif
		case dart::kTypeParametersCid:
			throw std::runtime_error("Type parameter in Object Pool");
		case dart::kTypeCid:
			return new VarType(*app.TypeDb()->FindOrAdd(dart::Type::Cast(obj).ptr()));
#ifdef HAS_RECORD_TYPE
		case dart::kRecordTypeCid:
			return new VarRecordType(*app.TypeDb()->FindOrAdd(dart::RecordType::Cast(obj).ptr()));
#endif
		case dart::kTypeParameterCid:
			return new VarTypeParameter(*app.TypeDb()->FindOrAdd(dart::TypeParameter::Cast(obj).ptr()));
		case dart::kFunctionTypeCid:
			return new VarFunctionType(*app.TypeDb()->FindOrAdd(dart::FunctionType::Cast(obj).ptr()));
		case dart::kTypeArgumentsCid: {
			return new VarTypeArgument(*app.TypeDb()->FindOrAdd(dart::TypeArguments::Cast(obj).ptr()));
		}
		case dart::kSentinelCid:
			return new VarSentinel();
		case dart::kUnlinkedCallCid: {
			intptr_t idx = dart::ObjectPool::IndexFromOffset(offset + 8);
			ASSERT(pool.TypeAt(idx) == dart::ObjectPool::EntryType::kImmediate);
			auto imm = pool.RawValueAt(idx);
			auto dartFn = app.GetFunction(imm - app.base());
			return new VarUnlinkedCall(*dartFn->AsStub());
		}
		case dart::kSubtypeTestCacheCid:
			return new VarSubtypeTestCache();
		case dart::kInt32x4Cid:
		case dart::kFloat32x4Cid:
		case dart::kFloat64x2Cid:
			return new VarExpression(std::format("{}", obj.ToCString())); 
		case dart::kLibraryPrefixCid:
			// TODO: handle LibraryPrefix object
		case dart::kInstanceCid:
			return new VarInstance(app.GetClass(dart::kInstanceCid));
		}

		if (obj.IsInstance()) {
			auto dartCls = app.GetClass(obj.GetClassId());
			if (dartCls->Id() < dart::kNumPredefinedCids) {
				std::cerr << std::format("Unhandle predefined class {} ({})\n", dartCls->Name(), dartCls->Id());
			}
			auto enumName = enumValueName(app, obj, *dartCls);
			auto text = enumName.empty() ? constantObjectText(app, dart::Instance::Cast(obj), *dartCls) : std::string();
			return new VarInstance(dartCls, std::move(enumName), std::move(text), dart::Instance::Cast(obj).ptr());
		}

		throw std::runtime_error("unhandle object class in getPoolObject");
		//auto txt = std::format("XXX: {}", obj.ToCString());
		//return new VarExpression(txt);
	}
	else if (objType == dart::ObjectPool::EntryType::kImmediate) {
		auto imm = pool.RawValueAt(idx);
		if (dstReg.IsDecimal())
			return new VarDouble(*((double*)&imm));
		if (auto dartFn = app.FunctionStartingAt(imm - app.base())) {
			// A dynamic call loads the stub it calls first and the slot after it, an UnlinkedCall that names what it calls, as one pair.
			if (idx + 1 < pool.Length() && pool.TypeAt(idx + 1) == dart::ObjectPool::EntryType::kTaggedObject) {
				const auto& next = dart::Object::Handle(pool.ObjectAt(idx + 1));
				if (next.IsUnlinkedCall())
					return new VarFunctionCode(*dartFn, dart::String::Handle(dart::UnlinkedCall::Cast(next).target_name()).ToCString());
			}
			return new VarFunctionCode(*dartFn);
		}
		return new VarInteger(imm, VarValue::NativeInt);
	}
	else if (objType == dart::ObjectPool::EntryType::kNativeFunction) {
		// Native-function pool entries show up more often on recent Dart VMs.
		// Don't abort whole-file analysis; emit a placeholder expression instead.
		auto imm = pool.RawValueAt(idx);
		auto txt = std::format("NativeFunction_{:#x}", (uintptr_t)imm);
		return new VarExpression(txt);
	}
	else {
		throw std::runtime_error(std::format("unknown pool object type: {}", (int)objType).c_str());
	}
}

FunctionAnalyzer::ObjectPoolInstr FunctionAnalyzer::getObjectPoolInstruction(AsmIterator& insn)
{
	int64_t offset = 0;
	bool isWrite = false;
	A64::Register dstReg;
	InsnMarker marker(insn);
	if (insn.id() == ARM64_INS_LDR) {
		// PP offset less than 12 bits
		if (insn.ops(1).mem.base == CSREG_DART_PP && insn.ops(1).mem.index == ARM64_REG_INVALID) {
			offset = insn.ops(1).mem.disp;
			dstReg = A64::Register{ insn.ops(0).reg };
			++insn;
		}
	}
	else if (insn.id() == ARM64_INS_ADD) {
		// special case from ARM64 because true and false are loaded from NULL instead of Object Pool
		if (insn.ops(1).reg == CSREG_DART_NULL) {
			// In Assembler::LoadObjectHelper() of arm64 only. load true and false from null
			ASSERT(insn.ops(2).type == ARM64_OP_IMM);
			const auto offset = insn.ops(2).imm;
			bool val;
			if (offset == dart::kTrueOffsetFromNull) {
				val = true;
			}
			else if (offset == dart::kFalseOffsetFromNull) {
				val = false;
			}
			else {
				FATAL("add from NULL_REG");
			}
			auto b = new VarBoolean(val);
			setAsmTextDataBoolean(marker.Take(), val);
			dstReg = A64::Register{ insn.ops(0).reg };
			++insn;
			return ObjectPoolInstr{ dstReg, VarItem{ VarStorage::NewImmediate(), b } };
		}

		if (insn.ops(1).reg == CSREG_DART_PP && insn.ops(2).type == ARM64_OP_IMM && insn.ops(2).shift.type == ARM64_SFT_LSL && insn.ops(2).shift.value == 12) {
			auto base = insn.ops(2).imm << 12;
			auto offset_reg = insn.ops(0).reg;
			++insn;

			if (insn.id() == ARM64_INS_LDR) {
				INSN_ASSERT(insn.ops(1).mem.base == offset_reg);
				offset = base + insn.ops(1).mem.disp;
			}
			else if (insn.id() == ARM64_INS_LDP) {
				INSN_ASSERT(insn.ops(2).mem.base == offset_reg);
				offset = base + insn.ops(2).mem.disp;
			}
			else if (insn.id() == ARM64_INS_ADD) {
				// use when loading pair from object pool (local 2 entries)
				// see it for UnlinkedCall by the next entry is the jump address
				INSN_ASSERT(insn.ops(2).type == ARM64_OP_IMM);
				offset = base + insn.ops(2).imm;
			}
			else if (insn.id() == ARM64_INS_STR) {
				INSN_ASSERT(insn.ops(1).mem.base == offset_reg);
				offset = base + insn.ops(1).mem.disp;
				isWrite = true;
			}
			else {
				INSN_ASSERT(false);
			}
			dstReg = A64::Register{ insn.ops(0).reg };
			++insn;
		}
	}
	else if (insn.id() == ARM64_INS_MOV) {
		// more than 20 bits (never seen it)
		// MOV X5, #offset_low
		// MOVK X5, #offset_high LSL#16
		// LDR X6, [X27,X5]
		const auto offset_reg = insn.ops(0).reg;
		offset = insn.ops(1).imm;
		++insn;

		if (insn.id() == ARM64_INS_MOVK && insn.ops(0).reg == offset_reg &&
			insn.ops(1).type == ARM64_OP_IMM && insn.ops(1).shift.type == ARM64_SFT_LSL && insn.ops(1).shift.value == 16)
		{
			offset |= insn.ops(1).imm << 16;
			++insn;

			if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_PP && insn.ops(1).mem.index == offset_reg) {
				dstReg = A64::Register{ insn.ops(0).reg };
				++insn;
			}
			if (insn.id() == ARM64_INS_STR && insn.ops(1).mem.base == CSREG_DART_PP && insn.ops(1).mem.index == offset_reg) {
				dstReg = A64::Register{ insn.ops(0).reg };
				++insn;
				isWrite = true;
			}
		}
	}
	else if (insn.id() == ARM64_INS_STR) {
		// PP offset less than 12 bits (for store)
		if (insn.ops(1).mem.base == CSREG_DART_PP && insn.ops(1).mem.index == ARM64_REG_INVALID) {
			offset = insn.ops(1).mem.disp;
			dstReg = A64::Register{ insn.ops(0).reg };
			++insn;
			isWrite = true;
		}
	}

	if (!dstReg.IsSet()) {
		return ObjectPoolInstr{};
	}

	setAsmTextDataPool(marker.Take(), offset);
	auto val = getPoolObject(app, offset, dstReg);
	return ObjectPoolInstr{ dstReg, VarItem{VarStorage::NewPool((int)offset), val}, isWrite };
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processObjectPoolInstr(AsmIterator& insn)
{
	const auto ins0_addr = insn.address();
	auto objPoolInstr = getObjectPoolInstruction(insn);
	if (objPoolInstr.IsSet()) {
		if (objPoolInstr.isWrite) {
			return std::make_unique<StoreObjectPoolInstr>(insn.Wrap(ins0_addr), objPoolInstr.dstReg, objPoolInstr.item.storage.offset);
		}
		// TODO: load object might be start of Dart instruction, check next instruction
		return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), objPoolInstr.dstReg, std::move(objPoolInstr.item));
	}

	return nullptr;
}

std::unique_ptr<LoadValueInstr> FunctionAnalyzer::processLoadValueNoObjectPoolInstr(AsmIterator& insn)
{
	const auto ins0_addr = insn.address();

	int64_t imm = 0;
	A64::Register dstReg;
	const auto applyMovks = [&](arm64_reg reg) {
		while (insn.id() == ARM64_INS_MOVK && insn.ops(0).reg == reg) {
			const auto shift = insn.ops(1).shift.value;
			imm = (imm & ~(int64_t{ 0xffff } << shift)) | (insn.ops(1).imm << shift);
			++insn;
		}
	};
	// libcapstone5 use MOV instead of MOVZ
	if (insn.IsMovz()) {
		imm = insn.ops(1).imm;
		const auto tmpReg = insn.ops(0).reg;
		++insn;
		applyMovks(tmpReg);
		dstReg = tmpReg;
	}
	else if (insn.id() == ARM64_INS_MOV && insn.ops(1).reg == CSREG_DART_NULL) {
		auto item = VarItem{ VarStorage::Immediate, new VarNull() };
		const auto dstReg = A64::Register{ insn.ops(0).reg };
		++insn;
		return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), dstReg, std::move(item));
	}
	else if (isThreadLoad(insn, "empty_array")) {
		auto item = VarItem{ VarStorage::Immediate, new VarArray(dart::Object::empty_array().ptr()) };
		const auto dstReg = A64::Register{ insn.ops(0).reg };
		++insn;
		return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), dstReg, std::move(item));
	}
	else if (isThreadLoad(insn, "object_sentinel")) {
		auto item = VarItem{ VarStorage::Immediate, new VarSentinel() };
		const auto dstReg = A64::Register{ insn.ops(0).reg };
		++insn;
		return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), dstReg, std::move(item));
	}
	else if (insn.id() == ARM64_INS_ORR && insn.ops(1).reg == ARM64_REG_XZR && insn.ops(2).type == ARM64_OP_IMM) {
		imm = insn.ops(2).imm;
		dstReg = insn.ops(0).reg;
		++insn;
	}
	else if (insn.id() == ARM64_INS_MOVN) {
		imm = insn.ops(1).imm << insn.ops(1).shift.value;
		imm = ~imm;
		const auto tmpReg = insn.ops(0).reg;
		++insn;
		applyMovks(tmpReg);
		dstReg = tmpReg;
	}
	else if (insn.id() == ARM64_INS_EOR && insn.ops(0).reg == insn.ops(1).reg && insn.ops(0).reg == insn.ops(2).reg) {
		dstReg = insn.ops(0).reg;
		++insn;
		if (dstReg.IsDecimal()) {
			auto item = VarItem{ VarStorage::Immediate, new VarDouble{0} };
			return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), dstReg, std::move(item));
		}
	}
	else if (insn.id() == ARM64_INS_FMOV && insn.ops(1).type == ARM64_OP_FP) {
		auto item = VarItem{ VarStorage::Immediate, new VarDouble{insn.ops(1).fp} };
		const auto dstReg = A64::Register{ insn.ops(0).reg };
		++insn;
		return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), dstReg, std::move(item));
	}

	if (dstReg.IsSet()) {
		auto item = VarItem{ VarStorage::Immediate, new VarInteger{imm, VarValue::NativeInt} };
		return std::make_unique<LoadValueInstr>(insn.Wrap(ins0_addr), dstReg, std::move(item));
	}

	return nullptr;
}

std::unique_ptr<LoadValueInstr> FunctionAnalyzer::processLoadValueInstr(AsmIterator& insn)
{
	// load from object pool is also LoadValue
	auto il = processObjectPoolInstr(insn);
	if (il != nullptr) {
		if (il->Kind() != ILInstr::LoadValue)
			return nullptr;
		return std::unique_ptr<LoadValueInstr>((LoadValueInstr*)il.release());
	}

	return processLoadValueNoObjectPoolInstr(insn);
}

#endif // NO_CODE_ANALYSIS
