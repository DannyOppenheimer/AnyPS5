#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_UPLOADSCATTER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_UPLOADSCATTER_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace AgcDriver::Graphics {
class Buffer;
}

namespace AgcDriver::Unified {

class UploadScatter {
public:
    struct Block {
        std::uint32_t source = 0;
        std::uint32_t words = 0;
        std::uint64_t target = 0;
    };

    static constexpr std::size_t BlockBytes = 1024u;
    static constexpr std::size_t LargestPiece = std::size_t{16} << 10u;
    static constexpr std::size_t ScratchBytes = std::size_t{16} << 20u;
    static constexpr std::uint32_t FewestBlocks = 8u;
    static constexpr std::uint32_t Masked = std::uint32_t{1} << 31u;
    static constexpr std::size_t BlockWords = BlockBytes / sizeof(std::uint32_t);
    static constexpr std::size_t MaskBytes = BlockWords / 8u;
    static constexpr std::size_t MaskedBytes = BlockBytes + MaskBytes;

    [[nodiscard]] static bool Fits(const FlatUpload& upload);
    [[nodiscard]] static std::uint32_t BlocksOf(const FlatUpload& upload);
    [[nodiscard]] static std::uint32_t BlocksOf(const MaskedUpload& upload);
    [[nodiscard]] static std::size_t TableOffset(std::size_t gathered);
    [[nodiscard]] static bool Holds(std::size_t gathered, std::uint32_t blocks);
    [[nodiscard]] static Block* Describe(Block* next, std::size_t source, const FlatUpload& upload);
    [[nodiscard]] static Block* Describe(Block* next, std::byte* gathered, std::size_t source, std::span<const MaskedUpload> uploads);
    static bool KeepNewest(std::vector<FlatUpload>& uploads);
    [[nodiscard]] static std::shared_ptr<UploadScatter> Make(const Graphics::Context& context);

    explicit UploadScatter(const Graphics::Context& context);
    ~UploadScatter();
    UploadScatter(const UploadScatter&) = delete;
    UploadScatter& operator=(const UploadScatter&) = delete;

    void Begin() { used = 0; }
    void Record(VkCommandBuffer commands, VkBuffer staging, VkDeviceSize offset, std::size_t gathered, std::uint32_t blocks);

private:
    void release() noexcept;

    const Graphics::Context context;
    std::unique_ptr<Graphics::Buffer> scratch;
    std::size_t used = 0;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

}

#endif
