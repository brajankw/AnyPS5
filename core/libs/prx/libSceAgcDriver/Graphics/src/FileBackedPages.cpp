#include "prx/libSceAgcDriver/Graphics/include/FileBackedPages.hpp"
#include <algorithm>
#include <atomic>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace AgcDriver::Graphics {

namespace {

std::atomic<std::uint64_t> releases{0};
std::atomic<std::uint64_t> releasedBytes{0};
std::atomic<std::uint64_t> refused{0};

#ifndef _WIN32
bool onlyFilePages(std::uintptr_t begin, std::uintptr_t end, std::uintptr_t page) {
    static const int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap < 0) return false;
    constexpr std::uint64_t Present = std::uint64_t{1} << 63u;
    constexpr std::uint64_t Swapped = std::uint64_t{1} << 62u;
    constexpr std::uint64_t FileOrShared = std::uint64_t{1} << 61u;
    std::vector<std::uint64_t> entries;
    for (auto at = begin; at < end;) {
        const auto count = std::min<std::uintptr_t>((end - at) / page, 512);
        entries.resize(count);
        const auto bytes = static_cast<ssize_t>(count * sizeof(std::uint64_t));
        if (pread(pagemap, entries.data(), static_cast<std::size_t>(bytes), static_cast<off_t>(at / page * sizeof(std::uint64_t))) != bytes) return false;
        for (const auto entry : entries) {
            if ((entry & Swapped) != 0) return false;
            if ((entry & Present) != 0 && (entry & FileOrShared) == 0) return false;
        }
        at += count * page;
    }
    return true;
}
#endif

}

std::uint64_t ReleaseFileBackedPages(std::span<const std::byte> bytes) noexcept {
    if (bytes.empty()) return 0;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(bytes.data(), &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || info.Type != MEM_MAPPED) {
        refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto first = reinterpret_cast<std::uintptr_t>(bytes.data());
    const auto regionEnd = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    const auto length = static_cast<std::size_t>(std::min<std::uintptr_t>(first + bytes.size(), regionEnd) - first);
    VirtualUnlock(const_cast<std::byte*>(bytes.data()), length);
#else
    const auto page = static_cast<std::uintptr_t>(sysconf(_SC_PAGESIZE));
    const auto first = reinterpret_cast<std::uintptr_t>(bytes.data());
    const auto begin = first / page * page;
    const auto end = (first + bytes.size() + page - 1) / page * page;
    if (!onlyFilePages(begin, end, page) || madvise(reinterpret_cast<void*>(begin), end - begin, MADV_DONTNEED) != 0) {
        refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto length = static_cast<std::size_t>(bytes.size());
#endif
    releases.fetch_add(1, std::memory_order_relaxed);
    releasedBytes.fetch_add(length, std::memory_order_relaxed);
    return length;
}

FileBackedReleaseTotals FileBackedReleases() noexcept {
    return {releases.load(std::memory_order_relaxed), releasedBytes.load(std::memory_order_relaxed), refused.load(std::memory_order_relaxed)};
}

}
