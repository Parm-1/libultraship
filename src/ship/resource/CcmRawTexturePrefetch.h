#pragma once

#include "ship/resource/File.h"

#include <algorithm>
#include <array>
#include <vector>
#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <zip.h>
#include <zlib.h>

namespace Ship {

class CcmRawTexturePrefetch {
  public:
    static constexpr size_t Capacity = 12;
    static constexpr size_t ByteBudget = 24 * 1024 * 1024;
    using Entry = ResourceManager::RawPrefetchEntry;
    using Clock = std::chrono::steady_clock;
    static constexpr unsigned DoorPairLimit = 600;
    static constexpr std::array<std::string_view, 2> DoorPaths{
        "r96/actors/door/door_door_knob_gold_rgba32",
        "r96/actors/door/door_door_polish_rgba32",
    };

    enum class DoorCut { Ineligible, NotReady, AlreadyDemanded, Retained };

    struct DoorReceipt {
        DoorCut cut = DoorCut::Ineligible;
        size_t bytes = 0;
        uint64_t publishNs = 0;
        uint64_t takeNs = 0;
        uint64_t ageNs = 0;
        uint32_t push = 0;
        uint16_t slot = 0;
        unsigned pair = 0;
    };

    struct WorkerResult {
        size_t ready = 0;
        size_t failed = 0;
        size_t skipped = 0;
        size_t bytes = 0;
        double elapsedMs = 0;
    };

    struct DemandResult {
        unsigned hits = 0;
        unsigned fallbacks = 0;
    };

    struct RetirementResult {
        size_t unusedReady = 0;
        size_t unusedPending = 0;
    };

    explicit CcmRawTexturePrefetch(std::span<const Entry> entries, bool retainDoors = false)
        : mCount(entries.size()), mTrackDoorPublication(retainDoors) {
        if (entries.size() > Capacity) {
            throw std::invalid_argument("too many CCM prefetch entries");
        }
        size_t total = 0;
        for (size_t i = 0; i < mCount; ++i) {
            const auto& entry = entries[i];
            if (entry.path.empty() || entry.size == 0 || entry.size > ByteBudget - total) {
                throw std::invalid_argument("invalid CCM prefetch entry");
            }
            total += entry.size;
            mSlots[i].path = entry.path;
            mSlots[i].size = entry.size;
            mSlots[i].crc32 = entry.crc32;
            if (retainDoors) {
                const auto door = std::find(DoorPaths.begin(), DoorPaths.end(), entry.path);
                if (door != DoorPaths.end()) {
                    mSlots[i].door = &mDoors[door - DoorPaths.begin()];
                    mSlots[i].door->receipt.cut = DoorCut::NotReady;
                }
            }
        }
    }

    ~CcmRawTexturePrefetch() { Stop(); }

    template <typename Report>
    void Start(std::string archivePath, Report report) {
        const auto dispatched = mTrackDoorPublication ? Clock::now() : Clock::time_point{};
        mThread = std::thread([this, path = std::move(archivePath), report = std::move(report), dispatched] {
            const auto started = std::chrono::steady_clock::now();
            WorkerResult result = Read(path, dispatched);
            result.elapsedMs = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - started).count();
            report(result);
        });
    }

    std::shared_ptr<File> Take(std::string_view path) {
        if (!path.starts_with("r96/")) {
            return nullptr;
        }
        for (size_t i = 0; i < mCount; ++i) {
            auto& slot = mSlots[i];
            if (slot.path != path) {
                continue;
            }
            // A demand never waits for a producer. Closing a pending slot
            // also prevents a late worker from saving a redundant buffer.
            switch (slot.state.exchange(State::Closed, std::memory_order_acq_rel)) {
                case State::Pending:
                    mDemand.fetch_add(256, std::memory_order_relaxed);
                    return nullptr;
                case State::Ready:
                    mDemand.fetch_add(1, std::memory_order_relaxed);
                    return std::move(slot.ready);
                case State::Closed:
                    return nullptr;
            }
        }
        return nullptr;
    }

    DemandResult Demand() const {
        // Each of at most Capacity slots contributes once.
        const unsigned tally = mDemand.load(std::memory_order_relaxed);
        return {tally & 255, tally >> 8};
    }

    RetirementResult Cancel(bool keepReadyDoors = false) {
        mStop.store(true, std::memory_order_relaxed);
        RetirementResult result;
        for (size_t i = 0; i < mCount; ++i) {
            auto& slot = mSlots[i];
            switch (slot.state.exchange(State::Closed, std::memory_order_acq_rel)) {
                case State::Ready:
                    // Only the exchange that acquires Ready owns the published file.
                    if (keepReadyDoors && slot.door) {
                        slot.door->receipt.cut = DoorCut::Retained;
                        slot.door->receipt.bytes = slot.size;
                        slot.door->receipt.publishNs = slot.publishNs;
                        slot.door->file = std::move(slot.ready);
                    } else {
                        slot.ready.reset();
                        ++result.unusedReady;
                    }
                    break;
                case State::Pending: ++result.unusedPending; break;
                case State::Closed:
                    if (keepReadyDoors && slot.door) {
                        slot.door->receipt.cut = DoorCut::AlreadyDemanded;
                    }
                    break;
            }
        }
        if (keepReadyDoors) {
            mDoorCutTime = Clock::now();
        }
        return result;
    }

    // These slots belong to the draw owner after Cancel transfers them. Only
    // a job joined by that owner may touch them between draw begin and end.
    bool HasReadyDoors() const {
        return std::any_of(mDoors.begin(), mDoors.end(), [](const auto& door) { return bool(door.file); });
    }

    const DoorReceipt& DoorStatus(size_t index) const { return mDoors[index].receipt; }

    std::shared_ptr<File> TakeReadyDoor(std::string_view path, uint32_t push, uint16_t slot, unsigned pair) {
        for (size_t i = 0; i < mDoors.size(); ++i) {
            auto& door = mDoors[i];
            if (DoorPaths[i] != path || !door.file) {
                continue;
            }
            const auto start = Clock::now();
            auto file = std::move(door.file);
            door.receipt.takeNs = Ns(Clock::now() - start);
            door.receipt.ageNs = Ns(start - mDoorCutTime);
            door.receipt.push = push;
            door.receipt.slot = slot;
            door.receipt.pair = pair;
            return file;
        }
        return nullptr;
    }

    uint64_t CloseReadyDoor(size_t index) {
        mDoors[index].file.reset();
        return Ns(Clock::now() - mDoorCutTime);
    }

    void Stop() {
        Cancel();
        if (mThread.joinable()) {
            mThread.join();
        }
    }

  private:
    enum class State : uint8_t { Pending, Ready, Closed };

    struct Door {
        DoorReceipt receipt;
        std::shared_ptr<File> file;
    };

    static uint64_t Ns(Clock::duration duration) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
    }

    struct Slot {
        std::string path;
        size_t size = 0;
        uint32_t crc32 = 0;
        std::atomic<State> state{State::Pending};
        std::shared_ptr<File> ready;
        Door* door = nullptr;
        uint64_t publishNs = 0;
    };

    struct EntryCloser {
        void operator()(zip_file_t* entry) const { zip_fclose(entry); }
    };

    std::shared_ptr<File> ReadEntry(zip_t* archive, const Slot& slot) const {
        zip_stat_t stat;
        zip_stat_init(&stat);
        constexpr auto required = ZIP_STAT_INDEX | ZIP_STAT_SIZE | ZIP_STAT_CRC;
        if (zip_stat(archive, slot.path.c_str(), 0, &stat) != 0 || (stat.valid & required) != required ||
            stat.size != slot.size || stat.crc != slot.crc32) {
            return nullptr;
        }
        std::unique_ptr<zip_file_t, EntryCloser> handle(zip_fopen_index(archive, stat.index, 0));
        if (!handle) {
            return nullptr;
        }
        auto buffer = std::make_shared<std::vector<char>>(slot.size);
        size_t received = 0;
        uLong checksum = crc32(0, Z_NULL, 0);
        while (received < slot.size) {
            if (mStop.load(std::memory_order_relaxed) ||
                slot.state.load(std::memory_order_relaxed) == State::Closed) {
                return nullptr;
            }
            const auto want = std::min<size_t>(128 * 1024, slot.size - received);
            const auto n = zip_fread(handle.get(), buffer->data() + received, want);
            if (n <= 0 || static_cast<size_t>(n) > want) {
                return nullptr;
            }
            checksum = crc32(checksum, reinterpret_cast<const Bytef*>(buffer->data() + received),
                             static_cast<uInt>(n));
            received += static_cast<size_t>(n);
        }
        char extra = 0;
        const bool eof = zip_fread(handle.get(), &extra, 1) == 0;
        if (zip_fclose(handle.release()) != 0 || !eof || checksum != slot.crc32) {
            return nullptr;
        }

        auto file = std::make_shared<File>();
        file->Buffer = std::move(buffer);
        file->IsLoaded = true;
        return file;
    }

    WorkerResult Read(const std::string& archivePath, Clock::time_point dispatched) {
        // The private read-only handle cannot borrow or outlive an O2R
        // pool generation. Discard closes it without committing changes.
        std::unique_ptr<zip_t, decltype(&zip_discard)> archive(
            zip_open(archivePath.c_str(), ZIP_RDONLY, nullptr), zip_discard);
        WorkerResult result;
        for (size_t i = 0; i < mCount; ++i) {
            auto& slot = mSlots[i];
            if (mStop.load(std::memory_order_relaxed) ||
                slot.state.load(std::memory_order_relaxed) == State::Closed) {
                ++result.skipped;
                continue;
            }
            try {
                slot.ready = archive ? ReadEntry(archive.get(), slot) : nullptr;
            } catch (const std::exception&) {
                slot.ready.reset();
            }

            if (!slot.ready) {
                if (mStop.load(std::memory_order_relaxed) ||
                    slot.state.load(std::memory_order_relaxed) == State::Closed) {
                    ++result.skipped;
                } else {
                    ++result.failed;
                }
                continue;
            }

            if (slot.door) {
                slot.publishNs = Ns(Clock::now() - dispatched);
            }
            State expected = State::Pending;
            if (slot.state.compare_exchange_strong(expected, State::Ready, std::memory_order_release,
                                                   std::memory_order_relaxed)) {
                ++result.ready;
                result.bytes += slot.size;
            } else {
                // A pending-slot consumer has no access to slot.ready.
                slot.ready.reset();
                ++result.skipped;
            }
        }
        return result;
    }

    std::array<Slot, Capacity> mSlots{};
    std::array<Door, DoorPaths.size()> mDoors{};
    Clock::time_point mDoorCutTime{};
    const size_t mCount;
    const bool mTrackDoorPublication;
    std::atomic<bool> mStop{false};
    std::atomic<unsigned> mDemand{0};
    std::thread mThread;
};

} // namespace Ship
