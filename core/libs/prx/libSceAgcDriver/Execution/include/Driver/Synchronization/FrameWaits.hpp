#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_SYNCHRONIZATION_FRAMEWAITS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_SYNCHRONIZATION_FRAMEWAITS_HPP

bool FrameWaitsTraced();
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace AgcDriver::DriverDetail {

inline constexpr std::int64_t LongFrameWaitNs = 100'000'000;
inline constexpr std::uint32_t LongFrameWaitsPerSecond = 20;
inline constexpr std::int64_t FrameWaitsReportNs = 10'000'000'000;

struct LabelWriter {
    std::uint64_t address = 0;
    std::uint32_t value = 0;
    std::uint32_t queue = 0xffffffffu;
    std::uint32_t opcode = 0;
    std::int64_t ns = 0;
};

class LabelWriters {
public:
    static constexpr std::size_t Ways = 8;
    static constexpr std::size_t Sets = 1024;
    static constexpr std::size_t Slots = Ways * Sets;
    static std::size_t SetOf(std::uint64_t address);
    void Note(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t queue, std::uint32_t opcode, std::int64_t ns);
    std::optional<LabelWriter> Find(std::uint64_t address, bool blocking = true) const;
    std::uint64_t Evictions() const { return evictions.load(std::memory_order_relaxed); }

private:
    mutable AgcDriver::Mutex mutex;
    std::array<LabelWriter, Slots> slots{};
    std::array<std::uint64_t, Slots> written{};
    std::uint64_t clock = 0;
    std::atomic<std::uint64_t> evictions{0};
};

std::int64_t FrameWaitsNow();
void NoteFrameLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t queue);

class FrameWait {
public:
    FrameWait(std::uint32_t queue, std::span<const std::uint32_t> packet, std::uint64_t address, std::size_t bytes);
    ~FrameWait();
    FrameWait(const FrameWait&) = delete;
    FrameWait& operator=(const FrameWait&) = delete;

private:
    std::uint32_t queue;
    std::span<const std::uint32_t> packet;
    std::uint64_t address;
    std::size_t bytes;
    std::int64_t begin = 0;
};

void PollFrameWaits();
void ReportFrameWaits(const char* reason, bool failing = false);

}

#endif
