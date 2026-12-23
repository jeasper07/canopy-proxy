// Standalone check for Source/Items/Items.cpp.
//
// Build (from the repository root, after vcvars64.bat):
//   cl /EHsc /std:c++latest /utf-8 /ISource /ILibrary ^
//      /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /Fe:items_selftest.exe ^
//      tools\items_selftest.cpp Source\Items\Items.cpp Source\Logger\Logger.cpp
//
// Run:
//   set GROWTOPIA_ITEMS_DAT=C:\path\to\items.dat
//   items_selftest.exe
//
// Expected against a live v27 file: "Injected 16580 items", every known item
// name correct, and RESULT: PASS.

#include <cstdio>
#include <string>

#include "Items/Items.hpp"
#include "Logger/Logger.hpp"

int main() {
    FastLog::Logger::instance().start();

    const std::string message = InjectItems();
    std::printf("message: %s\n", message.c_str());
    std::printf("items  : %zu\n", items.size());

    struct Known { int id; const char* expected; };
    const Known known[] = {
        {242, "World Lock"},
        {1796, "Diamond Lock"},
        {7188, "Blue Gem Lock"},
        {7162, "Hour Glass"},
        {5706, "Small Seed Pack"},
    };

    int failures = 0;
    for (const Known& k : known) {
        const Items* found = nullptr;
        for (const Items& item : items) {
            if (item.id == k.id) { found = &item; break; }
        }
        if (!found) {
            std::printf("  [--] %-6d missing (expected %s)\n", k.id, k.expected);
            ++failures;
        } else {
            const bool ok = found->raw_name == k.expected;
            std::printf("  [%s] %-6d %s\n", ok ? "OK" : "??", k.id, found->raw_name.c_str());
            if (!ok) ++failures;
        }
    }

    if (!items.empty()) {
        std::printf("first  : %u=%s\n", items.front().id, items.front().raw_name.c_str());
        std::printf("last   : %u=%s\n", items.back().id, items.back().raw_name.c_str());
    }

    FastLog::Logger::instance().stop();

    const bool ok = failures == 0 && !items.empty();
    std::printf("RESULT : %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
