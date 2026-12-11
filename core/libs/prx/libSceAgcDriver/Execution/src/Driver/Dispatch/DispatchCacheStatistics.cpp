#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "Optimization/ResourceProgram.hpp"

namespace AgcDriver::DriverDetail {

void Driver::classifyDiffering(std::uint64_t program, std::uint64_t key, const DispatchVariant& old, const DispatchVariant& fresh, const ShaderRecompiler::ResourceCapture* capture, EntryCounters& counters) {
    ++counters.differingClassified;
    ++counters.differingByProgram[program];
    const auto valueSet = [](const DispatchVariant& variant) {
        std::uint64_t hash = 0xcbf29ce484222325ull;
        const auto mix = [&](std::uint64_t value) {
            hash ^= value;
            hash *= 0x100000001b3ull;
        };
        mix(variant.runs.size());
        for (const auto& [begin, end] : variant.runs) {
            mix(begin);
            mix(end);
        }
        const auto words = CapturedWords(variant);
        mix(words.size());
        for (const auto word : words) mix(word);
        return hash;
    };
    const auto oldWords = CapturedWords(old);
    const auto freshWords = CapturedWords(fresh);
    auto& ring = priorValueSets[key];
    if (std::find(ring.begin(), ring.end(), valueSet(fresh)) != ring.end()) ++counters.differingMatchedPrior;
    ring.push_front(valueSet(old));
    while (ring.size() > 3) ring.pop_back();
    if (priorValueSets.size() > dispatchCacheEntries()) priorValueSets.clear();
    if (old.runs != fresh.runs || oldWords.size() != freshWords.size()) {
        ++counters.differingRunsChanged;
        ++counters.differingWalk;
        return;
    }
    const auto baseWord = [&](const std::vector<ShaderRecompiler::DescriptorValue>& values, std::uint32_t value) {
        return std::any_of(values.begin(), values.end(), [&](const ShaderRecompiler::DescriptorValue& descriptor) { return descriptor.dwordCount >= 2 && (descriptor.dwords[0] == value || descriptor.dwords[1] == value); });
    };
    std::size_t words = 0, addressWords = 0, dataWords = 0;
    for (std::size_t i = 0; i < freshWords.size(); ++i) {
        if (oldWords[i] == freshWords[i]) continue;
        ++words;
        counters.differingPositions.insert(i);
        counters.differingFirstPosition = std::min(counters.differingFirstPosition, i);
        counters.differingLastPosition = std::max(counters.differingLastPosition, i);
        const auto value = freshWords[i];
        if (capture != nullptr && (baseWord(capture->snapshot.buffers, value) || baseWord(capture->snapshot.images, value))) ++addressWords;
        else if (capture != nullptr && std::find(capture->snapshot.flattenedSrt.begin(), capture->snapshot.flattenedSrt.end(), value) != capture->snapshot.flattenedSrt.end()) ++dataWords;
    }
    counters.differingWords += words;
    ++counters.differingWordBuckets[words <= 1 ? 0 : words <= 4 ? 1 : words <= 16 ? 2 : 3];
    if (words == 0) ++counters.differingWalk;
    else if (addressWords == words) ++counters.differingAddress;
    else if (dataWords == words) ++counters.differingData;
    else if (addressWords + dataWords == 0) ++counters.differingWalk;
    else ++counters.differingMixed;
}

void Driver::reportDispatchCache(EntryCounters& counters) {
    const auto count = [](std::uint64_t value) { return static_cast<unsigned long long>(value); };
    const auto validated = counters.lookups - counters.absent;
    AgcDriver::ProfilePrint_nid_no_patch("[dispatch-cache] %llu lookups (10 s): %llu no entry, %llu validated by value in %.1f us each: %llu equal, %llu differing, %llu recaptured over queued stores, %llu page not mapped, %llu queued label, %llu image being stored, %llu publish generation moved, %llu pending serial moved, %llu forget serial moved (%llu pending images stored first, %llu pending runs synced first, %llu equal entries inserted before a forget; gate retried %llu: %llu equal, %llu moved again); runs per entry %.1f validated / %.1f inserted; %llu misses found the entry replaced meanwhile; %llu inserts (%llu captures not kept: unstable), %llu evictions in total, %zu entries, %llu LRU moves; relocation: %llu lookups without an entry tried it (%llu unreadable), %llu found an entry by content, %llu variants refused, %llu hits, re-walk misses %llu differing / %llu other, %.1f ms looking and re-walking, %llu verified, %llu learned\n", count(counters.lookups), count(counters.absent), count(validated), validated != 0 ? counters.validateUs / static_cast<double>(validated) : 0.0, count(counters.equal), count(counters.differing), count(counters.queuedStores), count(counters.inaccessible), count(counters.queuedLabel), count(counters.flushingImage), count(counters.publishMoved), count(counters.pendingMoved), count(counters.forgetMoved), count(counters.imagesFlushed), count(counters.runsSynced), count(counters.forgetSinceInsert), count(counters.retriesEqual + counters.retriesMoved), count(counters.retriesEqual), count(counters.retriesMoved), validated != 0 ? static_cast<double>(counters.runsValidated) / static_cast<double>(validated) : 0.0, counters.inserts != 0 ? static_cast<double>(counters.runsInserted) / static_cast<double>(counters.inserts) : 0.0, count(counters.replaced), count(counters.inserts), count(counters.unstable), count(dispatchCacheEvictions), dispatchCache.size(), count(counters.touches), count(counters.relocationTried), count(counters.relocationUnreadable), count(counters.relocationFound), count(counters.relocationRefused), count(counters.relocationHits), count(counters.relocationDiffering), count(counters.relocationOther), counters.relocationUs / 1000.0, count(counters.relocationVerified), count(counters.relocationLearned));
    AgcDriver::ProfilePrint_nid_no_patch("[dispatch-cache] misses without an entry (10 s): %llu of %llu had their key evicted before; relocation: %llu found no shape learned for the program, %llu found no alias for the content read through its pointers, %llu found the alias's donor evicted; %llu shapes tried (up to %zu kept per program), %llu entries found through a shape other than the last learned; tables: %llu relocated variants proven to read the same tables, %llu refused; learning at insert: %llu learned, refused for %llu programs with image or bindless tables under APS5_NO_DISPATCH_TABLE_RELOCATION, %llu with no movable pointer word, %llu linked, %llu reading more than %zu words through pointers, %llu unreadable; %llu learned shapes replaced a different one; alias table cleared %llu times (%zu aliases, %zu programs learned); results not stored: %llu staged builds, %llu with poisoned reads\n", count(counters.absentEvicted), count(counters.absent), count(counters.relocationUnlearned), count(counters.relocationNoAlias), count(counters.relocationDonorGone), count(counters.shapesTried), dispatchRelocationShapes(), count(counters.foundByLaterShape), count(counters.tablesProven), count(counters.tablesRefused), count(counters.relocationLearned), count(counters.learnTables), count(counters.learnNoWord), count(counters.learnLinked), count(counters.learnTooManyReads), DispatchRelocationReadWords(), count(counters.learnUnreadable), count(counters.learnReplaced), count(counters.aliasesCleared), dispatchAliases.size(), dispatchRelocations.size(), count(counters.uncachedStaged), count(counters.uncachedPoisoned));
    std::vector<std::pair<std::uint64_t, std::uint64_t>> programs(counters.differingByProgram.begin(), counters.differingByProgram.end());
    std::sort(programs.begin(), programs.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string top;
    for (std::size_t i = 0; i < programs.size() && i < 8; ++i) {
        char text[48];
        std::snprintf(text, sizeof(text), " 0x%llx x%llu", static_cast<unsigned long long>(programs[i].first), count(programs[i].second));
        top += text;
    }
    AgcDriver::ProfilePrint_nid_no_patch("[dispatch-cache] differing by class (10 s, %llu classified): address-only %llu, data-only %llu, walk %llu, mixed %llu (runs changed %llu); matched one of the last 3 value sets %llu; differing words %llu in total (misses with 1 / 2-4 / 5-16 / >16 words: %llu / %llu / %llu / %llu), %zu distinct positions (first %zu, last %zu); top programs by differing:%s\n", count(counters.differingClassified), count(counters.differingAddress), count(counters.differingData), count(counters.differingWalk), count(counters.differingMixed), count(counters.differingRunsChanged), count(counters.differingMatchedPrior), count(counters.differingWords), count(counters.differingWordBuckets[0]), count(counters.differingWordBuckets[1]), count(counters.differingWordBuckets[2]), count(counters.differingWordBuckets[3]), counters.differingPositions.size(), counters.differingPositions.empty() ? std::size_t{0} : counters.differingFirstPosition, counters.differingLastPosition, top.c_str());
    std::string ranks;
    for (std::size_t rank = 0; rank < dispatchVariants(); ++rank) {
        char text[32];
        std::snprintf(text, sizeof(text), "%s%llu", rank == 0 ? "" : " / ", count(counters.variantHitsByRank[rank]));
        ranks += text;
    }
    AgcDriver::ProfilePrint_nid_no_patch("[dispatch-cache] variants (10 s, k = %zu): hits by rank 1..k %s; %.2f variants compared per validation; %llu inserted into an entry, %llu evicted beyond k; %.2f variants per entry (%llu over %zu entries, ~%.1f MiB of a %.1f MiB budget); captured pages %s: %llu distinct page groups, %.1f MiB held, %llu references worth %.1f MiB as per-entry copies\n", dispatchVariants(), ranks.c_str(), validated != 0 ? static_cast<double>(counters.variantsCompared) / static_cast<double>(validated) : 0.0, count(counters.variantsInserted), count(counters.variantsEvicted), dispatchCache.empty() ? 0.0 : static_cast<double>(dispatchCacheVariants) / static_cast<double>(dispatchCache.size()), count(dispatchCacheVariants), dispatchCache.size(), static_cast<double>(dispatchCacheVariantBytes) / (1024.0 * 1024.0), static_cast<double>(DispatchCacheBytes()) / (1024.0 * 1024.0), DispatchCacheSharedPages() ? "shared" : "copied per entry (APS5_NO_DISPATCH_CACHE_SHARED_PAGES)", count(dispatchCacheChunks.Footprint().chunks), static_cast<double>(dispatchCacheChunks.Footprint().bytes) / (1024.0 * 1024.0), count(dispatchCacheChunks.Footprint().references), static_cast<double>(dispatchCacheChunks.Footprint().referencedBytes) / (1024.0 * 1024.0));
    std::string dataRanks;
    for (std::size_t rank = 0; rank < dispatchVariants(); ++rank) {
        char text[32];
        std::snprintf(text, sizeof(text), "%s%llu", rank == 0 ? "" : " / ", count(counters.dataHitsByRank[rank]));
        dataRanks += text;
    }
    AgcDriver::ProfilePrint_nid_no_patch("[dispatch-cache] data hits (10 s): %llu (%llu words refreshed; by rank 1..k %s; %llu data variants missed on pending runs), verified %llu; inserts with data positions %llu of %llu (%.1f positions each), leaves skipped: unmapped %llu, mismatched %llu, aliased %llu\n", count(counters.dataHits), count(counters.dataWordsRefreshed), dataRanks.c_str(), count(dataPendingMisses.exchange(0, std::memory_order_relaxed)), count(counters.dataVerified), count(counters.dataInserts), count(counters.inserts), counters.dataInserts != 0 ? static_cast<double>(counters.dataPositionsInserted) / static_cast<double>(counters.dataInserts) : 0.0, count(counters.dataLeavesUnmapped), count(counters.dataLeavesMismatched), count(counters.dataLeavesAliased));
    counters = EntryCounters{};
}

}
