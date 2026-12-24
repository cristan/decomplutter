#pragma once
#include "DartCode.h"
#include <optional>
#include <string>
#include <vector>

class DartLibrary;

// The types after `extends` or `on`, after `with` and after `implements` in a class's header.
struct ClassHierarchy {
	std::optional<DartCode> superclass;
	std::vector<DartCode> mixins;
	std::vector<DartCode> interfaces;
};

std::string classHeadComment(DartClass& dartCls);
bool hasSourceName(const DartClass& dartCls, bool isObfuscated);
bool isNameableOutsideItsLibrary(const DartClass& dartCls, bool isObfuscated);
bool isNameableIn(const DartLibrary& library, const DartClass& named, bool isObfuscated);
ClassHierarchy classHierarchy(const DartClass& dartCls, DartTypeDb& typeDb, bool isObfuscated);
std::optional<DartCode> dartClassHeader(DartClass& dartCls, DartTypeDb& typeDb, bool isMixin, bool isObfuscated);
DartCode dartTypeAlias(DartClass& dartCls, DartTypeDb& typeDb);
std::optional<std::string> extensionHeader(const DartFunction& dartFn);
