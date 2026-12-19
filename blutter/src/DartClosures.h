#pragma once
#include "DartCode.h"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class DartFnBase;
class DartLibrary;

bool isNonImplicitClosure(const DartFunction& dartFn);
std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures);
DartCode sourceWithClosures(DartFunction* dartFn, const DartLibrary& surroundingLibrary, const std::unordered_map<DartFunction*, DartFunctionSource>& sources,
	const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures, std::vector<DartFunction*> enclosing = {});
