#pragma once

#include "CcmRawTexturePrefetch.h"
#include "ship/resource/Fast3dResourceLoadScope.h"

namespace Ship {

class CcmBobombReadiness {
  public:
    static constexpr auto Entries = std::to_array<CcmRawTexturePrefetch::Entry>({
        { "r96/actors/bobomb/bobomb_bob_feet_emap_rgba32", 1015900, 0x10fa5b91 },
        { "r96/actors/bobomb/bobomb_bob_metal_base_rgba32", 1048668, 0x34d98243 },
        { "r96/actors/bobomb/bobomb_bob_body_friend_rgba32", 1015900, 0x151536ff },
    });
    static constexpr size_t ByteBudget = Entries[0].size + Entries[1].size + Entries[2].size;
    static constexpr unsigned DispatchPair = 120;
    static constexpr unsigned PairLimit = 600;

    explicit CcmBobombReadiness(std::span<const CcmRawTexturePrefetch::Entry> entries, std::string archivePath)
        : mArchivePath(std::move(archivePath)), mEligible(entries.size()), mPool(entries) {
        for (const auto& entry : entries) {
            const auto index = Index(entry.path);
            if (index == Entries.size() || mAdmitted[index]) {
                throw std::invalid_argument("invalid CCM Bob-omb prefetch path");
            }
            mAdmitted[index] = true;
            mBytes += entry.size;
        }
        if (mBytes > ByteBudget) {
            throw std::invalid_argument("invalid CCM Bob-omb prefetch budget");
        }
    }

    bool Admitted(size_t index) const { return mAdmitted[index]; }
    void Arm() { mActive = true; }
    bool Active() const { return mActive; }
    unsigned DrawPair() const { return mPairs + 1; }

    void BeginDraw() {
        if (mDispatched) {
            mDrawOwner.store(Fast3dResourceLoadScope::ThreadIdentity(), std::memory_order_release);
        }
    }

    bool CanSupply(std::string_view path) const {
        if (mDrawOwner.load(std::memory_order_acquire) != Fast3dResourceLoadScope::ThreadIdentity()) {
            return false;
        }
        const auto index = Index(path);
        return index != Entries.size() && mAdmitted[index];
    }

    // Only a request copied and joined by the draw owner can arrive here.
    // Take claims a ready slot or closes a pending slot immediately.
    std::shared_ptr<File> Take(std::string_view path, uint32_t push, uint16_t slot, unsigned pair) {
        const auto start = CcmRawTexturePrefetch::Clock::now();
        auto file = mPool.Take(path);
        if (file) {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                CcmRawTexturePrefetch::Clock::now() - start).count();
            mHits[Index(path)] = { push, slot, pair, file->Buffer->size(), static_cast<uint64_t>(ns) };
        }
        return file;
    }

    void EndDraw(bool complete, uint32_t push) {
        if (mDispatched) {
            mDrawOwner.store(nullptr, std::memory_order_release);
        }
        if (complete) {
            ++mPairs;
        } else {
            Close("draw_unavailable", push);
            return;
        }
        if (mPairs == DispatchPair) {
            Dispatch(push);
            return;
        }
        if (!mDispatched) {
            return;
        }
        Report(push);
        const auto demand = mPool.Demand();
        if (demand.hits + demand.fallbacks == mEligible) {
            Close("demand", push);
        } else if (mPairs == PairLimit) {
            Close("timeout", push);
        }
    }

    void Close(const char* reason, uint32_t push) {
        if (!mActive) {
            return;
        }
        mActive = false;
        mDrawOwner.store(nullptr, std::memory_order_release);
        const auto closed = mPool.Cancel();
        const auto demand = mPool.Demand();
        Report(push);
        SPDLOG_INFO("CCM Bob-omb ready v1 end push={} pairs={} reason={} hits={} demand_misses={} unused_ready={} unused_pending={}",
                    push, mPairs, reason, demand.hits, demand.fallbacks, closed.unusedReady, closed.unusedPending);
    }

    void Stop() { mPool.Stop(); }

  private:
    struct Hit {
        uint32_t push = 0;
        uint16_t slot = 0;
        unsigned pair = 0;
        size_t bytes = 0;
        uint64_t takeNs = 0;
    };

    static size_t Index(std::string_view path) {
        const auto entry = std::find_if(Entries.begin(), Entries.end(), [path](const auto& entry) {
            return entry.path == path;
        });
        return entry - Entries.begin();
    }

    void Dispatch(uint32_t push) {
        try {
            mPool.Start(mArchivePath, [this](const auto& result) {
                mWorkerResult = result;
                mWorkerDone.store(true, std::memory_order_release);
            });
            mDispatched = true;
        } catch (const std::exception&) {
            // Stock loading remains available on allocation or thread failure.
        }
        SPDLOG_INFO("CCM Bob-omb ready v1 activate push={} pairs={} eligible={} bytes={} dispatched={}",
                    push, mPairs, mEligible, mBytes, mDispatched ? 1 : 0);
        if (!mDispatched) {
            Close("dispatch_failed", push);
        }
    }

    void Report(uint32_t push) {
        if (!mWorkerReported && mWorkerDone.load(std::memory_order_acquire)) {
            mWorkerReported = true;
            SPDLOG_INFO("CCM Bob-omb ready v1 worker push={} pairs={} ready={} failed={} skipped={} bytes={} elapsed_ms={:.3f}",
                        push, mPairs, mWorkerResult.ready, mWorkerResult.failed, mWorkerResult.skipped,
                        mWorkerResult.bytes, mWorkerResult.elapsedMs);
        }
        for (size_t i = 0; i < Entries.size(); ++i) {
            const auto& hit = mHits[i];
            if (hit.pair == 0 || (mReported & (1u << i))) {
                continue;
            }
            mReported |= 1u << i;
            SPDLOG_INFO("CCM Bob-omb ready v1 hit path={} push={} slot={} pair={} bytes={} take_ns={}",
                        Entries[i].path, hit.push, hit.slot, hit.pair, hit.bytes, hit.takeNs);
        }
    }

    const std::string mArchivePath;
    const size_t mEligible;
    std::array<bool, Entries.size()> mAdmitted{};
    size_t mBytes = 0;
    bool mActive = false;
    bool mDispatched = false;
    unsigned mPairs = 0;
    std::atomic<const void*> mDrawOwner{nullptr};
    std::array<Hit, Entries.size()> mHits{};
    unsigned mReported = 0;
    CcmRawTexturePrefetch::WorkerResult mWorkerResult{};
    std::atomic<bool> mWorkerDone{false};
    bool mWorkerReported = false;
    // Destruction joins the private worker before destroying its receipt storage.
    CcmRawTexturePrefetch mPool;
};

struct CcmReadyTextureDraw {
    CcmRawTexturePrefetch* doorPool = nullptr;
    CcmBobombReadiness* bobomb = nullptr;
    uint32_t push = 0;
    uint16_t slot = 0;
    unsigned pair = 0;
};

} // namespace Ship
