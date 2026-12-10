#include "prx/libSceAgcDriver/Execution/include/Float32OrderedCompareProbe.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver {
namespace {

using ShaderRecompiler::ShaderStage;

constexpr std::uint32_t CompareThreads = 32;
constexpr std::uint32_t CompareWords = 8;
constexpr std::uint32_t ArithmeticThreads = 64;
constexpr std::uint32_t ArithmeticInputs = 4;
constexpr std::uint32_t ArithmeticOutputs = 16;

struct CompareConstant {
    std::uint32_t bits;
    std::uint32_t inlineSource;
};

constexpr std::array<std::uint32_t, CompareThreads> CompareInput{
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007fffffu, 0x807fffffu, 0x00800000u, 0x80800000u,
    0x00800001u, 0x80800001u, 0x3f000000u, 0xbf000000u, 0x3effffffu, 0x3f000001u, 0xc0800000u, 0xc07fffffu,
    0xc0800001u, 0x3f800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00001u, 0x7f800001u, 0x7f7fffffu,
    0xff7fffffu, 0x00400000u, 0x80400000u, 0x0000ffffu, 0x3e800000u, 0xbe800000u, 0xff800567u, 0x7fc12345u,
};

constexpr std::array<CompareConstant, 9> CompareConstants{{
    {0x00000000u, 0x80u}, {0x80000000u, 0xffu}, {0x00000001u, 0xffu}, {0x807fffffu, 0xffu}, {0x3f000000u, 0xf0u},
    {0xc0800000u, 0xf7u}, {0x00800000u, 0xffu}, {0x7f800000u, 0xffu}, {0x7fc00000u, 0xffu},
}};

constexpr std::array<std::uint32_t, 12> ComparePredicates{0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x09u, 0x0au, 0x0bu, 0x0cu, 0x0du, 0x0eu};

constexpr std::array<std::uint32_t, 16> ArithmeticValues{
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x00800000u, 0x3f800000u, 0xbf800000u, 0x40000000u,
    0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u, 0x7fc12345u, 0xffc01234u, 0x7f800001u, 0xff800567u,
};

std::vector<std::uint32_t> BuildCompareCode(bool registerOperand) {
    std::vector<std::uint32_t> code{0x34020082u, 0x34060085u, 0xe0301000u, 0x80000401u, 0xbf8c3f70u, 0x7e2c0281u};
    for (std::uint32_t word = 0; word < CompareWords; ++word) code.push_back(0x7e000280u | ((30u + word) << 17));
    std::uint32_t bit = 0;
    for (const auto& constant : CompareConstants) {
        if (registerOperand) code.insert(code.end(), {0x7e2a02ffu, constant.bits});
        const std::uint32_t source = registerOperand ? 256u + 21u : constant.inlineSource;
        const bool literal = !registerOperand && source == 0xffu;
        for (const std::uint32_t predicate : ComparePredicates) {
            for (const bool constantFirst : {true, false}) {
                if (constantFirst) {
                    code.push_back(0x7c000000u | (predicate << 17) | (4u << 9) | source);
                } else {
                    code.push_back(0xd4000000u | (predicate << 16) | 106u);
                    code.push_back((source << 9) | (256u + 4u));
                }
                if (literal) code.push_back(constant.bits);
                const std::uint32_t accumulator = 30u + bit / 32u;
                code.push_back((0x01u << 25) | (20u << 17) | (22u << 9) | 0x80u);
                code.push_back(0xd4000000u | (0x36fu << 16) | accumulator);
                code.push_back(((256u + accumulator) << 18) | ((0x80u + bit % 32u) << 9) | (256u + 20u));
                ++bit;
            }
        }
    }
    for (std::uint32_t word = 0; word < CompareWords; ++word) code.insert(code.end(), {0xe0701000u | (word * 4u), 0x80010003u | ((30u + word) << 8)});
    code.push_back(0xbf810000u);
    return code;
}

std::vector<std::uint32_t> BuildArithmeticCode() {
    return {
        0x34020084u,
        0x34060086u,
        0xe0381000u, 0x80000401u,
        0xbf8c3f70u,
        0x06100b04u,
        0x10120b04u,
        0xd54b000au, 0x041a0b04u,
        0x1e160b04u,
        0x20180b04u,
        0x1e1a08f2u,
        0xd50f000eu, 0x0001e504u,
        0x201e0880u,
        0xd5100010u, 0x00010104u,
        0xd5570011u, 0x041a0b04u,
        0x062408f2u,
        0x10260880u,
        0xe0781000u, 0x80010803u,
        0xe0781010u, 0x80010c03u,
        0xe0781020u, 0x80011003u,
        0xbf810000u,
    };
}

std::array<std::uint32_t, 4> BufferDescriptor(const void* data, std::uint32_t bytes) {
    const auto address = reinterpret_cast<std::uintptr_t>(data);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), bytes, 0x31016facu};
}

std::vector<std::uint32_t> RunShader(VulkanDevice& device, ShaderRecompiler::SpirvTarget target, bool nativeCompare, const std::optional<ShaderRecompiler::ShaderFloatMode>& floatMode, std::uint32_t threads, std::uint32_t outputWordsPerThread, std::span<const std::uint32_t> code, std::span<const std::uint32_t> input) {
    std::vector<std::uint32_t> output(threads * outputWordsPerThread, 0xdeadbeefu);
    std::vector<std::uint32_t> userData(8, 0u);
    const auto inputDescriptor = BufferDescriptor(input.data(), static_cast<std::uint32_t>(input.size_bytes()));
    const auto outputDescriptor = BufferDescriptor(output.data(), static_cast<std::uint32_t>(output.size() * 4u));
    std::copy(inputDescriptor.begin(), inputDescriptor.end(), userData.begin());
    std::copy(outputDescriptor.begin(), outputDescriptor.end(), userData.begin() + 4);
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{{{reinterpret_cast<std::uintptr_t>(code.data()), std::as_bytes(code)}}};
    const ShaderRecompiler::ShaderComputeStageInfo compute{{threads, 1, 1}, 0u, {false, false, false}, false, 1};
    target.nativeOrderedF32Compare = nativeCompare;
    ShaderRecompiler::RecompileRequest request{
        {ShaderStage::Compute, reinterpret_cast<std::uintptr_t>(code.data()), code, 0, {}},
        {32, 0, userData, compute, std::nullopt, std::nullopt, memory},
        target,
        {0, 0, 0, 128}
    };
    request.useCache = false;
    request.context.floatMode = floatMode;
    const auto result = ShaderRecompiler::Recompile(request);
    device.Dispatch(result, 1, 1, 1, {}, reinterpret_cast<std::uintptr_t>(code.data()));
    device.WaitIdle();
    return output;
}

void CheckEqual(Float32OrderedCompareProbeResult& result, std::uint32_t wordsPerLane, const std::vector<std::uint32_t>& emulated, const std::vector<std::uint32_t>& native) {
    for (std::size_t index = 0; index < emulated.size(); ++index) {
        ++result.compared;
        if (emulated[index] == native[index]) continue;
        ++result.mismatches;
        if (!result.first) {
            result.first = Float32OrderedCompareMismatch{
                static_cast<std::uint32_t>(index / wordsPerLane),
                static_cast<std::uint32_t>(index % wordsPerLane),
                emulated[index],
                native[index],
            };
        }
    }
}

}

Float32OrderedCompareProbeResult ProbeFloat32OrderedCompare(VulkanDevice& device, const ShaderRecompiler::SpirvTarget& target) {
    Float32OrderedCompareProbeResult result;
    const std::array<std::optional<ShaderRecompiler::ShaderFloatMode>, 3> modes{
        std::nullopt,
        ShaderRecompiler::ShaderFloatMode{0xf0u, true, false, false},
        ShaderRecompiler::ShaderFloatMode{0x00u, false, true, false},
    };
    for (const bool registerOperand : {false, true}) {
        const auto code = BuildCompareCode(registerOperand);
        for (const auto& mode : modes) {
            const auto emulated = RunShader(device, target, false, mode, CompareThreads, CompareWords, code, CompareInput);
            const auto native = RunShader(device, target, true, mode, CompareThreads, CompareWords, code, CompareInput);
            CheckEqual(result, CompareWords, emulated, native);
        }
    }
    const auto arithmeticCode = BuildArithmeticCode();
    std::vector<std::uint32_t> arithmeticInput(ArithmeticThreads * ArithmeticInputs, 0u);
    for (std::uint32_t lane = 0; lane < ArithmeticThreads; ++lane) {
        arithmeticInput[lane * ArithmeticInputs + 0u] = ArithmeticValues[lane & 15u];
        arithmeticInput[lane * ArithmeticInputs + 1u] = ArithmeticValues[((lane >> 2u) + (lane & 3u) * 3u) & 15u];
        arithmeticInput[lane * ArithmeticInputs + 2u] = ArithmeticValues[(lane * 5u + 7u) & 15u];
        arithmeticInput[lane * ArithmeticInputs + 3u] = ArithmeticValues[(15u - (lane & 15u)) & 15u];
    }
    for (const auto& mode : modes) {
        const auto emulated = RunShader(device, target, false, mode, ArithmeticThreads, ArithmeticOutputs, arithmeticCode, arithmeticInput);
        const auto native = RunShader(device, target, true, mode, ArithmeticThreads, ArithmeticOutputs, arithmeticCode, arithmeticInput);
        CheckEqual(result, ArithmeticOutputs, emulated, native);
    }
    return result;
}

}
