#pragma once
#include "DartCode.h"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class DartApp;
class AnalyzedFnData;
class DartFnBase;
class DartLibrary;

bool isNonImplicitClosure(const DartFunction& dartFn);
DartFunction* codeOfTearOff(const DartApp& app, const dart::Function& tearOff);
std::vector<DartFunction*> closuresLoadedBy(const DartApp& app, const AnalyzedFnData& analyzed);
bool isMethodExtractor(const DartFunction& dartFn);
std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFunction*, std::string> numberedClosureNames(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure);
DartCode sourceWithClosures(DartFunction* dartFn, const DartLibrary& surroundingLibrary, const std::unordered_map<DartFunction*, DartFunctionSource>& sources,
	const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure,
	std::vector<DartFunction*> enclosing = {});
