#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/FrameWaits.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::array<std::byte, 8> Bytes(std::uint32_t low, std::uint32_t high) {
    std::array<std::byte, 8> bytes{};
    std::memcpy(bytes.data(), &low, 4);
    std::memcpy(bytes.data() + 4, &high, 4);
    return bytes;
}

void Writers() {
    using AgcDriver::DriverDetail::LabelWriters;
    auto writers = std::make_unique<LabelWriters>();
    constexpr std::uint64_t address = 0x7f0000001000ull;
    Check(!writers->Find(address).has_value(), "an address nobody wrote has no writer");
    const auto bytes = Bytes(0x11, 0x22);
    writers->Note(address, bytes, 0x28, 0x49, 1000);
    const auto low = writers->Find(address);
    const auto high = writers->Find(address + 4);
    Check(low.has_value() && low->value == 0x11 && low->queue == 0x28 && low->opcode == 0x49 && low->ns == 1000, "the low dword of a label write keeps its writer");
    Check(high.has_value() && high->value == 0x22 && high->queue == 0x28, "the high dword of a label write keeps its writer");
    Check(!writers->Find(address + 8).has_value(), "the dword after the write has no writer");
    writers->Note(address, std::span(bytes).first(4), 0, 0x37, 2000);
    const auto later = writers->Find(address);
    Check(later.has_value() && later->queue == 0 && later->opcode == 0x37 && later->ns == 2000, "a later write replaces the writer");
    Check(writers->Find(address + 4)->ns == 1000, "a 4-byte write leaves the next dword's writer");
    std::array<std::byte, 128> wide{};
    writers->Note(address + 0x100, wide, 1, 0x50, 3000);
    Check(writers->Find(address + 0x100 + 60).has_value() && !writers->Find(address + 0x100 + 64).has_value(), "a write is kept for its first 64 bytes only");
    std::size_t kept = 0;
    for (std::uint64_t i = 0; i < 2 * LabelWriters::Slots; ++i) writers->Note(0x100000000ull + i * 4, std::span(bytes).first(4), 2, 0x49, 4000);
    for (std::uint64_t i = 0; i < 2 * LabelWriters::Slots; ++i) kept += writers->Find(0x100000000ull + i * 4).has_value() ? 1 : 0;
    Check(kept <= LabelWriters::Slots, "the table never holds more writers than it has slots");
    Check(writers->Evictions() != 0, "overfilling the table reports evictions");
}

std::size_t DirectMappedSlot(std::uint64_t address) {
    return static_cast<std::size_t>(((address >> 2u) * 0x9e3779b97f4a7c15ull) >> 52u) & 4095u;
}

void Collisions() {
    using AgcDriver::DriverDetail::LabelWriters;
    auto writers = std::make_unique<LabelWriters>();
    const auto bytes = Bytes(0x33, 0);
    constexpr std::uint64_t base = 0x7f0000002000ull;
    std::uint64_t partner = 0;
    for (std::uint64_t candidate = base + 4; partner == 0; candidate += 4) {
        if (DirectMappedSlot(candidate) == DirectMappedSlot(base)) partner = candidate;
    }
    writers->Note(base, std::span(bytes).first(4), 0, 0x49, 100);
    writers->Note(partner, std::span(bytes).first(4), 0x20, 0x37, 200);
    const auto first = writers->Find(base);
    const auto second = writers->Find(partner);
    Check(first.has_value() && first->queue == 0 && first->ns == 100, "a writer survives a later write to an address that shared its direct-mapped slot");
    Check(second.has_value() && second->queue == 0x20 && second->ns == 200, "the colliding writer is kept too");
    Check(writers->Evictions() == 0, "two writers in one set evict nothing");

    std::vector<std::uint64_t> set;
    for (std::uint64_t candidate = 0x100000000ull; set.size() < LabelWriters::Ways + 1; candidate += 4) {
        if (LabelWriters::SetOf(candidate) == LabelWriters::SetOf(0x100000000ull)) set.push_back(candidate);
    }
    auto full = std::make_unique<LabelWriters>();
    for (std::size_t i = 0; i < LabelWriters::Ways; ++i) full->Note(set[i], std::span(bytes).first(4), 0, 0x49, static_cast<std::int64_t>(1000 + i));
    std::size_t found = 0;
    for (std::size_t i = 0; i < LabelWriters::Ways; ++i) found += full->Find(set[i]).has_value() ? 1 : 0;
    Check(found == LabelWriters::Ways && full->Evictions() == 0, "every address of a full set is found exactly");
    full->Note(set[0], std::span(bytes).first(4), 0, 0x49, 5000);
    full->Note(set.back(), std::span(bytes).first(4), 0, 0x49, 6000);
    Check(full->Evictions() == 1, "one more address in a full set evicts one writer and counts it");
    Check(!full->Find(set[1]).has_value(), "the least recently written address is the one evicted");
    Check(full->Find(set[0]).has_value() && full->Find(set.back()).has_value(), "the rewritten and the new address are kept");
}

void Labels() {
    std::uint32_t label = 0;
    const auto address = reinterpret_cast<std::uint64_t>(&label);
    const auto bytes = Bytes(7, 0);
    AgcDriver::DriverDetail::NoteFrameLabel(address, std::span(bytes).first(4), 0x20);
    const std::array<std::uint32_t, 7> packet{0xc0053c00u, 0x13u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), 7u, 0xffffffffu, 4u};
    {
        const AgcDriver::DriverDetail::FrameWait wait(0, packet, address, 4);
        AgcDriver::DriverDetail::ReportFrameWaits("test, queue 0 waiting");
    }
    AgcDriver::DriverDetail::ReportFrameWaits("test, no wait");
}

}

int main() {
#ifdef _WIN32
    _putenv_s("APS5_TRACE_FRAME_WAITS", "1");
#else
    setenv("APS5_TRACE_FRAME_WAITS", "1", 1);
#endif
    Check(AgcDriver::DriverDetail::FrameWaitsTraced(), "the switch is read after it is set");
    Writers();
    Collisions();
    Labels();
    if (failures != 0) {
        std::fprintf(stderr, "%d frame-wait check(s) failed\n", failures);
        return 1;
    }
    std::printf("frame-wait tests passed\n");
    return 0;
}
