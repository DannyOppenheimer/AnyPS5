#include "prx/libSceAgcDriver/Unified/include/BuildNotes.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

bool names(const char* module) {
    return std::strstr(BuildNote::Text(), module) != nullptr;
}

}

int main() {
    const std::string empty = BuildNote::Text();
    Expect(LibcCrashHint_nid_no_patch() == BuildNote::Text(), "a crash report shows the notes");
    Expect(empty.size() < 1000u, "the notes fit the crash report's line");
    {
        const BuildNote first(0x866881277fbd8b1cull, true);
        Expect(names(":866881277fbd8b1c+"), "a build with merged helpers is named");
        {
            const BuildNote second(0x12ull, false);
            Expect(names(":866881277fbd8b1c+") && names(":0000000000000012 "), "two builds are named side by side");
        }
        Expect(names(":866881277fbd8b1c+") && !names(":0000000000000012"), "a finished build leaves the note");
    }
    Expect(empty == BuildNote::Text(), "without a build nothing is left");
    {
        std::deque<BuildNote> many;
        for (std::uint64_t module = 1u; module <= 40u; ++module) many.emplace_back(module, false);
        Expect(names(":0000000000000001 ") && names(":0000000000000020") && !names(":0000000000000028"), "builds past the last slot go without a note");
    }
    Expect(empty == BuildNote::Text(), "all slots are free again");
    if (failures == 0) std::puts("unified build notes: all checks passed");
    return failures == 0 ? 0 : 1;
}
