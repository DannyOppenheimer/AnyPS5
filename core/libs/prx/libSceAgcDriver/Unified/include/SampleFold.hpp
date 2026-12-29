#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SAMPLEFOLD_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SAMPLEFOLD_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include <cstdint>
#include <memory>
#include <span>

namespace AgcDriver::Unified {

class SampleFold {
public:
    struct Range {
        VkDeviceAddress counter = 0;
        VkDeviceAddress list = 0;
        std::uint32_t firstDump = 0;
        std::uint32_t dumps = 0;
        std::uint32_t firstSegment = 0;
        std::uint32_t lastSegment = 0;
    };

    static constexpr std::uint32_t DumpsEach = 64;
    static constexpr std::uint64_t SlotBytes = 8;
    static constexpr std::uint64_t SlotStride = 16;
    static constexpr std::uint64_t DumpReach = 15 * SlotStride + SlotBytes;

    [[nodiscard]] static bool SlotsApart(std::span<std::uint64_t> targets);
    [[nodiscard]] static std::unique_ptr<SampleFold> Make(const Graphics::Context& context);

    explicit SampleFold(const Graphics::Context& context);
    ~SampleFold();
    SampleFold(const SampleFold&) = delete;
    SampleFold& operator=(const SampleFold&) = delete;

    void Record(VkCommandBuffer commands, const Range& range) const;

private:
    void release() noexcept;

    const Graphics::Context context;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

}

#endif
