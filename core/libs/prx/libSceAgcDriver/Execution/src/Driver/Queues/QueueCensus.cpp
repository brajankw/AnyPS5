#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/QueueCensus.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/LabelLedger.hpp"
#include "prx/libc/include/FailureReport.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string_view>
#include <thread>

namespace AgcDriver::DriverDetail {

namespace {

constexpr std::size_t MaximumTails = 256;
constexpr std::uint64_t MaximumPeriodSeconds = 86400;
constexpr auto LedgerPollPeriod = std::chrono::milliseconds(20);

void line(const char* format, ...) {
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    const int length = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (length <= 0) return;
    std::fprintf(stderr, "%s\n", text);
}

std::string_view packetName(std::uint32_t header) {
    if (header == FlipPacketHeader) return "flip";
    if (header == RenderingWaitPacketHeader) return "rendering wait";
    const auto name = Pm4::KnownName(header);
    return name.empty() ? std::string_view("packet") : name;
}

const char* where(char* text, std::size_t size, std::uint64_t serial, std::size_t tail, std::size_t offset) {
    if (tail == 0) std::snprintf(text, size, "serial %llu +0x%zx", static_cast<unsigned long long>(serial), offset);
    else std::snprintf(text, size, "serial %llu REWIND tail %zu +0x%zx", static_cast<unsigned long long>(serial), tail, offset);
    return text;
}

bool eopFlip(std::span<const std::uint32_t> packet, const std::set<std::uint32_t>& eopTokens) {
    return packet.size() >= 8 && Pm4::PacketWords(packet[0]) == 8u && ((packet[0] >> 8u) & 0xffu) == 0x49u && ((packet[2] >> 24u) & 7u) == 2u && eopTokens.contains(packet[7]);
}

bool walk(QueueCensus& census, const QueueCensusSegment& segment, std::size_t from, const std::set<std::uint32_t>& eopTokens) {
    ++census.segments;
    census.frontierSerial = segment.serial;
    census.frontierTail = segment.tail;
    census.frontierOffset = from;
    if (segment.commands == nullptr) return false;
    const std::span<const std::uint32_t> commands(*segment.commands);
    for (std::size_t cursor = from; cursor < commands.size();) {
        const auto header = commands[cursor];
        census.frontierOffset = cursor;
        if (Pm4::FillerPacket(header)) {
            ++cursor;
            ++census.dwords;
            continue;
        }
        const auto words = Pm4::PacketWords(header);
        if ((header >> 30u) != 3u || words == 0 || words > commands.size() - cursor) {
            census.unparsed = true;
            census.dwords += commands.size() - cursor;
            census.frontierOffset = commands.size();
            return false;
        }
        const auto packet = commands.subspan(cursor, words);
        const auto opcode = (header >> 8u) & 0xffu;
        if (header == FlipPacketHeader || std::ranges::binary_search(segment.flips, cursor) || eopFlip(packet, eopTokens)) {
            census.flip = true;
            census.flipSerial = segment.serial;
            census.flipTail = segment.tail;
            census.flipOffset = cursor;
            census.flipHeader = header;
            return true;
        }
        census.dwords += words;
        if (header == RenderingWaitPacketHeader) ++census.renderingWaits;
        else if (Pm4::DrawOpcode(opcode)) ++census.draws;
        else if (opcode == 0x15) ++census.dispatches;
        else if (opcode == 0x16) ++census.indirectDispatches;
        else if (opcode == 0x3f || opcode == 0x22) ++census.branches;
        else if (opcode == 0x49 || opcode == 0x37) {
            if (const auto label = Pm4::DecodeLabelWrite(packet)) {
                const auto bytes = label->Bytes();
                std::uint64_t value = 0;
                std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
                census.labels.Add({segment.serial, segment.tail, cursor, opcode, label->address, value});
            }
        } else if ((opcode == 0x3c || opcode == 0x93) && words >= 7) {
            const auto wait = Pm4::DecodeWait(packet);
            census.waits.Add({segment.serial, segment.tail, cursor, opcode, wait.address, wait.reference, wait.function});
        }
        cursor += words;
    }
    census.frontierOffset = commands.size();
    return false;
}

}

std::chrono::seconds QueueCensusPeriod() {
    static const std::chrono::seconds value = [] {
        const char* text = std::getenv("APS5_TRACE_QUEUE_CENSUS");
        if (text == nullptr) return std::chrono::seconds(0);
        const auto* end = text + std::strlen(text);
        std::uint64_t seconds = 0;
        const auto [last, error] = std::from_chars(text, end, seconds);
        require(error == std::errc{} && last == end && seconds <= MaximumPeriodSeconds, "APS5_TRACE_QUEUE_CENSUS must be a number of seconds from 0 to 86400");
        return std::chrono::seconds(seconds);
    }();
    return value;
}

QueueCensus TakeQueueCensus(std::span<const QueueCensusSegment> submitted, std::size_t cursor, const std::set<std::uint32_t>& eopTokens, QueueCensusTailCopy copyTail) {
    QueueCensus census;
    for (std::size_t index = 0; index < submitted.size(); ++index) {
        if (walk(census, submitted[index], index == 0 ? cursor : 0, eopTokens)) return census;
        const auto* tail = submitted[index].rewindTail;
        auto words = submitted[index].rewindWords;
        for (std::size_t chunk = 0; tail != nullptr; ++chunk) {
            if ((std::atomic_ref<std::uint32_t>(*const_cast<std::uint32_t*>(tail - 1)).load(std::memory_order_acquire) & Pm4::RewindValid) == 0) {
                census.unreleasedRewind = reinterpret_cast<std::uint64_t>(tail - 1);
                census.behindRewind = submitted.size() - index - 1;
                return census;
            }
            if (copyTail == nullptr) {
                census.tailsNotWalked = true;
                return census;
            }
            if (chunk == MaximumTails) {
                census.tailLimit = true;
                return census;
            }
            QueueCensusSegment released;
            released.serial = submitted[index].serial;
            released.tail = chunk + 1;
            if (!copyTail(tail, words, released)) {
                census.tailUnreadable = true;
                return census;
            }
            ++census.releasedTails;
            if (walk(census, released, 0, eopTokens)) return census;
            tail = released.rewindTail;
            words = released.rewindWords;
        }
    }
    return census;
}

void PrintQueueCensus(const char* reason, std::uint32_t queue, std::uint64_t packet, bool executing, std::size_t queued, const QueueCensus& census) {
    const double ms = TraceMs();
    if (!executing && queued == 0) {
        line("[queue-census] %.1f %s: queue 0x%x idle, nothing queued", ms, reason, queue);
        return;
    }
    char position[96];
    if (executing && packet != 0) {
        const auto name = packetName((3u << 30u) | ((static_cast<std::uint32_t>(packet) & 0xffu) << 8u));
        std::snprintf(position, sizeof(position), "+0x%llx %.*s", static_cast<unsigned long long>((packet >> 8u) - 1), static_cast<int>(name.size()), name.data());
    } else {
        std::snprintf(position, sizeof(position), "%s", executing ? "before its first packet" : "not executing");
    }
    line("[queue-census] %.1f %s: queue 0x%x at %s, %zu queued submission(s)", ms, reason, queue, position, queued);
    char counts[320];
    std::snprintf(counts, sizeof(counts), "%zu draws, %zu dispatches (%zu direct, %zu indirect), %zu label writes, %zu waits, %zu rendering waits, %zu IB/COND_EXEC, %zu dwords in %zu segment(s) (%zu released REWIND tail(s))", census.draws,
                  census.dispatches + census.indirectDispatches, census.dispatches, census.indirectDispatches, census.labels.total, census.waits.total, census.renderingWaits, census.branches, census.dwords, census.segments, census.releasedTails);
    if (census.flip) {
        const auto name = packetName(census.flipHeader);
        char at[96];
        line("[queue-census]   before the flip: %s; flip at %s (%.*s)", counts, where(at, sizeof(at), census.flipSerial, census.flipTail, census.flipOffset), static_cast<int>(name.size()), name.data());
    } else {
        char end[160];
        if (census.unreleasedRewind != 0) std::snprintf(end, sizeof(end), "an unreleased REWIND at 0x%llx blocks the walk (%zu queued submission(s) behind it)", static_cast<unsigned long long>(census.unreleasedRewind), census.behindRewind);
        else if (census.tailsNotWalked) std::snprintf(end, sizeof(end), "released REWIND tails not walked in this report");
        else if (census.tailUnreadable) std::snprintf(end, sizeof(end), "a released REWIND tail could not be read");
        else if (census.tailLimit) std::snprintf(end, sizeof(end), "the walk stopped after %zu released REWIND tails", MaximumTails);
        else std::snprintf(end, sizeof(end), "end of the queued submissions%s", census.unparsed ? " (with words that are not packets)" : "");
        char at[96];
        line("[queue-census]   no flip in submitted stream: %s; frontier ends at %s: %s", counts, where(at, sizeof(at), census.frontierSerial, census.frontierTail, census.frontierOffset), end);
    }
    const auto printLabel = [](const QueueCensusLabel& label) {
        const auto name = packetName((3u << 30u) | (label.opcode << 8u));
        char at[96];
        line("[queue-census]   label %s %.*s 0x%llx = 0x%llx", where(at, sizeof(at), label.serial, label.tail, label.offset), static_cast<int>(name.size()), name.data(), static_cast<unsigned long long>(label.address), static_cast<unsigned long long>(label.value));
    };
    const auto printWait = [](const QueueCensusWait& wait) {
        const auto name = packetName((3u << 30u) | (wait.opcode << 8u));
        char at[96];
        line("[queue-census]   wait %s %.*s 0x%llx function %u ref 0x%llx", where(at, sizeof(at), wait.serial, wait.tail, wait.offset), static_cast<int>(name.size()), name.data(), static_cast<unsigned long long>(wait.address), wait.function, static_cast<unsigned long long>(wait.reference));
    };
    for (const auto& label : census.labels.first) printLabel(label);
    if (census.labels.total > census.labels.first.size() + census.labels.last.size()) line("[queue-census]   ... %zu label writes not shown", census.labels.total - census.labels.first.size() - census.labels.last.size());
    for (const auto& label : census.labels.last) printLabel(label);
    for (const auto& wait : census.waits.first) printWait(wait);
    if (census.waits.total > census.waits.first.size() + census.waits.last.size()) line("[queue-census]   ... %zu waits not shown", census.waits.total - census.waits.first.size() - census.waits.last.size());
    for (const auto& wait : census.waits.last) printWait(wait);
}

bool Driver::CopyCensusTail(const std::uint32_t* tail, std::size_t words, QueueCensusSegment& segment) {
    Submission scratch{};
    try {
        copyCommands(scratch, tail, words);
    } catch (const std::exception&) {
        return false;
    }
    segment.commands = std::make_shared<const std::vector<std::uint32_t>>(std::move(scratch.commands));
    segment.rewindTail = scratch.rewindTail;
    segment.rewindWords = scratch.rewindWords;
    return true;
}

void Driver::noteCensusCommands(Submission& submission) {
    if (QueueCensusEnabled()) submission.censusCommands = std::make_shared<const std::vector<std::uint32_t>>(submission.commands);
}

QueueCensusSegment Driver::censusSegment(const Submission& submission) {
    QueueCensusSegment segment{submission.censusCommands, {}, submission.serial, 0, submission.rewindTail, submission.rewindWords};
    for (const auto& [offset, flip] : submission.flips) segment.flips.push_back(offset);
    return segment;
}

void Driver::censusFailureReport() noexcept {
    try {
        Get().reportQueueCensus("failure report", true);
    } catch (...) {
    }
}

void Driver::startQueueCensus() {
    std::call_once(censusStarted, [this] {
        std::lock_guard lock(censusMutex);
        if (censusStopping) return;
        if (QueueCensusEnabled()) LibcRegisterFailureReport_nid_no_patch(censusFailureReport);
        censusThread = std::thread([this] { runQueueCensus(); });
    });
}

void Driver::stopQueueCensus() {
    std::thread thread;
    {
        std::lock_guard lock(censusMutex);
        censusStopping = true;
        thread = std::move(censusThread);
    }
    censusChanged.notify_all();
    if (!thread.joinable()) return;
    thread.join();
    if (QueueCensusEnabled()) LibcUnregisterFailureReport_nid_no_patch(censusFailureReport);
    try {
        if (LabelLedgerEnabled()) PollLabelLedger();
        if (QueueCensusEnabled()) reportQueueCensus("at shutdown", false);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[queue-census] the report at shutdown failed: %s\n", error.what());
    }
}

void Driver::runQueueCensus() {
    NameDriverThread("queue census");
    const auto period = QueueCensusPeriod();
    const bool ledger = LabelLedgerEnabled();
    char reason[48];
    std::snprintf(reason, sizeof(reason), "every %lld s", static_cast<long long>(period.count()));
    auto due = std::chrono::steady_clock::now() + period;
    std::unique_lock lock(censusMutex);
    while (!censusChanged.wait_for(lock, ledger ? std::chrono::duration_cast<std::chrono::milliseconds>(LedgerPollPeriod) : std::chrono::duration_cast<std::chrono::milliseconds>(period), [&] { return censusStopping; })) {
        lock.unlock();
        try {
            if (ledger) PollLabelLedger();
            if (period.count() != 0 && std::chrono::steady_clock::now() >= due) {
                due += period;
                reportQueueCensus(reason, false);
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[queue-census] report failed: %s\n", error.what());
        }
        lock.lock();
    }
}

void Driver::reportQueueCensus(const char* reason, bool failing) {
    struct Queue {
        std::uint32_t id;
        std::uint64_t packet;
        bool executing;
        std::vector<QueueCensusSegment> segments;
    };
    std::vector<Queue> queues;
    std::set<std::uint32_t> tokens;
    {
        std::unique_lock lock(mutex, std::defer_lock);
        for (int attempt = 0; attempt < (failing ? 100 : 1000) && !lock.try_lock(); ++attempt) {
            if (failing) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!lock.owns_lock()) {
            line("[queue-census] %.1f %s: the driver lock stayed busy; no census", TraceMs(), reason);
            return;
        }
        for (const auto& [id, worker] : workers) {
            Queue entry{id, worker.executingPacket.load(std::memory_order_relaxed), worker.census.serial != 0 || worker.census.commands != nullptr, {}};
            if (entry.executing) entry.segments.push_back(worker.census);
            for (const auto& pending : worker.pending) entry.segments.push_back(censusSegment(pending));
            queues.push_back(std::move(entry));
        }
        for (const auto& [token, flip] : eopFlips) tokens.insert(token);
    }
    for (const auto& entry : queues) {
        const auto cursor = entry.executing && entry.packet != 0 ? static_cast<std::size_t>((entry.packet >> 8u) - 1) : 0;
        const auto census = TakeQueueCensus(entry.segments, cursor, tokens, failing ? nullptr : CopyCensusTail);
        PrintQueueCensus(reason, entry.id, entry.packet, entry.executing, entry.segments.size() - (entry.executing ? 1 : 0), census);
    }
}

}
