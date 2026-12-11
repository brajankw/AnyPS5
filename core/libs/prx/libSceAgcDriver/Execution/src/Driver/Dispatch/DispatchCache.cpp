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
    const bool eligible = dispatchRelocationEnabled() && relocatableResult(compiled);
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
    if (held != nullptr && !std::equal(held->words.begin(), held->words.end(), shape->words.begin(), shape->words.end(), sameWord)) ++entryCounters.learnReplaced;
    held = std::move(shape);
    if (dispatchAliases.size() >= MaxDispatchAliases) {
        dispatchAliases.clear();
        ++entryCounters.aliasesCleared;
    }
    dispatchAliases[alias] = key;
    ++entryCounters.relocationLearned;
}

std::shared_ptr<DispatchEntry> Driver::relocatedDispatchEntry(const DispatchKeyInputs& inputs) {
    std::shared_ptr<const DrawRelocation> shape;
    {
        std::lock_guard cacheLock(dispatchCacheMutex);
        const auto found = dispatchRelocations.find(dispatchIdentity(inputs));
        if (found == dispatchRelocations.end()) {
            ++entryCounters.relocationUnlearned;
            return nullptr;
        }
        shape = found->second;
        ++entryCounters.relocationTried;
    }
    bool readable = true;
    const auto alias = dispatchAliasKey(inputs, *shape, readable);
    std::lock_guard cacheLock(dispatchCacheMutex);
    if (!readable) {
        ++entryCounters.relocationUnreadable;
        return nullptr;
    }
    const auto aliased = dispatchAliases.find(alias);
    if (aliased == dispatchAliases.end()) {
        ++entryCounters.relocationNoAlias;
        return nullptr;
    }
    const auto donor = dispatchCache.find(aliased->second);
    if (donor == dispatchCache.end()) {
        ++entryCounters.relocationDonorGone;
        dispatchAliases.erase(aliased);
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
