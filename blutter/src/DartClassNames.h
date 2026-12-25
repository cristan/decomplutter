#pragma once
#include <vector>

class DartClass;
class DartLibrary;

void pickClassNames(const std::vector<DartClass*>& classes, const std::vector<DartLibrary*>& libs, bool isObfuscated);
