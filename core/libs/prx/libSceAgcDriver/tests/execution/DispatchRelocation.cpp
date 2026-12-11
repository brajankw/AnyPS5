#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using AgcDriver::DriverDetail::Driver;

constexpr std::array<std::uint32_t, 7> Code{0xf4080100u, 0xfa000000u, 0xbf8cc07fu, 0x7e020280u, 0xe0702000u, 0x80010100u, 0xbf810000u};
constexpr std::size_t FirstSrt = 4096;
constexpr std::size_t MovedSrt = 4352;
constexpr std::size_t OtherSrt = 4608;
constexpr std::size_t OutputOffset = 8192;
constexpr std::size_t BlockBytes = 65536;

class GuestBlock {
public:
    GuestBlock() {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(BlockBytes, 65536));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, BlockBytes, PAGE_READWRITE, BlockBytes);
#else
        void* mapped = mmap(nullptr, BlockBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped != MAP_FAILED) {
            block = static_cast<std::uint8_t*>(mapped);
            GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(block, BlockBytes);
        }
#endif
        Require(block != nullptr, "dispatch relocation: cannot allocate the guest block");
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint64_t At(std::size_t offset) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }
    std::uint8_t* Bytes(std::size_t offset) const { return block + offset; }

private:
    std::uint8_t* block = nullptr;
};

std::vector<std::uint32_t> Pm4(std::uint32_t opcode, std::initializer_list<std::uint32_t> body) {
    std::vector<std::uint32_t> words{0xc0000000u | (static_cast<std::uint32_t>(body.size() - 1) << 16u) | (opcode << 8u)};
    words.insert(words.end(), body);
    return words;
}

void WriteSrt(const GuestBlock& block, std::size_t at, std::uint32_t records) {
    const auto address = block.At(OutputOffset);
    const std::array<std::uint32_t, 4> words{static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (4u << 16u), records, 0x00014204u};
    std::memcpy(block.Bytes(at), words.data(), sizeof(words));
}

void Dispatch(const GuestBlock& block, std::size_t srtAt) {
    const auto kernel = block.At(0);
    const auto srt = block.At(srtAt);
    std::vector<std::uint32_t> words;
    for (const auto& packet : {Pm4(0x76, {0x20c, static_cast<std::uint32_t>(kernel >> 8u)}), Pm4(0x76, {0x20d, static_cast<std::uint32_t>(kernel >> 40u) & 0xffu}), Pm4(0x76, {0x207, 64}), Pm4(0x76, {0x208, 1}), Pm4(0x76, {0x209, 1}), Pm4(0x76, {0x213, 2u << 1u}), Pm4(0x76, {0x240, static_cast<std::uint32_t>(srt)}), Pm4(0x76, {0x241, static_cast<std::uint32_t>(srt >> 32u)}), Pm4(0x15, {1, 1, 1, 0x41})}) {
        words.insert(words.end(), packet.begin(), packet.end());
    }
    Packet dcb{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&dcb) == 0, "dispatch relocation: the dispatch submission failed");
    AgcDriverWaitIdle_nid_postfix();
}

struct Counts {
    std::uint64_t lookups = 0, absent = 0, equal = 0, learned = 0, found = 0, hits = 0, differing = 0, verified = 0;
};

Counts Take() {
    const auto counters = Driver::Get().DispatchCacheCounters();
    return {counters.lookups, counters.absent, counters.equal, counters.relocationLearned, counters.relocationFound, counters.relocationHits, counters.relocationDiffering, counters.relocationVerified};
}

Counts Since(const Counts& before) {
    const auto now = Take();
    return {now.lookups - before.lookups, now.absent - before.absent, now.equal - before.equal, now.learned - before.learned, now.found - before.found, now.hits - before.hits, now.differing - before.differing, now.verified - before.verified};
}

std::string Describe(const Counts& counts) {
    return std::to_string(counts.lookups) + " lookups, " + std::to_string(counts.absent) + " without an entry, " + std::to_string(counts.equal) + " equal, " + std::to_string(counts.learned) + " learned, " + std::to_string(counts.found) + " found by content, " + std::to_string(counts.hits) + " relocated hits, " + std::to_string(counts.differing) + " relocated misses, " + std::to_string(counts.verified) + " verified";
}

void Relocation(const GuestBlock& block, bool enabled, bool verify) {
    WriteSrt(block, FirstSrt, 64u);
    auto before = Take();
    Dispatch(block, FirstSrt);
    auto counts = Since(before);
    Require(counts.lookups == 1 && counts.absent == 1 && counts.hits == 0, "the first dispatch did not miss the empty cache: " + Describe(counts));
    Require(counts.learned == (enabled ? 1u : 0u), enabled ? "the first dispatch's user-data pointer was not learned as relocatable: " + Describe(counts) : "with relocation switched off a pointer was learned: " + Describe(counts));

    WriteSrt(block, MovedSrt, 64u);
    before = Take();
    Dispatch(block, MovedSrt);
    counts = Since(before);
    if (enabled) {
        Require(counts.absent == 1 && counts.found == 1 && counts.hits == 1, "a dispatch whose user-data pointer moved to the same table did not find and reuse the entry: " + Describe(counts));
        Require(counts.verified == (verify ? 1u : 0u), "the relocated hit was not built again and compared in full under APS5_VERIFY_DISPATCH_RELOCATION: " + Describe(counts));
    } else {
        Require(counts.absent == 1 && counts.found == 0 && counts.hits == 0, "with APS5_NO_DISPATCH_RELOCATION a moved pointer still found an entry: " + Describe(counts));
    }

    before = Take();
    Dispatch(block, MovedSrt);
    counts = Since(before);
    Require(counts.absent == 0 && counts.equal == 1 && counts.hits == 0, "the dispatch through the moved pointer did not hit by its own key the second time: " + Describe(counts));

    WriteSrt(block, OtherSrt, 65u);
    before = Take();
    Dispatch(block, OtherSrt);
    counts = Since(before);
    Require(counts.absent == 1 && counts.hits == 0 && counts.equal == 0, "a dispatch whose moved pointer leads to a different table reused an entry: " + Describe(counts));

    WriteSrt(block, MovedSrt, 66u);
    before = Take();
    Dispatch(block, MovedSrt);
    counts = Since(before);
    Require(counts.equal == 0 && counts.hits == 0, "a dispatch whose table changed under the same pointer reused the entry: " + Describe(counts));
    std::cout << "dispatch relocation (" << (enabled ? verify ? "verified" : "on" : "off") << "): checks passed\n";
}

}

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    try {
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
        }
        GuestBlock block;
        std::memcpy(block.Bytes(0), Code.data(), sizeof(Code));
        Relocation(block, std::getenv("APS5_NO_DISPATCH_RELOCATION") == nullptr, std::getenv("APS5_VERIFY_DISPATCH_RELOCATION") != nullptr);
        AgcDriverShutdown_nid_postfix();
        std::puts(mode.empty() ? "dispatch relocation test passed" : "dispatch relocation test passed in its mode");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        try { AgcDriverShutdown_nid_postfix(); } catch (...) {}
        return 1;
    }
}
