#pragma once
#include "DispatchedMembers.h"
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

class DartApp;
class DartClass;

// Returns the text of dispatch_table.txt, which leads from a call such as `x.method_34bb()` to the functions it can run.
std::string DispatchTableText(const DartApp& app, const std::set<int64_t>& offsets, const std::map<int64_t, SdkMember>& sdkMemberAtOffset, const std::set<uint64_t>& writtenAddrs, const std::vector<const DartClass*>& classesWithoutWrittenId);
