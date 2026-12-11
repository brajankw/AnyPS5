#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include <chrono>
#include <cstdlib>

namespace AgcDriver::DriverDetail {

namespace {

const char* EntryOutcomeName(EntryOutcome outcome) {
    switch (outcome) {
        case EntryOutcome::Equal: return "equal";
        case EntryOutcome::EqualData: return "equal but for data words";
        case EntryOutcome::Differing: return "differing";
        case EntryOutcome::QueuedStores: return "queued stores over the captured memory";
        case EntryOutcome::Inaccessible: return "captured page not mapped";
        case EntryOutcome::QueuedLabel: return "queued label";
        case EntryOutcome::FlushingImage: return "image being stored";
        case EntryOutcome::PublishMoved: return "publish generation moved";
        case EntryOutcome::PendingMoved: return "pending serial moved";
        case EntryOutcome::ForgetMoved: return "forget serial moved";
        case EntryOutcome::Count: break;
    }
    return "unknown";
}

}

void Driver::lookupDispatch(std::uint64_t address, const Submission& submission, std::uint64_t key, bool noDispatchCache, bool traceCache, bool profile, std::span<const ShaderRecompiler::MemoryRegion> memory, DispatchPhaseTiming& phaseTiming, std::array<double, DriverPhaseCount>& phaseMs, std::shared_ptr<const ShaderRecompiler::RecompileResult>& compiledResult, std::shared_ptr<DispatchVariant>& keepVariant, std::vector<ShaderRecompiler::MemoryRegion>& captured, std::vector<std::uint32_t>& liveWords, bool& dataHit, bool& cached, bool& validated, std::shared_ptr<DispatchEntry>& missedEntry, bool& missedDiffering, SlowDispatchLookup& slow, const DispatchKeyInputs* relocationInputs, bool* relocatedHit) {
    if (!noDispatchCache) {

        static const bool validateUnlocked = std::getenv("APS5_NO_UNLOCKED_VALIDATE") == nullptr;
        std::unique_lock cacheLock(dispatchCacheMutex);
        ++entryCounters.lookups;
        const auto found = dispatchCache.find(key);
        std::shared_ptr<DispatchEntry> entry = found != dispatchCache.end() ? found->second : nullptr;
        if (entry == nullptr) ++entryCounters.absent;
        if (validateUnlocked) cacheLock.unlock();
        bool relocating = false;
        const auto relocationStarted = std::chrono::steady_clock::now();
        if (entry == nullptr && relocationInputs != nullptr && dispatchRelocationEnabled() && !stampValidate()) {
            if (cacheLock.owns_lock()) cacheLock.unlock();
            entry = relocatedDispatchEntry(*relocationInputs);
            relocating = entry != nullptr;
            if (!validateUnlocked) cacheLock.lock();
        }
        phaseTiming.Phase(PhaseLookup);
        slow.entryFound = entry != nullptr;
        if (entry != nullptr) {
            validated = true;
            const auto& variants = entry->variants;
            slow.variants = variants.size();

            std::shared_ptr<DispatchVariant> variant;
            std::size_t rank = 0;
            const auto generation = variants.front()->generation.load(std::memory_order_acquire);
            bool current = false;
            std::uint64_t restamped = 0;

            auto outcome = EntryOutcome::Differing;
            std::uint64_t imagesFlushed = 0, runsSynced = 0, retriesEqual = 0, retriesMoved = 0, compared = 0;
            std::vector<ShaderRecompiler::MemoryRegion> regions;

            std::vector<std::pair<std::uint32_t, std::uint32_t>> liveData;
            const auto waitedBeforeValidate = profile ? Graphics::Recorder::ThreadWaitedMs() : 0.0;
            if (!stampValidate() || variants.front()->linking != nullptr) {
                const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::DispatchCache);

                std::optional<SampledReadScope> sampling;

                for (std::size_t i = 0; i < variants.size(); ++i) {
                    if (variants[i]->registeredViews != nullptr && !CaptureRegisteredViewsCurrent(*variants[i]->registeredViews)) continue;
                    regions.clear();
                    appendEntryRegions(*variants[i], regions);
                    ++compared;
                    slow.runs += regions.size();
                    for (const auto& region : regions) slow.bytes += region.bytes.size();
                    auto result = validateVariant(address, submission.queue, *variants[i], regions, imagesFlushed, runsSynced, sampling, &liveData);

                    if (gateRetry() && (result == EntryOutcome::PublishMoved || result == EntryOutcome::PendingMoved)) {
                        result = validateVariant(address, submission.queue, *variants[i], regions, imagesFlushed, runsSynced, sampling, &liveData);
                        ++(result == EntryOutcome::Equal || result == EntryOutcome::EqualData ? retriesEqual : retriesMoved);
                    }
                    if (i == 0) outcome = result;
                    if (result == EntryOutcome::Equal || result == EntryOutcome::EqualData) {
                        outcome = result;
                        variant = variants[i];
                        rank = i;
                        dataHit = result == EntryOutcome::EqualData;
                        break;
                    }
                }
                current = variant != nullptr;
            } else {
                variant = variants.front();
                current = variant->registeredViews == nullptr || CaptureRegisteredViewsCurrent(*variant->registeredViews);
                if (!current) variant.reset();
                if (variant != nullptr) {
                    compared = 1;
                    slow.runs += variant->spans.size();
                    for (const auto& span : variant->spans) slow.bytes += span.second;
                    current = true;
                    for (const auto& [begin, bytes] : variant->spans) {
                        GuestMemory::CollectWrites(begin, bytes);
                        if (!GuestMemory::UnchangedSince(begin, bytes, generation)) {
                            current = false;
                            break;
                        }
                    }
                }
                if (!current && variant != nullptr) {

                    std::uint64_t collected = 0;
                    for (const auto& [begin, bytes] : variant->spans) collected = std::max(collected, GuestMemory::CollectWrites(begin, bytes));
                    bool same = collected != 0;
                    if (same) {
                        const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::DispatchCache);
                        PendingView pending;
                        pending.Load();
                        same = validateCaptured(address, submission.queue, variant->captured, *variant->compiled, false, pending);
                    }
                    if (same) {
                        restamped = collected;
                        current = true;
                    }
                }
                if (current) outcome = EntryOutcome::Equal;
            }
            phaseTiming.Phase(PhaseValidate);
            if (profile) {
                const auto waited = std::min(Graphics::Recorder::ThreadWaitedMs() - waitedBeforeValidate, phaseMs[PhaseValidate]);
                phaseMs[PhaseValidate] -= waited;
                phaseMs[PhaseValidateWait] += waited;
            }
            if (!cacheLock.owns_lock()) cacheLock.lock();

            const auto again = dispatchCache.find(key);
            const bool untouched = again != dispatchCache.end() && again->second == entry && variants.front()->generation.load(std::memory_order_acquire) == generation;
            auto& counters = entryCounters;
            if (relocating) {
                counters.relocationUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - relocationStarted).count();
                if (current) ++counters.relocationHits;
                else if (outcome == EntryOutcome::Differing) ++counters.relocationDiffering;
                else ++counters.relocationOther;
            }
            if (!relocating) counters.validateUs += phaseMs[PhaseValidate] * 1000;
            counters.imagesFlushed += imagesFlushed;
            counters.runsSynced += runsSynced;
            for (std::size_t i = 0; i < compared && i < variants.size(); ++i) counters.runsValidated += variants[i]->runs.size();
            counters.retriesEqual += retriesEqual;
            counters.retriesMoved += retriesMoved;
            counters.variantsCompared += compared;
            slow.compared = compared;
            slow.outcome = EntryOutcomeName(outcome);
            if (!relocating) switch (outcome) {
                case EntryOutcome::Equal: ++counters.equal; break;
                case EntryOutcome::EqualData: ++counters.equal; break;
                case EntryOutcome::Differing: ++counters.differing; break;
                case EntryOutcome::QueuedStores: ++counters.queuedStores; break;
                case EntryOutcome::Inaccessible: ++counters.inaccessible; break;
                case EntryOutcome::QueuedLabel: ++counters.queuedLabel; break;
                case EntryOutcome::FlushingImage: ++counters.flushingImage; break;
                case EntryOutcome::PublishMoved: ++counters.publishMoved; break;
                case EntryOutcome::PendingMoved: ++counters.pendingMoved; break;
                case EntryOutcome::ForgetMoved: ++counters.forgetMoved; break;
            }
            if (current) {
                ++counters.variantHitsByRank[rank];
                if (relocating) {
                    applyShaderDataPatches(*variant);
                    if (relocatedHit != nullptr) *relocatedHit = true;
                }
                compiledResult = variant->compiled;
                if (dataHit) {

                    liveWords = CapturedWords(*variant);
                    for (const auto& [position, value] : liveData) liveWords[position] = value;
                    regions.clear();
                    appendEntryRegions(*variant, regions, &liveWords);
                    compiledResult = patchDataWords(*variant, liveWords);
                    ++counters.dataHits;
                    counters.dataWordsRefreshed += liveData.size();
                    ++counters.dataHitsByRank[rank];
                }
                if (stampValidate() && variant->linking == nullptr) {
                    captured = variant->captured;
                } else {

                    captured.reserve(memory.size() + regions.size());
                    captured.assign(memory.begin(), memory.end());
                    captured.insert(captured.end(), regions.begin(), regions.end());
                    if (variant->forgetSerial != GuestMemory::ForgetSerial()) ++counters.forgetSinceInsert;
                }
                keepVariant = variant;
                cached = true;
                ++dispatchCacheHits;
                if (relocating && again == dispatchCache.end()) {
                    auto created = std::make_shared<DispatchEntry>();
                    created->touched = dispatchCacheHits;
                    accountVariant(*variant, true);
                    created->variants.push_back(variant);
                    dispatchOrder.push_front(key);
                    created->order = dispatchOrder.begin();
                    dispatchCache.emplace(key, std::move(created));
                    while (dispatchCache.size() > dispatchCacheEntries() || (dispatchCache.size() > 1 && dispatchCacheVariantBytes > DispatchCacheBytes())) {
                        eraseDispatchEntry(dispatchCache.find(dispatchOrder.back()));
                        ++dispatchCacheEvictions;
                    }
                }
                if (untouched) {
                    if (restamped != 0) variant->generation.store(restamped, std::memory_order_release);

                    if (rank != 0) {
                        auto rotated = std::make_shared<DispatchEntry>();
                        rotated->variants.reserve(variants.size());
                        rotated->variants.push_back(variant);
                        for (std::size_t i = 0; i < variants.size(); ++i) {
                            if (i != rank) rotated->variants.push_back(variants[i]);
                        }
                        rotated->touched = entry->touched;
                        rotated->order = entry->order;
                        again->second = std::move(rotated);
                    }

                    if (dispatchCacheHits - again->second->touched > dispatchCacheEntries() / 8) {
                        dispatchOrder.splice(dispatchOrder.begin(), dispatchOrder, again->second->order);
                        again->second->touched = dispatchCacheHits;
                        ++counters.touches;
                    }
                }
            } else {
                if (traceCache) std::fprintf(stderr, "[dispatch-cache] 0x%llx %s\n", static_cast<unsigned long long>(address), outcome == EntryOutcome::QueuedStores ? "queued stores over the captured memory" : "captured memory changed");

                missedEntry = relocating ? nullptr : entry;
                missedDiffering = !relocating && outcome == EntryOutcome::Differing;
                if (!untouched && !relocating) ++counters.replaced;
            }
            if (profile && std::chrono::steady_clock::now() - counters.lastReport > std::chrono::seconds(10)) {
                counters.lastReport = std::chrono::steady_clock::now();
                reportDispatchCache(counters);
            }
            phaseTiming.Phase(PhaseRelock);
        }
    }
}

}
