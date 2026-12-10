// Included within Fast in the non-traced Switch interpreter.
namespace {
constexpr uint32_t PanFirstTick = 140;
constexpr uint32_t PanLastTick = 156;
constexpr size_t PanTopCount = 6;

struct PanOpcodeTiming {
    uint64_t ticks = 0;
    uint64_t flushTicks = 0;
    uint64_t peak = 0;
    uint32_t count = 0;
    uint32_t ucodeMask = 0;
};

struct PanRank {
    PanOpcodeTiming timing;
    uint8_t opcode = 0;
};

struct PanSlotTiming {
    bool valid = false;
    uint32_t tick = 0;
    uint32_t push = 0;
    uint16_t slot = 0;
    uint32_t steps = 0;
    uint64_t stepTicks = 0;
    uint64_t stepFlushTicks = 0;
    uint32_t flushCount = 0;
    uint64_t flushTicks = 0;
    uint64_t peakTicks = 0;
    uint64_t peakFlushTicks = 0;
    uint8_t peakOpcode = 0;
    uint8_t peakUcode = 0;
    std::array<PanRank, PanTopCount> top{};
};

struct CcmRunCounters {
    uint64_t draws;
    uint64_t tris;
    uint64_t leaves;
    uint64_t tri2;
};

std::array<PanOpcodeTiming, 256> sPanOpcodes{};
std::array<PanSlotTiming, (PanLastTick - PanFirstTick + 1) * 2> sPanSlots{};

bool CcmPanEligible(uint8_t flag) {
    return (gPhaseCcmProbeFlags & flag) != 0 && gPhaseWitnessEnabled &&
           gPhaseCcmProbePush == gPhaseWitnessPush && gPhaseWitnessSlot < 2;
}

void RecordCcmRunCounters(const CcmRunCounters& start, const CcmRunCounters& end) {
    if (end.draws >= start.draws && end.tris >= start.tris && end.leaves >= start.leaves &&
        end.tri2 >= start.tri2 && end.draws - start.draws <= UINT32_MAX &&
        end.leaves - start.leaves <= UINT32_MAX) {
        PhaseWitnessMarkSlot(PhaseRunGeometry, (uint32_t)(end.draws - start.draws), end.tris - start.tris);
        PhaseWitnessMarkSlot(PhaseWholeLeafDelivery, (uint32_t)(end.leaves - start.leaves), end.tri2 - start.tri2);
    }
}

PanSlotTiming* BeginCcmPanSlot() {
    const uint32_t tick = gPhaseCcmProbeTick;
    if (!CcmPanEligible(PhaseCcmProbePan) || tick < PanFirstTick || tick > PanLastTick) {
        return nullptr;
    }

    auto& slot = sPanSlots[(tick - PanFirstTick) * 2 + gPhaseWitnessSlot];
    if (slot.valid) {
        return nullptr;
    }
    sPanOpcodes.fill({});
    slot.tick = tick;
    slot.push = gPhaseWitnessPush;
    slot.slot = gPhaseWitnessSlot;
    return &slot;
}

void RecordCcmPanStep(PanSlotTiming& slot, uint8_t opcode, unsigned ucode, uint64_t ticks, uint64_t flushTicks) {
    auto& group = sPanOpcodes[opcode];
    group.ticks += ticks;
    group.flushTicks += flushTicks;
    if (ticks > group.peak) {
        group.peak = ticks;
    }
    ++group.count;
    if (ucode < 32) {
        group.ucodeMask |= UINT32_C(1) << ucode;
    }

    ++slot.steps;
    slot.stepTicks += ticks;
    slot.stepFlushTicks += flushTicks;
    if (ticks > slot.peakTicks) {
        slot.peakTicks = ticks;
        slot.peakFlushTicks = flushTicks;
        slot.peakOpcode = opcode;
        slot.peakUcode = (uint8_t)ucode;
    }
}

void EndCcmPanSlot(PanSlotTiming& slot, uint32_t flushCount, uint64_t flushTicks) {
    slot.flushCount = flushCount;
    slot.flushTicks = flushTicks;
    for (unsigned opcode = 0; opcode < sPanOpcodes.size(); ++opcode) {
        const auto& group = sPanOpcodes[opcode];
        if (!group.count) {
            continue;
        }
        for (size_t rank = 0; rank < slot.top.size(); ++rank) {
            const auto& current = slot.top[rank].timing;
            if (current.count && current.ticks - current.flushTicks >= group.ticks - group.flushTicks) {
                continue;
            }
            for (size_t move = slot.top.size() - 1; move > rank; --move) {
                slot.top[move] = slot.top[move - 1];
            }
            slot.top[rank] = {group, (uint8_t)opcode};
            break;
        }
    }
    slot.valid = true;
}
} // namespace

extern "C" void CcmPanWitnessReport() {
    if (!(gPhaseCcmProbeFlags & PhaseCcmProbePan)) {
        return;
    }
    unsigned slots = 0;
    for (const auto& row : sPanSlots) {
        if (!row.valid) {
            continue;
        }
        ++slots;
        SPDLOG_INFO("CCM pan slot tick={} push={} slot={} steps={} step_ticks={} step_flush_ticks={} "
                    "flush_count={} flush_ticks={} peak_opcode={:02x} peak_ucode={} peak_ticks={} peak_flush_ticks={}",
                    row.tick, row.push, row.slot, row.steps, row.stepTicks, row.stepFlushTicks, row.flushCount,
                    row.flushTicks, row.peakOpcode, row.peakUcode, row.peakTicks, row.peakFlushTicks);
        for (const auto& ranked : row.top) {
            const auto& g = ranked.timing;
            if (!g.count) {
                break;
            }
            SPDLOG_INFO("CCM pan opcode tick={} push={} slot={} opcode={:02x} ucode_mask={:08x} "
                        "steps={} ticks={} flush_ticks={} peak_ticks={}",
                        row.tick, row.push, row.slot, ranked.opcode, g.ucodeMask, g.count, g.ticks, g.flushTicks,
                        g.peak);
        }
    }
    SPDLOG_INFO("CCM pan end slots={}", slots);
}
