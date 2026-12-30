#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLECOLUMNS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLECOLUMNS_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Tables {

[[nodiscard]] constexpr std::size_t VersionsKept(std::size_t elements) {
    constexpr std::size_t FamilyElements = 16384;
    constexpr std::size_t Fewest = 8;
    constexpr std::size_t Most = 64;
    return std::clamp(FamilyElements / std::max<std::size_t>(elements, 1u), Fewest, Most);
}

[[nodiscard]] constexpr bool CopiesVersions(std::size_t elements) {
    constexpr std::size_t MostCopied = 1024;
    return elements <= MostCopied;
}

class RecentIds {
public:
    static constexpr std::size_t Kept = 64;

    void Note(std::uint64_t id) {
        if (!Holds(id)) ids[next++ % Kept] = id;
    }
    [[nodiscard]] bool Holds(std::uint64_t id) const { return std::ranges::find(ids, id) != ids.end(); }

private:
    std::array<std::uint64_t, Kept> ids{};
    std::size_t next = 0;
};

template <typename Value>
class SharedList {
public:
    SharedList() = default;
    explicit SharedList(std::vector<Value>&& from) : values(std::make_shared<std::vector<Value>>(std::move(from))) {}

    [[nodiscard]] std::size_t size() const { return values == nullptr ? 0u : values->size(); }
    [[nodiscard]] bool empty() const { return size() == 0u; }
    [[nodiscard]] const Value& operator[](std::size_t position) const { return (*values)[position]; }
    [[nodiscard]] const Value* begin() const { return values == nullptr ? nullptr : values->data(); }
    [[nodiscard]] const Value* end() const { return begin() + size(); }
    [[nodiscard]] bool SharesWith(const SharedList& other) const { return values == other.values; }
    [[nodiscard]] std::size_t Bytes() const { return size() * sizeof(Value); }

private:
    std::shared_ptr<const std::vector<Value>> values;
};

template <typename Value>
class SharedColumn {
public:
    static constexpr std::size_t ChunkSize = 64u;

    [[nodiscard]] std::size_t size() const { return count; }
    [[nodiscard]] bool empty() const { return count == 0u; }
    [[nodiscard]] const Value& operator[](std::size_t position) const {
        const auto* chunk = chunks[position / ChunkSize].get();
        return chunk == nullptr ? nothing() : (*chunk)[position % ChunkSize];
    }

    [[nodiscard]] Value& At(std::size_t position) {
        auto& chunk = chunks[position / ChunkSize];
        if (chunk == nullptr) chunk = std::make_shared<Chunk>();
        else if (!owns(chunk)) chunk = std::make_shared<Chunk>(*chunk);
        return (*chunk)[position % ChunkSize];
    }

    [[nodiscard]] Value Take(std::size_t position) {
        if (std::as_const(*this)[position] == nullptr) return {};
        return std::exchange(At(position), Value{});
    }

    [[nodiscard]] Value Extract(std::size_t position) {
        auto& chunk = chunks[position / ChunkSize];
        if (chunk == nullptr) return {};
        auto& held = (*chunk)[position % ChunkSize];
        return owns(chunk) ? std::exchange(held, Value{}) : held;
    }

    void Clear(std::size_t position) {
        if (std::as_const(*this)[position] != nullptr) At(position) = Value{};
    }

    void Resize(std::size_t size) {
        for (std::size_t position = size; position < count && position % ChunkSize != 0u && chunks[position / ChunkSize] != nullptr; ++position) At(position) = Value{};
        count = size;
        chunks.resize((size + ChunkSize - 1u) / ChunkSize);
    }

    void Follow(const SharedColumn& from, std::vector<std::shared_ptr<const void>>& retired) {
        for (std::size_t index = 0; index < chunks.size(); ++index) {
            if (chunks[index] != nullptr && (index >= from.chunks.size() || chunks[index] != from.chunks[index])) retired.push_back(std::move(chunks[index]));
        }
        chunks = from.chunks;
        count = from.count;
    }

    void Retire(std::vector<std::shared_ptr<const void>>& retired) {
        for (auto& chunk : chunks) {
            if (chunk != nullptr) retired.push_back(std::move(chunk));
        }
        chunks.clear();
        count = 0;
    }

    [[nodiscard]] std::size_t Bytes() const { return chunks.size() * (sizeof(std::shared_ptr<Chunk>) + sizeof(Chunk)); }

private:
    using Chunk = std::array<Value, ChunkSize>;

    [[nodiscard]] static const Value& nothing() {
        static const Value none{};
        return none;
    }
    [[nodiscard]] static bool owns(const std::shared_ptr<Chunk>& chunk) {
        if (chunk.use_count() != 1) return false;
        std::atomic_thread_fence(std::memory_order_acquire);
        return true;
    }

    std::vector<std::shared_ptr<Chunk>> chunks;
    std::size_t count = 0;
};

class OwnerRuns {
public:
    using Block = std::vector<std::shared_ptr<const void>>;
    static constexpr std::size_t RunSize = 32u;
    static constexpr std::size_t SmallestRun = 16u;

    struct Run {
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
        std::shared_ptr<const Block> block;
    };

    [[nodiscard]] bool Empty() const { return runs.empty(); }
    [[nodiscard]] std::span<const Run> Runs() const { return runs; }
    [[nodiscard]] std::size_t Bytes() const { return runs.capacity() * sizeof(Run) + covered * sizeof(std::shared_ptr<const void>); }

    [[nodiscard]] std::shared_ptr<const Block> Take(std::size_t position) {
        const auto found = std::ranges::upper_bound(runs, position, {}, [](const Run& run) { return static_cast<std::size_t>(run.end); });
        if (found == runs.end() || found->begin > position) return nullptr;
        return std::exchange(found->block, nullptr);
    }

    void Follow(const OwnerRuns& from, std::vector<std::shared_ptr<const void>>& retired) {
        Retire(retired);
        runs = from.runs;
        covered = from.covered;
    }

    void Retire(std::vector<std::shared_ptr<const void>>& retired) {
        for (auto& run : runs) {
            if (run.block != nullptr) retired.push_back(std::move(run.block));
        }
        runs.clear();
        covered = 0;
    }

    void Move(const OwnerRuns& from, std::span<const std::uint32_t> previous, std::vector<std::uint32_t>& scratch);

    template <typename Build>
    void Fill(std::size_t count, std::vector<std::shared_ptr<const void>>& retired, Build&& build) {
        const bool whole = covered == count && std::ranges::none_of(runs, [](const Run& run) { return run.block == nullptr; });
        if (whole) return;
        auto held = std::move(runs);
        runs.clear();
        std::size_t next = 0;
        std::size_t position = 0;
        const auto drop = [&](Run& run) {
            if (run.block != nullptr) retired.push_back(std::move(run.block));
        };
        while (position < count) {
            while (next < held.size() && (held[next].block == nullptr || held[next].begin < position || held[next].end > count)) drop(held[next++]);
            if (next < held.size() && held[next].begin == position) {
                position = held[next].end;
                runs.push_back(std::move(held[next++]));
                continue;
            }
            auto begin = position;
            auto end = next < held.size() ? static_cast<std::size_t>(held[next].begin) : count;
            while (end - begin < SmallestRun && end < count) {
                end = std::min(count, static_cast<std::size_t>(held[next].end));
                drop(held[next++]);
                while (next < held.size() && (held[next].block == nullptr || held[next].end > count)) drop(held[next++]);
                if (next < held.size() && held[next].begin > end) end = held[next].begin;
                else if (next == held.size()) end = count;
            }
            if (end - begin < SmallestRun && !runs.empty()) {
                begin = runs.back().begin;
                drop(runs.back());
                runs.pop_back();
            }
            const auto pieces = (end - begin + RunSize - 1u) / RunSize;
            for (std::size_t piece = 0; piece < pieces; ++piece) {
                const auto first = begin + (end - begin) * piece / pieces;
                const auto last = begin + (end - begin) * (piece + 1u) / pieces;
                runs.push_back({static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(last), build(first, last)});
            }
            position = end;
        }
        for (; next < held.size(); ++next) drop(held[next]);
        covered = count;
    }

private:
    std::vector<Run> runs;
    std::size_t covered = 0;
};

}

#endif
