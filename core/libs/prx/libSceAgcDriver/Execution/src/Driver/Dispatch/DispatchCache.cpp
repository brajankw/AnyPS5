#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Dispatch/DispatchCache.hpp"
#include "ControlFlow/GraphBuilder.hpp"
#include "Optimization/SrtWalker.hpp"
#include "Optimization/ResourceProgram.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

namespace AgcDriver::DriverDetail {

bool Driver::stampValidate() {
    static const bool stamp = std::getenv("APS5_DISPATCH_STAMP_VALIDATE") != nullptr;
    return stamp;
}

bool Driver::dataHits() {
    static const bool hits = std::getenv("APS5_NO_DATA_HITS") == nullptr && VulkanDevice::TemplateDataRefresh();
    return hits;
}

bool Driver::verifyDataHits() {
    static const bool verify = std::getenv("APS5_VERIFY_DATA_HITS") != nullptr;
    return verify;
}

namespace {

constexpr std::size_t MaxDispatchAliases = 16384;
constexpr std::size_t MaxRelocationReadWords = 1024;
constexpr std::size_t MaxDispatchShapes = 4;

std::uint64_t MovedBase(std::uint32_t word) {
    return word & ~std::uint32_t{3};
}

}

bool Driver::dispatchTableRelocation() {
    static const bool enabled = std::getenv("APS5_NO_DISPATCH_TABLE_RELOCATION") == nullptr;
    return enabled;
}

std::size_t Driver::dispatchRelocationShapes() {
    static const std::size_t shapes = std::getenv("APS5_NO_DISPATCH_RELOCATION_SHAPES") == nullptr ? MaxDispatchShapes : std::size_t{1};
    return shapes;
}

bool Driver::tablesStayPut(const DispatchVariant& variant, std::span<const UserWordMove> moves, std::span<const std::uint32_t> userData) {
    const auto& compiled = *variant.compiled;
    if (relocatableResult(compiled)) return true;
    if (!dispatchTableRelocation() || variant.runBases.size() != variant.runs.size()) return false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> moved;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
    for (std::size_t run = 0; run < variant.runs.size(); ++run) {
        const auto [begin, end] = variant.runs[run];
        const auto move = std::ranges::find_if(moves, [&](const UserWordMove& candidate) { return variant.runBases[run] == static_cast<std::int8_t>(candidate.index); });
        if (move == moves.end()) {
            kept.emplace_back(begin, end);
            continue;
        }
        const auto delta = MovedBase(move->to) - MovedBase(move->from);
        moved.emplace_back(begin, end);
        moved.emplace_back(begin + delta, end + delta);
    }
    std::ranges::sort(kept);
    const auto overlapsMoved = [&](std::uint64_t begin, std::uint64_t end) {
        return std::ranges::any_of(moved, [&](const auto& span) { return begin < span.second && span.first < end; });
    };
    const auto coveredInPlace = [&](std::uint64_t begin, std::uint64_t end) {
        auto cursor = begin;
        for (const auto& [first, past] : kept) {
            if (first > cursor) break;
            if (past > cursor) cursor = past;
            if (cursor >= end) return true;
        }
        return cursor >= end;
    };
    std::vector<ShaderRecompiler::MemoryRegion> regions;
    appendEntryRegions(variant, regions);
    const auto decodedFromKept = [&](std::uint64_t base) {
        const auto low = static_cast<std::uint32_t>(base);
        const auto high = static_cast<std::uint32_t>(base >> 32u);
        for (const auto& region : regions) {
            const auto end = region.guestAddress + region.bytes.size();
            const bool tableMemory = std::ranges::any_of(compiled.imageTableRanges, [&](const auto& range) { return range.second > sizeof(std::uint32_t) && region.guestAddress < range.first + range.second && range.first < end; });
            if (tableMemory) continue;
            const auto count = region.bytes.size() / sizeof(std::uint32_t);
            for (std::size_t word = 0; word + 1 < count; ++word) {
                std::uint32_t first = 0, second = 0;
                std::memcpy(&first, region.bytes.data() + word * sizeof(std::uint32_t), sizeof(first));
                if (first != low) continue;
                std::memcpy(&second, region.bytes.data() + (word + 1) * sizeof(std::uint32_t), sizeof(second));
                if (second == high || (second & 0xffffu) == (high & 0xffffu)) return true;
            }
        }
        for (std::size_t index = 0; index + 1 < userData.size(); ++index) {
            const bool movedWord = std::ranges::any_of(moves, [&](const UserWordMove& move) { return move.index == index || move.index == index + 1; });
            if (!movedWord && userData[index] == low && userData[index + 1] == high) return true;
        }
        return false;
    };
    for (const auto& [begin, bytes] : compiled.imageTableRanges) {
        if (overlapsMoved(begin, begin + bytes)) return false;
        if (bytes > sizeof(std::uint32_t) && !decodedFromKept(begin)) return false;
        if (bytes == sizeof(std::uint32_t) && !coveredInPlace(begin, begin + bytes)) return false;
    }
    for (const auto& reads : compiled.imageTableReadRanges) {
        for (const auto& [begin, bytes] : reads) {
            if (overlapsMoved(begin, begin + bytes) || !coveredInPlace(begin, begin + bytes)) return false;
        }
    }
    for (const auto& table : compiled.bindlessTables) {
        const auto end = table.base + static_cast<std::uint64_t>(table.records) * table.stride;
        if (overlapsMoved(table.base, end)) return false;
        const bool inside = std::ranges::any_of(compiled.imageTableRanges, [&](const auto& range) { return range.second > sizeof(std::uint32_t) && table.base >= range.first && end <= range.first + range.second; });
        if (!inside) return false;
    }
    return true;
}

std::size_t Driver::DispatchRelocationReadWords() {
    return MaxRelocationReadWords;
}

bool Driver::dispatchRelocationEnabled() {
    static const bool enabled = std::getenv("APS5_NO_DISPATCH_RELOCATION") == nullptr;
    return enabled;
}

bool Driver::verifyDispatchRelocation() {
    static const bool verify = std::getenv("APS5_VERIFY_DISPATCH_RELOCATION") != nullptr;
    return verify;
}

std::uint64_t Driver::dispatchIdentity(const DispatchKeyInputs& inputs) {
    return mixDispatchKey(mixDispatchKey(0x6c62272e07bb0142ull, inputs.address), inputs.registeredShader);
}

std::uint64_t Driver::dispatchAliasKey(const DispatchKeyInputs& inputs, const DrawRelocation& relocation, bool& readable) {
    return mixDispatchKey(dispatchKey(inputs.address, inputs.initiator, inputs.partialThreads, inputs.userData, *inputs.shader, inputs.windowSelects, &relocation, &readable), inputs.registeredShader);
}

bool Driver::relocatableResult(const ShaderRecompiler::RecompileResult& compiled) {
    return compiled.imageTableRanges.empty() && compiled.bindlessTables.empty() && compiled.imageTablePoison.empty();
}

void Driver::tagDispatchRelocation(DispatchVariant& variant, std::span<const ShaderRecompiler::MemoryRegion> regions, const ShaderRecompiler::ResourceCapture& capture, std::span<const std::uint32_t> userData, std::span<const std::shared_ptr<const ShaderRecompiler::SrtGuestWords>> supplied) {
    const auto& compiled = *variant.compiled;
    const bool eligible = dispatchRelocationEnabled() && (relocatableResult(compiled) || dispatchTableRelocation());
    tagVariantRuns(variant, regions, capture.userDataUse, eligible, 0, supplied);
    const auto& forwarded = compiled.shaderDataUserWords;
    const auto forwardedFrom = [&](std::size_t slot, std::uint32_t index) { return slot < forwarded.size() && forwarded[slot] == index; };
    const auto appears = [&](std::uint32_t index, std::uint32_t value) {
        for (const auto& binding : compiled.bindings) {
            const bool shaderData = binding.role == ShaderRecompiler::DescriptorRole::ShaderData;
            for (std::size_t word = 0; word < binding.guestDescriptor.size(); ++word) {
                if (binding.guestDescriptor[word] == value && !(shaderData && forwardedFrom(word, index))) return true;
            }
        }
        for (std::size_t slot = 0; (slot + 1) * sizeof(std::uint32_t) <= compiled.pushConstants.size(); ++slot) {
            std::uint32_t word = 0;
            std::memcpy(&word, compiled.pushConstants.data() + slot * sizeof(std::uint32_t), sizeof(word));
            if (word == value && !forwardedFrom(slot, index)) return true;
        }
        return std::any_of(compiled.specialization.begin(), compiled.specialization.end(), [&](const auto& constant) { return constant.value == value; });
    };
    auto relocatable = variant.relocatableWords;
    for (auto bits = relocatable; bits != 0; bits &= bits - 1) {
        const auto index = static_cast<std::uint32_t>(std::countr_zero(bits));
        const bool based = std::find(variant.runBases.begin(), variant.runBases.end(), static_cast<std::int8_t>(index)) != variant.runBases.end();
        if (index >= userData.size() || userData[index] == 0 || !based || appears(index, userData[index])) relocatable &= ~(std::uint64_t{1} << index);
    }
    variant.relocatableWords = relocatable;
    variant.userWords.assign(userData.begin(), userData.end());
}

void Driver::learnDispatchRelocation(const DispatchKeyInputs& inputs, std::uint64_t key, const DispatchVariant& variant) {
    if (!dispatchRelocationEnabled() || variant.relocatableWords == 0 || variant.userWords.size() != inputs.userData.size()) return;
    auto shape = std::make_shared<DrawRelocation>();
    std::size_t words = 0;
    for (auto bits = variant.relocatableWords; bits != 0; bits &= bits - 1) {
        const auto index = static_cast<std::uint32_t>(std::countr_zero(bits));
        RelocatableUserWord word{index, {}, false, 0};
        appendRelocatedReads(word, variant, index, variant.userWords[index]);
        for (const auto& [offset, count] : word.reads) words += count;
        shape->words.push_back(std::move(word));
    }
    if (shape->words.empty() || words > MaxRelocationReadWords) {
        std::lock_guard cacheLock(dispatchCacheMutex);
        ++(shape->words.empty() ? entryCounters.learnNoWord : entryCounters.learnTooManyReads);
        return;
    }
    bool readable = true;
    const auto alias = dispatchAliasKey(inputs, *shape, readable);
    std::lock_guard cacheLock(dispatchCacheMutex);
    if (!readable) {
        ++entryCounters.learnUnreadable;
        return;
    }
    auto& held = dispatchRelocations[dispatchIdentity(inputs)];
    const auto sameWord = [](const RelocatableUserWord& left, const RelocatableUserWord& right) { return left.reg == right.reg && left.high == right.high && left.value == right.value && left.reads == right.reads; };
    const auto same = std::ranges::find_if(held, [&](const std::shared_ptr<const DrawRelocation>& kept) { return std::equal(kept->words.begin(), kept->words.end(), shape->words.begin(), shape->words.end(), sameWord); });
    if (same != held.end()) held.erase(same);
    held.insert(held.begin(), std::move(shape));
    if (held.size() > dispatchRelocationShapes()) {
        held.pop_back();
        ++entryCounters.learnReplaced;
    }
    if (dispatchAliases.size() >= MaxDispatchAliases) {
        dispatchAliases.clear();
        ++entryCounters.aliasesCleared;
    }
    dispatchAliases[alias] = key;
    ++entryCounters.relocationLearned;
}

std::shared_ptr<DispatchEntry> Driver::relocatedDispatchEntry(const DispatchKeyInputs& inputs) {
    std::vector<std::shared_ptr<const DrawRelocation>> shapes;
    {
        std::lock_guard cacheLock(dispatchCacheMutex);
        const auto found = dispatchRelocations.find(dispatchIdentity(inputs));
        if (found == dispatchRelocations.end() || found->second.empty()) {
            ++entryCounters.relocationUnlearned;
            return nullptr;
        }
        shapes = found->second;
        ++entryCounters.relocationTried;
    }
    std::vector<std::pair<std::uint64_t, bool>> aliases;
    aliases.reserve(shapes.size());
    for (const auto& shape : shapes) {
        bool readable = true;
        const auto alias = dispatchAliasKey(inputs, *shape, readable);
        aliases.emplace_back(alias, readable);
    }
    std::lock_guard cacheLock(dispatchCacheMutex);
    entryCounters.shapesTried += aliases.size();
    std::unordered_map<std::uint64_t, std::shared_ptr<DispatchEntry>>::iterator donor = dispatchCache.end();
    bool readable = false, aliased = false, gone = false;
    for (std::size_t index = 0; index < aliases.size() && donor == dispatchCache.end(); ++index) {
        if (!aliases[index].second) continue;
        readable = true;
        const auto known = dispatchAliases.find(aliases[index].first);
        if (known == dispatchAliases.end()) continue;
        aliased = true;
        donor = dispatchCache.find(known->second);
        if (donor == dispatchCache.end()) {
            gone = true;
            dispatchAliases.erase(known);
            continue;
        }
        if (index != 0) ++entryCounters.foundByLaterShape;
    }
    if (donor == dispatchCache.end()) {
        if (!readable) ++entryCounters.relocationUnreadable;
        else if (gone) ++entryCounters.relocationDonorGone;
        else if (!aliased) ++entryCounters.relocationNoAlias;
        return nullptr;
    }
    ++entryCounters.relocationFound;
    auto relocated = std::make_shared<DispatchEntry>();
    for (const auto& variant : donor->second->variants) {
        if (variant == nullptr || variant->compiled == nullptr || variant->linking != nullptr || variant->userWords.size() != inputs.userData.size()) {
            ++entryCounters.relocationRefused;
            continue;
        }
        std::vector<UserWordMove> moves;
        bool allowed = true;
        for (std::uint32_t index = 0; index < inputs.userData.size(); ++index) {
            const auto from = variant->userWords[index];
            const auto to = inputs.userData[index];
            if (from == to) continue;
            allowed = allowed && index < 64 && (variant->relocatableWords >> index & 1u) != 0 && from != 0 && to != 0 && ((from ^ to) & 3u) == 0;
            moves.push_back({index, from, to});
        }
        if (!allowed || moves.empty()) {
            ++entryCounters.relocationRefused;
            continue;
        }
        if (!relocatableResult(*variant->compiled)) {
            if (!tablesStayPut(*variant, moves, inputs.userData)) {
                ++entryCounters.tablesRefused;
                ++entryCounters.relocationRefused;
                continue;
            }
            ++entryCounters.tablesProven;
        }
        auto copy = relocatedVariant(variant, moves);
        copy->registeredViews = variant->registeredViews;
        relocated->variants.push_back(std::move(copy));
    }
    return relocated->variants.empty() ? nullptr : relocated;
}

std::size_t Driver::dispatchVariants() {
    static const std::size_t variants = [] {
        if (stampValidate()) return std::size_t{1};
        const char* text = std::getenv("APS5_DISPATCH_VARIANTS");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 4ull;
        return static_cast<std::size_t>(std::clamp<unsigned long long>(parsed, 1, MaxDispatchVariants));
    }();
    return variants;
}

bool Driver::insertCompare() {
    static const bool compare = std::getenv("APS5_INSERT_COMPARE") != nullptr;
    return compare;
}

std::size_t Driver::dispatchCacheEntries() {
    static const std::size_t entries = [] {
        const char* text = std::getenv("APS5_DISPATCH_CACHE_ENTRIES");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 0ull;
        if (parsed != 0) return static_cast<std::size_t>(parsed);
        if (stampValidate()) return std::size_t{4096};
        return dispatchVariants() > 2 ? std::size_t{8192} : std::size_t{16384};
    }();
    return entries;
}

std::uint64_t Driver::DispatchCacheBytes() {
    static const std::uint64_t bytes = [] {
        const char* text = std::getenv("APS5_DISPATCH_CACHE_BYTES");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 0ull;
        return parsed != 0 ? static_cast<std::uint64_t>(parsed) : std::uint64_t{1} << 30u;
    }();
    return bytes;
}

EntryCounters Driver::DispatchCacheCounters() {
    std::lock_guard lock(dispatchCacheMutex);
    return entryCounters;
}

Driver::DispatchCacheFootprint Driver::DispatchCacheSize() {
    std::lock_guard lock(dispatchCacheMutex);
    return {dispatchCache.size(), dispatchCacheVariantBytes};
}

std::uint64_t Driver::variantBytes(const DispatchVariant& variant) {
    const auto held = [](const auto& values) { return static_cast<std::uint64_t>(values.capacity() * sizeof(values[0])); };
    auto bytes = sizeof(DispatchVariant) + held(variant.runs) + held(variant.words) + held(variant.shared) + held(variant.dataPositions) + held(variant.dataSlots) + held(variant.runBases) + held(variant.shaderDataPatches) + held(variant.captured) + held(variant.spans) + held(variant.chunks) + (variant.registeredViews != nullptr ? held(*variant.registeredViews) : 0u) + (variant.vertexInfo != nullptr ? sizeof(ShaderRecompiler::ShaderVertexStageInfo) : 0) + (variant.memory != nullptr ? variant.memory->Bytes() : 0);
    if (variant.linking != nullptr) {
        const auto& link = *variant.linking;
        bytes += sizeof(link) + held(link.callees) + held(link.code) + held(link.tableUserData) + held(link.dependencies);
        for (const auto& code : link.code) bytes += held(code);
        for (const auto& dependency : link.dependencies) bytes += sizeof(*dependency) + held(dependency->words) + held(dependency->runs) + (dependency->stamp != nullptr ? sizeof(*dependency->stamp) : 0u);
        if (link.linked != nullptr) bytes += sizeof(*link.linked) + held(link.linked->code) + held(link.linked->fallbacks);
    }
    return bytes;
}

bool Driver::DispatchCacheSharedPages() {
    static const bool shared = std::getenv("APS5_NO_DISPATCH_CACHE_SHARED_PAGES") == nullptr;
    return shared;
}

void Driver::ShareDispatchWords(DispatchVariant& variant) {
    if (variant.linking == nullptr && !stampValidate() && DispatchCacheSharedPages()) ShareCapturedWords(variant);
}

CapturedChunkFootprint Driver::DispatchCacheChunks() {
    std::lock_guard lock(dispatchCacheMutex);
    return dispatchCacheChunks.Footprint();
}

void Driver::accountVariant(const DispatchVariant& variant, bool added) {
    const auto bytes = variantBytes(variant) + dispatchCacheChunks.Account(variant, added);
    if (added) {
        ++dispatchCacheVariants;
        dispatchCacheVariantBytes += bytes;
    } else {
        --dispatchCacheVariants;
        dispatchCacheVariantBytes -= bytes;
    }
}

void Driver::evictDispatchEntry() {
    const auto key = dispatchOrder.back();
    eraseDispatchEntry(dispatchCache.find(key));
    ++dispatchCacheEvictions;
    if (dispatchEvictedKeys.size() >= MaxDispatchAliases * 4) dispatchEvictedKeys.clear();
    dispatchEvictedKeys.insert(key);
}

void Driver::noteUncachedDispatch(bool staged, bool poisoned) {
    if (!staged && !poisoned) return;
    std::lock_guard cacheLock(dispatchCacheMutex);
    ++(staged ? entryCounters.uncachedStaged : entryCounters.uncachedPoisoned);
}

void Driver::eraseDispatchEntry(std::unordered_map<std::uint64_t, std::shared_ptr<DispatchEntry>>::iterator it) {
    for (const auto& variant : it->second->variants) accountVariant(*variant, false);
    dispatchOrder.erase(it->second->order);
    dispatchCache.erase(it);
}

}
