#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("compute prebuild share: " + message);
}

unsigned PrebuildThreads() {
    const char* text = std::getenv("APS5_PREBUILD_THREADS");
    return text != nullptr ? std::max(1u, static_cast<unsigned>(std::strtoul(text, nullptr, 10))) : std::max(2u, std::thread::hardware_concurrency() / 2u);
}

struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool open = false;
    bool libraryBuilt = false;
    unsigned running = 0;
    unsigned most = 0;
    unsigned finished = 0;
};

struct OpenOnExit {
    std::shared_ptr<Gate> gate;
    ~OpenOnExit() {
        {
            std::lock_guard lock(gate->mutex);
            gate->open = true;
        }
        gate->changed.notify_all();
        AgcDriver::DriverDetail::AwaitLibraryPrebuilds();
    }
};

void CheckLibraryPrebuildRunsBesideBlockedComputePrebuilds() {
    const unsigned threads = PrebuildThreads();
    const unsigned limit = std::max(1u, threads / 2u);
    const auto gate = std::make_shared<Gate>();
    const OpenOnExit release{gate};
    for (unsigned index = 0; index < threads; ++index) {
        AgcDriver::DriverDetail::SubmitComputePrebuild([gate] {
            std::unique_lock lock(gate->mutex);
            ++gate->running;
            gate->most = std::max(gate->most, gate->running);
            gate->changed.notify_all();
            gate->changed.wait(lock, [&] { return gate->open; });
            --gate->running;
            ++gate->finished;
            gate->changed.notify_all();
        });
    }
    std::unique_lock lock(gate->mutex);
    Require(gate->changed.wait_for(lock, std::chrono::seconds(10), [&] { return gate->running == limit; }), std::to_string(gate->running) + " of " + std::to_string(threads) + " blocked compute prebuilds started, not " + std::to_string(limit));
    lock.unlock();
    AgcDriver::DriverDetail::SubmitLibraryPrebuild([gate] {
        std::lock_guard built(gate->mutex);
        gate->libraryBuilt = true;
        gate->changed.notify_all();
    });
    lock.lock();
    const bool built = gate->changed.wait_for(lock, std::chrono::seconds(10), [&] { return gate->libraryBuilt; });
    Require(built, "a library prebuild queued behind " + std::to_string(threads) + " blocked compute prebuilds did not run while they waited");
    Require(gate->running == limit, std::to_string(gate->running) + " compute prebuilds ran beside the library prebuild, not " + std::to_string(limit));
    gate->open = true;
    gate->changed.notify_all();
    Require(gate->changed.wait_for(lock, std::chrono::seconds(10), [&] { return gate->finished == threads; }), "only " + std::to_string(gate->finished) + " of " + std::to_string(threads) + " compute prebuilds finished after they were released");
    Require(gate->most == limit, std::to_string(gate->most) + " compute prebuilds ran at once, more than " + std::to_string(limit));
}

struct Deferring {
    std::mutex mutex;
    std::condition_variable changed;
    bool fits = false;
    unsigned deferrals = 0;
    unsigned refused = 0;
    unsigned built = 0;
    bool smallBuilt = false;
};

void CheckDeferredComputePrebuildsLeaveTheThreads() {
    Require(!AgcDriver::DriverDetail::DeferComputePrebuild(), "a thread outside the prebuild pool deferred a compute prebuild");
    const unsigned limit = std::max(1u, PrebuildThreads() / 2u);
    const auto state = std::make_shared<Deferring>();
    for (unsigned index = 0; index < limit; ++index) {
        AgcDriver::DriverDetail::SubmitComputePrebuild([state] {
            std::lock_guard lock(state->mutex);
            if (state->fits) ++state->built;
            else if (AgcDriver::DriverDetail::DeferComputePrebuild()) ++state->deferrals;
            else ++state->refused;
            state->changed.notify_all();
        });
    }
    std::unique_lock lock(state->mutex);
    Require(state->changed.wait_for(lock, std::chrono::seconds(10), [&] { return state->deferrals >= limit; }), std::to_string(state->deferrals) + " of " + std::to_string(limit) + " compute prebuilds waiting for memory deferred themselves");
    Require(state->refused == 0, "a compute prebuild on the prebuild pool could not defer itself");
    lock.unlock();
    AgcDriver::DriverDetail::SubmitComputePrebuild([state] {
        std::lock_guard built(state->mutex);
        state->smallBuilt = true;
        state->changed.notify_all();
    });
    lock.lock();
    Require(state->changed.wait_for(lock, std::chrono::seconds(10), [&] { return state->smallBuilt; }), "a compute prebuild that fits did not run while " + std::to_string(limit) + " deferred ones filled the compute share of the pool");
    Require(state->changed.wait_for(lock, std::chrono::seconds(10), [&] { return state->deferrals >= 2 * limit; }), "deferred compute prebuilds were not tried again (" + std::to_string(state->deferrals) + " tries)");
    Require(state->built == 0, "a deferred compute prebuild ran as built while memory was short");
    state->fits = true;
    Require(state->changed.wait_for(lock, std::chrono::seconds(10), [&] { return state->built == limit; }), "only " + std::to_string(state->built) + " of " + std::to_string(limit) + " deferred compute prebuilds were built once memory returned");
}

void CheckClosingEndsDeferredPrebuilds() {
    const auto runs = std::make_shared<std::atomic<unsigned>>(0);
    AgcDriver::DriverDetail::SubmitComputePrebuild([runs] {
        ++*runs;
        static_cast<void>(AgcDriver::DriverDetail::DeferComputePrebuild());
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (*runs == 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Require(*runs != 0, "a deferring compute prebuild never ran");
    const auto start = std::chrono::steady_clock::now();
    AgcDriver::DriverDetail::CloseRegistrationPreparation();
    const auto closing = std::chrono::steady_clock::now() - start;
    Require(closing < std::chrono::seconds(2), "closing the prebuild pool waited " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(closing).count()) + " ms for a compute prebuild that keeps deferring");
    const unsigned closed = *runs;
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    Require(*runs == closed, "a deferred compute prebuild ran again after its pool closed");
}

}

int main() {
    try {
        AgcDriver::DriverDetail::Driver::Get();
        CheckLibraryPrebuildRunsBesideBlockedComputePrebuilds();
        CheckDeferredComputePrebuildsLeaveTheThreads();
        CheckClosingEndsDeferredPrebuilds();
        std::puts("compute prebuild share tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
