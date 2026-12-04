#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/QueueCensus.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>

namespace {

using AgcDriver::DriverDetail::QueueCensusSegment;

int failures = 0;

void Check(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::uint32_t Header(std::uint32_t opcode, std::uint32_t words) {
    return (3u << 30u) | ((words - 2u) << 16u) | (opcode << 8u);
}

struct Stream {
    std::vector<std::uint32_t> words;
    std::size_t Add(std::uint32_t opcode, std::uint32_t count) {
        const auto at = words.size();
        words.push_back(Header(opcode, count));
        words.resize(at + count, 0);
        return at;
    }
    std::size_t Draw() { return Add(0x2d, 3); }
    std::size_t Dispatch() { return Add(0x15, 5); }
    std::size_t IndirectDispatch() { return Add(0x16, 3); }
    std::size_t Branch() { return Add(0x22, 5); }
    std::size_t WriteData(const volatile std::uint32_t* address, std::uint32_t value) {
        const auto at = words.size();
        const auto target = reinterpret_cast<std::uintptr_t>(address);
        words.insert(words.end(), {0xc0033700u, 0x00100200u, static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(static_cast<std::uint64_t>(target) >> 32u), value});
        return at;
    }
    std::size_t Release(const volatile std::uint32_t* address, std::uint32_t value, std::uint32_t token = 0, bool interrupt = false) {
        const auto at = words.size();
        const auto target = reinterpret_cast<std::uintptr_t>(address);
        words.insert(words.end(), {0xc0064900u, 0u, (address != nullptr ? 1u << 29u : 0u) | (interrupt ? 2u << 24u : 0u), static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(static_cast<std::uint64_t>(target) >> 32u), value, 0u, token});
        return at;
    }
    std::size_t Wait(const volatile std::uint32_t* address, std::uint32_t value) {
        const auto at = words.size();
        const auto target = reinterpret_cast<std::uintptr_t>(address);
        words.insert(words.end(), {0xc0053c00u, 0x13u, static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(static_cast<std::uint64_t>(target) >> 32u), value, 0xffffffffu, 0x19u});
        return at;
    }
    std::size_t Flip() {
        const auto at = words.size();
        words.insert(words.end(), {AgcDriver::FlipPacketHeader, 1u, 0u, 1u, 0u, 0u});
        return at;
    }
    std::size_t Rewind(bool released) {
        const auto at = words.size();
        words.insert(words.end(), {Header(0x59, 2), released ? AgcDriver::Pm4::RewindValid : 0u});
        return at;
    }
};

struct alignas(64) Labels {
    volatile std::uint32_t a = 0;
    std::array<std::uint32_t, 15> gap{};
    volatile std::uint32_t b = 0;
};

Labels labels;
volatile std::uint32_t& labelA = labels.a;
volatile std::uint32_t& labelB = labels.b;
alignas(64) volatile std::uint32_t outside = 0;

QueueCensusSegment Submitted(const std::vector<std::uint32_t>& ring, std::size_t end, std::uint64_t serial) {
    QueueCensusSegment segment;
    segment.commands = std::make_shared<const std::vector<std::uint32_t>>(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(end));
    segment.serial = serial;
    segment.rewindTail = ring.data() + end;
    segment.rewindWords = ring.size() - end;
    return segment;
}

void CensusThroughRewind() {
    using AgcDriver::DriverDetail::Driver;
    using AgcDriver::DriverDetail::TakeQueueCensus;
    Stream ring;
    ring.Draw();
    const auto cursor = ring.Dispatch();
    ring.IndirectDispatch();
    ring.WriteData(&labelA, 1);
    ring.Wait(&labelB, 2);
    ring.Branch();
    const auto firstRewind = ring.Rewind(true);
    ring.Draw();
    ring.Draw();
    ring.Release(&labelB, 3);
    const auto secondRewind = ring.Rewind(false);
    const auto secondTail = ring.words.size();
    ring.Draw();
    const auto flip = ring.Flip();
    ring.Draw();
    ring.Dispatch();

    std::vector<QueueCensusSegment> submitted{Submitted(ring.words, firstRewind + 2, 7)};
    QueueCensusSegment queued;
    queued.commands = std::make_shared<const std::vector<std::uint32_t>>(Stream{}.words);
    queued.serial = 8;
    submitted.push_back(queued);
    const std::set<std::uint32_t> noTokens;

    auto census = TakeQueueCensus(submitted, cursor, noTokens, Driver::CopyCensusTail);
    Check(!census.flip, "an unreleased REWIND ends the walk before the flip");
    Check(census.draws == 2, "the draw before the cursor is not counted and the released tail's draws are");
    Check(census.dispatches == 1 && census.indirectDispatches == 1, "direct and indirect dispatches are counted apart");
    Check(census.labels.total == 2 && census.labels.first.size() == 2, "the WRITE_DATA and the tail's RELEASE_MEM are label writes");
    Check(census.labels.first.size() == 2 && census.labels.first[0].tail == 0 && census.labels.first[1].tail == 1, "a label in the released tail names its tail");
    Check(census.frontierSerial == 7 && census.frontierTail == 1, "the frontier is the end of the released tail");
    Check(census.labels.first.size() == 2 && census.labels.first[0].address == reinterpret_cast<std::uintptr_t>(&labelA) && census.labels.first[0].value == 1 && census.labels.first[1].address == reinterpret_cast<std::uintptr_t>(&labelB) && census.labels.first[1].value == 3, "label addresses and values read back");
    Check(census.waits.total == 1 && census.waits.first[0].address == reinterpret_cast<std::uintptr_t>(&labelB) && census.waits.first[0].reference == 2 && census.waits.first[0].function == 3, "the wait's address, reference and function read back");
    Check(census.branches == 1, "COND_EXEC is a branch");
    Check(census.releasedTails == 1, "one released REWIND tail is walked");
    Check(census.unreleasedRewind == reinterpret_cast<std::uintptr_t>(ring.words.data() + secondRewind + 1), "the unreleased REWIND's control word is named");
    Check(census.behindRewind == 1, "the queued submission behind the unreleased REWIND is counted");

    AgcDriver::DriverDetail::PrintQueueCensus("test", 0, ((cursor + 1) << 8u) | 0x15u, true, 1, census);
    ring.words[secondRewind + 1] = AgcDriver::Pm4::RewindValid;
    census = TakeQueueCensus(submitted, cursor, noTokens, Driver::CopyCensusTail);
    Check(census.flip && census.flipSerial == 7 && census.flipTail == 2 && census.flipOffset == flip - secondTail && census.flipHeader == AgcDriver::FlipPacketHeader, "the flip in the second released tail is found");
    Check(census.draws == 3 && census.dispatches == 1, "work after the flip is not counted");
    Check(census.releasedTails == 2 && census.unreleasedRewind == 0, "both released tails are walked");
    AgcDriver::DriverDetail::PrintQueueCensus("test", 0, ((cursor + 1) << 8u) | 0x15u, true, 1, census);

    census = TakeQueueCensus(submitted, cursor, noTokens, nullptr);
    Check(!census.flip && census.tailsNotWalked && census.releasedTails == 0, "without a tail copier the walk stops at the released REWIND");
}

void CensusFlipKinds() {
    using AgcDriver::DriverDetail::TakeQueueCensus;
    Stream stream;
    stream.Draw();
    const auto reserved = stream.Release(nullptr, 0, 0x04000001u, true);
    stream.Draw();
    const auto tokened = stream.Release(nullptr, 0, 0x04000002u, true);
    QueueCensusSegment segment;
    segment.commands = std::make_shared<const std::vector<std::uint32_t>>(stream.words);
    segment.serial = 3;
    segment.flips = {tokened};
    std::vector<QueueCensusSegment> submitted{segment};
    auto census = TakeQueueCensus(submitted, 0, {}, nullptr);
    Check(census.flip && census.flipOffset == tokened && census.draws == 2, "a reserved flip offset of a submitted segment ends the walk");
    census = TakeQueueCensus(submitted, 0, {0x04000001u}, nullptr);
    Check(census.flip && census.flipOffset == reserved && census.draws == 1, "an EOP release with a pending flip token ends the walk");
    submitted[0].flips.clear();
    census = TakeQueueCensus(submitted, 0, {}, nullptr);
    Check(!census.flip && census.frontierSerial == 3 && census.frontierOffset == stream.words.size() && census.labels.total == 0, "without a flip the frontier is the end of the last segment; interrupt-only releases are not label writes");
    census = TakeQueueCensus({}, 0, {}, nullptr);
    Check(!census.flip && census.segments == 0, "an empty queue has no segments");
}

}

int main() {
    char range[64];
    const auto low = reinterpret_cast<std::uintptr_t>(&labels);
    const auto high = low + sizeof(Labels) - 1;
    std::snprintf(range, sizeof(range), "%llx-%llx", static_cast<unsigned long long>(low), static_cast<unsigned long long>(high));
#ifdef _WIN32
    _putenv_s("APS5_TRACE_LABEL_RANGE", range);
#else
    setenv("APS5_TRACE_LABEL_RANGE", range, 1);
#endif
    CensusThroughRewind();
    CensusFlipKinds();
    if (reinterpret_cast<std::uintptr_t>(&outside) >= low && reinterpret_cast<std::uintptr_t>(&outside) <= high) {
        std::fprintf(stderr, "FAIL: the out-of-range label landed inside the range\n");
        return 1;
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d queue census check(s) failed\n", failures);
        return 1;
    }
    std::printf("queue census tests passed\n");
    return 0;
}
