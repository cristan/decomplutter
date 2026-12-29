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
// Returns the line that dart/ has above each function, such as `// 0x5c bytes at 0x77d944`.
std::string addressComment(const DartFunction& dartFn);
bool isMethodExtractor(const DartFunction& dartFn);
std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFunction*, std::string> numberedClosureNames(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures);
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure);
DartCode sourceWithClosures(const DartFunctionSource& source, const DartLibrary& surroundingLibrary, bool isFunctionExpression = false);
