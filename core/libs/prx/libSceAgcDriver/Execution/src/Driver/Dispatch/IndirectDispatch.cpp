#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Dispatch/DispatchTiming.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Dispatch/IndirectDispatch.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libc/include/HostThreadLocal.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace AgcDriver::DriverDetail {

namespace {

const char* IndirectPathName(int path) {
    switch (path) {
    case IndirectGpu: return "gpu-side";
    case IndirectPendingImage: return "pending image results";
    case IndirectCopiedWrite: return "pending label or copied write";
    case IndirectNotImported: return "not imported";
    case IndirectThreadDimensions: return "thread dimensions";
    case IndirectFillKernel: return "fill kernel";
    case IndirectMisaligned: return "misaligned";
    case IndirectDisabled: return "disabled";
    case IndirectWorkgroupMemory: return "device memory LDS";
    default: return "unknown";
    }
}

bool EmptyIndirectDispatchSkip() {
    static const bool enabled = std::getenv("APS5_NO_EMPTY_INDIRECT_DISPATCH_SKIP") == nullptr;
    return enabled;
}

bool CheckedIndirectPrebuild() {
    static const bool enabled = std::getenv("APS5_NO_CHECKED_INDIRECT_PREBUILD") == nullptr;
    return enabled;
}

constexpr double CheckedDispatchMs = 4.0;

struct CheckedIndirectProgramsStorage {};

enum IndirectCheck : std::uint8_t { NoCheck, CheckAfterCost, CheckAfterEmpty };

std::unordered_map<std::uint64_t, std::uint8_t>& CheckedIndirectPrograms() {
    return HostThreadLocal<std::unordered_map<std::uint64_t, std::uint8_t>, CheckedIndirectProgramsStorage>();
}

void NoteEmptyIndirectCheck(std::uint64_t program, const std::array<std::uint32_t, 5>& counts, double readMs, double dispatchMs, bool backToGpu) {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    if (!profile) return;
    static AgcDriver::Mutex checksMutex;
    static std::unordered_set<std::uint64_t> reported;
    static std::uint64_t checked = 0, skipped = 0, returned = 0;
    static double readWaitedMs = 0, dispatchedMs = 0;
    static auto lastReport = std::chrono::steady_clock::now();
    const bool skip = dispatchMs < 0;
    std::lock_guard lock(checksMutex);
    ++checked;
    readWaitedMs += readMs;
    if (skip) ++skipped;
    else dispatchedMs += dispatchMs;
    if (backToGpu) ++returned;
    if (reported.insert(program).second) {
        char outcome[96];
        if (skip) std::snprintf(outcome, sizeof(outcome), "skipped");
        else std::snprintf(outcome, sizeof(outcome), "dispatched in %.1f ms%s", dispatchMs, backToGpu ? ", its next dispatches read their arguments on the GPU" : "");
        AgcDriver::ProfilePrint_nid_no_patch("[indirect] program 0x%llx arguments %ux%ux%u%s read on the CPU in %.2f ms: %s\n", static_cast<unsigned long long>(program), counts[1], counts[2], counts[3], (counts[4] & 0x20u) != 0 ? " threads" : "", readMs, outcome);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - lastReport < std::chrono::seconds(10)) return;
    lastReport = now;
    AgcDriver::ProfilePrint_nid_no_patch("[indirect] empty dispatch checks (cumulative): %llu read on the CPU (%llu skipped empty, %llu dispatched, %llu back to the GPU-side read), %zu programs; CPU argument reads took %.1f s, the dispatched ones took %.1f s\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(checked - skipped), static_cast<unsigned long long>(returned), reported.size(), readWaitedMs / 1000, dispatchedMs / 1000);
}

}

void Driver::noteDirectDispatch(std::uint64_t program) {
    if (EmptyIndirectDispatchSkip()) CheckedIndirectPrograms().try_emplace(program, NoCheck);
}

void Driver::countIndirect(int path, double readMs) {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    if (!profile || path < 0 || path >= IndirectPaths) return;
    static AgcDriver::Mutex countsMutex;
    static std::uint64_t counts[IndirectPaths] = {};
    static double readWaitedMs = 0;
    static auto lastReport = std::chrono::steady_clock::now();
    std::lock_guard lock(countsMutex);
    ++counts[path];
    readWaitedMs += readMs;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastReport < std::chrono::seconds(10)) return;
    lastReport = now;
    std::uint64_t cpu = 0;
    for (int i = 1; i < IndirectPaths; ++i) cpu += counts[i];
    AgcDriver::ProfilePrint_nid_no_patch("[indirect] (cumulative): gpu-side %llu, cpu-side %llu (thread dimensions %llu, fill kernel %llu, pending image results %llu, pending label or copied write %llu, not imported %llu, misaligned %llu, disabled %llu, device memory LDS %llu); CPU argument reads took %.1f s\n", static_cast<unsigned long long>(counts[IndirectGpu]), static_cast<unsigned long long>(cpu), static_cast<unsigned long long>(counts[IndirectThreadDimensions]), static_cast<unsigned long long>(counts[IndirectFillKernel]), static_cast<unsigned long long>(counts[IndirectPendingImage]), static_cast<unsigned long long>(counts[IndirectCopiedWrite]), static_cast<unsigned long long>(counts[IndirectNotImported]), static_cast<unsigned long long>(counts[IndirectMisaligned]), static_cast<unsigned long long>(counts[IndirectDisabled]), static_cast<unsigned long long>(counts[IndirectWorkgroupMemory]), readWaitedMs / 1000);
}

int Driver::indirectArgumentsPath(std::span<const std::uint32_t> packet, std::uint64_t arguments) {
    static const bool gpuIndirect = std::getenv("APS5_NO_GPU_INDIRECT") == nullptr;
    if (!gpuIndirect) return IndirectDisabled;
    static const bool gpuThreadDimensions = std::getenv("APS5_NO_GPU_THREAD_DIMENSIONS") == nullptr;
    if ((packet.back() & 0x20u) != 0 && !gpuThreadDimensions) return IndirectThreadDimensions;
    if (arguments % 4 != 0) return IndirectMisaligned;
    return IndirectGpu;
}

Driver::IndirectSource& Driver::indirectSource() {
    static thread_local IndirectSource source;
    return source;
}

std::string Driver::describeIndirectSource() {
    const auto& source = indirectSource();
    if (source.arguments == 0) return {};
    const char* ahead = source.ahead == AheadArguments::Matched ? "adopted, its counts matched the re-read" : source.ahead == AheadArguments::Differed ? "dropped, its counts differed from the re-read" : "none";
    char text[256];
    std::snprintf(text, sizeof(text), "; DISPATCH_INDIRECT on queue 0x%x, arguments at 0x%llx, driver path %s, read-ahead %s", source.queue, static_cast<unsigned long long>(source.arguments), IndirectPathName(source.path), ahead);
    return text;
}

std::array<std::uint32_t, 5> Driver::readDispatchArguments(std::uint32_t queue, std::uint64_t arguments, std::uint32_t initiator) {
    recordQueuedLabelsBeforeRead(queue);
    if (!resolvingAhead()) {
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Indirect);
        std::lock_guard gpuLock(GuestMemory::GpuMutex());
        Graphics::FinishLeaseWork();
    }
    return Pm4::ReadDispatchArguments(arguments, initiator);
}

void Driver::stopOverLimit(QueueState& queue, const std::array<std::uint32_t, 5>& counts, std::uint64_t arguments, const Submission& submission) {
    if (!Graphics::Recorder::CheckGpuIndirect() || resolvingAhead() || counts[1] == 0 || counts[2] == 0 || counts[3] == 0) return;
    std::array<std::uint32_t, 3> groups{counts[1], counts[2], counts[3]};
    if ((counts[4] & 0x20u) != 0) {
        for (std::uint32_t axis = 0; axis < 3; ++axis) groups[axis] = ThreadDimensionGroups(groups[axis], std::max(readRegister(queue.shader, 0x207 + axis) & 0xffffu, 1u));
    }
    auto localDevice = device.Load();
    if (localDevice == nullptr) {
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Dispatch);
        std::lock_guard gpuLock(GuestMemory::GpuMutex());
        if (device == nullptr) device = std::make_shared<VulkanDevice>();
        localDevice = device;
    }
    const auto* limit = localDevice->WorkGroupCountLimit();
    if (groups[0] <= limit[0] && groups[1] <= limit[1] && groups[2] <= limit[2]) return;
    auto& parked = resolvedAhead();
    parked.erase(currentPacketOffset());
    if (parked.empty()) gateOpened() = true;
    const auto program = (static_cast<std::uint64_t>(readRegister(queue.shader, 0x20c)) << 8u) | (static_cast<std::uint64_t>(readRegister(queue.shader, 0x20d) & 0xffu) << 40u);
    char text[384];
    std::snprintf(text, sizeof(text), "Vulkan dispatch: workgroup count %ux%ux%u read on the CPU from the indirect arguments at 0x%llx (program 0x%llx, queue 0x%x, serial %llu, arguments %ux%ux%u%s) exceeds device limits %ux%ux%u", groups[0], groups[1], groups[2], static_cast<unsigned long long>(arguments), static_cast<unsigned long long>(program), submission.queue, static_cast<unsigned long long>(submission.serial), counts[1], counts[2], counts[3], (counts[4] & 0x20u) != 0 ? " threads" : "", limit[0], limit[1], limit[2]);
    throw std::runtime_error(text);
}

Driver::IndirectDispatchResult Driver::dispatchIndirect(QueueState& queue, std::span<const std::uint32_t> packet, const Submission& submission) {
    const auto arguments = Pm4::DispatchArgumentAddress(packet, queue);
    const auto initiator = packet.back();
    const int path = indirectArgumentsPath(packet, arguments);
    struct Scope {
        IndirectSource& source;
        IndirectSource previous;
        ~Scope() { source = previous; }
    } scope{indirectSource(), indirectSource()};
    scope.source = IndirectSource{arguments, path, submission.queue, AheadArguments::None};
    if (path != IndirectGpu) {
        const auto readStart = std::chrono::steady_clock::now();
        const auto direct = readDispatchArguments(submission.queue, arguments, initiator);
        countIndirect(path, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readStart).count());
        const bool empty = direct[1] == 0 || direct[2] == 0 || direct[3] == 0;
        if (!resolvingAhead()) {
            const auto offset = currentPacketOffset();
            auto& resolved = resolvedAhead();
            const auto found = resolved.find(offset);
            if (!empty && found == resolved.end() && offset < skippedEmptyIndirectEnd()) {
                clearResolvedAhead();
                ++groupCaptureStats().argumentMismatches;
                scope.source.ahead = AheadArguments::Differed;
            } else if (found != resolved.end() && found->second.indirectArguments == 0 && found->second.packet[0] == 0xc0031500u) {
                if (found->second.packet == direct) {
                    scope.source.ahead = AheadArguments::Matched;
                } else {
                    resolved.erase(found);
                    ++groupCaptureStats().argumentMismatches;
                    scope.source.ahead = AheadArguments::Differed;
                }
            }
            if (empty) {
                resolved.erase(offset);
                NoteAheadPrebuildSkipped(offset);
                if (resolved.empty() && offset + packet.size() >= skippedEmptyIndirectEnd()) gateOpened() = true;
            }
        }
        if (empty) {
            if (!resolvingAhead()) {
                try { prebuildSkippedDispatch(queue, initiator, submission); } catch (const std::exception&) {}
            }
            return IndirectDispatchResult::SkippedEmpty;
        }
        stopOverLimit(queue, direct, arguments, submission);
        dispatch(queue, direct, submission);
        return IndirectDispatchResult::DispatchPath;
    }

    const std::array<std::uint32_t, 5> unresolved{0xc0031500u, 0, 0, 0, initiator};
    if (!EmptyIndirectDispatchSkip()) {
        dispatch(queue, unresolved, submission, arguments);
        return IndirectDispatchResult::DispatchPath;
    }
    const auto program = (static_cast<std::uint64_t>(readRegister(queue.shader, 0x20c)) << 8u) | (static_cast<std::uint64_t>(readRegister(queue.shader, 0x20d) & 0xffu) << 40u);
    auto& checking = CheckedIndirectPrograms();
    const auto known = checking.find(program);
    const bool check = known == checking.end() || known->second != NoCheck;
    if (resolvingAhead()) {
        const bool lastEmpty = known != checking.end() && known->second == CheckAfterEmpty;
        if (!check || (prebuildingAhead() && CheckedIndirectPrebuild() && !lastEmpty)) {
            const AheadKnownToRunScope knownToRun(known != checking.end());
            dispatch(queue, unresolved, submission, arguments);
        }
        return IndirectDispatchResult::DispatchPath;
    }
    std::array<std::uint32_t, 5> counts{};
    double readMs = 0;
    if (check) {
        if (DrawPipeline::Active() && DrawPipeline::Queue0().Busy()) DrawPipeline::Queue0().Drain(DrawPipeline::DrainReason::Indirect, 0x16, "dispatch_arguments");
        const auto readStart = std::chrono::steady_clock::now();
        counts = readDispatchArguments(submission.queue, arguments, initiator);
        readMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readStart).count();
        if (counts[1] == 0 || counts[2] == 0 || counts[3] == 0) {
            checking[program] = CheckAfterEmpty;
            auto& parked = resolvedAhead();
            parked.erase(currentPacketOffset());
            NoteAheadPrebuildSkipped(currentPacketOffset());
            pendingDispatchPhases().outcome = DispatchOutcome::Skipped;
            if (parked.empty()) gateOpened() = true;
            NoteEmptyIndirectCheck(program, counts, readMs, -1, false);
            return IndirectDispatchResult::SkippedEmpty;
        }
        stopOverLimit(queue, counts, arguments, submission);
    }
    const auto start = std::chrono::steady_clock::now();
    dispatch(queue, unresolved, submission, arguments);
    const auto dispatchMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const bool expensive = dispatchMs >= CheckedDispatchMs;
    checking[program] = expensive ? CheckAfterCost : NoCheck;
    if (check) NoteEmptyIndirectCheck(program, counts, readMs, dispatchMs, !expensive);
    return IndirectDispatchResult::DispatchPath;
}

}
