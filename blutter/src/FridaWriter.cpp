#include "pch.h"
#include "FridaWriter.h"
#include <fstream>
#include <filesystem>
#include "Util.h"
#include "DartDumper.h"
#include "StackParams.h"

#ifndef FRIDA_TEMPLATE_DIR
#define FRIDA_TEMPLATE_DIR "scripts"
#endif

#ifndef NO_CODE_ANALYSIS
// Returns such as `{registers:[["this","x1"],["arg0","x2","int"]],implicitName:"this",names:{},isDescribed:false,firstOnStack:2,stackCount:0}`.
static std::string argumentPlaces(DartFunction& fn)
{
	const auto& params = fn.GetAnalyzedData()->params;
	std::string registers;
	for (int i = 0; i < params.NumParam(); ++i) {
		const auto reg = params[i].paramReg;
		if (!reg.IsSet())
			continue;
		if (reg.IsDecimal()) {
			registers += std::format("[\"{}\",\"d{}\"],", params.ArgName(i), (int)reg - (int)A64::Register::V0);
			continue;
		}
		const auto isInt = fn.ArgumentsFromCallers().intEvidence[(int)reg].IsUnboxed();
		registers += std::format("[\"{}\",\"x{}\"{}],", params.ArgName(i), (int)reg, !isInt ? "" : *isInt ? ",\"int\"" : ",\"object\"");
	}
	std::string names;
	for (const auto& [number, name] : params.replacementNameOfArg)
		names += std::format("{}:\"{}\",", number, name);
	const int stackCount = registers.empty() ? params.stackParamCount : stackParameterCountFromReads(fn.GetAnalyzedData()->il_insns);
	return std::format("{{registers:[{}],implicitName:{},names:{{{}}},isDescribed:{},firstOnStack:{},stackCount:{}}}",
		registers, params.implicitParamName ? Util::Quote(*params.implicitParamName) : "null", names, ReadsArgumentsDescriptor(fn),
		params.firstStackParamIndex + params.stackParamCount - stackCount, stackCount);
}
#endif

static std::string fieldName(const DartClass& dartCls, int32_t offset)
{
	if (const auto* sourceField = dartCls.OwnSourceField(offset))
		return sourceField->name;
	const auto* field = dartCls.InstanceField(offset);
	return field != nullptr && field->Ptr() != nullptr ? field->Name() : std::format("field_{:x}", offset);
}

// Returns JavaScript such as `[8,"_name"],[16,"width","double"],`, with "raw" when it is unknown whether the field holds an int or a double.
static std::string fieldsOf(const DartClass& dartCls)
{
	std::string fields;
	const auto unboxedFields = dartCls.UnboxedFieldsBitmap();
	for (int32_t offset = dartCls.Parent()->Size(); offset < dartCls.Size(); offset += dart::kCompressedWordSize) {
		const bool isUnboxed = unboxedFields.Get(offset / dart::kCompressedWordSize);
		if (offset != dartCls.TypeArgumentsOffset()) {
			std::string typeOfNumber;
			if (isUnboxed) {
				const auto type = dartCls.TypeOfUnboxedField(offset);
				typeOfNumber = !type ? ",\"raw\"" : *type == DartClass::UnboxedType::Double ? ",\"double\"" : ",\"int\"";
			}
			fields += std::format("[{},{}{}],", offset, Util::Quote(fieldName(dartCls, offset)), typeOfNumber);
		}
		if (isUnboxed)
			offset += (int32_t)sizeof(int64_t) - dart::kCompressedWordSize;
	}
	return fields;
}

void FridaWriter::Create(const char* filename)
{
	std::filesystem::copy_file(FRIDA_TEMPLATE_DIR "/frida.template.js", filename, std::filesystem::copy_options::overwrite_existing);

	std::ofstream of(filename, std::ios_base::app);

	of << "const ClassIdTagPos = " << kUntaggedObjectClassIdTagPos << ";\n";
	of << std::format("const ClassIdTagMask = {:#x};\n", (1 << dart::UntaggedObject::kClassIdTagSize) - 1);

	of << "const NumPredefinedCids = " << dart::kNumPredefinedCids << ";\n";
	of << "const CidObject = " << dart::kInstanceCid << ";\n";
	of << "const CidNull = " << dart::kNullCid << ";\n";
	of << "const CidSmi = " << dart::kSmiCid << ";\n";
	of << "const CidMint = " << dart::kMintCid << ";\n";
	of << "const CidDouble = " << dart::kDoubleCid << ";\n";
	of << "const CidBool = " << dart::kBoolCid << ";\n";
	of << "const CidString = " << dart::kOneByteStringCid << ";\n";
	of << "const CidTwoByteString = " << dart::kTwoByteStringCid << ";\n";
	of << "const CidArray = " << dart::kArrayCid << ";\n";
	of << "const CidImmutableArray = " << dart::kImmutableArrayCid << ";\n";
	of << "const CidGrowableArray = " << dart::kGrowableObjectArrayCid << ";\n";
	of << "const CidSet = " << dart::kSetCid << ";\n";
	of << "const CidConstSet = " << dart::kConstSetCid << ";\n";
	of << "const CidMap = " << dart::kMapCid << ";\n";
	of << "const CidConstMap = " << dart::kConstMapCid << ";\n";
	of << "const CidClosure = " << dart::kClosureCid << ";\n";
	of << "const CidUint8Array = " << dart::kTypedDataUint8ArrayCid << ";\n";
	of << "const CidInt8Array = " << dart::kTypedDataInt8ArrayCid << ";\n";
	of << "const CidUint16Array = " << dart::kTypedDataUint16ArrayCid << ";\n";
	of << "const CidInt16Array = " << dart::kTypedDataInt16ArrayCid << ";\n";
	of << "const CidUint32Array = " << dart::kTypedDataUint32ArrayCid << ";\n";
	of << "const CidInt32Array = " << dart::kTypedDataInt32ArrayCid << ";\n";
	of << "const CidUint64Array = " << dart::kTypedDataUint64ArrayCid << ";\n";
	of << "const CidInt64Array = " << dart::kTypedDataInt64ArrayCid << ";\n";

	of << "const Classes = [\n";
	for (auto dartCls : app.classes) {
		if (!dartCls) {
			of << "null,\n";
			continue;
		}

		if (dartCls->Id() < dart::kNumPredefinedCids) {
			switch (dartCls->Id()) {
			case dart::kBoolCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"bool\",";
				// the bool in Dart use only 2 Immutable objects (true and false)
				//of << "tptr:" << (uint64_t)dart::Bool::True().ptr() - app.heap_base() << ",";
				//of << "fptr:" << (uint64_t)dart::Bool::False().ptr() - app.heap_base() << ",";
				// value_ offset in raw_object.h is inaccessible
				of << "valOffset:" << AOT_Instance_InstanceSize << "},\n";
				break;
			case dart::kMintCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"int\",";
				of << "valOffset:" << AOT_Mint_value_offset << "},\n";
				break;
			case dart::kDoubleCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"double\",";
				of << "valOffset:" << AOT_Double_value_offset << "},\n";
				break;
			case dart::kOneByteStringCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"String\",";
				of << "lenOffset:" << AOT_String_length_offset << ",";
				of << "dataOffset:" << AOT_OneByteString_data_offset << "},\n";
				break;
			case dart::kTwoByteStringCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"TwoByteString\",";
				of << "lenOffset:" << AOT_String_length_offset << ",";
				of << "dataOffset:" << AOT_TwoByteString_data_offset << "},\n";
				break;
			case dart::kArrayCid:
			case dart::kImmutableArrayCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"" << (dartCls->Id() == dart::kArrayCid ? "List" : "_ImmutableList") << "\",";
				//dart::Array::kBytesPerElement is same as a compressed pointer size
				of << "lenOffset:" << AOT_Array_length_offset << ",";
				of << "dataOffset:" << AOT_Array_data_offset << ",";
				of << "typeOffset:" << AOT_Array_type_arguments_offset << "},\n";
				break;
			case dart::kGrowableObjectArrayCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"GrowableList\",";
				of << "lenOffset:" << AOT_GrowableObjectArray_length_offset << ",";
				of << "dataOffset:" << AOT_GrowableObjectArray_data_offset << ",";
				of << "typeOffset:" << AOT_GrowableObjectArray_type_arguments_offset << "},\n";
				break;
			case dart::kSetCid:
			case dart::kConstSetCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"" << (dartCls->Id() == dart::kSetCid ? "Set" : "_ConstSet") << "\",";
				of << "usedOffset:" << AOT_LinkedHashBase_used_data_offset << ",";
				of << "delOffset:" << AOT_LinkedHashBase_deleted_keys_offset << ",";
				of << "dataOffset:" << AOT_LinkedHashBase_data_offset << ",";
				of << "typeOffset:" << AOT_LinkedHashBase_type_arguments_offset << "},\n";
				break;
			case dart::kMapCid:
			case dart::kConstMapCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"" << (dartCls->Id() == dart::kMapCid ? "Map" : "_ConstMap") << "\",";
				of << "usedOffset:" << AOT_LinkedHashBase_used_data_offset << ",";
				of << "delOffset:" << AOT_LinkedHashBase_deleted_keys_offset << ",";
				of << "dataOffset:" << AOT_LinkedHashBase_data_offset << ",";
				of << "typeOffset:" << AOT_LinkedHashBase_type_arguments_offset << "},\n";
				break;
			case dart::kClosureCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"Closure\",";
				of << "fnOffset:" << AOT_Closure_function_offset << ",";
#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
				// Dart 3.13 has no fixed Closure context offset (moved into elements[]);
				// the Frida template does not use contextOffset anyway
				of << "contextOffset:" << AOT_Closure_context_offset << ",";
#endif
				of << "epOffset:" << AOT_Closure_entry_point_offset << "},\n";
				break;
			case dart::kTypedDataUint8ArrayCid:
			case dart::kTypedDataUint16ArrayCid:
			case dart::kTypedDataUint32ArrayCid:
			case dart::kTypedDataUint64ArrayCid:
			case dart::kTypedDataInt8ArrayCid:
			case dart::kTypedDataInt16ArrayCid:
			case dart::kTypedDataInt32ArrayCid:
			case dart::kTypedDataInt64ArrayCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:" << Util::Quote(dartCls->Name()) << ",";
				of << "lenOffset:" << AOT_TypedDataBase_length_offset << ",";
				// current version name is "AOT_TypedData_payload_offset" but old version name is "AOT_TypedData_data_offset"
				// function from UntaggedTypedData is always same
				of << "dataOffset:" << dart::UntaggedTypedData::payload_offset() << "},\n";
				break;
			case dart::kInstanceCid:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:\"Object\"},\n";
				break;
			default:
				of << "{id:" << dartCls->Id() << ",";
				of << "name:" << Util::Quote(dartCls->Name()) << "},\n";
				break;
			}
		}
		else {
			of << "{";
			of << "id:" << dartCls->Id() << ",";
			of << "name:" << Util::Quote(dartCls->Name()) << ",";
			of << "sid:" << dartCls->Parent()->Id() << ",";
			of << "fields:[" << fieldsOf(*dartCls) << "]";
			of << "},\n";
		}
	}
	of << "];\n";
	of << "function GetFuncPtrMap(){\nreturn new Map([\n";
	for (auto lib : app.libs) {
		std::string lib_prefix = lib->GetName();
		for (auto cls : lib->classes) {
			std::string cls_prefix = cls->Name();
			for (auto dartFn : cls->Functions()) {
				if (app.IsAtTakenAddress(*dartFn))
					continue;
				const auto ep = dartFn->Address();
				auto name = DartDumper::getFunctionName4Ida(*dartFn, cls_prefix);
				of << "[" << std::format("{:#x}, \"{}_{}::{}_{:x}\"", ep, lib_prefix, cls_prefix, name.c_str(), ep) << "],\n";
			}
		}
	}
	of << "]);\n}\n";

	of << "const ArgumentPlaces = new Map([\n";
#ifndef NO_CODE_ANALYSIS
	for (auto* fn : app.AllFunctions())
		if (fn->GetAnalyzedData() != nullptr && !app.IsAtTakenAddress(*fn))
			of << std::format("[{:#x},{}],\n", fn->Address(), argumentPlaces(*fn));
#endif
	of << "]);\n";
}
