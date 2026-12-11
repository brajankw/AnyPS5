#include "ComputePipelineFixture.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineCache.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineJournal.hpp"
#include "prx/libSceAgcDriver/Execution/include/CompileBudget.hpp"
#include "prx/libc/include/LogFile.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "ShaderCacheDirectory.hpp"
#include "ShaderDiskCache.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

constexpr std::size_t MaxImportedCacheBytes = std::size_t{4} << 30u;

std::atomic<const char*> stage{"starting"};
std::atomic<bool> leavingMain{false};

void Final(const std::string& text) {
    const auto line = "compute pipeline replay: " + text + " (" + AgcDriver::HostMemoryStateText() + ")\n";
    std::fflush(nullptr);
    log_file::CrashWrite(log_file::StandardError, line.data(), line.size());
}

void Stage(const char* what) {
    stage.store(what, std::memory_order_release);
    const auto line = std::string("compute pipeline replay step: ") + what + " (" + AgcDriver::HostMemoryStateText() + ")\n";
    std::fputs(line.c_str(), stderr);
    std::fflush(stderr);
    LogFileFlush_nid_no_patch();
}

void ReportExitOutsideMain() {
    if (leavingMain.load(std::memory_order_acquire)) return;
    Final(std::string("the process is exiting through exit() while ") + stage.load(std::memory_order_acquire) + ", not from main");
}

[[noreturn]] void ReportTerminate() {
    Final(std::string("std::terminate was called while ") + stage.load(std::memory_order_acquire));
    std::abort();
}

int Leave(int code) {
    if (code != 0) Final("exits with code " + std::to_string(code) + " while " + stage.load(std::memory_order_acquire));
    leavingMain.store(true, std::memory_order_release);
    return code;
}

#ifdef _WIN32
std::atomic<unsigned> exceptionLines{0};

LONG WINAPI ReportFirstChance(EXCEPTION_POINTERS* pointers) {
    const auto code = pointers->ExceptionRecord->ExceptionCode;
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case 0xc0000017u:
        case 0xc0000374u:
            break;
        default:
            return EXCEPTION_CONTINUE_SEARCH;
    }
    if (exceptionLines.fetch_add(1, std::memory_order_relaxed) >= 4) return EXCEPTION_CONTINUE_SEARCH;
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    const bool known = GlobalMemoryStatusEx(&status) != 0;
    char line[256];
    const int length = std::snprintf(line, sizeof(line), "compute pipeline replay note: first-chance exception 0x%08lx at %p on thread %lu while %s (free physical %llu MiB, page file available %llu MiB)\n", static_cast<unsigned long>(code), pointers->ExceptionRecord->ExceptionAddress, static_cast<unsigned long>(GetCurrentThreadId()), stage.load(std::memory_order_acquire), known ? static_cast<unsigned long long>(status.ullAvailPhys >> 20u) : 0ull, known ? static_cast<unsigned long long>(status.ullAvailPageFile >> 20u) : 0ull);
    if (length > 0) log_file::CrashWrite(log_file::StandardError, line, static_cast<std::size_t>(std::min<int>(length, static_cast<int>(sizeof(line) - 1))));
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

struct Options {
    std::filesystem::path source;
    std::filesystem::path cacheIn;
    std::filesystem::path cacheOut;
    std::filesystem::path output;
    std::filesystem::path fixtureDirectory;
    std::filesystem::path warmDirectory;
    std::filesystem::path warmJournal;
    std::vector<std::filesystem::path> mergeInputs;
    std::size_t minWords = 0u;
    std::uint32_t jobs = 0u;
    bool fixture = false;
    bool inspect = false;
    bool validateSpirv = true;
    bool exactSpecialization = false;
    bool mergeCaches = false;
    bool wrapApvp = false;
    bool replaceOutput = false;
};

Options Parse(int argc, char** argv) {
    Options result;
    bool minWordsSet = false;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        const auto value = [&](std::filesystem::path& destination) {
            if (!destination.empty() || ++index == argc || *argv[index] == '\0') throw std::runtime_error("missing or repeated option: " + std::string(argument));
            destination = argv[index];
        };
        if (argument == "--cache-in") value(result.cacheIn);
        else if (argument == "--cache-out") value(result.cacheOut);
        else if (argument == "--output") value(result.output);
        else if (argument == "--write-fixture") value(result.fixtureDirectory);
        else if (argument == "--warm-captures") value(result.warmDirectory);
        else if (argument == "--warm-journal") value(result.warmJournal);
        else if (argument == "--min-words") {
            if (minWordsSet || ++index == argc || *argv[index] == '\0') throw std::runtime_error("missing or repeated option: --min-words");
            const std::string_view text(argv[index]);
            std::size_t parsedWords = 0u;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), parsedWords);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) throw std::runtime_error("invalid --min-words value: " + std::string(text));
            result.minWords = parsedWords;
            minWordsSet = true;
        }
        else if (argument == "--jobs") {
            if (result.jobs != 0u || ++index == argc || *argv[index] == '\0') throw std::runtime_error("missing or repeated option: --jobs");
            const std::string_view text(argv[index]);
            std::uint32_t parsedJobs = 0u;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), parsedJobs);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || parsedJobs == 0u) throw std::runtime_error("invalid --jobs value: " + std::string(text));
            result.jobs = std::min(parsedJobs, 32u);
        }
        else if (argument == "--fixture" && !result.fixture) result.fixture = true;
        else if (argument == "--inspect" && !result.inspect) result.inspect = true;
        else if (argument == "--no-validate" && result.validateSpirv) result.validateSpirv = false;
        else if (argument == "--exact-specialization" && !result.exactSpecialization) result.exactSpecialization = true;
        else if (argument == "--merge-caches" && !result.mergeCaches) result.mergeCaches = true;
        else if (argument == "--apvp" && !result.wrapApvp) result.wrapApvp = true;
        else if (argument == "--replace" && !result.replaceOutput) result.replaceOutput = true;
        else if (argument.starts_with("--")) throw std::runtime_error("unknown or repeated argument: " + std::string(argument));
        else if (result.mergeCaches) result.mergeInputs.emplace_back(argument);
        else if (!result.source.empty()) throw std::runtime_error("unknown or repeated argument: " + std::string(argument));
        else result.source = argument;
    }
    const bool warming = !result.warmDirectory.empty() || !result.warmJournal.empty();
    const auto modes = static_cast<int>(!result.source.empty()) + static_cast<int>(result.fixture) + static_cast<int>(!result.fixtureDirectory.empty()) + static_cast<int>(result.mergeCaches) + static_cast<int>(!result.warmDirectory.empty()) + static_cast<int>(!result.warmJournal.empty());
    if (modes != 1) throw std::runtime_error("select a capture file, --fixture, --write-fixture DIRECTORY, --merge-caches, --warm-captures DIRECTORY, or --warm-journal FILE");
    if (minWordsSet && result.warmJournal.empty()) throw std::runtime_error("--min-words requires --warm-journal");
    if (!result.fixtureDirectory.empty() && (!result.cacheIn.empty() || !result.cacheOut.empty() || !result.output.empty() || result.inspect || !result.validateSpirv || result.exactSpecialization || result.wrapApvp || result.replaceOutput || result.jobs != 0u)) throw std::runtime_error("--write-fixture cannot be combined with replay options");
    if (result.mergeCaches) {
        if (result.mergeInputs.empty()) throw std::runtime_error("--merge-caches requires at least one input cache file");
        if (result.cacheOut.empty()) throw std::runtime_error("--merge-caches requires --cache-out FILE");
        if (!result.cacheIn.empty() || !result.output.empty() || result.inspect || result.exactSpecialization || result.jobs != 0u) throw std::runtime_error("--merge-caches cannot be combined with replay options");
    } else if (warming) {
        if (result.cacheOut.empty()) throw std::runtime_error("--warm-captures and --warm-journal require --cache-out FILE");
        if (!result.output.empty() || result.inspect) throw std::runtime_error("--warm-captures and --warm-journal cannot be combined with --output or --inspect");
    } else if (result.wrapApvp || result.replaceOutput || result.jobs != 0u) {
        throw std::runtime_error("--apvp, --replace, and --jobs require --merge-caches, --warm-captures, or --warm-journal");
    }
    for (const auto& path : {result.cacheOut, result.output}) {
        if (!path.empty() && !result.replaceOutput && std::filesystem::exists(path)) throw std::runtime_error("output already exists: " + path.string());
    }
    if (!result.cacheOut.empty() && !result.output.empty() && std::filesystem::absolute(result.cacheOut).lexically_normal() == std::filesystem::absolute(result.output).lexically_normal()) throw std::runtime_error("cache and report must use different paths");
    return result;
}

std::filesystem::path SelfExecutablePath(const char* argv0) {
#ifdef _WIN32
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0u) break;
        if (len < buffer.size()) {
            buffer.resize(len);
            return std::filesystem::path(buffer);
        }
        buffer.resize(buffer.size() * 2u);
    }
#else
    std::error_code error;
    const auto link = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error && !link.empty()) return link;
#endif
    return std::filesystem::path(argv0);
}

bool SpawnWorker(const std::filesystem::path& exe, const std::filesystem::path& capturePath, const std::filesystem::path& cacheOutPath, bool exactSpec) {
#ifdef _WIN32
    const auto quote = [](const std::wstring& value) {
        std::wstring out(1, L'"');
        for (const wchar_t ch : value) {
            if (ch == L'"') out += L"\\\"";
            else out.push_back(ch);
        }
        out.push_back(L'"');
        return out;
    };
    std::wstring cmd = quote(exe.wstring()) + L" " + quote(capturePath.wstring()) + L" --no-validate --cache-out " + quote(cacheOutPath.wstring());
    if (exactSpec) cmd += L" --exact-specialization";
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    HANDLE nullOut = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    if (nullOut != INVALID_HANDLE_VALUE) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = nullOut;
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    }
    PROCESS_INFORMATION process{};
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, nullOut != INVALID_HANDLE_VALUE ? TRUE : FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    if (nullOut != INVALID_HANDLE_VALUE) CloseHandle(nullOut);
    if (!ok) return false;
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return exitCode == 0;
#else
    const pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) {
        const int devNull = open("/dev/null", O_WRONLY);
        if (devNull >= 0) {
            dup2(devNull, STDOUT_FILENO);
            close(devNull);
        }
        std::string exeStr = exe.string();
        std::string capStr = capturePath.string();
        std::string outStr = cacheOutPath.string();
        std::vector<char*> args{exeStr.data(), capStr.data(), const_cast<char*>("--no-validate"), const_cast<char*>("--cache-out"), outStr.data()};
        if (exactSpec) args.push_back(const_cast<char*>("--exact-specialization"));
        args.push_back(nullptr);
        execv(exeStr.c_str(), args.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

std::vector<std::byte> ReadCache(const std::filesystem::path& path) {
    if (path.empty()) return {};
    const auto bytes = std::filesystem::file_size(path);
    if (bytes == 0 || bytes > MaxImportedCacheBytes) throw std::runtime_error("imported pipeline cache must contain 1 byte to 4 GiB");
    std::vector<std::byte> raw(static_cast<std::size_t>(bytes));
    std::ifstream input(path, std::ios::binary);
    input.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    if (!input || input.peek() != std::char_traits<char>::eof()) throw std::runtime_error("could not read complete pipeline cache: " + path.string());
    const auto payload = AgcDriver::Graphics::PipelineCache::UnwrapFilePayload(raw);
    if (payload.data() == raw.data() && payload.size() == raw.size()) return raw;
    return std::vector<std::byte>(payload.begin(), payload.end());
}

void WriteBytes(const std::filesystem::path& path, std::span<const std::byte> bytes, bool replace = false) {
    if (replace) {
        if (!ShaderRecompiler::WriteFileAtomically(path, bytes)) throw std::runtime_error("could not write complete output: " + path.string());
        return;
    }
    if (std::filesystem::exists(path)) throw std::runtime_error("output already exists: " + path.string());
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) throw std::runtime_error("could not write complete output: " + path.string());
}

std::string Quote(std::string_view text) {
    std::ostringstream result;
    result << '"';
    for (const unsigned char character : text) {
        if (character == '\\' || character == '"') result << '\\' << character;
        else if (character < 0x20u) result << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<unsigned>(character);
        else result << character;
    }
    result << '"';
    return result.str();
}

std::string Uuid(std::span<const std::uint8_t> bytes) {
    std::ostringstream result;
    for (const auto byte : bytes) result << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(byte);
    return result.str();
}

template<typename TDevice>
void WriteDevice(std::ostream& output, const TDevice& device) {
    output << "{\"name\":" << Quote(device.deviceName)
           << ",\"vendor_id\":" << device.vendorId << ",\"device_id\":" << device.deviceId
           << ",\"driver_version_raw\":" << device.driverVersion << ",\"api_version_raw\":" << device.apiVersion
           << ",\"pipeline_cache_uuid\":" << Quote(Uuid(device.pipelineCacheUuid)) << '}';
}

std::string Report(const Options& options, const AgcDriver::ComputePipelineCapture& capture, const AgcDriver::ComputePipelineReplayResult& replay) {
    std::ostringstream output;
    output << std::setprecision(12)
           << "{\n  \"schema_version\":1,\n  \"source\":" << Quote(options.fixture ? "synthetic-no-op-compute" : options.source.string())
           << ",\n  \"capture_identity\":" << Quote(capture.Identity())
           << ",\n  \"capture_identity_algorithm\":\"fnv1a64\""
           << ",\n  \"spirv_words\":" << capture.spirv.size()
           << ",\n  \"descriptor_sets\":" << capture.sets.size()
           << ",\n  \"push_constant_ranges\":" << capture.pushConstants.size()
           << ",\n  \"specialization_constants\":" << capture.specialization.size()
           << ",\n  \"required_subgroup_size\":" << capture.requiredSubgroupSize
           << ",\n  \"pipeline_flags\":" << capture.flags
           << ",\n  \"replay_pipeline_flags\":" << (capture.flags | (options.inspect ? static_cast<VkPipelineCreateFlags>(VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR) : 0u))
           << ",\n  \"stage_flags\":" << capture.stageFlags
           << ",\n  \"captured_device\":";
    WriteDevice(output, capture);
    output << ",\n  \"replay_device\":";
    WriteDevice(output, replay);
    output << ",\n  \"application_cache_policy\":" << Quote(options.cacheIn.empty() ? "fresh" : "imported")
           << ",\n  \"cache_import_path\":" << Quote(options.cacheIn.string())
           << ",\n  \"cache_import_bytes\":" << replay.initialCacheBytes
           << ",\n  \"cache_export_path\":" << Quote(options.cacheOut.string())
           << ",\n  \"cache_export_bytes\":" << (options.cacheOut.empty() ? 0u : replay.cache.size())
           << ",\n  \"driver_cache_state\":\"uncontrolled\""
           << ",\n  \"dispatch_count\":0,\n  \"pipeline_statistics\":" << (options.inspect ? "true" : "false")
           << ",\n  \"mode\":" << Quote(options.inspect ? "inspection" : "benchmark");
    if (options.inspect) {
        output << ",\n  \"milliseconds\":null\n}\n";
    } else {
        output << ",\n  \"milliseconds\":{\"shader_module\":" << replay.moduleMilliseconds
               << ",\"layout\":" << replay.layoutMilliseconds << ",\"pipeline_create\":" << replay.pipelineMilliseconds
               << ",\"cache\":" << replay.cacheMilliseconds << ",\"replay_total\":" << replay.totalMilliseconds << "}\n}\n";
    }
    return output.str();
}

int WarmCaptures(const Options& options, const char* argv0, std::vector<std::filesystem::path> captures, std::chrono::steady_clock::time_point started) {
    if (captures.empty()) throw std::runtime_error("no compute pipeline captures to warm");
    std::vector<std::byte> baseCache;
    if (!options.cacheIn.empty()) baseCache = ReadCache(options.cacheIn);
    else if (options.replaceOutput && std::filesystem::exists(options.cacheOut)) baseCache = ReadCache(options.cacheOut);
    std::vector<std::filesystem::path> pendingCaptures;
    std::size_t skippedCount = 0u;
    if (!baseCache.empty()) {
        AgcDriver::VulkanDevice probeDevice(AgcDriver::VulkanDevice::CompileOnly{});
        const auto cachedFlags = probeDevice.ProbeCachedComputePipelines(captures, baseCache, options.exactSpecialization);
        for (std::size_t idx = 0u; idx < captures.size(); ++idx) {
            if (cachedFlags[idx]) ++skippedCount;
            else pendingCaptures.push_back(captures[idx]);
        }
        if (skippedCount != 0u) std::fprintf(stderr, "[warm] skipped %zu/%zu already cached pipelines\n", skippedCount, captures.size());
    } else {
        pendingCaptures = captures;
    }
    if (pendingCaptures.empty()) {
        if (options.wrapApvp) {
            const auto wrapped = AgcDriver::Graphics::PipelineCache::WrapFilePayload(baseCache);
            WriteBytes(options.cacheOut, wrapped, options.replaceOutput);
        } else {
            WriteBytes(options.cacheOut, baseCache, options.replaceOutput);
        }
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::cout << "{\"warmed\":0,\"skipped\":" << skippedCount << ",\"failed\":0,\"jobs\":0,\"merged_bytes\":" << baseCache.size() << ",\"apvp\":" << (options.wrapApvp ? "true" : "false") << ",\"seconds\":" << std::fixed << std::setprecision(2) << seconds << "}\n";
        return 0;
    }
    const auto exe = SelfExecutablePath(argv0);
    const auto workerCount = std::min<std::size_t>(pendingCaptures.size(), options.jobs != 0u ? options.jobs : std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 16u));
    std::error_code tempError;
    const auto tempDir = std::filesystem::temp_directory_path(tempError);
    if (tempError) throw std::runtime_error("cannot locate temporary directory");
    const auto stamp = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::vector<std::filesystem::path> tempCaches(pendingCaptures.size());
    std::vector<std::uint8_t> succeeded(pendingCaptures.size(), 0u);
    std::atomic<std::size_t> nextIndex{0u};
    std::atomic<std::size_t> finishedCount{0u};
    std::atomic<std::size_t> failedCount{0u};
    std::mutex logMutex;
    struct Cleanup {
        const std::vector<std::filesystem::path>& files;
        ~Cleanup() {
            std::error_code ignored;
            for (const auto& file : files) {
                if (!file.empty()) std::filesystem::remove(file, ignored);
            }
        }
    } cleanup{tempCaches};
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (std::size_t worker = 0u; worker < workerCount; ++worker) {
        workers.emplace_back([&] {
            for (;;) {
                const auto idx = nextIndex.fetch_add(1u, std::memory_order_relaxed);
                if (idx >= pendingCaptures.size()) break;
                const auto outPath = tempDir / ("aps5-warm-" + std::to_string(stamp) + "-" + std::to_string(idx) + ".vkcache");
                tempCaches[idx] = outPath;
                const bool ok = SpawnWorker(exe, pendingCaptures[idx], outPath, options.exactSpecialization);
                std::error_code sizeError;
                const auto outBytes = std::filesystem::file_size(outPath, sizeError);
                succeeded[idx] = ok && !sizeError && outBytes >= 32u;
                const auto done = finishedCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (!succeeded[idx]) failedCount.fetch_add(1u, std::memory_order_relaxed);
                std::lock_guard lock(logMutex);
                std::fprintf(stderr, "[warm] %zu/%zu %s (%s)\n", done, pendingCaptures.size(), pendingCaptures[idx].filename().string().c_str(), succeeded[idx] ? "ok" : "failed");
            }
        });
    }
    for (auto& worker : workers) worker.join();
    if (const auto failed = failedCount.load(); failed != 0u) {
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::fprintf(stderr, "[warm] %zu of %zu pipelines failed to compile; %s was not written\n", failed, pendingCaptures.size(), options.cacheOut.string().c_str());
        std::cout << "{\"warmed\":0,\"skipped\":" << skippedCount << ",\"failed\":" << failed << ",\"jobs\":" << workerCount << ",\"merged_bytes\":0,\"apvp\":" << (options.wrapApvp ? "true" : "false") << ",\"seconds\":" << std::fixed << std::setprecision(2) << seconds << "}\n";
        return 1;
    }
    std::vector<std::vector<std::byte>> buffers;
    if (!baseCache.empty()) buffers.push_back(std::move(baseCache));
    std::size_t mergedOk = 0u;
    for (std::size_t idx = 0u; idx < pendingCaptures.size(); ++idx) {
        if (!succeeded[idx]) continue;
        buffers.push_back(ReadCache(tempCaches[idx]));
        ++mergedOk;
    }
    if (buffers.empty()) throw std::runtime_error("no capture compiled successfully");
    std::vector<std::span<const std::byte>> views;
    views.reserve(buffers.size());
    for (const auto& buffer : buffers) views.emplace_back(buffer);
    AgcDriver::VulkanDevice device(AgcDriver::VulkanDevice::CompileOnly{});
    const auto merged = device.MergePipelineCaches(views);
    if (options.wrapApvp) {
        const auto wrapped = AgcDriver::Graphics::PipelineCache::WrapFilePayload(merged);
        WriteBytes(options.cacheOut, wrapped, options.replaceOutput);
    } else {
        WriteBytes(options.cacheOut, merged, options.replaceOutput);
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::cout << "{\"warmed\":" << mergedOk << ",\"skipped\":" << skippedCount << ",\"failed\":0,\"jobs\":" << workerCount << ",\"merged_bytes\":" << merged.size() << ",\"apvp\":" << (options.wrapApvp ? "true" : "false") << ",\"seconds\":" << std::fixed << std::setprecision(2) << seconds << "}\n";
    return 0;
}

int Run(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << "agc_compute_pipeline_replay CAPTURE|--fixture [--cache-in FILE] [--cache-out FILE] [--output FILE] [--inspect] [--no-validate] [--exact-specialization]\n"
                     "agc_compute_pipeline_replay --merge-caches FILE [FILE ...] --cache-out FILE [--apvp] [--replace]\n"
                     "agc_compute_pipeline_replay --warm-captures DIRECTORY --cache-out FILE [--cache-in FILE] [--jobs N] [--exact-specialization] [--apvp] [--replace]\n"
                     "agc_compute_pipeline_replay --warm-journal FILE --cache-out FILE [--cache-in FILE] [--min-words N] [--jobs N] [--exact-specialization] [--apvp] [--replace]\n"
                     "agc_compute_pipeline_replay --write-fixture DIRECTORY\n"
                     "--inspect requires APS5_PIPELINE_STATS=1, prints executable counters to stderr and omits benchmark timings.\n"
                     "Compiles one compute pipeline without dispatch. Fresh application cache does not clear driver caches.\n";
        return 0;
    }
    try {
        Stage("parsing the arguments");
        const auto options = Parse(argc, argv);
        if (!options.fixtureDirectory.empty()) {
            std::cout << AgcDriver::ComputePipelineFixture().Write(options.fixtureDirectory).string() << '\n';
            return 0;
        }
        if (!options.warmDirectory.empty()) {
            const auto started = std::chrono::steady_clock::now();
            std::vector<std::filesystem::path> captures;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(options.warmDirectory)) {
                if (entry.is_regular_file() && entry.path().extension() == ".aps5cp") captures.push_back(entry.path());
            }
            std::sort(captures.begin(), captures.end());
            if (captures.empty()) throw std::runtime_error("no .aps5cp captures found in " + options.warmDirectory.string());
            Stage("warming captures");
            return WarmCaptures(options, argv[0], std::move(captures), started);
        }
        if (!options.warmJournal.empty()) {
            const auto started = std::chrono::steady_clock::now();
            Stage("reading the journal");
            const auto entries = AgcDriver::Graphics::ReadJournalComputePipelines(options.warmJournal);
            std::error_code tempError;
            const auto tempRoot = std::filesystem::temp_directory_path(tempError);
            if (tempError) throw std::runtime_error("cannot locate temporary directory");
            const auto stamp = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
            const auto stagingDir = tempRoot / ("aps5-journal-warm-" + std::to_string(stamp));
            std::filesystem::create_directories(stagingDir);
            struct StagingCleanup {
                std::filesystem::path dir;
                ~StagingCleanup() {
                    std::error_code ignored;
                    std::filesystem::remove_all(dir, ignored);
                }
            } stagingCleanup{stagingDir};
            std::vector<std::filesystem::path> captures;
            {
                AgcDriver::VulkanDevice device(AgcDriver::VulkanDevice::CompileOnly{});
                const auto fingerprint = device.JournalDeviceFingerprint();
                std::set<std::pair<ShaderRecompiler::PipelineIdentity, bool>> seen;
                for (const auto& entry : entries) {
                    if (entry.device != fingerprint) continue;
                    if (!seen.emplace(entry.identity, entry.pushConstants).second) continue;
                    const auto module = AgcDriver::Graphics::ReadJournalComputeModule(options.warmJournal, entry);
                    if (module->spirv.size() < options.minWords) continue;
                    const auto capture = device.DescribeComputePipeline(*module, entry.pushConstants);
                    captures.push_back(capture.Write(stagingDir));
                }
            }
            std::sort(captures.begin(), captures.end());
            captures.erase(std::unique(captures.begin(), captures.end()), captures.end());
            if (captures.empty()) throw std::runtime_error("no matching compute pipelines found in " + options.warmJournal.string());
            Stage("warming journal captures");
            return WarmCaptures(options, argv[0], std::move(captures), started);
        }
        if (options.mergeCaches) {
            Stage("merging caches");
            std::vector<std::vector<std::byte>> buffers;
            buffers.reserve(options.mergeInputs.size());
            std::vector<std::span<const std::byte>> views;
            views.reserve(options.mergeInputs.size());
            for (const auto& inputPath : options.mergeInputs) {
                buffers.push_back(ReadCache(inputPath));
                views.emplace_back(buffers.back());
            }
            AgcDriver::VulkanDevice device(AgcDriver::VulkanDevice::CompileOnly{});
            const auto merged = device.MergePipelineCaches(views);
            if (options.wrapApvp) {
                const auto wrapped = AgcDriver::Graphics::PipelineCache::WrapFilePayload(merged);
                WriteBytes(options.cacheOut, wrapped, options.replaceOutput);
            } else {
                WriteBytes(options.cacheOut, merged, options.replaceOutput);
            }
            std::cout << "{\"merged_inputs\":" << options.mergeInputs.size() << ",\"merged_bytes\":" << merged.size() << ",\"apvp\":" << (options.wrapApvp ? "true" : "false") << "}\n";
            return 0;
        }
        const auto* statistics = std::getenv("APS5_PIPELINE_STATS");
        const bool statisticsEnabled = statistics != nullptr && std::string_view(statistics) != "0" && *statistics != '\0';
        if (options.inspect && !statisticsEnabled) throw std::runtime_error("--inspect requires APS5_PIPELINE_STATS=1");
        if (!options.inspect && statisticsEnabled) throw std::runtime_error("unset APS5_PIPELINE_STATS before benchmarking");
        Stage("reading the capture");
        auto capture = options.fixture ? AgcDriver::ComputePipelineFixture() : AgcDriver::ComputePipelineCapture::Read(options.source);
        if (!options.inspect && (capture.flags & VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR) != 0) throw std::runtime_error("capture requests pipeline statistics; capture again with APS5_PIPELINE_STATS disabled");
        Stage("reading the cache");
        const auto cache = ReadCache(options.cacheIn);
        Stage("creating the device");
        AgcDriver::VulkanDevice device(AgcDriver::VulkanDevice::CompileOnly{});
        Stage("compiling the pipeline");
        const auto replay = [&] {
            if (!options.inspect) return device.ReplayComputePipeline(capture, cache, options.validateSpirv, !options.cacheOut.empty(), options.exactSpecialization);
            auto inspection = capture;
            inspection.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
            return device.ReplayComputePipeline(inspection, cache, options.validateSpirv, !options.cacheOut.empty(), options.exactSpecialization);
        }();
        Stage("writing the cache");
        if (!options.cacheOut.empty()) WriteBytes(options.cacheOut, replay.cache);
        Stage("writing the report");
        const auto report = Report(options, capture, replay);
        if (!options.output.empty()) WriteBytes(options.output, std::as_bytes(std::span(report.data(), report.size())));
        std::cout << report;
        return 0;
    } catch (const std::exception& error) {
        Final(std::string("failed while ") + stage.load(std::memory_order_acquire) + ": " + error.what());
        return 1;
    }
}

}

int main(int argc, char** argv) {
    std::set_terminate(&ReportTerminate);
    std::atexit(&ReportExitOutsideMain);
#ifdef _WIN32
    AddVectoredExceptionHandler(1, &ReportFirstChance);
#endif
    AgcDriver::VulkanDevice::SetStepHook(&Stage);
    Stage("starting");
    return Leave(Run(argc, argv));
}
