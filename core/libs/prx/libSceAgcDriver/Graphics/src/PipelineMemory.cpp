#include "prx/libSceAgcDriver/Graphics/include/PipelineMemory.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace AgcDriver::Graphics {

namespace {

struct KindCounters {
    std::atomic<std::uint64_t> created{0};
    std::atomic<std::int64_t> createdBytes{0};
    std::atomic<std::uint64_t> createdAlone{0};
    std::atomic<std::int64_t> createdAloneBytes{0};
    std::atomic<std::uint64_t> createNanoseconds{0};
    std::atomic<std::uint64_t> destroyed{0};
    std::atomic<std::int64_t> destroyedBytes{0};
};

struct DeviceFunctions {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr resolver = nullptr;
    PFN_vkCreateGraphicsPipelines createGraphics = nullptr;
    PFN_vkCreateComputePipelines createCompute = nullptr;
    PFN_vkDestroyPipeline destroy = nullptr;
};

struct Accounting {
    std::array<KindCounters, static_cast<std::size_t>(PipelineKind::Count)> kinds;
    std::atomic<std::uint64_t> destroyedUnknown{0};
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> sampleNanoseconds{0};
    std::atomic<std::uint64_t> failedSamples{0};
    std::atomic<std::uint64_t> starts{0};
    std::atomic<std::uint64_t> active{0};
    std::atomic<PrivateBytesReader> reader{nullptr};
    std::mutex mutex;
    std::vector<DeviceFunctions> devices;
    std::unordered_map<VkPipeline, PipelineKind> pipelines;
};

Accounting& accounting() {
    static auto* state = new Accounting();
    return *state;
}

std::optional<std::uint64_t> sample() {
    auto& state = accounting();
    const auto reader = state.reader.load(std::memory_order_acquire);
    const auto started = std::chrono::steady_clock::now();
    auto bytes = reader != nullptr ? reader() : QuickPrivateBytes();
    state.sampleNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
    state.samples.fetch_add(1, std::memory_order_relaxed);
    if (!bytes) state.failedSamples.fetch_add(1, std::memory_order_relaxed);
    return bytes;
}

struct Window {
    std::uint64_t epoch = 0;
    std::uint64_t activeBefore = 0;
    std::optional<std::uint64_t> before;
    std::chrono::steady_clock::time_point started;

    Window() {
        auto& state = accounting();
        epoch = state.starts.fetch_add(1, std::memory_order_acq_rel) + 1u;
        activeBefore = state.active.fetch_add(1, std::memory_order_acq_rel);
        before = sample();
        started = std::chrono::steady_clock::now();
    }

    struct Closed {
        std::optional<std::int64_t> delta;
        bool alone = false;
        std::uint64_t nanoseconds = 0;
    };

    Closed Close() const {
        auto& state = accounting();
        Closed closed;
        closed.nanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        const auto after = sample();
        state.active.fetch_sub(1, std::memory_order_acq_rel);
        closed.alone = activeBefore == 0 && state.starts.load(std::memory_order_acquire) == epoch;
        if (before && after) closed.delta = static_cast<std::int64_t>(*after) - static_cast<std::int64_t>(*before);
        return closed;
    }
};

DeviceFunctions* findDevice(Accounting& state, VkDevice device) {
    for (auto& entry : state.devices) {
        if (entry.device == device) return &entry;
    }
    return state.devices.empty() ? nullptr : &state.devices.back();
}

template<typename TFunction>
TFunction realFunction(VkDevice device, TFunction DeviceFunctions::*member, const char* name) {
    auto& state = accounting();
    PFN_vkGetDeviceProcAddr resolver = nullptr;
    {
        std::lock_guard lock(state.mutex);
        auto* entry = findDevice(state, device);
        if (entry == nullptr) return nullptr;
        if (entry->device == device && entry->*member != nullptr) return entry->*member;
        resolver = entry->resolver;
    }
    const auto function = reinterpret_cast<TFunction>(resolver(device, name));
    std::lock_guard lock(state.mutex);
    if (auto* entry = findDevice(state, device); entry != nullptr && entry->device == device) entry->*member = function;
    return function;
}

void noteCreated(PipelineKind kind, std::uint32_t count, const VkPipeline* pipelines, VkResult result, const Window::Closed& closed) {
    auto& state = accounting();
    std::uint64_t made = 0;
    static_cast<void>(result);
    {
        std::lock_guard lock(state.mutex);
        for (std::uint32_t index = 0; pipelines != nullptr && index < count; ++index) {
            if (pipelines[index] == VK_NULL_HANDLE) continue;
            state.pipelines[pipelines[index]] = kind;
            ++made;
        }
    }
    if (made == 0) return;
    auto& counters = state.kinds[static_cast<std::size_t>(kind)];
    counters.created.fetch_add(made, std::memory_order_relaxed);
    counters.createNanoseconds.fetch_add(closed.nanoseconds, std::memory_order_relaxed);
    if (!closed.delta) return;
    counters.createdBytes.fetch_add(*closed.delta, std::memory_order_relaxed);
    if (!closed.alone) return;
    counters.createdAlone.fetch_add(made, std::memory_order_relaxed);
    counters.createdAloneBytes.fetch_add(*closed.delta, std::memory_order_relaxed);
}

VKAPI_ATTR VkResult VKAPI_CALL accountedCreateGraphics(VkDevice device, VkPipelineCache cache, std::uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
    const auto real = realFunction(device, &DeviceFunctions::createGraphics, "vkCreateGraphicsPipelines");
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const Window window;
    const auto result = real(device, cache, count, infos, allocator, pipelines);
    noteCreated(PipelineKind::Graphics, count, pipelines, result, window.Close());
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL accountedCreateCompute(VkDevice device, VkPipelineCache cache, std::uint32_t count, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
    const auto real = realFunction(device, &DeviceFunctions::createCompute, "vkCreateComputePipelines");
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const Window window;
    const auto result = real(device, cache, count, infos, allocator, pipelines);
    noteCreated(PipelineKind::Compute, count, pipelines, result, window.Close());
    return result;
}

VKAPI_ATTR void VKAPI_CALL accountedDestroy(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator) {
    const auto real = realFunction(device, &DeviceFunctions::destroy, "vkDestroyPipeline");
    if (real == nullptr) return;
    if (pipeline == VK_NULL_HANDLE) {
        real(device, pipeline, allocator);
        return;
    }
    auto& state = accounting();
    std::optional<PipelineKind> kind;
    {
        std::lock_guard lock(state.mutex);
        if (const auto found = state.pipelines.find(pipeline); found != state.pipelines.end()) {
            kind = found->second;
            state.pipelines.erase(found);
        }
    }
    const Window window;
    real(device, pipeline, allocator);
    const auto closed = window.Close();
    if (!kind) {
        state.destroyedUnknown.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto& counters = state.kinds[static_cast<std::size_t>(*kind)];
    counters.destroyed.fetch_add(1, std::memory_order_relaxed);
    if (closed.delta) counters.destroyedBytes.fetch_add(-*closed.delta, std::memory_order_relaxed);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL accountingDeviceProc(VkDevice device, const char* name) {
    if (name == nullptr) return nullptr;
    auto& state = accounting();
    PFN_vkGetDeviceProcAddr resolver = nullptr;
    {
        std::lock_guard lock(state.mutex);
        if (const auto* entry = findDevice(state, device)) resolver = entry->resolver;
    }
    if (resolver == nullptr) return nullptr;
    const auto real = resolver(device, name);
    if (real == nullptr) return nullptr;
    if (std::strcmp(name, "vkCreateGraphicsPipelines") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&accountedCreateGraphics);
    if (std::strcmp(name, "vkCreateComputePipelines") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&accountedCreateCompute);
    if (std::strcmp(name, "vkDestroyPipeline") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&accountedDestroy);
    return real;
}

std::string signedMib(std::int64_t bytes) {
    const auto mib = bytes / (std::int64_t{1} << 20);
    return (bytes >= 0 ? "+" : "-") + std::to_string(mib < 0 ? -mib : mib) + " MiB";
}

}

std::optional<std::uint64_t> QuickPrivateBytes() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)) == 0) return std::nullopt;
    return static_cast<std::uint64_t>(counters.PrivateUsage);
#else
    static const int statm = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    static const auto page = static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
    if (statm < 0) return std::nullopt;
    char text[128];
    const auto read = pread(statm, text, sizeof(text) - 1, 0);
    if (read <= 0) return std::nullopt;
    text[read] = '\0';
    unsigned long long size = 0, resident = 0, shared = 0;
    if (std::sscanf(text, "%llu %llu %llu", &size, &resident, &shared) != 3) return std::nullopt;
    return static_cast<std::uint64_t>(resident > shared ? resident - shared : 0u) * page;
#endif
}

PFN_vkGetDeviceProcAddr AccountPipelineMemory(VkDevice device, PFN_vkGetDeviceProcAddr resolver) {
    if (device == VK_NULL_HANDLE || resolver == nullptr) throw std::invalid_argument("AGC graphics: pipeline memory accounting needs a device and its resolver");
    auto& state = accounting();
    std::lock_guard lock(state.mutex);
    const auto found = std::find_if(state.devices.begin(), state.devices.end(), [&](const DeviceFunctions& entry) { return entry.device == device; });
    if (found != state.devices.end()) state.devices.erase(found);
    state.devices.push_back({device, resolver});
    return &accountingDeviceProc;
}

PipelineMemoryTotals PipelineMemory() {
    auto& state = accounting();
    PipelineMemoryTotals totals;
    for (std::size_t index = 0; index < totals.kinds.size(); ++index) {
        const auto& counters = state.kinds[index];
        auto& kind = totals.kinds[index];
        kind.created = counters.created.load(std::memory_order_relaxed);
        kind.createdBytes = counters.createdBytes.load(std::memory_order_relaxed);
        kind.createdAlone = counters.createdAlone.load(std::memory_order_relaxed);
        kind.createdAloneBytes = counters.createdAloneBytes.load(std::memory_order_relaxed);
        kind.createNanoseconds = counters.createNanoseconds.load(std::memory_order_relaxed);
        kind.destroyed = counters.destroyed.load(std::memory_order_relaxed);
        kind.destroyedBytes = counters.destroyedBytes.load(std::memory_order_relaxed);
    }
    totals.destroyedUnknown = state.destroyedUnknown.load(std::memory_order_relaxed);
    totals.samples = state.samples.load(std::memory_order_relaxed);
    totals.sampleNanoseconds = state.sampleNanoseconds.load(std::memory_order_relaxed);
    totals.failedSamples = state.failedSamples.load(std::memory_order_relaxed);
    return totals;
}

std::string FormatPipelineMemory(const PipelineMemoryTotals& totals) {
    static constexpr std::array<const char*, static_cast<std::size_t>(PipelineKind::Count)> names{"graphics", "compute"};
    std::string text = "pipelines made in process:";
    for (std::size_t index = 0; index < totals.kinds.size(); ++index) {
        const auto& kind = totals.kinds[index];
        const auto milliseconds = kind.created != 0 ? static_cast<double>(kind.createNanoseconds) / 1e6 / static_cast<double>(kind.created) : 0.0;
        char each[32];
        std::snprintf(each, sizeof(each), "%.1f", milliseconds);
        text += std::string(index == 0 ? " " : "; ") + names[index] + " " + std::to_string(kind.created) + " created, private " + signedMib(kind.createdBytes) + " across their creation (" + std::to_string(kind.createdAlone) + " created alone " + signedMib(kind.createdAloneBytes) + ", " + each + " ms each), " + std::to_string(kind.destroyed) + " destroyed " + signedMib(-kind.destroyedBytes) + ", net " + signedMib(kind.createdBytes - kind.destroyedBytes);
    }
    char cost[48];
    std::snprintf(cost, sizeof(cost), "%.2f", totals.samples != 0 ? static_cast<double>(totals.sampleNanoseconds) / 1e3 / static_cast<double>(totals.samples) : 0.0);
    text += "; " + std::to_string(totals.destroyedUnknown) + " destroyed that were made before the count; " + std::to_string(totals.samples) + " private-byte reads at " + cost + " us each, " + std::to_string(totals.failedSamples) + " failed";
    return text;
}

void SetPipelineMemoryReader(PrivateBytesReader reader) {
    accounting().reader.store(reader, std::memory_order_release);
}

}
