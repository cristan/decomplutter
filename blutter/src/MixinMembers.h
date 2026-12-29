#pragma once
#include "ClassFields.h"
#include "DartCode.h"
#include "FunctionCode.h"
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// What dart/ writes in mixins instead of in the classes that the compiler made for a `with`, which have copies of the mixin's members.
struct MixinMembers {
	// What dart/ writes in a mixin besides the mixin's own members.
	struct Added {
		std::vector<DartCode> declarations;
		std::vector<DartFunction*> functions;
		// The other copies, with the same Dart as one of the functions or the mixin's own.
		std::vector<DartFunction*> equalFunctions;
	};
	std::unordered_map<const DartClass*, Added> addedToMixin;
	std::set<CalledMember> declaredMembers;
	// What dart/ leaves out of the classes made for a `with`.
	std::set<std::pair<const DartClass*, int32_t>> replacedFields;
	std::unordered_set<const DartFunction*> replacedFunctions;
};

// Also adds the addresses of equal copies, and comments about other ones, to the source of the copy that dart/ writes.
MixinMembers FindMixinMembers(const std::vector<DartClass*>& classes, const std::unordered_map<const DartClass*, std::vector<FieldDeclaration>>& fieldsOfClass,
	const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, DartTypeDb& typeDb, std::unordered_map<DartFunction*, DartFunctionSource>& dartSources);
