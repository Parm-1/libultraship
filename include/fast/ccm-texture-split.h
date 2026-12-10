#pragma once

#include <cstdint>
#include "fast/current_phase_witness.h"

namespace Fast {

struct TextureSplitSample {
    uint64_t ticks = 0;
    uint32_t count = 0;
};

class TextureSplitTimer {
  public:
    explicit TextureSplitTimer(TextureSplitSample* sample) : mSample(sample), mStart(sample ? Now() : 0) {}
    ~TextureSplitTimer() { Stop(); }
    TextureSplitTimer(const TextureSplitTimer&) = delete;
    TextureSplitTimer& operator=(const TextureSplitTimer&) = delete;

    void Stop() {
        if (mSample) {
            mSample->ticks += Now() - mStart;
            ++mSample->count;
            mSample = nullptr;
        }
    }

    uint64_t Start() const { return mStart; }

    static uint64_t Now() {
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        return PhaseWitnessNow();
#else
        return 0;
#endif
    }

  private:
    TextureSplitSample* mSample;
    uint64_t mStart;
};

enum class TextureSplitCache : uint8_t { Untested, NotCached, NotFound, Present, Other };
enum class TextureSplitSource : uint8_t { Missing, Requested, Alternate, MaterialOwner, AsyncAlternate };

struct TextureSplitLeg {
    TextureSplitSample lookup;
    TextureSplitSample map;
    TextureSplitSample queue;
    TextureSplitSample indirect;
    TextureSplitSample worker;
    TextureSplitSample file;
    TextureSplitSample decode;
    uint64_t queueStart = 0;
    uint64_t workerStart = 0;
    TextureSplitCache cache = TextureSplitCache::Untested;
    bool exact = false;
    bool unmapped = false;
    bool warm = false;
    bool found = false;
    bool fileFound = false;
};

struct TextureSplitCall {
    TextureSplitSample hash;
    TextureSplitSample acquire;
    TextureSplitSample snapshot;
    TextureSplitSample materialTest;
    TextureSplitSample type;
    TextureSplitSample image;
    TextureSplitLeg alternate;
    TextureSplitLeg requested;
    TextureSplitSource source = TextureSplitSource::Missing;
    bool materialOwner = false;
    bool async = false;
};

} // namespace Fast
