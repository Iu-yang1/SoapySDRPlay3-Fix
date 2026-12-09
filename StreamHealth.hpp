#pragma once
#include <cstdint>
#include <chrono>

// Called under the stream mutex. Sequence counters are diagnostic: API/firmware
// numbering conventions can differ, especially across decimation/rate changes.
struct StreamHealth
{
    using Clock = std::chrono::steady_clock;
    uint64_t callbacks=0, samples=0, delivered=0, dropped=0, discontinuities=0;
    uint32_t next=0;
    bool haveSequence=false;
    Clock::time_point last{}, logged{};
    void newSession() { *this = StreamHealth{}; }
    void observe(uint32_t first, uint32_t count, bool reset)
    {
        if (haveSequence && !reset && first != next) ++discontinuities;
        next = first + count; // unsigned wrap is intentional
        haveSequence = true;
        ++callbacks;
        samples += count;
        last = Clock::now();
    }
    int64_t ageMs() const
    {
        return callbacks ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-last).count() : -1;
    }
    bool shouldLog()
    {
        auto now = Clock::now();
        if (logged != Clock::time_point{} && now-logged < std::chrono::seconds(10)) return false;
        logged = now;
        return true;
    }
};

// API lifecycle is serialized by the device's state mutex; stop failure leaves
// the session running so callers cannot accidentally Init twice.
struct StreamSession
{
    bool running=false;
    uint64_t initAttempts=0, initSuccesses=0, uninitAttempts=0, uninitSuccesses=0;
    template<class F> int start(F init)
    {
        if (running) return 0;
        ++initAttempts;
        int rc = init();
        if (!rc) { running = true; ++initSuccesses; }
        return rc;
    }
    template<class F> int stop(F uninit)
    {
        if (!running) return 0;
        ++uninitAttempts;
        int rc = uninit();
        if (!rc) { running = false; ++uninitSuccesses; }
        return rc;
    }
};
