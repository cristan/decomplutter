#pragma once
#include "DartCode.h"
#include <optional>
#include <string>
#include <vector>

class DartLibrary;

// The types after `extends` or `on`, after `with` and after `implements` in a class's header.
struct ClassHierarchy {
	std::vector<DartCode> superclasses;
	std::vector<DartCode> mixins;
	std::vector<DartCode> interfaces;
};

std::string classHeadComment(DartClass& dartCls);
bool hasSourceName(const DartClass& dartCls, bool isObfuscated);
bool isDeclaredInDartFolder(const DartClass& dartCls, bool isObfuscated);
// Returns whether dart/ has the class only as a comment.
// Its type parameters are numbered there: `X0` is the first of the class, `Y0` of a method.
bool isCommentedInDartFolder(const DartClass& dartCls, bool isObfuscated);
bool isWrittenInDartFolder(const DartFunction& dartFn, bool isObfuscated);
bool isNameableOutsideItsLibrary(const DartClass& dartCls, bool isObfuscated);
bool isNameableIn(const DartLibrary& library, const DartClass& named, bool isObfuscated);
ClassHierarchy classHierarchy(const DartClass& dartCls, DartTypeDb& typeDb);
std::optional<DartCode> dartClassHeader(DartClass& dartCls, DartTypeDb& typeDb, bool isMixin);
DartCode dartTypeAlias(DartClass& dartCls, DartTypeDb& typeDb);
std::optional<std::string> extensionHeader(const DartFunction& dartFn);
