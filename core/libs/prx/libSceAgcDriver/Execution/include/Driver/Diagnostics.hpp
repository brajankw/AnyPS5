#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_DIAGNOSTICS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_DIAGNOSTICS_HPP

#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "Recompiler.hpp"
#include <array>
#include <chrono>
#include <filesystem>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ShaderRecompiler {
struct RecompileRequest;
struct RecompileResult;
struct ResourceSnapshot;
struct ShaderInfo;
}

namespace AgcDriver::DriverDetail {

double TraceMs();

bool SkippedShader(std::uint64_t address);

class RefusedDraw final : public std::runtime_error {
public:
    RefusedDraw(std::uint64_t address, const std::string& what) : std::runtime_error(what), address(address) {}
    std::uint64_t address;
};

class DrawCompilePending final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

bool SkipRefusedDraws();
void ReportRejectedDraw(std::string_view reason);
bool AsyncDrawCompile();
std::size_t AsyncComputePipelineWords();
std::chrono::milliseconds AsyncDispatchWait();
std::chrono::milliseconds AsyncComputeWait();
enum class AheadPrebuild : std::size_t { Requested, Built, Present, Failed, Mismatched, Used, Unreached, SkippedEmpty, Late, Count };
void NoteAheadPrebuild(AheadPrebuild what);
std::uint64_t AheadPrebuilds(AheadPrebuild what);

class AheadPrebuildSlot {
public:
    enum class State { Pending, NotRequested, NoModule, Requested };
    void Settle(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& built, bool request);
    State Read(std::uint64_t& low, std::uint64_t& high) const;

private:
    mutable std::mutex mutex;
    std::uint64_t identityLow = 0;
    std::uint64_t identityHigh = 0;
    State state = State::Pending;
};

void NoteAheadPrebuildRequest(std::size_t packetOffset, std::uint64_t address, std::shared_ptr<AheadPrebuildSlot> slot);
void NoteAheadPrebuildRequest(std::size_t packetOffset, std::uint64_t address, std::shared_ptr<const ShaderRecompiler::RecompileResult> result);
void NoteAheadPrebuildUse(std::size_t packetOffset, std::uint64_t address, const ShaderRecompiler::RecompileResult* result);
void NoteAheadPrebuildSkipped(std::size_t packetOffset);
void ForgetAheadPrebuildRequests();

constexpr std::size_t MaxAheadModules = 32;
constexpr std::chrono::milliseconds AheadWalkBudget{50};
std::size_t AheadModulesInFlight();
bool BeginAheadModule();
void EndAheadModule();
void SetAheadModuleHook(void (*hook)());
bool AheadKnownToRun();

class AheadKnownToRunScope {
public:
    explicit AheadKnownToRunScope(bool known);
    ~AheadKnownToRunScope();
    AheadKnownToRunScope(const AheadKnownToRunScope&) = delete;
    AheadKnownToRunScope& operator=(const AheadKnownToRunScope&) = delete;

private:
    bool previous;
};
void RunAheadModuleHook();

enum class ComputeVariantInputKind : std::uint32_t { Dispatch, User, Buffer, Image, Sampler, Specialization, Table, BufferField, ImageField };
enum class ComputeVariantField : std::uint32_t { Present = 0, BufferStride = 1, BufferFormat = 2, BufferTail = 3, BufferMisalignment = 4, ImageFormat = 1, ImageSwizzle = 2, ImageLevels = 3, ImageType = 4, ImageTileMode = 5, ImageMinLod = 6, ImageExtent = 7 };
enum class ComputeVariantDispatchInput : std::uint32_t { Initiator, Resource1, Resource2, Wave, PartialX, PartialY, PartialZ, WindowSelects, GroupLayout, Tables, NullRootReads, SrtPoison, UniformFill };

struct ComputeVariantInput {
    std::uint32_t id = 0;
    std::uint32_t value = 0;
    bool read = true;
};

std::uint32_t ComputeVariantInputId(ComputeVariantInputKind kind, std::uint32_t index, std::uint32_t word);
std::string ComputeVariantInputName(std::uint32_t id);
void AppendComputeVariantInputs(std::vector<ComputeVariantInput>& inputs, const ShaderRecompiler::RecompileResult& result, const ShaderRecompiler::ResourceSnapshot* snapshot, const ShaderRecompiler::ShaderInfo* info);

class ComputeVariantLog {
public:
    ComputeVariantLog(std::size_t lineLimit, std::size_t programLimit, std::size_t variantLimit);
    std::optional<std::string> Note(std::uint64_t program, std::uint64_t variant, std::uint64_t frontEnd, std::size_t words, bool ahead, std::vector<ComputeVariantInput> inputs);

private:
    struct Variant {
        std::uint64_t id = 0;
        std::uint64_t frontEnd = 0;
        std::size_t words = 0;
        std::vector<ComputeVariantInput> inputs;
    };
    struct Program {
        std::vector<Variant> variants;
        std::map<std::uint32_t, std::uint32_t> varying;
    };
    std::mutex mutex;
    std::map<std::uint64_t, Program> programs;
    std::size_t lines = 0;
    std::size_t lineLimit;
    std::size_t programLimit;
    std::size_t variantLimit;
};

void NoteComputeVariant(std::uint64_t program, const ShaderRecompiler::RecompileResult& result, const ShaderRecompiler::ResourceSnapshot* snapshot, const ShaderRecompiler::ShaderInfo* info, std::vector<ComputeVariantInput> inputs, bool ahead);

enum class MaterializeInput : std::size_t { ImageAddresses, ImageWords, BufferAddresses, BufferWords, Samplers, UserData, FlattenedSrt, ImageTables, RegisteredViews, VertexInputs, Count };
using MaterializeInputHashes = std::array<std::uint64_t, static_cast<std::size_t>(MaterializeInput::Count)>;
constexpr double SlowMaterializeMs = 1.0;
MaterializeInputHashes HashMaterializeInputs(const ShaderRecompiler::ResourceSnapshot& snapshot, const ShaderRecompiler::RecompileRequest& request);

class MaterializeLog {
public:
    struct Counts {
        std::uint64_t calls = 0;
        std::uint64_t slow = 0;
        double slowMs = 0.0;
        std::uint64_t firstSeen = 0;
        std::uint64_t unchanged = 0;
        std::array<std::uint64_t, static_cast<std::size_t>(MaterializeInput::Count)> changed{};
        std::uint64_t slowestProgram = 0;
        double slowestMs = 0.0;
    };
    explicit MaterializeLog(std::size_t programLimit);
    void Note(std::uint64_t program, const MaterializeInputHashes& inputs, double ms);
    Counts Take();
    static std::string Line(const Counts& counts);

private:
    std::mutex mutex;
    std::map<std::uint64_t, MaterializeInputHashes> last;
    Counts counts;
    std::size_t programLimit;
};

void NoteMaterialize(std::uint64_t program, const ShaderRecompiler::ResourceSnapshot& snapshot, const ShaderRecompiler::RecompileRequest& request, double ms);

struct SlowDispatchLookup {
    std::uint64_t program = 0;
    double drainMs = 0.0;
    const char* drainSite = nullptr;
    std::size_t queuedItems = 0;
    bool committerRunning = false;
    const char* committerKind = "";
    double committerMs = 0.0;
    double lookupMs = 0.0;
    bool entryFound = false;
    std::size_t variants = 0;
    std::size_t compared = 0;
    std::uint64_t runs = 0;
    std::uint64_t bytes = 0;
    const char* outcome = "";
};

constexpr double SlowDispatchLookupMs = 100.0;
std::string SlowDispatchLookupLine(const SlowDispatchLookup& slow, std::uint64_t suppressed);

class SlowLineLimiter {
public:
    explicit SlowLineLimiter(std::chrono::steady_clock::duration interval);
    std::optional<std::uint64_t> Allow(std::chrono::steady_clock::time_point now);

private:
    std::mutex mutex;
    std::chrono::steady_clock::duration interval;
    std::optional<std::chrono::steady_clock::time_point> last;
    std::uint64_t suppressed = 0;
};

void NoteSlowDispatchLookup(const SlowDispatchLookup& slow);

struct HostMemorySample {
    std::optional<std::uint64_t> privateBytes;
    std::optional<std::uint64_t> workingSetBytes;
    std::optional<std::uint64_t> guestPrivateBytes;
    std::uint64_t guestMappedBytes = 0;
    std::uint64_t guestRegions = 0;
    std::uint64_t dispatchEntries = 0;
    std::uint64_t dispatchBytes = 0;
    std::uint64_t drawEntries = 0;
    std::uint64_t drawBytes = 0;
    std::uint64_t compilesInFlight = 0;
    std::uint64_t compileChargedBytes = 0;
    std::uint64_t resultMemoBytes = 0;
    std::uint64_t resultMemoTableBytes = 0;
    std::uint64_t resourcePlanBytes = 0;
    std::uint64_t resourcePlans = 0;
    std::uint64_t queuedCommits = 0;
    std::uint64_t journalLoadedBytes = 0;
    std::uint64_t diskCacheMappedBytes = 0;
    std::uint64_t hostImportBytes = 0;
    std::string hostImportCensus;
    std::optional<std::uint64_t> sharedResidentBytes;
    std::uint64_t spirvReleases = 0;
    std::uint64_t spirvReleasedBytes = 0;
    std::uint64_t spirvReleaseRefusals = 0;
    std::string pipelineMemory;
    std::optional<ShaderRecompiler::RecompilerHeldTotals> recompilerHeld;
};

std::optional<std::int64_t> HostMemoryRemainder(const HostMemorySample& sample);
std::string HostMemoryLine(const HostMemorySample& sample);
bool HostMemoryLineEnabled();
HostMemorySample SampleHostMemory();
void StartHostMemoryReporter();
void StopHostMemoryReporter();

enum class RegionKind : std::uint8_t { Private, Mapped, Image };
enum class ViewSource : std::uint8_t { Unknown, Section, File, DiskCache };

struct AddressRegion {
    std::uint64_t base = 0;
    std::uint64_t bytes = 0;
    RegionKind kind = RegionKind::Private;
    ViewSource source = ViewSource::Unknown;
    std::optional<std::uint64_t> resident;
};

struct ViewResidency {
    std::uint64_t views = 0;
    std::uint64_t mapped = 0;
    std::uint64_t resident = 0;
};

struct ResidentSplit {
    std::optional<std::uint64_t> privateBytes;
    std::optional<std::uint64_t> sharedBytes;
};

ResidentSplit ReadResidentSplit();

constexpr std::size_t CensusSizeClasses = 5;
constexpr std::size_t CensusLargest = 8;

struct AddressCensus {
    std::uint64_t regions = 0;
    std::uint64_t arenaPrivate = 0;
    std::uint64_t arenaMapped = 0;
    std::uint64_t outsidePrivate = 0;
    std::uint64_t outsideMapped = 0;
    std::uint64_t image = 0;
    std::array<std::uint64_t, CensusSizeClasses> privateClassBytes{};
    std::array<std::uint64_t, CensusSizeClasses> privateClassRegions{};
    std::vector<std::uint64_t> largestPrivate;
    std::optional<std::uint64_t> heaps;
    std::uint64_t heapCommitted = 0;
    std::uint64_t heapAllocated = 0;
    std::optional<std::uint64_t> privateResident;
    std::optional<std::uint64_t> sharedResident;
    std::uint64_t graphicsPipelines = 0;
    double walkMs = 0.0;
    bool residencyKnown = false;
    ViewResidency arenaViews;
    ViewResidency diskCacheViews;
    ViewResidency sectionViews;
    ViewResidency fileViews;
    ViewResidency images;
};

AddressCensus CensusOfRegions(std::span<const AddressRegion> committed, std::uint64_t arenaBase, std::uint64_t arenaBytes);
std::string HostCensusLine(const AddressCensus& census);
AddressCensus TakeHostCensus();
AddressCensus TakeHostCensus(const std::filesystem::path& diskCacheDirectory);

class SlidingWaitBudget {
public:
    using Clock = std::chrono::steady_clock;
    struct Grant {
        std::uint64_t id = 0;
        Clock::duration allowed{};
    };
    SlidingWaitBudget(Clock::duration perWait, Clock::duration window, Clock::duration total);
    Grant Take(Clock::time_point now);
    void Finish(const Grant& grant, Clock::time_point end);

private:
    Clock::duration perWait;
    Clock::duration window;
    Clock::duration total;
    std::mutex mutex;
    std::uint64_t nextId = 1;
    std::map<std::uint64_t, std::pair<Clock::time_point, Clock::time_point>> waits;
};

SlidingWaitBudget& ComputePipelineWaitBudget();

class BackgroundWaitScope {
public:
    BackgroundWaitScope();
    ~BackgroundWaitScope();
    BackgroundWaitScope(const BackgroundWaitScope&) = delete;
    BackgroundWaitScope& operator=(const BackgroundWaitScope&) = delete;

private:
    bool previous;
};

class SynchronousDrawCompileScope {
public:
    SynchronousDrawCompileScope();
    ~SynchronousDrawCompileScope();
    SynchronousDrawCompileScope(const SynchronousDrawCompileScope&) = delete;
    SynchronousDrawCompileScope& operator=(const SynchronousDrawCompileScope&) = delete;

private:
    bool previous;
};

bool AwaitBackgroundJob(std::mutex& mutex, const bool& finished, bool& waited, bool expected = true);
void NoteDispatchDropped(std::uint64_t address);
enum class SkippedDispatch : std::size_t { PipelineBuilding, ShaderPreparing, Refused, ShaderSkipped, Count };
void NoteSkippedDispatch(SkippedDispatch why);
std::uint64_t SkippedDispatches(SkippedDispatch why);
void NoteDispatchRecorded(std::uint64_t address);

void ReportRefusedDraw(const RefusedDraw& refused);
std::optional<std::size_t> RefusedShaderCount();

bool SkipRefusedDispatches();
void ReportRefusedDispatch(std::uint64_t address, std::string_view reason);
bool RefusedDispatch(std::uint64_t address);
std::size_t MaxComputeSpirvWords();

void require(bool condition, const char* reason);

std::uint32_t readRegister(const Registers& registers, std::uint32_t offset);

std::uint32_t readUserData(const Registers& shader, std::uint32_t offset);

}

#endif
