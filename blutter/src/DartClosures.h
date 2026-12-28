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
struct VarClosure;

bool isNonImplicitClosure(const DartFunction& dartFn);
DartFunction* codeOfTearOff(const DartApp& app, const dart::Function& tearOff);
VarClosure constantClosure(const DartApp& app, const dart::Closure& closure);
std::vector<DartFunction*> closuresLoadedBy(const DartApp& app, const AnalyzedFnData& analyzed);
bool isMethodExtractor(const DartFunction& dartFn);
std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFunction*, std::string> numberedClosureNames(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure);
DartCode sourceWithClosures(const DartFunctionSource& source, const DartLibrary& surroundingLibrary, std::unordered_map<const DartFunction*, const DartFunction*>* parents = nullptr, std::unordered_map<const DartFunction*, std::string>* declarations = nullptr, bool isFunctionExpression = false);
