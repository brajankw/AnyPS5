#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_PIPELINEMEMORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_PIPELINEMEMORY_HPP

#include <vulkan/vulkan.h>
#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace AgcDriver::Graphics {

enum class PipelineKind : std::uint8_t { Graphics, Compute, Count };

struct PipelineMemoryKind {
    std::uint64_t created = 0;
    std::int64_t createdBytes = 0;
    std::uint64_t createdAlone = 0;
    std::int64_t createdAloneBytes = 0;
    std::uint64_t createNanoseconds = 0;
    std::uint64_t destroyed = 0;
    std::int64_t destroyedBytes = 0;
};

struct PipelineMemoryTotals {
    std::array<PipelineMemoryKind, static_cast<std::size_t>(PipelineKind::Count)> kinds{};
    std::uint64_t destroyedUnknown = 0;
    std::uint64_t samples = 0;
    std::uint64_t sampleNanoseconds = 0;
    std::uint64_t failedSamples = 0;
};

using PrivateBytesReader = std::optional<std::uint64_t> (*)();

std::optional<std::uint64_t> QuickPrivateBytes();
PFN_vkGetDeviceProcAddr AccountPipelineMemory(VkDevice device, PFN_vkGetDeviceProcAddr resolver);
PipelineMemoryTotals PipelineMemory();
std::string FormatPipelineMemory(const PipelineMemoryTotals& totals);
void SetPipelineMemoryReader(PrivateBytesReader reader);

}

#endif
