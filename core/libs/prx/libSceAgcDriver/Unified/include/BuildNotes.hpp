#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_BUILDNOTES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_BUILDNOTES_HPP

#include <cstddef>
#include <cstdint>

namespace AgcDriver::Unified {

class BuildNote {
public:
    BuildNote(std::uint64_t module, bool merged);
    ~BuildNote();
    BuildNote(const BuildNote&) = delete;
    BuildNote& operator=(const BuildNote&) = delete;

    [[nodiscard]] static const char* Text();

private:
    std::size_t slot;
};

}

#endif
