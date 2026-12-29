#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

struct CensusDump {
    std::string directory;
    std::uint32_t count = 0;
};

const CensusDump& censusDump() {
    static const CensusDump dump = [] {
        CensusDump parsed;
        const char* count = std::getenv("APS5_RECODE_NAN_CENSUS_DUMP");
        const char* directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (count == nullptr || directory == nullptr) return parsed;
        parsed.count = static_cast<std::uint32_t>(std::strtoul(count, nullptr, 10));
        parsed.directory = directory;
        return parsed;
    }();
    return dump;
}

std::vector<std::string> takeCaptureEvents() {
    auto& events = captureEvents();
    std::lock_guard lock(events.mutex);
    return std::exchange(events.lines, {});
}

const std::vector<std::pair<std::uint32_t, std::uint32_t>>& censusSizes() {
    static const std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes = [] {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> parsed;
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_SIZE");
        while (value != nullptr && *value != 0) {
            char* end = nullptr;
            const auto width = static_cast<std::uint32_t>(std::strtoul(value, &end, 10));
            if (end == nullptr || *end != 0x78) break;
            const auto height = static_cast<std::uint32_t>(std::strtoul(end + 1, &end, 10));
            parsed.emplace_back(width, height);
            if (end == nullptr || *end != 0x2c) break;
            value = end + 1;
        }
        return parsed;
    }();
    return sizes;
}

std::uint32_t censusCrop() {
    static const std::uint32_t crop = [] {
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_CROP");
        return value == nullptr ? 0u : static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
    }();
    return crop;
}

inline void DrawRecorder::censusRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, bool read) {
    if (record == nullptr || record->key.samples > 1u) return;
    const auto& census = nanCensus();
    const auto now = TickClock::now();
    if (!censusSizes().empty() && std::ranges::find(censusSizes(), std::pair<std::uint32_t, std::uint32_t>{record->key.width, record->key.height}) == censusSizes().end()) return;
    if (now - censusClock < std::chrono::seconds(census.seconds) || censusDraws >= census.draws) return;
    if (!read && !censusWriters().empty() && !Downgrades::ListedHash(censusWriters(), program)) return;
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    if (vulkan != nullptr && vulkan->Compressed() && read && censusDraws < census.draws) {
        std::uint64_t nonzero = 0;
        std::uint64_t sampled = 0;
        std::array<std::uint64_t, 5> states{};
        for (std::uint64_t at = 0; at < record->key.bytes; at += PageBytes) states[std::min<std::size_t>(static_cast<std::size_t>(MemoryCore::Get().Pages().StateOf(record->key.address + at)), 4u)]++;
        if (const auto* view = static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(record->key.address, static_cast<std::size_t>(record->key.bytes))); view != nullptr && (view != reinterpret_cast<const std::byte*>(record->key.address) || GuestMemory::Accessible(view, static_cast<std::size_t>(record->key.bytes)))) {
            for (std::uint64_t at = 0; at < record->key.bytes; at += 64u, ++sampled) nonzero += view[at] != std::byte{0} ? 1u : 0u;
            if (const auto& dump = censusDump(); censusDraws % 40u == 0u && censusDraws / 40u < dump.count) {
                char name[160];
                std::snprintf(name, sizeof(name), "\\census%04u-guest-p%016llx-%llx-%ux%u-mips%u-format%u.raw", censusDraws, static_cast<unsigned long long>(program), static_cast<unsigned long long>(record->key.address), record->key.width, record->key.height, record->key.mips, record->key.format);
                const auto file = dump.directory + name;
                if (auto* out = std::fopen(file.c_str(), "wb")) {
                    std::fwrite(view, 1, static_cast<std::size_t>(record->key.bytes), out);
                    std::fclose(out);
                }
            }
        }
        std::fprintf(stderr, "[recode-nan-read] %u program %016llx reads compressed record 0x%llx+0x%llx %ux%u mips %u format %u: guest memory samples non-zero %llu of %llu, last written by %016llx%s, seeded %u mirror-stale %u, pages untracked %llu clean %llu dirty %llu gpu-owned %llu reserved %llu, changed coarse %d precise %d source %s stamp %llu serial %llu state %u\n", censusDraws++, static_cast<unsigned long long>(program), static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.mips, record->key.format, static_cast<unsigned long long>(nonzero), static_cast<unsigned long long>(sampled), static_cast<unsigned long long>(record->lastWriter), record->gpuNewer ? " (GPU-newer)" : "", record->seeded ? 1u : 0u, record->mirrorStale ? 1u : 0u, static_cast<unsigned long long>(states[0]), static_cast<unsigned long long>(states[1]), static_cast<unsigned long long>(states[2]), static_cast<unsigned long long>(states[3]), static_cast<unsigned long long>(states[4]), Events::Shared().ChangedSince(record->key.address, record->key.bytes, record->stamp, Images::OwnerOf(*record)) ? 1 : 0, Events::Shared().ChangedSincePrecise(record->key.address, record->key.bytes, record->stamp, Images::OwnerOf(*record)) ? 1 : 0, [&] { const char* source = Events::Shared().SourceWithoutOwner(record->key.address, record->key.bytes, record->stamp); return source != nullptr ? source : "none"; }(), static_cast<unsigned long long>(record->stamp), static_cast<unsigned long long>(Events::Shared().Serial()), static_cast<unsigned>(record->state));
        return;
    }
    if (vulkan == nullptr || vulkan->Compressed()) return;
    const auto format = vulkan->Format();
    if (format != VK_FORMAT_R16G16B16A16_SFLOAT && format != VK_FORMAT_R32G32B32A32_SFLOAT && format != VK_FORMAT_R32G32_SFLOAT && format != VK_FORMAT_R32_SFLOAT && format != VK_FORMAT_R16G16_SFLOAT && format != VK_FORMAT_R16_SFLOAT && format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && !read && censusDump().count == 0u && censusCrop() == 0u) return;
    const auto sequence = censusDraws++;
    const auto width = record->key.width;
    const auto height = record->key.height;
    const bool cropped = !read && censusCrop() != 0u && censusDump().count == 0u;
    const auto copyWidth = cropped ? std::min(width, censusCrop()) : width;
    const auto copyHeight = cropped ? std::min(height, censusCrop()) : height;
    const auto elementBytes = Graphics::BytesPerElement(vulkan->Resource().format);
    const bool volume = read && vulkan->Volume();
    const std::uint32_t layers = volume ? std::max(vulkan->Slices(0u), 1u) : read ? std::max(vulkan->Geometry().imageLayers, 1u) : 1u;
    const std::size_t layerBytes = static_cast<std::size_t>(copyWidth) * copyHeight * elementBytes;
    auto buffer = std::make_shared<Graphics::Buffer>(context, layerBytes * layers, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, volume ? 1u : layers};
    region.imageOffset = {static_cast<std::int32_t>((width - copyWidth) / 2u), static_cast<std::int32_t>((height - copyHeight) / 2u), 0};
    region.imageExtent = {copyWidth, copyHeight, volume ? layers : 1u};
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan->Image(), VK_IMAGE_LAYOUT_GENERAL, buffer->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    recorder.Keep(buffer);
    const auto address = record->key.address;
    const auto mips = record->key.mips;
    const double censusSeconds = std::chrono::duration<double>(now - censusClock).count();
    std::uint64_t guestNonzero = 0;
    if (read) {
        if (const auto* view = static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(address, static_cast<std::size_t>(record->key.bytes))); view != nullptr && view != reinterpret_cast<const std::byte*>(address)) {
            for (std::uint64_t at = 0; at < record->key.bytes; at += 64u) guestNonzero += view[at] != std::byte{0} ? 1u : 0u;
        }
    }
    const auto lastWriter = record->lastWriter;
    const bool gpuNewer = record->gpuNewer;
    const auto recordFormat = record->key.format;
    if (read) watchRecordEvent("census read", *record, program);
    std::string neighbours;
    if (read && lastWriter == 0u) {
        if (auto* table = Resolve::Surfaces(); table != nullptr) {
            std::uint32_t listed = 0;
            for (const auto& other : table->Overlapping(address, record->key.bytes)) {
                if (other.get() == record.get()) continue;
                if (listed++ == 6u) {
                    neighbours += " ...";
                    break;
                }
                char text[200];
                std::snprintf(text, sizeof(text), " [0x%llx+0x%llx %ux%u fmt %u tile %u state %u%s%s writer %016llx]", static_cast<unsigned long long>(other->key.address), static_cast<unsigned long long>(other->key.bytes), other->key.width, other->key.height, other->key.format, other->key.tileMode, static_cast<unsigned>(other->state), other->retired ? " retired" : "", other->gpuNewer ? " gpu-newer" : "", static_cast<unsigned long long>(other->lastWriter));
                neighbours += text;
            }
        }
        const auto* lastSource = Events::Shared().SourceWithoutOwner(address, record->key.bytes, 0u);
        char own[240];
        std::snprintf(own, sizeof(own), "; own tile %u seeded %u mirror-stale %u; memory last changed by owner %llu, ownerless source %s; overlapping", record->key.tileMode, record->seeded ? 1u : 0u, record->mirrorStale ? 1u : 0u, static_cast<unsigned long long>(Events::Shared().ChangedOwner(address, record->key.bytes, 0u)), lastSource != nullptr ? lastSource : "unknown");
        neighbours = own + (neighbours.empty() ? std::string(" none") : neighbours);
    }
    const auto recordBytes = record->key.bytes;
    recorder.OnComplete([buffer, sequence, program, address, width, height, mips, format, read, layers, layerBytes, guestNonzero, lastWriter, gpuNewer, recordFormat, neighbours, recordBytes, censusSeconds] {
        buffer->Invalidate();
        const auto bytes = buffer->Bytes();
        if (const auto& dump = censusDump(); sequence < dump.count) {
            char name[160];
            std::snprintf(name, sizeof(name), "\\census%04u-%s-p%016llx-record-%llx-L0-%ux%u-vk%u.raw", sequence, read ? "read" : "write", static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, static_cast<unsigned>(format));
            const auto file = dump.directory + name;
            if (auto* out = std::fopen(file.c_str(), "wb")) {
                std::fwrite(bytes.data(), 1, std::min(layerBytes, bytes.size()), out);
                std::fclose(out);
            } else {
                std::fprintf(stderr, "[recode-dump] cannot write %s\n", file.c_str());
            }
        }
        std::uint32_t filledLayers = 0;
        for (std::uint32_t layer = 0; layer < layers; ++layer) {
            const auto chunk = bytes.subspan(layer * layerBytes, std::min(layerBytes, bytes.size() - std::min(bytes.size(), layer * layerBytes)));
            if (std::ranges::any_of(chunk, [](std::byte value) { return value != std::byte{0}; })) ++filledLayers;
        }
        std::uint64_t bad = 0;
        std::uint64_t huge = 0;
        double sum = 0.0;
        std::uint64_t counted = 0;
        const bool floating = format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R32G32B32A32_SFLOAT || format == VK_FORMAT_R32G32_SFLOAT || format == VK_FORMAT_R32_SFLOAT || format == VK_FORMAT_R16G16_SFLOAT || format == VK_FORMAT_R16_SFLOAT || format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        if (!floating) {
            for (const auto value : bytes) sum += static_cast<double>(std::to_integer<std::uint8_t>(value));
            counted = bytes.size();
        } else if (format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
            for (std::size_t at = 0; at + 4u <= bytes.size(); at += 4u) {
                std::uint32_t word = 0;
                std::memcpy(&word, bytes.data() + at, 4u);
                if (((word >> 6u) & 0x1fu) == 0x1fu || ((word >> 17u) & 0x1fu) == 0x1fu || ((word >> 27u) & 0x1fu) == 0x1fu) {
                    ++bad;
                    continue;
                }
                if (((word >> 6u) & 0x1fu) == 0x1eu || ((word >> 17u) & 0x1fu) == 0x1eu || ((word >> 27u) & 0x1fu) == 0x1eu) ++huge;
                const auto unpacked = [](std::uint32_t exponent, std::uint32_t mantissa, double steps) { return exponent == 0u ? mantissa / steps * std::ldexp(1.0, -14) : (1.0 + mantissa / steps) * std::ldexp(1.0, static_cast<int>(exponent) - 15); };
                sum += unpacked((word >> 6u) & 0x1fu, word & 0x3fu, 64.0) + unpacked((word >> 17u) & 0x1fu, (word >> 11u) & 0x3fu, 64.0) + unpacked((word >> 27u) & 0x1fu, (word >> 22u) & 0x1fu, 32.0);
                counted += 3u;
            }
        } else if (format == VK_FORMAT_R32G32B32A32_SFLOAT || format == VK_FORMAT_R32G32_SFLOAT || format == VK_FORMAT_R32_SFLOAT) {
            for (std::size_t at = 0; at + 4u <= bytes.size(); at += 4u) {
                std::uint32_t word = 0;
                std::memcpy(&word, bytes.data() + at, 4u);
                if ((word & 0x7f800000u) == 0x7f800000u) ++bad;
                else {
                    if (((word >> 23u) & 0xffu) >= 142u) ++huge;
                    float value = 0.0f;
                    std::memcpy(&value, &word, 4u);
                    sum += std::fabs(static_cast<double>(value));
                    ++counted;
                }
            }
        } else {
            for (std::size_t at = 0; at + 2u <= bytes.size(); at += 2u) {
                std::uint16_t half = 0;
                std::memcpy(&half, bytes.data() + at, 2u);
                if ((half & 0x7c00u) == 0x7c00u) ++bad;
                else {
                    if ((half & 0x7c00u) == 0x7800u) ++huge;
                    const auto exponent = static_cast<int>((half >> 10u) & 0x1fu);
                    const auto mantissa = static_cast<double>(half & 0x3ffu);
                    sum += exponent == 0 ? mantissa * std::ldexp(1.0, -24) : (1.0 + mantissa / 1024.0) * std::ldexp(1.0, exponent - 15);
                    ++counted;
                }
            }
        }
        const double mean = counted == 0u ? 0.0 : sum / static_cast<double>(counted);
        if (read) std::fprintf(stderr, "[recode-nan-read] %u program %016llx reads record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768, mean %.4f", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, mips, static_cast<unsigned>(format), static_cast<unsigned long long>(bad), static_cast<unsigned long long>(huge), mean);
        if (read) std::fprintf(stderr, ", layers with content %u of %u, guest memory samples non-zero %llu, record format %u, last written by %s%016llx%s", filledLayers, layers, static_cast<unsigned long long>(guestNonzero), recordFormat, lastWriter == 0u ? "memory " : "", static_cast<unsigned long long>(lastWriter), gpuNewer ? " (GPU-newer)" : "");
        if (read && (bad != 0u || huge != 0u)) std::fputs(neighbours.c_str(), stderr);
        if (read && bad != 0u && lastWriter == 0u) watchCensusRange(address, recordBytes);
        if (read && (bad != 0u || (filledLayers == 0u && gpuNewer))) {}
        if (read) std::fprintf(stderr, ", at %.3f s", censusSeconds);
        if (read) std::fputc(10, stderr);
        else if (!censusSizes().empty()) {
            std::fprintf(stderr, "[recode-nan] %u program %016llx record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768, mean %.4f", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, mips, static_cast<unsigned>(format), static_cast<unsigned long long>(bad), static_cast<unsigned long long>(huge), mean);
            std::fprintf(stderr, ", content %s, record format %u, at %.3f s", filledLayers != 0u ? "yes" : "none", recordFormat, censusSeconds);
            std::fputc(10, stderr);
        } else if (bad != 0u || huge != 0u) std::fprintf(stderr, read ? "[recode-nan-read] %u program %016llx reads record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768\n" : "[recode-nan] %u program %016llx record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768\n", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, mips, static_cast<unsigned>(format), static_cast<unsigned long long>(bad), static_cast<unsigned long long>(huge));
    });
}

inline bool DrawRecorder::capturing() {
    const auto& capture = frameCapture();
    if (capture.ops == 0u || captureOp >= capture.ops || captureBytes >= capture.bytes) return false;
    if (!captureArmed && !capture.from.empty()) return false;
    const auto now = TickClock::now();
    if (now - censusClock < std::chrono::seconds(capture.seconds)) return false;
    if (captureManifest == nullptr) {
        captureStart = now;
        const auto file = capture.directory + "\\manifest.txt";
        captureManifest = std::fopen(file.c_str(), "w");
        if (captureManifest == nullptr) {
            std::fprintf(stderr, "[recode-capture] cannot write %s\n", file.c_str());
            captureOp = capture.ops;
            return false;
        }
        std::fprintf(stderr, "[recode-capture] capturing %u operations into %s\n", capture.ops, capture.directory.c_str());
    }
    return true;
}

inline std::string DrawRecorder::copyCaptured(const Context& context, Graphics::Recorder& recorder, Images::Surface& record, Images::VulkanSurface& vulkan, const std::string& name) {
    const auto& key = record.key;
    if (key.samples > 1u) return "multisampled";
    const auto& geometry = vulkan.Geometry();
    const auto elementBytes = Graphics::BytesPerElement(vulkan.Resource().format);
    const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(geometry.mips.size(), 1u));
    const bool volume = vulkan.Volume();
    const auto layers = volume ? 1u : std::max(geometry.imageLayers, 1u);
    std::vector<VkBufferImageCopy> regions;
    std::size_t total = 0;
    for (std::uint32_t level = 0; level < levels; ++level) {
        VkBufferImageCopy region{};
        region.bufferOffset = total;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, layers};
        region.imageExtent = {std::max(key.width >> level, 1u), std::max(key.height >> level, 1u), volume ? std::max(geometry.imageDepth >> level, 1u) : 1u};
        total += static_cast<std::size_t>(region.imageExtent.width) * region.imageExtent.height * region.imageExtent.depth * layers * elementBytes;
        regions.push_back(region);
    }
    capturedRecords[&record] = {record.stamp, record.imageStamp, record.lastWriter, name};
    captureBytes += total;
    auto buffer = std::make_shared<Graphics::Buffer>(context, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto commands = recorder.Commands();
    const bool optimal = vulkan.OptimalLayout();
    const VkImageLayout savedLayout = vulkan.CurrentLayout();
    const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    if (optimal) vulkan.EnsureLayout(commands, srcLayout);
    else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan.Image(), srcLayout, buffer->Handle(), static_cast<std::uint32_t>(regions.size()), regions.data());
    if (optimal) vulkan.EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : vulkan.DefaultLayout());
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    recorder.Keep(buffer);
    recorder.OnComplete([buffer, file = frameCapture().directory + "\\" + name] {
        auto* out = std::fopen(file.c_str(), "wb");
        if (out == nullptr) {
            std::fprintf(stderr, "[recode-capture] cannot write %s\n", file.c_str());
            return;
        }
        buffer->Invalidate();
        const auto bytes = buffer->Bytes();
        std::fwrite(bytes.data(), 1, bytes.size(), out);
        std::fclose(out);
    });
    char text[160];
    std::snprintf(text, sizeof(text), "file %s levels %u layers %u depth %u element %u bytes %zu", name.c_str(), levels, layers, volume ? geometry.imageDepth : 1u, static_cast<unsigned>(elementBytes), total);
    return text;
}

inline void DrawRecorder::captureRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, bool read) {
    if (!capturing()) return;
    const auto& key = record->key;
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    std::fprintf(captureManifest, "%s op %u program %016llx record 0x%llx+0x%llx %ux%u mips %u format %u tile %u dimension %u vk %u stamp %llu image-stamp %llu writer %016llx state %u%s%s%s%s", read ? "read" : "write", captureOp, static_cast<unsigned long long>(program), static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.mips, key.format, key.tileMode, key.dimension, vulkan != nullptr ? static_cast<unsigned>(vulkan->Format()) : 0u, static_cast<unsigned long long>(record->stamp), static_cast<unsigned long long>(record->imageStamp), static_cast<unsigned long long>(record->lastWriter), static_cast<unsigned>(record->state), record->gpuNewer ? " gpu-newer" : "", record->seeded ? " seeded" : "", record->retired ? " retired" : "", record->mirrorStale ? " mirror-stale" : "");
    if (vulkan == nullptr || vulkan->Compressed()) {
        std::fputs(vulkan == nullptr ? " file none (not a Vulkan surface)\n" : " file none (block-compressed)\n", captureManifest);
        return;
    }
    const auto run = std::ranges::find_if(captureRuns, [&](const CaptureRun& entry) { return entry.record.get() == record.get(); });
    if (!read) {
        if (run != captureRuns.end()) {
            run->op = captureOp;
            run->touched = true;
        } else {
            captureRuns.push_back(CaptureRun{record, captureOp, true});
        }
        std::fputs(" file run\n", captureManifest);
        return;
    }
    if (run != captureRuns.end()) {
        std::fprintf(captureManifest, " file run (written by op %u)\n", run->op);
        return;
    }
    if (const auto found = capturedRecords.find(record.get()); found != capturedRecords.end() && std::get<0>(found->second) == record->stamp && std::get<1>(found->second) == record->imageStamp && std::get<2>(found->second) == record->lastWriter) {
        std::fprintf(captureManifest, " file %s (unchanged)\n", std::get<3>(found->second).c_str());
        return;
    }
    char name[96];
    std::snprintf(name, sizeof(name), "op%05u-in-%llx.raw", captureOp, static_cast<unsigned long long>(key.address));
    std::fprintf(captureManifest, " %s\n", copyCaptured(context, recorder, *record, *vulkan, name).c_str());
}

inline void DrawRecorder::finishCaptureRuns(const Context& context, Graphics::Recorder& recorder, bool all) {
    for (auto run = captureRuns.begin(); run != captureRuns.end();) {
        if (!all && run->touched) {
            run->touched = false;
            ++run;
            continue;
        }
        auto& record = *run->record;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
        if (vulkan != nullptr) {
            char name[96];
            std::snprintf(name, sizeof(name), "op%05u-out-%llx.raw", run->op, static_cast<unsigned long long>(record.key.address));
            const auto text = copyCaptured(context, recorder, record, *vulkan, name);
            std::fprintf(captureManifest, "dump op %u record 0x%llx+0x%llx %ux%u mips %u format %u tile %u vk %u after op %u %s\n", run->op, static_cast<unsigned long long>(record.key.address), static_cast<unsigned long long>(record.key.bytes), record.key.width, record.key.height, record.key.mips, record.key.format, record.key.tileMode, static_cast<unsigned>(vulkan->Format()), captureOp, text.c_str());
        }
        run = captureRuns.erase(run);
    }
}

inline void DrawRecorder::captureDepthRun(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& next) {
    if (captureDepth != nullptr && captureDepth != next) {
        const auto& key = captureDepth->Key();
        const auto elementBytes = key.format == VK_FORMAT_D16_UNORM || key.format == VK_FORMAT_D16_UNORM_S8_UINT ? 2u : 4u;
        const auto total = static_cast<std::size_t>(key.width) * key.height * elementBytes;
        char name[96];
        std::snprintf(name, sizeof(name), "op%05u-depth-%llx.raw", captureDepthOp, static_cast<unsigned long long>(key.address));
        std::fprintf(captureManifest, "depth op %u record 0x%llx %ux%u vk %u stencil 0x%llx htile 0x%llx slice %u initialized %u after op %u file %s element %u bytes %zu\n", captureDepthOp, static_cast<unsigned long long>(key.address), key.width, key.height, static_cast<unsigned>(key.format), static_cast<unsigned long long>(key.stencilAddress), static_cast<unsigned long long>(key.htileAddress), key.slice, captureDepth->Initialized() ? 1u : 0u, captureOp, name, elementBytes, total);
        captureBytes += total;
        auto buffer = std::make_shared<Graphics::Buffer>(context, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto commands = recorder.Commands();
        const VkImageLayout savedLayout = captureDepth->CurrentLayout();
        const VkImageLayout srcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        captureDepth->EnsureLayout(commands, srcLayout);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
        region.imageExtent = {key.width, key.height, 1u};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, captureDepth->Image(), srcLayout, buffer->Handle(), 1, &region);
        captureDepth->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : captureDepth->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        recorder.Keep(captureDepth);
        recorder.OnComplete([buffer, file = frameCapture().directory + "\\" + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) return;
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        });
    }
    captureDepth = next != nullptr && next->Key().samples == 1u ? next : nullptr;
    if (next != nullptr) captureDepthOp = captureOp;
}

inline void DrawRecorder::captureOpEnd(const Context& context, Graphics::Recorder& recorder, const char* kind, const Resolve::ResolvedDraw& draw, std::uint64_t program, const std::array<std::uint32_t, 3>& groups) {
    auto depth = std::move(captureDrawDepth);
    captureDrawDepth.reset();
    const auto events = takeCaptureEvents();
    const auto& capture = frameCapture();
    if (!captureArmed && !capture.from.empty() && TickClock::now() - censusClock >= std::chrono::seconds(capture.seconds) && Downgrades::ListedHash(capture.from, program)) {
        captureArmed = true;
        return;
    }
    if (!capturing()) return;
    captureDepthRun(context, recorder, depth);
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(TickClock::now() - captureStart).count();
    for (const auto& event : events) std::fprintf(captureManifest, "loop before op %u %s\n", captureOp, event.c_str());
    std::fprintf(captureManifest, "op %u %s program %016llx stages %zu queue %u submission %llu at %.3f ms groups %ux%ux%u depth 0x%llx uses %zu:", captureOp, kind, static_cast<unsigned long long>(program), draw.stages.size(), static_cast<unsigned>(draw.operation.queue), static_cast<unsigned long long>(draw.operation.submission), static_cast<double>(elapsed) / 1000.0, groups[0], groups[1], groups[2], depth != nullptr ? static_cast<unsigned long long>(depth->Key().address) : 0ull, draw.uses.size());
    for (std::size_t index = 0; index < draw.uses.size() && index < 48u; ++index) std::fprintf(captureManifest, " %s0x%llx+0x%llx", draw.uses[index].write ? "w" : "r", static_cast<unsigned long long>(draw.uses[index].address), static_cast<unsigned long long>(draw.uses[index].size));
    std::fputc('\n', captureManifest);
    const bool last = captureOp + 1u >= capture.ops || captureBytes >= capture.bytes;
    finishCaptureRuns(context, recorder, last);
    if (last) captureDepthRun(context, recorder, nullptr);
    std::fflush(captureManifest);
    if (++captureOp >= capture.ops || captureBytes >= capture.bytes) std::fprintf(stderr, "[recode-capture] finished after %u operations, %llu MB of images\n", captureOp, static_cast<unsigned long long>(captureBytes >> 20));
}

inline void DrawRecorder::maybeDumpRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, std::uint32_t writtenLevel) {
    if (record == nullptr || record->key.samples > 1u) return;
    const auto& request = recordDumpRequest();
    if (record->key.width < request.width || record->key.mips <= 1u || (request.trace && record->key.width != request.width)) return;
    const auto now = TickClock::now();
    if (now - dumpClock < std::chrono::seconds(request.seconds)) return;
    std::string prefix;
    if (request.trace) {
        if (!request.program.empty()) {
            char hash[20];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(program));
            if (std::string_view(hash).rfind(request.program, 0) != 0) return;
        }
        if (traceAddress == 0u) traceAddress = record->key.address;
        if (record->key.address != traceAddress || traceDumps >= 40u) return;
        if (request.every > 1u && traceSeen++ % request.every != 0u) return;
        char tag[48];
        std::snprintf(tag, sizeof(tag), "trace%02u-p%016llx-", traceDumps++, static_cast<unsigned long long>(program));
        prefix = tag;
    } else if (dumpedRecords.size() >= 8u || dumpedRecords.contains(record->key.address)) {
        return;
    }
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    if (vulkan == nullptr || vulkan->Compressed()) {
        if (seen.insert("dump skipped").second) std::fprintf(stderr, "[recode-dump] record 0x%llx skipped: %s\n", static_cast<unsigned long long>(record->key.address), vulkan == nullptr ? "not a Vulkan surface" : "block-compressed format");
        return;
    }
    dumpedRecords.insert(record->key.address);
    const auto elementBytes = Graphics::BytesPerElement(vulkan->Resource().format);
    const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(vulkan->Geometry().mips.size(), 1u));
    const auto commands = recorder.Commands();
    const bool optimal = vulkan->OptimalLayout();
    const VkImageLayout savedLayout = vulkan->CurrentLayout();
    const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    if (optimal) vulkan->EnsureLayout(commands, srcLayout);
    else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (std::uint32_t level = 0; level < levels; ++level) {
        if (request.trace && level != writtenLevel) continue;
        const auto width = std::max(record->key.width >> level, 1u);
        const auto height = std::max(record->key.height >> level, 1u);
        const auto slices = vulkan->Volume() ? std::max(vulkan->Geometry().imageDepth >> level, 1u) : 1u;
        auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(width) * height * slices * elementBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, 1u};
        region.imageExtent = {width, height, slices};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan->Image(), srcLayout, buffer->Handle(), 1, &region);
        recorder.Keep(buffer);
        char name[192];
        std::snprintf(name, sizeof(name), "%srecord-%llx-L%u-%ux%u%s-vk%u.raw", prefix.c_str(), static_cast<unsigned long long>(record->key.address), level, width, height, slices > 1u ? ("x" + std::to_string(slices)).c_str() : "", static_cast<unsigned>(vulkan->Format()));
        recorder.OnComplete([buffer, file = request.directory + "\\" + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) {
                std::fprintf(stderr, "[recode-dump] cannot write %s\n", file.c_str());
                return;
            }
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
            std::fprintf(stderr, "[recode-dump] wrote %s (%zu bytes)\n", file.c_str(), bytes.size());
        });
        if (levels == 1u) break;
    }
    if (optimal) vulkan->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : vulkan->DefaultLayout());
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    std::fprintf(stderr, "[recode-dump] record 0x%llx %ux%u %u levels format %u written at %lld s\n", static_cast<unsigned long long>(record->key.address), record->key.width, record->key.height, levels, record->key.format, static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - dumpClock).count()));
}

inline void DrawRecorder::censusDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, std::uint64_t program) {
    if (record == nullptr || record->Key().samples > 1u) return;
    const auto& census = nanCensus();
    const auto now = TickClock::now();
    if (now - censusClock < std::chrono::seconds(census.seconds) || censusDraws >= census.draws || !Downgrades::ListedHash(censusWriters(), program)) return;
    const auto& key = record->Key();
    const auto sequence = censusDraws++;
    const auto side = std::min({key.width, key.height, std::max(censusCrop(), 1u)});
    const auto commands = recorder.Commands();
    const VkImageLayout savedLayout = record->CurrentLayout();
    const VkImageLayout srcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    record->EnsureLayout(commands, srcLayout);
    auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(side) * side * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
    region.imageOffset = {static_cast<std::int32_t>((key.width - side) / 2u), static_cast<std::int32_t>((key.height - side) / 2u), 0};
    region.imageExtent = {side, side, 1u};
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, record->Image(), srcLayout, buffer->Handle(), 1, &region);
    record->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : record->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    recorder.Keep(buffer);
    const double seconds = std::chrono::duration<double>(now - censusClock).count();
    recorder.OnComplete([buffer, sequence, program, address = key.address, width = key.width, height = key.height, initialized = record->Initialized(), seconds] {
        buffer->Invalidate();
        const auto bytes = buffer->Bytes();
        double sum = 0.0;
        float low = 0.0f;
        float high = 0.0f;
        std::uint64_t counted = 0;
        for (std::size_t at = 0; at + 4u <= bytes.size(); at += 4u, ++counted) {
            float value = 0.0f;
            std::memcpy(&value, bytes.data() + at, 4u);
            sum += value;
            low = counted == 0u ? value : std::min(low, value);
            high = counted == 0u ? value : std::max(high, value);
        }
        std::fprintf(stderr, "[recode-nan-depth] %u program %016llx depth record 0x%llx %ux%u initialized %d: mean %.6f min %.6f max %.6f, at %.3f s\n", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, initialized ? 1 : 0, counted == 0u ? 0.0 : sum / static_cast<double>(counted), static_cast<double>(low), static_cast<double>(high), seconds);
    });
}

inline void DrawRecorder::maybeDumpDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, std::uint64_t program) {
    if (record == nullptr || record->Key().samples > 1u) return;
    static const std::uint64_t wanted = [] {
        const char* value = std::getenv("APS5_RECODE_DUMP_DEPTH_BEFORE");
        return value == nullptr ? std::uint64_t{0} : static_cast<std::uint64_t>(std::strtoull(value, nullptr, 16));
    }();
    const auto& request = recordDumpRequest();
    if (wanted == 0 || program != wanted || request.directory.empty() || !record->Initialized()) return;
    if (TickClock::now() - dumpClock < std::chrono::seconds(request.seconds)) return;
    if (depthDumps >= 6u || depthSeen++ % std::max<std::uint32_t>(request.every, 1u) != 0u) return;
    const auto& key = record->Key();
    const auto commands = recorder.Commands();
    const VkImageLayout savedLayout = record->CurrentLayout();
    const VkImageLayout srcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    record->EnsureLayout(commands, srcLayout);
    auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(key.width) * key.height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
    region.imageExtent = {key.width, key.height, 1u};
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, record->Image(), srcLayout, buffer->Handle(), 1, &region);
    record->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : record->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    recorder.Keep(buffer);
    char name[192];
    std::snprintf(name, sizeof(name), "depth%02u-p%016llx-record-%llx-%ux%u.f32", depthDumps++, static_cast<unsigned long long>(program), static_cast<unsigned long long>(key.address), key.width, key.height);
    recorder.OnComplete([buffer, file = request.directory + "/" + name] {
        auto* out = std::fopen(file.c_str(), "wb");
        if (out == nullptr) return;
        buffer->Invalidate();
        const auto bytes = buffer->Bytes();
        std::fwrite(bytes.data(), 1, bytes.size(), out);
        std::fclose(out);
    });
}

inline void DrawRecorder::maybeDumpUpstream(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Graphics::StorageTexture>& resident, std::uint64_t program, std::uint32_t level) {
    const auto& request = recordDumpRequest();
    const auto& descriptor = resident->Descriptor();
    if (!request.trace || descriptor.width != request.width || descriptor.mipCount <= 1u || level >= descriptor.mipCount) return;
    if (TickClock::now() - dumpClock < std::chrono::seconds(request.seconds)) return;
    if (traceAddress == 0u) traceAddress = descriptor.baseAddress;
    if (descriptor.baseAddress != traceAddress || traceDumps >= 40u) return;
    if (!request.program.empty()) {
        char hash[20];
        std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(program));
        if (std::string_view(hash).rfind(request.program, 0) != 0) return;
    }
    if (request.every > 1u && traceSeen++ % request.every != 0u) return;
    const auto elementBytes = Graphics::BytesPerElement(descriptor.format);
    const auto width = std::max(descriptor.width >> level, 1u);
    const auto height = std::max(descriptor.height >> level, 1u);
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(width) * height * elementBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, 1u};
    region.imageExtent = {width, height, 1u};
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, resident->Image(), VK_IMAGE_LAYOUT_GENERAL, buffer->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    recorder.Keep(buffer);
    char name[192];
    std::snprintf(name, sizeof(name), "trace%02u-p%016llx-upstream-%llx-L%u-%ux%u-vk%u.raw", traceDumps++, static_cast<unsigned long long>(program), static_cast<unsigned long long>(descriptor.baseAddress), level, width, height, static_cast<unsigned>(resident->ImageFormat()));
    recorder.OnComplete([buffer, file = request.directory + "/" + name] {
        auto* out = std::fopen(file.c_str(), "wb");
        if (out == nullptr) return;
        buffer->Invalidate();
        const auto bytes = buffer->Bytes();
        std::fwrite(bytes.data(), 1, bytes.size(), out);
        std::fclose(out);
    });
}

}

}
