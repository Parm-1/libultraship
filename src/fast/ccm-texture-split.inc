// Included within Fast in the non-traced Switch interpreter.
namespace {
constexpr uint32_t TextureSplitFirstTick = 140;
constexpr uint32_t TextureSplitLastTick = 156;
constexpr size_t TextureSplitMaxRows = 64;

struct TextureSplitSlot {
    uint32_t tick = 0;
    uint32_t push = 0;
    uint16_t slot = 0;
    uint32_t calls = 0;
    uint32_t slow = 0;
    uint32_t stored = 0;
    uint32_t hashes = 0;
    uint32_t acquisitions = 0;
    uint32_t images = 0;
    uint32_t alternateQueues = 0;
    uint32_t requestedQueues = 0;
    uint32_t alternateUnmapped = 0;
    uint32_t indirect = 0;
    uint64_t handlerTicks = 0;
    uint64_t peakTicks = 0;
    bool finished = false;
};

struct TextureSplitPath {
    void Assign(std::string_view path) {
        size = std::min(path.size(), data.size());
        truncated = size != path.size();
        if (size != 0) {
            std::memcpy(data.data(), path.data(), size);
        }
    }
    std::string_view View() const { return {data.data(), size}; }

    std::array<char, 256> data{};
    size_t size = 0;
    bool truncated = false;
};

struct TextureSplitRow {
    TextureSplitCall call;
    TextureSplitPath base;
    TextureSplitPath selected;
    TextureSplitPath archive;
    uint32_t tick = 0;
    uint32_t push = 0;
    uint16_t slot = 0;
    uint32_t ordinal = 0;
    unsigned ucode = 0;
    uint64_t crc = 0;
    uint64_t handlerTicks = 0;
    uint32_t resourceType = 0;
    uint32_t textureBytes = 0;
    bool metadata = false;
};

std::array<TextureSplitSlot, (TextureSplitLastTick - TextureSplitFirstTick + 1) * 2> sTextureSplitSlots{};
std::array<TextureSplitRow, TextureSplitMaxRows> sTextureSplitRows{};
TextureSplitSlot* sTextureSplitSlot = nullptr;
size_t sTextureSplitRowsUsed = 0;
uint64_t sTextureSplitMinTicks = 0;

// Interpreter::Run owns this scope and invokes the handler synchronously. Only
// per-leg fields are passed to a worker, with ownership through future.get().
class TextureSplitSlotScope {
  public:
    TextureSplitSlotScope() {
        if (!(gPhaseCcmProbeFlags & PhaseCcmProbeTextureSplit) || !gPhaseWitnessEnabled ||
            gPhaseCcmProbePush != gPhaseWitnessPush || gPhaseWitnessSlot >= 2 ||
            gPhaseCcmProbeTick < TextureSplitFirstTick || gPhaseCcmProbeTick > TextureSplitLastTick) {
            return;
        }
        auto& slot = sTextureSplitSlots[(gPhaseCcmProbeTick - TextureSplitFirstTick) * 2 + gPhaseWitnessSlot];
        if (slot.finished || sTextureSplitSlot) {
            return;
        }
        if (!sTextureSplitMinTicks) {
            // Round up so the threshold is at least one millisecond.
            sTextureSplitMinTicks = (PhaseWitnessFrequency() + 999) / 1000;
        }
        slot.tick = gPhaseCcmProbeTick;
        slot.push = gPhaseWitnessPush;
        slot.slot = gPhaseWitnessSlot;
        mSlot = sTextureSplitSlot = &slot;
    }

    ~TextureSplitSlotScope() { Finish(); }

    void Finish() {
        if (mSlot) {
            mSlot->finished = true;
            sTextureSplitSlot = nullptr;
            mSlot = nullptr;
        }
    }

  private:
    TextureSplitSlot* mSlot = nullptr;
};

void RecordTextureSplit(TextureSplitCall& call, uint64_t start, uint64_t crc, unsigned ucode, const char* name,
                        Texture* texture) {
    // End elapsed time before counters, path copies, or any deferred reporting.
    const uint64_t elapsed = PhaseWitnessNow() - start;
    auto& slot = *sTextureSplitSlot;
    ++slot.calls;
    slot.hashes += call.hash.count;
    slot.acquisitions += call.acquire.count;
    slot.images += call.image.count;
    slot.alternateQueues += call.alternate.queue.count;
    slot.requestedQueues += call.requested.queue.count;
    slot.alternateUnmapped += call.alternate.unmapped;
    slot.indirect += call.alternate.indirect.count + call.requested.indirect.count;
    slot.handlerTicks += elapsed;
    slot.peakTicks = std::max(slot.peakTicks, elapsed);
    if (elapsed < sTextureSplitMinTicks) {
        return;
    }
    ++slot.slow;
    if (sTextureSplitRowsUsed == sTextureSplitRows.size()) {
        return;
    }
    ++slot.stored;
    auto& row = sTextureSplitRows[sTextureSplitRowsUsed++];
    row.tick = slot.tick;
    row.push = slot.push;
    row.slot = slot.slot;
    row.ordinal = slot.calls;
    row.crc = crc;
    row.ucode = ucode;
    row.handlerTicks = elapsed;
    row.call = call;
    if (name) {
        row.base.Assign(name);
    }
    if (texture) {
        if (call.materialOwner) {
            row.call.source = TextureSplitSource::MaterialOwner;
        } else if (call.source != TextureSplitSource::AsyncAlternate) {
            row.call.source = call.alternate.found ? TextureSplitSource::Alternate : TextureSplitSource::Requested;
        }
        if (texture->ImageData) {
            row.textureBytes = texture->ImageDataSize;
        }
        if (const auto metadata = texture->GetInitData()) {
            row.metadata = true;
            row.resourceType = metadata->Type;
            row.selected.Assign(metadata->Path);
            if (metadata->Parent) {
                row.archive.Assign(metadata->Parent->GetPath());
            }
        }
    }
}

const char* TextureSplitSourceName(TextureSplitSource source) {
    switch (source) {
        case TextureSplitSource::Requested: return "requested";
        case TextureSplitSource::Alternate: return "alternate";
        case TextureSplitSource::MaterialOwner: return "material_owner";
        case TextureSplitSource::AsyncAlternate: return "async_alternate";
        case TextureSplitSource::Missing: return "missing";
    }
    return "unknown";
}

const char* TextureSplitCacheName(TextureSplitCache state) {
    switch (state) {
        case TextureSplitCache::Untested: return "untested";
        case TextureSplitCache::NotCached: return "not_cached";
        case TextureSplitCache::NotFound: return "not_found";
        case TextureSplitCache::Present: return "present";
        case TextureSplitCache::Other: return "other";
    }
    return "unknown";
}

void LogTextureSplitLeg(const TextureSplitRow& row, const char* kind, const TextureSplitLeg& leg) {
    const uint64_t offset = leg.worker.count && leg.workerStart >= leg.queueStart ? leg.workerStart - leg.queueStart : 0;
    SPDLOG_INFO("CCM texture split v1 leg tick={} push={} slot={} ordinal={} kind={} exact={} cache={} "
                "unmapped={} warm={} found={} lookup_n={} lookup_ticks={} map_n={} map_ticks={} "
                "queue_n={} queue_ticks={} indirect_n={} indirect_ticks={} worker_n={} worker_ticks={} "
                "worker_offset_ticks={} file_n={} file_ticks={} file_found={} decode_n={} decode_ticks={}",
                row.tick, row.push, row.slot, row.ordinal, kind, (unsigned)leg.exact, TextureSplitCacheName(leg.cache),
                (unsigned)leg.unmapped, (unsigned)leg.warm, (unsigned)leg.found, leg.lookup.count, leg.lookup.ticks,
                leg.map.count, leg.map.ticks, leg.queue.count, leg.queue.ticks, leg.indirect.count, leg.indirect.ticks,
                leg.worker.count, leg.worker.ticks, offset, leg.file.count, leg.file.ticks, (unsigned)leg.fileFound,
                leg.decode.count, leg.decode.ticks);
}
} // namespace

extern "C" void CcmTextureSplitReport() {
    if (!(gPhaseCcmProbeFlags & PhaseCcmProbeTextureSplit)) {
        return;
    }
    unsigned slots = 0;
    uint64_t calls = 0;
    uint64_t slow = 0;
    uint64_t drops = 0;
    for (const auto& slot : sTextureSplitSlots) {
        if (!slot.finished) {
            continue;
        }
        ++slots;
        calls += slot.calls;
        slow += slot.slow;
        drops += slot.slow - slot.stored;
        SPDLOG_INFO("CCM texture split v1 slot tick={} push={} slot={} calls={} slow={} stored={} dropped={} "
                    "hash_n={} acquire_n={} image_n={} alternate_queue_n={} requested_queue_n={} "
                    "alternate_unmapped_n={} indirect_n={} handler_ticks={} peak_ticks={}",
                    slot.tick, slot.push, slot.slot, slot.calls, slot.slow, slot.stored, slot.slow - slot.stored,
                    slot.hashes, slot.acquisitions, slot.images, slot.alternateQueues, slot.requestedQueues,
                    slot.alternateUnmapped, slot.indirect, slot.handlerTicks, slot.peakTicks);
    }
    for (size_t i = 0; i < sTextureSplitRowsUsed; ++i) {
        const auto& row = sTextureSplitRows[i];
        const auto& c = row.call;
        SPDLOG_INFO("CCM texture split v1 call tick={} push={} slot={} ordinal={} crc={:016x} ucode={} "
                    "source={} metadata={} resource_type={:08x} texture_bytes={} async={} "
                    "handler_ticks={} hash_n={} hash_ticks={} acquire_n={} acquire_ticks={} "
                    "snapshot_n={} snapshot_ticks={} material_test_n={} material_test_ticks={} "
                    "type_n={} type_ticks={} image_n={} image_ticks={} "
                    "truncated={} base={:?} selected={:?} archive={:?}",
                    row.tick, row.push, row.slot, row.ordinal, row.crc, row.ucode, TextureSplitSourceName(c.source),
                    (unsigned)row.metadata, row.resourceType, row.textureBytes, (unsigned)c.async,
                    row.handlerTicks, c.hash.count, c.hash.ticks, c.acquire.count, c.acquire.ticks,
                    c.snapshot.count, c.snapshot.ticks, c.materialTest.count, c.materialTest.ticks,
                    c.type.count, c.type.ticks, c.image.count, c.image.ticks,
                    (unsigned)(row.base.truncated || row.selected.truncated || row.archive.truncated),
                    row.base.View(), row.selected.View(), row.archive.View());
        LogTextureSplitLeg(row, "alternate", c.alternate);
        LogTextureSplitLeg(row, "requested", c.requested);
    }
    SPDLOG_INFO("CCM texture split v1 end slots={} calls={} slow={} stored={} dropped={} min_ticks={} hz={}",
                slots, calls, slow, sTextureSplitRowsUsed, drops, sTextureSplitMinTicks, PhaseWitnessFrequency());
}
