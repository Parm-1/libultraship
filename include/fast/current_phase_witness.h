#pragma once

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum PhaseEvent {
    PhasePushBegin = 1,
    PhaseAudioReady,
    PhaseAppReady,
    PhaseLogicBegin,
    PhaseTickBegin,
    PhaseTickEnd,
    PhaseLogicEnd,
    PhaseGeoBegin,
    PhaseGeoEnd,
    PhaseProcessBegin,
    PhaseInterpBegin,
    PhaseInterpEnd,
    PhaseGeneratedMidpoint,
    PhaseGeneratedOriginal,
    PhaseEventsBegin,
    PhaseEventsEnd,
    PhaseNoWindow,
    PhaseSlotBegin,
    PhaseNotReady,
    PhaseHidden,
    PhaseBeforeGui,
    PhaseBeforeStartFrame,
    PhaseBeforeRun,
    PhaseAfterRun,
    PhaseAfterGui,
    PhaseAfterEndFrame,
    PhaseSlotEnd,
    PhaseProcessEnd,
    PhaseLoopBegin,
    PhaseLoopEnd,
    PhaseLoopFlushSample,
    PhaseTimingBucket,
    PhaseBackendEndReturned,
    PhaseSwapBeginReturned,
    PhaseSwapEndReturned,
    PhaseFenceBegin,
    PhaseFenceEnd,
    PhaseAcquireBegin,
    PhaseAcquireEnd,
    PhasePresentBegin,
    PhasePresentEnd,
    PhaseWriteCost,
    PhasePushEnd,
    PhaseRunGeometry,
    PhaseWholeLeafDelivery
};

enum { PhaseNoSlot = UINT16_MAX, PhaseFlushPeriod = 31 };

extern bool gPhaseWitnessEnabled;
extern uint32_t gPhaseWitnessPush;
extern uint16_t gPhaseWitnessSlot;

enum { PhaseCcmProbeWorkload = 1, PhaseCcmProbePan = 2, PhaseCcmProbeTextureSplit = 4 };
extern uint8_t gPhaseCcmProbeFlags;
extern uint32_t gPhaseCcmProbePush;
extern uint32_t gPhaseCcmProbeTick;
void CcmPanWitnessReport(void);
void CcmTextureSplitReport(void);

void PhaseWitnessStart(void);
void PhaseWitnessStop(void);
void PhaseWitnessBeginPush(void);
void PhaseWitnessFinishPush(void);
void PhaseWitnessBeginSchedule(void);
void PhaseWitnessFinishSchedule(void);
uint64_t PhaseWitnessNow(void);
uint64_t PhaseWitnessFrequency(void);
void PhaseWitnessRecord(enum PhaseEvent event, uint32_t detail, uint64_t value);

static inline void PhaseWitnessMark(enum PhaseEvent event, uint32_t detail, uint64_t value) {
    if (gPhaseWitnessEnabled) {
        PhaseWitnessRecord(event, detail, value);
    }
}

static inline void PhaseWitnessMarkSlot(enum PhaseEvent event, uint32_t detail, uint64_t value) {
    if (gPhaseWitnessEnabled && gPhaseWitnessSlot != PhaseNoSlot) {
        PhaseWitnessRecord(event, detail, value);
    }
}

#ifdef __cplusplus
}

namespace Fast {
void ShaderCacheWitnessStart();
void ShaderCacheWitnessFlush();
void ShaderCacheWitnessStop();
}
#endif
#endif
