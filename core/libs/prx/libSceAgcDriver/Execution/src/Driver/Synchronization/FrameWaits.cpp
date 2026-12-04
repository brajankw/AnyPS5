#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/FrameWaits.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/SubmissionRing.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libc/include/FailureReport.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace AgcDriver::DriverDetail {

namespace {

struct QueueRecord {
    std::atomic<std::int64_t> labelNs{0};
    std::atomic<std::uint64_t> labelAddress{0};
    std::atomic<std::uint32_t> labelValue{0};
    std::atomic<std::uint32_t> labelOpcode{0};
    std::atomic<std::int64_t> waitNs{0};
    std::atomic<std::uint64_t> waitAddress{0};
    std::atomic<std::uint64_t> waitReference{0};
    std::atomic<std::uint64_t> waitMask{0};
    std::atomic<std::uint32_t> waitFunction{0};
};

struct State {
    LabelWriters writers;
    std::array<QueueRecord, SubmissionQueueEnd> queues;
    std::atomic<std::int64_t> nextReport{0};
    std::atomic<std::int64_t> window{0};
    std::atomic<std::uint32_t> inWindow{0};
    std::atomic<std::uint64_t> suppressed{0};
};

State& state() {
    static auto* value = new State;
    return *value;
}

void emit(const char* text, std::size_t length) {
#ifdef _WIN32
    const HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(handle, text, static_cast<DWORD>(length), &written, nullptr);
#else
    while (length != 0) {
        const auto written = ::write(2, text, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return;
        text += written;
        length -= static_cast<std::size_t>(written);
    }
#endif
}

void printLine(const char* format, ...) {
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    const int length = std::vsnprintf(text, sizeof(text) - 1, format, arguments);
    va_end(arguments);
    if (length <= 0) return;
    auto size = std::min(static_cast<std::size_t>(length), sizeof(text) - 2);
    text[size++] = '\n';
    emit(text, size);
}

std::string_view opcodeName(std::uint32_t opcode) {
    if (opcode == 0xffffu) return "flip";
    if (opcode > 0xffu) return "no packet";
    const auto name = Pm4::KnownName((3u << 30u) | (opcode << 8u));
    return name.empty() ? std::string_view("packet") : name;
}

double msBetween(std::int64_t from, std::int64_t to) {
    return static_cast<double>(to - from) / 1e6;
}

struct WaitFields {
    bool wide;
    std::uint32_t function;
    std::uint64_t reference;
    std::uint64_t mask;
};

WaitFields fieldsOf(std::span<const std::uint32_t> packet) {
    const bool wide = ((packet[0] >> 8u) & 0xffu) == 0x93u && packet.size() >= 8;
    return {wide, packet[1] & 7u, wide ? packet[4] | (static_cast<std::uint64_t>(packet[5]) << 32u) : packet[4], wide ? packet[6] | (static_cast<std::uint64_t>(packet[7]) << 32u) : packet[5]};
}

int writerText(char* text, std::size_t size, std::uint64_t address, std::int64_t now, bool blocking) {
    const auto& writers = state().writers;
    const auto writer = writers.Find(address, blocking);
    if (!writer.has_value()) {
        const auto evicted = writers.Evictions();
        return std::snprintf(text, size, "%s%s", blocking ? "no GPU-path writer known" : "writer table busy or no GPU-path writer known", evicted != 0 ? " (the writer table evicted older writers)" : "");
    }
    const auto name = opcodeName(writer->opcode);
    return std::snprintf(text, size, "last writer queue 0x%x %.*s value 0x%x %.1f ms ago", writer->queue, static_cast<int>(name.size()), name.data(), writer->value, msBetween(writer->ns, now));
}

void failureReport() noexcept {
    try {
        ReportFrameWaits("failure report", true);
    } catch (...) {
    }
}

void armFailureReport() {
    static std::once_flag armed;
    std::call_once(armed, [] { LibcRegisterFailureReport_nid_no_patch(failureReport); });
}

}

std::size_t LabelWriters::SetOf(std::uint64_t address) {
    return static_cast<std::size_t>(((address >> 2u) * 0x9e3779b97f4a7c15ull) >> 54u) & (Sets - 1);
}

void LabelWriters::Note(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t queue, std::uint32_t opcode, std::int64_t ns) {
    const std::lock_guard lock(mutex);
    for (std::size_t offset = 0; offset + 4 <= bytes.size() && offset < 64; offset += 4) {
        const auto first = SetOf(address + offset) * Ways;
        auto chosen = first;
        for (auto way = first; way < first + Ways; ++way) {
            if (slots[way].ns != 0 && slots[way].address == address + offset) {
                chosen = way;
                break;
            }
            if (written[way] < written[chosen]) chosen = way;
        }
        auto& slot = slots[chosen];
        if (slot.ns != 0 && slot.address != address + offset) evictions.fetch_add(1, std::memory_order_relaxed);
        written[chosen] = ++clock;
        slot.address = address + offset;
        std::memcpy(&slot.value, bytes.data() + offset, 4);
        slot.queue = queue;
        slot.opcode = opcode;
        slot.ns = ns;
    }
}

std::optional<LabelWriter> LabelWriters::Find(std::uint64_t address, bool blocking) const {
    std::unique_lock lock(mutex, std::defer_lock);
    if (blocking) lock.lock();
    else if (!lock.try_lock()) return std::nullopt;
    const auto first = SetOf(address) * Ways;
    for (auto way = first; way < first + Ways; ++way) {
        if (slots[way].ns != 0 && slots[way].address == address) return slots[way];
    }
    return std::nullopt;
}

bool FrameWaitsTraced() {
    static const bool enabled = std::getenv("APS5_TRACE_FRAME_WAITS") != nullptr;
    return enabled;
}

std::int64_t FrameWaitsNow() {
    return std::max<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), 1);
}

void NoteFrameLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t queue) {
    if (bytes.size() < 4) return;
    const auto now = FrameWaitsNow();
    const auto opcode = GuestMemory::CurrentPacket().opcode;
    auto& frame = state();
    frame.writers.Note(address, bytes, queue, opcode, now);
    if (queue >= SubmissionQueueEnd) return;
    auto& record = frame.queues[queue];
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data(), 4);
    record.labelAddress.store(address, std::memory_order_relaxed);
    record.labelValue.store(value, std::memory_order_relaxed);
    record.labelOpcode.store(opcode, std::memory_order_relaxed);
    record.labelNs.store(now, std::memory_order_relaxed);
}

FrameWait::FrameWait(std::uint32_t queue, std::span<const std::uint32_t> packet, std::uint64_t address, std::size_t bytes) : queue(queue), packet(packet), address(address), bytes(bytes) {
    if (!FrameWaitsTraced() || queue >= SubmissionQueueEnd || packet.size() < 6) return;
    armFailureReport();
    begin = FrameWaitsNow();
    const auto fields = fieldsOf(packet);
    auto& record = state().queues[queue];
    record.waitAddress.store(address, std::memory_order_relaxed);
    record.waitReference.store(fields.reference, std::memory_order_relaxed);
    record.waitMask.store(fields.mask, std::memory_order_relaxed);
    record.waitFunction.store(fields.function, std::memory_order_relaxed);
    record.waitNs.store(begin, std::memory_order_relaxed);
}

FrameWait::~FrameWait() {
    if (begin == 0) return;
    auto& frame = state();
    frame.queues[queue].waitNs.store(0, std::memory_order_relaxed);
    const auto now = FrameWaitsNow();
    if (now - begin < LongFrameWaitNs) return;
    const auto second = now / 1'000'000'000;
    if (frame.window.exchange(second, std::memory_order_relaxed) != second) frame.inWindow.store(0, std::memory_order_relaxed);
    if (frame.inWindow.fetch_add(1, std::memory_order_relaxed) >= LongFrameWaitsPerSecond) {
        frame.suppressed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto fields = fieldsOf(packet);
    const auto value = Pm4::LoadLabel(address, bytes);
    char writer[192];
    writerText(writer, sizeof(writer), address, now, true);
    printLine("[frame-waits] %.1f queue 0x%x WAIT_REG_MEM%s 0x%llx function %u ref 0x%llx mask 0x%llx waited %.1f ms, value 0x%llx at the end; %s", TraceMs(), queue, fields.wide ? "_64" : "", static_cast<unsigned long long>(address), fields.function,
              static_cast<unsigned long long>(fields.reference), static_cast<unsigned long long>(fields.mask), msBetween(begin, now), static_cast<unsigned long long>(value), writer);
}

void PollFrameWaits() {
    if (!FrameWaitsTraced()) return;
    auto& frame = state();
    const auto now = FrameWaitsNow();
    auto due = frame.nextReport.load(std::memory_order_relaxed);
    if (now < due || !frame.nextReport.compare_exchange_strong(due, now + FrameWaitsReportNs, std::memory_order_relaxed)) return;
    if (due != 0) ReportFrameWaits("every 10 s");
}

void ReportFrameWaits(const char* reason, bool failing) {
    if (!FrameWaitsTraced()) return;
    const auto now = FrameWaitsNow();
    printLine("[frame-waits] %.1f %s", TraceMs(), reason);
    auto& frame = state();
    for (std::uint32_t queue = 0; queue < SubmissionQueueEnd; ++queue) {
        const auto& record = frame.queues[queue];
        const auto labelNs = record.labelNs.load(std::memory_order_relaxed);
        const auto waitNs = record.waitNs.load(std::memory_order_relaxed);
        if (labelNs == 0 && waitNs == 0) continue;
        char label[160];
        if (labelNs == 0) {
            std::snprintf(label, sizeof(label), "no label write seen");
        } else {
            const auto name = opcodeName(record.labelOpcode.load(std::memory_order_relaxed));
            std::snprintf(label, sizeof(label), "last label write %.1f ms ago (%.*s 0x%llx value 0x%x)", msBetween(labelNs, now), static_cast<int>(name.size()), name.data(),
                          static_cast<unsigned long long>(record.labelAddress.load(std::memory_order_relaxed)), record.labelValue.load(std::memory_order_relaxed));
        }
        if (waitNs == 0) {
            printLine("[frame-waits]   queue 0x%x: %s", queue, label);
            continue;
        }
        const auto address = record.waitAddress.load(std::memory_order_relaxed);
        char writer[192];
        writerText(writer, sizeof(writer), address, now, !failing);
        printLine("[frame-waits]   queue 0x%x: %s; waiting on 0x%llx function %u ref 0x%llx mask 0x%llx for %.1f ms, %s", queue, label, static_cast<unsigned long long>(address), record.waitFunction.load(std::memory_order_relaxed),
                  static_cast<unsigned long long>(record.waitReference.load(std::memory_order_relaxed)), static_cast<unsigned long long>(record.waitMask.load(std::memory_order_relaxed)), msBetween(waitNs, now), writer);
    }
    if (const auto evicted = frame.writers.Evictions(); evicted != 0) printLine("[frame-waits]   label writer table: %llu older writers evicted (%zu sets of %zu)", static_cast<unsigned long long>(evicted), LabelWriters::Sets, LabelWriters::Ways);
    if (const auto suppressed = frame.suppressed.load(std::memory_order_relaxed); suppressed != 0) printLine("[frame-waits]   long waits not printed (over %u per second): %llu", LongFrameWaitsPerSecond, static_cast<unsigned long long>(suppressed));
}

}
