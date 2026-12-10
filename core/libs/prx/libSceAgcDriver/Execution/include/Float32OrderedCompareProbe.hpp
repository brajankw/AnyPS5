#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FLOAT32ORDEREDCOMPAREPROBE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FLOAT32ORDEREDCOMPAREPROBE_HPP

#include "Recompiler.hpp"

#include <cstdint>
#include <optional>

namespace AgcDriver {

class VulkanDevice;

struct Float32OrderedCompareMismatch {
    std::uint32_t lane = 0;
    std::uint32_t word = 0;
    std::uint32_t emulated = 0;
    std::uint32_t native = 0;
};

struct Float32OrderedCompareProbeResult {
    std::uint32_t mismatches = 0;
    std::uint32_t compared = 0;
    std::optional<Float32OrderedCompareMismatch> first;
};

Float32OrderedCompareProbeResult ProbeFloat32OrderedCompare(VulkanDevice& device, const ShaderRecompiler::SpirvTarget& target);

}

#endif
