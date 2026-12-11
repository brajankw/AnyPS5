#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "Optimization/ResourceProgram.hpp"
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>

namespace AgcDriver::DriverDetail {

void Driver::verifyDataHit(const ShaderSnapshot& snapshot, std::size_t codeOffset, ShaderRecompiler::RecompileRequest request, std::span<const ShaderRecompiler::MemoryRegion> memory, std::uint64_t address, const DispatchVariant& variant, std::span<const std::uint32_t> liveWords, const ShaderRecompiler::RecompileResult& patched) {
    const auto fail = [&](const char* what, std::size_t position, std::size_t slot) {
        std::fprintf(stderr, "[dispatch-cache] APS5_VERIFY_DATA_HITS: %s disagrees (program 0x%llx, position %zu, slot %zu)\n", what, static_cast<unsigned long long>(address), position, slot);
        std::fflush(stderr);
        std::abort();
    };
    auto verifyMemory = std::make_shared<ShaderMemory>(memory, &queryPendingWrite, &observePendingWrite, hookWaitCounter(), &QueryPendingSpan);
    std::shared_ptr<const PreparedShaderState::UserDataLink> linking;
    auto invocation = InvocationFor(snapshot, codeOffset, request, false, &linking);
    const auto capture = CaptureInvocation(*verifyMemory, snapshot, codeOffset, request, invocation, &linking);
    const auto regions = verifyMemory->Regions();
    request.context.memory = regions;
    const auto result = invocation.Materialize(*capture);
    std::size_t position = 0, run = 0;
    for (const auto& region : dispatchRegions(memory, regions, linking.get())) {
        if (run >= variant.runs.size() || variant.runs[run].first != region.guestAddress || variant.runs[run].second != region.guestAddress + region.bytes.size()) fail("the read set", position, run);
        const auto count = region.bytes.size() / sizeof(std::uint32_t);
        if (position + count > liveWords.size() || std::memcmp(region.bytes.data(), liveWords.data() + position, region.bytes.size()) != 0) fail("the captured bytes", position, run);
        position += count;
        ++run;
    }
    if (run != variant.runs.size()) fail("the read set", position, run);
    if (result->variantId != patched.variantId) fail("the variant", 0, 0);
    if (result->bindings.size() != patched.bindings.size() || result->pushConstants != patched.pushConstants) fail("the bindings", 0, 0);
    for (std::size_t b = 0; b < result->bindings.size(); ++b) {
        const auto& fresh = result->bindings[b];
        const auto& reused = patched.bindings[b];
        if (fresh.kind != reused.kind || fresh.role != reused.role || fresh.binding != reused.binding || fresh.count != reused.count || fresh.guestDescriptor != reused.guestDescriptor) fail("the bindings", b, 0);
    }
    std::lock_guard cacheLock(dispatchCacheMutex);
    ++entryCounters.dataVerified;
}

void Driver::verifyRelocatedHit(const ShaderSnapshot& snapshot, std::size_t codeOffset, ShaderRecompiler::RecompileRequest request, std::span<const ShaderRecompiler::MemoryRegion> memory, std::uint64_t address, const DispatchVariant& variant, std::span<const std::uint32_t> liveWords, const ShaderRecompiler::RecompileResult& reused) {
    const auto fail = [&](const std::string& what) {
        char program[32];
        std::snprintf(program, sizeof(program), "0x%llx", static_cast<unsigned long long>(address));
        throw std::runtime_error("APS5_VERIFY_DISPATCH_RELOCATION: a relocated dispatch-cache hit of program " + std::string(program) + " differs from building the dispatch in full in " + what);
    };
    auto verifyMemory = std::make_shared<ShaderMemory>(memory, &queryPendingWrite, &observePendingWrite, hookWaitCounter(), &QueryPendingSpan);
    std::shared_ptr<const PreparedShaderState::UserDataLink> linking;
    auto invocation = InvocationFor(snapshot, codeOffset, request, false, &linking);
    const auto capture = CaptureInvocation(*verifyMemory, snapshot, codeOffset, request, invocation, &linking);
    const auto regions = verifyMemory->Regions();
    request.context.memory = regions;
    const auto result = invocation.Materialize(*capture);
    std::map<std::uint64_t, std::uint32_t> fresh, kept;
    for (const auto& region : dispatchRegions(memory, regions, linking.get())) {
        for (std::size_t word = 0; word < region.bytes.size() / sizeof(std::uint32_t); ++word) {
            std::uint32_t value = 0;
            std::memcpy(&value, region.bytes.data() + word * sizeof(std::uint32_t), sizeof(value));
            fresh[region.guestAddress + word * sizeof(std::uint32_t)] = value;
        }
    }
    std::size_t position = 0;
    for (const auto& [begin, end] : variant.runs) {
        for (auto at = begin; at < end; at += sizeof(std::uint32_t)) {
            if (position >= liveWords.size()) fail("the words it kept");
            kept[at] = liveWords[position++];
        }
    }
    if (fresh != kept) fail("the memory it read");
    if (result->variantId != reused.variantId || result->spirv.ContentHash() != reused.spirv.ContentHash() || result->specialization.size() != reused.specialization.size()) fail("the module");
    for (std::size_t index = 0; index < result->specialization.size(); ++index) {
        if (result->specialization[index].id != reused.specialization[index].id || result->specialization[index].value != reused.specialization[index].value) fail("the specialization");
    }
    if (result->pushConstants != reused.pushConstants) fail("the push data");
    if (result->imageTableRanges != reused.imageTableRanges || result->imageTableReadRanges != reused.imageTableReadRanges || result->imageTableShader != reused.imageTableShader || result->imageTableFaults != reused.imageTableFaults) fail("the image tables it reads");
    if (result->bindlessTables != reused.bindlessTables) fail("the bindless tables it registers");
    if (result->imageTablePoison.size() != reused.imageTablePoison.size()) fail("the image table poison");
    if (result->bindings.size() != reused.bindings.size()) fail("the bindings");
    for (std::size_t b = 0; b < result->bindings.size(); ++b) {
        const auto& left = result->bindings[b];
        const auto& right = reused.bindings[b];
        if (left.kind != right.kind || left.role != right.role || left.binding != right.binding || left.count != right.count || left.guestDescriptor != right.guestDescriptor) fail("binding " + std::to_string(b));
    }
    std::lock_guard cacheLock(dispatchCacheMutex);
    ++entryCounters.relocationVerified;
}

}
