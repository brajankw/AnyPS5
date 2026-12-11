#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libc/include/HostThreadSlot.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "Recompiler.hpp"
#include "ThreadOwned.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <functional>
#include <condition_variable>
#include "prx/libSceAgcDriver/Execution/include/CompileBudget.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineJournal.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libSceAgcDriver/Graphics/include/FileBackedPages.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineMemory.hpp"
#include "ShaderDiskCache.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace AgcDriver::DriverDetail {

double TraceMs() {
    static const auto origin = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin).count();
}

namespace {

constexpr std::size_t MaxSkippedShaders = 256;
std::array<std::atomic<std::uint64_t>, MaxSkippedShaders> skippedShaders{};
std::atomic<std::size_t> skippedShaderCount{0};

std::optional<std::uint64_t> programAddress(std::string_view word) {
    if (word.starts_with("0x") || word.starts_with("0X")) word.remove_prefix(2);
    std::uint64_t address = 0;
    const auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), address, 16);
    if (word.empty() || error != std::errc{} || end != word.data() + word.size()) return std::nullopt;
    return address;
}

void ReloadSkippedShaders(const std::filesystem::path& path) {
    static std::mutex reload;
    static std::filesystem::file_time_type seen{};
    const std::unique_lock lock(reload, std::try_to_lock);
    if (!lock.owns_lock()) return;
    std::error_code error;
    const auto stamp = std::filesystem::last_write_time(path, error);
    if (error || stamp == seen) return;
    seen = stamp;
    std::ifstream file(path);
    std::size_t count = 0;
    skippedShaderCount.store(0, std::memory_order_release);
    for (std::string word; count < MaxSkippedShaders && file >> word;) {
        if (word.starts_with('#')) {
            std::getline(file, word);
            continue;
        }
        const auto address = programAddress(word);
        if (!address) {
            std::fprintf(stderr, "[skip-shader] ignoring '%s' in %s: not a hexadecimal program address\n", word.c_str(), path.string().c_str());
            continue;
        }
        if (*address != 0) skippedShaders[count++].store(*address, std::memory_order_relaxed);
    }
    skippedShaderCount.store(count, std::memory_order_release);
    std::fprintf(stderr, "[skip-shader] %zu programs listed in %s\n", count, path.string().c_str());
}

}

bool SkippedShader(std::uint64_t address) {
    static const std::uint64_t single = [] { const char* text = std::getenv("APS5_SKIP_SHADER"); return text ? std::strtoull(text, nullptr, 16) : 0ull; }();
    static const std::optional<std::filesystem::path> file = [] {
#ifdef _WIN32
        const wchar_t* configured = _wgetenv(L"APS5_SKIP_SHADER_FILE");
#else
        const char* configured = std::getenv("APS5_SKIP_SHADER_FILE");
#endif
        return configured != nullptr ? std::optional<std::filesystem::path>(configured) : std::nullopt;
    }();
    if (address == 0) return false;
    if (address == single) return true;
    if (!file) return false;
    static std::atomic<std::chrono::steady_clock::rep> nextCheck{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    auto due = nextCheck.load(std::memory_order_relaxed);
    if (now.count() >= due && nextCheck.compare_exchange_strong(due, std::chrono::duration_cast<std::chrono::steady_clock::duration>(now + std::chrono::milliseconds(500)).count(), std::memory_order_relaxed)) ReloadSkippedShaders(*file);
    const auto count = skippedShaderCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        if (skippedShaders[index].load(std::memory_order_relaxed) == address) return true;
    }
    return false;
}

bool SkipRefusedDraws() {
    static const bool skip = std::getenv("APS5_SKIP_REFUSED_DRAWS") != nullptr;
    return skip;
}

namespace {

struct SynchronousDrawCompileTag;

}

bool AsyncDrawCompile() {
    static const bool enabled = [] {
        const char* text = std::getenv("APS5_ASYNC_DRAW_COMPILE");
        return text != nullptr && std::strcmp(text, "0") != 0;
    }();
    return enabled && !HostThreadSlot<bool, SynchronousDrawCompileTag>::Get();
}

SynchronousDrawCompileScope::SynchronousDrawCompileScope() : previous(HostThreadSlot<bool, SynchronousDrawCompileTag>::Get()) {
    HostThreadSlot<bool, SynchronousDrawCompileTag>::Set(true);
}

SynchronousDrawCompileScope::~SynchronousDrawCompileScope() {
    HostThreadSlot<bool, SynchronousDrawCompileTag>::Set(previous);
}

std::size_t AsyncComputePipelineWords() {
    static const std::size_t words = [] {
        const char* text = std::getenv("APS5_ASYNC_COMPUTE_WORDS");
        return text != nullptr ? static_cast<std::size_t>(std::strtoull(text, nullptr, 10)) : std::size_t{32768};
    }();
    return words;
}

std::chrono::milliseconds AsyncDispatchWait() {
    static const std::chrono::milliseconds wait = [] {
        const char* text = std::getenv("APS5_ASYNC_DISPATCH_WAIT_MS");
        return std::chrono::milliseconds(text != nullptr ? std::strtoll(text, nullptr, 10) : 1000);
    }();
    return wait;
}

std::chrono::milliseconds AsyncComputeWait() {
    static const std::chrono::milliseconds wait = [] {
        const char* text = std::getenv("APS5_ASYNC_COMPUTE_WAIT_MS");
        return std::chrono::milliseconds(text != nullptr ? std::max<long long>(std::strtoll(text, nullptr, 10), 0) : 500);
    }();
    return wait;
}

namespace {

std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(AheadPrebuild::Count)> aheadPrebuilds{};

}

void NoteAheadPrebuild(AheadPrebuild what) {
    aheadPrebuilds[static_cast<std::size_t>(what)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t AheadPrebuilds(AheadPrebuild what) {
    return aheadPrebuilds[static_cast<std::size_t>(what)].load(std::memory_order_relaxed);
}

namespace {

struct AheadPrebuildRequest {
    std::uint64_t address = 0;
    std::shared_ptr<AheadPrebuildSlot> slot;
};

std::map<std::size_t, AheadPrebuildRequest>& AheadPrebuildRequests() {
    static thread_local std::map<std::size_t, AheadPrebuildRequest>* requests = nullptr;
    return ShaderRecompiler::ThreadOwned(requests);
}

bool Counted(const AheadPrebuildSlot& slot) {
    std::uint64_t low = 0, high = 0;
    return slot.Read(low, high) != AheadPrebuildSlot::State::NotRequested;
}

}

void AheadPrebuildSlot::Settle(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& built, bool request) {
    const auto identity = request && built != nullptr ? Graphics::DescribedPipelineIdentity(*built) : ShaderRecompiler::PipelineIdentity{};
    std::lock_guard lock(mutex);
    identityLow = identity.low;
    identityHigh = identity.high;
    state = !request ? State::NotRequested : built == nullptr ? State::NoModule : State::Requested;
}

AheadPrebuildSlot::State AheadPrebuildSlot::Read(std::uint64_t& low, std::uint64_t& high) const {
    std::lock_guard lock(mutex);
    low = identityLow;
    high = identityHigh;
    return state;
}

void NoteAheadPrebuildRequest(std::size_t packetOffset, std::uint64_t address, std::shared_ptr<AheadPrebuildSlot> slot) {
    AheadPrebuildRequests()[packetOffset] = {address, std::move(slot)};
}

void NoteAheadPrebuildRequest(std::size_t packetOffset, std::uint64_t address, std::shared_ptr<const ShaderRecompiler::RecompileResult> result) {
    auto slot = std::make_shared<AheadPrebuildSlot>();
    slot->Settle(std::move(result), true);
    NoteAheadPrebuildRequest(packetOffset, address, std::move(slot));
}

void NoteAheadPrebuildUse(std::size_t packetOffset, std::uint64_t address, const ShaderRecompiler::RecompileResult* result) {
    auto& requests = AheadPrebuildRequests();
    const auto found = requests.find(packetOffset);
    if (found == requests.end()) return;
    const auto request = std::move(found->second);
    requests.erase(found);
    std::uint64_t low = 0, high = 0;
    const auto state = request.slot->Read(low, high);
    if (state == AheadPrebuildSlot::State::Pending) {
        NoteAheadPrebuild(AheadPrebuild::Late);
        return;
    }
    if (state == AheadPrebuildSlot::State::NotRequested) return;
    if (result == nullptr || state == AheadPrebuildSlot::State::NoModule) {
        NoteAheadPrebuild(AheadPrebuild::Unreached);
        return;
    }
    const auto identity = Graphics::DescribedPipelineIdentity(*result);
    if (request.address != address || identity.low != low || identity.high != high) NoteAheadPrebuild(AheadPrebuild::Mismatched);
    else NoteAheadPrebuild(AheadPrebuild::Used);
}

void NoteAheadPrebuildSkipped(std::size_t packetOffset) {
    auto& requests = AheadPrebuildRequests();
    const auto found = requests.find(packetOffset);
    if (found == requests.end()) return;
    const bool counted = Counted(*found->second.slot);
    requests.erase(found);
    if (counted) NoteAheadPrebuild(AheadPrebuild::SkippedEmpty);
}

void ForgetAheadPrebuildRequests() {
    auto& requests = AheadPrebuildRequests();
    if (requests.empty()) return;
    const auto counted = static_cast<std::uint64_t>(std::ranges::count_if(requests, [](const auto& entry) { return Counted(*entry.second.slot); }));
    aheadPrebuilds[static_cast<std::size_t>(AheadPrebuild::Unreached)].fetch_add(counted, std::memory_order_relaxed);
    requests.clear();
}

namespace {

std::atomic<std::size_t> aheadModules{0};
std::atomic<void (*)()> aheadModuleHook{nullptr};

}

std::size_t AheadModulesInFlight() {
    return aheadModules.load(std::memory_order_acquire);
}

bool BeginAheadModule() {
    auto current = aheadModules.load(std::memory_order_relaxed);
    while (current < MaxAheadModules) {
        if (aheadModules.compare_exchange_weak(current, current + 1u, std::memory_order_acq_rel)) return true;
    }
    return false;
}

void EndAheadModule() {
    aheadModules.fetch_sub(1u, std::memory_order_acq_rel);
}

namespace {

bool& aheadKnownToRun() {
    static thread_local bool known = true;
    return known;
}

}

bool AheadKnownToRun() {
    return aheadKnownToRun();
}

AheadKnownToRunScope::AheadKnownToRunScope(bool known) : previous(std::exchange(aheadKnownToRun(), known)) {}

AheadKnownToRunScope::~AheadKnownToRunScope() {
    aheadKnownToRun() = previous;
}

void SetAheadModuleHook(void (*hook)()) {
    aheadModuleHook.store(hook, std::memory_order_release);
}

void RunAheadModuleHook() {
    if (const auto hook = aheadModuleHook.load(std::memory_order_acquire)) hook();
}

std::uint32_t ComputeVariantInputId(ComputeVariantInputKind kind, std::uint32_t index, std::uint32_t word) {
    if (kind == ComputeVariantInputKind::Specialization) return (static_cast<std::uint32_t>(kind) << 28u) | (index & 0x0fffffffu);
    return (static_cast<std::uint32_t>(kind) << 28u) | ((index & 0xfffffu) << 8u) | (word & 0xffu);
}

std::string ComputeVariantInputName(std::uint32_t id) {
    const auto kind = static_cast<ComputeVariantInputKind>(id >> 28u);
    const auto index = (id >> 8u) & 0xfffffu;
    const auto word = id & 0xffu;
    static constexpr const char* dispatchNames[] = {"initiator", "rsrc1", "rsrc2", "wave", "partial-threads.x", "partial-threads.y", "partial-threads.z", "window-selects", "group-layout", "image-tables", "null-root-reads", "srt-poison", "uniform-fill"};
    static constexpr const char* tableNames[] = {"records", "keys", "fault", "flags", "stride", "offset", "dwords"};
    switch (kind) {
        case ComputeVariantInputKind::Dispatch: return index < std::size(dispatchNames) ? dispatchNames[index] : "dispatch[" + std::to_string(index) + "]";
        case ComputeVariantInputKind::User: return "user[" + std::to_string(index) + "]";
        case ComputeVariantInputKind::Buffer: return "buffer[" + std::to_string(index) + "].dword" + std::to_string(word);
        case ComputeVariantInputKind::Image: return "image[" + std::to_string(index) + "].dword" + std::to_string(word);
        case ComputeVariantInputKind::Sampler: return "sampler[" + std::to_string(index) + "].dword" + std::to_string(word);
        case ComputeVariantInputKind::Specialization: {
            char text[48];
            std::snprintf(text, sizeof(text), "specialization 0x%x", id & 0x0fffffffu);
            return text;
        }
        case ComputeVariantInputKind::Table: return "image-table[" + std::to_string(index) + "]." + (word < std::size(tableNames) ? std::string(tableNames[word]) : std::to_string(word));
        case ComputeVariantInputKind::BufferField: {
            static constexpr const char* names[] = {"present", "stride", "format", "tail", "misalignment"};
            return "buffer[" + std::to_string(index) + "]." + (word < std::size(names) ? std::string(names[word]) : std::to_string(word));
        }
        case ComputeVariantInputKind::ImageField: {
            static constexpr const char* names[] = {"present", "format", "swizzle", "levels", "type", "tile-mode", "min-lod", "extent"};
            return "image[" + std::to_string(index) + "]." + (word < std::size(names) ? std::string(names[word]) : std::to_string(word));
        }
    }
    return "input " + std::to_string(id);
}

void AppendComputeVariantInputs(std::vector<ComputeVariantInput>& inputs, const ShaderRecompiler::RecompileResult& result, const ShaderRecompiler::ResourceSnapshot* snapshot, const ShaderRecompiler::ShaderInfo* info) {
    for (const auto& constant : result.specialization) inputs.push_back({ComputeVariantInputId(ComputeVariantInputKind::Specialization, constant.id, 0), constant.value});
    if (snapshot == nullptr) return;
    const auto descriptors = [&](ComputeVariantInputKind kind, const std::vector<ShaderRecompiler::DescriptorValue>& values, std::uint32_t readWords) {
        for (std::uint32_t index = 0; index < values.size(); ++index) {
            const auto& value = values[index];
            for (std::uint32_t word = 0; word < std::min<std::uint32_t>(value.dwordCount, static_cast<std::uint32_t>(value.dwords.size())); ++word) inputs.push_back({ComputeVariantInputId(kind, index, word), value.dwords[word], word < readWords});
        }
    };
    const bool known = info != nullptr;
    descriptors(ComputeVariantInputKind::Buffer, snapshot->buffers, known ? 0u : 8u);
    descriptors(ComputeVariantInputKind::Image, snapshot->images, known ? 0u : 8u);
    descriptors(ComputeVariantInputKind::Sampler, snapshot->samplers, known ? 3u : 8u);
    if (known) {
        const auto field = [&](ComputeVariantInputKind kind, std::uint32_t index, ComputeVariantField which, std::uint32_t value, bool read) { inputs.push_back({ComputeVariantInputId(kind, index, static_cast<std::uint32_t>(which)), value, read}); };
        for (std::uint32_t index = 0; index < info->buffers.size() && index < snapshot->buffers.size(); ++index) {
            const auto& buffer = info->buffers[index];
            const auto& words = snapshot->buffers[index].dwords;
            const bool present = words[2] != 0u && (words[0] != 0u || (words[1] & 0xffffu) != 0u);
            const auto stride = (words[1] >> 16u) & 0x3fffu;
            const bool tail = ((stride == 0u ? words[2] : stride * words[2]) & 3u) != 0u;
            const bool format = buffer.descriptorFormatted || buffer.formattedReadMask != 0u || buffer.formatted;
            const bool alignment = buffer.written || buffer.atomic;
            constexpr auto kind = ComputeVariantInputKind::BufferField;
            field(kind, index, ComputeVariantField::Present, present ? 1u : 0u, format || alignment);
            field(kind, index, ComputeVariantField::BufferStride, present ? words[1] >> 16u : 0u, false);
            field(kind, index, ComputeVariantField::BufferFormat, present ? words[3] : 0u, format);
            field(kind, index, ComputeVariantField::BufferTail, present && tail ? 1u : 0u, alignment);
            field(kind, index, ComputeVariantField::BufferMisalignment, present ? words[0] & 3u : 0u, alignment);
        }
        for (std::uint32_t index = 0; index < info->images.size() && index < snapshot->images.size(); ++index) {
            const auto& image = info->images[index];
            const auto& words = snapshot->images[index].dwords;
            const bool direct = image.table == ShaderRecompiler::NoTable;
            const bool present = std::ranges::any_of(words, [](std::uint32_t word) { return word != 0u; });
            bool packedStore = false;
            if (index < info->runtimeImageModes.size()) packedStore = std::ranges::any_of(info->runtimeImageModes[index], [](const ShaderRecompiler::ImageResource& mode) { return mode.packed && mode.written && mode.byElements != 0u; });
            const bool gathered = std::ranges::any_of(info->sampledPairs, [&](const auto& pair) { return pair.image == index && pair.sampler < info->samplers.size() && (info->samplers[pair.sampler].uses & ShaderRecompiler::SamplerUseGatherLod) != 0u; });
            constexpr auto kind = ComputeVariantInputKind::ImageField;
            field(kind, index, ComputeVariantField::Present, present ? 1u : 0u, direct);
            field(kind, index, ComputeVariantField::ImageFormat, (words[1] >> 20u) & 0x1ffu, direct);
            field(kind, index, ComputeVariantField::ImageSwizzle, words[3] & 0xfffu, direct);
            field(kind, index, ComputeVariantField::ImageLevels, (words[3] >> 12u) & 0xffu, direct);
            field(kind, index, ComputeVariantField::ImageType, words[3] >> 28u, direct);
            field(kind, index, ComputeVariantField::ImageTileMode, (words[3] >> 20u) & 0x1fu, direct && packedStore);
            field(kind, index, ComputeVariantField::ImageMinLod, (words[1] >> 8u) & 0xfffu, direct);
            field(kind, index, ComputeVariantField::ImageExtent, (words[1] >> 30u) | ((words[2] & 0x0fffffffu) << 2u), direct && gathered);
        }
    }
    const auto dispatchInput = [](ComputeVariantDispatchInput input) { return ComputeVariantInputId(ComputeVariantInputKind::Dispatch, static_cast<std::uint32_t>(input), 0); };
    inputs.push_back({dispatchInput(ComputeVariantDispatchInput::Tables), static_cast<std::uint32_t>(snapshot->tables.tables.size())});
    inputs.push_back({dispatchInput(ComputeVariantDispatchInput::NullRootReads), snapshot->nullRootReads});
    inputs.push_back({dispatchInput(ComputeVariantDispatchInput::SrtPoison), static_cast<std::uint32_t>(snapshot->srtPoison.size())});
    inputs.push_back({dispatchInput(ComputeVariantDispatchInput::UniformFill), static_cast<std::uint32_t>(snapshot->uniformFill.kind) | (snapshot->uniformFill.resource << 8u)});
    for (std::uint32_t index = 0; index < snapshot->tables.tables.size(); ++index) {
        const auto& table = snapshot->tables.tables[index];
        const std::uint32_t flags = (table.outside ? 1u : 0u) | (table.nested ? 2u : 0u) | (table.pointerKeyed ? 4u : 0u) | (table.pointer ? 8u : 0u) | (table.indirect ? 16u : 0u);
        const std::array<std::uint32_t, 7> words{table.records, table.keys, table.fault, flags, table.stride, table.offset, table.dwords};
        for (std::uint32_t word = 0; word < words.size(); ++word) inputs.push_back({ComputeVariantInputId(ComputeVariantInputKind::Table, index, word), words[word]});
    }
}

ComputeVariantLog::ComputeVariantLog(std::size_t lineLimit, std::size_t programLimit, std::size_t variantLimit) : lineLimit(lineLimit), programLimit(programLimit), variantLimit(variantLimit) {}

std::optional<std::string> ComputeVariantLog::Note(std::uint64_t program, std::uint64_t variant, std::uint64_t frontEnd, std::size_t words, bool ahead, std::vector<ComputeVariantInput> inputs) {
    std::sort(inputs.begin(), inputs.end(), [](const ComputeVariantInput& left, const ComputeVariantInput& right) { return left.id < right.id; });
    inputs.erase(std::unique(inputs.begin(), inputs.end(), [](const ComputeVariantInput& left, const ComputeVariantInput& right) { return left.id == right.id; }), inputs.end());
    std::lock_guard lock(mutex);
    auto found = programs.find(program);
    if (found == programs.end()) {
        if (programs.size() >= programLimit) return std::nullopt;
        found = programs.emplace(program, Program{}).first;
    }
    auto& state = found->second;
    struct Difference {
        std::uint32_t id;
        std::optional<std::uint32_t> before;
        std::optional<std::uint32_t> after;
        bool read;
    };
    const auto compare = [&](const std::vector<ComputeVariantInput>& before, bool sameFrontEnd, std::vector<Difference>* differences, std::size_t& varying) {
        const auto read = [&](const ComputeVariantInput& input) { return input.read && !(sameFrontEnd && static_cast<ComputeVariantInputKind>(input.id >> 28u) == ComputeVariantInputKind::User); };
        std::pair<std::size_t, std::size_t> count{0, 0};
        const auto note = [&](Difference difference) {
            if (difference.read) ++count.first;
            ++count.second;
            if (differences != nullptr) differences->push_back(difference);
        };
        auto left = before.begin();
        auto right = inputs.begin();
        while (left != before.end() || right != inputs.end()) {
            if (right == inputs.end() || (left != before.end() && left->id < right->id)) {
                note({left->id, left->value, std::nullopt, read(*left)});
                ++left;
            } else if (left == before.end() || right->id < left->id) {
                note({right->id, std::nullopt, right->value, read(*right)});
                ++right;
            } else {
                if (left->value != right->value) {
                    const auto noise = state.varying.find(left->id);
                    if (noise != state.varying.end() && ((left->value ^ right->value) & ~noise->second) == 0u) {
                        ++varying;
                    } else {
                        note({left->id, left->value, right->value, read(*left) || read(*right)});
                    }
                }
                ++left;
                ++right;
            }
        }
        return count;
    };
    for (auto& known : state.variants) {
        if (known.id != variant) continue;
        auto left = known.inputs.begin();
        for (const auto& input : inputs) {
            while (left != known.inputs.end() && left->id < input.id) ++left;
            if (left != known.inputs.end() && left->id == input.id && left->value != input.value) state.varying[input.id] |= left->value ^ input.value;
        }
        return std::nullopt;
    }
    if (state.variants.empty()) {
        state.variants.push_back({variant, frontEnd, words, std::move(inputs)});
        return std::nullopt;
    }
    const Variant* nearest = nullptr;
    std::pair<std::size_t, std::size_t> fewest{std::numeric_limits<std::size_t>::max(), std::numeric_limits<std::size_t>::max()};
    for (const auto& known : state.variants) {
        std::size_t varying = 0;
        if (const auto count = compare(known.inputs, known.frontEnd == frontEnd, nullptr, varying); count < fewest) {
            fewest = count;
            nearest = &known;
        }
    }
    std::optional<std::string> line;
    if (lines < lineLimit) {
        ++lines;
        std::vector<Difference> differences;
        std::size_t varying = 0;
        const auto count = compare(nearest->inputs, nearest->frontEnd == frontEnd, &differences, varying);
        std::stable_partition(differences.begin(), differences.end(), [](const Difference& difference) { return difference.read; });
        char head[400];
        std::snprintf(head, sizeof(head), "[compute-variant] program 0x%llx: variant %016llx (%zu SPIR-V words, %s) is new; it differs from variant %016llx (%zu SPIR-V words, %s front end) in %zu inputs the module generator reads and %zu it only carries, leaving out %zu that also changed within one variant; read:",
                      static_cast<unsigned long long>(program), static_cast<unsigned long long>(variant), words, ahead ? "ahead" : "at use", static_cast<unsigned long long>(nearest->id), nearest->words, nearest->frontEnd == frontEnd ? "same" : "another", count.first, count.second - count.first, varying);
        std::string text = head;
        constexpr std::size_t MaxRead = 24;
        constexpr std::size_t MaxCarried = 16;
        const auto value = [](const std::optional<std::uint32_t>& word) {
            char hex[16];
            std::snprintf(hex, sizeof(hex), "0x%x", word.value_or(0u));
            return word ? std::string(hex) : std::string("absent");
        };
        if (count.first == 0) text += " none";
        for (std::size_t index = 0; index < count.first && index < MaxRead; ++index) {
            const auto& difference = differences[index];
            char item[160];
            std::snprintf(item, sizeof(item), " %s %s->%s", ComputeVariantInputName(difference.id).c_str(), value(difference.before).c_str(), value(difference.after).c_str());
            text += item;
            text += index + 1 < count.first && index + 1 < MaxRead ? ";" : "";
        }
        if (count.first > MaxRead) text += " ...";
        if (count.second > count.first) {
            text += "; carried:";
            for (std::size_t index = count.first; index < count.second && index < count.first + MaxCarried; ++index) {
                text += " " + ComputeVariantInputName(differences[index].id) + " " + value(differences[index].before) + "->" + value(differences[index].after);
                text += index + 1 < count.second && index + 1 < count.first + MaxCarried ? "," : "";
            }
            if (count.second - count.first > MaxCarried) text += " ...";
        }
        if (lines == lineLimit) text += " (last [compute-variant] line of this run)";
        line = text + "\n";
    }
    if (state.variants.size() < variantLimit) state.variants.push_back({variant, frontEnd, words, std::move(inputs)});
    return line;
}

void NoteComputeVariant(std::uint64_t program, const ShaderRecompiler::RecompileResult& result, const ShaderRecompiler::ResourceSnapshot* snapshot, const ShaderRecompiler::ShaderInfo* info, std::vector<ComputeVariantInput> inputs, bool ahead) {
    static ComputeVariantLog log(512, 4096, 16);
    AppendComputeVariantInputs(inputs, result, snapshot, info);
    const auto identity = Graphics::DescribedPipelineIdentity(result);
    if (const auto line = log.Note(program, identity.high, result.variantId, result.spirv.size(), ahead, std::move(inputs))) AgcDriver::ProfilePrint_nid_no_patch("%s", line->c_str());
}

MaterializeInputHashes HashMaterializeInputs(const ShaderRecompiler::ResourceSnapshot& snapshot, const ShaderRecompiler::RecompileRequest& request) {
    MaterializeInputHashes hashes{};
    const auto at = [&](MaterializeInput input) -> std::uint64_t& { return hashes[static_cast<std::size_t>(input)]; };
    for (auto& hash : hashes) hash = 0xcbf29ce484222325ull;
    const auto mix = [](std::uint64_t& hash, std::uint64_t value) {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    const auto mixWords = [&](std::uint64_t& hash, std::span<const std::uint32_t> words) {
        mix(hash, words.size());
        for (const auto word : words) mix(hash, word);
    };
    mix(at(MaterializeInput::ImageAddresses), snapshot.images.size());
    mix(at(MaterializeInput::ImageWords), snapshot.images.size());
    for (const auto& image : snapshot.images) {
        mix(at(MaterializeInput::ImageAddresses), image.dwords[0]);
        mix(at(MaterializeInput::ImageAddresses), image.dwords[1] & 0xffu);
        mix(at(MaterializeInput::ImageWords), image.dwordCount);
        mix(at(MaterializeInput::ImageWords), image.dwords[1] & ~0xffu);
        for (std::uint32_t word = 2; word < image.dwordCount && word < image.dwords.size(); ++word) mix(at(MaterializeInput::ImageWords), image.dwords[word]);
    }
    mix(at(MaterializeInput::BufferAddresses), snapshot.buffers.size());
    mix(at(MaterializeInput::BufferWords), snapshot.buffers.size());
    for (const auto& buffer : snapshot.buffers) {
        mix(at(MaterializeInput::BufferAddresses), buffer.dwords[0]);
        mix(at(MaterializeInput::BufferAddresses), buffer.dwords[1] & 0xffffu);
        mix(at(MaterializeInput::BufferWords), buffer.dwordCount);
        mix(at(MaterializeInput::BufferWords), buffer.dwords[1] & ~0xffffu);
        for (std::uint32_t word = 2; word < buffer.dwordCount && word < buffer.dwords.size(); ++word) mix(at(MaterializeInput::BufferWords), buffer.dwords[word]);
    }
    mix(at(MaterializeInput::Samplers), snapshot.samplers.size());
    for (const auto& sampler : snapshot.samplers) {
        for (std::uint32_t word = 0; word < sampler.dwordCount && word < sampler.dwords.size(); ++word) mix(at(MaterializeInput::Samplers), sampler.dwords[word]);
    }
    mixWords(at(MaterializeInput::UserData), snapshot.userData);
    mixWords(at(MaterializeInput::FlattenedSrt), snapshot.flattenedSrt);
    mix(at(MaterializeInput::ImageTables), snapshot.tables.tables.size());
    for (const auto& table : snapshot.tables.tables) {
        mix(at(MaterializeInput::ImageTables), table.base);
        mix(at(MaterializeInput::ImageTables), table.size);
        mix(at(MaterializeInput::ImageTables), table.codes.Hash());
        mix(at(MaterializeInput::ImageTables), table.words.Hash());
    }
    mix(at(MaterializeInput::RegisteredViews), snapshot.registeredImages.size());
    for (const auto& view : snapshot.registeredImages) {
        mix(at(MaterializeInput::RegisteredViews), view.address);
        mix(at(MaterializeInput::RegisteredViews), view.allocationAddress);
        mix(at(MaterializeInput::RegisteredViews), view.backingSerial);
    }
    if (request.context.vertex) {
        const auto& vertex = *request.context.vertex;
        const auto count = std::min<std::size_t>(vertex.resourcesNum, vertex.resources.size());
        mix(at(MaterializeInput::VertexInputs), count);
        for (std::size_t index = 0; index < count; ++index) {
            for (const auto field : vertex.resources[index].fields) mix(at(MaterializeInput::VertexInputs), field);
        }
    }
    return hashes;
}

MaterializeLog::MaterializeLog(std::size_t programLimit) : programLimit(programLimit) {}

void MaterializeLog::Note(std::uint64_t program, const MaterializeInputHashes& inputs, double ms) {
    std::lock_guard lock(mutex);
    ++counts.calls;
    const auto found = last.find(program);
    if (ms >= SlowMaterializeMs) {
        ++counts.slow;
        counts.slowMs += ms;
        if (ms > counts.slowestMs) {
            counts.slowestMs = ms;
            counts.slowestProgram = program;
        }
        if (found == last.end()) {
            ++counts.firstSeen;
        } else {
            bool changed = false;
            for (std::size_t input = 0; input < inputs.size(); ++input) {
                if (found->second[input] == inputs[input]) continue;
                ++counts.changed[input];
                changed = true;
            }
            if (!changed) ++counts.unchanged;
        }
    }
    if (found != last.end()) {
        found->second = inputs;
        return;
    }
    if (last.size() >= programLimit) last.clear();
    last.emplace(program, inputs);
}

MaterializeLog::Counts MaterializeLog::Take() {
    std::lock_guard lock(mutex);
    return std::exchange(counts, Counts{});
}

std::string MaterializeLog::Line(const Counts& counts) {
    static constexpr std::array<const char*, static_cast<std::size_t>(MaterializeInput::Count)> names{"image addresses", "other image words", "buffer addresses", "other buffer words", "samplers", "user data", "flattened SRT", "image tables", "registered image views", "vertex inputs"};
    char head[256];
    std::snprintf(head, sizeof(head), "[materialize] (10 s): %llu shader stages materialized, %llu took %.1f ms or more, %.1f ms in all; what the slow ones changed since their program's previous capture:", static_cast<unsigned long long>(counts.calls), static_cast<unsigned long long>(counts.slow), SlowMaterializeMs, counts.slowMs);
    std::string line = head;
    for (std::size_t input = 0; input < names.size(); ++input) line += std::string(" ") + names[input] + " " + std::to_string(counts.changed[input]) + ",";
    char tail[192];
    std::snprintf(tail, sizeof(tail), " none of these %llu, first capture of their program %llu; slowest program 0x%llx in %.1f ms\n", static_cast<unsigned long long>(counts.unchanged), static_cast<unsigned long long>(counts.firstSeen), static_cast<unsigned long long>(counts.slowestProgram), counts.slowestMs);
    return line + tail;
}

std::string SlowDispatchLookupLine(const SlowDispatchLookup& slow, std::uint64_t suppressed) {
    char drain[256];
    if (slow.drainSite != nullptr) {
        char committer[96] = "the committer was idle";
        if (slow.committerRunning) std::snprintf(committer, sizeof(committer), "the committer had run a %s commit for %.1f ms", slow.committerKind, slow.committerMs);
        std::snprintf(drain, sizeof(drain), "waited %.1f ms draining the queue-0 draw pipeline (site %s, %zu commits outstanding; when the drain began %s)", slow.drainMs, slow.drainSite, slow.queuedItems, committer);
    } else {
        std::snprintf(drain, sizeof(drain), "drained nothing");
    }
    char lookup[256];
    if (slow.entryFound) std::snprintf(lookup, sizeof(lookup), "an entry of %zu variants, %zu compared over %llu runs and %llu bytes, outcome %s", slow.variants, slow.compared, static_cast<unsigned long long>(slow.runs), static_cast<unsigned long long>(slow.bytes), slow.outcome);
    else std::snprintf(lookup, sizeof(lookup), "no entry");
    char line[768];
    std::snprintf(line, sizeof(line), "[dispatch-lookup] program 0x%llx: %.1f ms before its cache answer; it %s, then the lookup took %.1f ms and found %s%s\n", static_cast<unsigned long long>(slow.program), slow.drainMs + slow.lookupMs, drain, slow.lookupMs, lookup, suppressed != 0 ? (" (" + std::to_string(suppressed) + " slow lookups not printed since the last line)").c_str() : "");
    return line;
}

SlowLineLimiter::SlowLineLimiter(std::chrono::steady_clock::duration interval) : interval(interval) {}

std::optional<std::uint64_t> SlowLineLimiter::Allow(std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex);
    if (last && now - *last < interval) {
        ++suppressed;
        return std::nullopt;
    }
    last = now;
    return std::exchange(suppressed, 0);
}

void NoteSlowDispatchLookup(const SlowDispatchLookup& slow) {
    static SlowLineLimiter limiter(std::chrono::seconds(1));
    if (slow.drainMs + slow.lookupMs < SlowDispatchLookupMs) return;
    if (const auto suppressed = limiter.Allow(std::chrono::steady_clock::now())) AgcDriver::ProfilePrint_nid_no_patch("%s", SlowDispatchLookupLine(slow, *suppressed).c_str());
}

std::optional<std::int64_t> HostMemoryRemainder(const HostMemorySample& sample) {
    if (!sample.privateBytes || !sample.guestPrivateBytes) return std::nullopt;
    const auto counted = *sample.guestPrivateBytes + sample.dispatchBytes + sample.drawBytes + sample.compileChargedBytes + sample.resultMemoBytes + sample.resultMemoTableBytes + sample.resourcePlanBytes;
    return static_cast<std::int64_t>(*sample.privateBytes) - static_cast<std::int64_t>(counted);
}

std::string HostMemoryLine(const HostMemorySample& sample) {
    const auto mib = [](std::optional<std::uint64_t> bytes) { return bytes ? std::to_string(*bytes >> 20u) + " MiB" : std::string("unknown"); };
    std::string line = "[host-memory] (10 s): private " + mib(sample.privateBytes) + ", working set " + mib(sample.workingSetBytes) + " (shared or file-backed " + mib(sample.sharedResidentBytes) + ")";
    line += "; guest arena committed " + mib(sample.guestPrivateBytes) + " private and " + mib(sample.guestMappedBytes) + " mapped in " + std::to_string(sample.guestRegions) + " regions";
    line += "; dispatch cache " + std::to_string(sample.dispatchEntries) + " entries " + mib(sample.dispatchBytes);
    line += ", draw cache " + std::to_string(sample.drawEntries) + " entries " + mib(sample.drawBytes);
    line += ", compiles in flight " + std::to_string(sample.compilesInFlight) + " charged " + mib(sample.compileChargedBytes);
    line += ", result memo " + mib(sample.resultMemoBytes) + " in tables of " + mib(sample.resultMemoTableBytes) + ", resource plans " + std::to_string(sample.resourcePlans) + " " + mib(sample.resourcePlanBytes);
    line += "; not subtracted: queue-0 commits outstanding " + std::to_string(sample.queuedCommits) + ", pipeline journal loaded " + mib(sample.journalLoadedBytes) + ", shader disk cache mapped " + mib(sample.diskCacheMappedBytes) + " (file views; SPIR-V taken out of the working set after module creation " + mib(sample.spirvReleasedBytes) + " in " + std::to_string(sample.spirvReleases) + " releases, " + std::to_string(sample.spirvReleaseRefusals) + " not file-backed), host imports " + mib(sample.hostImportBytes) + " (guest memory" + (sample.hostImportCensus.empty() ? std::string() : "; " + sample.hostImportCensus) + ")";
    if (!sample.pipelineMemory.empty()) line += "; " + sample.pipelineMemory;
    if (sample.recompilerHeld) {
        const auto& held = *sample.recompilerHeld;
        const auto count = [](std::uint64_t value) { return std::to_string(value); };
        line += "; recompiler maps (not subtracted; entries, keys, code and own SPIR-V counted when made): " + count(held.sources) + " sources " + mib(held.sourceBytes) + ", " + count(held.variants) + " variants " + mib(held.variantBytes) + " (SPIR-V in file views " + mib(held.variantMappedBytes) + " more), " + count(held.programs) + " IR programs held, " + count(held.preparedPlans) + " prepared binding plans " + mib(held.preparedPlanBytes) + ", " + count(held.preparedModules) + " prepared modules " + mib(held.preparedModuleBytes) + ", " + count(held.registrationModules) + " registration modules " + mib(held.registrationModuleBytes) + ", " + count(held.specializedModules) + " specialized modules " + mib(held.specializedModuleBytes);
    }
    const auto remainder = HostMemoryRemainder(sample);
    if (!remainder) {
        line += "; remainder unknown";
    } else {
        line += "; remainder " + std::to_string(*remainder / (std::int64_t{1} << 20)) + " MiB";
    }
    line += " (private minus guest private minus the caches, compiles, memo and plans above; it holds the Vulkan driver's pipelines and pipeline cache, the recompiler's sources, variants and prepared modules, and everything not counted)\n";
    return line;
}

bool HostMemoryLineEnabled() {
    static const bool enabled = [] {
        const char* text = std::getenv("APS5_HOST_MEMORY_LINE");
        return text != nullptr && *text != '\0' && *text != '0';
    }();
    return enabled;
}

namespace {

struct GuestCommit {
    std::optional<std::uint64_t> privateBytes;
    std::uint64_t mappedBytes = 0;
    std::uint64_t regions = 0;
};

GuestCommit SampleGuestArena() {
    GuestCommit commit;
#ifdef _WIN32
    std::uintptr_t base = 0;
    std::size_t bytes = 0;
    GuestArena::GuestArenaRange_nid_postfix(&base, &bytes);
    if (base == 0 || bytes == 0) return commit;
    std::uint64_t privateBytes = 0;
    for (auto at = base; at < base + bytes;) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0 || info.RegionSize == 0) break;
        const auto regionEnd = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        const auto end = std::min<std::uintptr_t>(regionEnd, base + bytes);
        if (info.State == MEM_COMMIT) {
            if (info.Type == MEM_PRIVATE) privateBytes += end - at;
            else commit.mappedBytes += end - at;
        }
        ++commit.regions;
        at = end;
    }
    commit.privateBytes = privateBytes;
#endif
    return commit;
}

struct HostMemoryReporter {
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    std::thread thread;
};

HostMemoryReporter& hostMemoryReporter() {
    static auto* reporter = new HostMemoryReporter();
    return *reporter;
}


}

ResidentSplit ReadResidentSplit() {
    ResidentSplit split;
#ifdef _WIN32
    struct CountersEx2 {
        PROCESS_MEMORY_COUNTERS_EX counters;
        SIZE_T privateWorkingSetSize;
        ULONG64 sharedCommitUsage;
    } counters{};
    counters.counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)) != 0 && counters.privateWorkingSetSize != 0) {
        split.privateBytes = counters.privateWorkingSetSize;
        split.sharedBytes = counters.counters.WorkingSetSize > counters.privateWorkingSetSize ? counters.counters.WorkingSetSize - counters.privateWorkingSetSize : 0u;
    }
#else
    if (std::FILE* status = std::fopen("/proc/self/status", "r")) {
        char line[256];
        std::uint64_t anonymousKb = 0, fileKb = 0, sharedKb = 0;
        bool found = false;
        while (std::fgets(line, sizeof(line), status) != nullptr) {
            unsigned long long value = 0;
            if (std::sscanf(line, "RssAnon: %llu kB", &value) == 1) {
                anonymousKb = value;
                found = true;
            } else if (std::sscanf(line, "RssFile: %llu kB", &value) == 1) {
                fileKb = value;
            } else if (std::sscanf(line, "RssShmem: %llu kB", &value) == 1) {
                sharedKb = value;
            }
        }
        std::fclose(status);
        if (found) {
            split.privateBytes = anonymousKb * 1024u;
            split.sharedBytes = (fileKb + sharedKb) * 1024u;
        }
    }
#endif
    return split;
}

HostMemorySample SampleHostMemory() {
    HostMemorySample sample;
    sample.privateBytes = ReadProcessPrivateBytes();
    sample.workingSetBytes = ReadProcessWorkingSetBytes();
    sample.sharedResidentBytes = ReadResidentSplit().sharedBytes;
    const auto released = Graphics::FileBackedReleases();
    sample.spirvReleases = released.releases;
    sample.spirvReleasedBytes = released.bytes;
    sample.spirvReleaseRefusals = released.refused;
    sample.pipelineMemory = Graphics::FormatPipelineMemory(Graphics::PipelineMemory());
    sample.recompilerHeld = ShaderRecompiler::RecompilerHeld();
    const auto guest = SampleGuestArena();
    sample.guestPrivateBytes = guest.privateBytes;
    sample.guestMappedBytes = guest.mappedBytes;
    sample.guestRegions = guest.regions;
    auto& driver = Driver::Get();
    const auto dispatch = driver.DispatchCacheSize();
    sample.dispatchEntries = dispatch.entries;
    sample.dispatchBytes = dispatch.variantBytes;
    const auto draw = driver.DrawCacheSize();
    sample.drawEntries = draw.entries;
    sample.drawBytes = draw.variantBytes;
    const auto [compiles, charged] = PipelineCompileMemory().InFlight();
    sample.compilesInFlight = compiles;
    sample.compileChargedBytes = charged;
    sample.resultMemoBytes = ShaderRecompiler::ResultMemoBytes();
    sample.resultMemoTableBytes = ShaderRecompiler::ResultMemoTableBytes();
    const auto plans = ShaderRecompiler::ResourcePlanTotals();
    sample.resourcePlanBytes = plans.heldBytes;
    sample.resourcePlans = plans.heldPlans;
    sample.queuedCommits = DrawPipeline::Queue0().Outstanding();
    sample.journalLoadedBytes = Graphics::PipelineJournalTotals().loadedBytes;
    sample.diskCacheMappedBytes = ShaderRecompiler::ShaderDiskCache::MappedBytes();
    sample.hostImportBytes = Graphics::HostImportLiveBytes();
    return sample;
}

AddressCensus CensusOfRegions(std::span<const AddressRegion> committed, std::uint64_t arenaBase, std::uint64_t arenaBytes) {
    static constexpr std::array<std::uint64_t, CensusSizeClasses - 1> limits{std::uint64_t{1} << 20u, std::uint64_t{16} << 20u, std::uint64_t{256} << 20u, std::uint64_t{1} << 30u};
    AddressCensus census;
    census.regions = committed.size();
    for (const auto& region : committed) {
        const auto end = region.base + region.bytes;
        const auto inside = region.base < arenaBase + arenaBytes && end > arenaBase ? std::min(end, arenaBase + arenaBytes) - std::max(region.base, arenaBase) : 0u;
        const auto outside = region.bytes - inside;
        if (region.resident) census.residencyKnown = true;
        const auto note = [&](ViewResidency& views, std::uint64_t mapped) {
            ++views.views;
            views.mapped += mapped;
            views.resident += region.resident.value_or(0);
        };
        if (region.kind == RegionKind::Image) {
            census.image += region.bytes;
            note(census.images, region.bytes);
            continue;
        }
        if (region.kind == RegionKind::Mapped) {
            census.arenaMapped += inside;
            census.outsideMapped += outside;
            if (inside != 0) note(census.arenaViews, region.bytes);
            else if (region.source == ViewSource::DiskCache) note(census.diskCacheViews, region.bytes);
            else if (region.source == ViewSource::Section) note(census.sectionViews, region.bytes);
            else note(census.fileViews, region.bytes);
            continue;
        }
        census.arenaPrivate += inside;
        if (outside == 0) continue;
        census.outsidePrivate += outside;
        const auto bucket = static_cast<std::size_t>(std::upper_bound(limits.begin(), limits.end(), outside) - limits.begin());
        census.privateClassBytes[bucket] += outside;
        ++census.privateClassRegions[bucket];
        census.largestPrivate.push_back(outside);
        std::sort(census.largestPrivate.begin(), census.largestPrivate.end(), std::greater<>());
        if (census.largestPrivate.size() > CensusLargest) census.largestPrivate.pop_back();
    }
    return census;
}

std::string HostCensusLine(const AddressCensus& census) {
    const auto mib = [](std::uint64_t bytes) { return std::to_string(bytes >> 20u) + " MiB"; };
    static constexpr std::array<const char*, CensusSizeClasses> classes{"under 1 MiB", "1-16 MiB", "16-256 MiB", "256 MiB-1 GiB", "1 GiB or more"};
    std::string line = "[host-census] " + std::to_string(census.regions) + " committed regions walked in " + std::to_string(static_cast<long long>(census.walkMs)) + " ms: guest arena " + mib(census.arenaPrivate) + " private and " + mib(census.arenaMapped) + " mapped; outside it " + mib(census.outsidePrivate) + " private, " + mib(census.outsideMapped) + " mapped, " + mib(census.image) + " in loaded images";
    line += "; private outside the arena by region size:";
    for (std::size_t bucket = 0; bucket < CensusSizeClasses; ++bucket) line += std::string(bucket == 0 ? " " : ", ") + classes[bucket] + " " + std::to_string(census.privateClassRegions[bucket]) + " regions " + mib(census.privateClassBytes[bucket]);
    line += "; largest private regions outside the arena:";
    for (std::size_t index = 0; index < census.largestPrivate.size(); ++index) line += std::string(index == 0 ? " " : ", ") + mib(census.largestPrivate[index]);
    if (census.largestPrivate.empty()) line += " none";
    line += census.heaps ? "; " + std::to_string(*census.heaps) + " process heaps " + mib(census.heapCommitted) + " committed, " + mib(census.heapAllocated) + " allocated" : std::string("; process heaps unknown");
    line += "; resident: " + (census.privateResident ? mib(*census.privateResident) : std::string("unknown")) + " private, " + (census.sharedResident ? mib(*census.sharedResident) : std::string("unknown")) + " shared or file-backed";
    if (census.residencyKnown) {
        const auto views = [&](const char* name, const ViewResidency& residency) { return std::string(name) + " " + mib(residency.resident) + " of " + mib(residency.mapped) + " in " + std::to_string(residency.views) + " views"; };
        line += " (" + views("shader disk cache", census.diskCacheViews) + ", " + views("guest arena", census.arenaViews) + ", " + views("sections without a file", census.sectionViews) + ", " + views("other files", census.fileViews) + ", " + views("loaded images", census.images) + ")";
    } else {
        line += " (resident views unknown)";
    }
    line += "; graphics pipelines held " + std::to_string(census.graphicsPipelines) + "\n";
    return line;
}

AddressCensus TakeHostCensus() {
    return TakeHostCensus(ShaderRecompiler::ShaderDiskCache::Enabled() ? ShaderRecompiler::ShaderDiskCache::EntryDirectory() : std::filesystem::path{});
}

namespace {

#ifdef _WIN32
std::wstring lowered(std::wstring text) {
    for (auto& character : text) {
        if (character == L'/') character = L'\\';
        else if (character >= L'A' && character <= L'Z') character = static_cast<wchar_t>(character - L'A' + L'a');
    }
    return text;
}

std::wstring cacheDirectoryTail(const std::filesystem::path& directory) {
    if (directory.empty()) return {};
    std::error_code error;
    auto absolute = std::filesystem::absolute(directory, error);
    auto text = lowered((error ? directory : absolute).wstring());
    if (text.rfind(L"\\\\?\\", 0) == 0) text.erase(0, 4);
    if (text.size() >= 2 && text[1] == L':') text.erase(0, 2);
    while (!text.empty() && text.back() == L'\\') text.pop_back();
    return text.empty() ? std::wstring{} : text + L'\\';
}

ViewSource viewSource(const void* base, const std::wstring& cacheTail) {
    wchar_t name[1024];
    const DWORD length = K32GetMappedFileNameW(GetCurrentProcess(), const_cast<void*>(base), name, static_cast<DWORD>(std::size(name)));
    if (length == 0) return ViewSource::Section;
    const auto text = lowered(std::wstring(name, length));
    return !cacheTail.empty() && text.find(cacheTail) != std::wstring::npos ? ViewSource::DiskCache : ViewSource::File;
}

std::vector<ULONG_PTR> workingSetPages() {
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof(counters);
    std::size_t entries = (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0 ? counters.WorkingSetSize / 4096u : 0u) + 65536u;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::vector<ULONG_PTR> buffer(entries + 1u);
        if (K32QueryWorkingSet(GetCurrentProcess(), buffer.data(), static_cast<DWORD>(std::min<std::size_t>(buffer.size() * sizeof(ULONG_PTR), 0xffffffffu)))) {
            const auto count = std::min<std::size_t>(buffer[0], buffer.size() - 1u);
            std::vector<ULONG_PTR> pages(buffer.begin() + 1, buffer.begin() + 1 + static_cast<std::ptrdiff_t>(count));
            for (auto& page : pages) page >>= 12u;
            std::sort(pages.begin(), pages.end());
            return pages;
        }
        if (GetLastError() != ERROR_BAD_LENGTH) return {};
        entries = std::max<std::size_t>(entries * 2u, static_cast<std::size_t>(buffer[0]) + 65536u);
    }
    return {};
}
#else
ViewSource viewSource(std::string_view path, const std::string& cachePrefix) {
    if (!cachePrefix.empty() && path.rfind(cachePrefix, 0) == 0) return ViewSource::DiskCache;
    if (path.rfind("/memfd:", 0) == 0 || path.rfind("/dev/shm/", 0) == 0 || path.rfind("/SYSV", 0) == 0) return ViewSource::Section;
    return ViewSource::File;
}
#endif

}

AddressCensus TakeHostCensus(const std::filesystem::path& diskCacheDirectory) {
    const auto started = std::chrono::steady_clock::now();
    std::vector<AddressRegion> committed;
    std::uint64_t arenaBase = 0, arenaBytes = 0;
#ifdef _WIN32
    {
        std::uintptr_t base = 0;
        std::size_t bytes = 0;
        GuestArena::GuestArenaRange_nid_postfix(&base, &bytes);
        arenaBase = base;
        arenaBytes = bytes;
    }
    const auto cacheTail = cacheDirectoryTail(diskCacheDirectory);
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    for (auto at = reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress); at < reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress);) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0 || info.RegionSize == 0) break;
        const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
        if (info.State == MEM_COMMIT) {
            AddressRegion region{base, info.RegionSize, info.Type == MEM_IMAGE ? RegionKind::Image : info.Type == MEM_MAPPED ? RegionKind::Mapped : RegionKind::Private};
            const bool inArena = base < arenaBase + arenaBytes && base + info.RegionSize > arenaBase;
            if (region.kind == RegionKind::Mapped && !inArena) region.source = viewSource(info.BaseAddress, cacheTail);
            committed.push_back(region);
        }
        at = base + info.RegionSize;
    }
    if (const auto pages = workingSetPages(); !pages.empty()) {
        for (auto& region : committed) {
            const auto first = std::lower_bound(pages.begin(), pages.end(), static_cast<ULONG_PTR>(region.base >> 12u));
            const auto last = std::lower_bound(first, pages.end(), static_cast<ULONG_PTR>((region.base + region.bytes + 4095u) >> 12u));
            region.resident = static_cast<std::uint64_t>(last - first) * 4096u;
        }
    }
#else
    std::string cachePrefix;
    if (!diskCacheDirectory.empty()) {
        std::error_code error;
        const auto canonical = std::filesystem::weakly_canonical(diskCacheDirectory, error);
        cachePrefix = (error ? diskCacheDirectory : canonical).string();
        if (!cachePrefix.empty() && cachePrefix.back() != '/') cachePrefix += '/';
    }
    if (std::FILE* maps = std::fopen("/proc/self/smaps", "r")) {
        char line[4096];
        while (std::fgets(line, sizeof(line), maps) != nullptr) {
            unsigned long long first = 0, last = 0, offset = 0, inode = 0, rss = 0;
            char permissions[8]{};
            char device[16]{};
            int consumed = 0;
            if (std::sscanf(line, "%llx-%llx %7s %llx %15s %llu%n", &first, &last, permissions, &offset, device, &inode, &consumed) == 6) {
                std::string_view path(line + consumed);
                while (!path.empty() && (path.front() == ' ' || path.front() == '\t')) path.remove_prefix(1);
                while (!path.empty() && (path.back() == '\n' || path.back() == ' ')) path.remove_suffix(1);
                AddressRegion region{first, last - first, inode != 0 ? RegionKind::Mapped : RegionKind::Private};
                if (region.kind == RegionKind::Mapped) region.source = viewSource(path, cachePrefix);
                committed.push_back(region);
            } else if (!committed.empty() && std::sscanf(line, "Rss: %llu kB", &rss) == 1) {
                committed.back().resident = static_cast<std::uint64_t>(rss) * 1024u;
            }
        }
        std::fclose(maps);
    }
#endif
    auto census = CensusOfRegions(committed, arenaBase, arenaBytes);
#ifdef _WIN32
    if (const DWORD count = GetProcessHeaps(0, nullptr); count != 0) {
        std::vector<HANDLE> heaps(count);
        const auto got = GetProcessHeaps(count, heaps.data());
        std::uint64_t committedBytes = 0, allocatedBytes = 0;
        for (DWORD index = 0; index < got && index < count; ++index) {
            HEAP_SUMMARY summary{};
            summary.cb = sizeof(summary);
            if (!HeapSummary(heaps[index], 0, &summary)) continue;
            committedBytes += summary.cbCommitted;
            allocatedBytes += summary.cbAllocated;
        }
        census.heaps = got;
        census.heapCommitted = committedBytes;
        census.heapAllocated = allocatedBytes;
    }
#endif
    const auto resident = ReadResidentSplit();
    census.privateResident = resident.privateBytes;
    census.sharedResident = resident.sharedBytes;
    const auto store = Graphics::PipelineStoreTotals();
    census.graphicsPipelines = store.cached > store.evicted ? store.cached - store.evicted : 0u;
    census.walkMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return census;
}

void StartHostMemoryReporter() {
    if (!HostMemoryLineEnabled()) return;
    static std::once_flag started;
    std::call_once(started, [] {
        auto& reporter = hostMemoryReporter();
        reporter.thread = std::thread([&reporter] {
            std::unique_lock lock(reporter.mutex);
            std::uint64_t ticks = 0;
            std::uint64_t censusPrivate = 0;
            Graphics::HostImportCensus imports;
            while (!reporter.wake.wait_for(lock, std::chrono::seconds(10), [&] { return reporter.stopping; })) {
                lock.unlock();
                try {
                    auto sample = SampleHostMemory();
                    const auto census = Graphics::TakeHostImportCensus();
                    sample.hostImportCensus = Graphics::FormatHostImportCensus(census, imports);
                    imports = census;
                    AgcDriver::ProfilePrint_nid_no_patch("%s", HostMemoryLine(sample).c_str());
                    const auto privateBytes = sample.privateBytes.value_or(0);
                    if (ticks++ % 3u == 0u || privateBytes >= censusPrivate + (std::uint64_t{1} << 30u)) {
                        censusPrivate = privateBytes;
                        AgcDriver::ProfilePrint_nid_no_patch("%s", HostCensusLine(TakeHostCensus()).c_str());
                    }
                } catch (const std::exception&) {
                }
                lock.lock();
            }
        });
    });
}

void StopHostMemoryReporter() {
    auto& reporter = hostMemoryReporter();
    {
        std::lock_guard lock(reporter.mutex);
        reporter.stopping = true;
    }
    reporter.wake.notify_all();
    if (reporter.thread.joinable()) reporter.thread.join();
}

void NoteMaterialize(std::uint64_t program, const ShaderRecompiler::ResourceSnapshot& snapshot, const ShaderRecompiler::RecompileRequest& request, double ms) {
    static MaterializeLog log(8192);
    static std::atomic<std::chrono::steady_clock::rep> nextReport{0};
    log.Note(program, HashMaterializeInputs(snapshot, request), ms);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto due = nextReport.load(std::memory_order_relaxed);
    if (now < due || !nextReport.compare_exchange_strong(due, now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(10)).count(), std::memory_order_relaxed)) return;
    if (due == 0) return;
    AgcDriver::ProfilePrint_nid_no_patch("%s", MaterializeLog::Line(log.Take()).c_str());
}

SlidingWaitBudget::SlidingWaitBudget(Clock::duration perWait, Clock::duration window, Clock::duration total) : perWait(perWait), window(window), total(total) {}

SlidingWaitBudget::Grant SlidingWaitBudget::Take(Clock::time_point now) {
    std::lock_guard lock(mutex);
    const auto from = now - window;
    std::erase_if(waits, [from](const auto& wait) { return wait.second.second <= from; });
    Clock::duration used{};
    for (const auto& [id, wait] : waits) used += wait.second - std::max(wait.first, from);
    if (used >= total) return {};
    const auto allowed = std::min(perWait, total - used);
    const auto id = nextId++;
    waits.emplace(id, std::make_pair(now, now + allowed));
    return {id, allowed};
}

void SlidingWaitBudget::Finish(const Grant& grant, Clock::time_point end) {
    std::lock_guard lock(mutex);
    const auto found = waits.find(grant.id);
    if (found == waits.end()) return;
    if (end <= found->second.first) waits.erase(found);
    else found->second.second = end;
}

SlidingWaitBudget& ComputePipelineWaitBudget() {
    static auto* budget = new SlidingWaitBudget(AsyncComputeWait(), std::chrono::seconds(10), 2 * AsyncComputeWait());
    return *budget;
}

namespace {

struct BackgroundWaitTag;

struct BackgroundWaitBudget {
    std::mutex mutex;
    std::chrono::steady_clock::time_point windowStart{};
    std::chrono::steady_clock::duration spent{};
};

BackgroundWaitBudget& backgroundWaitBudget() {
    static auto* budget = new BackgroundWaitBudget();
    return *budget;
}

constexpr auto BackgroundWaitWindow = std::chrono::seconds(10);

std::chrono::steady_clock::duration takeBackgroundWait() {
    auto& budget = backgroundWaitBudget();
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(budget.mutex);
    if (now - budget.windowStart >= BackgroundWaitWindow) {
        budget.windowStart = now;
        budget.spent = {};
    }
    const std::chrono::steady_clock::duration allowance = 2 * AsyncDispatchWait();
    return budget.spent < allowance ? std::min<std::chrono::steady_clock::duration>(AsyncDispatchWait(), allowance - budget.spent) : std::chrono::steady_clock::duration{};
}

void spendBackgroundWait(std::chrono::steady_clock::duration waited) {
    auto& budget = backgroundWaitBudget();
    std::lock_guard lock(budget.mutex);
    budget.spent += waited;
}

struct DroppedDispatches {
    std::mutex mutex;
    std::map<std::uint64_t, std::uint64_t> dropped;
};

DroppedDispatches& droppedDispatches() {
    static auto* dropped = new DroppedDispatches();
    return *dropped;
}

}

BackgroundWaitScope::BackgroundWaitScope() : previous(HostThreadSlot<bool, BackgroundWaitTag>::Get()) {
    HostThreadSlot<bool, BackgroundWaitTag>::Set(true);
}

BackgroundWaitScope::~BackgroundWaitScope() {
    HostThreadSlot<bool, BackgroundWaitTag>::Set(previous);
}

bool AwaitBackgroundJob(std::mutex& mutex, const bool& finished, bool& waited, bool expected) {
    {
        std::lock_guard lock(mutex);
        if (finished == expected) return true;
        if (waited || !HostThreadSlot<bool, BackgroundWaitTag>::Get() || AsyncDispatchWait().count() <= 0) return false;
        waited = true;
    }
    const auto allowed = takeBackgroundWait();
    if (allowed <= std::chrono::steady_clock::duration{}) return false;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + allowed;
    bool done = false;
    while (true) {
        {
            std::lock_guard lock(mutex);
            done = finished == expected;
        }
        if (done || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    spendBackgroundWait(std::chrono::steady_clock::now() - start);
    return done;
}

namespace {

std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(SkippedDispatch::Count)> skippedDispatches{};

}

void NoteSkippedDispatch(SkippedDispatch why) {
    skippedDispatches[static_cast<std::size_t>(why)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t SkippedDispatches(SkippedDispatch why) {
    return skippedDispatches[static_cast<std::size_t>(why)].load(std::memory_order_relaxed);
}

void NoteDispatchDropped(std::uint64_t address) {
    NoteSkippedDispatch(SkippedDispatch::ShaderPreparing);
    auto& dropped = droppedDispatches();
    std::lock_guard lock(dropped.mutex);
    if (dropped.dropped[address]++ == 0) std::fprintf(stderr, "[dispatch] dropping the dispatches of compute shader 0x%llx while its shader is prepared in the background (APS5_ASYNC_DRAW_COMPILE)\n", static_cast<unsigned long long>(address));
}

void NoteDispatchRecorded(std::uint64_t address) {
    auto& dropped = droppedDispatches();
    std::lock_guard lock(dropped.mutex);
    if (dropped.dropped.empty()) return;
    const auto found = dropped.dropped.find(address);
    if (found == dropped.dropped.end()) return;
    std::fprintf(stderr, "[dispatch] compute shader 0x%llx: its shader is prepared after %llu dropped dispatches\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(found->second));
    dropped.dropped.erase(found);
}

namespace {

struct RefusedShaders {
    std::mutex mutex;
    std::set<std::uint64_t> reported;
};

RefusedShaders& refusedShaders() {
    static auto& shaders = *new RefusedShaders;
    return shaders;
}

}

void ReportRefusedDraw(const RefusedDraw& refused) {
    auto& shaders = refusedShaders();
    {
        std::lock_guard lock(shaders.mutex);
        if (!shaders.reported.insert(refused.address).second) return;
    }
    const std::string_view what = refused.what();
    const auto line = what.substr(0, what.find('\n'));
    std::fprintf(stderr, "[gpu] APS5_SKIP_REFUSED_DRAWS: skipping the draws that use shader 0x%llx: %.*s\n", static_cast<unsigned long long>(refused.address), static_cast<int>(line.size()), line.data());
}

void ReportRejectedDraw(std::string_view reason) {
    static std::mutex mutex;
    static std::set<std::string, std::less<>> reported;
    const auto line = reason.substr(0, reason.find('\n'));
    {
        std::lock_guard lock(mutex);
        if (!reported.emplace(line).second) return;
    }
    std::fprintf(stderr, "[gpu] APS5_SKIP_REFUSED_DRAWS: skipping the draws rejected with: %.*s\n", static_cast<int>(line.size()), line.data());
}

bool SkipRefusedDispatches() {
    static const bool skip = std::getenv("APS5_SKIP_REFUSED_DISPATCHES") != nullptr;
    return skip;
}

void ReportRefusedDispatch(std::uint64_t address, std::string_view reason) {
    NoteSkippedDispatch(SkippedDispatch::Refused);
    auto& shaders = refusedShaders();
    {
        std::lock_guard lock(shaders.mutex);
        if (!shaders.reported.insert(address).second) return;
    }
    const auto line = reason.substr(0, reason.find('\n'));
    std::fprintf(stderr, "[gpu] APS5_SKIP_REFUSED_DISPATCHES: skipping the dispatches that use shader 0x%llx: %.*s\n", static_cast<unsigned long long>(address), static_cast<int>(line.size()), line.data());
}

bool RefusedDispatch(std::uint64_t address) {
    if (!SkipRefusedDispatches()) return false;
    auto& shaders = refusedShaders();
    std::lock_guard lock(shaders.mutex);
    return shaders.reported.contains(address);
}

std::size_t MaxComputeSpirvWords() {
    static const std::size_t words = [] {
        const char* text = std::getenv("APS5_MAX_COMPUTE_SPIRV_WORDS");
        return text != nullptr ? static_cast<std::size_t>(std::strtoull(text, nullptr, 10)) : std::size_t{0};
    }();
    return words;
}

std::optional<std::size_t> RefusedShaderCount() {
    if (!SkipRefusedDraws() && !SkipRefusedDispatches()) return std::nullopt;
    auto& shaders = refusedShaders();
    std::lock_guard lock(shaders.mutex);
    return shaders.reported.size();
}

void require(bool condition, const char* reason) {
    if (!condition) {
        throw std::runtime_error(std::string("AGC driver: ") + reason);
    }
}

std::uint32_t readRegister(const Registers& registers, std::uint32_t offset) {
    const auto it = registers.find(offset);
    require(it != registers.end(), "required shader register has not been written");
    return it->second;
}

std::uint32_t readUserData(const Registers& shader, std::uint32_t offset) {
    const auto it = shader.find(offset);
    return it == shader.end() ? 0u : it->second;
}

}
