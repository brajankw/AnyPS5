#include "VulkanTestDevice.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

alignas(256) std::array<std::uint32_t, 9> WriterCode{0xf4080200u, 0xfa000000u, 0xbf8cc07fu, 0x7e000202u, 0x7e020203u, 0x7e040204u, 0xe07c0000u, 0x80020000u, 0xbf810000u};
alignas(256) std::array<std::uint32_t, 7> CounterCode{0xf4080200u, 0xfa000000u, 0xbf8cc07fu, 0x7e000281u, 0xe0c80000u, 0x80020000u, 0xbf810000u};

alignas(256) std::array<std::uint32_t, 4> Arguments{};
alignas(256) std::array<std::uint32_t, 4> ArgumentsDescriptor{};
alignas(256) std::array<std::uint32_t, 4> Counter{};
alignas(256) std::array<std::uint32_t, 4> CounterDescriptor{};
alignas(256) volatile std::uint32_t Done = 0;

constexpr std::uint32_t GroupCounts = 0x8041u;
constexpr std::uint32_t ThreadDimensions = 0x8061u;
constexpr std::uint32_t Compute = 0x20u;
constexpr std::uint32_t Stale = 7u;

std::uint32_t Low(const volatile void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::uint32_t High(const volatile void* pointer) {
    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)) >> 32u);
}

std::array<std::uint32_t, 4> Descriptor(const void* pointer, std::uint32_t bytes) {
    return {Low(pointer), High(pointer) & 0xffffu, bytes, 0x31016facu};
}

void SetShaderRegister(std::vector<std::uint32_t>& words, std::uint32_t offset, std::uint32_t value) {
    words.insert(words.end(), {0xc0017600u, offset, value});
}

void Program(std::vector<std::uint32_t>& words, const void* code, std::initializer_list<std::uint32_t> userData) {
    const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(code));
    SetShaderRegister(words, 0x20c, static_cast<std::uint32_t>(address >> 8u));
    SetShaderRegister(words, 0x20d, static_cast<std::uint32_t>(address >> 40u) & 0xffu);
    for (const std::uint32_t offset : {0x207u, 0x208u, 0x209u}) SetShaderRegister(words, offset, 1);
    SetShaderRegister(words, 0x212, 0);
    SetShaderRegister(words, 0x213, static_cast<std::uint32_t>(userData.size()) << 1u);
    std::uint32_t offset = 0x240;
    for (const auto value : userData) SetShaderRegister(words, offset++, value);
}

void Write(std::vector<std::uint32_t>& words, const std::array<std::uint32_t, 3>& counts) {
    Program(words, WriterCode.data(), {Low(ArgumentsDescriptor.data()), High(ArgumentsDescriptor.data()), counts[0], counts[1], counts[2]});
    words.insert(words.end(), {0xc0031500u, 1, 1, 1, GroupCounts});
}

void Finish(std::vector<std::uint32_t>& words, std::uint32_t value) {
    words.insert(words.end(), {0xc0033700u, 0x00100200u, Low(&Done), High(&Done), value});
}

void Submit(std::vector<std::uint32_t>& words, std::uint32_t value, const char* what) {
    Finish(words, value);
    Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    Require(sceAgcDriverSubmitAcb(Compute, &packet) == 0, std::string(what) + ": submit failed");
    AgcDriverWaitIdle_nid_postfix();
    Require(Done == value, std::string(what) + ": the submission did not finish");
}

struct Work {
    std::uint64_t frontEnds;
    std::uint64_t pipelines;
};

Work Measure() {
    return {ShaderRecompiler::FrontEndBuilds(), AgcDriver::VulkanDevice::ComputePipelineCounts().created};
}

Work Run(const char* name, const std::array<std::uint32_t, 3>& counts, std::uint32_t initiator, std::uint32_t serial) {
    std::vector<std::uint32_t> warmUp;
    Write(warmUp, counts);
    Submit(warmUp, serial * 2u, name);
    Require(Arguments[0] == counts[0] && Arguments[1] == counts[1] && Arguments[2] == counts[2], std::string(name) + ": the warm-up writer did not write the arguments");
    Arguments = {Stale, Stale, Stale, 0};
    Counter = {};
    const auto before = Measure();
    std::vector<std::uint32_t> words;
    Write(words, counts);
    Program(words, CounterCode.data(), {Low(CounterDescriptor.data()), High(CounterDescriptor.data())});
    words.insert(words.end(), {0xc0021102u, 1u, Low(Arguments.data()), High(Arguments.data())});
    words.insert(words.end(), {0xc0011600u, 0u, initiator});
    Submit(words, serial * 2u + 1u, name);
    const auto after = Measure();
    Require(Arguments[0] == counts[0] && Arguments[1] == counts[1] && Arguments[2] == counts[2], std::string(name) + ": the writer before the indirect dispatch did not write its arguments");
    const auto expected = counts[0] * counts[1] * counts[2];
    Require(Counter[0] == expected, std::string(name) + ": the indirect dispatch ran " + std::to_string(Counter[0]) + " threads, expected " + std::to_string(expected));
    Require(Counter[1] == 0 && Counter[2] == 0 && Counter[3] == 0, std::string(name) + ": the indirect dispatch wrote past its counter");
    return {after.frontEnds - before.frontEnds, after.pipelines - before.pipelines};
}

}

int main(int argc, char** argv) {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        device.reset();
        const bool off = argc > 1 && std::strcmp(argv[1], "--off") == 0;
        ArgumentsDescriptor = Descriptor(Arguments.data(), sizeof(Arguments));
        CounterDescriptor = Descriptor(Counter.data(), sizeof(Counter));
        const auto groups = Run("zero group count written by the dispatch before", {0u, 3u, 4u}, GroupCounts, 1);
        if (off) {
            Require(groups.frontEnds != 0 || groups.pipelines != 0, "with APS5_NO_EMPTY_INDIRECT_DISPATCH_SKIP an empty indirect dispatch was not built");
        } else {
            Require(groups.frontEnds == 0 && groups.pipelines == 0, "an indirect dispatch whose group count the dispatch before it zeroed was built (" + std::to_string(groups.frontEnds) + " front ends, " + std::to_string(groups.pipelines) + " compute pipelines)");
            const auto threads = Run("zero thread count written by the dispatch before", {2u, 0u, 4u}, ThreadDimensions, 2);
            Require(threads.frontEnds == 0 && threads.pipelines == 0, "an indirect dispatch whose thread count the dispatch before it zeroed was built (" + std::to_string(threads.frontEnds) + " front ends, " + std::to_string(threads.pipelines) + " compute pipelines)");
        }
        const auto counted = Run("nonzero counts written by the dispatch before", {2u, 3u, 4u}, GroupCounts, 3);
        if (!off) Require(counted.frontEnds != 0 || counted.pipelines != 0, "an indirect dispatch first run after its empty dispatches were skipped built nothing");
        std::cout << "empty indirect dispatch skip test passed" << (off ? " (skip off)" : "") << '\n';
        AgcDriverShutdown_nid_postfix();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        try {
            AgcDriverShutdown_nid_postfix();
        } catch (const std::exception& shutdownError) {
            std::cerr << shutdownError.what() << '\n';
        }
        return 1;
    }
}
