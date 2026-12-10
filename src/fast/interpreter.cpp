#define NOMINMAX

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include "fast/current_phase_witness.h"
#include "fast/ccm-texture-split.h"
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
#include "ship/resource/archive/Archive.h"
#include <optional>
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
#include "fast/switch_trace.h"
#endif
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(GBI_FLOATS) && defined(__aarch64__) && \
    defined(__AARCH64EL__) && !defined(USE_GBI_TRACE)
#define GHOSTSHIP_RENDER96_LAZY_VERTICES
#include <bit>
#include "fast/resource/type/Vertex.h"
#endif

#if defined(GHOSTSHIP_SWITCH_TRACE) || defined(GHOSTSHIP_RENDER96_LAZY_VERTICES)
#include <algorithm>
#include "fast/resource/type/DisplayList.h"
#include "ship/resource/archive/Archive.h"
#include "ship/utils/StrHash64.h"
#endif

#include <any>
#include <array>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>
#include <list>
#include <stack>
#include <chrono>
#include "fast/resource/type/Light.h"

#ifndef _LANGUAGE_C
#define _LANGUAGE_C
#endif
#include "fast/debug/GfxDebugger.h"
#include "fast/types.h"
#include <string>

#include "fast/interpreter.h"
#include "fast/lus_gbi.h"
#include "fast/backends/gfx_window_manager_api.h"
#include "fast/backends/gfx_rendering_api.h"
#ifdef GHOSTSHIP_SWITCH_DEKO3D
#include "fast/backends/gfx_deko3d.h"
#endif

#include "ship/window/gui/Gui.h"
#include "ship/resource/ResourceManager.h"
#ifdef GHOSTSHIP_SWITCH_DEKO3D
#include "ship/resource/Fast3dResourceLoadScope.h"
#endif
#include "ship/resource/archive/ArchiveManager.h"
#include "ship/utils/Utils.h"
#include "ship/config/ConsoleVariable.h"
#include "ship/resource/factory/ShaderFactory.h"
#include <nlohmann/json.hpp>

#include "libultraship/libultra/os.h"

#include <spdlog/fmt/fmt.h>

#ifdef _WIN32
#include <windows.h>
#endif

std::stack<std::string> currentDir;

#define SEG_ADDR(seg, addr) (addr | (seg << 24) | 1)
#define SUPPORT_CHECK(x) assert(x)

// SCALE_M_N: upscale/downscale M-bit integer to N-bit
#define SCALE_5_8(VAL_) (((VAL_)*0xFF) / 0x1F)
#define SCALE_8_5(VAL_) ((((VAL_) + 4) * 0x1F) / 0xFF)
#define SCALE_4_8(VAL_) ((VAL_)*0x11)
#define SCALE_8_4(VAL_) ((VAL_) / 0x11)
#define SCALE_3_8(VAL_) ((VAL_)*0x24)
#define SCALE_8_3(VAL_) ((VAL_) / 0x24)

// Based off the current set native dimensions or active framebuffer
#define HALF_SCREEN_WIDTH(activeFb) ((mFbActive ? activeFb->second.orig_width : mNativeDimensions.width) / 2)
#define HALF_SCREEN_HEIGHT(activeFb) ((mFbActive ? activeFb->second.orig_height : mNativeDimensions.height) / 2)

// Ratios for current window dimensions or active framebuffer scaled size
#define RATIO_X(activeFb, dims) \
    ((mFbActive ? activeFb->second.applied_width : dims.width) / (2.0f * HALF_SCREEN_WIDTH(activeFb)))
#define RATIO_Y(activeFb, dims) \
    ((mFbActive ? activeFb->second.applied_height : dims.height) / (2.0f * HALF_SCREEN_HEIGHT(activeFb)))

#define TEXTURE_CACHE_MAX_SIZE 1024

namespace Fast {

static UcodeHandlers ucode_handler_index = ucode_f3dex2;

const static uint32_t f3dex2AttrHandler[] = {
    F3DEX2_G_MTX_PROJECTION, F3DEX2_G_MTX_LOAD,  F3DEX2_G_MTX_PUSH,  F3DEX_G_MTX_NOPUSH,
    F3DEX2_G_CULL_FRONT,     F3DEX2_G_CULL_BACK, F3DEX2_G_CULL_BOTH,
};

const static uint32_t f3dexAttrHandler[] = { F3DEX_G_MTX_PROJECTION, F3DEX_G_MTX_LOAD,   F3DEX_G_MTX_PUSH,
                                             F3DEX_G_MTX_NOPUSH,     F3DEX_G_CULL_FRONT, F3DEX_G_CULL_BACK,
                                             F3DEX_G_CULL_BOTH };

static constexpr std::array ucode_attr_handlers = {
    &f3dexAttrHandler,  // ucode_f3db
    &f3dexAttrHandler,  // ucode_f3d
    &f3dexAttrHandler,  // ucode_f3dex
    &f3dexAttrHandler,  // ucode_f3exb
    &f3dex2AttrHandler, // ucode_f3ex2
    &f3dex2AttrHandler, // ucode_s2dex
};

static uint32_t get_attr(Attribute attr) {
    const auto ucode_map = ucode_attr_handlers[ucode_handler_index];
    // assert(ucode_map->contains(attr) && "Attribute not found in the current ucode handler");
    return (*ucode_map)[attr];
}

static std::string GetPathWithoutFileName(char* filePath) {
    size_t len = strlen(filePath);

    for (size_t i = len - 1; (long)i >= 0; i--) {
        if (filePath[i] == '/' || filePath[i] == '\\') {
            return std::string(filePath).substr(0, i);
        }
    }

    return filePath;
}

constexpr size_t MAX_TRI_BUFFER = 256;

#if defined(GHOSTSHIP_SWITCH_TRACE) || defined(GHOSTSHIP_RENDER96_LAZY_VERTICES)
static constexpr uint64_t kRender96ClosedLeaves[] = {
#include "render96-closed-hashes.inc"
};
#endif

#ifdef GHOSTSHIP_SWITCH_TRACE
static constexpr uint32_t kRender96LeafSamplePeriod = 31;

enum Render96LivenessFlag : uint64_t {
    Render96UnexpectedCommand = 1,
    Render96BadVertexGroup = 2,
    Render96CountOverflow = 4,
    Render96IncompleteLeaf = 8,
};

struct Render96LiveGroup {
    size_t first = 0;
    size_t count = 0;
    bool dirtyBeforeLoad = false;
    bool relocated = false;
    uint64_t cachedPairs = 0;
    uint64_t freshPairs = 0;
    uint64_t stockTriangles = 0;
    uint64_t readMask = 0;
};

struct Render96LiveLeaf {
    uint64_t serial = 0;
    size_t depth = 0;
    uintptr_t first = 0;
    uintptr_t next = 0;
    uintptr_t last = 0;
    uint64_t groups = 0;
    Render96LiveGroup group;
};

static Render96LiveLeaf sRender96Live;
static uint64_t sRender96NextSerial;

static bool FlushRender96LiveGroup() {
    auto& group = sRender96Live.group;
    if (!group.count) {
        return true;
    }
    if (group.cachedPairs > UINT16_MAX || group.freshPairs > UINT16_MAX || group.stockTriangles > UINT16_MAX) {
        group = {};
        return false;
    }
    const uint64_t metadata =
        uint64_t(group.first) | (uint64_t(group.count) << 6) | (uint64_t(group.dirtyBeforeLoad) << 13) |
        (uint64_t(group.relocated) << 14) | (UINT64_C(1) << 15) | (group.cachedPairs << 16) |
        (group.freshPairs << 32) | (group.stockTriangles << 48);
    SwitchTraceEvent("render96_live_group", sRender96Live.serial, metadata, group.readMask);
    ++sRender96Live.groups;
    group = {};
    return true;
}

static void EndRender96LiveLeaf(uint64_t flags) {
    if (!sRender96Live.serial) {
        return;
    }
    if (!FlushRender96LiveGroup()) {
        flags |= Render96CountOverflow;
    }
    SwitchTraceEvent("render96_live_exit", sRender96Live.serial, sRender96Live.groups, flags);
    sRender96Live = {};
}

static void StartRender96LiveLeaf(uint64_t hash, const F3DGfx* first, size_t bytes, size_t queuedTriangles) {
    if (!std::binary_search(std::begin(kRender96ClosedLeaves), std::end(kRender96ClosedLeaves), hash)) {
        return;
    }
    if (sRender96Live.serial) {
        EndRender96LiveLeaf(Render96UnexpectedCommand);
    }
    const auto address = reinterpret_cast<uintptr_t>(first);
    const auto serial = ++sRender96NextSerial;
    sRender96Live = {serial, g_exec_stack.cmd_stack.size(), address, address};
    SwitchTraceEvent("render96_live_enter", hash, serial, queuedTriangles);
    if (bytes < 3 * sizeof(F3DGfx) || bytes % sizeof(F3DGfx) || address > UINTPTR_MAX - bytes) {
        EndRender96LiveLeaf(Render96UnexpectedCommand);
        return;
    }
    sRender96Live.last = address + bytes - sizeof(F3DGfx);
}

static void CheckRender96LiveStep(const F3DGfx* cmd, int8_t opcode, bool debuggerActive) {
    if (!sRender96Live.serial) {
        return;
    }
    auto& live = sRender96Live;
    const auto address = reinterpret_cast<uintptr_t>(cmd);
    if (debuggerActive || ucode_handler_index != ucode_f3d || g_exec_stack.cmd_stack.size() != live.depth ||
        address != live.next || address > live.last) {
        EndRender96LiveLeaf(Render96UnexpectedCommand);
        return;
    }

    if (address == live.first) {
        if (opcode == OTR_G_MARKER && live.last - address >= 2 * sizeof(F3DGfx)) {
            live.next += 2 * sizeof(F3DGfx);
            return;
        }
    } else if (address == live.last) {
        if (opcode == F3DEX_G_ENDDL && live.group.count) {
            return;
        }
    } else if (opcode == OTR_G_VTX_OTR_HASH && live.last - address >= 2 * sizeof(F3DGfx)) {
        live.next += 2 * sizeof(F3DGfx);
        return;
    } else if ((opcode == F3DEX_G_TRI1 || opcode == F3DEX_G_TRI2) && live.group.count) {
        live.next += sizeof(F3DGfx);
        return;
    }
    EndRender96LiveLeaf(Render96UnexpectedCommand);
}

static void StartRender96LiveGroup(size_t first, size_t count, bool dirtyBeforeLoad, bool relocated) {
    if (!sRender96Live.serial) {
        return;
    }
    static_assert(MAX_VERTICES == 64);
    if (!count || first >= MAX_VERTICES || count > MAX_VERTICES - first) {
        EndRender96LiveLeaf(Render96BadVertexGroup);
        return;
    }
    if (!FlushRender96LiveGroup()) {
        EndRender96LiveLeaf(Render96CountOverflow);
        return;
    }
    sRender96Live.group = {first, count, dirtyBeforeLoad, relocated};
}

static uint64_t Render96LiveGroupMask() {
    const auto& group = sRender96Live.group;
    return (~UINT64_C(0) >> (MAX_VERTICES - group.count)) << group.first;
}

static void RecordRender96StockRead(uint8_t v1, uint8_t v2, uint8_t v3) {
    if (!sRender96Live.serial) {
        return;
    }
    if (v1 >= MAX_VERTICES || v2 >= MAX_VERTICES || v3 >= MAX_VERTICES) {
        EndRender96LiveLeaf(Render96BadVertexGroup);
        return;
    }
    const uint64_t mask = (UINT64_C(1) << v1) | (UINT64_C(1) << v2) | (UINT64_C(1) << v3);
    if ((mask & Render96LiveGroupMask()) != mask) {
        EndRender96LiveLeaf(Render96BadVertexGroup);
        return;
    }
    sRender96Live.group.readMask |= mask;
}

static void RecordRender96PackedAdvance(const F3DGfx* next, size_t pairs, bool cacheHit) {
    if (!sRender96Live.serial) {
        return;
    }
    auto& live = sRender96Live;
    if (reinterpret_cast<uintptr_t>(next) > live.last) {
        EndRender96LiveLeaf(Render96UnexpectedCommand);
        return;
    }
    live.next = reinterpret_cast<uintptr_t>(next);
    if (cacheHit) {
        live.group.cachedPairs += pairs;
    } else {
        live.group.freshPairs += pairs;
    }
}
#endif

Interpreter::Interpreter() {
    mRsp = new RSP();
    mRdp = new RDP();
    mBufVbo = new float[MAX_TRI_BUFFER * (32 * 3)];
    memset(mBatchSlotForHistory, -1, sizeof(mBatchSlotForHistory));
    memset(mPaletteRingTexture, 0xFF, sizeof(mPaletteRingTexture));
}

Interpreter::~Interpreter() {
    delete mRsp;
    delete mRdp;
    delete[] mBufVbo;
}

static std::weak_ptr<Interpreter> mInstance;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
#include "command-interpreter-borrow.inc"
#endif

static inline Interpreter* GetSynchronousCommandInterpreter() {
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
    if (auto* interpreter = GetBorrowedCommandInterpreter()) {
        return interpreter;
    }
#endif
    return mInstance.lock().get();
}
// Cached for free-function callbacks that cannot capture context (plain function pointers).
static std::shared_ptr<Ship::ResourceManager> sResourceManager;

#ifdef GHOSTSHIP_SWITCH_DEKO3D
// The command stack and its callbacks already share the serialized renderer.
// Only Run lends this pointer to the active command handlers.
static Ship::ResourceManager::Fast3dHashListOwners* sFast3dHashListOwners = nullptr;

#if defined(GHOSTSHIP_RENDER96_LAZY_VERTICES) && !defined(GHOSTSHIP_SWITCH_TRACE)
static Ship::ResourceManager::Fast3dHashOwners* sFast3dVertexHashOwners = nullptr;
static Ship::ResourceManager::Fast3dHashOwners::Counts sVertexHashOwnerBucket;
#endif

template <Ship::ResourceManager::Fast3dHashOwners*& activeOwners>
class HashOwnerFrame {
  public:
    HashOwnerFrame(bool enabled, bool audit, bool resolveRequests, bool auditResolvedRequests) {
        activeOwners = nullptr;
        if (enabled && sResourceManager) {
            // Defer owner-table construction until an opted-in renderer runs.
            static std::unique_ptr<Ship::ResourceManager::Fast3dHashListOwners> owners;
            static std::weak_ptr<Ship::ResourceManager> manager;
            if (!owners || manager.lock() != sResourceManager) {
                owners = std::make_unique<Ship::ResourceManager::Fast3dHashListOwners>();
                manager = sResourceManager;
            }
            owners->audit = audit;
            owners->resolveRequests = resolveRequests;
            owners->auditResolvedRequests = auditResolvedRequests;
            owners->counts = {};
            activeOwners = owners.get();
        }
    }

    ~HashOwnerFrame() { activeOwners = previous; }

  private:
    Ship::ResourceManager::Fast3dHashOwners* const previous = activeOwners;
};

#ifndef GHOSTSHIP_SWITCH_TRACE
static Ship::ResourceManager::Fast3dHashListOwners::Counts sHashListOwnerBucket;
#include "render96-material-owner-scope.inc"
#ifndef USE_GBI_TRACE
static bool sShortStepEnabled;
static uint64_t sShortStepDispatches;
#endif
#endif
#endif

// Set a cached pointer to the instance so we don't need to go through the window every time
void GfxSetInstance(std::shared_ptr<Interpreter> gfx) {
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
    InvalidateCommandInterpreterBorrow();
#endif
    mInstance = gfx;
}

// N64 prim_depth is 15-bit (0 near, 0x7FFF far).
static constexpr float N64_PRIM_DEPTH_MAX = 32767.0f;

#if defined(GHOSTSHIP_SWITCH_TRACE) && defined(GHOSTSHIP_RENDER96_LAZY_VERTICES)
static void VerifyRender96PreparedBoundary(const Interpreter& gfx, bool leafEnd);
#endif

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
static bool sMeasurePhaseFlush;
static uint64_t sPhaseFlushTicks;
static uint32_t sPhaseFlushCount;
#endif

void Interpreter::Flush() {
    if (mBufVboLen > 0) {
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        const uint64_t phaseStart = sMeasurePhaseFlush ? PhaseWitnessNow() : 0;
#endif
#if defined(GHOSTSHIP_SWITCH_TRACE) && defined(GHOSTSHIP_RENDER96_LAZY_VERTICES)
        VerifyRender96PreparedBoundary(*this, false);
#endif
        mRapi->SetCurrentPrimDepth((float)mRdp->prim_depth / N64_PRIM_DEPTH_MAX);
        LatchCombinerUniforms();
        mRapi->SetTransformUniforms(mTransform);
        mRapi->SetCustomUniforms(mCustomUniforms);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (!mDeferredVertices.empty()) {
            static_cast<GfxRenderingAPIDeko3d*>(mRapi)->DrawTrianglesWithDeferred(
                mBufVbo, mBufVboLen, mBufVboNumTris, mDeferredVertices);
            mDeferredVertices.clear();
        } else
#endif
        {
            mRapi->DrawTriangles(mBufVbo, mBufVboLen, mBufVboNumTris);
        }
        mFrameTiming.draws++;
        mFrameTiming.tris += mBufVboNumTris;
        mBufVboLen = 0;
        mBufVboNumTris = 0;
        // Palette slots are assigned per batch; the next batch starts empty
        memset(mBatchSlotForHistory, -1, sizeof(mBatchSlotForHistory));
        mBatchMtxCount = 0;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        if (sMeasurePhaseFlush) {
            sPhaseFlushTicks += PhaseWitnessNow() - phaseStart;
            ++sPhaseFlushCount;
        }
#endif
    }
}

// Record a model-view-projection matrix (with the widescreen aspect scale folded
// into its x output column) in the history ring. Entries stay valid long enough
// for any vertex still in the RSP pool to be drawn; the ring is far deeper than
// any realistic number of matrix loads within a vertex pool's lifetime.
uint8_t Interpreter::AppendMtxHistory(const float m[4][4], float aspectScale) {
    uint8_t slot = mMtxHistoryHead;
    mMtxHistoryHead = (mMtxHistoryHead + 1) % MTX_HISTORY_SIZE;
    for (int i = 0; i < 4; i++) {
        mMtxHistory[slot][i][0] = m[i][0] * aspectScale;
        mMtxHistory[slot][i][1] = m[i][1];
        mMtxHistory[slot][i][2] = m[i][2];
        mMtxHistory[slot][i][3] = m[i][3];
    }
    if (mMtxIdentityValid && slot == mMtxIdentityEntry) {
        mMtxIdentityValid = false;
    }
    if (mMtxCurrentValid && slot == mMtxHistoryCurrent) {
        mMtxCurrentValid = false;
    }
    // A new entry at this slot invalidates any palette mapping that pointed here
    if (mBatchSlotForHistory[slot] >= 0) {
        Flush();
    }
    return slot;
}

// Rectangle and s2dex paths write final clip coordinates directly into the
// vertex pool; they reference an identity palette entry so the vertex shader
// passes them through unchanged.
uint8_t Interpreter::GetIdentityMtxSlot() {
    if (!mMtxIdentityValid) {
        static const float identity[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
        mMtxIdentityEntry = AppendMtxHistory(identity, 1.0f);
        mMtxIdentityValid = true;
    }
    return mMtxIdentityEntry;
}

// The color-combiner formula runs on the GPU; this latches its constant operands
// (prim, env, chroma key, convert K, fog/grayscale colors) from the RDP registers
// for the batch that is about to be drawn. Register writes mid-batch flush first
// (FlushIfRegisterChanges), so the values here apply to every queued triangle.
void Interpreter::LatchCombinerUniforms() {
    if (mPendingCombiner == nullptr) {
        return;
    }

    CombinerUniforms u = {};

    const uint8_t blend_src = mRdp->other_mode_l >> 30;
    const bool use_blend_color = blend_src == G_BL_CLR_BL;
    const RGBA& fog_reg = use_blend_color ? mRdp->blend_color : mRdp->fog_color;
    u.fog_color[0] = fog_reg.r / 255.0f;
    u.fog_color[1] = fog_reg.g / 255.0f;
    u.fog_color[2] = fog_reg.b / 255.0f;
    u.fog_color[3] = 1.0f;

    u.grayscale_color[0] = mRdp->grayscale_color.r / 255.0f;
    u.grayscale_color[1] = mRdp->grayscale_color.g / 255.0f;
    u.grayscale_color[2] = mRdp->grayscale_color.b / 255.0f;
    u.grayscale_color[3] = mRdp->grayscale_color.a / 255.0f; // lerp factor

    // Vertex-pipeline constants latched in GfxSpTri1 for the pending batch
    memcpy(u.uv_transform, mUvTransform, sizeof(u.uv_transform));
    memcpy(u.texture_clamp, mTextureClamp, sizeof(u.texture_clamp));
    memcpy(u.fog_params, mFogParams, sizeof(u.fog_params));
    memcpy(u.palette_params, mPaletteParams, sizeof(u.palette_params));
    memcpy(u.lod_params, mLodParams, sizeof(u.lod_params));

    for (int j = 0; j < 6; j++) {
        for (int k = 0; k < 2; k++) {
            RGBA* color;
            RGBA tmp;
            switch (mPendingCombiner->shader_input_mapping[k][j]) {
                    // Note: CCMUX constants and ACMUX constants used here have the
                    // same value, which is why this works (except LOD fraction,
                    // which never reaches the input mapping).
                case G_CCMUX_PRIMITIVE:
                    color = &mRdp->prim_color;
                    break;
                case G_CCMUX_ENVIRONMENT:
                    color = &mRdp->env_color;
                    break;
                case G_CCMUX_PRIMITIVE_ALPHA: {
                    tmp.r = tmp.g = tmp.b = mRdp->prim_color.a;
                    color = &tmp;
                    break;
                }
                case G_CCMUX_ENV_ALPHA: {
                    tmp.r = tmp.g = tmp.b = mRdp->env_color.a;
                    color = &tmp;
                    break;
                }
                case G_CCMUX_PRIM_LOD_FRAC: {
                    tmp.r = tmp.g = tmp.b = mRdp->prim_lod_fraction;
                    color = &tmp;
                    break;
                }
                case G_CCMUX_KEY_CENTER:
                    color = &mRdp->key_center;
                    break;
                case G_CCMUX_KEY_SCALE:
                    color = &mRdp->key_scale;
                    break;
                case G_CCMUX_CONVERT_K4: {
                    tmp.r = tmp.g = tmp.b = mRdp->convert_k[4];
                    color = &tmp;
                    break;
                }
                case G_CCMUX_CONVERT_K5: {
                    tmp.r = tmp.g = tmp.b = mRdp->convert_k[5];
                    color = &tmp;
                    break;
                }
                case G_ACMUX_PRIM_LOD_FRAC:
                    tmp.a = mRdp->prim_lod_fraction;
                    color = &tmp;
                    break;
                default:
                    memset(&tmp, 0, sizeof(tmp));
                    color = &tmp;
                    break;
            }
            if (k == 0) {
                u.inputs[j][0] = color->r / 255.0f;
                u.inputs[j][1] = color->g / 255.0f;
                u.inputs[j][2] = color->b / 255.0f;
            } else {
                u.inputs[j][3] = color->a / 255.0f;
            }
        }
    }

    // HD-replacement debug tint (rgb + mix amount). a=0 makes the shader mix a no-op.
    u.debug_tint[0] = u.debug_tint[1] = u.debug_tint[2] = u.debug_tint[3] = 0.0f;
    if (mTextureReplacementDebug) {
        switch (mDebugTintState) {
            case 1: // HD active — blue
                u.debug_tint[2] = 1.0f;
                u.debug_tint[1] = 0.4f;
                u.debug_tint[3] = 0.40f;
                break;
            case 2: // just uploaded this frame — green flash
                u.debug_tint[1] = 1.0f;
                u.debug_tint[3] = 0.65f;
                break;
            case 3: // base shown because HD upload was deferred — red
                u.debug_tint[0] = 1.0f;
                u.debug_tint[3] = 0.65f;
                break;
        }
    }

    mRapi->SetCombinerUniforms(u);
}

ShaderProgram* Interpreter::LookupOrCreateShaderProgram(uint64_t id0, uint64_t id1) {
    ShaderProgram* prg = mRapi->LookupShader(id0, id1);
    if (prg == nullptr) {
        mRapi->UnloadShader(mRenderingState.mShaderProgram);
        const auto start = std::chrono::steady_clock::now();
        prg = mRapi->CreateAndLoadNewShader(id0, id1);
        mSpikeStats.shaders++;
        mSpikeStats.shaderMs +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        mRenderingState.mShaderProgram = prg;
    }
    return prg;
}

const char* Interpreter::CCMUXtoStr(uint32_t ccmux) {
    static constexpr std::array tbl = {
        "G_CCMUX_COMBINED",
        "G_CCMUX_TEXEL0",
        "G_CCMUX_TEXEL1",
        "G_CCMUX_PRIMITIVE",
        "G_CCMUX_SHADE",
        "G_CCMUX_ENVIRONMENT",
        "G_CCMUX_1",
        "G_CCMUX_COMBINED_ALPHA",
        "G_CCMUX_TEXEL0_ALPHA",
        "G_CCMUX_TEXEL1_ALPHA",
        "G_CCMUX_PRIMITIVE_ALPHA",
        "G_CCMUX_SHADE_ALPHA",
        "G_CCMUX_ENV_ALPHA",
        "G_CCMUX_LOD_FRACTION",
        "G_CCMUX_PRIM_LOD_FRAC",
        "G_CCMUX_K5",
    };
    if (ccmux > tbl.size()) {
        return "G_CCMUX_0";
    }
    return tbl[ccmux];
}

// Seems unused
const char* Interpreter::ACMUXtoStr(uint32_t acmux) {
    static constexpr std::array tbl = {
        "G_ACMUX_COMBINED or G_ACMUX_LOD_FRACTION",
        "G_ACMUX_TEXEL0",
        "G_ACMUX_TEXEL1",
        "G_ACMUX_PRIMITIVE",
        "G_ACMUX_SHADE",
        "G_ACMUX_ENVIRONMENT",
        "G_ACMUX_1 or G_ACMUX_PRIM_LOD_FRAC",
        "G_ACMUX_0",
    };
    return tbl[acmux];
}

void Interpreter::GenerateCC(ColorCombiner* comb, const ColorCombinerKey& key) {
    const bool is2Cyc = (key.options & SHADER_OPT(_2CYC)) != 0;

    uint8_t c[2][2][4];
    uint64_t shaderId0 = 0;
    uint64_t shaderId1 = key.options;
    uint8_t shaderInputMapping[2][7] = { { 0 } };
    bool usedTextures[2]{};
    bool usedShade = false;
    for (uint32_t i = 0; i < 2 && (i == 0 || is2Cyc); i++) {
        uint32_t rgbA = (key.combine_mode >> (i * 28)) & 0xf;
        uint32_t rgbB = (key.combine_mode >> (i * 28 + 4)) & 0xf;
        uint32_t rgbC = (key.combine_mode >> (i * 28 + 8)) & 0x1f;
        uint32_t rgbD = (key.combine_mode >> (i * 28 + 13)) & 7;
        uint32_t alphaA = (key.combine_mode >> (i * 28 + 16)) & 7;
        uint32_t alphaB = (key.combine_mode >> (i * 28 + 16 + 3)) & 7;
        uint32_t alphaC = (key.combine_mode >> (i * 28 + 16 + 6)) & 7;
        uint32_t alphaD = (key.combine_mode >> (i * 28 + 16 + 9)) & 7;

        if (rgbA >= 8) {
            rgbA = G_CCMUX_0;
        }
        if (rgbB >= 8) {
            rgbB = G_CCMUX_0;
        }
        if (rgbC >= 16) {
            rgbC = G_CCMUX_0;
        }
        if (rgbD == 7) {
            rgbD = G_CCMUX_0;
        }

        if (rgbA == rgbB || rgbC == G_CCMUX_0) {
            // Normalize
            rgbA = G_CCMUX_0;
            rgbB = G_CCMUX_0;
            rgbC = G_CCMUX_0;
        }
        if (alphaA == alphaB || alphaC == G_ACMUX_0) {
            // Normalize
            alphaA = G_ACMUX_0;
            alphaB = G_ACMUX_0;
            alphaC = G_ACMUX_0;
        }
        if (i == 1) {
            if (rgbA != G_CCMUX_COMBINED && rgbB != G_CCMUX_COMBINED && rgbC != G_CCMUX_COMBINED &&
                rgbD != G_CCMUX_COMBINED) {
                // First cycle RGB not used, so clear it away
                c[0][0][0] = c[0][0][1] = c[0][0][2] = c[0][0][3] = G_CCMUX_0;
            }
            if (rgbC != G_CCMUX_COMBINED_ALPHA && alphaA != G_ACMUX_COMBINED && alphaB != G_ACMUX_COMBINED &&
                alphaD != G_ACMUX_COMBINED) {
                // First cycle ALPHA not used, so clear it away
                c[0][1][0] = c[0][1][1] = c[0][1][2] = c[0][1][3] = G_ACMUX_0;
            }
        }

        c[i][0][0] = rgbA;
        c[i][0][1] = rgbB;
        c[i][0][2] = rgbC;
        c[i][0][3] = rgbD;
        c[i][1][0] = alphaA;
        c[i][1][1] = alphaB;
        c[i][1][2] = alphaC;
        c[i][1][3] = alphaD;
    }
    if (!is2Cyc) {
        for (uint32_t i = 0; i < 2; i++) {
            for (uint32_t k = 0; k < 4; k++) {
                c[1][i][k] = i == 0 ? G_CCMUX_0 : G_ACMUX_0;
            }
        }

        // In 1-cycle mode, TEXEL1 returns the same value as TEXEL0.
        // Remap combiner inputs so the shader samples from the correct slot.
        // Ex: TEXEL1/TEXEL1_ALPHA → TEXEL0/TEXEL0_ALPHA
        for (uint32_t k = 0; k < 4; k++) {
            if (c[0][0][k] == G_CCMUX_TEXEL1)
                c[0][0][k] = G_CCMUX_TEXEL0;
            if (c[0][0][k] == G_CCMUX_TEXEL1_ALPHA)
                c[0][0][k] = G_CCMUX_TEXEL0_ALPHA;
            if (c[0][1][k] == G_ACMUX_TEXEL1)
                c[0][1][k] = G_ACMUX_TEXEL0;
        }
    }
    {
        uint8_t inputNumber[32] = { 0 };
        uint32_t nextInputNumber = SHADER_INPUT_1;
        for (uint32_t i = 0; i < 2 && (i == 0 || is2Cyc); i++) {
            for (uint32_t j = 0; j < 4; j++) {
                // Mux values 6/7/15 are overloaded by slot. Only B (value 6 = CENTER, 7 = K4)
                // and C (value 6 = SCALE, 15 = K5) carry chroma-key/convert inputs; A and D
                // reuse those values for unrelated constants.
                if (j == 1 && c[i][0][j] == G_CCMUX_CENTER) {
                    c[i][0][j] = G_CCMUX_KEY_CENTER;
                } else if (j == 1 && c[i][0][j] == G_CCMUX_K4) {
                    c[i][0][j] = G_CCMUX_CONVERT_K4;
                } else if (j == 2 && c[i][0][j] == G_CCMUX_SCALE) {
                    c[i][0][j] = G_CCMUX_KEY_SCALE;
                } else if (j == 2 && c[i][0][j] == G_CCMUX_K5) {
                    c[i][0][j] = G_CCMUX_CONVERT_K5;
                }
                uint32_t val = 0;
                switch (c[i][0][j]) {
                    case G_CCMUX_0:
                        val = SHADER_0;
                        break;
                    case G_CCMUX_1:
                        val = SHADER_1;
                        break;
                    case G_CCMUX_TEXEL0:
                        val = SHADER_TEXEL0;
                        // Set the opposite texture when reading from the second cycle color options
                        if (i == 0) {
                            usedTextures[0] = true;
                        } else {
                            usedTextures[1] = true;
                        }
                        break;
                    case G_CCMUX_TEXEL1:
                        val = SHADER_TEXEL1;
                        if (i == 0) {
                            usedTextures[1] = true;
                        } else {
                            usedTextures[0] = true;
                        }
                        break;
                    case G_CCMUX_TEXEL0_ALPHA:
                        val = SHADER_TEXEL0A;
                        if (i == 0) {
                            usedTextures[0] = true;
                        } else {
                            usedTextures[1] = true;
                        }
                        break;
                    case G_CCMUX_TEXEL1_ALPHA:
                        val = SHADER_TEXEL1A;
                        if (i == 0) {
                            usedTextures[1] = true;
                        } else {
                            usedTextures[0] = true;
                        }
                        break;
                    case G_CCMUX_NOISE:
                        val = SHADER_NOISE;
                        break;
                    case G_CCMUX_LOD_FRACTION:
                        // With G_TL_LOD the fragment shader computes the real
                        // per-pixel LOD fraction; otherwise the RDP register
                        // reads as 1.0 (matching the previous CPU behavior).
                        val = (key.options & SHADER_OPT(TEX_LOD)) ? SHADER_LOD_FRAC : SHADER_1;
                        break;
                    case G_CCMUX_SHADE:
                        // Shade is the only per-vertex combiner source; it gets the
                        // dedicated SHADER_INPUT_7 slot (a varying, not a uniform).
                        val = SHADER_INPUT_7;
                        usedShade = true;
                        break;
                    case G_CCMUX_PRIMITIVE:
                    case G_CCMUX_PRIMITIVE_ALPHA:
                    case G_CCMUX_PRIM_LOD_FRAC:
                    case G_CCMUX_ENVIRONMENT:
                    case G_CCMUX_ENV_ALPHA:
                    case G_CCMUX_KEY_CENTER:
                    case G_CCMUX_KEY_SCALE:
                    case G_CCMUX_CONVERT_K4:
                    case G_CCMUX_CONVERT_K5:
                        if (inputNumber[c[i][0][j]] == 0) {
                            // Constant sources become uniform slots 1..6. More than 6
                            // distinct constants can't happen with real combine modes;
                            // reuse the last slot if it somehow does.
                            if (nextInputNumber > SHADER_INPUT_6) {
                                nextInputNumber = SHADER_INPUT_6;
                            }
                            shaderInputMapping[0][nextInputNumber - 1] = c[i][0][j];
                            inputNumber[c[i][0][j]] = nextInputNumber++;
                        }
                        val = inputNumber[c[i][0][j]];
                        break;
                    case G_CCMUX_COMBINED:
                        val = SHADER_COMBINED;
                        break;
                    default:
                        fprintf(stderr, "Unsupported ccmux: %d\n", c[i][0][j]);
                        break;
                }
                shaderId0 |= (uint64_t)val << (i * 32 + j * 4);
            }
        }
    }
    {
        uint8_t inputNumber[16] = { 0 };
        uint32_t nextInputNumber = SHADER_INPUT_1;
        for (uint32_t i = 0; i < 2; i++) {
            for (uint32_t j = 0; j < 4; j++) {
                uint32_t val = 0;
                switch (c[i][1][j]) {
                    case G_ACMUX_0:
                        val = SHADER_0;
                        break;
                    case G_ACMUX_TEXEL0:
                        val = SHADER_TEXEL0;
                        // Set the opposite texture when reading from the second cycle color options
                        if (i == 0) {
                            usedTextures[0] = true;
                        } else {
                            usedTextures[1] = true;
                        }
                        break;
                    case G_ACMUX_TEXEL1:
                        val = SHADER_TEXEL1;
                        if (i == 0) {
                            usedTextures[1] = true;
                        } else {
                            usedTextures[0] = true;
                        }
                        break;
                    case G_ACMUX_LOD_FRACTION:
                        // case G_ACMUX_COMBINED: same numerical value
                        if (j != 2) {
                            val = SHADER_COMBINED;
                            break;
                        }
                        // LOD_FRACTION in the C slot: computed in the fragment
                        // shader when G_TL_LOD is active, constant 1.0 otherwise.
                        val = (key.options & SHADER_OPT(TEX_LOD)) ? SHADER_LOD_FRAC : SHADER_1;
                        break;
                    case G_ACMUX_SHADE:
                        // Shade alpha rides the same dedicated varying as shade color
                        val = SHADER_INPUT_7;
                        usedShade = true;
                        break;
                    case G_ACMUX_1:
                        // case G_ACMUX_PRIM_LOD_FRAC: same numerical value
                        if (j != 2) {
                            val = SHADER_1;
                            break;
                        }
                        [[fallthrough]]; // for G_ACMUX_PRIM_LOD_FRAC
                    case G_ACMUX_PRIMITIVE:
                    case G_ACMUX_ENVIRONMENT:
                        if (inputNumber[c[i][1][j]] == 0) {
                            if (nextInputNumber > SHADER_INPUT_6) {
                                nextInputNumber = SHADER_INPUT_6;
                            }
                            shaderInputMapping[1][nextInputNumber - 1] = c[i][1][j];
                            inputNumber[c[i][1][j]] = nextInputNumber++;
                        }
                        val = inputNumber[c[i][1][j]];
                        break;
                }
                shaderId0 |= (uint64_t)val << (i * 32 + 16 + j * 4);
            }
        }
    }
    // In MIP_LOD mode TEXEL1 samples the next mip level of texture 0, so the
    // second texture slot is never bound.
    if ((key.options & SHADER_OPT(MIP_LOD)) && usedTextures[1]) {
        usedTextures[0] = true;
        usedTextures[1] = false;
    }

    comb->shader_id0 = shaderId0;
    comb->shader_id1 = shaderId1;
    comb->usedTextures[0] = usedTextures[0];
    comb->usedTextures[1] = usedTextures[1];
    comb->usedShade = usedShade;
    // comb->prg = gfx_lookup_or_create_mShaderProgram(shader_id0, shader_id1);
    memcpy(comb->shader_input_mapping, shaderInputMapping, sizeof(shaderInputMapping));
}

ColorCombiner* Interpreter::LookupOrCreateColorCombiner(const ColorCombinerKey& key) {
    if (mPrevCombiner != mColorCombinerPool.end() && mPrevCombiner->first == key) {
        return &mPrevCombiner->second;
    }
    mPrevCombiner = mColorCombinerPool.find(key);
    if (mPrevCombiner != mColorCombinerPool.end()) {
        return &mPrevCombiner->second;
    }
    Flush();
    mPrevCombiner = mColorCombinerPool.insert(std::make_pair(key, ColorCombiner())).first;
    GenerateCC(&mPrevCombiner->second, key);
    return &mPrevCombiner->second;
}

// FNV-1a over the TLUT staging (both halves), tracking null halves distinctly
static uint64_t HashTlutContent(const RDP* rdp) {
    uint64_t h = 1469598103934665603ull;
    for (int half = 0; half < 2; half++) {
        const uint8_t* p = rdp->palettes[half];
        h = (h ^ (p != nullptr ? 0x55u : 0xAAu)) * 1099511628211ull;
        if (p == nullptr) {
            continue;
        }
        for (int b = 0; b < 256; b++) {
            h = (h ^ p[b]) * 1099511628211ull;
        }
    }
    return h;
}

uint32_t Interpreter::AcquirePaletteTexture() {
    if (mRdp->palette_texture_dirty) {
        mCurrentPaletteHash = HashTlutContent(mRdp);
        mRdp->palette_texture_dirty = false;
    }

    auto it = mPaletteSlotByHash.find(mCurrentPaletteHash);
    if (it != mPaletteSlotByHash.end()) {
        mPaletteRingFrameUsed[it->second] = mCustomFrameCount;
        return mPaletteRingTexture[it->second];
    }

    // New TLUT content: the upload below rebinds texture slot 6, so draw any
    // queued triangles first (they were packed against the previous palette).
    Flush();

    // Reuse a slot not touched this frame; recycling one still referenced by a queued
    // draw would recolor it on deferred backends. All slots used (>ring size) reuses the cursor.
    size_t slot = mPaletteRingNext % PALETTE_RING_SIZE;
    for (size_t scanned = 0; scanned < PALETTE_RING_SIZE; scanned++) {
        size_t cand = (mPaletteRingNext + scanned) % PALETTE_RING_SIZE;
        if (mPaletteRingTexture[cand] == 0xFFFFFFFF || mPaletteRingFrameUsed[cand] != mCustomFrameCount) {
            slot = cand;
            break;
        }
    }
    mPaletteRingNext = slot + 1;
    if (mPaletteRingTexture[slot] == 0xFFFFFFFF) {
        mPaletteRingTexture[slot] = mRapi->NewTexture();
    } else {
        mPaletteSlotByHash.erase(mPaletteRingHash[slot]);
    }
    mPaletteRingHash[slot] = mCurrentPaletteHash;
    mPaletteSlotByHash[mCurrentPaletteHash] = slot;
    mPaletteRingFrameUsed[slot] = mCustomFrameCount;

    uint8_t palBuf[256 * 4];
    for (int e = 0; e < 256; e++) {
        const uint8_t* half = mRdp->palettes[e / 128];
        if (half == nullptr) {
            palBuf[4 * e + 0] = palBuf[4 * e + 1] = palBuf[4 * e + 2] = palBuf[4 * e + 3] = 0;
            continue;
        }
        uint16_t col16 = (half[(e % 128) * 2] << 8) | half[(e % 128) * 2 + 1];
        palBuf[4 * e + 0] = SCALE_5_8(col16 >> 11);
        palBuf[4 * e + 1] = SCALE_5_8((col16 >> 6) & 0x1f);
        palBuf[4 * e + 2] = SCALE_5_8((col16 >> 1) & 0x1f);
        palBuf[4 * e + 3] = (col16 & 1) ? 255 : 0;
    }
    mRapi->SelectTexture(SHADER_PALETTE_TEXTURE, mPaletteRingTexture[slot]);
    mRapi->UploadTexture(palBuf, 256, 1);
    mRapi->SetSamplerParameters(SHADER_PALETTE_TEXTURE, false, G_TX_CLAMP, G_TX_CLAMP);
    return mPaletteRingTexture[slot];
}

void Interpreter::TextureCacheClear() {
    for (const auto& entry : mTextureCache.map) {
        mTextureCache.free_texture_ids.push_back(entry.second.texture_id);
    }
    // Reclaim ids that were pending deferred recycle so a full reset doesn't lose them.
    mTextureCache.free_texture_ids.insert(mTextureCache.free_texture_ids.end(),
                                          mTextureCache.deferred_free_texture_ids.begin(),
                                          mTextureCache.deferred_free_texture_ids.end());
    mTextureCache.deferred_free_texture_ids.clear();
    mTextureCache.map.clear();
    mTextureCache.lru.clear();
    // Drop async texture futures too — they hold shared_ptrs to resources that an
    // alt-asset toggle (which calls gfx_texture_cache_clear) has just invalidated.
    mTexFutures.clear();
    mTexSwappedIn.clear();
    // Pre-allocate buckets so the map never rehashes during normal operation.
    // Rehashing invalidates all iterators, including those stored in LRU entries.
    mTextureCache.map.reserve(TEXTURE_CACHE_MAX_SIZE);
    // Null rendering-state pointers — they pointed into map nodes that are now freed.
    std::fill(std::begin(mRenderingState.mTextures), std::end(mRenderingState.mTextures), nullptr);
}

void Interpreter::ShaderCacheClear() {
    mRapi->ClearShaderCache();
}

std::shared_ptr<Ship::IResource> Interpreter::AcquireDrawTexture(const char* name,
                                                               [[maybe_unused]] uint64_t materialHash,
                                                               [[maybe_unused]] TextureSplitCall* split) {
    auto rm = mResourceManager;

    const auto loadRequested = [&] {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (split) {
            return rm->LoadCcmTextureResource(name, &split->requested);
        }
#endif
        return rm->LoadResource(name, /*loadExact=*/true);
    };

    // Resolve vanilla vs HD by EXPLICIT path (loadExact) rather than the ResourceManager's
    // internal alt resolution. This means vanilla ("name") and HD ("alt/name") live under
    // distinct cache keys, so toggling alt assets at runtime needs no cache purge — which is
    // what previously forced UnloadResources("*") and crashed audio (raw pointers into freed
    // sequences/soundfonts). The "alt/" prefix matches what the ResourceManager uses itself.
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (Ship::Fast3dResourceLoadScope::Active() && !mAsyncTextureLoad && rm->IsAltAssetsEnabled()) {
        const std::string_view baseName(name);
        if (!baseName.starts_with(Ship::IResource::gAltAssetPrefix)) {
            static const bool skipUnmapped = [] {
                if (FILE* marker = fopen("./fast3d-skip-unmapped-alt.on", "r")) {
                    fclose(marker);
                    return true;
                }
                return false;
            }();
            uint64_t* unmappedCount = skipUnmapped ? &mFrameTiming.unmappedAltTextures : nullptr;
#ifndef GHOSTSHIP_SWITCH_TRACE
            if (materialHash && unmappedCount && sMaterialTextureOwners && rm == sResourceManager) {
                return rm->LoadFast3dMaterialTexture(materialHash, name, *unmappedCount, *sMaterialTextureOwners, split);
            }
#endif
            std::string altName = Ship::IResource::gAltAssetPrefix;
            altName.append(baseName);
            if (auto hd = rm->LoadFast3dExactTexture(altName, unmappedCount, split ? &split->alternate : nullptr)) {
                return hd;
            }
            return loadRequested();
        }
    }
#endif
    const std::string nameStr = name;
    const bool alreadyAlt = nameStr.rfind(Ship::IResource::gAltAssetPrefix, 0) == 0;

    // Vanilla: load the exact base path, no HD.
    if (!rm->IsAltAssetsEnabled() || alreadyAlt) {
        return loadRequested();
    }

    const std::string altName = Ship::IResource::gAltAssetPrefix + nameStr;

    // Synchronous (async loading off): try the HD path, fall back to vanilla when absent.
    if (!mAsyncTextureLoad) {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (split) {
            if (auto hd = rm->LoadCcmTextureResource(altName, &split->alternate)) {
                return hd;
            }
            return loadRequested();
        }
#endif
        if (auto hd = rm->LoadResource(altName, /*loadExact=*/true)) {
            return hd;
        }
        return loadRequested();
    }

    if (split) {
        split->async = true;
    }
    // Already resolved on an earlier frame: keep using that result (HD if it exists, else
    // vanilla) unconditionally, so it never flickers back under budget pressure.
    if (mTexSwappedIn.count(name)) {
        auto& f = mTexFutures[name];
        if (f.valid() && f.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            if (auto r = f.get()) {
                if (split) {
                    split->source = TextureSplitSource::AsyncAlternate;
                }
                return r;
            }
        }
        return loadRequested();
    }

    // Async path: decode the HD ("alt/name") on the thread pool while vanilla renders.
    auto& fut = mTexFutures[name];
    if (!fut.valid()) {
        fut = rm->LoadResourceAsync(altName, /*loadExact=*/true);
    }
    if (fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        if (auto res = fut.get()) {
            // HD decoded. Its first draw triggers the (large) GPU upload — budget that swap-in
            // so a whole level's HD textures don't all upload the same frame. Over budget →
            // keep showing vanilla and try again next frame.
            if (mReplacementUploadBudget > 0 && mFrameReplacementUploads >= mReplacementUploadBudget) {
                return loadRequested();
            }
            mFrameReplacementUploads++;
            mTexSwappedIn.insert(name);
            if (split) {
                split->source = TextureSplitSource::AsyncAlternate;
            }
            return res;
        }
        // No HD for this texture — settle on vanilla and stop re-checking.
        mTexSwappedIn.insert(name);
        return loadRequested();
    }
    // Still decoding — render the cheap vanilla version this frame.
    return loadRequested();
}

bool Interpreter::TextureCacheLookup(int i, const TextureCacheKey& key) {
    TextureCacheMap::iterator it = mTextureCache.map.find(key);
    TextureCacheNode** n = &mRenderingState.mTextures[i];

    if (it != mTextureCache.map.end()) {
        mRapi->SelectTexture(i, it->second.texture_id);
        *n = &*it;
        mTextureCache.lru.splice(mTextureCache.lru.end(), mTextureCache.lru,
                                 it->second.lru_location); // move to back
        return true;
    }

    if (mTextureCache.map.size() >= TEXTURE_CACHE_MAX_SIZE) {
        // Remove the texture that was least recently used
        it = mTextureCache.lru.front().it;
        mTextureCache.deferred_free_texture_ids.push_back(it->second.texture_id);
        for (int j = 0; j < SHADER_MAX_TEXTURES; j++) {
            if (mRenderingState.mTextures[j] == &*it)
                mRenderingState.mTextures[j] = nullptr;
        }
        mTextureCache.map.erase(it);
        mTextureCache.lru.pop_front();
    }

    uint32_t texture_id;
    if (!mTextureCache.free_texture_ids.empty()) {
        texture_id = mTextureCache.free_texture_ids.back();
        mTextureCache.free_texture_ids.pop_back();
    } else {
        texture_id = mRapi->NewTexture();
    }

    it = mTextureCache.map.insert(std::make_pair(key, TextureCacheValue())).first;
    TextureCacheNode* node = &*it;
    node->second.texture_id = texture_id;
    node->second.lru_location = mTextureCache.lru.insert(mTextureCache.lru.end(), { it });

    mRapi->SelectTexture(i, texture_id);
    mRapi->SetSamplerParameters(i, false, 0, 0);
    *n = node;
    return false;
}

std::string_view Interpreter::GetBaseTexturePath(std::string_view path) {
    if (path.starts_with(Ship::IResource::gAltAssetPrefix)) {
        return path.substr(Ship::IResource::gAltAssetPrefix.length());
    }

    return path;
}

void Interpreter::TextureCacheDelete(const uint8_t* origAddr) {
    while (mTextureCache.map.bucket_count() > 0) {
        TextureCacheKey key = { origAddr, { 0 }, 0, 0, 0 }; // bucket index only depends on the address
        size_t bucket = mTextureCache.map.bucket(key);
        bool again = false;
        for (auto it = mTextureCache.map.begin(bucket); it != mTextureCache.map.end(bucket); ++it) {
            if (it->first.texture_addr == origAddr) {
                for (int j = 0; j < SHADER_MAX_TEXTURES; j++) {
                    if (mRenderingState.mTextures[j] == &*it)
                        mRenderingState.mTextures[j] = nullptr;
                }
                mTextureCache.lru.erase(it->second.lru_location);
                // Defer recycling to the next frame: this delete can happen mid-frame
                // (gSPInvalidateTexCache) after the texture was already drawn, so reusing
                // the id now would corrupt the earlier draw on deferred backends.
                mTextureCache.deferred_free_texture_ids.push_back(it->second.texture_id);
                mTextureCache.map.erase(it->first);
                again = true;
                break;
            }
        }
        if (!again) {
            break;
        }
    }
}

// Invalidate cache entries whose key references the given palette DRAM addr.
// The freed texture ids are recycled on the *next* frame (deferred_free_texture_ids):
// reusing them in this frame would let a deferred backend's command encoder
// (Metal/Vulkan/D3D) sample the later draw's re-uploaded content from an earlier draw.
void Interpreter::TextureCacheDeleteByPalette(const uint8_t* palAddr) {
    for (auto it = mTextureCache.map.begin(); it != mTextureCache.map.end();) {
        if (it->first.palette_addrs[0] == palAddr || it->first.palette_addrs[1] == palAddr) {
            for (int j = 0; j < SHADER_MAX_TEXTURES; j++) {
                if (mRenderingState.mTextures[j] == &*it)
                    mRenderingState.mTextures[j] = nullptr;
            }
            mTextureCache.lru.erase(it->second.lru_location);
            mTextureCache.deferred_free_texture_ids.push_back(it->second.texture_id);
            it = mTextureCache.map.erase(it);
        } else {
            ++it;
        }
    }
}

// Pick the per-line byte width for texture decode. Prefer the DRAM stride from
// loaded_texture when it looks like real per-line info (differs from total size).
// Fall back to the TMEM tile stride when loaded sizes match total (LoadBlock with
// width=1, where line_size == full_image_line_size == size).
static uint32_t GetEffectiveLineSize(uint32_t lineSizeBytes, uint32_t fullImageLineSizeBytes, uint32_t sizeBytes,
                                     uint32_t tileLineSizeBytes) {
    if ((lineSizeBytes != sizeBytes || fullImageLineSizeBytes != sizeBytes) && lineSizeBytes > 0) {
        return lineSizeBytes;
    }
    return tileLineSizeBytes;
}

void Interpreter::ImportTextureRgba16(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureRgba16: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t line_size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t widthBytes = GetEffectiveLineSize(line_size_bytes, fullImageLineSizeBytes, sizeBytes,
                                               mRdp->texture_tile[tile].line_size_bytes);
    uint32_t width = widthBytes / 2;
    uint32_t height = widthBytes > 0 ? sizeBytes / widthBytes : 0;

    // Clamp to the rendered region only when the loaded buffer is ~1.33x of it (mipmap
    // pyramid signature). Window-scrolling tiles have loaded ≈ rendered or loaded >> rendered;
    // skip both. CLAMP wrap mode always opts in.
    uint32_t tile_w = (uint32_t)((mRdp->texture_tile[tile].lrs - mRdp->texture_tile[tile].uls + 4) / 4);
    uint32_t tile_h = (uint32_t)((mRdp->texture_tile[tile].lrt - mRdp->texture_tile[tile].ult + 4) / 4);
    uint32_t loadedPixels = width * height;
    uint32_t renderedPixels = tile_w * tile_h;
    bool pyramidLike =
        renderedPixels > 0 && loadedPixels > renderedPixels && loadedPixels * 8 < renderedPixels * 13; // < 1.625x
    bool clampS = (mRdp->texture_tile[tile].cms & G_TX_CLAMP) != 0;
    bool clampT = (mRdp->texture_tile[tile].cmt & G_TX_CLAMP) != 0;
    // HD replacement textures must still clamp to the rendered tile region
    bool isHd = metadata->h_byte_scale != 1 || metadata->v_pixel_scale != 1;
    if ((isHd || pyramidLike || clampS) && tile_w > 0 && tile_w < width) {
        width = tile_w;
    }
    if ((isHd || pyramidLike || clampT) && tile_h > 0 && tile_h < height) {
        height = tile_h;
    }

    // A single line of pixels should not equal the entire image (height == 1 non-withstanding)
    if (fullImageLineSizeBytes == sizeBytes) {
        fullImageLineSizeBytes = width * 2;
    }

    uint32_t i = 0;

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t clrIdx = (y * (fullImageLineSizeBytes / 2)) + (x);

            uint16_t col16 = (addr[2 * clrIdx] << 8) | addr[2 * clrIdx + 1];
            uint8_t a = col16 & 1;
            uint8_t r = col16 >> 11;
            uint8_t g = (col16 >> 6) & 0x1f;
            uint8_t b = (col16 >> 1) & 0x1f;
            mTexUploadBuffer[4 * i + 0] = SCALE_5_8(r);
            mTexUploadBuffer[4 * i + 1] = SCALE_5_8(g);
            mTexUploadBuffer[4 * i + 2] = SCALE_5_8(b);
            mTexUploadBuffer[4 * i + 3] = a ? 255 : 0;

            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureRgba32(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureRgba32: null texture address for tile {}", tile);
        return;
    }

    uint32_t size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t full_image_line_size_bytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t line_size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t widthBytes = GetEffectiveLineSize(line_size_bytes, full_image_line_size_bytes, size_bytes,
                                               mRdp->texture_tile[tile].line_size_bytes * 2);
    uint32_t width = widthBytes / 4;
    uint32_t height = widthBytes > 0 ? size_bytes / widthBytes : 0;

    // Clamp to the rendered region only when the loaded buffer is ~1.33x of it (mipmap
    // pyramid signature). Window-scrolling tiles have loaded ≈ rendered or loaded >> rendered;
    // skip both. CLAMP wrap mode always opts in.
    uint32_t tile_w = (uint32_t)((mRdp->texture_tile[tile].lrs - mRdp->texture_tile[tile].uls + 4) / 4);
    uint32_t tile_h = (uint32_t)((mRdp->texture_tile[tile].lrt - mRdp->texture_tile[tile].ult + 4) / 4);
    uint32_t loadedPixels = width * height;
    uint32_t renderedPixels = tile_w * tile_h;
    bool pyramidLike = renderedPixels > 0 && loadedPixels > renderedPixels && loadedPixels * 8 < renderedPixels * 13;
    bool clampS = (mRdp->texture_tile[tile].cms & G_TX_CLAMP) != 0;
    bool clampT = (mRdp->texture_tile[tile].cmt & G_TX_CLAMP) != 0;
    // HD replacement textures must still clamp to the rendered tile region
    bool isHd = metadata->h_byte_scale != 1 || metadata->v_pixel_scale != 1;
    if ((isHd || pyramidLike || clampS) && tile_w > 0 && tile_w < width) {
        width = tile_w;
    }
    if ((isHd || pyramidLike || clampT) && tile_h > 0 && tile_h < height) {
        height = tile_h;
    }

    if (full_image_line_size_bytes == size_bytes) {
        full_image_line_size_bytes = width * 4;
    }

    // Copy pixel by pixel, respecting full image stride (handles sub-tile loads)
    uint32_t fullImageStridePixels = full_image_line_size_bytes / 4;
    uint32_t i = 0;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t srcIdx = y * fullImageStridePixels + x;
            mTexUploadBuffer[4 * i + 0] = addr[4 * srcIdx + 0];
            mTexUploadBuffer[4 * i + 1] = addr[4 * srcIdx + 1];
            mTexUploadBuffer[4 * i + 2] = addr[4 * srcIdx + 2];
            mTexUploadBuffer[4 * i + 3] = addr[4 * srcIdx + 3];
            i++;
        }
    }
    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureIA4(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureIA4: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t lineSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t widthBytes = GetEffectiveLineSize(lineSizeBytes, fullImageLineSizeBytes, sizeBytes,
                                               mRdp->texture_tile[tile].line_size_bytes);
    uint32_t width = widthBytes * 2;
    uint32_t height = widthBytes > 0 ? sizeBytes / widthBytes : 0;

    if (fullImageLineSizeBytes == sizeBytes) {
        fullImageLineSizeBytes = widthBytes;
    }

    uint32_t i = 0;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t srcPixelIdx = y * (fullImageLineSizeBytes * 2) + x;
            uint8_t byte = addr[srcPixelIdx / 2];
            uint8_t part = (byte >> (4 - (srcPixelIdx % 2) * 4)) & 0xf;
            uint8_t intensity = part >> 1;
            uint8_t alpha = part & 1;
            mTexUploadBuffer[4 * i + 0] = SCALE_3_8(intensity);
            mTexUploadBuffer[4 * i + 1] = SCALE_3_8(intensity);
            mTexUploadBuffer[4 * i + 2] = SCALE_3_8(intensity);
            mTexUploadBuffer[4 * i + 3] = alpha ? 255 : 0;
            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureIA8(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureIA8: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t lineSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t width = GetEffectiveLineSize(lineSizeBytes, fullImageLineSizeBytes, sizeBytes,
                                          mRdp->texture_tile[tile].line_size_bytes);
    uint32_t height = width > 0 ? sizeBytes / width : 0;

    if (fullImageLineSizeBytes == sizeBytes) {
        fullImageLineSizeBytes = width;
    }

    uint32_t i = 0;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t srcIdx = y * fullImageLineSizeBytes + x;
            uint8_t intensity = addr[srcIdx] >> 4;
            uint8_t alpha = addr[srcIdx] & 0xf;
            mTexUploadBuffer[4 * i + 0] = SCALE_4_8(intensity);
            mTexUploadBuffer[4 * i + 1] = SCALE_4_8(intensity);
            mTexUploadBuffer[4 * i + 2] = SCALE_4_8(intensity);
            mTexUploadBuffer[4 * i + 3] = SCALE_4_8(alpha);
            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureIA16(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureIA16: null texture address for tile {}", tile);
        return;
    }

    uint32_t size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t full_image_line_size_bytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t line_size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t widthBytes = GetEffectiveLineSize(line_size_bytes, full_image_line_size_bytes, size_bytes,
                                               mRdp->texture_tile[tile].line_size_bytes);
    uint32_t width = widthBytes / 2;
    uint32_t height = widthBytes > 0 ? size_bytes / widthBytes : 0;

    // A single line of pixels should not equal the entire image (height == 1 non-withstanding)
    if (full_image_line_size_bytes == size_bytes) {
        full_image_line_size_bytes = width * 2;
    }

    uint32_t i = 0;

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t clrIdx = (y * (full_image_line_size_bytes / 2)) + (x);

            uint8_t intensity = addr[2 * clrIdx];
            uint8_t alpha = addr[2 * clrIdx + 1];
            uint8_t r = intensity;
            uint8_t g = intensity;
            uint8_t b = intensity;
            mTexUploadBuffer[4 * i + 0] = r;
            mTexUploadBuffer[4 * i + 1] = g;
            mTexUploadBuffer[4 * i + 2] = b;
            mTexUploadBuffer[4 * i + 3] = alpha;

            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureI4(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureI4: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t lineSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t widthBytes = GetEffectiveLineSize(lineSizeBytes, fullImageLineSizeBytes, sizeBytes,
                                               mRdp->texture_tile[tile].line_size_bytes);
    uint32_t width = widthBytes * 2;
    uint32_t height = widthBytes > 0 ? sizeBytes / widthBytes : 0;

    // A single line of pixels should not equal the entire image (height == 1 non-withstanding)
    if (fullImageLineSizeBytes == sizeBytes) {
        fullImageLineSizeBytes = width / 2;
    }

    uint32_t i = 0;

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t clrIdx = (y * (fullImageLineSizeBytes * 2)) + (x);

            uint8_t byte = addr[clrIdx / 2];
            uint8_t part = (byte >> (4 - (clrIdx % 2) * 4)) & 0xf;
            uint8_t intensity = part;
            uint8_t r = intensity;
            uint8_t g = intensity;
            uint8_t b = intensity;
            uint8_t a = intensity;
            mTexUploadBuffer[4 * i + 0] = SCALE_4_8(r);
            mTexUploadBuffer[4 * i + 1] = SCALE_4_8(g);
            mTexUploadBuffer[4 * i + 2] = SCALE_4_8(b);
            mTexUploadBuffer[4 * i + 3] = SCALE_4_8(a);

            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureI8(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureI8: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t lineSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    uint32_t width = GetEffectiveLineSize(lineSizeBytes, fullImageLineSizeBytes, sizeBytes,
                                          mRdp->texture_tile[tile].line_size_bytes);
    uint32_t height = width > 0 ? sizeBytes / width : 0;

    if (fullImageLineSizeBytes == sizeBytes) {
        fullImageLineSizeBytes = width;
    }

    uint32_t i = 0;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint8_t intensity = addr[y * fullImageLineSizeBytes + x];
            mTexUploadBuffer[4 * i + 0] = intensity;
            mTexUploadBuffer[4 * i + 1] = intensity;
            mTexUploadBuffer[4 * i + 2] = intensity;
            mTexUploadBuffer[4 * i + 3] = intensity;
            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureCi4(int tile, bool importReplacement) {
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureCi4: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t lineSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;
    uint32_t palIdx = mRdp->texture_tile[tile].palette; // 0-15

    const bool indexed = mImportIndexed;
    const uint8_t* palette = nullptr;

    if (!indexed) {
        if (mRdp->palettes[palIdx / 8] == nullptr) {
            SPDLOG_WARN("CI4: null palette slot {} for palIdx={}", palIdx / 8, palIdx);
            return;
        }
        palette = mRdp->palettes[palIdx / 8] + (palIdx % 8) * 16 * 2;
    }

    uint32_t baseLineSizeBytes = GetEffectiveLineSize(lineSizeBytes, fullImageLineSizeBytes, sizeBytes,
                                                      mRdp->texture_tile[tile].line_size_bytes);
    uint32_t resultLineSizeBytes = baseLineSizeBytes;

    if (metadata->h_byte_scale != 1) {
        resultLineSizeBytes *= metadata->h_byte_scale;
    }

    // CI4: 2 pixels per byte
    uint32_t width = resultLineSizeBytes * 2;
    uint32_t height = resultLineSizeBytes > 0 ? sizeBytes / resultLineSizeBytes : 0;

    // Clamp to the rendered region only when the loaded buffer is ~1.33x of it (mipmap
    // pyramid signature). Window-scrolling tiles have loaded ≈ rendered or loaded >> rendered;
    // skip both. CLAMP wrap mode always opts in.
    uint32_t tile_w = (uint32_t)((mRdp->texture_tile[tile].lrs - mRdp->texture_tile[tile].uls + 4) / 4);
    uint32_t tile_h = (uint32_t)((mRdp->texture_tile[tile].lrt - mRdp->texture_tile[tile].ult + 4) / 4);
    uint32_t loadedPixels = width * height;
    uint32_t renderedPixels = tile_w * tile_h;
    bool pyramidLike = renderedPixels > 0 && loadedPixels > renderedPixels && loadedPixels * 8 < renderedPixels * 13;
    bool clampS = (mRdp->texture_tile[tile].cms & G_TX_CLAMP) != 0;
    bool clampT = (mRdp->texture_tile[tile].cmt & G_TX_CLAMP) != 0;
    // HD replacement textures must still clamp to the rendered tile region
    bool isHd = metadata->h_byte_scale != 1 || metadata->v_pixel_scale != 1;
    if ((isHd || pyramidLike || clampS) && tile_w > 0 && tile_w < width) {
        width = tile_w;
    }
    if ((isHd || pyramidLike || clampT) && tile_h > 0 && tile_h < height) {
        height = tile_h;
    }

    if (fullImageLineSizeBytes == sizeBytes) {
        fullImageLineSizeBytes = resultLineSizeBytes;
    }

    uint32_t i = 0;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t srcPixelIdx = y * (fullImageLineSizeBytes * 2) + x;
            uint8_t byte = addr[srcPixelIdx / 2];
            uint8_t idx = (byte >> (4 - (srcPixelIdx % 2) * 4)) & 0xf;
            if (indexed) {
                // Raw nibble; the palette bank and lookup are applied in the shader
                mTexUploadBuffer[4 * i + 0] = idx;
                mTexUploadBuffer[4 * i + 1] = 0;
                mTexUploadBuffer[4 * i + 2] = 0;
                mTexUploadBuffer[4 * i + 3] = 255;
                i++;
                continue;
            }
            uint16_t col16 = (palette[idx * 2] << 8) | palette[idx * 2 + 1]; // Big endian load
            uint8_t a = col16 & 1;
            uint8_t r = col16 >> 11;
            uint8_t g = (col16 >> 6) & 0x1f;
            uint8_t b = (col16 >> 1) & 0x1f;
            mTexUploadBuffer[4 * i + 0] = SCALE_5_8(r);
            mTexUploadBuffer[4 * i + 1] = SCALE_5_8(g);
            mTexUploadBuffer[4 * i + 2] = SCALE_5_8(b);
            mTexUploadBuffer[4 * i + 3] = a ? 255 : 0;
            i++;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureCi8(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureCi8: null texture address for tile {}", tile);
        return;
    }

    uint32_t sizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t lineSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    const bool indexed = mImportIndexed;
    if (!indexed && (mRdp->palettes[0] == nullptr || mRdp->palettes[1] == nullptr)) {
        SPDLOG_WARN("CI8: null palette (pal0={}, pal1={})", static_cast<const void*>(mRdp->palettes[0]),
                    static_cast<const void*>(mRdp->palettes[1]));
        return;
    }

    for (uint32_t i = 0, j = 0; i < sizeBytes; j += fullImageLineSizeBytes - lineSizeBytes) {
        for (uint32_t k = 0; k < lineSizeBytes; i++, k++, j++) {
            uint8_t idx = addr[j];
            if (indexed) {
                // Raw index; the palette lookup is applied in the shader
                mTexUploadBuffer[4 * i + 0] = idx;
                mTexUploadBuffer[4 * i + 1] = 0;
                mTexUploadBuffer[4 * i + 2] = 0;
                mTexUploadBuffer[4 * i + 3] = 255;
                continue;
            }
            uint16_t col16 = (mRdp->palettes[idx / 128][(idx % 128) * 2] << 8) |
                             mRdp->palettes[idx / 128][(idx % 128) * 2 + 1]; // Big endian load
            uint8_t a = col16 & 1;
            uint8_t r = col16 >> 11;
            uint8_t g = (col16 >> 6) & 0x1f;
            uint8_t b = (col16 >> 1) & 0x1f;
            mTexUploadBuffer[4 * i + 0] = SCALE_5_8(r);
            mTexUploadBuffer[4 * i + 1] = SCALE_5_8(g);
            mTexUploadBuffer[4 * i + 2] = SCALE_5_8(b);
            mTexUploadBuffer[4 * i + 3] = a ? 255 : 0;
        }
    }

    uint32_t baseLineSizeBytes = GetEffectiveLineSize(lineSizeBytes, fullImageLineSizeBytes, sizeBytes,
                                                      mRdp->texture_tile[tile].line_size_bytes);
    uint32_t resultLineSizeBytes = baseLineSizeBytes;
    if (metadata->h_byte_scale != 1) {
        resultLineSizeBytes *= metadata->h_byte_scale;
    }

    uint32_t width = resultLineSizeBytes;
    uint32_t height = resultLineSizeBytes > 0 ? sizeBytes / resultLineSizeBytes : 0;

    // Clamp to the rendered region only when the loaded buffer is ~1.33x of it (mipmap
    // pyramid signature). Window-scrolling tiles have loaded ≈ rendered or loaded >> rendered;
    // skip both. CLAMP wrap mode always opts in.
    uint32_t tile_w = (uint32_t)((mRdp->texture_tile[tile].lrs - mRdp->texture_tile[tile].uls + 4) / 4);
    uint32_t tile_h = (uint32_t)((mRdp->texture_tile[tile].lrt - mRdp->texture_tile[tile].ult + 4) / 4);
    uint32_t loadedPixels = width * height;
    uint32_t renderedPixels = tile_w * tile_h;
    bool pyramidLike = renderedPixels > 0 && loadedPixels > renderedPixels && loadedPixels * 8 < renderedPixels * 13;
    bool clampS = (mRdp->texture_tile[tile].cms & G_TX_CLAMP) != 0;
    bool clampT = (mRdp->texture_tile[tile].cmt & G_TX_CLAMP) != 0;
    // HD replacement textures must still clamp to the rendered tile region
    bool isHd = metadata->h_byte_scale != 1 || metadata->v_pixel_scale != 1;
    if ((isHd || pyramidLike || clampS) && tile_w > 0 && tile_w < width) {
        width = tile_w;
    }
    if ((isHd || pyramidLike || clampT) && tile_h > 0 && tile_h < height) {
        height = tile_h;
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::ImportTextureImg(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureImg: null texture address for tile {}", tile);
        return;
    }

    uint16_t width = metadata->width;
    uint16_t height = metadata->height;
    UploadBaseTexture(addr, width, height);
}

void Interpreter::ImportTextureRaw(int tile, bool importReplacement) {
    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* addr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr;

    if (addr == nullptr) {
        SPDLOG_ERROR("ImportTextureRaw: null texture address for tile {}", tile);
        return;
    }

    uint16_t width = metadata->width;
    uint16_t height = metadata->height;
    Fast::TextureType type = metadata->type;
    std::shared_ptr<Fast::Texture> resource = metadata->resource;

    // if texture type is CI4 or CI8 we need to apply tlut to it
    switch (type) {
        case Fast::TextureType::Palette4bpp:
            ImportTextureCi4(tile, importReplacement);
            return;
        case Fast::TextureType::Palette8bpp:
            ImportTextureCi8(tile, importReplacement);
            return;
        default:
            break;
    }

    uint32_t numLoadedBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
    uint32_t numOriginallyLoadedBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].orig_size_bytes;

    uint32_t resultOrigLineSize = mRdp->texture_tile[tile].line_size_bytes;
    switch (mRdp->texture_tile[tile].siz) {
        case G_IM_SIZ_32b:
            resultOrigLineSize *= 2;
            break;
    }
    uint32_t resultOrigHeight = numOriginallyLoadedBytes / resultOrigLineSize;
    uint32_t resultNewLineSize = resultOrigLineSize * metadata->h_byte_scale;
    uint32_t resultNewHeight = resultOrigHeight * metadata->v_pixel_scale;

    if (resultNewLineSize == 4 * width && resultNewHeight == height) {
        // Can use the texture directly since it has the correct dimensions
        UploadBaseTexture(addr, width, height);
        return;
    }

    uint32_t fullImageLineSizeBytes =
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
    uint32_t line_size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;

    // Get the resource's true image size
    uint32_t resourceImageSizeBytes = resource->ImageDataSize;
    uint32_t safeFullImageLineSizeBytes = fullImageLineSizeBytes;
    uint32_t safeLineSizeBytes = line_size_bytes;
    uint32_t safeLoadedBytes = numLoadedBytes;

    // Sometimes the texture load commands will specify a size larger than the authentic texture
    // Normally the OOB info is read as garbage, but will cause a crash on some platforms
    // Restrict the bytes to a safe amount
    if (numLoadedBytes > resourceImageSizeBytes) {
        safeLoadedBytes = resourceImageSizeBytes;
        safeLineSizeBytes = resourceImageSizeBytes;
        safeFullImageLineSizeBytes = resourceImageSizeBytes;
    }

    // Safely only copy the amount of bytes the resource can allow
    for (uint32_t i = 0, j = 0; i < safeLoadedBytes; i += safeLineSizeBytes, j += safeFullImageLineSizeBytes) {
        memcpy(mTexUploadBuffer + i, addr + j, safeLineSizeBytes);
    }

    // Set the remaining bytes to load as 0
    if (numLoadedBytes > resourceImageSizeBytes) {
        memset(mTexUploadBuffer + resourceImageSizeBytes, 0, numLoadedBytes - resourceImageSizeBytes);
    }

    UploadBaseTexture(mTexUploadBuffer, resultNewLineSize / 4, resultNewHeight);
}

const RDP::TmemLoadEntry* Interpreter::FindTmemLoad(uint16_t tmemWord) const {
    // Scan newest-first so overlapping loads resolve to the most recent one
    for (size_t k = 0; k < RDP::TMEM_JOURNAL_SIZE; k++) {
        size_t idx = (mRdp->tmem_load_head + RDP::TMEM_JOURNAL_SIZE - 1 - k) % RDP::TMEM_JOURNAL_SIZE;
        const RDP::TmemLoadEntry& entry = mRdp->tmem_loads[idx];
        if (entry.dram_addr != nullptr && tmemWord >= entry.tmem_word &&
            tmemWord < (uint32_t)entry.tmem_word + entry.size_words) {
            return &entry;
        }
    }
    return nullptr;
}

static uint32_t TileWidthPx(const RDP* rdp, uint32_t tile) {
    return (uint32_t)(int32_t)((rdp->texture_tile[tile].lrs - rdp->texture_tile[tile].uls + 4) / 4);
}

static uint32_t TileHeightPx(const RDP* rdp, uint32_t tile) {
    return (uint32_t)(int32_t)((rdp->texture_tile[tile].lrt - rdp->texture_tile[tile].ult + 4) / 4);
}

// Detect a usable mip pyramid starting at baseTile. Returns the number of extra
// levels beyond the base that can be decoded and uploaded (0 = no mipmapping).
uint8_t Interpreter::DetectMipChain(uint32_t baseTile) const {
    // G_TL_LOD lives in the HIGH othermode word (G_MDSFT_TEXTLOD == 16, set via
    // G_SETOTHERMODE_H). Reading other_mode_l here would test a blender mux bit.
    if ((mRdp->other_mode_h & G_TL_LOD) == 0) {
        return 0;
    }
    if ((mRdp->other_mode_h & (3U << G_MDSFT_CYCLETYPE)) != G_CYC_2CYCLE) {
        return 0;
    }
    if (mRsp->texture_level == 0 || baseTile >= 8) {
        return 0;
    }

    const auto& base = mRdp->texture_tile[baseTile];
    const auto& loaded = mRdp->loaded_texture[base.tmem_index];
    // Raw/IMG-flagged and scaled (HD replacement) textures don't follow N64 TMEM
    // layout, so mip levels can't be located by TMEM offsets.
    if ((loaded.tex_flags & (TEX_FLAG_LOAD_AS_RAW | TEX_FLAG_LOAD_AS_IMG)) != 0) {
        return 0;
    }
    if (loaded.raw_tex_metadata.h_byte_scale != 1 || loaded.raw_tex_metadata.v_pixel_scale != 1) {
        return 0;
    }

    const uint32_t baseW = TileWidthPx(mRdp, baseTile);
    const uint32_t baseH = TileHeightPx(mRdp, baseTile);
    if (baseW == 0 || baseH == 0) {
        return 0;
    }

    const RDP::TmemLoadEntry* baseEntry = FindTmemLoad(base.tmem);
    if (baseEntry == nullptr) {
        return 0;
    }

    // Upper mip tiles often have stale/unset size registers (the RDP derives
    // their coordinates by shifting), so dimensions are derived by halving the
    // base tile; the tile's line stride and the TMEM journal validate the chain.
    uint8_t levels = 0;
    uint32_t prevLine = base.line_size_bytes;
    uint32_t w = baseW;
    uint32_t h = baseH;
    uint16_t prevTmem = base.tmem;
    for (uint32_t l = 1; l <= mRsp->texture_level && baseTile + l < 8; l++) {
        const auto& t = mRdp->texture_tile[baseTile + l];
        if (t.fmt != base.fmt || t.siz != base.siz || t.line_size_bytes == 0) {
            break;
        }
        // Real pyramids place each level at a strictly higher TMEM address.
        // Multi-tile effects (e.g. Paper Mario's sprite shading) alias the SAME
        // data with a second tile at the same address / different palette —
        // those are two independent texels, not mip levels.
        if (t.tmem <= prevTmem) {
            break;
        }
        if (base.fmt == G_IM_FMT_CI && t.palette != base.palette) {
            break;
        }
        // A real mip level's line is at most half the previous one (min one
        // 64-bit word); equal-size tiles are separate textures, not a pyramid.
        if (t.line_size_bytes > std::max(prevLine / 2, 8u)) {
            break;
        }
        w = std::max(w >> 1, 1u);
        h = std::max(h >> 1, 1u);
        const RDP::TmemLoadEntry* entry = FindTmemLoad(t.tmem);
        if (entry == nullptr || !entry->linear) {
            break;
        }
        // A genuine pyramid lives in one DRAM raster: every level's data must
        // sit shortly after the base level's. This rejects stale tile state
        // (e.g. a leftover LOD tile pointing at some other texture's load).
        const uint8_t* levelAddr = entry->dram_addr + ((uint32_t)t.tmem - entry->tmem_word) * 8;
        if (levelAddr < baseEntry->dram_addr || levelAddr > baseEntry->dram_addr + 8192) {
            break;
        }
        // The level's data must fit inside the recorded load
        uint32_t strideBytes = t.line_size_bytes * (t.siz == G_IM_SIZ_32b ? 2u : 1u);
        uint32_t offsetBytes = ((uint32_t)t.tmem - entry->tmem_word) * 8;
        if (offsetBytes + strideBytes * h > (uint32_t)entry->size_words * 8) {
            break;
        }
        levels++;
        prevLine = t.line_size_bytes;
        prevTmem = t.tmem;
    }
    return levels;
}

// Decode one tile-shaped block of N64 texel data into RGBA32. Rows are
// strideBytes apart in src (TMEM line stride; LoadBlock data is packed at the
// same stride). Returns false for unsupported formats.
static bool DecodeTileToRgba32(uint8_t fmt, uint8_t siz, const uint8_t* src, uint32_t strideBytes, uint32_t width,
                               uint32_t height, const uint8_t* const palettes[2], uint8_t paletteIndex, uint8_t* dst) {
    uint32_t i = 0;
    if (fmt == G_IM_FMT_RGBA && siz == G_IM_SIZ_16b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint16_t col16 = (row[2 * x] << 8) | row[2 * x + 1];
                dst[4 * i + 0] = SCALE_5_8(col16 >> 11);
                dst[4 * i + 1] = SCALE_5_8((col16 >> 6) & 0x1f);
                dst[4 * i + 2] = SCALE_5_8((col16 >> 1) & 0x1f);
                dst[4 * i + 3] = (col16 & 1) ? 255 : 0;
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_RGBA && siz == G_IM_SIZ_32b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                dst[4 * i + 0] = row[4 * x + 0];
                dst[4 * i + 1] = row[4 * x + 1];
                dst[4 * i + 2] = row[4 * x + 2];
                dst[4 * i + 3] = row[4 * x + 3];
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_IA && siz == G_IM_SIZ_4b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint8_t part = (row[x / 2] >> (4 - (x % 2) * 4)) & 0xf;
                uint8_t intensity = SCALE_3_8(part >> 1);
                dst[4 * i + 0] = intensity;
                dst[4 * i + 1] = intensity;
                dst[4 * i + 2] = intensity;
                dst[4 * i + 3] = (part & 1) ? 255 : 0;
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_IA && siz == G_IM_SIZ_8b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint8_t intensity = SCALE_4_8(row[x] >> 4);
                dst[4 * i + 0] = intensity;
                dst[4 * i + 1] = intensity;
                dst[4 * i + 2] = intensity;
                dst[4 * i + 3] = SCALE_4_8(row[x] & 0xf);
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_IA && siz == G_IM_SIZ_16b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                dst[4 * i + 0] = row[2 * x];
                dst[4 * i + 1] = row[2 * x];
                dst[4 * i + 2] = row[2 * x];
                dst[4 * i + 3] = row[2 * x + 1];
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_I && siz == G_IM_SIZ_4b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint8_t intensity = SCALE_4_8((row[x / 2] >> (4 - (x % 2) * 4)) & 0xf);
                dst[4 * i + 0] = intensity;
                dst[4 * i + 1] = intensity;
                dst[4 * i + 2] = intensity;
                dst[4 * i + 3] = intensity;
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_I && siz == G_IM_SIZ_8b) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint8_t intensity = row[x];
                dst[4 * i + 0] = intensity;
                dst[4 * i + 1] = intensity;
                dst[4 * i + 2] = intensity;
                dst[4 * i + 3] = intensity;
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_CI && siz == G_IM_SIZ_4b) {
        const uint8_t* palette = palettes[paletteIndex / 8];
        if (palette == nullptr) {
            return false;
        }
        palette += (paletteIndex % 8) * 16 * 2;
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint8_t idx = (row[x / 2] >> (4 - (x % 2) * 4)) & 0xf;
                uint16_t col16 = (palette[idx * 2] << 8) | palette[idx * 2 + 1];
                dst[4 * i + 0] = SCALE_5_8(col16 >> 11);
                dst[4 * i + 1] = SCALE_5_8((col16 >> 6) & 0x1f);
                dst[4 * i + 2] = SCALE_5_8((col16 >> 1) & 0x1f);
                dst[4 * i + 3] = (col16 & 1) ? 255 : 0;
            }
        }
        return true;
    }
    if (fmt == G_IM_FMT_CI && siz == G_IM_SIZ_8b) {
        if (palettes[0] == nullptr || palettes[1] == nullptr) {
            return false;
        }
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* row = src + y * strideBytes;
            for (uint32_t x = 0; x < width; x++, i++) {
                uint8_t idx = row[x];
                const uint8_t* pal = palettes[idx / 128];
                uint16_t col16 = (pal[(idx % 128) * 2] << 8) | pal[(idx % 128) * 2 + 1];
                dst[4 * i + 0] = SCALE_5_8(col16 >> 11);
                dst[4 * i + 1] = SCALE_5_8((col16 >> 6) & 0x1f);
                dst[4 * i + 2] = SCALE_5_8((col16 >> 1) & 0x1f);
                dst[4 * i + 3] = (col16 & 1) ? 255 : 0;
            }
        }
        return true;
    }
    return false;
}

// Rescale a level's alpha so the same fraction of texels passes a 0.5 alpha test as
// the base. Keeps box-averaged 1-bit cutouts from fading to a translucent edge halo.
static void ScaleAlphaToCoverage(uint8_t* buf, size_t count, float targetCoverage) {
    uint32_t hist[256] = { 0 };
    for (size_t i = 0; i < count; i++) {
        hist[buf[i * 4 + 3]]++;
    }
    size_t target = (size_t)(targetCoverage * (float)count + 0.5f);
    if (target == 0) {
        return;
    }
    // Highest alpha threshold at which at least `target` texels still pass.
    size_t acc = 0;
    int at = 0;
    for (int a = 255; a >= 1; a--) {
        acc += hist[a];
        if (acc >= target) {
            at = a;
            break;
        }
    }
    if (at <= 0) {
        return;
    }
    // Map that threshold to 0.5 (128) so coverage is preserved after the test.
    float scale = 128.0f / (float)at;
    for (size_t i = 0; i < count; i++) {
        int v = (int)((float)buf[i * 4 + 3] * scale + 0.5f);
        buf[i * 4 + 3] = (uint8_t)(v > 255 ? 255 : v);
    }
}

static void DownsampleRgbaPixel(const uint8_t* p00, const uint8_t* p01, const uint8_t* p10,
                                const uint8_t* p11, uint8_t* d) {
    uint32_t aSum = (uint32_t)p00[3] + p01[3] + p10[3] + p11[3];
    d[3] = (uint8_t)((aSum + 2) >> 2);
    if (aSum == 0) {
        // Fully transparent block: color is invisible, keep a plain average.
        for (int c = 0; c < 3; c++) {
            d[c] = (uint8_t)((p00[c] + p01[c] + p10[c] + p11[c] + 2) >> 2);
        }
    } else {
        for (int c = 0; c < 3; c++) {
            uint32_t w = (uint32_t)p00[c] * p00[3] + (uint32_t)p01[c] * p01[3] +
                         (uint32_t)p10[c] * p10[3] + (uint32_t)p11[c] * p11[3];
            d[c] = (uint8_t)((w + aSum / 2) / aSum);
        }
    }
}

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(__aarch64__)
static bool DownsampleEqualAlpha4(const uint8_t* top, const uint8_t* bottom, uint8_t* dst) {
    const auto t0 = vreinterpretq_u32_u8(vld1q_u8(top));
    const auto t1 = vreinterpretq_u32_u8(vld1q_u8(top + 16));
    const auto b0 = vreinterpretq_u32_u8(vld1q_u8(bottom));
    const auto b1 = vreinterpretq_u32_u8(vld1q_u8(bottom + 16));
    const auto p00 = vuzp1q_u32(t0, t1);
    const auto p01 = vuzp2q_u32(t0, t1);
    const auto p10 = vuzp1q_u32(b0, b1);
    const auto p11 = vuzp2q_u32(b0, b1);

    // Each lane is one box. Its RGB weighting cancels when all four alpha bytes match.
    const auto diff = vorrq_u32(veorq_u32(p00, p01), vorrq_u32(veorq_u32(p00, p10), veorq_u32(p00, p11)));
    if (vmaxvq_u32(vshrq_n_u32(diff, 24)) != 0) {
        return false;
    }

    const auto a = vreinterpretq_u8_u32(p00);
    const auto b = vreinterpretq_u8_u32(p01);
    const auto c = vreinterpretq_u8_u32(p10);
    const auto d = vreinterpretq_u8_u32(p11);
    const auto lo = vaddq_u16(vaddl_u8(vget_low_u8(a), vget_low_u8(b)), vaddl_u8(vget_low_u8(c), vget_low_u8(d)));
    const auto hi = vaddq_u16(vaddl_high_u8(a, b), vaddl_high_u8(c, d));
    vst1q_u8(dst, vcombine_u8(vrshrn_n_u16(lo, 2), vrshrn_n_u16(hi, 2)));
    return true;
}
#endif

// Box-filter downsample an RGBA32 image to half size (min 1px). RGB is weighted by
// alpha so transparent texels don't bleed color into the edge; edges clamp on odd sizes.
void Interpreter::BoxDownsampleRgba32(const uint8_t* src, uint32_t srcW, uint32_t srcH, uint8_t* dst) {
    const uint32_t dstW = std::max(1u, srcW >> 1);
    const uint32_t dstH = std::max(1u, srcH >> 1);
    for (uint32_t y = 0; y < dstH; y++) {
        const uint32_t sy0 = y * 2;
        const uint32_t sy1 = std::min(sy0 + 1, srcH - 1);
        const uint8_t* top = src + sy0 * srcW * 4;
        const uint8_t* bottom = src + sy1 * srcW * 4;
        uint8_t* out = dst + y * dstW * 4;
        uint32_t x = 0;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(__aarch64__)
        for (; x + 4 <= dstW; x += 4) {
            if (DownsampleEqualAlpha4(top + x * 8, bottom + x * 8, out + x * 4)) {
                continue;
            }
            for (uint32_t pixel = x; pixel < x + 4; pixel++) {
                const uint32_t offset = pixel * 8;
                DownsampleRgbaPixel(top + offset, top + offset + 4, bottom + offset, bottom + offset + 4,
                                    out + pixel * 4);
            }
        }
#endif
        for (; x < dstW; x++) {
            const uint32_t offset = x * 8;
            const uint32_t next = std::min(x * 2 + 1, srcW - 1) * 4;
            DownsampleRgbaPixel(top + offset, top + next, bottom + offset, bottom + next, out + x * 4);
        }
    }
}

void Interpreter::UploadBaseTexture(const uint8_t* rgba32Buf, uint32_t width, uint32_t height) {
    if (mCurrentMipExtraLevels > 0) {
        mRapi->UploadTextureMip(rgba32Buf, width, height, 0, mCurrentMipExtraLevels + 1u);
        return;
    }

    // Palette-indexed textures store raw palette indices (not color) in the red
    // channel; averaging indices is meaningless, so they stay single-level.
    // Non-HD (original low-res N64) textures also stay single-level: auto mips are
    // only worthwhile for upscaled HD replacements.
    if (!mImportIsHd || mImportIndexed || width <= 1 || height <= 1) {
        mRapi->UploadTexture(rgba32Buf, width, height);
        return;
    }

    constexpr uint32_t MIN_MIP_SIZE = 16;
    uint32_t maxDim = std::max(width, height);
    uint32_t totalLevels = 1;
    while ((maxDim >> totalLevels) >= MIN_MIP_SIZE) {
        totalLevels++;
    }

    if (totalLevels <= 1) {
        mRapi->UploadTexture(rgba32Buf, width, height);
        return;
    }

    // Tell the backend these levels are auto-generated, so its sampler uses
    // trilinear + anisotropic filtering (native N64 mips keep nearest LOD).
    mRapi->SetNextTextureAutoMipmap(true);
    mRapi->UploadTextureMip(rgba32Buf, width, height, 0, totalLevels);
    mRapi->SetNextTextureAutoMipmap(false);

    // Debug: tint each generated level a distinct color so mip selection is
    // visible in-game (distant surfaces change color as lower levels are picked).
    const bool mipDebug = mConsoleVariable->GetInteger("gMipDebug", 0) != 0;
    static const uint8_t kMipDebugColors[][3] = {
        { 255, 0, 0 },   { 0, 255, 0 },   { 0, 128, 255 }, { 255, 255, 0 },
        { 255, 0, 255 }, { 0, 255, 255 }, { 255, 255, 255 },
    };

    // Measure the base image's alpha-test coverage. Only textures with a real
    // alpha edge (some opaque, some transparent texels) need coverage
    // preservation; fully opaque/transparent ones are left untouched.
    const size_t baseTexels = (size_t)width * height;
    size_t baseOpaque = 0;
    {
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceSpan traceCoverage("tex_alpha_begin", "tex_alpha_end", width, height);
#endif
        for (size_t p = 0; p < baseTexels; p++) {
            if (rgba32Buf[p * 4 + 3] >= 128) {
                baseOpaque++;
            }
        }
    }
    const bool preserveCoverage = baseOpaque > 0 && baseOpaque < baseTexels;
    const float baseCoverage = (float)baseOpaque / (float)baseTexels;

    // Ping-pong between the two scratch buffers so each level's source (the
    // previous level) stays valid while the next is written.
    const uint8_t* srcBuf = rgba32Buf;
    uint32_t srcW = width;
    uint32_t srcH = height;
    for (uint32_t level = 1; level < totalLevels; level++) {
        uint32_t dstW = std::max(1u, srcW >> 1);
        uint32_t dstH = std::max(1u, srcH >> 1);
        std::vector<uint8_t>& dst = mMipScratch[level & 1];
        dst.resize((size_t)dstW * dstH * 4);
        {
#ifdef GHOSTSHIP_SWITCH_TRACE
            SwitchTraceSpan traceFilter("tex_filter_begin", "tex_filter_end", dstW, dstH);
#endif
            BoxDownsampleRgba32(srcBuf, srcW, srcH, dst.data());
        }
        if (preserveCoverage) {
#ifdef GHOSTSHIP_SWITCH_TRACE
            SwitchTraceSpan traceCoverage("tex_alpha_begin", "tex_alpha_end", dstW, dstH);
#endif
            ScaleAlphaToCoverage(dst.data(), (size_t)dstW * dstH, baseCoverage);
        }
        if (mipDebug) {
            // Tint RGB to this level's color, keep the box-filtered alpha so
            // cutout shapes stay intact.
            const uint8_t* color = kMipDebugColors[(level - 1) % 7];
            for (size_t p = 0; p < (size_t)dstW * dstH; p++) {
                dst[p * 4 + 0] = color[0];
                dst[p * 4 + 1] = color[1];
                dst[p * 4 + 2] = color[2];
            }
        }
        mRapi->UploadTextureMip(dst.data(), dstW, dstH, level, totalLevels);
        srcBuf = dst.data();
        srcW = dstW;
        srcH = dstH;
    }
}

// Decode and upload mip levels 1..N of the pyramid rooted at baseTile.
// DetectMipChain has already validated the tile descriptors and TMEM journal.
void Interpreter::UploadMipChain(uint32_t baseTile) {
    uint32_t totalLevels = mCurrentMipExtraLevels + 1u;
    uint32_t width = TileWidthPx(mRdp, baseTile);
    uint32_t height = TileHeightPx(mRdp, baseTile);
    // Upper mip tiles often carry a stale/unset palette field (games only set it
    // on the render tile); all levels of a pyramid share the base tile's bank.
    const uint8_t basePalette = mRdp->texture_tile[baseTile].palette;
    for (uint32_t l = 1; l <= mCurrentMipExtraLevels; l++) {
        uint32_t tile = baseTile + l;
        const auto& t = mRdp->texture_tile[tile];
        const RDP::TmemLoadEntry* entry = FindTmemLoad(t.tmem);
        if (entry == nullptr || !entry->linear) {
            return;
        }
        const uint8_t* src = entry->dram_addr + ((uint32_t)t.tmem - entry->tmem_word) * 8;
        // Dimensions derived by halving the base (upper tile size registers are
        // unreliable); stride comes from the tile's own line setting.
        width = std::max(width >> 1, 1u);
        height = std::max(height >> 1, 1u);
        uint32_t strideBytes = t.line_size_bytes;
        if (t.siz == G_IM_SIZ_32b) {
            // RGBA32 tiles store the TMEM-interleaved stride (half of the DRAM stride)
            strideBytes *= 2;
        }
        if (width == 0 || height == 0 || strideBytes == 0) {
            return;
        }
        if (!DecodeTileToRgba32(t.fmt, t.siz, src, strideBytes, width, height, mRdp->palettes, basePalette,
                                mTexUploadBuffer)) {
            return;
        }
        mRapi->UploadTextureMip(mTexUploadBuffer, width, height, l, totalLevels);
    }
}

void Interpreter::ImportTexture(int i, int tile, bool importReplacement) {
    uint8_t fmt = mRdp->texture_tile[tile].fmt;
    uint8_t siz = mRdp->texture_tile[tile].siz;
    uint32_t texFlags = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].tex_flags;
    uint32_t tmemIdex = mRdp->texture_tile[tile].tmem_index;
    uint8_t paletteIndex = mRdp->texture_tile[tile].palette;
    uint32_t origSizeBytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].orig_size_bytes;

    const RawTexMetadata* metadata = &mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata;
    const uint8_t* origAddr =
        importReplacement && (metadata->resource != nullptr)
            ? mMaskedTextures.find(GetBaseTexturePath(metadata->resource->GetInitData()->Path))->second.replacementData
            : mRdp->loaded_texture[tmemIdex].addr;

    // Only HD (upscaled) textures get auto-generated mipmaps; original low-res
    // N64 textures upload single-level. UploadBaseTexture reads this flag.
    mImportIsHd = metadata->h_byte_scale != 1 || metadata->v_pixel_scale != 1;

    // Check if this texture address is a registered GPU framebuffer mirror.
    // If so, bind the GPU FB directly — full resolution, no CPU readback needed.
    if (origAddr != nullptr && !importReplacement) {
        auto fbIt = mFbTextures.find((uintptr_t)origAddr);
        if (fbIt != mFbTextures.end()) {
            Flush();
            mRapi->SelectTextureFb(fbIt->second, i);
            mRdp->textures_changed[i] = false;
            return;
        }
    }

    if (origAddr == nullptr) {
        // Try the other TMEM slot -- some multi-tile setups only load one slot
        // and expect both tiles to reference it.
        uint32_t otherTmem = tmemIdex ^ 1;
        origAddr = mRdp->loaded_texture[otherTmem].addr;
        if (origAddr == nullptr) {
            SPDLOG_WARN("ImportTexture: null texture address for tile {} (both TMEM slots empty)", tile);
            return;
        }
        SPDLOG_WARN("ImportTexture: tile {} TMEM slot {} empty, falling back to slot {}", tile, tmemIdex, otherTmem);
        tmemIdex = otherTmem;
        origSizeBytes = mRdp->loaded_texture[otherTmem].orig_size_bytes;
        texFlags = mRdp->loaded_texture[otherTmem].tex_flags;
    }

    // Use palette_dram_addr (the original DRAM source) instead of palettes[]
    // (which always points to the staging buffer) so the same texture drawn
    // with different palettes gets distinct cache entries.
    TextureCacheKey key;
    if (fmt == G_IM_FMT_CI) {
        if (siz == G_IM_SIZ_4b) {
            uint8_t palSlot = paletteIndex / 8;
            key = { origAddr,
                    { palSlot == 0 ? mRdp->palette_dram_addr[0] : nullptr,
                      palSlot == 1 ? mRdp->palette_dram_addr[1] : nullptr },
                    fmt,
                    siz,
                    paletteIndex,
                    origSizeBytes };
        } else {
            // CI8 uses both palette halves
            key = { origAddr,     { mRdp->palette_dram_addr[0], mRdp->palette_dram_addr[1] }, fmt, siz, paletteIndex,
                    origSizeBytes };
        }
    } else {
        key = { origAddr, {}, fmt, siz, paletteIndex, origSizeBytes };
    }
    key.mip_levels = mCurrentMipExtraLevels;
    if (mImportIndexed) {
        // Index textures don't depend on palette contents: the palette lookup
        // happens in the shader, so TLUT swaps reuse the same cache entry.
        key.palette_addrs[0] = nullptr;
        key.palette_addrs[1] = nullptr;
        key.palette_index = 0;
        key.indexed = 1;
    }

    if (importReplacement && mAllowReplacementDefer && mReplacementUploadBudget > 0 &&
        mFrameReplacementUploads >= mReplacementUploadBudget &&
        mTextureCache.map.find(key) == mTextureCache.map.end()) {
        mDeferredReplacementUpload = true;
        return;
    }

    if (TextureCacheLookup(i, key)) {
        return;
    }

    struct MissTimer {
        SpikeStats& stats;
        const RawTexMetadata* metadata;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~MissTimer() {
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            stats.textures++;
            stats.textureMs += ms;
            if (ms > stats.slowestTextureMs) {
                stats.slowestTextureMs = ms;
                stats.slowestTexture = metadata->resource != nullptr ? metadata->resource->GetInitData()->Path : "";
            }
        }
    } missTimer{ mSpikeStats, metadata };
#ifdef GHOSTSHIP_SWITCH_TRACE
    SwitchTraceSpan traceMiss("tex_miss_begin", "tex_miss_end", mImportIsHd, importReplacement);
#endif

    // Past the lookup on a miss means this replacement will upload now — count it
    // against this frame's budget so further first-time replacements are deferred.
    if (importReplacement) {
        mFrameReplacementUploads++;
        mReplacementUploadedThisCall = true;
    }

    // Guard against zero-sized textures that would cause divide-by-zero
    // or GPU API errors in UploadTexture.
    if (mRdp->texture_tile[tile].line_size_bytes == 0 || mRdp->loaded_texture[tmemIdex].size_bytes == 0 ||
        origAddr == nullptr) {
        return;
    }

    if ((texFlags & TEX_FLAG_LOAD_AS_IMG) != 0) {
        ImportTextureImg(tile, importReplacement);
        return;
    }

    // if load as raw is set then we load_raw();
    if ((texFlags & TEX_FLAG_LOAD_AS_RAW) != 0) {
        ImportTextureRaw(tile, importReplacement);
        return;
    }

    switch (fmt) {
        case G_IM_FMT_RGBA:
            if (siz == G_IM_SIZ_16b) {
                ImportTextureRgba16(tile, importReplacement);
            } else if (siz == G_IM_SIZ_32b) {
                ImportTextureRgba32(tile, importReplacement);
            } else {
                SPDLOG_ERROR("RGBA Texture that isn't 16 or 32 bit. Size = {}", siz);
                // OTRTODO: Sometimes, seemingly randomly, we end up here. Could be a bad dlist, could be
                // something F3D does not have supported. Further investigation is needed.
            }
            break;
        case G_IM_FMT_IA:
            if (siz == G_IM_SIZ_4b) {
                ImportTextureIA4(tile, importReplacement);
            } else if (siz == G_IM_SIZ_8b) {
                ImportTextureIA8(tile, importReplacement);
            } else if (siz == G_IM_SIZ_16b) {
                ImportTextureIA16(tile, importReplacement);
            } else {
                SPDLOG_ERROR("IA Texture that isn't 4, 8, or 16 bit. Size = {}", siz);
                ;
            }
            break;
        case G_IM_FMT_CI:
            if (siz == G_IM_SIZ_4b) {
                ImportTextureCi4(tile, importReplacement);
            } else if (siz == G_IM_SIZ_8b) {
                ImportTextureCi8(tile, importReplacement);
            } else if (siz == G_IM_SIZ_16b) {
                // CI+16b is hardware-invalid on N64. The tile's fmt is likely
                // stale from a prior draw. Decode as RGBA16 instead.
                ImportTextureRgba16(tile, importReplacement);
            } else if (siz == G_IM_SIZ_32b) {
                ImportTextureRgba32(tile, importReplacement);
            } else {
                SPDLOG_ERROR("CI Texture with unexpected size = {}", siz);
            }
            break;
        case G_IM_FMT_I:
            if (siz == G_IM_SIZ_4b) {
                ImportTextureI4(tile, importReplacement);
            } else if (siz == G_IM_SIZ_8b) {
                ImportTextureI8(tile, importReplacement);
            } else {
                SPDLOG_ERROR("I Texture that isn't 4 or 8 bit. Size = {}", siz);
            }
            break;
        case G_IM_FMT_YUV:
            SPDLOG_ERROR("YUV Textures not supported");
            break;
        default:
            SPDLOG_ERROR("Invalid texture format. Fmt = {}", fmt);
            break;
    }

    if (mCurrentMipExtraLevels > 0) {
        UploadMipChain(tile);
    }
}

void Interpreter::ImportTextureMask(int i, int tile) {
    uint32_t tmemIndex = mRdp->texture_tile[tile].tmem_index;
    RawTexMetadata metadata = mRdp->loaded_texture[tmemIndex].raw_tex_metadata;

    if (metadata.resource == nullptr) {
        return;
    }

    auto maskIter = mMaskedTextures.find(GetBaseTexturePath(metadata.resource->GetInitData()->Path));
    if (maskIter == mMaskedTextures.end()) {
        return;
    }

    const uint8_t* orig_addr = maskIter->second.mask;

    if (orig_addr == nullptr) {
        return;
    }

    TextureCacheKey key = { orig_addr, {}, 0, 0, 0, 0 };

    if (TextureCacheLookup(i, key)) {
        return;
    }

    uint32_t width = mRdp->texture_tile[tile].line_size_bytes;
    uint32_t height = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].orig_size_bytes /
                      mRdp->texture_tile[tile].line_size_bytes;
    switch (mRdp->texture_tile[tile].siz) {
        case G_IM_SIZ_4b:
            width *= 2;
            break;
        case G_IM_SIZ_8b:
        default:
            break;
        case G_IM_SIZ_16b:
            width /= 2;
            break;
        case G_IM_SIZ_32b:
            width /= 4;
            break;
    }

    for (uint32_t texIndex = 0; texIndex < width * height; texIndex++) {
        uint8_t masked = orig_addr[texIndex];
        if (masked) {
            mTexUploadBuffer[4 * texIndex + 0] = 0;
            mTexUploadBuffer[4 * texIndex + 1] = 0;
            mTexUploadBuffer[4 * texIndex + 2] = 0;
            mTexUploadBuffer[4 * texIndex + 3] = 0xFF;
        } else {
            mTexUploadBuffer[4 * texIndex + 0] = 0;
            mTexUploadBuffer[4 * texIndex + 1] = 0;
            mTexUploadBuffer[4 * texIndex + 2] = 0;
            mTexUploadBuffer[4 * texIndex + 3] = 0;
        }
    }

    UploadBaseTexture(mTexUploadBuffer, width, height);
}

void Interpreter::NormalizeVector(float v[3]) {
    float s = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    v[0] /= s;
    v[1] /= s;
    v[2] /= s;
}

void Interpreter::TransposedMatrixMul(float res[3], const float a[3], const float b[4][4]) {
    res[0] = a[0] * b[0][0] + a[1] * b[0][1] + a[2] * b[0][2];
    res[1] = a[0] * b[1][0] + a[1] * b[1][1] + a[2] * b[1][2];
    res[2] = a[0] * b[2][0] + a[1] * b[2][1] + a[2] * b[2][2];
}

void Interpreter::MatrixMul(float res[4][4], const float a[4][4], const float b[4][4]) {
    float tmp[4][4];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            tmp[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
        }
    }
    memcpy(res, tmp, sizeof(tmp));
}

void Interpreter::CalculateNormalDir(const F3DLight_t* light, float coeffs[3]) {
    float light_dir[3] = { light->dir[0] / 127.0f, light->dir[1] / 127.0f, light->dir[2] / 127.0f };

    Interpreter::TransposedMatrixMul(coeffs, light_dir,
                                     mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1]);
    Interpreter::NormalizeVector(coeffs);
}

void Interpreter::GfxSpMatrix(uint8_t parameters, const int32_t* addr) {
    float matrix[4][4];

    const MtxF* replacement = nullptr;
    if (mCurMtxReplacements != nullptr) {
        if (auto it = mCurMtxReplacements->find((Mtx*)addr); it != mCurMtxReplacements->end()) {
            replacement = &it->second;
        }
    }

    if (replacement != nullptr) {
#ifndef GBI_FLOATS
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 4; j++) {
                float v = replacement->mf[i][j];
                int as_int = (int)(v * 65536.0f);
                matrix[i][j] = as_int * (1.0f / 65536.0f);
            }
        }
#else
        memcpy(matrix, replacement->mf, sizeof(matrix));
#endif
    } else {
#ifndef GBI_FLOATS
        // Original GBI where fixed point matrices are used
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 4; j += 2) {
                int32_t int_part = addr[i * 2 + j / 2];
                uint32_t frac_part = addr[8 + i * 2 + j / 2];
                matrix[i][j] = (int32_t)((int_part & 0xffff0000) | (frac_part >> 16)) / 65536.0f;
                matrix[i][j + 1] = (int32_t)((int_part << 16) | (frac_part & 0xffff)) / 65536.0f;
            }
        }
#else
        // For a modified GBI where fixed point values are replaced with floats
        memcpy(matrix, addr, sizeof(matrix));
#endif
    }

    const int8_t mtx_projection = get_attr(MTX_PROJECTION);
    const int8_t mtx_load = get_attr(MTX_LOAD);
    const int8_t mtx_push = get_attr(MTX_PUSH);

    if (parameters & mtx_projection) {
        if (parameters & mtx_load) {
            memcpy(mRsp->P_matrix, matrix, sizeof(matrix));
        } else {
            MatrixMul(mRsp->P_matrix, matrix, mRsp->P_matrix);
        }
    } else { // G_MTX_MODELVIEW
        if ((parameters & mtx_push) && mRsp->modelview_matrix_stack_size < 11) {
            ++mRsp->modelview_matrix_stack_size;
            memcpy(mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1],
                   mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 2], sizeof(matrix));
        }
        if (parameters & mtx_load) {
            if (mRsp->modelview_matrix_stack_size == 0)
                ++mRsp->modelview_matrix_stack_size;
            memcpy(mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1], matrix, sizeof(matrix));
        } else {
            MatrixMul(mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1], matrix,
                      mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1]);
        }
        mRsp->lights_changed = 1;
    }
    MatrixMul(mRsp->MP_matrix, mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1], mRsp->P_matrix);
    // The next vertex load captures the new MP matrix into the history ring
    mMtxCurrentValid = false;
}

void Interpreter::GfxSpPopMatrix(uint32_t count) {
    while (count--) {
        if (mRsp->modelview_matrix_stack_size > 0) {
            --mRsp->modelview_matrix_stack_size;
            if (mRsp->modelview_matrix_stack_size > 0) {
                MatrixMul(mRsp->MP_matrix, mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1],
                          mRsp->P_matrix);
            }
        }
    }
    mRsp->lights_changed = true;
    mMtxCurrentValid = false;
}

float Interpreter::AdjXForAspectRatio(float x) const {
    // Skip widescreen adjustment for fixed-size off-screen FBs (HUD elements,
    // small capture buffers), or those which specify a fixed aspect ratio.
    if (mFbActive && mActiveFrameBuffer != mFrameBuffers.end() &&
        (!mActiveFrameBuffer->second.resize || mActiveFrameBuffer->second.forceFixedAspect)) {
        return x;
    } else {
        return x * (4.0f / 3.0f) / ((float)mCurDimensions.width / (float)mCurDimensions.height);
    }
}

// Scale the width and height value based on the ratio of the viewport to the native size
void Interpreter::AdjustWidthHeightForScale(uint32_t& width, uint32_t& height, uint32_t nativeWidth,
                                            uint32_t nativeHeight) const {
    width = round(width * (mCurDimensions.width / (2.0f * (nativeWidth / 2))));
    height = round(height * (mCurDimensions.height / (2.0f * (nativeHeight / 2))));

    if (width == 0) {
        width = 1;
    }
    if (height == 0) {
        height = 1;
    }
}

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(GBI_FLOATS) && defined(__aarch64__) && defined(__AARCH64EL__)
static_assert(sizeof(F3DVtx) == 24 && offsetof(F3DVtx_t, ob) == 0 && offsetof(F3DVtx_t, tc) == 14 &&
              offsetof(F3DVtx_t, cn) == 18 && offsetof(F3DVtx_tn, n) == 18 && offsetof(F3DVtx_tn, a) == 21);
static_assert(sizeof(LoadedVertex) == 32 && offsetof(LoadedVertex, x) == 0 && offsetof(LoadedVertex, w) == 12 &&
              offsetof(LoadedVertex, u) == 16 && offsetof(LoadedVertex, v) == 20 &&
              offsetof(LoadedVertex, color) == 24 && offsetof(LoadedVertex, normal) == 28 &&
              offsetof(LoadedVertex, mtx_slot) == 31);

template <bool Lit>
static inline void StoreDecodedVertex(LoadedVertex& output, const F3DVtx& input, float32x2_t uv,
                                      uint32_t shade, uint8_t matrixSlot) {
    uint32x4_t position;
    memcpy(&position, &input, sizeof(position));
    position = vsetq_lane_u32(0x3f800000, position, 3); // w = 1; leave the three position bit patterns intact
    memcpy(&output, &position, sizeof(position));
    auto* bytes = reinterpret_cast<unsigned char*>(&output);
    memcpy(bytes + offsetof(LoadedVertex, u), &uv, sizeof(uv));
    if constexpr (Lit) {
        output.color.a = static_cast<uint8_t>(shade >> 24);
        const uint32_t normalAndSlot = (shade & 0x00ffffff) | (uint32_t(matrixSlot) << 24);
        memcpy(bytes + offsetof(LoadedVertex, normal), &normalAndSlot, sizeof(normalAndSlot));
    } else {
        memcpy(&output.color, &shade, sizeof(shade));
        output.mtx_slot = matrixSlot;
    }
}

template <bool Lit>
static void DecodeVertexPairs(LoadedVertex* output, const F3DVtx* input, size_t count,
                              uint16_t scaleS, uint16_t scaleT, uint8_t matrixSlot) {
    const uint64_t scalePair = uint64_t(scaleS) | (uint64_t(scaleT) << 32);
    const int32x4_t scales = vcombine_s32(vcreate_s32(scalePair), vcreate_s32(scalePair));
    for (size_t i = 0; i < count; i += 2) {
        uint64_t attrib0, attrib1;
        memcpy(&attrib0, reinterpret_cast<const unsigned char*>(&input[i]) + offsetof(F3DVtx_t, tc), sizeof(attrib0));
        memcpy(&attrib1, reinterpret_cast<const unsigned char*>(&input[i + 1]) + offsetof(F3DVtx_t, tc), sizeof(attrib1));
        const auto signedUV = vcreate_s16(uint32_t(attrib0) | (uint64_t(uint32_t(attrib1)) << 32));
        const auto product = vmulq_s32(vmovl_s16(signedUV), scales);
        const auto uv = vcvtq_f32_s32(vshrq_n_s32(product, 16));
        StoreDecodedVertex<Lit>(output[i], input[i], vget_low_f32(uv), attrib0 >> 32, matrixSlot);
        StoreDecodedVertex<Lit>(output[i + 1], input[i + 1], vget_high_f32(uv), attrib1 >> 32, matrixSlot);
    }
}

#ifdef GHOSTSHIP_SWITCH_TRACE
static uint64_t sTraceVertexDecodeEligible;
static uint64_t sTraceVertexDecodeOptimized;
static uint64_t sTraceVertexDecodeVerified;

template <class Decode, class Scalar>
[[gnu::noinline]] static void VerifyVertexDecode(LoadedVertex* destination, size_t count, Decode decode, Scalar scalar) {
    // Seed retained RGB or normal bytes with the live pre-load values. Only
    // the original writer changes the live records in this diagnostic mode.
    LoadedVertex candidate[MAX_VERTICES + 4];
    const size_t bytes = count * sizeof(LoadedVertex);
    memcpy(candidate, destination, bytes);
    decode(candidate);
    scalar(0);
    if (memcmp(candidate, destination, bytes) != 0) {
        fputs("vertex-decode NEON disagrees with the scalar writer\n", stderr);
        abort();
    }
    sTraceVertexDecodeVerified += count;
}
#endif
#endif

#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
static_assert(MAX_VERTICES == 64);
static_assert(sizeof(Vtx) == sizeof(F3DVtx) && alignof(Vtx) == alignof(F3DVtx) &&
              offsetof(Vtx_t, ob) == offsetof(F3DVtx_t, ob) &&
              offsetof(Vtx_t, tc) == offsetof(F3DVtx_t, tc) &&
              offsetof(Vtx_t, cn) == offsetof(F3DVtx_t, cn) &&
              offsetof(Vtx_tn, n) == offsetof(F3DVtx_tn, n));

// Pending masks are disjoint. A new load takes over its own slots, leaving the
// previously borrowed source pinned for every surviving range.
struct Render96BorrowedJournal {
    struct Range {
        const Vtx* source;
        uint64_t pending;
        size_t first;
    };
    std::array<Range, MAX_VERTICES> ranges;
    size_t size = 0;

    void Record(const Vtx* source, size_t first, uint64_t slots) {
        for (size_t i = 0; i < size;) {
            auto& range = ranges[i];
            range.pending &= ~slots;
            if (range.pending == 0) {
                range = ranges[--size];
            } else {
                ++i;
            }
        }
        // A nonempty incoming mask and disjoint surviving masks imply room.
        assert(slots != 0 && size < ranges.size());
        ranges[size++] = {source, slots, first};
    }

    template <class Emit>
    void Publish(uint64_t requested, Emit emit) {
        for (size_t i = 0; i < size;) {
            auto& range = ranges[i];
            uint64_t slots = range.pending & requested;
            range.pending &= ~slots;
            while (slots) {
                const size_t first = std::countr_zero(slots);
                const size_t count = std::countr_one(slots >> first);
                emit(first, count, range.source + (first - range.first));
                slots &= ~((~UINT64_C(0) >> (MAX_VERTICES - count)) << first);
            }
            if (range.pending == 0) {
                range = ranges[--size];
            } else {
                ++i;
            }
        }
    }

    uint64_t PendingSlots() const {
        uint64_t slots = 0;
        for (size_t i = 0; i < size; ++i) {
            if ((slots & ranges[i].pending) != 0) {
                abort();
            }
            slots |= ranges[i].pending;
        }
        return slots;
    }
};

struct Render96LazyLeaf {
    std::shared_ptr<Ship::IResource> owner;
    uintptr_t first = 0;
    uintptr_t next = 0;
    uintptr_t last = 0;
    size_t depth = 0;
    bool sawLoad = false;
    std::shared_ptr<Vertex> sealedOwner;
    Vertex::RenderPayload sealedPayload;
    uint64_t sealedHash = 0;
    size_t sealedEnd = 0;
    uintptr_t borrowedCommand = 0;
    bool usedSealedSource = false;
    uint64_t hash = 0;
    uintptr_t capacityBoundary = 0;
    uintptr_t firstTriangle = 0;
#ifndef GHOSTSHIP_SWITCH_TRACE
    size_t closedIndex = 0;
#ifndef USE_GBI_TRACE
    bool firstPairSetTexgenLighting = false;
    bool replayedTexgenBody = false;
#endif
#endif

    // At most one pending write per slot. Every pending record shares the
    // decode parameters below; incompatible loads publish before proceeding.
    uint64_t pending = 0;
    uint16_t scaleS = 0;
    uint16_t scaleT = 0;
    uint8_t history = 0;
    size_t groupFirst = 0;
    size_t groupCount = 0;
    size_t groupSourceIndex = 0;
    bool pendingBorrowed = false;
    std::array<F3DVtx, MAX_VERTICES> raw;
    std::array<const Vtx*, MAX_VERTICES> borrowed;
    Render96BorrowedJournal journal;
    std::array<LoadedVertex, MAX_VERTICES> expected;
};

static Render96LazyLeaf sRender96Lazy;
static bool sRender96LazyEnabled;
static bool sRender96SealedEnabled;
static bool sRender96PreparedInputs;
static bool sRender96PreparedFirstBatches;
static bool sRender96PreparedTails;
static bool sRender96PreparedEnabled;
static bool sRender96PreparedCapacity;
#ifdef GHOSTSHIP_SWITCH_TRACE
static bool sRender96LazyVerify;
static bool sRender96RangeEnabled;
static bool sRender96PreparedVerify;
static uint64_t sRender96PreparedAttempts;
static uint64_t sRender96PreparedBuilds;
static uint64_t sRender96PreparedHits;
static uint64_t sRender96PreparedAudited;
static uint64_t sRender96TailAttempts;
static uint64_t sRender96TailHits;
static uint64_t sRender96TailAudited;
static uint64_t sRender96RangeLoads;
static uint64_t sRender96RangePeak;
static uint64_t sRender96RangePublished;
static uint64_t sRender96SealedRecords;
static uint64_t sRender96SealedHitPairs;
static uint64_t sRender96SealedLeaves;
static uint64_t sRender96LazyRecords;
static uint64_t sRender96PublishedRecords;
static uint64_t sRender96OverwrittenRecords;
static uint64_t sRender96RawHitPairs;
static uint64_t sRender96AuditedPairs;
static uint64_t sRender96AuditedLeaves;
#else
static constexpr bool sRender96LazyVerify = false;
static constexpr bool sRender96RangeEnabled = false;
static uint64_t sRender96PreparedBucketHits;
static uint64_t sRender96PreparedBucketLeases;
static uint64_t sRender96FirstBatchBucketHits;
static uint64_t sRender96TailBucketHits;
static uint64_t sRender96TailBucketTriangles;
#ifndef USE_GBI_TRACE
static bool sRender96WholeEnabled;
static bool sRender96WholeUnshaded;
static bool sRender96WholeTexgenEnabled;
struct Render96WholeBucket {
    uint64_t leaves = 0;
    uint64_t fullDraws = 0;
    uint64_t tri2 = 0;
    uint64_t loads = 0;
    uint64_t builds = 0;
};
static Render96WholeBucket sRender96WholeBucket;
static Render96WholeBucket sRender96UnshadedWholeBucket;
static Render96WholeBucket sRender96TexgenWholeBucket;
static uint64_t sRender96TexgenReturns;
#endif
static bool sRender96PreparedFilterLeaves;
static bool HasRender96PreparedRecipes(uint64_t hash);
#endif

static bool HasRender96Flag(const char* name) {
    if (FILE* flag = fopen(name, "r")) {
        fclose(flag);
        return true;
    }
    return false;
}

static uint64_t Render96SlotMask(size_t first, size_t count) {
    return (~UINT64_C(0) >> (MAX_VERTICES - count)) << first;
}

static uint64_t Render96SlotBit(uint8_t index) {
    return index < MAX_VERTICES ? UINT64_C(1) << index : 0;
}

static void DecodeRender96LitScalar(LoadedVertex& out, const F3DVtx& input,
                                    uint16_t s, uint16_t t, uint8_t history) {
    out.x = input.v.ob[0];
    out.y = input.v.ob[1];
    out.z = input.v.ob[2];
    out.w = 1.0f;
    out.u = static_cast<short>(input.v.tc[0] * s >> 16);
    out.v = static_cast<short>(input.v.tc[1] * t >> 16);
    out.color.a = input.v.cn[3];
    memcpy(out.normal, input.n.n, sizeof(out.normal));
    out.mtx_slot = history;
}

static void PublishRender96Slots(Interpreter& gfx, uint64_t requested = ~UINT64_C(0)) {
    auto& leaf = sRender96Lazy;
    uint64_t publish = leaf.pending & requested;
    leaf.pending &= ~publish;
#ifdef GHOSTSHIP_SWITCH_TRACE
    sRender96PublishedRecords += std::popcount(publish);
#endif
    auto* loaded = gfx.mRsp->loaded_vertices;
    const auto decode = [&](size_t first, size_t count, const F3DVtx* source) {
        const size_t paired = count & ~size_t{1};
        if (paired != 0) {
            DecodeVertexPairs<true>(loaded + first, source, paired, leaf.scaleS, leaf.scaleT, leaf.history);
        }
        if (count != paired) {
            DecodeRender96LitScalar(loaded[first + paired], source[paired], leaf.scaleS, leaf.scaleT, leaf.history);
        }
        if (sRender96LazyVerify && memcmp(loaded + first, leaf.expected.data() + first,
                                          count * sizeof(LoadedVertex)) != 0) {
            fputs("Render96 lazy vertex publish mismatch\n", stderr);
            abort();
        }
    };
    if (leaf.pendingBorrowed && sRender96RangeEnabled) {
        if (publish != 0) {
            leaf.journal.Publish(publish, [&](size_t first, size_t count, const Vtx* source) {
                decode(first, count, reinterpret_cast<const F3DVtx*>(source));
            });
#ifdef GHOSTSHIP_SWITCH_TRACE
            sRender96RangePublished += std::popcount(publish);
#endif
            if (sRender96LazyVerify && leaf.journal.PendingSlots() != leaf.pending) {
                fputs("Render96 borrowed ranges disagreed with the pending slots\n", stderr);
                abort();
            }
        }
        return;
    }
    while (publish) {
        const size_t first = std::countr_zero(publish);
        size_t count = std::countr_one(publish >> first);
        const F3DVtx* source = leaf.raw.data() + first;
        if (leaf.pendingBorrowed) {
            const Vtx* start = leaf.borrowed[first];
            size_t contiguous = 1;
            while (contiguous < count && leaf.borrowed[first + contiguous] == start + contiguous) {
                ++contiguous;
            }
            count = contiguous;
            source = reinterpret_cast<const F3DVtx*>(start);
        }

        decode(first, count, source);
        publish &= ~Render96SlotMask(first, count);
    }
}

static void EndRender96SealedSource(Interpreter& gfx) {
    auto& leaf = sRender96Lazy;
    if (leaf.sealedPayload) {
        PublishRender96Slots(gfx);
        leaf.groupCount = 0;
        leaf.pendingBorrowed = false;
        leaf.borrowedCommand = 0;
        leaf.sealedPayload.reset();
        leaf.sealedOwner.reset();
    }
}

static void FinishRender96LazyLeaf(Interpreter& gfx, [[maybe_unused]] bool complete = false) {
    auto& leaf = sRender96Lazy;
    if (leaf.first == 0) {
        return;
    }
    PublishRender96Slots(gfx);
    if (sRender96LazyVerify) {
        if (memcmp(gfx.mRsp->loaded_vertices, leaf.expected.data(), sizeof(leaf.expected)) != 0) {
            fputs("Render96 lazy vertex pool mismatch at leaf exit\n", stderr);
            abort();
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        sRender96AuditedLeaves += complete;
#endif
    }
#ifdef GHOSTSHIP_SWITCH_TRACE
    sRender96SealedLeaves += complete && leaf.usedSealedSource;
#elif !defined(USE_GBI_TRACE)
    if (complete && leaf.replayedTexgenBody) {
        ++sRender96TexgenReturns;
    }
#endif
    EndRender96SealedSource(gfx);
    leaf.groupCount = 0;
    leaf.first = 0;
    leaf.owner.reset();
}

static void StartRender96LazyLeaf(Interpreter& gfx, uint64_t hash, F3DGfx* first, size_t bytes,
                                  std::shared_ptr<Ship::IResource> owner) {
    const auto address = reinterpret_cast<uintptr_t>(first);
    if (bytes < 3 * sizeof(F3DGfx) || bytes % sizeof(F3DGfx) || address > UINTPTR_MAX - bytes) {
        return;
    }
    const auto* closed = std::lower_bound(std::begin(kRender96ClosedLeaves), std::end(kRender96ClosedLeaves), hash);
    if (closed == std::end(kRender96ClosedLeaves) || *closed != hash) {
        return;
    }
    FinishRender96LazyLeaf(gfx);
    auto& leaf = sRender96Lazy;
    leaf.owner = std::move(owner);
    leaf.first = leaf.next = address;
    leaf.last = address + bytes - sizeof(F3DGfx);
    leaf.depth = g_exec_stack.cmd_stack.size();
    leaf.sawLoad = false;
    leaf.usedSealedSource = false;
    leaf.borrowedCommand = 0;
    leaf.hash = hash;
#ifndef GHOSTSHIP_SWITCH_TRACE
    leaf.closedIndex = closed - std::begin(kRender96ClosedLeaves);
#ifndef USE_GBI_TRACE
    leaf.firstPairSetTexgenLighting = false;
    leaf.replayedTexgenBody = false;
#endif
#endif
    leaf.capacityBoundary = 0;
    leaf.firstTriangle = 0;
    if (sRender96LazyVerify) {
        memcpy(leaf.expected.data(), gfx.mRsp->loaded_vertices, sizeof(leaf.expected));
    }
}

static void CheckRender96LazyStep(Interpreter& gfx, const F3DGfx* cmd, int8_t opcode, bool debuggerActive) {
    auto& leaf = sRender96Lazy;
    const auto address = reinterpret_cast<uintptr_t>(cmd);
    if (!debuggerActive && ucode_handler_index == ucode_f3d && g_exec_stack.cmd_stack.size() == leaf.depth &&
        address == leaf.next && address <= leaf.last) {
        const bool expanded = (address == leaf.first && opcode == OTR_G_MARKER) ||
                              (address != leaf.first && opcode == OTR_G_VTX_OTR_HASH);
        if (expanded && leaf.last - address >= 2 * sizeof(F3DGfx)) {
            leaf.next += 2 * sizeof(F3DGfx);
            return;
        }
        if (leaf.sawLoad && address > leaf.first && address < leaf.last &&
            (opcode == F3DEX_G_TRI1 || opcode == F3DEX_G_TRI2)) {
            if ((sRender96PreparedFirstBatches || sRender96PreparedTails) && leaf.firstTriangle == 0) {
                leaf.firstTriangle = address;
            }
            leaf.next += sizeof(F3DGfx);
            return;
        }
        if (leaf.sawLoad && address == leaf.last && opcode == F3DEX_G_ENDDL) {
            return;
        }
    }
    FinishRender96LazyLeaf(gfx);
}

static bool Render96SlotRangeIsValid(size_t first, size_t count) {
    return count != 0 && first < MAX_VERTICES && count <= MAX_VERTICES - first;
}

// The first hash in each leaf is resolved with the original alternate-aware
// policy. Its typed resource and sealed bytes are then held for this call only.
static const Vtx* BorrowRender96VertexLoad(Interpreter& gfx, uint64_t hash, uintptr_t wireOffset,
                                          size_t first, size_t count, size_t& sourceIndex,
                                          bool& lookedUp, std::shared_ptr<Ship::IResource>& resolved) {
    constexpr size_t kWireVertexSize = 16;
    auto& leaf = sRender96Lazy;
    if (!Render96SlotRangeIsValid(first, count) || wireOffset % kWireVertexSize != 0) {
        EndRender96SealedSource(gfx);
        return nullptr;
    }
    sourceIndex = wireOffset / kWireVertexSize;
    if (!leaf.sealedPayload && !leaf.sawLoad) {
        lookedUp = true;
#ifndef GHOSTSHIP_SWITCH_TRACE
        if (sFast3dVertexHashOwners) {
            resolved = sResourceManager->LoadFast3dHash(hash, *sFast3dVertexHashOwners);
        } else
#endif
        {
            resolved = sResourceManager->LoadResource(hash);
        }
        if (auto* vertex = dynamic_cast<Vertex*>(resolved.get())) {
            if (auto sealed = vertex->BorrowRenderVertices()) {
                leaf.sealedPayload = std::move(sealed);
                leaf.sealedOwner = std::static_pointer_cast<Vertex>(resolved);
                leaf.sealedHash = hash;
                leaf.sealedEnd = 0;
#ifndef GHOSTSHIP_SWITCH_TRACE
                ++sRender96PreparedBucketLeases;
#endif
            }
        }
    }
    if (!leaf.sealedPayload || leaf.sealedHash != hash || !leaf.sealedOwner->CanBorrowRenderVertices() ||
        sourceIndex < leaf.sealedEnd || sourceIndex > leaf.sealedPayload->size() ||
        count > leaf.sealedPayload->size() - sourceIndex) {
        EndRender96SealedSource(gfx);
        return nullptr;
    }
    leaf.sealedEnd = sourceIndex + count;
    leaf.usedSealedSource = true;
    return leaf.sealedPayload->data() + sourceIndex;
}

static bool DeferRender96VertexLoad(Interpreter& gfx, size_t first, size_t count, const F3DVtx* source,
                                   const Vtx* borrowed = nullptr, size_t sourceIndex = 0) {
    if (sRender96PreparedInputs) {
        return false;
    }
    auto& leaf = sRender96Lazy;
    if (!Render96SlotRangeIsValid(first, count)) {
        FinishRender96LazyLeaf(gfx);
        return false;
    }
    auto& rsp = *gfx.mRsp;
    const auto input = reinterpret_cast<uintptr_t>(source);
    const auto pool = reinterpret_cast<uintptr_t>(rsp.loaded_vertices);
    const bool overlapsPool = input <= pool ? pool - input < count * sizeof(F3DVtx) :
                                              input - pool < sizeof(rsp.loaded_vertices);
    const auto scale = rsp.texture_scaling_factor;
    if (!leaf.sawLoad || !(rsp.geometry_mode & G_LIGHTING) || rsp.lights_changed || !gfx.mMtxCurrentValid ||
        gfx.mMtxHistoryCurrent >= Interpreter::MTX_HISTORY_SIZE ||
        gfx.AdjXForAspectRatio(1.0f) != gfx.mMtxCurrentAspect || overlapsPool ||
        input % alignof(F3DVtx) || input > UINTPTR_MAX - count * sizeof(F3DVtx) ||
        (leaf.pending != 0 && (leaf.scaleS != scale.s || leaf.scaleT != scale.t ||
                              leaf.history != gfx.mMtxHistoryCurrent))) {
        return false;
    }

    if (leaf.pending != 0 && leaf.pendingBorrowed != (borrowed != nullptr)) {
        PublishRender96Slots(gfx);
    }
    leaf.pendingBorrowed = borrowed != nullptr;
    const uint64_t write = Render96SlotMask(first, count);
    if (borrowed) {
        if (sRender96RangeEnabled) {
            leaf.journal.Record(borrowed, first, write);
#ifdef GHOSTSHIP_SWITCH_TRACE
            ++sRender96RangeLoads;
            sRender96RangePeak = std::max<uint64_t>(sRender96RangePeak, leaf.journal.size);
#endif
        } else {
            for (size_t i = 0; i < count; ++i) {
                leaf.borrowed[first + i] = borrowed + i;
            }
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        sRender96SealedRecords += count;
#endif
    } else {
        // Relocated pointers have no immutable lease. Capture their bytes at
        // the original VTX before any later command can change the backing.
        memcpy(leaf.raw.data() + first, source, count * sizeof(F3DVtx));
    }
#ifdef GHOSTSHIP_SWITCH_TRACE
    sRender96LazyRecords += count;
    sRender96OverwrittenRecords += std::popcount(leaf.pending & write);
#endif
    leaf.pending |= write;
    if (sRender96LazyVerify && borrowed && sRender96RangeEnabled && leaf.journal.PendingSlots() != leaf.pending) {
        fputs("Render96 borrowed range enqueue disagreed with the pending slots\n", stderr);
        abort();
    }
    leaf.scaleS = scale.s;
    leaf.scaleT = scale.t;
    leaf.history = gfx.mMtxHistoryCurrent;
    leaf.groupFirst = first;
    leaf.groupCount = count;
    leaf.groupSourceIndex = sourceIndex;
    if (sRender96LazyVerify) {
        for (size_t i = 0; i < count; ++i) {
            DecodeRender96LitScalar(leaf.expected[first + i], source[i], leaf.scaleS, leaf.scaleT, leaf.history);
        }
    }
    return true;
}

static void PrepareRender96EagerLoad(Interpreter& gfx) {
    PublishRender96Slots(gfx);
    sRender96Lazy.groupCount = 0;
}

static void RecordRender96EagerLoad(Interpreter& gfx) {
    sRender96Lazy.sawLoad = true;
    if (sRender96LazyVerify) {
        memcpy(sRender96Lazy.expected.data(), gfx.mRsp->loaded_vertices, sizeof(sRender96Lazy.expected));
    }
}
#endif

void Interpreter::GfxSpVertex(size_t n_vertices, size_t dest_index, const F3DVtx* vertices) {
    // The position transform runs in the vertex shader: capture the current
    // model-view-projection (with the widescreen aspect scale folded in) in the
    // matrix history once per matrix/aspect change and tag each vertex with it.
    const float aspectScale = AdjXForAspectRatio(1.0f);
    if (!mMtxCurrentValid || aspectScale != mMtxCurrentAspect) {
        mMtxHistoryCurrent = AppendMtxHistory(mRsp->MP_matrix, aspectScale);
        mMtxCurrentAspect = aspectScale;
        mMtxCurrentValid = true;
    }

    const auto writeScalar = [&](size_t first) {
        for (size_t i = first; i < n_vertices; i++) {
            const F3DVtx_t* v = &vertices[i].v;
            const F3DVtx_tn* vn = &vertices[i].n;
            LoadedVertex* d = &mRsp->loaded_vertices[dest_index + i];

            if (v == nullptr) {
                return;
            }

            d->x = v->ob[0];
            d->y = v->ob[1];
            d->z = v->ob[2];
            d->w = 1.0f;
            d->mtx_slot = mMtxHistoryCurrent;

            short U = v->tc[0] * mRsp->texture_scaling_factor.s >> 16;
            short V = v->tc[1] * mRsp->texture_scaling_factor.t >> 16;

            if (mRsp->geometry_mode & G_LIGHTING) {
                // Lighting and texgen now run in the vertex shader. The light/lookat
                // direction coefficients are still computed here (they depend on the
                // modelview matrix at vertex-load time) and are passed as uniforms.
                if (mRsp->lights_changed) {
                    for (int i = 0; i < mRsp->current_num_lights - 1; i++) {
                        CalculateNormalDir(&mRsp->current_lights[i].l, mRsp->current_lights_coeffs[i]);
                    }
                    CalculateNormalDir(&mRsp->lookat[0], mRsp->current_lookat_coeffs[0]);
                    CalculateNormalDir(&mRsp->lookat[1], mRsp->current_lookat_coeffs[1]);
                    mRsp->lights_changed = false;
    #ifdef GHOSTSHIP_SWITCH_DEKO3D
                    mDirectionalLightingValid = false;
    #endif
                }

                d->normal[0] = vn->n[0];
                d->normal[1] = vn->n[1];
                d->normal[2] = vn->n[2];
            } else {
                d->color.r = v->cn[0];
                d->color.g = v->cn[1];
                d->color.b = v->cn[2];
            }

            d->u = U;
            d->v = V;

            // Clip rejection and backface culling are handled by the GPU now (it
            // clips natively, and face culling is set per draw from the geometry
            // mode), so no per-vertex clip flags are computed here.

            // The fog factor is computed in the vertex shader (from clip-space z/w and
            // the fog_mul/fog_offset uniforms); the alpha slot keeps the vertex alpha.
            d->color.a = v->cn[3];
        }
    };

    size_t firstScalar = 0;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(GBI_FLOATS) && defined(__aarch64__) && defined(__AARCH64EL__)
    const bool lit = (mRsp->geometry_mode & G_LIGHTING) != 0;
    constexpr size_t capacity = sizeof(mRsp->loaded_vertices) / sizeof(LoadedVertex);
    if (n_vertices >= 2 && vertices && (!lit || !mRsp->lights_changed) &&
        dest_index <= capacity && n_vertices <= capacity - dest_index) {
        auto* destination = &mRsp->loaded_vertices[dest_index];
        const auto inputAddress = reinterpret_cast<uintptr_t>(vertices);
        const auto outputAddress = reinterpret_cast<uintptr_t>(destination);
        // The paired reader looks at a second vertex ahead of the first store.
        // If source and output can overlap, preserve the original store order.
        const bool overlaps = inputAddress <= outputAddress
                                  ? outputAddress - inputAddress < n_vertices * sizeof(F3DVtx)
                                  : inputAddress - outputAddress < n_vertices * sizeof(LoadedVertex);
        if (!overlaps) {
            const size_t paired = n_vertices & ~size_t{ 1 };
#ifdef GHOSTSHIP_SWITCH_TRACE
            sTraceVertexDecodeEligible += paired;
            static const bool useNeon = [] {
                if (FILE* flag = fopen("./vertex-decode-neon.on", "r")) {
                    fclose(flag);
                    return true;
                }
                return false;
            }();
            static const bool verifyNeon = [] {
                if (FILE* flag = fopen("./vertex-decode-verify.on", "r")) {
                    fclose(flag);
                    return true;
                }
                return false;
            }();
#else
            constexpr bool useNeon = true;
#endif
            const auto decode = [&](LoadedVertex* output) {
                const auto scale = mRsp->texture_scaling_factor;
                if (lit) {
                    DecodeVertexPairs<true>(output, vertices, paired, scale.s, scale.t, mMtxHistoryCurrent);
                } else {
                    DecodeVertexPairs<false>(output, vertices, paired, scale.s, scale.t, mMtxHistoryCurrent);
                }
            };
#ifdef GHOSTSHIP_SWITCH_TRACE
            if (verifyNeon) {
                VerifyVertexDecode(destination, paired, decode, writeScalar);
                return;
            }
#endif
            if (useNeon) {
                decode(destination);
                firstScalar = paired;
#ifdef GHOSTSHIP_SWITCH_TRACE
                sTraceVertexDecodeOptimized += paired;
#endif
            }
        }
    }
#endif
    writeScalar(firstScalar);
}


void Interpreter::GfxSpModifyVertex(uint16_t vtx_idx, uint8_t where, uint32_t val) {
    SUPPORT_CHECK(where == G_MWO_POINT_ST);

    int16_t s = (int16_t)(val >> 16);
    int16_t t = (int16_t)val;

    LoadedVertex* v = &mRsp->loaded_vertices[vtx_idx];
    v->u = s;
    v->v = t;
}

// Cheap pre-parse of a combine mode for SHADE references, used to decide whether
// the GPU lighting path is needed before the full combiner is generated. May
// report shade for slots that GenerateCC later normalizes away (harmless: it
// only creates an extra shader variant), but never misses a real reference.
static bool CombineModeUsesShade(uint64_t combine_mode, bool is2Cyc) {
    for (uint32_t i = 0; i < (is2Cyc ? 2u : 1u); i++) {
        uint32_t rgbA = (combine_mode >> (i * 28)) & 0xf;
        uint32_t rgbB = (combine_mode >> (i * 28 + 4)) & 0xf;
        uint32_t rgbC = (combine_mode >> (i * 28 + 8)) & 0x1f;
        uint32_t rgbD = (combine_mode >> (i * 28 + 13)) & 7;
        uint32_t alphaA = (combine_mode >> (i * 28 + 16)) & 7;
        uint32_t alphaB = (combine_mode >> (i * 28 + 16 + 3)) & 7;
        uint32_t alphaC = (combine_mode >> (i * 28 + 16 + 6)) & 7;
        uint32_t alphaD = (combine_mode >> (i * 28 + 16 + 9)) & 7;
        if (rgbA == G_CCMUX_SHADE || rgbB == G_CCMUX_SHADE || rgbC == G_CCMUX_SHADE || rgbD == G_CCMUX_SHADE ||
            rgbC == G_CCMUX_SHADE_ALPHA || alphaA == G_ACMUX_SHADE || alphaB == G_ACMUX_SHADE ||
            alphaC == G_ACMUX_SHADE || alphaD == G_ACMUX_SHADE) {
            return true;
        }
    }
    return false;
}

#if defined(GHOSTSHIP_SWITCH_TRACE) && defined(GHOSTSHIP_SWITCH_DEKO3D)
static uint64_t sTraceTri2Commands;
static uint64_t sTraceTriangleSetups;
static uint64_t sTraceTriangleReuses;
static uint64_t sTraceVertexContinuations;
static uint64_t sTracePackedTri2Commands;
static uint64_t sTracePackedTri2Runs;
static uint64_t sTraceCachedTri2Commands;
static uint64_t sTraceCachedTri2Runs;
static uint64_t sTraceStoredTri2Runs;
static uint64_t sTraceUntexturedPairs;
static uint64_t sTraceCachedUntexturedPairs;
static uint64_t sTraceTri2LookupRejects;
static uint64_t sTraceTri2MatrixRejects;
static uint64_t sTraceTri2VertexRejects;
static uint64_t sTraceTri2CommandRejects;
#endif

void Interpreter::GfxSpTri1(uint8_t vtx1_idx, uint8_t vtx2_idx, uint8_t vtx3_idx, bool is_rect) {
#ifdef GHOSTSHIP_SWITCH_TRACE
    if (sRender96Live.serial) {
        if (is_rect || !sRender96Live.group.count) {
            EndRender96LiveLeaf(Render96UnexpectedCommand);
        } else {
            ++sRender96Live.group.stockTriangles;
        }
    }
#endif
    struct LoadedVertex* v1 = &mRsp->loaded_vertices[vtx1_idx];
    struct LoadedVertex* v2 = &mRsp->loaded_vertices[vtx2_idx];
    struct LoadedVertex* v3 = &mRsp->loaded_vertices[vtx3_idx];
    struct LoadedVertex* v_arr[3] = { v1, v2, v3 };

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    auto& run = mAdjacentTriangles;
    const bool eligibleCommand = !is_rect && run.active;
    if (eligibleCommand && run.seeded) {
#ifdef GHOSTSHIP_SWITCH_TRACE
        ++sTraceTriangleReuses;
#endif
        const uint64_t drawsBefore = mFrameTiming.draws;
#ifdef GHOSTSHIP_SWITCH_TRACE
        RecordRender96StockRead(vtx1_idx, vtx2_idx, vtx3_idx);
#endif
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        if (sRender96Lazy.pending) {
            PublishRender96Slots(*this, Render96SlotBit(vtx1_idx) | Render96SlotBit(vtx2_idx) |
                                         Render96SlotBit(vtx3_idx));
        }
#endif
        AppendTriangle(v_arr, run.packing, true);
        run.seeded = drawsBefore == mFrameTiming.draws;
        return;
    }
#endif

#if defined(GHOSTSHIP_SWITCH_TRACE) && defined(GHOSTSHIP_SWITCH_DEKO3D)
    ++sTraceTriangleSetups;
#endif
    const auto setup = PrepareTriangle(is_rect);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    run.seeded = false;
#endif
    if (!setup.shouldAppend) {
        return;
    }

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    const uint64_t drawsBefore = mFrameTiming.draws;
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
    RecordRender96StockRead(vtx1_idx, vtx2_idx, vtx3_idx);
#endif
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    if (sRender96Lazy.pending) {
        PublishRender96Slots(*this, Render96SlotBit(vtx1_idx) | Render96SlotBit(vtx2_idx) |
                                     Render96SlotBit(vtx3_idx));
    }
#endif
    AppendTriangle(v_arr, setup.packing);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (eligibleCommand && setup.canReuse && drawsBefore == mFrameTiming.draws) {
        run.packing = setup.packing;
        run.seeded = true;
#if defined(GHOSTSHIP_RENDER96_LAZY_VERTICES) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
        auto& leaf = sRender96Lazy;
        if (sRender96WholeTexgenEnabled && leaf.first != 0 &&
            leaf.firstTriangle == reinterpret_cast<uintptr_t>(g_exec_stack.currCmd())) {
            // Only the live first stock pair can establish these lighting uniforms.
            leaf.firstPairSetTexgenLighting = setup.standardTexgenLighting;
        }
#endif
    }
#endif
}

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(__aarch64__)
static uint8x16_t UniformChunkDifference(const float (&pending)[4], const float (&latched)[4]) {
    uint8x16_t a, b;
    static_assert(sizeof(a) == sizeof(pending));
    memcpy(&a, pending, sizeof(a));
    memcpy(&b, latched, sizeof(b));
    return veorq_u8(a, b);
}

static bool UniformArraysDiffer(const float (&uv)[2][4], const float (&oldUv)[2][4],
                                const float (&clamp)[2][4], const float (&oldClamp)[2][4],
                                const float (&fog)[4], const float (&oldFog)[4],
                                const float (&palette)[2][4], const float (&oldPalette)[2][4],
                                const float (&lod)[4], const float (&oldLod)[4]) {
    // Compare bytes, including sign bits and NaN payloads, without reading across array members.
    uint8x16_t differences = UniformChunkDifference(uv[0], oldUv[0]);
    differences = vorrq_u8(differences, UniformChunkDifference(uv[1], oldUv[1]));
    differences = vorrq_u8(differences, UniformChunkDifference(clamp[0], oldClamp[0]));
    differences = vorrq_u8(differences, UniformChunkDifference(clamp[1], oldClamp[1]));
    differences = vorrq_u8(differences, UniformChunkDifference(fog, oldFog));
    differences = vorrq_u8(differences, UniformChunkDifference(palette[0], oldPalette[0]));
    differences = vorrq_u8(differences, UniformChunkDifference(palette[1], oldPalette[1]));
    differences = vorrq_u8(differences, UniformChunkDifference(lod, oldLod));
    return vmaxvq_u8(differences) != 0;
}
#endif

Interpreter::TriangleSetup Interpreter::PrepareTriangle(bool is_rect) {
    [[maybe_unused]] bool canReuse = !is_rect && !mTextureReplacementDebug;
    const auto flushForSetup = [&] {
        canReuse = false;
        Flush();
    };

    const uint32_t cull_both = get_attr(CULL_BOTH);
    const uint32_t cull_front = get_attr(CULL_FRONT);
    const uint32_t cull_back = get_attr(CULL_BACK);

    // Backface culling runs on the GPU rasterizer now. The keep-sign convention
    // matches the RSP cross product C = (v1-v2) x (v3-v2) in pre-y-flip clip
    // space: G_CULL_FRONT keeps C > 0, G_CULL_BACK keeps C < 0. Triangles with
    // vertices behind the eye are handled by GPU clipping (more accurately than
    // the old CPU sign heuristic).
    int8_t cull_keep_sign = 0;
    const uint32_t cull_type = mRsp->geometry_mode & cull_both;
    if (cull_type == cull_both) {
        // Why is this even an option?
        return {};
    } else if (cull_type == cull_front) {
        cull_keep_sign = 1;
    } else if (cull_type == cull_back) {
        cull_keep_sign = -1;
    }
    // G_EX_INVERT_CULLING is a LUS extension, not tied to a specific ucode,
    // so apply it regardless of the active microcode handler.
    if ((mRsp->extra_geometry_mode & G_EX_INVERT_CULLING) != 0) {
        cull_keep_sign = -cull_keep_sign;
    }
    if (cull_keep_sign != mRenderingState.cull_keep_sign) {
        flushForSetup();
        mRapi->SetCullMode(cull_keep_sign);
        mRenderingState.cull_keep_sign = cull_keep_sign;
    }

    // depth_test is set when the fragment has a depth value to compare (either from vertex Z via
    // RSP G_ZBUFFER, or from the prim-depth register via G_ZS_PRIM) and Z_CMP is requested.
    bool zbuffer_enabled = (mRsp->geometry_mode & G_ZBUFFER) == G_ZBUFFER;
    bool prim_depth_enabled = (mRdp->other_mode_l & G_ZS_PRIM) != 0;
    bool depth_test = (zbuffer_enabled || prim_depth_enabled) && (mRdp->other_mode_l & Z_CMP) == Z_CMP;
    bool depth_mask = (mRdp->other_mode_l & Z_UPD) == Z_UPD;
    uint8_t depth_test_and_mask = (depth_test ? 1 : 0) | (depth_mask ? 2 : 0);
    if (depth_test_and_mask != mRenderingState.depth_test_and_mask) {
        flushForSetup();
        mRapi->SetDepthTestAndMask(depth_test, depth_mask);
        mRenderingState.depth_test_and_mask = depth_test_and_mask;
    }

    bool zmode_decal = (mRdp->other_mode_l & ZMODE_DEC) == ZMODE_DEC;
    if (zmode_decal != mRenderingState.decal_mode) {
        flushForSetup();
        mRapi->SetZmodeDecal(zmode_decal);
        mRenderingState.decal_mode = zmode_decal;
    }

    if (mRdp->viewport_or_scissor_changed) {
        canReuse = false;
        if (memcmp(&mRdp->viewport, &mRenderingState.viewport, sizeof(mRdp->viewport)) != 0) {
            flushForSetup();
            mRapi->SetViewport(mRdp->viewport.x, mRdp->viewport.y, mRdp->viewport.width, mRdp->viewport.height);
            mRenderingState.viewport = mRdp->viewport;
        }
        if (memcmp(&mRdp->scissor, &mRenderingState.scissor, sizeof(mRdp->scissor)) != 0) {
            flushForSetup();
            mRapi->SetScissor(mRdp->scissor.x, mRdp->scissor.y, mRdp->scissor.width, mRdp->scissor.height);
            mRenderingState.scissor = mRdp->scissor;
        }
        mRdp->viewport_or_scissor_changed = false;
    }

    uint64_t cc_id = mRdp->combine_mode;
    uint64_t cc_options = 0;
    bool use_alpha = ((mRdp->other_mode_l & (3 << 20)) == (G_BL_CLR_MEM << 20) &&
                      (mRdp->other_mode_l & (3 << 16)) == (G_BL_1MA << 16)) ||
                     ((mRdp->other_mode_l & (3 << 22)) == (G_BL_CLR_MEM << 22) &&
                      (mRdp->other_mode_l & (3 << 18)) == (G_BL_1MA << 18));
    uint8_t blend_src = mRdp->other_mode_l >> 30;
    bool use_blend_color = blend_src == G_BL_CLR_BL;
    bool use_fog = blend_src == G_BL_CLR_FOG || use_blend_color;
    bool texture_edge = (mRdp->other_mode_l & CVG_X_ALPHA) == CVG_X_ALPHA;
    bool use_noise = (mRdp->other_mode_l & (3U << G_MDSFT_ALPHACOMPARE)) == G_AC_DITHER;
    bool use_2cyc = (mRdp->other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE;
    bool alpha_threshold = (mRdp->other_mode_l & (3U << G_MDSFT_ALPHACOMPARE)) == G_AC_THRESHOLD;
    // A blender cycle computes (P * A + M * B) / (A + B), so P and M both sourcing
    // CLR_MEM leaves the framebuffer unchanged: the draw updates Z but not colour.
    // P/M are at bits 30-31/22-23 in cycle 1 and 28-29/20-21 in cycle 2.
    bool colour_is_memory = ((mRdp->other_mode_l & (3U << 30)) == ((uint32_t)G_BL_CLR_MEM << 30) &&
                             (mRdp->other_mode_l & (3U << 22)) == ((uint32_t)G_BL_CLR_MEM << 22)) ||
                            ((mRdp->other_mode_l & (3U << 28)) == ((uint32_t)G_BL_CLR_MEM << 28) &&
                             (mRdp->other_mode_l & (3U << 20)) == ((uint32_t)G_BL_CLR_MEM << 20));
    bool invisible =
        ((mRdp->other_mode_l & (3 << 24)) == (G_BL_0 << 24) &&
         (mRdp->other_mode_l & (3 << 20)) == (G_BL_CLR_MEM << 20)) ||
        colour_is_memory;
    bool use_grayscale = mRdp->grayscale;
    bool use_prim_depth = (mRdp->other_mode_l & G_ZS_PRIM) != 0;

    if (texture_edge) {
        if (use_alpha) {
            alpha_threshold = true;
            texture_edge = false;
        }
        use_alpha = true;
    }

    if (use_alpha) {
        cc_options |= SHADER_OPT(ALPHA);
    }
    if (use_fog) {
        cc_options |= SHADER_OPT(FOG);
    }
    if (texture_edge) {
        cc_options |= SHADER_OPT(TEXTURE_EDGE);
    }
    if (use_noise) {
        cc_options |= SHADER_OPT(NOISE);
    }
    if (use_2cyc) {
        cc_options |= SHADER_OPT(_2CYC);
    }
    if (alpha_threshold) {
        cc_options |= SHADER_OPT(ALPHA_THRESHOLD);
    }
    if (invisible) {
        cc_options |= SHADER_OPT(INVISIBLE);
    }
    if (use_grayscale) {
        cc_options |= SHADER_OPT(GRAYSCALE);
    }
    if (use_prim_depth) {
        cc_options |= SHADER_OPT(PRIM_DEPTH);
    }

    if (!mShaderStack.empty()) {
        cc_options |= (mShaderStack.top() << SHADER_ID_SHIFT);
    } else {
        cc_options |= (uint64_t)0xFFFF << SHADER_ID_SHIFT;
    }

    if (mRdp->loaded_texture[0].masked) {
        cc_options |= SHADER_OPT(TEXEL0_MASK);
    }
    if (mRdp->loaded_texture[1].masked) {
        cc_options |= SHADER_OPT(TEXEL1_MASK);
    }
    if (mRdp->loaded_texture[0].blended) {
        cc_options |= SHADER_OPT(TEXEL0_BLEND);
    }
    if (mRdp->loaded_texture[1].blended) {
        cc_options |= SHADER_OPT(TEXEL1_BLEND);
    }

    // N64 texture LOD: when a real mip pyramid is described by the tiles, bind it
    // as a GPU mip chain (MIP_LOD); LOD_FRACTION is then computed per-pixel in the
    // fragment shader from UV derivatives (TEX_LOD).
    uint8_t mipExtraLevels = DetectMipChain(mRdp->first_tile_index);
    if (mRdp->other_mode_h & G_TL_LOD) {
        cc_options |= SHADER_OPT(TEX_LOD);
    }
    if (mipExtraLevels > 0) {
        cc_options |= SHADER_OPT(MIP_LOD);
    }

    // GPU lighting/texgen: the vertex shader computes the shade color from raw
    // vertex normals and the RSP light state, and generates env-mapped UVs.
    const bool lighting_geom = (mRsp->geometry_mode & G_LIGHTING) != 0;
    const bool use_texgen = lighting_geom && (mRsp->geometry_mode & G_TEXTURE_GEN) != 0;
    const bool lit_shade = lighting_geom && CombineModeUsesShade(mRdp->combine_mode, use_2cyc);
    if (lit_shade || use_texgen) {
        cc_options |= SHADER_OPT(LIGHTING);
        if (lit_shade && (mRsp->geometry_mode & G_LIGHTING_POSITIONAL)) {
            cc_options |= SHADER_OPT(POINT_LIGHTING);
        }
        if (use_texgen) {
            cc_options |= SHADER_OPT(TEXGEN);
            if (mRsp->geometry_mode & G_TEXTURE_GEN_LINEAR) {
                cc_options |= SHADER_OPT(TEXGEN_LINEAR);
            }
        }
    }

    // GPU palettization: CI textures upload raw indices and the palette lookup
    // (plus post-lookup bilinear/3-point filtering) runs in the fragment shader.
    // The same index texture is reused across TLUT swaps. Mip chains, masked or
    // blended textures, and HD/raw replacements fall back to CPU decoding.
    // Reset per draw; the blended-texture path below raises it by replacement state.
    canReuse &= mDebugTintState == 0;
    mDebugTintState = 0;

    bool palettized[2] = { false, false };
    for (int i = 0; i < 2; i++) {
        uint32_t pal_tile = mRdp->first_tile_index + i;
        if (i == 1 && mRdp->first_tile_index >= 2) {
            pal_tile = mRdp->first_tile_index;
        }
        const auto& pt = mRdp->texture_tile[pal_tile];
        const auto& plt = mRdp->loaded_texture[pt.tmem_index];
        if (pt.fmt != G_IM_FMT_CI || (pt.siz != G_IM_SIZ_4b && pt.siz != G_IM_SIZ_8b)) {
            continue;
        }
        if (plt.masked || plt.blended || (plt.tex_flags & (TEX_FLAG_LOAD_AS_RAW | TEX_FLAG_LOAD_AS_IMG)) != 0 ||
            plt.raw_tex_metadata.h_byte_scale != 1 || plt.raw_tex_metadata.v_pixel_scale != 1) {
            continue;
        }
        if (i == 0 && mipExtraLevels > 0) {
            continue;
        }
        if (pt.siz == G_IM_SIZ_4b) {
            if (mRdp->palettes[pt.palette / 8] == nullptr) {
                continue;
            }
        } else if (mRdp->palettes[0] == nullptr || mRdp->palettes[1] == nullptr) {
            continue;
        }
        palettized[i] = true;
        cc_options |= i == 0 ? SHADER_OPT(TEXEL0_PALETTE) : SHADER_OPT(TEXEL1_PALETTE);
    }

    const ColorCombinerKey key{ .combine_mode = mRdp->combine_mode, .options = cc_options };

    ColorCombiner* comb = LookupOrCreateColorCombiner(key);

    // Different combiners can share a shader program but map different RDP
    // registers into the uniform slots; never mix them in one batch.
    if (mPendingCombiner != comb) {
        flushForSetup();
        mPendingCombiner = comb;
    }

    uint32_t tm = 0;
    // A shader layout can reserve a slot whose dimensions the combiner does not resolve.
    // Zero dimensions select the existing neutral UV fallback for that slot.
    uint32_t tex_width[2] = {}, tex_height[2] = {}, tex_width2[2] = {}, tex_height2[2] = {};
    uint32_t effective_tile[2];

    for (int i = 0; i < 2; i++) {
        uint32_t tile = mRdp->first_tile_index + i;

        if (i == 1 && mRdp->first_tile_index >= 2) {
            tile = mRdp->first_tile_index;
        }

        // LOD safety net: when G_TL_LOD is on but no GPU mip chain could be
        // built, TEXEL1 was meant to be the next mip of TEXEL0. If tile 1's
        // TMEM data belongs to the same load as tile 0 (one pyramid), the
        // tmem-index heuristic would bind an unrelated texture for it — sample
        // tile 0 instead (the LOD fraction then blends identical texels).
        if (i == 1 && tile != mRdp->first_tile_index && (mRdp->other_mode_h & G_TL_LOD) && mipExtraLevels == 0 &&
            (mRdp->other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) {
            const uint16_t baseTmem = mRdp->texture_tile[mRdp->first_tile_index].tmem;
            const uint16_t lodTmem = mRdp->texture_tile[tile].tmem;
            const RDP::TmemLoadEntry* e0 = FindTmemLoad(baseTmem);
            const RDP::TmemLoadEntry* e1 = FindTmemLoad(lodTmem);
            if (e0 != nullptr && e0 == e1 && lodTmem != baseTmem) {
                tile = mRdp->first_tile_index;
            }
        }
        effective_tile[i] = tile;

        if (comb->usedTextures[i]) {
            // The mip/indexed variants of a texture live under different cache keys,
            // so a mode change must re-run the import even when the tile data didn't change.
            if (mRenderingState.mTextures[i] != nullptr &&
                ((i == 0 && mRenderingState.mTextures[0]->first.mip_levels != mipExtraLevels) ||
                 mRenderingState.mTextures[i]->first.indexed != (palettized[i] ? 1 : 0))) {
                mRdp->textures_changed[i] = true;
            }
            if (mRdp->textures_changed[i]) {
                flushForSetup();
                // Only the base texture slot carries a mip chain; masks and
                // replacements are always uploaded as single-level textures.
                mCurrentMipExtraLevels = (i == 0) ? mipExtraLevels : 0;
                mImportIndexed = palettized[i];
                ImportTexture(i, tile, false);
                mImportIndexed = false;
                mCurrentMipExtraLevels = 0;
                // Masks are binary coverage, not color — they must never carry an
                // auto-generated mip chain (would blur the cutout edges).
                mImportIsHd = false;
                if (mRdp->loaded_texture[i].masked) {
                    ImportTextureMask(SHADER_FIRST_MASK_TEXTURE + i, tile);
                }
                if (mRdp->loaded_texture[i].blended) {
                    // Allow deferring the HD upload only for non-indexed bases — those can
                    // be bound into the replacement slot as a safe RGBA fallback. Indexed
                    // bases would sample wrong, so always upload them immediately.
                    mAllowReplacementDefer = !palettized[i];
                    mDeferredReplacementUpload = false;
                    mReplacementUploadedThisCall = false;
                    ImportTexture(SHADER_FIRST_REPLACEMENT_TEXTURE + i, tile, true);
                    mAllowReplacementDefer = false;
                    if (mDeferredReplacementUpload && mRenderingState.mTextures[i] != nullptr) {
                        // HD not uploaded this frame: bind the base into the replacement
                        // slot so the blend reproduces the base (no pop-in / no garbage).
                        mRapi->SelectTexture(SHADER_FIRST_REPLACEMENT_TEXTURE + i,
                                             mRenderingState.mTextures[i]->second.texture_id);
                        mRenderingState.mTextures[SHADER_FIRST_REPLACEMENT_TEXTURE + i] =
                            mRenderingState.mTextures[i];
                    }
                    if (mTextureReplacementDebug) {
                        // Highest-priority state wins across the two tiles (red > green > blue).
                        int state = mDeferredReplacementUpload ? 3 : (mReplacementUploadedThisCall ? 2 : 1);
                        if (state > mDebugTintState) {
                            mDebugTintState = state;
                        }
                    }
                }
                mRdp->textures_changed[i] = false;
            }

            uint8_t cms = mRdp->texture_tile[tile].cms;
            uint8_t cmt = mRdp->texture_tile[tile].cmt;

            uint32_t loaded_line_size = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes;
            uint32_t loaded_size = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes;
            uint32_t loaded_full_line =
                mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes;
            uint32_t tex_size_bytes;
            uint32_t line_size;
            if ((loaded_line_size != loaded_size || loaded_full_line != loaded_size) && loaded_line_size > 0) {
                line_size = loaded_line_size;
                tex_size_bytes = loaded_size;
            } else {
                line_size = mRdp->texture_tile[tile].line_size_bytes;
                tex_size_bytes = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].orig_size_bytes;
                // RGBA32: texture_tile stores TMEM-interleaved stride (half of actual DRAM stride).
                if (mRdp->texture_tile[tile].siz == G_IM_SIZ_32b) {
                    line_size *= 2;
                }
            }

            if (line_size == 0) {
                line_size = 1;
            }

            tex_height[i] = tex_size_bytes / line_size;
            switch (mRdp->texture_tile[tile].siz) {
                case G_IM_SIZ_4b:
                    line_size <<= 1;
                    break;
                case G_IM_SIZ_8b:
                    break;
                case G_IM_SIZ_16b:
                    line_size /= G_IM_SIZ_16b_LINE_BYTES;
                    break;
                case G_IM_SIZ_32b:
                    line_size /= 4; // RGBA32: 4 bytes per pixel (line_size is now actual DRAM stride)
                    break;
            }
            tex_width[i] = line_size;

            tex_width2[i] = (uint32_t)(int32_t)((mRdp->texture_tile[tile].lrs - mRdp->texture_tile[tile].uls + 4) / 4);
            tex_height2[i] = (uint32_t)(int32_t)((mRdp->texture_tile[tile].lrt - mRdp->texture_tile[tile].ult + 4) / 4);

            // Same pyramid-like ratio gate as ImportTexture: only clamp when loaded pixels
            // are close to rendered pixels (mipmap), not when much bigger (window scroll).
            uint32_t loadedPx = tex_width[i] * tex_height[i];
            uint32_t renderedPx = tex_width2[i] * tex_height2[i];
            bool pyrLike = renderedPx > 0 && loadedPx > renderedPx && loadedPx * 8 < renderedPx * 13;
            // HD replacements must clamp to the tile region
            bool isHd = mRdp->loaded_texture[i].raw_tex_metadata.h_byte_scale != 1 ||
                        mRdp->loaded_texture[i].raw_tex_metadata.v_pixel_scale != 1;
            if ((isHd || pyrLike || (cms & G_TX_CLAMP)) && tex_width2[i] > 0 && tex_width2[i] < tex_width[i]) {
                tex_width[i] = tex_width2[i];
            }
            if ((isHd || pyrLike || (cmt & G_TX_CLAMP)) && tex_height2[i] > 0 && tex_height2[i] < tex_height[i]) {
                tex_height[i] = tex_height2[i];
            }

            uint32_t tex_width1 = tex_width[i] << (cms & G_TX_MIRROR);
            uint32_t tex_height1 = tex_height[i] << (cmt & G_TX_MIRROR);

            if ((cms & G_TX_CLAMP) && ((cms & G_TX_MIRROR) || tex_width1 != tex_width2[i])) {
                tm |= 1 << 2 * i;
                cms &= ~G_TX_CLAMP;
            }
            if ((cmt & G_TX_CLAMP) && ((cmt & G_TX_MIRROR) || tex_height1 != tex_height2[i])) {
                tm |= 1 << 2 * i + 1;
                cmt &= ~G_TX_CLAMP;
            }

            if (mRenderingState.mTextures[i] == nullptr) {
                canReuse = false;
                continue;
            }

            bool linear_filter = (mRdp->other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT;
            if (palettized[i]) {
                // Index textures must never be interpolated by the sampler;
                // filtering happens in the shader after the palette lookup.
                linear_filter = false;
            }
            if (linear_filter != mRenderingState.mTextures[i]->second.linear_filter ||
                cms != mRenderingState.mTextures[i]->second.cms || cmt != mRenderingState.mTextures[i]->second.cmt) {
                flushForSetup();

                // Set the same sampler params on the blended texture. Needed for opengl.
                if (mRdp->loaded_texture[i].blended) {
                    mRapi->SetSamplerParameters(SHADER_FIRST_REPLACEMENT_TEXTURE + i, linear_filter, cms, cmt);
                }

                mRapi->SetSamplerParameters(i, linear_filter, cms, cmt);
                mRenderingState.mTextures[i]->second.linear_filter = linear_filter;
                mRenderingState.mTextures[i]->second.cms = cms;
                mRenderingState.mTextures[i]->second.cmt = cmt;
            }
        }
    }

    // Bind the palette texture matching the current TLUT content. Palette
    // textures are immutable once uploaded (see AcquirePaletteTexture), so the
    // only flush needed is when the *binding* for queued triangles would change.
    if (palettized[0] || palettized[1]) {
        canReuse = false;
        const uint32_t palTexture = AcquirePaletteTexture();
        if (palTexture != mBoundPaletteTexture) {
            flushForSetup();
            mBoundPaletteTexture = palTexture;
        }
        mRapi->SelectTexture(SHADER_PALETTE_TEXTURE, palTexture);
    }

    auto& shaderVariant = comb->variants[tm];
    if (shaderVariant.program == nullptr) {
        canReuse = false;
        shaderVariant.program =
            LookupOrCreateShaderProgram(comb->shader_id0, comb->shader_id1 | tm * SHADER_OPT(TEXEL0_CLAMP_S));
        uint8_t numInputs;
        mRapi->ShaderGetInfo(shaderVariant.program, &numInputs, shaderVariant.usedTextures);
    }
    auto* prg = shaderVariant.program;
    if (prg != mRenderingState.mShaderProgram) {
        flushForSetup();
        mRapi->UnloadShader(mRenderingState.mShaderProgram);
        mRapi->LoadShader(prg);
        mRenderingState.mShaderProgram = prg;
    }
    if (use_alpha != mRenderingState.alpha_blend) {
        flushForSetup();
        mRapi->SetUseAlpha(use_alpha);
        mRenderingState.alpha_blend = use_alpha;
    }
    const auto& usedTextures = shaderVariant.usedTextures;

    // Highest LOD level the shader may address: the real chain depth in mip mode,
    // otherwise whatever gsSPTexture advertised (derivative-based LOD fraction).
    mRapi->SetCurrentMaxLod(mipExtraLevels > 0 ? (float)mipExtraLevels : (float)mRsp->texture_level);

    // Latch lighting/texgen uniforms for the vertex shader. Light directions are
    // model-space coefficients computed at vertex-load time (CalculateNormalDir);
    // a change mid-batch flushes the queued triangles first.
    bool updateLighting = (cc_options & SHADER_OPT(LIGHTING)) != 0;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    const bool plainDirectional = (cc_options & (SHADER_OPT(POINT_LIGHTING) | SHADER_OPT(TEXGEN))) == 0;
    // Point and texgen uniforms still refresh on full setup. A steady result
    // can seed the adjacent run because no accepted command changes its inputs.
    updateLighting = updateLighting && !(plainDirectional && mDirectionalLightingValid);
#endif
    if (updateLighting) {
        LightingUniforms lu;
        int numLights = mRsp->current_num_lights - 1;
        if (numLights < 0) {
            numLights = 0;
        }
        if (numLights > GFX_MAX_GPU_LIGHTS) {
            numLights = GFX_MAX_GPU_LIGHTS;
        }
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        constexpr size_t suffixStart = offsetof(LightingUniforms, ambient);
        constexpr size_t suffixBytes = sizeof(LightingUniforms) - suffixStart;
        static_assert(offsetof(LightingUniforms, lights) == 0 && suffixStart == sizeof(lu.lights));
        static_assert(sizeof(LightingUniforms) == sizeof(lu.lights) + sizeof(lu.ambient) + sizeof(lu.lookat_x) +
                      sizeof(lu.lookat_y) + sizeof(lu.texgen) + sizeof(lu.mv_rows) + sizeof(lu.mv_cols) +
                      sizeof(lu.num_lights) + sizeof(lu.padding));
        auto* bytes = reinterpret_cast<unsigned char*>(&lu);
        const size_t activeBytes = numLights * sizeof(lu.lights[0]);
        if (mLightingPrefixEnabled) {
            memset(bytes, 0, activeBytes);
            memset(bytes + suffixStart, 0, suffixBytes);
        } else
#endif
        {
            lu = {};
        }
        lu.num_lights = numLights;

        const int ambientIdx = mRsp->current_num_lights > 0 ? mRsp->current_num_lights - 1 : 0;
        const F3DLight_t& ambient = mRsp->current_lights[ambientIdx].l;
        lu.ambient[0] = ambient.col[0] / 255.0f;
        lu.ambient[1] = ambient.col[1] / 255.0f;
        lu.ambient[2] = ambient.col[2] / 255.0f;

        const bool point_lighting = (cc_options & SHADER_OPT(POINT_LIGHTING)) != 0;
        for (int i = 0; i < numLights; i++) {
            const bool is_point = point_lighting && mRsp->current_lights[i].p.unk3 != 0;
            lu.lights[i][0][0] = mRsp->current_lights[i].l.col[0] / 255.0f;
            lu.lights[i][0][1] = mRsp->current_lights[i].l.col[1] / 255.0f;
            lu.lights[i][0][2] = mRsp->current_lights[i].l.col[2] / 255.0f;
            lu.lights[i][0][3] = is_point ? 1.0f : 0.0f;
            lu.lights[i][1][0] = mRsp->current_lights_coeffs[i][0];
            lu.lights[i][1][1] = mRsp->current_lights_coeffs[i][1];
            lu.lights[i][1][2] = mRsp->current_lights_coeffs[i][2];
            if (is_point) {
                lu.lights[i][1][3] = (float)mRsp->current_lights[i].p.unk7; // kc
                lu.lights[i][2][0] = (float)mRsp->current_lights[i].p.pos[0];
                lu.lights[i][2][1] = (float)mRsp->current_lights[i].p.pos[1];
                lu.lights[i][2][2] = (float)mRsp->current_lights[i].p.pos[2];
                lu.lights[i][2][3] = (float)mRsp->current_lights[i].p.unkE; // kq
            }
        }

        if (cc_options & SHADER_OPT(TEXGEN)) {
            lu.lookat_x[0] = mRsp->current_lookat_coeffs[0][0];
            lu.lookat_x[1] = mRsp->current_lookat_coeffs[0][1];
            lu.lookat_x[2] = mRsp->current_lookat_coeffs[0][2];
            lu.lookat_y[0] = mRsp->current_lookat_coeffs[1][0];
            lu.lookat_y[1] = mRsp->current_lookat_coeffs[1][1];
            lu.lookat_y[2] = mRsp->current_lookat_coeffs[1][2];

            // Fold the entire CPU UV pipeline (gsSPTexture scale, tile shift, tile
            // origin, bilerp half-texel, texture size normalize) into a linear
            // transform per texture: uv = dot * scale + offset.
            const bool bilerp_half = (mRdp->other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT && !is_rect;
            for (int t = 0; t < 2; t++) {
                if (!usedTextures[t] || tex_width[t] == 0 || tex_height[t] == 0) {
                    continue;
                }
                uint32_t tile = effective_tile[t];
                float scale[2] = { (float)mRsp->texture_scaling_factor.s / 32.0f,
                                   (float)mRsp->texture_scaling_factor.t / 32.0f };
                const int shift_amount[2] = { mRdp->texture_tile[tile].shifts, mRdp->texture_tile[tile].shiftt };
                for (int axis = 0; axis < 2; axis++) {
                    if (shift_amount[axis] != 0) {
                        if (shift_amount[axis] <= 10) {
                            scale[axis] /= (float)(1 << shift_amount[axis]);
                        } else {
                            scale[axis] *= (float)(1 << (16 - shift_amount[axis]));
                        }
                    }
                }
                const float half = bilerp_half ? 0.5f : 0.0f;
                lu.texgen[t][0] = scale[0] / (float)tex_width[t];
                lu.texgen[t][1] = (half - mRdp->texture_tile[tile].uls / 4.0f) / (float)tex_width[t];
                lu.texgen[t][2] = scale[1] / (float)tex_height[t];
                lu.texgen[t][3] = (half - mRdp->texture_tile[tile].ult / 4.0f) / (float)tex_height[t];
            }
        }

        if (point_lighting) {
            float(*mtx)[4] = mRsp->modelview_matrix_stack[mRsp->modelview_matrix_stack_size - 1];
            for (int row = 0; row < 3; row++) {
                lu.mv_rows[row][0] = mtx[row][0];
                lu.mv_rows[row][1] = mtx[row][1];
                lu.mv_rows[row][2] = mtx[row][2];
            }
            // Columns (incl. translation) let the VS derive the world-space
            // position from the object-space vertex position.
            for (int col = 0; col < 3; col++) {
                lu.mv_cols[col][0] = mtx[0][col];
                lu.mv_cols[col][1] = mtx[1][col];
                lu.mv_cols[col][2] = mtx[2][col];
                lu.mv_cols[col][3] = mtx[3][col];
            }
        }

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        if (mLightingPrefixEnabled) {
            // Both values have zero inactive lights when they reach the
            // backend. Only compare the initialized parts of this value.
            auto* latchedBytes = reinterpret_cast<const unsigned char*>(&mLatchedLighting);
            const bool changed = numLights != mLatchedLighting.num_lights ||
                                 memcmp(bytes, latchedBytes, activeBytes) != 0 ||
                                 memcmp(bytes + suffixStart, latchedBytes + suffixStart, suffixBytes) != 0;
            if (changed || !mLightingPrefixSynchronized) {
                memset(bytes + activeBytes, 0, suffixStart - activeBytes);
                if (changed) {
                    flushForSetup();
                    mLatchedLighting = lu;
                }
                // Deko3D inherits the base setter, and this is the only
                // producer of its pending lighting bytes. Once forwarded,
                // equal lighting would leave its pending bytes/dirty flag alone.
                mRapi->SetLightingUniforms(lu);
                mLightingPrefixSynchronized = true;
            }
        } else
#endif
        {
            if (memcmp(&lu, &mLatchedLighting, sizeof(LightingUniforms)) != 0) {
                flushForSetup();
                mLatchedLighting = lu;
            }
            mRapi->SetLightingUniforms(lu);
        }
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        mDirectionalLightingValid = plainDirectional;
#endif
    }

    // Per-draw vertex-pipeline constants: the UV tile transform and clamp bounds
    // are folded into uniforms (the vertex shader applies uv = raw * scale +
    // offset), and the fog factor source is selected here. A change mid-batch
    // flushes the queued triangles, same as the other uniform latches.
    {
        float uvTransform[2][4] = {};
        float texClamp[2][4] = {};
        const bool bilerp_half = (mRdp->other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT && !is_rect;
        for (int t = 0; t < 2; t++) {
            if (!usedTextures[t] || tex_width[t] == 0 || tex_height[t] == 0) {
                uvTransform[t][0] = uvTransform[t][2] = 1.0f;
                // Never leave clamp bounds at zero: if this shader variant has
                // clamp bits set, a zero bound collapses every UV to one texel.
                texClamp[t][0] = 1.0e6f;
                texClamp[t][1] = 1.0e6f;
                continue;
            }
            uint32_t uv_tile = effective_tile[t];
            float scale[2] = { 1.0f, 1.0f };
            const int shift_amount[2] = { mRdp->texture_tile[uv_tile].shifts, mRdp->texture_tile[uv_tile].shiftt };
            for (int axis = 0; axis < 2; axis++) {
                if (shift_amount[axis] != 0) {
                    if (shift_amount[axis] <= 10) {
                        scale[axis] /= (float)(1 << shift_amount[axis]);
                    } else {
                        scale[axis] *= (float)(1 << (16 - shift_amount[axis]));
                    }
                }
            }
            const float half = bilerp_half ? 0.5f : 0.0f;
            uvTransform[t][0] = scale[0] / (float)tex_width[t];
            uvTransform[t][1] = (half - mRdp->texture_tile[uv_tile].uls / 4.0f) / (float)tex_width[t];
            uvTransform[t][2] = scale[1] / (float)tex_height[t];
            uvTransform[t][3] = (half - mRdp->texture_tile[uv_tile].ult / 4.0f) / (float)tex_height[t];
            texClamp[t][0] = (tex_width2[t] - 0.5f) / (float)tex_width[t];
            texClamp[t][1] = (tex_height2[t] - 0.5f) / (float)tex_height[t];
        }

        float fogParams[4] = {};
        if (use_fog) {
            if (use_blend_color) {
                // Shroud/blend mode: constant factor from the fog alpha register
                fogParams[2] = mRdp->fog_color.a / 255.0f;
                fogParams[3] = 1.0f;
            } else if (mRsp->geometry_mode & G_FOG) {
                // Computed in the vertex shader from clip-space z/w
                fogParams[0] = (float)mRsp->fog_mul;
                fogParams[1] = (float)mRsp->fog_offset;
                fogParams[3] = 0.0f;
            } else {
                // Fog blender without G_FOG: legacy behavior used the vertex alpha
                fogParams[3] = 2.0f;
            }
        }

        // N64 LOD parameters: resolution scale for the UV derivatives, the
        // prim_lod_min clamp, and the texture detail mode (clamp/sharpen/detail)
        float lodParams[4] = {};
        {
            float resScale = 1.0f;
            if (mFbActive && mActiveFrameBuffer != mFrameBuffers.end()) {
                const FBInfo& fb = mActiveFrameBuffer->second;
                if (fb.resize && fb.orig_height != 0) {
                    resScale = (float)fb.applied_height / (float)fb.orig_height;
                }
            } else if (mNativeDimensions.height != 0) {
                resScale = (float)mCurDimensions.height / (float)mNativeDimensions.height;
            }
            lodParams[0] = resScale;
            lodParams[1] = mRdp->prim_lod_min / 256.0f;
            lodParams[2] = (float)((mRdp->other_mode_h >> G_MDSFT_TEXTDETAIL) & 3);
            // RGB framebuffer dither mode for the fragment shader, taken from the RDP's
            // per-primitive G_CD_* setting: 0=magic square, 1=bayer, 2=noise, 3=disable
            // (truncate only). 4 = feature off (no 5-bit quantization at all).
            lodParams[3] = mRgbDitherEnabled ? (float)((mRdp->other_mode_h >> G_MDSFT_RGBDITHER) & 3) : 4.0f;
        }

        // Palette bank offset + post-lookup filter mode for CI index textures
        float paletteParams[2][4] = {};
        if (palettized[0] || palettized[1]) {
            const bool pal_linear = (mRdp->other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT;
            const FilteringMode fm = mRapi->GetTextureFilter();
            const float mode = (!pal_linear || fm == FILTER_NONE) ? 0.0f : (fm == FILTER_THREE_POINT ? 2.0f : 1.0f);
            for (int t = 0; t < 2; t++) {
                if (!palettized[t]) {
                    continue;
                }
                const auto& ptile = mRdp->texture_tile[effective_tile[t]];
                paletteParams[t][0] = ptile.siz == G_IM_SIZ_4b ? (float)(ptile.palette * 16) : 0.0f;
                paletteParams[t][1] = mode;
            }
        }

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(__aarch64__)
        if (UniformArraysDiffer(uvTransform, mUvTransform, texClamp, mTextureClamp, fogParams, mFogParams,
                                paletteParams, mPaletteParams, lodParams, mLodParams)) {
#else
        if (memcmp(uvTransform, mUvTransform, sizeof(uvTransform)) != 0 ||
            memcmp(texClamp, mTextureClamp, sizeof(texClamp)) != 0 ||
            memcmp(fogParams, mFogParams, sizeof(fogParams)) != 0 ||
            memcmp(paletteParams, mPaletteParams, sizeof(paletteParams)) != 0 ||
            memcmp(lodParams, mLodParams, sizeof(lodParams)) != 0) {
#endif
            flushForSetup();
            memcpy(mUvTransform, uvTransform, sizeof(uvTransform));
            memcpy(mTextureClamp, texClamp, sizeof(texClamp));
            memcpy(mFogParams, fogParams, sizeof(fogParams));
            memcpy(mPaletteParams, paletteParams, sizeof(paletteParams));
            memcpy(mLodParams, lodParams, sizeof(lodParams));
        }
    }

    TriangleSetup setup{};
    setup.packing = { { usedTextures[0], usedTextures[1] }, (cc_options & SHADER_OPT(LIGHTING)) != 0,
                      comb->usedShade, use_alpha };
    setup.shouldAppend = true;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    setup.canReuse = canReuse && usedTextures[0] == comb->usedTextures[0] && usedTextures[1] == comb->usedTextures[1];
#if defined(GHOSTSHIP_RENDER96_LAZY_VERTICES) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
    constexpr auto texgenMask = SHADER_OPT(TEXGEN) | SHADER_OPT(TEXGEN_LINEAR) | SHADER_OPT(POINT_LIGHTING);
    setup.standardTexgenLighting = updateLighting && (cc_options & texgenMask) == SHADER_OPT(TEXGEN);
#endif
#endif
    return setup;
}

#ifdef GHOSTSHIP_SWITCH_DEKO3D
template <bool Normals, bool Alpha, size_t Count = 3, bool Textured = true>
static size_t PackShadedVertices(float* out, LoadedVertex* const vertices[Count], const uint8_t matrixSlots[Count]) {
    constexpr size_t shade = Textured ? 7 : 5;
    constexpr size_t stride = shade + 3 + Alpha;
    for (size_t i = 0; i < Count; ++i) {
        const auto& v = *vertices[i];
        float* vertex = out + i * stride;
        vertex[0] = v.x;
        vertex[1] = v.y;
        vertex[2] = v.z;
        vertex[3] = v.w;
        vertex[4] = (float)matrixSlots[i];
        if constexpr (Textured) {
            vertex[5] = v.u / 32.0f;
            vertex[6] = v.v / 32.0f;
        }
        if constexpr (Normals) {
            vertex[shade] = (float)v.normal[0];
            vertex[shade + 1] = (float)v.normal[1];
            vertex[shade + 2] = (float)v.normal[2];
        } else {
            vertex[shade] = v.color.r / 255.0f;
            vertex[shade + 1] = v.color.g / 255.0f;
            vertex[shade + 2] = v.color.b / 255.0f;
        }
        if constexpr (Alpha) {
            vertex[shade + 3] = v.color.a / 255.0f;
        }
    }
    return Count * stride;
}

static size_t PackSingleTextureShade(float* out, LoadedVertex* const vertices[3], const uint8_t matrixSlots[3],
                                     const Interpreter::TrianglePacking& packing) {
    if (packing.normalsInShade) {
        return packing.useAlpha ? PackShadedVertices<true, true>(out, vertices, matrixSlots)
                                : PackShadedVertices<true, false>(out, vertices, matrixSlots);
    }
    return packing.useAlpha ? PackShadedVertices<false, true>(out, vertices, matrixSlots)
                            : PackShadedVertices<false, false>(out, vertices, matrixSlots);
}
#endif

void Interpreter::AppendTriangle(LoadedVertex* const v_arr[3], const TrianglePacking& packing, bool clipLatched) {
    // The adjacent triangle run admits only commands that keep its framebuffer.
    if (!clipLatched) {
        const float yScale = mRapi->GetClipParameters().invertY ? -1.0f : 1.0f;
        if (yScale != mTransform.y_scale[0] && mBufVboNumTris > 0) {
            Flush();
        }
        mTransform.y_scale[0] = yScale;
    }

    // Map the triangle's matrix-history entries onto the per-draw palette,
    // flushing if the palette is full (the batch restarts with empty slots).
    uint8_t mtx_slots[3];
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    // The clip-state flush above may have cleared the current palette.
    int8_t sharedSlot = -1;
    if (mAdjacentTriangles.enabled) {
        const uint8_t history = v_arr[0]->mtx_slot;
        if (v_arr[1]->mtx_slot == history && v_arr[2]->mtx_slot == history) {
            sharedSlot = mBatchSlotForHistory[history];
        }
    }
    if (sharedSlot >= 0) {
        const auto slot = static_cast<uint8_t>(sharedSlot);
        mtx_slots[0] = slot;
        mtx_slots[1] = slot;
        mtx_slots[2] = slot;
    } else
#endif
    {
        for (int attempt = 0; attempt < 2; attempt++) {
            bool flushed = false;
            for (int k = 0; k < 3; k++) {
                const uint8_t h = v_arr[k]->mtx_slot;
                int8_t slot = mBatchSlotForHistory[h];
                if (slot < 0) {
                    if (mBatchMtxCount == GFX_MTX_PALETTE_SIZE) {
                        Flush();
                        flushed = true;
                        break;
                    }
                    slot = (int8_t)mBatchMtxCount++;
                    mBatchSlotForHistory[h] = slot;
                    memcpy(mTransform.mtx_palette[slot], mMtxHistory[h], sizeof(mTransform.mtx_palette[slot]));
                }
                mtx_slots[k] = (uint8_t)slot;
            }
            if (!flushed) {
                break;
            }
        }
    }

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    // Both single-texture layouts emit the same raw input UV pair.
    if (mAdjacentTriangles.enabled && (packing.usedTextures[0] != packing.usedTextures[1]) &&
        (packing.usedShade || packing.normalsInShade)) {
        const size_t start = mBufVboLen;
        mBufVboLen = start + PackSingleTextureShade(mBufVbo + start, v_arr, mtx_slots, packing);
    } else
#endif
    {
        for (int i = 0; i < 3; i++) {
            // Object-space position (or clip-space + identity matrix for rects);
            // the vertex shader applies the palette matrix, y flip and z convention.
            mBufVbo[mBufVboLen++] = v_arr[i]->x;
            mBufVbo[mBufVboLen++] = v_arr[i]->y;
            mBufVbo[mBufVboLen++] = v_arr[i]->z;
            mBufVbo[mBufVboLen++] = v_arr[i]->w;
            mBufVbo[mBufVboLen++] = (float)mtx_slots[i];

            // Raw RSP texture coordinates: the tile shift/origin/bilerp/size pipeline
            // runs in the vertex shader via the per-draw uv_transform uniforms, and
            // the clamp bounds are uniforms too.
            for (int t = 0; t < 2; t++) {
                if (!packing.usedTextures[t]) {
                    continue;
                }
                mBufVbo[mBufVboLen++] = v_arr[i]->u / 32.0f;
                mBufVbo[mBufVboLen++] = v_arr[i]->v / 32.0f;
            }

            // The fog factor is derived in the vertex shader (fog_params uniform);
            // nothing fog-related is packed per vertex anymore.

            // Grayscale color and all constant combiner inputs (prim, env, keys, K4/K5,
            // prim LOD fraction) are per-draw uniforms latched in LatchCombinerUniforms.
            // Shade is the only combiner source that still varies per vertex: it is
            // either the vertex color, or — under G_LIGHTING — the raw vertex normal
            // that the vertex shader turns into a lit color (and texgen UVs).
            if (packing.usedShade || packing.normalsInShade) {
                if (packing.normalsInShade) {
                    mBufVbo[mBufVboLen++] = (float)v_arr[i]->normal[0];
                    mBufVbo[mBufVboLen++] = (float)v_arr[i]->normal[1];
                    mBufVbo[mBufVboLen++] = (float)v_arr[i]->normal[2];
                } else {
                    mBufVbo[mBufVboLen++] = v_arr[i]->color.r / 255.0f;
                    mBufVbo[mBufVboLen++] = v_arr[i]->color.g / 255.0f;
                    mBufVbo[mBufVboLen++] = v_arr[i]->color.b / 255.0f;
                }
                if (packing.useAlpha) {
                    // Raw vertex alpha; the standard-fog "shade alpha = 1.0" override
                    // is applied in the vertex shader based on the fog mode.
                    mBufVbo[mBufVboLen++] = v_arr[i]->color.a / 255.0f;
                }
            }

            // The world-space position for point lighting is derived in the vertex
            // shader from the object-space position and the modelview columns.
        }
    }

    if (++mBufVboNumTris == MAX_TRI_BUFFER) {
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        sRender96PreparedCapacity = sRender96PreparedEnabled && sRender96Lazy.first != 0;
#endif
        Flush();
    }
}

void Interpreter::GfxSpGeometryMode(uint32_t clear, uint32_t set) {
    mRsp->geometry_mode &= ~clear;
    mRsp->geometry_mode |= set;
}

void Interpreter::GfxSpExtraGeometryMode(uint32_t clear, uint32_t set) {
    mRsp->extra_geometry_mode &= ~clear;
    mRsp->extra_geometry_mode |= set;
}

void Interpreter::AdjustVIewportOrScissor(XYWidthHeight* area) {
    if (!mFbActive) {
        // Adjust the y origin based on the y-inversion for the active framebuffer
        GfxClipParameters clipParameters = mRapi->GetClipParameters();
        // The CRT's deko3d game texture stores the inverted clip geometry in
        // vertically mirrored rows. Match those rows for viewport and scissor.
        if (clipParameters.invertY && !(mCrtFilterActive && mRendersToFb)) {
            area->y -= area->height;
        } else {
            area->y = mNativeDimensions.height - area->y;
        }

        area->width *= RATIO_X(mActiveFrameBuffer, mCurDimensions);
        area->height *= RATIO_Y(mActiveFrameBuffer, mCurDimensions);
        area->x *= RATIO_X(mActiveFrameBuffer, mCurDimensions);
        area->y *= RATIO_Y(mActiveFrameBuffer, mCurDimensions);

        if (!mRendersToFb || (!mCrtFilterActive && mMsaaLevel > 1 &&
                              mCurDimensions.width == mGameWindowViewport.width &&
                              mCurDimensions.height == mGameWindowViewport.height)) {
            area->x += mGameWindowViewport.x;
            area->y += mGfxCurrentWindowDimensions.height - (mGameWindowViewport.y + mGameWindowViewport.height);
        }
    } else {
        area->y = mActiveFrameBuffer->second.orig_height - area->y;

        if (mActiveFrameBuffer->second.resize) {
            area->width *= RATIO_X(mActiveFrameBuffer, mCurDimensions);
            area->height *= RATIO_Y(mActiveFrameBuffer, mCurDimensions);
            area->x *= RATIO_X(mActiveFrameBuffer, mCurDimensions);
            area->y *= RATIO_Y(mActiveFrameBuffer, mCurDimensions);
        }
    }
}

void Interpreter::CalcAndSetViewport(const F3DVp_t* viewport) {
    // 2 bits fraction
    float width = 2.0f * viewport->vscale[0] / 4.0f;
    float height = 2.0f * viewport->vscale[1] / 4.0f;
    float x = (viewport->vtrans[0] / 4.0f) - width / 2.0f;
    float y = ((viewport->vtrans[1] / 4.0f) + height / 2.0f);

    mRdp->viewport.x = x;
    mRdp->viewport.y = y;
    mRdp->viewport.width = width;
    mRdp->viewport.height = height;

    AdjustVIewportOrScissor(&mRdp->viewport);

    mRdp->viewport_or_scissor_changed = true;
}

void Interpreter::GfxSpMovememF3dex2(uint8_t index, uint8_t offset, const void* data) {
    switch (index) {
        case F3DEX2_G_MV_VIEWPORT:
            CalcAndSetViewport((const F3DVp_t*)data);
            break;
        case F3DEX2_G_MV_LIGHT: {
            int lightidx = offset / 24 - 2;
            if (lightidx >= 0 && lightidx <= MAX_LIGHTS) { // skip lookat
                // NOTE: reads out of bounds if it is an ambient light
                memcpy(mRsp->current_lights + lightidx, data, sizeof(F3DLight));
#ifdef GHOSTSHIP_SWITCH_DEKO3D
                mDirectionalLightingValid = false;
#endif
            } else if (lightidx < 0) {
                memcpy(mRsp->lookat + offset / 24, data, sizeof(F3DLight_t)); // TODO Light?
            }
            break;
        }
    }
}

void Interpreter::GfxSpMovememF3d(uint8_t index, uint8_t offset, const void* data) {
    switch (index) {
        case F3DEX_G_MV_VIEWPORT:
            CalcAndSetViewport((const F3DVp_t*)data);
            break;
        case F3DEX_G_MV_LOOKATY:
        case F3DEX_G_MV_LOOKATX:
            memcpy(mRsp->lookat + (index - F3DEX_G_MV_LOOKATY) / 2, data, sizeof(F3DLight_t));
            break;
        case F3DEX_G_MV_L0:
        case F3DEX_G_MV_L1:
        case F3DEX_G_MV_L2:
        case F3DEX_G_MV_L3:
        case F3DEX_G_MV_L4:
        case F3DEX_G_MV_L5:
        case F3DEX_G_MV_L6:
        case F3DEX_G_MV_L7:
            // NOTE: reads out of bounds if it is an ambient light
            memcpy(mRsp->current_lights + (index - F3DEX_G_MV_L0) / 2, data, sizeof(F3DLight_t));
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            mDirectionalLightingValid = false;
#endif
            break;
    }
}

void Interpreter::GfxSpMovewordF3dex2(uint8_t index, uint16_t offset, uintptr_t data) {
    switch (index) {
        case G_MW_NUMLIGHT:
            mRsp->current_num_lights = data / 24 + 1; // add ambient light
            mRsp->lights_changed = true;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            mDirectionalLightingValid = false;
#endif
            break;
        case G_MW_FOG:
            mRsp->fog_mul = (int16_t)(data >> 16);
            mRsp->fog_offset = (int16_t)data;
            break;
        case G_MW_SEGMENT: {
            int segNumber = offset / 4;
            mSegmentPointers[segNumber] = data;
        } break;
        case G_MW_SEGMENT_INTERP: {
            int segNumber = offset % 16;
            int segIndex = offset / 16;

            if (segIndex == mInterpolationIndex)
                mSegmentPointers[segNumber] = data;
        } break;
    }
}

void Interpreter::GfxSpMovewordF3d(uint8_t index, uint16_t offset, uintptr_t data) {
    switch (index) {
        case G_MW_NUMLIGHT:
            // Ambient light is included
            // The 31st bit is a flag that lights should be recalculated
            mRsp->current_num_lights = (data - 0x80000000U) / 32;
            mRsp->lights_changed = true;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            mDirectionalLightingValid = false;
#endif
            break;
        case G_MW_FOG:
            mRsp->fog_mul = (int16_t)(data >> 16);
            mRsp->fog_offset = (int16_t)data;
            break;
        case G_MW_SEGMENT: {
            int segNumber = offset / 4;
            mSegmentPointers[segNumber] = data;
        } break;
        case G_MW_SEGMENT_INTERP: {
            int segNumber = offset % 16;
            int segIndex = offset / 16;

            if (segIndex == mInterpolationIndex)
                mSegmentPointers[segNumber] = data;
        } break;
    }
}

void Interpreter::GfxSpTexture(uint16_t sc, uint16_t tc, uint8_t level, uint8_t tile, uint8_t on) {
    mRsp->texture_scaling_factor.s = sc;
    mRsp->texture_scaling_factor.t = tc;
    if (mRdp->first_tile_index != tile || mRsp->texture_level != level) {
        mRdp->textures_changed[0] = true;
        mRdp->textures_changed[1] = true;
    }

    mRsp->texture_level = level;
    mRdp->first_tile_index = tile;
}

void Interpreter::GfxDpSetScissor(uint32_t mode, uint32_t ulx, uint32_t uly, uint32_t lrx, uint32_t lry) {
    float x = ulx / 4.0f;
    float y = lry / 4.0f;
    float width = (lrx - ulx) / 4.0f;
    float height = (lry - uly) / 4.0f;

    mRdp->scissor.x = x;
    mRdp->scissor.y = y;
    mRdp->scissor.width = width;
    mRdp->scissor.height = height;

    AdjustVIewportOrScissor(&mRdp->scissor);

    mRdp->viewport_or_scissor_changed = true;
}

void Interpreter::GfxDpSetTextureImage(uint32_t format, uint32_t size, uint32_t width, const char* texPath,
                                       uint32_t texFlags, RawTexMetadata rawTexMetdata, const void* addr) {
    // fprintf(stderr, "GfxDpSetTextureImage: %s (width=%d; size=0x%X)\n",
    //         rawTexMetdata.resource ? rawTexMetdata.resource->GetInitData()->Path.c_str() : nullptr, width, size);
    mRdp->texture_to_load.addr = (const uint8_t*)addr;
    mRdp->texture_to_load.siz = size;
    mRdp->texture_to_load.width = width;
    mRdp->texture_to_load.tex_flags = texFlags;
    mRdp->texture_to_load.raw_tex_metadata = rawTexMetdata;
}

void Interpreter::GfxDpSetTile(uint8_t fmt, uint32_t siz, uint32_t line, uint32_t tmem, uint8_t tile, uint32_t palette,
                               uint32_t cmt, uint32_t maskt, uint32_t shiftt, uint32_t cms, uint32_t masks,
                               uint32_t shifts) {
    // OTRTODO:
    // SUPPORT_CHECK(tmem == 0 || tmem == 256);

    if (cms == G_TX_WRAP && masks == G_TX_NOMASK) {
        cms = G_TX_CLAMP;
    }
    if (cmt == G_TX_WRAP && maskt == G_TX_NOMASK) {
        cmt = G_TX_CLAMP;
    }

    mRdp->texture_tile[tile].palette = palette; // palette should set upper 4 bits of color index in 4b mode
    mRdp->texture_tile[tile].fmt = fmt;
    mRdp->texture_tile[tile].siz = siz;
    mRdp->texture_tile[tile].cms = cms;
    mRdp->texture_tile[tile].cmt = cmt;
    mRdp->texture_tile[tile].shifts = shifts;
    mRdp->texture_tile[tile].shiftt = shiftt;
    mRdp->texture_tile[tile].line_size_bytes = line * 8;

    mRdp->texture_tile[tile].tmem = tmem;
    // mRdp->texture_tile[tile].tmem_index = tmem / 256; // tmem is the 64-bit word offset, so 256 words means 2 kB

    mRdp->texture_tile[tile].tmem_index =
        tmem != 0; // assume one texture is loaded at address 0 and another texture at any other address

    mRdp->textures_changed[0] = true;
    mRdp->textures_changed[1] = true;
}

void Interpreter::GfxDpSetTileSize(uint8_t tile, uint16_t uls, uint16_t ult, uint16_t lrs, uint16_t lrt) {
    mRdp->texture_tile[tile].uls = uls;
    mRdp->texture_tile[tile].ult = ult;
    mRdp->texture_tile[tile].lrs = lrs;
    mRdp->texture_tile[tile].lrt = lrt;
    mRdp->textures_changed[0] = true;
    mRdp->textures_changed[1] = true;
}

void Interpreter::GfxDpLoadTlut(uint8_t tile, uint32_t high_index) {
    SUPPORT_CHECK(mRdp->texture_to_load.siz == G_IM_SIZ_16b);

    // The GPU palette texture mirrors the TLUT staging; rebuild it lazily
    mRdp->palette_texture_dirty = true;

    uint16_t tmem = mRdp->texture_tile[tile].tmem;
    const uint8_t* src = mRdp->texture_to_load.addr;
    uint32_t entryCount = high_index + 1;
    uint32_t byteCount = entryCount * 2;

    if (tmem >= 256) {
        // N64 TMEM palette area starts at tmem word 256. Each CI4 palette = 16 entries = 16 tmem words.
        uint32_t paletteByteOffset = (tmem - 256) * 2;

        if (high_index == 255 && paletteByteOffset == 0) {
            // CI8: full 256-entry palette spanning both halves
            memcpy(mRdp->palette_staging[0], src, 256);
            memcpy(mRdp->palette_staging[1], src + 256, 256);
            mRdp->palettes[0] = mRdp->palette_staging[0];
            mRdp->palettes[1] = mRdp->palette_staging[1];
            mRdp->palette_dram_addr[0] = src;
            mRdp->palette_dram_addr[1] = src + 256;
        } else if (paletteByteOffset < 256) {
            // Palettes 0-7 range
            uint32_t copyLen = (paletteByteOffset + byteCount <= 256) ? byteCount : (256 - paletteByteOffset);
            memcpy(mRdp->palette_staging[0] + paletteByteOffset, src, copyLen);
            mRdp->palettes[0] = mRdp->palette_staging[0];
            mRdp->palette_dram_addr[0] = src;
        } else {
            // Palettes 8-15 range
            uint32_t offset = paletteByteOffset - 256;
            uint32_t copyLen = (offset + byteCount <= 256) ? byteCount : (256 - offset);
            memcpy(mRdp->palette_staging[1] + offset, src, copyLen);
            mRdp->palettes[1] = mRdp->palette_staging[1];
            mRdp->palette_dram_addr[1] = src;
        }
    } else {
        // tmem < 256: non-standard location, fall back to direct pointer
        mRdp->palettes[1] = src;
        mRdp->palette_dram_addr[1] = src;
    }
}

void Interpreter::GfxDpLoadBlock(uint8_t tile, uint32_t uls, uint32_t ult, uint32_t lrs, uint32_t dxt) {
    SUPPORT_CHECK(uls == 0);
    SUPPORT_CHECK(ult == 0);

    // The lrs field rather seems to be number of pixels to load
    uint32_t word_size_shift = 0;
    switch (mRdp->texture_to_load.siz) {
        case G_IM_SIZ_4b:
            word_size_shift = -1;
            break;
        case G_IM_SIZ_8b:
            word_size_shift = 0;
            break;
        case G_IM_SIZ_16b:
            word_size_shift = 1;
            break;
        case G_IM_SIZ_32b:
            word_size_shift = 2;
            break;
    }
    uint32_t orig_size_bytes =
        word_size_shift > 0 ? (lrs + 1) << word_size_shift : (lrs + 1) >> (-(int64_t)word_size_shift);
    uint32_t size_bytes = orig_size_bytes;
    if (mRdp->texture_to_load.raw_tex_metadata.h_byte_scale != 1 ||
        mRdp->texture_to_load.raw_tex_metadata.v_pixel_scale != 1) {
        size_bytes *= mRdp->texture_to_load.raw_tex_metadata.h_byte_scale;
        size_bytes *= mRdp->texture_to_load.raw_tex_metadata.v_pixel_scale;
    }
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].orig_size_bytes = orig_size_bytes;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes = size_bytes;
    // Compute actual per-line DRAM stride from SetTextureImage width when available.
    // The standard gDPLoadTextureBlock macro sets width=1, but manually-built DL
    // commands may set the real pixel width.
    uint32_t actual_line_bytes = size_bytes;
    const RawTexMetadata& blkMeta = mRdp->texture_to_load.raw_tex_metadata;
    bool blkHd = blkMeta.h_byte_scale != 1 || blkMeta.v_pixel_scale != 1;
    if (mRdp->texture_to_load.width > 1 && blkHd && blkMeta.height > 0 && size_bytes % blkMeta.height == 0) {
        // HD-upscaled textures report a sentinel SetTextureImage width, so the per-line stride
        // derived from it is bogus. The resource's stored height is authoritative.
        actual_line_bytes = size_bytes / blkMeta.height;
    } else if (mRdp->texture_to_load.width > 1) {
        uint32_t candidate;
        switch (mRdp->texture_to_load.siz) {
            case G_IM_SIZ_4b:
                candidate = (mRdp->texture_to_load.width + 1) / 2;
                break;
            case G_IM_SIZ_8b:
                candidate = mRdp->texture_to_load.width;
                break;
            case G_IM_SIZ_16b:
                candidate = mRdp->texture_to_load.width * 2;
                break;
            case G_IM_SIZ_32b:
                candidate = mRdp->texture_to_load.width * 4;
                break;
            default:
                candidate = mRdp->texture_to_load.width;
                break;
        }
        if (candidate > 0 && candidate < size_bytes && size_bytes % candidate == 0) {
            actual_line_bytes = candidate;
        }
    }
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes = actual_line_bytes;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes = actual_line_bytes;
    // assert(size_bytes <= 4096 && "bug: too big texture");
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].tex_flags = mRdp->texture_to_load.tex_flags;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata = mRdp->texture_to_load.raw_tex_metadata;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr = mRdp->texture_to_load.addr;
    // fprintf(stderr, "GfxDpLoadBlock: line_size = 0x%x; orig = 0x%x; bpp=%d; lrs=%d\n", size_bytes,
    // orig_size_bytes,
    //         mRdp->texture_to_load.siz, lrs);

    // Record the load in the TMEM journal (LoadBlock copies are linear in DRAM)
    {
        RDP::TmemLoadEntry& entry = mRdp->tmem_loads[mRdp->tmem_load_head];
        entry.tmem_word = mRdp->texture_tile[tile].tmem;
        entry.size_words = (orig_size_bytes + 7) / 8;
        entry.dram_addr = mRdp->texture_to_load.addr;
        entry.linear = true;
        mRdp->tmem_load_head = (mRdp->tmem_load_head + 1) % RDP::TMEM_JOURNAL_SIZE;
    }

    const std::string_view texPath =
        mRdp->texture_to_load.raw_tex_metadata.resource != nullptr
            ? GetBaseTexturePath(mRdp->texture_to_load.raw_tex_metadata.resource->GetInitData()->Path)
            : std::string_view{};
    auto maskedTextureIter = mMaskedTextures.find(texPath);
    if (maskedTextureIter != mMaskedTextures.end()) {
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].masked = true;
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].blended =
            maskedTextureIter->second.replacementData != nullptr;
    } else {
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].masked = false;
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].blended = false;
    }

    mRdp->textures_changed[mRdp->texture_tile[tile].tmem_index] = true;
}

void Interpreter::GfxDpLoadTile(uint8_t tile, uint32_t uls, uint32_t ult, uint32_t lrs, uint32_t lrt) {
    SUPPORT_CHECK(tile == G_TX_LOADTILE);

    uint32_t word_size_shift = 0;
    switch (mRdp->texture_to_load.siz) {
        case G_IM_SIZ_4b:
            word_size_shift = 0;
            break;
        case G_IM_SIZ_8b:
            word_size_shift = 0;
            break;
        case G_IM_SIZ_16b:
            word_size_shift = 1;
            break;
        case G_IM_SIZ_32b:
            word_size_shift = 2;
            break;
    }

    uint32_t offset_x = uls >> G_TEXTURE_IMAGE_FRAC;
    uint32_t offset_y = ult >> G_TEXTURE_IMAGE_FRAC;
    uint32_t tile_width = ((lrs - uls) >> G_TEXTURE_IMAGE_FRAC) + 1;
    uint32_t tile_height = ((lrt - ult) >> G_TEXTURE_IMAGE_FRAC) + 1;
    uint32_t full_image_width = mRdp->texture_to_load.width;

    uint32_t offset_x_in_bytes = offset_x << word_size_shift;
    uint32_t tile_line_size_bytes = tile_width << word_size_shift;
    uint32_t full_image_line_size_bytes = full_image_width << word_size_shift;

    uint32_t orig_size_bytes = tile_line_size_bytes * tile_height;
    uint32_t size_bytes = orig_size_bytes;
    uint32_t start_offset_bytes = full_image_line_size_bytes * offset_y + offset_x_in_bytes;

    float h_byte_scale = mRdp->texture_to_load.raw_tex_metadata.h_byte_scale;
    float v_pixel_scale = mRdp->texture_to_load.raw_tex_metadata.v_pixel_scale;

    if (h_byte_scale != 1 || v_pixel_scale != 1) {
        start_offset_bytes = h_byte_scale * (v_pixel_scale * offset_y * full_image_line_size_bytes + offset_x_in_bytes);
        size_bytes *= h_byte_scale * v_pixel_scale;
        full_image_line_size_bytes *= h_byte_scale;
        tile_line_size_bytes *= h_byte_scale;
    }

    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].orig_size_bytes = orig_size_bytes;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].size_bytes = size_bytes;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].full_image_line_size_bytes = full_image_line_size_bytes;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].line_size_bytes = tile_line_size_bytes;

    //    assert(size_bytes <= 4096 && "bug: too big texture");
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].tex_flags = mRdp->texture_to_load.tex_flags;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].raw_tex_metadata = mRdp->texture_to_load.raw_tex_metadata;
    mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].addr = mRdp->texture_to_load.addr + start_offset_bytes;

    // Record the load in the TMEM journal. A LoadTile covering the full image
    // width is contiguous in DRAM (rows are adjacent) — Paper Mario loads its
    // mip levels this way via gDPLoadMultiTile. Sub-rect loads are strided and
    // stay non-linear, so the mip importer cannot address into them.
    {
        RDP::TmemLoadEntry& entry = mRdp->tmem_loads[mRdp->tmem_load_head];
        entry.tmem_word = mRdp->texture_tile[tile].tmem;
        entry.size_words = (orig_size_bytes + 7) / 8;
        entry.dram_addr = mRdp->texture_to_load.addr + start_offset_bytes;
        entry.linear = tile_line_size_bytes == full_image_line_size_bytes;
        mRdp->tmem_load_head = (mRdp->tmem_load_head + 1) % RDP::TMEM_JOURNAL_SIZE;
    }

    const std::string_view texPath =
        mRdp->texture_to_load.raw_tex_metadata.resource != nullptr
            ? GetBaseTexturePath(mRdp->texture_to_load.raw_tex_metadata.resource->GetInitData()->Path)
            : std::string_view{};
    auto maskedTextureIter = mMaskedTextures.find(texPath);
    if (maskedTextureIter != mMaskedTextures.end()) {
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].masked = true;
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].blended =
            maskedTextureIter->second.replacementData != nullptr;
    } else {
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].masked = false;
        mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index].blended = false;
    }

    mRdp->texture_tile[tile].uls = uls;
    mRdp->texture_tile[tile].ult = ult;
    mRdp->texture_tile[tile].lrs = lrs;
    mRdp->texture_tile[tile].lrt = lrt;

    mRdp->textures_changed[mRdp->texture_tile[tile].tmem_index] = true;
}

/*static uint8_t color_comb_component(uint32_t v) {
    switch (v) {
        case G_CCMUX_TEXEL0:
            return CC_TEXEL0;
        case G_CCMUX_TEXEL1:
            return CC_TEXEL1;
        case G_CCMUX_PRIMITIVE:
            return CC_PRIM;
        case G_CCMUX_SHADE:
            return CC_SHADE;
        case G_CCMUX_ENVIRONMENT:
            return CC_ENV;
        case G_CCMUX_TEXEL0_ALPHA:
            return CC_TEXEL0A;
        case G_CCMUX_LOD_FRACTION:
            return CC_LOD;
        default:
            return CC_0;
    }
}

static inline uint32_t color_comb(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return color_comb_component(a) |
           (color_comb_component(b) << 3) |
           (color_comb_component(c) << 6) |
           (color_comb_component(d) << 9);
}

static void GfxDpSetCombineMode(uint32_t rgb, uint32_t alpha) {
    mRdp->combine_mode = rgb | (alpha << 12);
}*/

void Interpreter::GfxDpSetCombineMode(uint32_t rgb, uint32_t alpha, uint32_t rgb_cyc2, uint32_t alpha_cyc2) {
    mRdp->combine_mode = rgb | (alpha << 16) | ((uint64_t)rgb_cyc2 << 28) | ((uint64_t)alpha_cyc2 << 44);
}

static inline uint32_t color_comb(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a & 0xf) | ((b & 0xf) << 4) | ((c & 0x1f) << 8) | ((d & 7) << 13);
}

static inline uint32_t alpha_comb(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a & 7) | ((b & 7) << 3) | ((c & 7) << 6) | ((d & 7) << 9);
}

// Sign-extend a 9-bit value (used for G_SETCONVERT K0..K5).
static inline int16_t sign_extend_9(uint32_t v) {
    return (int16_t)((v & 0x100) ? (int32_t)(v | 0xFFFFFE00u) : (int32_t)v);
}

// Combiner constants are uniforms latched at flush time, so a register write
// that would change the value mid-batch has to flush the pending triangles first.
void Interpreter::FlushIfRegisterChanges(const RGBA& reg, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (mBufVboNumTris > 0 && (reg.r != r || reg.g != g || reg.b != b || reg.a != a)) {
        Flush();
    }
}

void Interpreter::GfxDpSetGrayscaleColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FlushIfRegisterChanges(mRdp->grayscale_color, r, g, b, a);
    mRdp->grayscale_color.r = r;
    mRdp->grayscale_color.g = g;
    mRdp->grayscale_color.b = b;
    mRdp->grayscale_color.a = a;
}

void Interpreter::GfxDpSetEnvColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FlushIfRegisterChanges(mRdp->env_color, r, g, b, a);
    mRdp->env_color.r = r;
    mRdp->env_color.g = g;
    mRdp->env_color.b = b;
    mRdp->env_color.a = a;
}

void Interpreter::GfxDpSetPrimColor(uint8_t m, uint8_t l, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (mBufVboNumTris > 0 && (mRdp->prim_lod_fraction != l || mRdp->prim_lod_min != m)) {
        Flush();
    }
    FlushIfRegisterChanges(mRdp->prim_color, r, g, b, a);
    mRdp->prim_lod_fraction = l;
    mRdp->prim_lod_min = m;
    mRdp->prim_color.r = r;
    mRdp->prim_color.g = g;
    mRdp->prim_color.b = b;
    mRdp->prim_color.a = a;
}

void Interpreter::GfxDpSetFogColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FlushIfRegisterChanges(mRdp->fog_color, r, g, b, a);
    mRdp->fog_color.r = r;
    mRdp->fog_color.g = g;
    mRdp->fog_color.b = b;
    mRdp->fog_color.a = a;
}

void Interpreter::GfxDpSetBlendColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FlushIfRegisterChanges(mRdp->blend_color, r, g, b, a);
    mRdp->blend_color.r = r;
    mRdp->blend_color.g = g;
    mRdp->blend_color.b = b;
    mRdp->blend_color.a = a;
}

void Interpreter::GfxDpSetFillColor(uint32_t packed_color) {
    uint16_t col16 = (uint16_t)packed_color;
    uint32_t r = col16 >> 11;
    uint32_t g = (col16 >> 6) & 0x1f;
    uint32_t b = (col16 >> 1) & 0x1f;
    uint32_t a = col16 & 1;
    mRdp->fill_color.r = SCALE_5_8(r);
    mRdp->fill_color.g = SCALE_5_8(g);
    mRdp->fill_color.b = SCALE_5_8(b);
    mRdp->fill_color.a = a * 255;
}

void Interpreter::GfxDrawRectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry) {
    uint32_t saved_other_mode_h = mRdp->other_mode_h;
    uint32_t cycle_type = (mRdp->other_mode_h & (3U << G_MDSFT_CYCLETYPE));

    if (cycle_type == G_CYC_COPY) {
        mRdp->other_mode_h = (mRdp->other_mode_h & ~(3U << G_MDSFT_TEXTFILT)) | G_TF_POINT;
    }

    // U10.2 coordinates
    float ulxf = ulx;
    float ulyf = uly;
    float lrxf = lrx;
    float lryf = lry;

    ulxf = ulxf / (4.0f * HALF_SCREEN_WIDTH(mActiveFrameBuffer)) - 1.0f;
    ulyf = -(ulyf / (4.0f * HALF_SCREEN_HEIGHT(mActiveFrameBuffer))) + 1.0f;
    lrxf = lrxf / (4.0f * HALF_SCREEN_WIDTH(mActiveFrameBuffer)) - 1.0f;
    lryf = -(lryf / (4.0f * HALF_SCREEN_HEIGHT(mActiveFrameBuffer))) + 1.0f;

    ulxf = AdjXForAspectRatio(ulxf);
    lrxf = AdjXForAspectRatio(lrxf);

    struct LoadedVertex* ul = &mRsp->loaded_vertices[MAX_VERTICES + 0];
    struct LoadedVertex* ll = &mRsp->loaded_vertices[MAX_VERTICES + 1];
    struct LoadedVertex* lr = &mRsp->loaded_vertices[MAX_VERTICES + 2];
    struct LoadedVertex* ur = &mRsp->loaded_vertices[MAX_VERTICES + 3];

    // Final clip coordinates pass through the identity palette entry
    const uint8_t identity_slot = GetIdentityMtxSlot();

    ul->x = ulxf;
    ul->y = ulyf;
    ul->z = -1.0f;
    ul->w = 1.0f;
    ul->mtx_slot = identity_slot;

    ll->x = ulxf;
    ll->y = lryf;
    ll->z = -1.0f;
    ll->w = 1.0f;
    ll->mtx_slot = identity_slot;

    lr->x = lrxf;
    lr->y = lryf;
    lr->z = -1.0f;
    lr->w = 1.0f;
    lr->mtx_slot = identity_slot;

    ur->x = lrxf;
    ur->y = ulyf;
    ur->z = -1.0f;
    ur->w = 1.0f;
    ur->mtx_slot = identity_slot;

    // The coordinates for texture rectangle shall bypass the viewport setting
    struct XYWidthHeight default_viewport;
    if (!mFbActive) {
        default_viewport = { 0, (int16_t)mNativeDimensions.height, mNativeDimensions.width, mNativeDimensions.height };
    } else {
        default_viewport = { 0, (int16_t)mActiveFrameBuffer->second.orig_height, mActiveFrameBuffer->second.orig_width,
                             mActiveFrameBuffer->second.orig_height };
    }

    struct XYWidthHeight viewport_saved = mRdp->viewport;
    uint32_t geometry_mode_saved = mRsp->geometry_mode;

    AdjustVIewportOrScissor(&default_viewport);

    mRdp->viewport = default_viewport;
    mRdp->viewport_or_scissor_changed = true;
    mRsp->geometry_mode = 0;

    GfxSpTri1(MAX_VERTICES + 0, MAX_VERTICES + 1, MAX_VERTICES + 3, true);
    GfxSpTri1(MAX_VERTICES + 1, MAX_VERTICES + 2, MAX_VERTICES + 3, true);

    mRsp->geometry_mode = geometry_mode_saved;
    mRdp->viewport = viewport_saved;
    mRdp->viewport_or_scissor_changed = true;

    if (cycle_type == G_CYC_COPY) {
        mRdp->other_mode_h = saved_other_mode_h;
    }
}

void Interpreter::GfxDpTextureRectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry, uint8_t tile, int16_t uls,
                                        int16_t ult, int16_t dsdx, int16_t dtdy, bool flip) {
    // printf("render %d at %d\n", tile, lrx);
    uint64_t saved_combine_mode = mRdp->combine_mode;
    if ((mRdp->other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_COPY) {
        // Per RDP Command Summary Set Tile's shift s and this dsdx should be set to 4 texels
        // Divide by 4 to get 1 instead
        dsdx >>= 2;

        // Color combiner is turned off in copy mode
        GfxDpSetCombineMode(color_comb(0, 0, 0, G_CCMUX_TEXEL0), alpha_comb(0, 0, 0, G_ACMUX_TEXEL0), 0, 0);

        // Per documentation one extra pixel is added in this modes to each edge
        lrx += 1 << 2;
        lry += 1 << 2;
    }

    // uls and ult are S10.5
    // dsdx and dtdy are S5.10
    // lrx, lry, ulx, uly are U10.2
    // lrs, lrt are S10.5
    if (flip) {
        dsdx = -dsdx;
        dtdy = -dtdy;
    }
    int16_t width = !flip ? lrx - ulx : lry - uly;
    int16_t height = !flip ? lry - uly : lrx - ulx;
    float lrs = ((uls << 7) + dsdx * width) >> 7;
    float lrt = ((ult << 7) + dtdy * height) >> 7;

    LoadedVertex* ul = &mRsp->loaded_vertices[MAX_VERTICES + 0];
    LoadedVertex* ll = &mRsp->loaded_vertices[MAX_VERTICES + 1];
    LoadedVertex* lr = &mRsp->loaded_vertices[MAX_VERTICES + 2];
    LoadedVertex* ur = &mRsp->loaded_vertices[MAX_VERTICES + 3];
    ul->u = uls;
    ul->v = ult;
    lr->u = lrs;
    lr->v = lrt;
    if (!flip) {
        ll->u = uls;
        ll->v = lrt;
        ur->u = lrs;
        ur->v = ult;
    } else {
        ll->u = lrs;
        ll->v = ult;
        ur->u = uls;
        ur->v = lrt;
    }

    uint8_t saved_tile = mRdp->first_tile_index;
    if (saved_tile != tile) {
        mRdp->textures_changed[0] = true;
        mRdp->textures_changed[1] = true;
    }
    mRdp->first_tile_index = tile;

    GfxDrawRectangle(ulx, uly, lrx, lry);
    if (saved_tile != tile) {
        mRdp->textures_changed[0] = true;
        mRdp->textures_changed[1] = true;
    }
    mRdp->first_tile_index = saved_tile;
    mRdp->combine_mode = saved_combine_mode;
}

void Interpreter::GfxDpImageRectangle(int32_t tile, int32_t w, int32_t h, int32_t ulx, int32_t uly, int16_t uls,
                                      int16_t ult, int32_t lrx, int32_t lry, int16_t lrs, int16_t lrt) {

    LoadedVertex* ul = &mRsp->loaded_vertices[MAX_VERTICES + 0];
    LoadedVertex* ll = &mRsp->loaded_vertices[MAX_VERTICES + 1];
    LoadedVertex* lr = &mRsp->loaded_vertices[MAX_VERTICES + 2];
    LoadedVertex* ur = &mRsp->loaded_vertices[MAX_VERTICES + 3];
    ul->u = uls * 32;
    ul->v = ult * 32;
    lr->u = lrs * 32;
    lr->v = lrt * 32;
    ll->u = uls * 32;
    ll->v = lrt * 32;
    ur->u = lrs * 32;
    ur->v = ult * 32;

    // ensure we have the correct texture size, format and starting position
    mRdp->texture_tile[tile].siz = G_IM_SIZ_8b;
    mRdp->texture_tile[tile].fmt = G_IM_FMT_RGBA;
    mRdp->texture_tile[tile].cms = 0;
    mRdp->texture_tile[tile].cmt = 0;
    mRdp->texture_tile[tile].shifts = 0;
    mRdp->texture_tile[tile].shiftt = 0;
    mRdp->texture_tile[tile].uls = 0 * 4;
    mRdp->texture_tile[tile].ult = 0 * 4;
    mRdp->texture_tile[tile].lrs = w * 4;
    mRdp->texture_tile[tile].lrt = h * 4;
    mRdp->texture_tile[tile].line_size_bytes = w << (mRdp->texture_tile[tile].siz >> 1);

    auto& loadtex = mRdp->loaded_texture[mRdp->texture_tile[tile].tmem_index];
    loadtex.full_image_line_size_bytes = loadtex.line_size_bytes = mRdp->texture_tile[tile].line_size_bytes;
    loadtex.size_bytes = loadtex.orig_size_bytes = loadtex.line_size_bytes * h;

    uint8_t saved_tile = mRdp->first_tile_index;
    if (saved_tile != tile) {
        mRdp->textures_changed[0] = true;
        mRdp->textures_changed[1] = true;
    }
    mRdp->first_tile_index = tile;

    GfxDrawRectangle(ulx, uly, lrx, lry);
    if (saved_tile != tile) {
        mRdp->textures_changed[0] = true;
        mRdp->textures_changed[1] = true;
    }
    mRdp->first_tile_index = saved_tile;
}

void Interpreter::GfxDpFillRectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry) {
    if (mRdp->color_image_address == mRdp->z_buf_address) {
        // Fullscreen Z clears are redundant — already done by glClear at frame start.
        bool isFullScreen = (ulx <= 0 && uly <= 0 && lrx >= (int32_t)(mNativeDimensions.width - 1) * 4 &&
                             lry >= (int32_t)(mNativeDimensions.height - 1) * 4);
        if (isFullScreen) {
            return;
        }

        // Partial depth clear (e.g. HUD model regions): clear the actual depth buffer
        // via a scissored depth clear instead of drawing a colored rect to the color buffer.
        Flush();

        // Convert U10.2 coords to pixel coords and add +1 pixel for fill mode
        int32_t expanded_lrx = lrx + (1 << 2);
        int32_t expanded_lry = lry + (1 << 2);
        float x = ulx / 4.0f;
        float y = expanded_lry / 4.0f;
        float w = (expanded_lrx - ulx) / 4.0f;
        float h = (expanded_lry - uly) / 4.0f;

        struct XYWidthHeight area;
        area.x = (int16_t)x;
        area.y = (int16_t)y;
        area.width = (uint32_t)w;
        area.height = (uint32_t)h;
        AdjustVIewportOrScissor(&area);

        mRapi->ClearDepthRegion(area.x, area.y, area.width, area.height);
        return;
    }
    uint32_t mode = (mRdp->other_mode_h & (3U << G_MDSFT_CYCLETYPE));

    // Expand fullscreen fill rects to cover widescreen viewports.
    // Without this, screen clears and fades only cover the native 4:3 area.
    if (ulx == 0 && uly == 0) {
        bool isFullScreen = (lrx == ((int32_t)(mNativeDimensions.width - 1) * 4) &&
                             lry == ((int32_t)(mNativeDimensions.height - 1) * 4));
        if (isFullScreen) {
            ulx = -1024;
            uly = -1024;
            lrx = 2048;
            lry = 2048;
        }
    }

    if (mode == G_CYC_COPY || mode == G_CYC_FILL) {
        // Per documentation one extra pixel is added in this modes to each edge
        lrx += 1 << 2;
        lry += 1 << 2;
    }

    for (int i = MAX_VERTICES; i < MAX_VERTICES + 4; i++) {
        LoadedVertex* v = &mRsp->loaded_vertices[i];
        v->color = mRdp->fill_color;
    }

    uint64_t saved_combine_mode = mRdp->combine_mode;

    if (mode == G_CYC_FILL) {
        GfxDpSetCombineMode(color_comb(0, 0, 0, G_CCMUX_SHADE), alpha_comb(0, 0, 0, G_ACMUX_SHADE), 0, 0);
    }

    GfxDrawRectangle(ulx, uly, lrx, lry);
    mRdp->combine_mode = saved_combine_mode;
}

void Interpreter::GfxDpSetZImage(void* zBufAddr) {
    mRdp->z_buf_address = zBufAddr;
}

void Interpreter::GfxDpSetColorImage(uint32_t format, uint32_t size, uint32_t width, void* address) {
    mRdp->color_image_address = address;
}

void Interpreter::GfxSpSetOtherMode(uint32_t shift, uint32_t num_bits, uint64_t mode) {
    uint64_t mask = (((uint64_t)1 << num_bits) - 1) << shift;
    uint64_t om = mRdp->other_mode_l | ((uint64_t)mRdp->other_mode_h << 32);
    om = (om & ~mask) | mode;
    mRdp->other_mode_l = (uint32_t)om;
    mRdp->other_mode_h = (uint32_t)(om >> 32);
}

void Interpreter::GfxDpSetOtherMode(uint32_t h, uint32_t l) {
    mRdp->other_mode_h = h;
    mRdp->other_mode_l = l;
}

void Interpreter::Gfxs2dexBgCopy(F3DuObjBg* bg) {
    /*
    bg->b.imageX = 0;
    bg->b.imageW = width * 4;
    bg->b.frameX = frameX * 4;
    bg->b.imageY = 0;
    bg->b.imageH = height * 4;
    bg->b.frameY = frameY * 4;
    bg->b.imagePtr = source;
    bg->b.imageLoad = G_BGLT_LOADTILE;
    bg->b.imageFmt = fmt;
    bg->b.imageSiz = siz;
    bg->b.imagePal = 0;
    bg->b.imageFlip = 0;
    */

    uintptr_t data = (uintptr_t)bg->b.imagePtr;

    uint32_t texFlags = 0;
    RawTexMetadata rawTexMetadata = {};

    if ((bool)gfx_check_image_signature((char*)data)) {
        std::shared_ptr<Fast::Texture> tex =
            std::static_pointer_cast<Fast::Texture>(mResourceManager->LoadResourceProcess((char*)data));
        texFlags = tex->Flags;
        rawTexMetadata.width = tex->Width;
        rawTexMetadata.height = tex->Height;
        rawTexMetadata.h_byte_scale = tex->HByteScale;
        rawTexMetadata.v_pixel_scale = tex->VPixelScale;
        rawTexMetadata.type = tex->Type;
        rawTexMetadata.resource = tex;
        data = (uintptr_t) reinterpret_cast<char*>(tex->ImageData);
    }

    s16 dsdx = 4 << 10;
    s16 uls = bg->b.imageX << 3;
    // Flip flag only flips horizontally
    if (bg->b.imageFlip == G_BG_FLAG_FLIPS) {
        dsdx = -dsdx;
        uls = (bg->b.imageW - bg->b.imageX) << 3;
    }

    SUPPORT_CHECK(bg->b.imageSiz == G_IM_SIZ_16b);
    GfxDpSetTextureImage(G_IM_FMT_RGBA, G_IM_SIZ_16b, 0, nullptr, texFlags, rawTexMetadata, (void*)data);
    GfxDpSetTile(G_IM_FMT_RGBA, G_IM_SIZ_16b, 0, 0, G_TX_LOADTILE, 0, 0, 0, 0, 0, 0, 0);
    GfxDpLoadBlock(G_TX_LOADTILE, 0, 0, (bg->b.imageW * bg->b.imageH >> 4) - 1, 0);
    GfxDpSetTile(bg->b.imageFmt, G_IM_SIZ_16b, bg->b.imageW >> 4, 0, G_TX_RENDERTILE, bg->b.imagePal, 0, 0, 0, 0, 0, 0);
    GfxDpSetTileSize(G_TX_RENDERTILE, 0, 0, bg->b.imageW, bg->b.imageH);
    GfxDpTextureRectangle(bg->b.frameX, bg->b.frameY, bg->b.frameX + bg->b.imageW - 4, bg->b.frameY + bg->b.imageH - 4,
                          G_TX_RENDERTILE, uls, bg->b.imageY << 3, dsdx, 1 << 10, false);
}

void Interpreter::Gfxs2dexBg1cyc(F3DuObjBg* bg) {
    uintptr_t data = (uintptr_t)bg->b.imagePtr;

    uint32_t texFlags = 0;
    RawTexMetadata rawTexMetadata = {};

    if ((bool)gfx_check_image_signature((char*)data)) {
        std::shared_ptr<Fast::Texture> tex =
            std::static_pointer_cast<Fast::Texture>(mResourceManager->LoadResourceProcess((char*)data));
        texFlags = tex->Flags;
        rawTexMetadata.width = tex->Width;
        rawTexMetadata.height = tex->Height;
        rawTexMetadata.h_byte_scale = tex->HByteScale;
        rawTexMetadata.v_pixel_scale = tex->VPixelScale;
        rawTexMetadata.type = tex->Type;
        rawTexMetadata.resource = tex;
        data = (uintptr_t) reinterpret_cast<char*>(tex->ImageData);
    }

    // TODO: Implement bg scaling correctly
    s16 uls = bg->b.imageX >> 2;
    s16 lrs = bg->b.imageW >> 2;

    s16 dsdxRect = 1 << 10;
    s16 ulsRect = bg->b.imageX << 3;
    // Flip flag only flips horizontally
    if (bg->b.imageFlip == G_BG_FLAG_FLIPS) {
        dsdxRect = -dsdxRect;
        ulsRect = (bg->b.imageW - bg->b.imageX) << 3;
    }

    GfxDpSetTextureImage(bg->b.imageFmt, bg->b.imageSiz, bg->b.imageW >> 2, nullptr, texFlags, rawTexMetadata,
                         (void*)data);
    GfxDpSetTile(bg->b.imageFmt, bg->b.imageSiz, 0, 0, G_TX_LOADTILE, 0, 0, 0, 0, 0, 0, 0);
    GfxDpLoadBlock(G_TX_LOADTILE, 0, 0, (bg->b.imageW * bg->b.imageH >> 4) - 1, 0);
    GfxDpSetTile(bg->b.imageFmt, bg->b.imageSiz, (((lrs - uls) * bg->b.imageSiz) + 7) >> 3, 0, G_TX_RENDERTILE,
                 bg->b.imagePal, 0, 0, 0, 0, 0, 0);
    GfxDpSetTileSize(G_TX_RENDERTILE, 0, 0, bg->b.imageW, bg->b.imageH);

    GfxDpTextureRectangle(bg->b.frameX, bg->b.frameY, bg->b.frameW, bg->b.frameH, G_TX_RENDERTILE, ulsRect,
                          bg->b.imageY << 3, dsdxRect, 1 << 10, false);
}

void Interpreter::Gfxs2dexRecyCopy(F3DuObjSprite* spr) {
    s16 dsdx = 4 << 10;
    [[maybe_unused]] s16 uls = spr->s.objX << 3;
    // Flip flag only flips horizontally
    if (spr->s.imageFlags == G_BG_FLAG_FLIPS) {
        dsdx = -dsdx;
        uls = (spr->s.imageW - spr->s.objX) << 3;
    }

    int realX = spr->s.objX >> 2;
    int realY = spr->s.objY >> 2;
    int realW = (((spr->s.imageW)) >> 5);
    int realH = (((spr->s.imageH)) >> 5);
    float realSW = spr->s.scaleW / 1024.0f;
    float realSH = spr->s.scaleH / 1024.0f;

    int testX = (realX + (realW / realSW));
    int testY = (realY + (realH / realSH));

    GfxDpTextureRectangle(realX << 2, realY << 2, testX << 2, testY << 2, G_TX_RENDERTILE,
                          (s32)mRdp->texture_tile[0].uls << 3, (s32)mRdp->texture_tile[0].ult << 3,
                          (float)(1 << 10) * realSW, (float)(1 << 10) * realSH, false);
}

void* Interpreter::SegAddr(uintptr_t w1) {
    // Segmented?
    if (w1 & 1) {
        uint32_t segNum = (uint32_t)(w1 >> 24);

        uint32_t offset = w1 & 0x00FFFFFE;

        if (mSegmentPointers[segNum] != 0) {
            return (void*)(mSegmentPointers[segNum] + offset);
        } else {
            return (void*)w1;
        }
    } else {
        return (void*)w1;
    }
}

#define C0(pos, width) ((cmd->words.w0 >> (pos)) & ((1U << width) - 1))
#define C1(pos, width) ((cmd->words.w1 >> (pos)) & ((1U << width) - 1))

void GfxExecStack::start(F3DGfx* dlist) {
    while (!cmd_stack.empty())
        cmd_stack.pop();
    gfx_path.clear();
    cmd_stack.push(dlist);
    disp_stack.clear();
}

void GfxExecStack::stop() {
    while (!cmd_stack.empty())
        cmd_stack.pop();
    gfx_path.clear();
}

F3DGfx*& GfxExecStack::currCmd() {
    return cmd_stack.top();
}

void GfxExecStack::openDisp(const char* file, int line) {
    disp_stack.push_back({ file, line });
}
void GfxExecStack::closeDisp() {
    disp_stack.pop_back();
}
const std::vector<GfxExecStack::CodeDisp>& GfxExecStack::getDisp() const {
    return disp_stack;
}

void GfxExecStack::branch(F3DGfx* caller) {
    F3DGfx* old = cmd_stack.top();
    cmd_stack.pop();
    cmd_stack.push(nullptr);
    cmd_stack.push(old);

    gfx_path.push_back(caller);
}

void GfxExecStack::call(F3DGfx* caller, F3DGfx* callee) {
    cmd_stack.push(callee);
    gfx_path.push_back(caller);
}

F3DGfx* GfxExecStack::ret() {
    F3DGfx* cmd = cmd_stack.top();

    cmd_stack.pop();
    if (!gfx_path.empty()) {
        gfx_path.pop_back();
    }

    while (cmd_stack.size() > 0 && cmd_stack.top() == nullptr) {
        cmd_stack.pop();
        if (!gfx_path.empty()) {
            gfx_path.pop_back();
        }
    }
    return cmd;
}

void gfx_set_framebuffer(int fb, float noise_scale);
void gfx_reset_framebuffer();
void gfx_copy_framebuffer(int fb_dst_id, int fb_src_id, bool copyOnce, bool* hasCopiedPtr);

// The main type of the handler function. These function will take a pointer to a pointer to a Gfx. It needs to be a
// double pointer because we sometimes need to increment and decrement the underlying pointer Returns false if the
// current opcode should be incremented after the handler ends.
typedef bool (*GfxOpcodeHandlerFunc)(F3DGfx** gfx);

bool gfx_load_ucode_handler_f3dex2(F3DGfx** cmd) {
    Interpreter* gfx = mInstance.lock().get();
    gfx->mRsp->fog_mul = 0;
    gfx->mRsp->fog_offset = 0;
    return false;
}

bool gfx_cull_dl_handler_f3dex2(F3DGfx** cmd) {
    // TODO:
    return false;
}

bool gfx_marker_handler_otr(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    (*cmd0)++;
    F3DGfx* cmd = (*cmd0);
    gfx->mMarkerOn = true;
    return false;
}

bool gfx_invalidate_tex_cache_handler_f3dex2(F3DGfx** cmd) {
    Interpreter* gfx = mInstance.lock().get();
    const uintptr_t texAddr = (*cmd)->words.w1;

    if (texAddr == 0) {
        gfx->TextureCacheClear();
    } else {
        gfx->TextureCacheDelete((const uint8_t*)texAddr);
    }
    return false;
}

bool gfx_noop_handler_f3dex2(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    const char* filename = (const char*)(cmd)->words.w1;
    uint32_t p = C0(16, 8);
    uint32_t l = C0(0, 16);
    if (p == 7) {
        g_exec_stack.openDisp(filename, l);
    } else if (p == 8) {
        if (g_exec_stack.disp_stack.size() == 0) {
            SPDLOG_WARN("CLOSE_DISPS without matching open {}:{}", p, l);
        } else {
            g_exec_stack.closeDisp();
        }
    }
    return false;
}

bool gfx_mtx_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    uintptr_t mtxAddr = cmd->words.w1;

    gfx->GfxSpMatrix(C0(0, 8) ^ F3DEX2_G_MTX_PUSH, (const int32_t*)gfx->SegAddr(mtxAddr));
    return false;
}
// Seems to be the same for all other non F3DEX2 microcodes...
bool gfx_mtx_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;
    uintptr_t mtxAddr = cmd->words.w1;

    gfx->GfxSpMatrix(C0(16, 8), (const int32_t*)gfx->SegAddr(cmd->words.w1));
    return false;
}

bool gfx_mtx_otr_filepath_handler_custom_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    const char* fileName = (const char*)cmd->words.w1;
    const int32_t* mtx = (const int32_t*)sResourceManager->GetResourceRawPointer((const char*)fileName);

    if (mtx != NULL) {
        gfx->GfxSpMatrix(C0(0, 8) ^ F3DEX2_G_MTX_PUSH, mtx);
    }

    return false;
}

bool gfx_mtx_otr_filepath_handler_custom_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    const char* fileName = (const char*)cmd->words.w1;
    const int32_t* mtx = (const int32_t*)sResourceManager->GetResourceRawPointer((const char*)fileName);

    if (mtx != NULL) {
        gfx->GfxSpMatrix(C0(16, 8), mtx);
    }

    return false;
}

bool gfx_mtx_otr_filepath_handler_custom(F3DGfx** cmd0) {
    if (ucode_handler_index == ucode_f3dex2) {
        return gfx_mtx_otr_filepath_handler_custom_f3dex2(cmd0);
    } else {
        return gfx_mtx_otr_filepath_handler_custom_f3d(cmd0);
    }
}

bool gfx_mtx_otr_handler_custom_f3dex2(F3DGfx** cmd0) {
    (*cmd0)++;
    F3DGfx* cmd = *cmd0;

    const uint64_t hash = ((uint64_t)cmd->words.w0 << 32) + cmd->words.w1;
    const int32_t* mtx = (const int32_t*)sResourceManager->GetResourceRawPointer(hash);

    if (mtx != NULL) {
        Interpreter* gfx = mInstance.lock().get();
        cmd--;
        gfx->GfxSpMatrix(C0(0, 8) ^ F3DEX2_G_MTX_PUSH, mtx);
        cmd++;
    }

    return false;
}

bool gfx_mtx_otr_handler_custom_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    (*cmd0)++;
    F3DGfx* cmd = *cmd0;

    const uint64_t hash = ((uint64_t)cmd->words.w0 << 32) + cmd->words.w1;
    const int32_t* mtx = (const int32_t*)sResourceManager->GetResourceRawPointer(hash);
    if (mtx != nullptr) {
        cmd--;
        gfx->GfxSpMatrix(C0(16, 8), mtx);
        cmd++;
    }
    return false;
}

bool gfx_mtx_otr_handler_custom(F3DGfx** cmd0) {
    if (ucode_handler_index == ucode_f3dex2) {
        return gfx_mtx_otr_handler_custom_f3dex2(cmd0);
    } else {
        return gfx_mtx_otr_handler_custom_f3d(cmd0);
    }
}

bool gfx_pop_mtx_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpPopMatrix((uint32_t)(cmd->words.w1 / 64));

    return false;
}

bool gfx_pop_mtx_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpPopMatrix(1);

    return false;
}

bool gfx_movemem_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpMovememF3dex2(C0(0, 8), C0(8, 8) * 8, gfx->SegAddr(cmd->words.w1));

    return false;
}

bool gfx_movemem_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpMovememF3d(C0(16, 8), 0, gfx->SegAddr(cmd->words.w1));

    return false;
}

bool gfx_movemem_handler_otr(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    const uint8_t index = C1(24, 8);
    const uint8_t offset = C1(16, 8);
    const uint8_t hasOffset = C1(8, 8);

    (*cmd0)++;

    const uint64_t hash = ((uint64_t)(*cmd0)->words.w0 << 32) + (*cmd0)->words.w1;

    if (ucode_handler_index == ucode_f3dex2) {
        gfx->GfxSpMovememF3dex2(index, offset, sResourceManager->GetResourceRawPointer(hash));
    } else {
        Fast::LightEntry* light = nullptr;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        if (sMaterialLightOwners && ucode_handler_index == ucode_f3d && offset == 0 &&
            ((index == F3DEX_G_MV_L0 && hasOffset == 1) || (index == F3DEX_G_MV_L1 && hasOffset == 0))) {
            light = static_cast<Fast::LightEntry*>(sResourceManager->GetResourceRawPointer(
                sResourceManager->LoadFast3dMaterialLight(hash, *sMaterialLightOwners)));
        } else
#endif
        {
            light = static_cast<Fast::LightEntry*>(sResourceManager->GetResourceRawPointer(hash));
        }
        uintptr_t data = (uintptr_t)&light->Ambient;
        gfx->GfxSpMovememF3d(index, offset, (void*)(data + (hasOffset == 1 ? 0x8 : 0)));
    }
    return false;
}

void Interpreter::SetCustomUniform(uint8_t idx, const float values[4]) {
    if (idx >= GFX_NUM_CUSTOM_UNIFORMS) {
        SPDLOG_ERROR("SetCustomUniform: register {} out of range (max {})", idx, GFX_NUM_CUSTOM_UNIFORMS - 1);
        return;
    }
    if (memcmp(mCustomUniforms.regs[idx], values, sizeof(float) * 4) != 0) {
        // Split the batch so the new value only affects draws issued after this point
        Flush();
        memcpy(mCustomUniforms.regs[idx], values, sizeof(float) * 4);
    }
}

bool gfx_set_uniform_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    const uint8_t idx = (uint8_t)C0(0, 8);
    // w1 points at four floats owned by the game; values are sampled each time
    // the display list executes.
    const float* values = (const float*)gfx->SegAddr(cmd->words.w1);
    if (values != nullptr) {
        gfx->SetCustomUniform(idx, values);
    }
    return false;
}

bool gfx_push_shader(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    const char* path = (const char*)gfx->SegAddr(cmd->words.w1);

    if (!gfx_check_image_signature(path)) {
        SPDLOG_ERROR("G_PUSH_SHADER: Shader is not a valid OTR resource name, unable to register push shader");
        return false;
    }

    path = &path[7];

    gfx->mShaderStack.push(gfx->RegisterShaderPath(path));

    return false;
}

void Interpreter::ApplyMaterialShader(const char* dlistPath) {
    if (mMaterialShaders.empty() || dlistPath == nullptr) {
        return;
    }
    if (gfx_check_image_signature(dlistPath)) {
        dlistPath = &dlistPath[7];
    }
    auto it = mMaterialShaders.find(dlistPath);
    if (it == mMaterialShaders.end()) {
        return;
    }
    mShaderStack.push(RegisterShaderPath(it->second.c_str()));
    mDlShaderScopes.push_back(g_exec_stack.cmd_stack.size());
}

void Interpreter::PopMaterialShaderScopes() {
    const size_t depth = g_exec_stack.cmd_stack.size();
    while (!mDlShaderScopes.empty() && mDlShaderScopes.back() == depth) {
        if (!mShaderStack.empty()) {
            mShaderStack.pop();
        }
        mDlShaderScopes.pop_back();
    }
}

size_t Interpreter::RegisterShaderPath(const char* path) {
    for (const auto& shader : mShaders) {
        if (shader.second == path) {
            return shader.first;
        }
    }

    // 0xFFFF is the "no custom shader" sentinel in the combiner options
    if ((mShadersIndex & 0xFFFF) == 0xFFFF) {
        mShadersIndex++;
    }
    size_t shaderId = mShadersIndex++;
    mShaders[shaderId] = path;
    return shaderId;
}

// ========================= post-processing chain =========================

int Interpreter::RegisterPostPass(const char* o2rShaderPath) {
    std::lock_guard<std::mutex> lock(mPostPassMutex);
    const int id = mPostPassNextId++;
    mPostPasses.push_back({ id, o2rShaderPath, "Internal", true });
    return id;
}

void Interpreter::UnregisterPostPass(int id) {
    std::lock_guard<std::mutex> lock(mPostPassMutex);
    std::erase_if(mPostPasses, [id](const PostPass& p) { return p.id == id; });
}

void Interpreter::ClearPostPasses() {
    std::lock_guard<std::mutex> lock(mPostPassMutex);
    mPostPasses.clear();
}

std::vector<Interpreter::PostPass> Interpreter::GetPostPasses() {
    std::lock_guard<std::mutex> lock(mPostPassMutex);
    return mPostPasses;
}

void Interpreter::SetPostPassEnabled(int id, bool enabled) {
    std::lock_guard<std::mutex> lock(mPostPassMutex);
    for (auto& pass : mPostPasses) {
        if (pass.id == id) {
            pass.enabled = enabled;
            return;
        }
    }
}

bool Interpreter::HasPostPasses() {
    std::lock_guard<std::mutex> lock(mPostPassMutex);
    for (const auto& pass : mPostPasses) {
        if (pass.enabled) {
            return true;
        }
    }
    return false;
}

void Interpreter::LoadPostPassManifest() {
    mPostManifestChecked = true;

    auto resourceManager = mResourceManager;
    if (resourceManager == nullptr || resourceManager->GetArchiveManager() == nullptr) {
        return;
    }
    auto archives = resourceManager->GetArchiveManager()->GetArchives();
    if (archives == nullptr) {
        return;
    }

    for (const auto& archive : *archives) {
        if (archive == nullptr) {
            continue;
        }

        auto file = archive->LoadFile(std::string("manifest.json"));
        if (file == nullptr || !file->IsLoaded || file->Buffer == nullptr) {
            continue;
        }

        nlohmann::json manifest = nlohmann::json::parse(file->Buffer->begin(), file->Buffer->end(), nullptr, false);
        if (manifest.is_discarded() || !manifest.contains("shaders") || !manifest["shaders"].is_object()) {
            continue;
        }

        const auto& shaders = manifest["shaders"];
        const std::string packName = manifest.value("name", archive->GetPath());

        if (shaders.contains("passes") && shaders["passes"].is_array()) {
            for (const auto& entry : shaders["passes"]) {
                if (!entry.contains("shader") || !entry["shader"].is_string()) {
                    continue;
                }

                const std::string shader = entry["shader"].get<std::string>();
                const bool enabled = entry.value("enabled", true);
                mShaderPackNames[shader] = packName;
                std::lock_guard<std::mutex> lock(mPostPassMutex);
                mPostPasses.push_back({ mPostPassNextId++, shader, packName, enabled });
                SPDLOG_INFO("Post pass registered from {}: {} ({})", packName, shader,
                            enabled ? "enabled" : "disabled");
            }
        }

        if (shaders.contains("materials") && shaders["materials"].is_array()) {
            for (const auto& entry : shaders["materials"]) {
                if (!entry.contains("dlist") || !entry["dlist"].is_string() || !entry.contains("shader") ||
                    !entry["shader"].is_string() || !entry.value("enabled", true)) {
                    continue;
                }
                const std::string dlist = entry["dlist"].get<std::string>();
                const std::string shader = entry["shader"].get<std::string>();
                mMaterialShaders[dlist] = shader;
                mShaderPackNames[shader] = packName;
                SPDLOG_INFO("Material shader registered from {}: {} -> {}", packName, dlist, shader);
            }
        }
    }
}

// Runs the registered passes as fullscreen draws through the regular
// interpreter pipeline (custom shader id + IMAGERECT), ping-ponging between
// two managed framebuffers. The game image is the first input; the result is
// presented by pointing mGfxFrameBuffer at the returned framebuffer.
int Interpreter::RunPostPasses() {
    std::vector<PostPass> passes;
    {
        std::lock_guard<std::mutex> lock(mPostPassMutex);
        for (const auto& pass : mPostPasses) {
            if (pass.enabled) {
                passes.push_back(pass);
            }
        }
    }
    if (passes.empty() || !mRendersToFb) {
        return -1;
    }

    // Lazily create the ping-pong targets; resize=1 lets the per-frame
    // framebuffer-dimension tracking keep them at render resolution, and
    // forceFixedAspect makes a 0..native rect span the full target exactly.
    for (int i = 0; i < 2; i++) {
        if (mPostPassFb[i] < 0) {
            mPostPassFb[i] =
                CreateFrameBuffer((uint32_t)mNativeDimensions.width, (uint32_t)mNativeDimensions.height,
                                  (uint32_t)mNativeDimensions.width, (uint32_t)mNativeDimensions.height, 1, true);
        }
    }

    // The chain needs a single-sampled input
    int srcFb = mGameFb;
    if (mMsaaLevel > 1) {
        mRapi->ResolveMSAAColorBuffer(mGameFbMsaaResolved, mGameFb);
        srcFb = mGameFbMsaaResolved;
    }

    // Save the RDP state the chain clobbers (GfxDpImageRectangle rewrites the
    // tile-0 descriptor and the loaded-texture metadata in place)
    const uint64_t savedCombine = mRdp->combine_mode;
    const uint32_t savedOmh = mRdp->other_mode_h;
    const uint32_t savedOml = mRdp->other_mode_l;
    const XYWidthHeight savedScissor = mRdp->scissor;
    const auto savedTile0 = mRdp->texture_tile[0];
    const auto savedLoadTex0 = mRdp->loaded_texture[0];
    const auto savedLoadTex1 = mRdp->loaded_texture[1];
    const uint8_t savedFirstTile = mRdp->first_tile_index;
    const bool savedTexChanged0 = mRdp->textures_changed[0];
    const bool savedTexChanged1 = mRdp->textures_changed[1];
    // Clear the rendering-state texture cache before drawing: the forced
    // re-import heuristic (mip/indexed comparison) would otherwise fire
    // against the game's last texture and import it over the fb binding.
    mRenderingState.mTextures[0] = nullptr;
    mRenderingState.mTextures[1] = nullptr;
    // GfxDpImageRectangle re-imports textures when the active tile differs from
    // its argument; tile 0 must already be current or the flush would import
    // from the game's stale texture_to_load pointer instead of the bound fb.
    mRdp->first_tile_index = 0;

    const int32_t w = (int32_t)mNativeDimensions.width;
    const int32_t h = (int32_t)mNativeDimensions.height;

    int cur = srcFb;
    int pingpong = 0;
    for (const auto& pass : passes) {
        const int dst = mPostPassFb[pingpong];

        Flush();
        SetFrameBuffer(dst, 1.0f);
        mActiveFrameBuffer = mFrameBuffers.find(dst);
        mFbActive = true;

        mRenderingState.viewport = {};
        mRenderingState.scissor = {};

        // Previous image on tile 0
        mRapi->SelectTextureFb(cur, 0);
        mRdp->textures_changed[0] = false;
        mRdp->textures_changed[1] = false;

        // Deterministic state: 1-cycle, point filtering, no blending, no depth
        mRdp->other_mode_h = 0;
        mRdp->other_mode_l = 0;
        GfxDpSetCombineMode(color_comb(0, 0, 0, G_CCMUX_TEXEL0), alpha_comb(0, 0, 0, G_ACMUX_TEXEL0), 0, 0);
        GfxDpSetScissor(0, 0, 0, (uint32_t)(w << 2), (uint32_t)(h << 2));

        mShaderStack.push(RegisterShaderPath(pass.path.c_str()));
        GfxDpImageRectangle(0, w, h, 0, 0, 0, 0, w << 2, h << 2, (int16_t)w, (int16_t)h);
        Flush();
        mShaderStack.pop();

        cur = dst;
        pingpong ^= 1;
    }

    // Restore the surrounding frame state
    mRdp->combine_mode = savedCombine;
    mRdp->other_mode_h = savedOmh;
    mRdp->other_mode_l = savedOml;
    mRdp->scissor = savedScissor;
    mRdp->texture_tile[0] = savedTile0;
    mRdp->loaded_texture[0] = savedLoadTex0;
    mRdp->loaded_texture[1] = savedLoadTex1;
    mRdp->first_tile_index = savedFirstTile;
    // Match how game-authored fb-texture draws behave: leave the changed flags
    // as they were and let the next SETTIMG re-arm the import with coherent
    // descriptors. Forcing a re-import here can pair a stale tile descriptor
    // with the wrong loaded texture.
    mRdp->textures_changed[0] = savedTexChanged0;
    mRdp->textures_changed[1] = savedTexChanged1;
    // The chain re-bound textures behind the rendering-state cache's back;
    // clear the cached entries so the next draw's forced-reimport heuristic
    // (mip/indexed comparison) doesn't fire against stale state.
    mRenderingState.mTextures[0] = nullptr;
    mRenderingState.mTextures[1] = nullptr;
    mRdp->viewport_or_scissor_changed = true;
    mRenderingState.viewport = {};
    mRenderingState.scissor = {};
    mFbActive = false;
    mActiveFrameBuffer = mFrameBuffers.end();

    return cur;
}

bool gfx_pop_shader(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->mShaderStack.pop();

    return false;
}

static std::string ShaderSettingCVarKey(const Interpreter::ShaderSettings& entry, const std::string& var) {
    std::string label = !entry.pack.empty() ? entry.pack : entry.path;
    for (auto& ch : label) {
        if (ch == '/' || ch == ' ' || ch == '.') {
            ch = '_';
        }
    }
    return "gShaderSettings." + label + "." + var;
}

void gfx_register_shader_settings(int16_t shaderId, const std::vector<prism::SettingDecl>& decls) {
    if ((uint16_t)shaderId == 0xFFFF || decls.empty()) {
        return;
    }
    auto gfx = mInstance.lock();
    if (gfx == nullptr) {
        return;
    }
    auto& entry = gfx->mShaderSettings[(size_t)(uint16_t)shaderId];
    if (entry.path.empty()) {
        const char* path = gfx_get_shader(shaderId);
        entry.path = path != nullptr ? path : "";
        auto packIt = gfx->mShaderPackNames.find(entry.path);
        if (packIt != gfx->mShaderPackNames.end()) {
            entry.pack = packIt->second;
        }
    }
    for (const auto& decl : decls) {
        bool known = false;
        for (const auto& existing : entry.decls) {
            if (existing.var == decl.var) {
                known = true;
                break;
            }
        }
        if (!known) {
            entry.decls.push_back(decl);
            auto cvars = gfx->mConsoleVariable;
            const std::string key = ShaderSettingCVarKey(entry, decl.var);
            std::array<float, 4> v = { 0.0f, 0.0f, 0.0f, 0.0f };
            if (decl.type == "color") {
                static const char* sSuffix[3] = { ".R", ".G", ".B" };
                for (int i = 0; i < 3; i++) {
                    v[i] = cvars->GetFloat((key + sSuffix[i]).c_str(), decl.defColor[i]);
                }
            } else {
                v[0] = cvars->GetFloat(key.c_str(), decl.def);
            }
            entry.values[decl.var] = v;
        }
    }
}

std::vector<std::pair<std::string, prism::ContextTypes>> gfx_get_shader_setting_values(int16_t shaderId) {
    std::vector<std::pair<std::string, prism::ContextTypes>> out;
    if ((uint16_t)shaderId == 0xFFFF) {
        return out;
    }
    auto gfx = mInstance.lock();
    if (gfx == nullptr) {
        return out;
    }
    auto it = gfx->mShaderSettings.find((size_t)(uint16_t)shaderId);
    if (it == gfx->mShaderSettings.end()) {
        return out;
    }
    for (const auto& decl : it->second.decls) {
        const auto& v = it->second.values.at(decl.var);
        if (decl.type == "toggle") {
            out.emplace_back(decl.var, prism::ContextTypes{ v[0] != 0.0f ? 1 : 0 });
        } else if (decl.type == "int" || decl.type == "enum") {
            out.emplace_back(decl.var, prism::ContextTypes{ (int)v[0] });
        } else if (decl.type == "color") {
            out.emplace_back(decl.var, prism::ContextTypes{ prism::format_float_literal(v[0]) + ", " +
                                                            prism::format_float_literal(v[1]) + ", " +
                                                            prism::format_float_literal(v[2]) });
        } else {
            out.emplace_back(decl.var, prism::ContextTypes{ prism::format_float_literal(v[0]) });
        }
    }
    return out;
}

void Interpreter::UpdateShaderSettingValue(size_t shaderId, const std::string& var, const float components[4]) {
    auto it = mShaderSettings.find(shaderId);
    if (it != mShaderSettings.end()) {
        memcpy(it->second.values[var].data(), components, sizeof(float) * 4);
    }
}

void Interpreter::SetShaderSettingValue(size_t shaderId, const std::string& var, const float components[4]) {
    auto it = mShaderSettings.find(shaderId);
    if (it == mShaderSettings.end()) {
        return;
    }
    memcpy(it->second.values[var].data(), components, sizeof(float) * 4);

    const prism::SettingDecl* decl = nullptr;
    for (const auto& d : it->second.decls) {
        if (d.var == var) {
            decl = &d;
            break;
        }
    }
    auto cvars = mConsoleVariable;
    const std::string key = ShaderSettingCVarKey(it->second, var);
    if (decl != nullptr && decl->type == "color") {
        static const char* sSuffix[3] = { ".R", ".G", ".B" };
        for (int i = 0; i < 3; i++) {
            cvars->SetFloat((key + sSuffix[i]).c_str(), components[i]);
        }
    } else {
        cvars->SetFloat(key.c_str(), components[0]);
    }
    cvars->Save();
    // Settings are baked into the generated source; recompile everything
    gfx_shader_cache_clear();
}

const char* gfx_get_shader(int16_t id) {
    Interpreter* gfx = mInstance.lock().get();

    auto it = gfx->mShaders.find((size_t)(uint16_t)id);
    if (it != gfx->mShaders.end()) {
        return it->second.c_str();
    }

    return nullptr; // Use no shader
}

bool gfx_moveword_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpMovewordF3dex2(C0(16, 8), C0(0, 16), cmd->words.w1);

    return false;
}

bool gfx_moveword_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpMovewordF3d(C0(0, 8), C0(8, 16), cmd->words.w1);

    return false;
}

bool gfx_texture_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpTexture(C1(16, 16), C1(0, 16), C0(11, 3), C0(8, 3), C0(1, 7));

    return false;
}

// Seems to be the same for all other non F3DEX2 microcodes...
bool gfx_texture_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpTexture(C1(16, 16), C1(0, 16), C0(11, 3), C0(8, 3), C0(0, 8));

    return false;
}

// Almost all versions of the microcode have their own version of this opcode
bool gfx_vtx_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpVertex(C0(12, 8), C0(1, 7) - C0(12, 8), (const F3DVtx*)gfx->SegAddr(cmd->words.w1));

    return false;
}

bool gfx_vtx_handler_f3dex(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    gfx->GfxSpVertex(C0(10, 6), C0(17, 7), (const F3DVtx*)gfx->SegAddr(cmd->words.w1));

    return false;
}

bool gfx_vtx_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpVertex((C0(0, 16)) / sizeof(F3DVtx), C0(16, 4), (const F3DVtx*)gfx->SegAddr(cmd->words.w1));

    return false;
}

bool gfx_vtx_hash_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    // Offset added to the start of the vertices
    const uintptr_t offset = (*cmd0)->words.w1;
    // This is a two-part display list command, so increment the instruction pointer so we can get the CRC64
    // hash from the second
    (*cmd0)++;
    const uint64_t hash = ((uint64_t)(*cmd0)->words.w0 << 32) + (*cmd0)->words.w1;

    // We need to know if the offset is a cached pointer or not. An offset greater than one million is not a
    // real offset, so it must be a real pointer
    if (offset > 0xFFFFF) {
        (*cmd0)--;
        F3DGfx* cmd = *cmd0;
#ifdef GHOSTSHIP_SWITCH_TRACE
        const bool dirty = sRender96Live.serial && gfx->mRsp->lights_changed;
#endif
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        if (sRender96Lazy.sealedPayload) {
            EndRender96SealedSource(*gfx);
        }
        const bool deferred = sRender96Lazy.first != 0 &&
            DeferRender96VertexLoad(*gfx, C0(1, 7) - C0(12, 8), C0(12, 8), (const F3DVtx*)offset);
        if (!deferred) {
            if (sRender96Lazy.first) {
                PrepareRender96EagerLoad(*gfx);
            }
#endif
            gfx->GfxSpVertex(C0(12, 8), C0(1, 7) - C0(12, 8), (F3DVtx*)offset);
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (sRender96Lazy.first) {
                RecordRender96EagerLoad(*gfx);
            }
        }
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
        StartRender96LiveGroup(C0(1, 7) - C0(12, 8), C0(12, 8), dirty, true);
#endif
        (*cmd0)++;
    } else {
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        bool lookedUp = false;
        std::shared_ptr<Ship::IResource> resolved;
        if (sRender96Lazy.first && sRender96SealedEnabled) {
            F3DGfx* cmd = *cmd0 - 1;
            const size_t count = C0(12, 8);
            const size_t first = C0(1, 7) - count;
            size_t sourceIndex = 0;
            if (const auto* borrowed =
                    BorrowRender96VertexLoad(*gfx, hash, offset, first, count, sourceIndex, lookedUp, resolved)) {
                const auto* source = reinterpret_cast<const F3DVtx*>(borrowed);
                if (!DeferRender96VertexLoad(*gfx, first, count, source, borrowed, sourceIndex)) {
                    PrepareRender96EagerLoad(*gfx);
                    gfx->GfxSpVertex(count, first, source);
                    RecordRender96EagerLoad(*gfx);
                }
                sRender96Lazy.borrowedCommand = reinterpret_cast<uintptr_t>(cmd);
                // Leave w1 serialized. The next leaf call must resolve its own
                // lease rather than inherit a pointer to immutable storage.
                return false;
            }
        }
        if (sRender96Lazy.first) {
            PrepareRender96EagerLoad(*gfx);
        }
        F3DVtx* vtx = static_cast<F3DVtx*>(lookedUp ? sResourceManager->GetResourceRawPointer(std::move(resolved)) :
                                                     sResourceManager->GetResourceRawPointer(hash));
#else
        F3DVtx* vtx = (F3DVtx*)sResourceManager->GetResourceRawPointer(hash);
#endif

        if (vtx != NULL) {
            constexpr size_t kN64VtxSize = 16;
            vtx += offset / kN64VtxSize;

            (*cmd0)--;
            F3DGfx* cmd = *cmd0;

            // TODO: WTF??
            cmd->words.w1 = (uintptr_t)vtx;

#ifdef GHOSTSHIP_SWITCH_TRACE
            const bool dirty = sRender96Live.serial && gfx->mRsp->lights_changed;
#endif
            gfx->GfxSpVertex(C0(12, 8), C0(1, 7) - C0(12, 8), vtx);
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (sRender96Lazy.first) {
                RecordRender96EagerLoad(*gfx);
            }
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
            StartRender96LiveGroup(C0(1, 7) - C0(12, 8), C0(12, 8), dirty, false);
#endif
            (*cmd0)++;
        } else {
#ifdef GHOSTSHIP_SWITCH_TRACE
            EndRender96LiveLeaf(Render96BadVertexGroup);
#endif
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            FinishRender96LazyLeaf(*gfx);
#endif
        }
    }
    return false;
}

bool gfx_vtx_otr_filepath_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    char* fileName = (char*)cmd->words.w1;
    (*cmd0)++;
    cmd = *cmd0;
    size_t vtxCnt = cmd->words.w0;
    size_t vtxIdxOff = cmd->words.w1 >> 16;
    size_t vtxDataOff = cmd->words.w1 & 0xFFFF;
    F3DVtx* vtx = (F3DVtx*)sResourceManager->GetResourceRawPointer((const char*)fileName);
    vtx += vtxDataOff;

    gfx->GfxSpVertex(vtxCnt, vtxIdxOff, vtx);
    return false;
}

bool gfx_dl_otr_filepath_handler_custom(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    char* fileName = (char*)cmd->words.w1;
    F3DGfx* nDL = (F3DGfx*)sResourceManager->GetResourceRawPointer((const char*)fileName);

    if (C0(16, 1) == 0 && nDL != nullptr) {
        g_exec_stack.call(*cmd0, nDL);
        Interpreter* gfx = mInstance.lock().get();
        gfx->ApplyMaterialShader((const char*)fileName);
    } else {
        if (nDL != nullptr) {
            (*cmd0) = nDL;
            g_exec_stack.branch(cmd);
            return true; // shortcut cmd increment
        } else {
            assert(0 && "???");
            // gfx_path.pop_back();
            // cmd = cmd_stack.top();
            // cmd_stack.pop();
        }
    }
    return false;
}

// The original F3D microcode doesn't seem to have this opcode. Glide handles it as part of moveword
bool gfx_modify_vtx_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    gfx->GfxSpModifyVertex(C0(1, 15), C0(16, 8), (uint32_t)cmd->words.w1);
    return false;
}

// F3D, F3DEX, and F3DEX2 do the same thing but F3DEX2 has its own opcode number
bool gfx_dl_handler_common(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;
    F3DGfx* subGFX = (F3DGfx*)gfx->SegAddr(cmd->words.w1);

    // Check for display-list substitution (e.g. interpolated snow particle DL).
    if (gfx->mCurDlReplacements && !gfx->mCurDlReplacements->empty()) {
        if (auto it = gfx->mCurDlReplacements->find((Gfx*)subGFX); it != gfx->mCurDlReplacements->end()) {
            subGFX = (F3DGfx*)it->second;
        }
    }

    if (C0(16, 1) == 0) {
        // Push return address
        if (subGFX != nullptr) {
            g_exec_stack.call(*cmd0, subGFX);
        }
    } else {
        (*cmd0) = subGFX;
        g_exec_stack.branch(cmd);
        return true; // shortcut cmd increment
    }
    return false;
}

#ifdef GHOSTSHIP_SWITCH_TRACE
static bool sObserveRender96ThisRun;

static bool ObserveRender96ThisRun() {
    static const bool enabled = [] {
        if (FILE* flag = fopen("./render96-leaf-observe.on", "r")) {
            fclose(flag);
            return true;
        }
        return false;
    }();
    // An odd period samples both original and interpolated render phases.
    static uint32_t traceRun = 0;
    return enabled && SwitchTraceEnabled() && (++traceRun % kRender96LeafSamplePeriod == 0);
}
#endif

bool gfx_dl_otr_hash_handler_custom(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    if (C0(16, 1) == 0) {
        // Push return address
        (*cmd0)++;

        uint64_t hash = ((uint64_t)(*cmd0)->words.w0 << 32) + (*cmd0)->words.w1;

        F3DGfx* gfx;
#if defined(GHOSTSHIP_SWITCH_TRACE) || defined(GHOSTSHIP_RENDER96_LAZY_VERTICES)
#ifdef GHOSTSHIP_SWITCH_TRACE
        bool observedResource = false;
        bool mappedArchiveOrigin = false;
        bool inspectResource = sObserveRender96ThisRun;
#else
        bool inspectResource = false;
#endif
        uint64_t archivePathHash = 0;
        size_t observedBytes = 0;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        std::shared_ptr<Ship::IResource> lazyOwner;
        // Render96's internal leaves are direct hashed references. A miss
        // leaves potential aliased assets on the stock path. The resolved
        // resource still goes through all of the ownership and shape checks.
        if (sRender96LazyEnabled) {
#ifndef GHOSTSHIP_SWITCH_TRACE
            if (sRender96PreparedFilterLeaves) {
                // Other leaves keep normal relocated vertex loads. Archive and
                // typed resource checks still apply to every selected leaf.
                inspectResource |= HasRender96PreparedRecipes(hash);
            } else
#endif
            {
                inspectResource |= std::binary_search(std::begin(kRender96ClosedLeaves),
                                                      std::end(kRender96ClosedLeaves), hash);
            }
        }
#endif
        if (inspectResource && ucode_handler_index == ucode_f3d) {
            // Match GetResourceRawPointer(hash), including its load policy and the
            // lifetime of the extra reference, before continuing the normal push.
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            auto resource = sFast3dHashListOwners ? sResourceManager->LoadFast3dHashList(hash, *sFast3dHashListOwners)
                                                 : sResourceManager->LoadResource(hash);
#else
            auto resource = sResourceManager->LoadResource(hash);
#endif
            gfx = static_cast<F3DGfx*>(sResourceManager->GetResourceRawPointer(resource));
            const auto* displayList = dynamic_cast<DisplayList*>(resource.get());
            if (gfx && displayList) {
                const auto init = resource->GetInitData();
                if (init && init->Format == RESOURCE_FORMAT_BINARY && !init->Path.empty()) {
                    auto archive = init->Parent;
                    if (!archive) {
                        // Default hash loads use the archive manager's effective
                        // mapping, but legacy init data does not retain the archive.
                        const auto manager = sResourceManager->GetArchiveManager();
                        if (manager->HasFile(init->Path)) {
                            archive = manager->GetArchiveFromFile(init->Path);
#ifdef GHOSTSHIP_SWITCH_TRACE
                            mappedArchiveOrigin = archive != nullptr;
#endif
                        }
                    }
                    if (archive) {
                        const auto& archivePath = archive->GetPath();
                        const size_t nameStart = archivePath.find_last_of("/\\");
                        if (archivePath.compare(nameStart == std::string::npos ? 0 : nameStart + 1,
                                                std::string::npos, "Render96-Models.o2r") == 0) {
#ifdef GHOSTSHIP_SWITCH_TRACE
                            observedResource = true;
#endif
                            archivePathHash = CRC64(init->Path.c_str());
                            static_assert(sizeof(F3DGfx) == sizeof(Gfx));
                            observedBytes = displayList->Instructions.size() * sizeof(Gfx);
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
                            if (sRender96LazyEnabled && displayList->UCode == ucode_f3d) {
                                lazyOwner = std::move(resource);
                            }
#endif
                        }
                    }
                }
            }
        } else
#endif
        {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            if (sFast3dHashListOwners && ucode_handler_index == ucode_f3d) {
                auto resource = sResourceManager->LoadFast3dHashList(hash, *sFast3dHashListOwners);
                gfx = static_cast<F3DGfx*>(sResourceManager->GetResourceRawPointer(resource));
            } else
#endif
            {
                gfx = (F3DGfx*)sResourceManager->GetResourceRawPointer(hash);
            }
        }

        if (gfx != 0) {
            g_exec_stack.call(cmd, gfx);
            Interpreter* interp = GetSynchronousCommandInterpreter();
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            auto* counts = ucode_handler_index == ucode_f3d && sFast3dHashListOwners &&
                                             sFast3dHashListOwners->resolveRequests
                                         ? &sFast3dHashListOwners->counts
                                         : nullptr;
            if (counts) {
                ++counts->materialRequests;
            }
            if (counts && interp->mMaterialShaders.empty()) {
                ++counts->emptyMaterialSkips;
            } else
#endif
            {
                const char* dlPath = sResourceManager->GetArchiveManager()->HashToCString(hash);
                if (dlPath != nullptr) {
                    interp->ApplyMaterialShader(dlPath);
                }
            }
#ifdef GHOSTSHIP_SWITCH_TRACE
            if (observedResource && sObserveRender96ThisRun) {
                const auto& rsp = *interp->mRsp;
                const bool matrixValid = interp->mMtxCurrentValid;
                // Bit 34 controls whether bits 40–47 contain a history index.
                // Bit 48 identifies archive mapping inference for fixed mounts.
                const uint64_t metadata =
                    uint64_t(rsp.texture_scaling_factor.s) | (uint64_t(rsp.texture_scaling_factor.t) << 16) |
                    (uint64_t((rsp.geometry_mode & G_LIGHTING) != 0) << 32) | (uint64_t(rsp.lights_changed) << 33) |
                    (uint64_t(matrixValid) << 34) | (uint64_t(!interp->mShaderStack.empty()) << 35) |
                    (uint64_t(interp->mBatchMtxCount) << 36) |
                    (matrixValid ? uint64_t(interp->mMtxHistoryCurrent) << 40 : 0) | (uint64_t(mappedArchiveOrigin) << 48);
                SwitchTraceEvent("render96_leaf_call", archivePathHash, interp->mBufVboNumTris, metadata);
                StartRender96LiveLeaf(archivePathHash, gfx, observedBytes, interp->mBufVboNumTris);
            }
#endif
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (lazyOwner) {
                StartRender96LazyLeaf(*interp, archivePathHash, gfx, observedBytes, std::move(lazyOwner));
            }
#endif
        }
    } else {
        Interpreter* gfx = GetSynchronousCommandInterpreter();
        assert(0 && "????");
        (*cmd0) = (F3DGfx*)gfx->SegAddr((*cmd0)->words.w1);
        return true;
    }
    return false;
}
bool gfx_dl_index_handler(F3DGfx** cmd0) {
    // Compute seg addr by converting an index value to a offset value
    // handling 32 vs 64 bit size differences for Gfx
    // adding 1 to trigger the segaddr flow
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = (*cmd0);
    uint8_t segNum = (uint8_t)(cmd->words.w1 >> 24);
    uint32_t index = (uint32_t)(cmd->words.w1 & 0x00FFFFFF);
    uintptr_t segAddr = (segNum << 24) | (index * sizeof(F3DGfx)) + 1;

    F3DGfx* subGFX = (F3DGfx*)gfx->SegAddr(segAddr);
    if (C0(16, 1) == 0) {
        // Push return address
        if (subGFX != nullptr) {
            g_exec_stack.call((*cmd0), subGFX);
        }
    } else {
        (*cmd0) = subGFX;
        g_exec_stack.branch(cmd);
        return true; // shortcut cmd increment
    }
    return false;
}

// TODO handle special OTR opcodes later...
bool gfx_pushcd_handler_custom(F3DGfx** cmd0) {
    gfx_push_current_dir((char*)(*cmd0)->words.w1);
    return false;
}

// TODO handle special OTR opcodes later...
bool gfx_branch_z_otr_handler_f3dex2(F3DGfx** cmd0) {
    // Push return address
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = (*cmd0);

    uint8_t vbidx = (uint8_t)((*cmd0)->words.w0 & 0x00000FFF);
    uint32_t zval = (uint32_t)((*cmd0)->words.w1);

    (*cmd0)++;

    if (gfx->mRsp->loaded_vertices[vbidx].z <= zval ||
        (gfx->mRsp->extra_geometry_mode & G_EX_ALWAYS_EXECUTE_BRANCH) != 0) {
        uint64_t hash = ((uint64_t)(*cmd0)->words.w0 << 32) + (*cmd0)->words.w1;

        F3DGfx* gfx = (F3DGfx*)sResourceManager->GetResourceRawPointer(hash);

        if (gfx != 0) {
            (*cmd0) = gfx;
            g_exec_stack.branch(cmd);
            return true; // shortcut cmd increment
        }
    }
    return false;
}

// F3D, F3DEX, and F3DEX2 do the same thing but F3DEX2 has its own opcode number
bool gfx_end_dl_handler_common(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
#ifdef GHOSTSHIP_SWITCH_TRACE
    VerifyRender96PreparedBoundary(*gfx, true);
#endif
    FinishRender96LazyLeaf(*gfx, true);
#endif
    gfx->mMarkerOn = false;
#ifdef GHOSTSHIP_SWITCH_TRACE
    if (sRender96Live.serial) {
        EndRender96LiveLeaf(g_exec_stack.cmd_stack.size() == sRender96Live.depth ? 0 : Render96UnexpectedCommand);
    }
#endif
    // Close any material-shader scope opened for the DL that is returning
    gfx->PopMaterialShaderScopes();
    g_exec_stack.ret();
    return true;
}

bool gfx_set_prim_depth_handler_rdp(F3DGfx** cmd) {
    Interpreter* gfx = mInstance.lock().get();
    uint32_t w1 = (*cmd)->words.w1;
    gfx->mRdp->prim_depth = (uint16_t)((w1 >> 16) & 0x7FFF); // Mask to 15 bits
    return false;
}

// Only on F3DEX2
bool gfx_geometry_mode_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpGeometryMode(~C0(0, 24), (uint32_t)cmd->words.w1);
    return false;
}

// Only on F3DEX and older
bool gfx_set_geometry_mode_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpGeometryMode(0, (uint32_t)cmd->words.w1);
    return false;
}

// Only on F3DEX and older
bool gfx_clear_geometry_mode_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpGeometryMode((uint32_t)cmd->words.w1, 0);
    return false;
}

bool gfx_tri1_otr_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();

    F3DGfx* cmd = *cmd0;
    uint8_t v00 = (uint8_t)(cmd->words.w0 & 0x0000FFFF);
    uint8_t v01 = (uint8_t)(cmd->words.w1 >> 16);
    uint8_t v02 = (uint8_t)(cmd->words.w1 & 0x0000FFFF);
    gfx->GfxSpTri1(v00, v01, v02, false);

    return false;
}

bool gfx_tri1_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpTri1(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2, false);

    return false;
}

bool gfx_tri1_handler_f3dex(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpTri1(C1(17, 7), C1(9, 7), C1(1, 7), false);

    return false;
}

static void SubmitF3dTriangle(Interpreter& gfx, F3DGfx* cmd) {
    gfx.GfxSpTri1(C1(16, 8) / 10, C1(8, 8) / 10, C1(0, 8) / 10, false);
}

bool gfx_tri1_handler_f3d(F3DGfx** cmd0) {
    SubmitF3dTriangle(*mInstance.lock(), *cmd0);
    return false;
}

// F3DEX, and F3DEX2 share a tri2 function, however F3DEX has a different quad function.
static void SubmitF3dexTriangles(Interpreter& gfx, F3DGfx* cmd) {
    gfx.GfxSpTri1(C0(17, 7), C0(9, 7), C0(1, 7), false);
    gfx.GfxSpTri1(C1(17, 7), C1(9, 7), C1(1, 7), false);
}

bool gfx_tri2_handler_f3dex(F3DGfx** cmd0) {
    SubmitF3dexTriangles(*mInstance.lock(), *cmd0);
    return false;
}

bool gfx_quad_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpTri1(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2, false);
    gfx->GfxSpTri1(C1(16, 8) / 2, C1(8, 8) / 2, C1(0, 8) / 2, false);
    return false;
}

bool gfx_quad_handler_f3dex(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpTri1(C1(16, 8) / 2, C1(8, 8) / 2, C1(0, 8) / 2, false);
    gfx->GfxSpTri1(C1(16, 8) / 2, C1(0, 8) / 2, C1(24, 8) / 2, false);
    return false;
}

bool gfx_othermode_l_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpSetOtherMode(31 - C0(8, 8) - C0(0, 8), C0(0, 8) + 1, cmd->words.w1);

    return false;
}

bool gfx_othermode_l_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpSetOtherMode(C0(8, 8), C0(0, 8), cmd->words.w1);

    return false;
}

bool gfx_othermode_h_handler_f3dex2(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpSetOtherMode(63 - C0(8, 8) - C0(0, 8), C0(0, 8) + 1, (uint64_t)cmd->words.w1 << 32);

    return false;
}

// Only on F3DEX and older
bool gfx_set_geometry_mode_handler_f3dex(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpGeometryMode(0, (uint32_t)cmd->words.w1);
    return false;
}

// Only on F3DEX and older
bool gfx_clear_geometry_mode_handler_f3dex(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpGeometryMode((uint32_t)cmd->words.w1, 0);
    return false;
}

bool gfx_othermode_h_handler_f3d(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxSpSetOtherMode(C0(8, 8) + 32, C0(0, 8), (uint64_t)cmd->words.w1 << 32);

    return false;
}

bool gfx_set_timg_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    const uintptr_t encoded = cmd->words.w1;
#if defined(__SWITCH__)
    // Real Switch texture pointers can be below the N64 segmented address
    // ceiling. Validate the tag and segment index instead of the pointer range.
    if (encoded == 0 || ((encoded & 1) != 0 && (encoded >> 24) >= MAX_SEGMENT_POINTERS)) {
        return false;
    }
#endif
    uintptr_t i = (uintptr_t)gfx->SegAddr(encoded);
#if defined(__SWITCH__)
    if (i < 0x10000 || ((encoded & 1) != 0 && i == encoded)) {
        return false;
    }
#endif

    char* imgData = (char*)i;
    uint32_t texFlags = 0;
    RawTexMetadata rawTexMetdata = {};
    // Default scale factors to 1 for raw N64 textures. OTR textures set these
    // from the resource, but raw textures would leave them at 0.
    rawTexMetdata.h_byte_scale = 1;
    rawTexMetdata.v_pixel_scale = 1;

    if ((i & 1) != 1) {
        if (gfx_check_image_signature(imgData) == 1) {
            std::shared_ptr<Fast::Texture> tex =
                std::static_pointer_cast<Fast::Texture>(sResourceManager->LoadResourceProcess(imgData));

            if (tex == nullptr) {
                (*cmd0)++;
                return false;
            }

            i = (uintptr_t) reinterpret_cast<char*>(tex->ImageData);
            texFlags = tex->Flags;
            rawTexMetdata.width = tex->Width;
            rawTexMetdata.height = tex->Height;
            rawTexMetdata.h_byte_scale = tex->HByteScale;
            rawTexMetdata.v_pixel_scale = tex->VPixelScale;
            rawTexMetdata.type = tex->Type;
            rawTexMetdata.resource = tex;
        }
    }

    // If the resolved address is still in the N64 segmented range, SegAddr
    // failed to resolve it (segment not set up). Skip to avoid dereferencing
    // invalid memory.
    // For Windows, also check if the address is not from a dll because this validation returns a false positive caused
    // by how the virtual memory is allocated.
    // On Emscripten the heap starts near address 0, so real pointers routinely
    // live below 0x0FFFFFFF and this range heuristic would drop valid textures.
#if defined(_WIN32)
    HMODULE module = nullptr;
    if (rawTexMetdata.resource == nullptr && i <= 0x0FFFFFFF &&
        !(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCSTR>(i), &module))) {
        return false;
    }
#elif !defined(__EMSCRIPTEN__) && !defined(__SWITCH__)
    if (rawTexMetdata.resource == nullptr && i <= 0x0FFFFFFF) {
        return false;
    }
#endif

    gfx->GfxDpSetTextureImage(C0(21, 3), C0(19, 2), C0(0, 12) + 1, imgData, texFlags, rawTexMetdata, (void*)i);

    return false;
}

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
#include "ccm-texture-split.inc"
#endif

bool gfx_set_timg_otr_hash_handler_custom(F3DGfx** cmd0) {
    TextureSplitCall* split = nullptr;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    const uint64_t splitStart = sTextureSplitSlot ? PhaseWitnessNow() : 0;
    std::optional<TextureSplitCall> splitCall;
    if (sTextureSplitSlot) {
        split = &splitCall.emplace();
    }
#endif
    uintptr_t addr = (*cmd0)->words.w1;
    (*cmd0)++;
    uint64_t hash = ((uint64_t)(*cmd0)->words.w0 << 32) + (uint64_t)(*cmd0)->words.w1;

    Fast::TextureSplitTimer hashTimer(split ? &split->hash : nullptr);
    const char* fileName = sResourceManager->GetArchiveManager()->HashToCString(hash);
    hashTimer.Stop();
    uint32_t texFlags = 0;
    RawTexMetadata rawTexMetadata = {};

    if (fileName == nullptr) {
        (*cmd0)++;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        if (split) {
            RecordTextureSplit(*split, splitStart, hash, (unsigned)ucode_handler_index, nullptr, nullptr);
        }
#endif
        return false;
    }

    // AcquireDrawTexture caches (no per-frame re-decode — the main level-load/render stall) and,
    // when async loading is enabled, decodes HD textures off-thread while vanilla renders. The GPU
    // texture cache keys on the (stable) ImageData pointer + fmt/siz/palette, so cached archive
    // textures don't collide; only CPU-animated textures mutate in place and skip this path.
    uint64_t selectionHash = 0;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    if (sMaterialTextureOwners && ucode_handler_index == ucode_f3d) {
        selectionHash = hash;
    }
#endif
    std::shared_ptr<Fast::Texture> texture;
    Fast::TextureSplitTimer acquireTimer(split ? &split->acquire : nullptr);
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
    if (auto* interpreter = GetBorrowedCommandInterpreter()) {
        texture = std::static_pointer_cast<Fast::Texture>(interpreter->AcquireDrawTexture(fileName, selectionHash, split));
    } else
#endif
    {
        texture = std::static_pointer_cast<Fast::Texture>(
            mInstance.lock().get()->AcquireDrawTexture(fileName, selectionHash, split));
    }
    acquireTimer.Stop();
    if (texture != nullptr) {
        texFlags = texture->Flags;
        rawTexMetadata.width = texture->Width;
        rawTexMetadata.height = texture->Height;
        rawTexMetadata.h_byte_scale = texture->HByteScale;
        rawTexMetadata.v_pixel_scale = texture->VPixelScale;
        rawTexMetadata.type = texture->Type;
        rawTexMetadata.resource = texture;

        char* tex = reinterpret_cast<char*>(texture->ImageData);

        if (tex != nullptr) {
            (*cmd0)--;
            uintptr_t oldData = (*cmd0)->words.w1;
            // TODO: wtf??
            (*cmd0)->words.w1 = (uintptr_t)tex;

            // if (ourHash != (uint64_t)-1) {
            //     auto res = ResourceLoad(ourHash);
            // }

            (*cmd0)++;
        }

        (*cmd0)--;
        F3DGfx* cmd = (*cmd0);
        uint32_t fmt = C0(21, 3);
        uint32_t size = C0(19, 2);
        uint32_t width = C0(0, 12) + 1;

        if (tex != NULL) {
            Interpreter* gfx = GetSynchronousCommandInterpreter();
            Fast::TextureSplitTimer imageTimer(split ? &split->image : nullptr);
            gfx->GfxDpSetTextureImage(fmt, size, width, fileName, texFlags, rawTexMetadata, tex);
        }
    } else {
        SPDLOG_ERROR("G_SETTIMG_OTR_HASH: Texture is null");
    }

    (*cmd0)++;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    if (split) {
        RecordTextureSplit(*split, splitStart, hash, (unsigned)ucode_handler_index, fileName, texture.get());
    }
#endif
    return false;
}

bool gfx_set_timg_otr_filepath_handler_custom(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    const char* fileName = (char*)cmd->words.w1;

    uint32_t texFlags = 0;
    RawTexMetadata rawTexMetadata = {};

    // Cached + async-aware load (see the hash handler above).
    std::shared_ptr<Fast::Texture> texture =
        std::static_pointer_cast<Fast::Texture>(mInstance.lock().get()->AcquireDrawTexture(fileName));
    if (texture != nullptr) {
        Interpreter* gfx = mInstance.lock().get();
        texFlags = texture->Flags;
        rawTexMetadata.width = texture->Width;
        rawTexMetadata.height = texture->Height;
        rawTexMetadata.h_byte_scale = texture->HByteScale;
        rawTexMetadata.v_pixel_scale = texture->VPixelScale;
        rawTexMetadata.type = texture->Type;
        rawTexMetadata.resource = texture;

        uint32_t fmt = C0(21, 3);
        uint32_t size = C0(19, 2);
        uint32_t width = C0(0, 12) + 1;

        gfx->GfxDpSetTextureImage(fmt, size, width, fileName, texFlags, rawTexMetadata,
                                  reinterpret_cast<char*>(texture->ImageData));
    } else {
        SPDLOG_ERROR("G_SETTIMG_OTR_FILEPATH: Texture is null");
    }
    return false;
}

// G_SETTIMG_PAL: Expose palette_staging data as a texture source
bool gfx_set_timg_pal_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    uint8_t tile = C0(8, 8);
    uint8_t palSlot = C0(0, 8);

    if (palSlot > 1 || gfx->mRdp->palettes[palSlot] == nullptr) {
        SPDLOG_WARN("G_SETTIMG_PAL: invalid palSlot={} or null palette", palSlot);
        return false;
    }

    uint32_t tmemIndex = gfx->mRdp->texture_tile[tile].tmem_index;

    // Use palette_dram_addr (the game-side pointer) as the texture address.
    // Cache key uniqueness: palette_dram_addr changes per sprite, preventing
    // stale texture cache hits (palette_staging is always the same pointer).
    const uint8_t* texAddr = gfx->mRdp->palette_dram_addr[palSlot] != nullptr ? gfx->mRdp->palette_dram_addr[palSlot]
                                                                              : gfx->mRdp->palettes[palSlot];
    uint32_t lineSizeBytes = gfx->mRdp->texture_tile[tile].line_size_bytes;
    if (lineSizeBytes == 0) {
        lineSizeBytes = 256;
    }

    gfx->TextureCacheDelete(texAddr);
    if (gfx->mRdp->palettes[palSlot] != texAddr) {
        gfx->TextureCacheDelete(gfx->mRdp->palettes[palSlot]);
    }

    gfx->mRdp->loaded_texture[tmemIndex].addr = texAddr;
    gfx->mRdp->loaded_texture[tmemIndex].size_bytes = lineSizeBytes;
    gfx->mRdp->loaded_texture[tmemIndex].orig_size_bytes = lineSizeBytes;
    // GetEffectiveLineSize() falls back to tile.line_size_bytes when size,
    // line_size, and full_image_line_size are all equal — the tile stride is
    // configured for palette indexing, not raw-texel sampling, so that fallback
    // would produce garbage. The +1 on full_image_line_size is a tag that
    // trips the "line differs from total" check; it only affects the equality
    // test, never actual reads.
    gfx->mRdp->loaded_texture[tmemIndex].line_size_bytes = lineSizeBytes;
    gfx->mRdp->loaded_texture[tmemIndex].full_image_line_size_bytes = lineSizeBytes + 1;
    gfx->mRdp->loaded_texture[tmemIndex].tex_flags = 0;
    gfx->mRdp->loaded_texture[tmemIndex].raw_tex_metadata = {};
    gfx->mRdp->loaded_texture[tmemIndex].masked = false;
    gfx->mRdp->loaded_texture[tmemIndex].blended = false;
    gfx->mRdp->textures_changed[0] = true;
    gfx->mRdp->textures_changed[1] = true;

    return false;
}

/// G_INVAL_TEX_BY_PAL: invalidate texture-cache entries whose key references
// the given palette DRAM address. Emit this in the command stream whenever a
// shared palette buffer gets rewritten between draws — without it, a later
// draw that shares a texture bitmap with an earlier draw hits the cached GPU
// upload baked with the earlier palette content.
bool gfx_inval_tex_by_pal_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    const uint8_t* palAddr = (const uint8_t*)(uintptr_t)cmd->words.w1;
    if (palAddr != nullptr) {
        gfx->TextureCacheDeleteByPalette(palAddr);
    }
    return false;
}

bool gfx_set_strict_decal_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    gfx->Flush();
    gfx->mRapi->SetStrictDecal(cmd->words.w1 != 0);
    return false;
}

bool gfx_set_fb_handler_custom(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    Interpreter* gfx = mInstance.lock().get();
    gfx->Flush();

    if (cmd->words.w1) {
        gfx->SetFrameBuffer((int32_t)cmd->words.w1, 1.0f);
        gfx->mActiveFrameBuffer = gfx->mFrameBuffers.find((int32_t)cmd->words.w1);
        gfx->mFbActive = true;
    } else {
        gfx->ResetFrameBuffer();
        gfx->mFbActive = false;
        gfx->mActiveFrameBuffer = gfx->mFrameBuffers.end();
    }
    return false;
}

bool gfx_reset_fb_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    gfx->Flush();
    gfx->mFbActive = false;
    gfx->mActiveFrameBuffer = gfx->mFrameBuffers.end();
    gfx->mRapi->StartDrawToFramebuffer(gfx->mRendersToFb ? gfx->mGameFb : 0,
                                       (float)gfx->mCurDimensions.height / gfx->mNativeDimensions.height);
    // Force viewport and scissor to reapply against the main framebuffer, in case a previous smaller
    // framebuffer truncated the values
    gfx->mRdp->viewport_or_scissor_changed = true;
    gfx->mRenderingState.viewport = {};
    gfx->mRenderingState.scissor = {};
    return false;
}

bool gfx_copy_fb_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    bool* hasCopiedPtr = (bool*)cmd->words.w1;

    gfx->Flush();
    gfx->CopyFrameBuffer(C0(11, 11), C0(0, 11), (bool)C0(22, 1), hasCopiedPtr);
    return false;
}

bool gfx_read_fb_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    int32_t width, height;
    [[maybe_unused]] int32_t ulx, uly;
    uint16_t* rgba16Buffer = (uint16_t*)cmd->words.w1;
    int fbId = C0(0, 8);
    bool bswap = C0(8, 1);
    bool toI8 = C0(9, 1);
    ++(*cmd0);
    cmd = *cmd0;
    // Specifying the upper left origin value is unused and unsupported at the renderer level
    ulx = C0(0, 16);
    uly = C0(16, 16);
    width = C1(0, 16);
    height = C1(16, 16);

    gfx->Flush();
    gfx->mRapi->ReadFramebufferToCPU(fbId, width, height, rgba16Buffer);

#ifndef IS_BIGENDIAN
    // byteswap the output to BE
    if (bswap) {
        for (size_t i = 0; i < (size_t)width * height; i++) {
            rgba16Buffer[i] = BE16SWAP(rgba16Buffer[i]);
        }
    }
#endif

    if (toI8) {
        uint8_t* dst = (uint8_t*)rgba16Buffer;
        size_t count = (size_t)width * height;
        for (size_t i = 0; i < count; i++) {
            uint16_t px = rgba16Buffer[i];
            uint8_t r5 = (px >> 11) & 0x1F;
            dst[i] = (r5 << 3) | (r5 >> 2); // 5-bit → 8-bit
        }
    }

    return false;
}

bool gfx_register_blended_texture_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    // Flush incase we are replacing a previous blended texture that hasn't been finialized to the GPU
    gfx->Flush();

    char* timg = (char*)cmd->words.w1;

    ++(*cmd0);
    cmd = *cmd0;

    uint8_t* mask = (uint8_t*)cmd->words.w0;
    uint8_t* replacementTex = (uint8_t*)cmd->words.w1;

    if (!gfx_check_image_signature(timg)) {
        SPDLOG_ERROR(
            "OTR_G_REGBLENDEDTEX: Texture is not a valid OTR resource name, unable to register blended texture");
        return false;
    }

    // With no mask, we should clear the blended texture
    if (mask == nullptr) {
        gfx->UnregisterBlendedTexture(timg);
    } else {
        gfx->RegisterBlendedTexture(timg, mask, replacementTex);
    }

    return false;
}

bool gfx_set_timg_fb_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->Flush();
    gfx->mRapi->SelectTextureFb((uint32_t)cmd->words.w1, 0);
    gfx->mRdp->textures_changed[0] = false;
    gfx->mRdp->textures_changed[1] = false;
    return false;
}

bool gfx_set_grayscale_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->mRdp->grayscale = cmd->words.w1;
    return false;
}

bool gfx_load_block_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpLoadBlock(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
    return false;
}

bool gfx_load_block_wide_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    uint32_t tile = cmd->words.w0 & 0x7;
    uint32_t lrs = cmd->words.w1;

    (*cmd0)++;
    cmd = *cmd0;

    uint32_t uls = (cmd->words.w0 >> 16) & 0xFFFF;
    uint32_t ult = (cmd->words.w0 >> 0) & 0xFFFF;
    uint32_t dxt = (cmd->words.w1 >> 0) & 0xFFF;

    gfx->GfxDpLoadBlock(tile, uls, ult, lrs, dxt);
    return false;
}

bool gfx_load_tile_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpLoadTile(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
    return false;
}

bool gfx_set_tile_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetTile(C0(21, 3), C0(19, 2), C0(9, 9), C0(0, 9), C1(24, 3), C1(20, 4), C1(18, 2), C1(14, 4), C1(10, 4),
                      C1(8, 2), C1(4, 4), C1(0, 4));
    return false;
}

bool gfx_set_tile_size_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetTileSize(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
    return false;
}

bool gfx_set_tile_size_interp_handler_rdp(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    Interpreter* gfx = mInstance.lock().get();

    if (gfx->mInterpolationIndex == gfx->mInterpolationIndexTarget) {
        int tile = C1(24, 3);
        gfx->GfxDpSetTileSize(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
        ++(*cmd0);
        memcpy(&gfx->mRdp->texture_tile[tile].uls, &(*cmd0)->words.w0, sizeof(float));
        memcpy(&gfx->mRdp->texture_tile[tile].ult, &(*cmd0)->words.w1, sizeof(float));
        ++(*cmd0);
        memcpy(&gfx->mRdp->texture_tile[tile].lrs, &(*cmd0)->words.w0, sizeof(float));
        memcpy(&gfx->mRdp->texture_tile[tile].lrt, &(*cmd0)->words.w1, sizeof(float));
    } else {
        ++(*cmd0);
        ++(*cmd0);
    }

    return false;
}

bool gfx_set_interpolation_index_target(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    Interpreter* gfx = mInstance.lock().get();

    gfx->mInterpolationIndexTarget = cmd->words.w1;
    return false;
}

bool gfx_set_tile_scroll_interp_handler_rdp(F3DGfx** cmd0) {
    F3DGfx* cmd = *cmd0;
    Interpreter* gfx = mInstance.lock().get();

    int tile = (int)((cmd->words.w1 >> 24) & 0x7);
    // Use the exact fraction the matrix interpolation applied for this sub-frame so UVs
    // stay in lockstep with the vertices. Fall back to even spacing if unset.
    float step = gfx->mInterpolationFrac;
    if (step <= 0.0f) {
        int total = gfx->mInterpolationTotal > 0 ? gfx->mInterpolationTotal : 1;
        step = (float)(gfx->mInterpolationIndex + 1) / (float)total;
    }

    float uls, ult, span_s, span_t, delta_uls, delta_ult;

    ++(*cmd0); cmd = *cmd0;
    memcpy(&uls, &cmd->words.w0, sizeof(float));
    memcpy(&ult, &cmd->words.w1, sizeof(float));

    ++(*cmd0); cmd = *cmd0;
    memcpy(&span_s, &cmd->words.w0, sizeof(float));
    memcpy(&span_t, &cmd->words.w1, sizeof(float));

    ++(*cmd0); cmd = *cmd0;
    memcpy(&delta_uls, &cmd->words.w0, sizeof(float));
    memcpy(&delta_ult, &cmd->words.w1, sizeof(float));

    float iuls = uls + delta_uls * (step - 1.0f);
    float iult = ult + delta_ult * (step - 1.0f);

    gfx->mRdp->texture_tile[tile].uls = iuls;
    gfx->mRdp->texture_tile[tile].ult = iult;
    gfx->mRdp->texture_tile[tile].lrs = iuls + span_s;
    gfx->mRdp->texture_tile[tile].lrt = iult + span_t;
    gfx->mRdp->textures_changed[0] = true;
    gfx->mRdp->textures_changed[1] = true;

    return false;
}

bool gfx_load_tlut_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpLoadTlut(C1(24, 3), C1(14, 10));
    return false;
}

bool gfx_set_env_color_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetEnvColor(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
    return false;
}

bool gfx_set_prim_color_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetPrimColor(C0(8, 8), C0(0, 8), C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
    return false;
}

bool gfx_set_fog_color_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetFogColor(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
    return false;
}

// CENTER/SCALE and K4/K5 are wired as combiner inputs, so the standard (A-B)*C+D
// shader path covers their common uses. TODO: chroma-key width/threshold
// gating from G_SETKEYR/GB (wR/wG/wB ignored) and the YUV->RGB matrix K0..K3
// applied during texture sampling.
// G_SETKEYR: w1 = [wR:12 | cR:8 | sR:8]
bool gfx_set_key_r_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    if (gfx->mBufVboNumTris > 0 && (gfx->mRdp->key_center.r != C1(8, 8) || gfx->mRdp->key_scale.r != C1(0, 8))) {
        gfx->Flush();
    }
    gfx->mRdp->key_center.r = C1(8, 8);
    gfx->mRdp->key_scale.r = C1(0, 8);
    return false;
}

// G_SETKEYGB: w0 = [op:8 | wG:12 | _:4 | wB:12], w1 = [cG:8 | sG:8 | cB:8 | sB:8]
bool gfx_set_key_gb_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    if (gfx->mBufVboNumTris > 0 && (gfx->mRdp->key_center.g != C1(24, 8) || gfx->mRdp->key_scale.g != C1(16, 8) ||
                                    gfx->mRdp->key_center.b != C1(8, 8) || gfx->mRdp->key_scale.b != C1(0, 8))) {
        gfx->Flush();
    }
    gfx->mRdp->key_center.g = C1(24, 8);
    gfx->mRdp->key_scale.g = C1(16, 8);
    gfx->mRdp->key_center.b = C1(8, 8);
    gfx->mRdp->key_scale.b = C1(0, 8);
    return false;
}

// G_SETCONVERT: w0 = [op:8 | k0:9 | k1:9 | k2_hi:4], w1 = [k2_lo:5 | k3:9 | k4:9 | k5:9]
// K0..K5 are signed 9-bit values; sign-extend after decoding.
bool gfx_set_convert_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    // K4/K5 feed the combiner uniforms; conservatively flush before changing them
    if (gfx->mBufVboNumTris > 0) {
        gfx->Flush();
    }
    gfx->mRdp->convert_k[0] = sign_extend_9(C0(13, 9));
    gfx->mRdp->convert_k[1] = sign_extend_9(C0(4, 9));
    // k2 is split across w0 and w1
    gfx->mRdp->convert_k[2] = sign_extend_9((C0(0, 4) << 5) | C1(27, 5));
    gfx->mRdp->convert_k[3] = sign_extend_9(C1(18, 9));
    gfx->mRdp->convert_k[4] = sign_extend_9(C1(9, 9));
    gfx->mRdp->convert_k[5] = sign_extend_9(C1(0, 9));
    return false;
}

bool gfx_set_blend_color_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetBlendColor(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
    return false;
}

bool gfx_set_fill_color_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetFillColor((uint32_t)cmd->words.w1);
    return false;
}

bool gfx_set_intensity_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetGrayscaleColor(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
    return false;
}

bool gfx_set_combine_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = GetSynchronousCommandInterpreter();
    F3DGfx* cmd = *cmd0;

    gfx->GfxDpSetCombineMode(
        color_comb(C0(20, 4), C1(28, 4), C0(15, 5), C1(15, 3)), alpha_comb(C0(12, 3), C1(12, 3), C0(9, 3), C1(9, 3)),
        color_comb(C0(5, 4), C1(24, 4), C0(0, 5), C1(6, 3)), alpha_comb(C1(21, 3), C1(3, 3), C1(18, 3), C1(0, 3)));
    return false;
}

bool gfx_tex_rect_and_flip_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    int8_t opcode = (int8_t)(cmd->words.w0 >> 24);
    int32_t lrx, lry, tile, ulx, uly;
    uint32_t uls, ult, dsdx, dtdy;

    lrx = C0(12, 12);
    lry = C0(0, 12);
    tile = C1(24, 3);
    ulx = C1(12, 12);
    uly = C1(0, 12);
    // TODO make sure I don't need to increment cmd0
    ++(*cmd0);
    cmd = *cmd0;
    uls = C1(16, 16);
    ult = C1(0, 16);
    ++(*cmd0);
    cmd = *cmd0;
    dsdx = C1(16, 16);
    dtdy = C1(0, 16);

    gfx->GfxDpTextureRectangle(ulx, uly, lrx, lry, tile, uls, ult, dsdx, dtdy, opcode == RDP_G_TEXRECTFLIP);
    return false;
}

bool gfx_tex_rect_wide_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    int8_t opcode = (int8_t)(cmd->words.w0 >> 24);
    int32_t lrx, lry, tile, ulx, uly;
    uint32_t uls, ult, dsdx, dtdy;

    lrx = static_cast<int32_t>((C0(0, 24) << 8)) >> 8;
    lry = static_cast<int32_t>((C1(0, 24) << 8)) >> 8;
    tile = C1(24, 3);
    ++(*cmd0);
    cmd = *cmd0;
    ulx = static_cast<int32_t>((C0(0, 24) << 8)) >> 8;
    uly = static_cast<int32_t>((C1(0, 24) << 8)) >> 8;
    ++(*cmd0);
    cmd = *cmd0;
    uls = C0(16, 16);
    ult = C0(0, 16);
    dsdx = C1(16, 16);
    dtdy = C1(0, 16);
    gfx->GfxDpTextureRectangle(ulx, uly, lrx, lry, tile, uls, ult, dsdx, dtdy, opcode == RDP_G_TEXRECTFLIP);
    return false;
}

bool gfx_image_rect_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *cmd0;
    int16_t tile, iw, ih;
    int16_t x0, y0, s0, t0;
    int16_t x1, y1, s1, t1;
    tile = C0(0, 3);
    iw = C1(16, 16);
    ih = C1(0, 16);
    cmd = ++(*cmd0);
    x0 = C0(16, 16);
    y0 = C0(0, 16);
    s0 = C1(16, 16);
    t0 = C1(0, 16);
    cmd = ++(*cmd0);
    x1 = C0(16, 16);
    y1 = C0(0, 16);
    s1 = C1(16, 16);
    t1 = C1(0, 16);
    gfx->GfxDpImageRectangle(tile, iw, ih, x0, y0, s0, t0, x1, y1, s1, t1);

    return false;
}

bool gfx_fill_rect_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->GfxDpFillRectangle(C1(12, 12), C1(0, 12), C0(12, 12), C0(0, 12));
    return false;
}

bool gfx_fill_wide_rect_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);
    int32_t lrx, lry, ulx, uly;

    lrx = (int32_t)(C0(0, 24) << 8) >> 8;
    lry = (int32_t)(C1(0, 24) << 8) >> 8;
    cmd = ++(*cmd0);
    ulx = (int32_t)(C0(0, 24) << 8) >> 8;
    uly = (int32_t)(C1(0, 24) << 8) >> 8;
    gfx->GfxDpFillRectangle(ulx, uly, lrx, lry);

    return false;
}

bool gfx_SetScissor_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->GfxDpSetScissor(C1(24, 2), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
    return false;
}

bool gfx_set_z_img_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->GfxDpSetZImage(gfx->SegAddr(cmd->words.w1));
    return false;
}

bool gfx_set_c_img_handler_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->GfxDpSetColorImage(C0(21, 3), C0(19, 2), C0(0, 11), gfx->SegAddr(cmd->words.w1));
    return false;
}

bool gfx_rdp_set_other_mode_rdp(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->GfxDpSetOtherMode(C0(0, 24), (uint32_t)cmd->words.w1);
    return false;
}

bool gfx_bg_copy_handler_s2dex(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    if (!gfx->mMarkerOn) {
        gfx->Gfxs2dexBgCopy((F3DuObjBg*)cmd->words.w1); // not gfx->SegAddr here it seems
    }
    return false;
}

bool gfx_bg_1cyc_handler_s2dex(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->Gfxs2dexBg1cyc((F3DuObjBg*)cmd->words.w1);
    return false;
}

bool gfx_obj_rectangle_handler_s2dex(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    if (!gfx->mMarkerOn) {
        gfx->Gfxs2dexRecyCopy((F3DuObjSprite*)cmd->words.w1); // not gfx->SegAddr here it seems
    }
    return false;
}

bool gfx_extra_geometry_mode_handler_custom(F3DGfx** cmd0) {
    Interpreter* gfx = mInstance.lock().get();
    F3DGfx* cmd = *(cmd0);

    gfx->GfxSpExtraGeometryMode(~C0(0, 24), (uint32_t)cmd->words.w1);
    return false;
}

bool gfx_stubbed_command_handler(F3DGfx** cmd0) {
    return false;
}

bool gfx_spnoop_command_handler_f3dex2(F3DGfx** cmd0) {
    return false;
}

template <GfxOpcodeHandlerFunc Handler>
static bool gfx_otr_filepath_dispatch(F3DGfx** cmd) {
    // OTR filepath handlers expect a native string pointer in w1.
    const uintptr_t w1 = (uintptr_t)(*cmd)->words.w1;
    if (w1 < 0x10000
#if UINTPTR_MAX > 0xFFFFFFFFu
        || w1 > 0x0000FFFFFFFFFFFFull
#endif
    ) {
        ++g_exec_stack.currCmd();
        return true;
    }
    return Handler(cmd);
}

class UcodeHandler {
  public:
    inline constexpr UcodeHandler(
        std::initializer_list<std::pair<int8_t, std::pair<const char*, GfxOpcodeHandlerFunc>>> initializer) {
        std::fill(std::begin(mHandlers), std::end(mHandlers),
                  std::pair<const char*, GfxOpcodeHandlerFunc>(nullptr, nullptr));

        for (const auto& [opcode, handler] : initializer) {
            mHandlers[static_cast<uint8_t>(opcode)] = handler;
        }
    }

    constexpr bool contains(int8_t opcode) const {
        return mHandlers[static_cast<uint8_t>(opcode)].first != nullptr;
    }

    constexpr std::pair<const char*, GfxOpcodeHandlerFunc> at(int8_t opcode) const {
        return mHandlers[static_cast<uint8_t>(opcode)];
    }

  private:
    std::pair<const char*, GfxOpcodeHandlerFunc> mHandlers[std::numeric_limits<uint8_t>::max() + 1];
};

static constexpr UcodeHandler rdpHandlers = {
    { RDP_G_SETTARGETINTERPINDEX,
      { "G_SETTARGETINTERPINDEX", gfx_set_interpolation_index_target } }, // G_SETTARGETINTERPINDEX
    { RDP_G_SETTILESIZE_INTERP,
      { "G_SETTILESIZE_INTERP", gfx_set_tile_size_interp_handler_rdp } },            // G_SETTILESIZE_INTERP
    { RDP_G_SETTILESCROLL_INTERP,
      { "G_SETTILESCROLL_INTERP", gfx_set_tile_scroll_interp_handler_rdp } },        // G_SETTILESCROLL_INTERP
    { RDP_G_TEXRECT, { "G_TEXRECT", gfx_tex_rect_and_flip_handler_rdp } },           // G_TEXRECT (-28)
    { RDP_G_TEXRECTFLIP, { "G_TEXRECTFLIP", gfx_tex_rect_and_flip_handler_rdp } },   // G_TEXRECTFLIP (-27)
    { RDP_G_RDPLOADSYNC, { "mRdpLOADSYNC", gfx_stubbed_command_handler } },          // mRdpLOADSYNC (-26)
    { RDP_G_RDPPIPESYNC, { "mRdpPIPESYNC", gfx_stubbed_command_handler } },          // mRdpPIPESYNC (-25)
    { RDP_G_RDPTILESYNC, { "mRdpTILESYNC", gfx_stubbed_command_handler } },          // mRdpPIPESYNC (-24)
    { RDP_G_RDPFULLSYNC, { "mRdpFULLSYNC", gfx_stubbed_command_handler } },          // mRdpFULLSYNC (-23)
    { RDP_G_SETKEYGB, { "G_SETKEYGB", gfx_set_key_gb_handler_rdp } },                // G_SETKEYGB (-22)
    { RDP_G_SETKEYR, { "G_SETKEYR", gfx_set_key_r_handler_rdp } },                   // G_SETKEYR (-21)
    { RDP_G_SETCONVERT, { "G_SETCONVERT", gfx_set_convert_handler_rdp } },           // G_SETCONVERT (-20)
    { RDP_G_SETSCISSOR, { "G_SETSCISSOR", gfx_SetScissor_handler_rdp } },            // G_SETSCISSOR (-19)
    { RDP_G_SETPRIMDEPTH, { "G_SETPRIMDEPTH", gfx_set_prim_depth_handler_rdp } },    // G_SETPRIMDEPTH (-18)
    { RDP_G_RDPSETOTHERMODE, { "mRdpSETOTHERMODE", gfx_rdp_set_other_mode_rdp } },   // mRdpSETOTHERMODE (-17)
    { RDP_G_LOADTLUT, { "G_LOADTLUT", gfx_load_tlut_handler_rdp } },                 // G_LOADTLUT (-16)
    { RDP_G_SETTILESIZE, { "G_SETTILESIZE", gfx_set_tile_size_handler_rdp } },       // G_SETTILESIZE (-14)
    { RDP_G_LOADBLOCK, { "G_LOADBLOCK", gfx_load_block_handler_rdp } },              // G_LOADBLOCK (-13)
    { RDP_G_LOADTILE, { "G_LOADTILE", gfx_load_tile_handler_rdp } },                 // G_LOADTILE (-12)
    { RDP_G_SETTILE, { "G_SETTILE", gfx_set_tile_handler_rdp } },                    // G_SETTILE (-11)
    { RDP_G_FILLRECT, { "G_FILLRECT", gfx_fill_rect_handler_rdp } },                 // G_FILLRECT (-10)
    { RDP_G_SETFILLCOLOR, { "G_SETFILLCOLOR", gfx_set_fill_color_handler_rdp } },    // G_SETFILLCOLOR (-9)
    { RDP_G_SETFOGCOLOR, { "G_SETFOGCOLOR", gfx_set_fog_color_handler_rdp } },       // G_SETFOGCOLOR (-8)
    { RDP_G_SETBLENDCOLOR, { "G_SETBLENDCOLOR", gfx_set_blend_color_handler_rdp } }, // G_SETBLENDCOLOR (-7)
    { RDP_G_SETPRIMCOLOR, { "G_SETPRIMCOLOR", gfx_set_prim_color_handler_rdp } },    // G_SETPRIMCOLOR (-6)
    { RDP_G_SETENVCOLOR, { "G_SETENVCOLOR", gfx_set_env_color_handler_rdp } },       // G_SETENVCOLOR (-5)
    { RDP_G_SETCOMBINE, { "G_SETCOMBINE", gfx_set_combine_handler_rdp } },           // G_SETCOMBINE (-4)
    { RDP_G_SETTIMG, { "G_SETTIMG", gfx_set_timg_handler_rdp } },                    // G_SETTIMG (-3)
    { RDP_G_SETZIMG, { "G_SETZIMG", gfx_set_z_img_handler_rdp } },                   // G_SETZIMG (-2)
    { RDP_G_SETCIMG, { "G_SETCIMG", gfx_set_c_img_handler_rdp } },                   // G_SETCIMG (-1)
};

static constexpr UcodeHandler otrHandlers = {
    { OTR_G_SETTIMG_OTR_HASH,
      { "G_SETTIMG_OTR_HASH", gfx_set_timg_otr_hash_handler_custom } },       // G_SETTIMG_OTR_HASH (0x20)
    { OTR_G_SETFB, { "G_SETFB", gfx_set_fb_handler_custom } },                // G_SETFB (0x21)
    { OTR_G_RESETFB, { "G_RESETFB", gfx_reset_fb_handler_custom } },          // G_RESETFB (0x22)
    { OTR_G_SETTIMG_FB, { "G_SETTIMG_FB", gfx_set_timg_fb_handler_custom } }, // G_SETTIMG_FB (0x23)
    { OTR_G_VTX_OTR_FILEPATH,
      { "G_VTX_OTR_FILEPATH", gfx_otr_filepath_dispatch<gfx_vtx_otr_filepath_handler_custom> } },
    { OTR_G_SETTIMG_OTR_FILEPATH,
      { "G_SETTIMG_OTR_FILEPATH", gfx_otr_filepath_dispatch<gfx_set_timg_otr_filepath_handler_custom> } },
    { OTR_G_TRI1_OTR, { "G_TRI1_OTR", gfx_tri1_otr_handler_f3dex2 } },          // G_TRI1_OTR (0x26)
    { OTR_G_DL_OTR_FILEPATH, { "G_DL_OTR_FILEPATH", gfx_otr_filepath_dispatch<gfx_dl_otr_filepath_handler_custom> } },
    { OTR_G_PUSHCD, { "G_PUSHCD", gfx_otr_filepath_dispatch<gfx_pushcd_handler_custom> } },
    { OTR_G_MTX_OTR_FILEPATH,
      { "G_MTX_OTR_FILEPATH", gfx_otr_filepath_dispatch<gfx_mtx_otr_filepath_handler_custom> } },
    { OTR_G_DL_OTR_HASH, { "G_DL_OTR_HASH", gfx_dl_otr_hash_handler_custom } }, // G_DL_OTR_HASH (0x31)
    { OTR_G_VTX_OTR_HASH, { "G_VTX_OTR_HASH", gfx_vtx_hash_handler_custom } },  // G_VTX_OTR_HASH (0x32)
    { OTR_G_MARKER, { "G_MARKER", gfx_marker_handler_otr } },                   // G_MARKER (0X33)
    { OTR_G_INVALTEXCACHE, { "G_INVALTEXCACHE", gfx_invalidate_tex_cache_handler_f3dex2 } }, // G_INVALTEXCACHE (0X34)
    { OTR_G_BRANCH_Z_OTR, { "G_BRANCH_Z_OTR", gfx_branch_z_otr_handler_f3dex2 } },           // G_BRANCH_Z_OTR (0x35)
    { OTR_G_MTX_OTR, { "G_MTX_OTR", gfx_mtx_otr_handler_custom } },                          // G_MTX_OTR (0x36)
    { OTR_G_TEXRECT_WIDE, { "G_TEXRECT_WIDE", gfx_tex_rect_wide_handler_custom } },          // G_TEXRECT_WIDE (0x37)
    { OTR_G_FILLWIDERECT, { "G_FILLWIDERECT", gfx_fill_wide_rect_handler_custom } },         // G_FILLWIDERECT (0x38)
    { OTR_G_SETGRAYSCALE, { "G_SETGRAYSCALE", gfx_set_grayscale_handler_custom } },          // G_SETGRAYSCALE (0x39)
    { OTR_G_EXTRAGEOMETRYMODE,
      { "G_EXTRAGEOMETRYMODE", gfx_extra_geometry_mode_handler_custom } }, // G_EXTRAGEOMETRYMODE (0x3a)
    { OTR_G_COPYFB, { "G_COPYFB", gfx_copy_fb_handler_custom } },          // G_COPYFB (0x3b)
    { OTR_G_IMAGERECT, { "G_IMAGERECT", gfx_image_rect_handler_custom } }, // G_IMAGERECT (0x3c)
    { OTR_G_DL_INDEX, { "G_DL_INDEX", gfx_dl_index_handler } },            // G_DL_INDEX (0x3d)
    { OTR_G_READFB, { "G_READFB", gfx_read_fb_handler_custom } },          // G_READFB (0x3e)
    { OTR_G_REGBLENDEDTEX,
      { "G_REGBLENDEDTEX", gfx_register_blended_texture_handler_custom } },         // G_REGBLENDEDTEX (0x3f)
    { OTR_G_SETINTENSITY, { "G_SETINTENSITY", gfx_set_intensity_handler_custom } }, // G_SETINTENSITY (0x40)
    { OTR_G_SETTIMG_PAL, { "G_SETTIMG_PAL", gfx_set_timg_pal_handler_custom } },    // G_SETTIMG_PAL (0x41)
    { OTR_G_MOVEMEM_HASH, { "OTR_G_MOVEMEM_HASH", gfx_movemem_handler_otr } },      // OTR_G_MOVEMEM_HASH
    { OTR_G_PUSH_SHADER, { "G_PUSH_SHADER", gfx_push_shader } },
    { OTR_G_SETUNIFORM, { "G_SETUNIFORM", gfx_set_uniform_handler_custom } },
    { OTR_G_POP_SHADER, { "G_POP_SHADER", gfx_pop_shader } },
    { RDP_G_LOADBLOCK_WIDE, { "G_LOADBLOCK_WIDE", gfx_load_block_wide_handler_rdp } }, // RDP_G_LOADBLOCK_WIDE (-15)
    { RDP_G_VTX_WIDE, { "G_VTX_WIDE", gfx_vtx_handler_f3dex2 } },                      // RDP_G_VTX_WIDE (-16)
    { RDP_G_TRI1_WIDE, { "G_TRI1_WIDE", gfx_tri1_handler_f3dex2 } },                   // RDP_G_TRI1_WIDE (-17)
    { OTR_G_INVAL_TEX_BY_PAL, { "G_INVAL_TEX_BY_PAL", gfx_inval_tex_by_pal_handler_custom } },
    { OTR_G_SET_STRICT_DECAL, { "G_SET_STRICT_DECAL", gfx_set_strict_decal_handler_custom } },
};

static constexpr UcodeHandler f3dex2Handlers = {
    { F3DEX2_G_NOOP, { "G_NOOP", gfx_noop_handler_f3dex2 } },
    { F3DEX2_G_SPNOOP, { "G_SPNOOP", gfx_noop_handler_f3dex2 } },
    { F3DEX2_G_CULLDL, { "G_CULLDL", gfx_cull_dl_handler_f3dex2 } },
    { F3DEX2_G_MTX, { "G_MTX", gfx_mtx_handler_f3dex2 } },
    { F3DEX2_G_POPMTX, { "G_POPMTX", gfx_pop_mtx_handler_f3dex2 } },
    { F3DEX2_G_MOVEMEM, { "G_MOVEMEM", gfx_movemem_handler_f3dex2 } },
    { F3DEX2_G_MOVEWORD, { "G_MOVEWORD", gfx_moveword_handler_f3dex2 } },
    { F3DEX2_G_TEXTURE, { "G_TEXTURE", gfx_texture_handler_f3dex2 } },
    { F3DEX2_G_VTX, { "G_VTX", gfx_vtx_handler_f3dex2 } },
    { F3DEX2_G_MODIFYVTX, { "G_MODIFYVTX", gfx_modify_vtx_handler_f3dex2 } },
    { F3DEX2_G_DL, { "G_DL", gfx_dl_handler_common } },
    { F3DEX2_G_ENDDL, { "G_ENDDL", gfx_end_dl_handler_common } },
    { F3DEX2_G_GEOMETRYMODE, { "G_GEOMETRYMODE", gfx_geometry_mode_handler_f3dex2 } },
    { F3DEX2_G_TRI1, { "G_TRI1", gfx_tri1_handler_f3dex2 } },
    { F3DEX2_G_TRI2, { "G_TRI2", gfx_tri2_handler_f3dex } },
    { F3DEX2_G_QUAD, { "G_QUAD", gfx_quad_handler_f3dex2 } },
    { F3DEX2_G_SETOTHERMODE_L, { "G_SETOTHERMODE_L", gfx_othermode_l_handler_f3dex2 } },
    { F3DEX2_G_SETOTHERMODE_H, { "G_SETOTHERMODE_H", gfx_othermode_h_handler_f3dex2 } },
};

static constexpr UcodeHandler f3dexHandlers = {
    { F3DEX_G_NOOP, { "G_NOOP", gfx_noop_handler_f3dex2 } },
    { F3DEX_G_CULLDL, { "G_CULLDL", gfx_cull_dl_handler_f3dex2 } },
    { F3DEX_G_MTX, { "G_MTX", gfx_mtx_handler_f3d } },
    { F3DEX_G_POPMTX, { "G_POPMTX", gfx_pop_mtx_handler_f3d } },
    { F3DEX_G_MOVEMEM, { "G_POPMEM", gfx_movemem_handler_f3d } },
    { F3DEX_G_MOVEWORD, { "G_MOVEWORD", gfx_moveword_handler_f3d } },
    { F3DEX_G_TEXTURE, { "G_TEXTURE", gfx_texture_handler_f3d } },
    { F3DEX_G_SETOTHERMODE_L, { "G_SETOTHERMODE_L", gfx_othermode_l_handler_f3d } },
    { F3DEX_G_SETOTHERMODE_H, { "G_SETOTHERMODE_H", gfx_othermode_h_handler_f3d } },
    { F3DEX_G_SETGEOMETRYMODE, { "G_SETGEOMETRYMODE", gfx_set_geometry_mode_handler_f3dex } },
    { F3DEX_G_CLEARGEOMETRYMODE, { "G_CLEARGEOMETRYMODE", gfx_clear_geometry_mode_handler_f3dex } },
    { F3DEX_G_VTX, { "G_VTX", gfx_vtx_handler_f3dex } },
    { F3DEX_G_TRI1, { "G_TRI1", gfx_tri1_handler_f3dex } },
    { F3DEX_G_MODIFYVTX, { "G_MODIFYVTX", gfx_modify_vtx_handler_f3dex2 } },
    { F3DEX_G_DL, { "G_DL", gfx_dl_handler_common } },
    { F3DEX_G_ENDDL, { "G_ENDDL", gfx_end_dl_handler_common } },
    { F3DEX_G_TRI2, { "G_TRI2", gfx_tri2_handler_f3dex } },
    { F3DEX_G_SPNOOP, { "G_SPNOOP", gfx_spnoop_command_handler_f3dex2 } },
    { F3DEX_G_RDPHALF_1, { "mRdpHALF_1", gfx_stubbed_command_handler } },
    { F3DEX_G_QUAD, { "G_QUAD", gfx_quad_handler_f3dex } },
};

static constexpr UcodeHandler f3dHandlers = {
    { F3DEX_G_NOOP, { "G_NOOP", gfx_noop_handler_f3dex2 } },
    { F3DEX_G_CULLDL, { "G_CULLDL", gfx_cull_dl_handler_f3dex2 } },
    { F3DEX_G_MTX, { "G_MTX", gfx_mtx_handler_f3d } },
    { F3DEX_G_POPMTX, { "G_POPMTX", gfx_pop_mtx_handler_f3d } },
    { F3DEX_G_MOVEMEM, { "G_POPMEM", gfx_movemem_handler_f3d } },
    { F3DEX_G_MOVEWORD, { "G_MOVEWORD", gfx_moveword_handler_f3d } },
    { F3DEX_G_TEXTURE, { "G_TEXTURE", gfx_texture_handler_f3d } },
    { F3DEX_G_SETOTHERMODE_L, { "G_SETOTHERMODE_L", gfx_othermode_l_handler_f3d } },
    { F3DEX_G_SETOTHERMODE_H, { "G_SETOTHERMODE_H", gfx_othermode_h_handler_f3d } },
    { F3DEX_G_SETGEOMETRYMODE, { "G_SETGEOMETRYMODE", gfx_set_geometry_mode_handler_f3dex } },
    { F3DEX_G_CLEARGEOMETRYMODE, { "G_CLEARGEOMETRYMODE", gfx_clear_geometry_mode_handler_f3dex } },
    { F3DEX_G_VTX, { "G_VTX", gfx_vtx_handler_f3d } },
    { F3DEX_G_TRI1, { "G_TRI1", gfx_tri1_handler_f3d } },
    { F3DEX_G_MODIFYVTX, { "G_MODIFYVTX", gfx_modify_vtx_handler_f3dex2 } },
    { F3DEX_G_DL, { "G_DL", gfx_dl_handler_common } },
    { F3DEX_G_ENDDL, { "G_ENDDL", gfx_end_dl_handler_common } },
    { F3DEX_G_TRI2, { "G_TRI2", gfx_tri2_handler_f3dex } },
    { F3DEX_G_SPNOOP, { "G_SPNOOP", gfx_spnoop_command_handler_f3dex2 } },
    { F3DEX_G_RDPHALF_1, { "mRdpHALF_1", gfx_stubbed_command_handler } },
};

// LUSTODO: These S2DEX commands have different opcode numbers on F3DEX2 vs other ucodes. More research needs to be done
// to see if the implementations are different.
static constexpr UcodeHandler s2dexHandlers = {
    { F3DEX2_G_BG_COPY, { "G_BG_COPY", gfx_bg_copy_handler_s2dex } },
    { F3DEX2_G_BG_1CYC, { "G_BG_1CYC", gfx_bg_1cyc_handler_s2dex } },
    { F3DEX2_G_OBJ_RENDERMODE, { "G_OBJ_RENDERMODE", gfx_stubbed_command_handler } },
    { F3DEX2_G_OBJ_RECTANGLE_R, { "G_OBJ_RECTANGLE_R", gfx_stubbed_command_handler } },
    { F3DEX2_G_OBJ_RECTANGLE, { "G_OBJ_RECTANGLE", gfx_obj_rectangle_handler_s2dex } },
    { F3DEX2_G_DL, { "G_DL", gfx_dl_handler_common } },
    { F3DEX2_G_ENDDL, { "G_ENDDL", gfx_end_dl_handler_common } },
};

struct UcodeDispatch {
    const UcodeHandler* names;
    std::array<GfxOpcodeHandlerFunc, 256> handlers;
};

static constexpr UcodeDispatch BuildOpcodeDispatch(const UcodeHandler* ucode) {
    UcodeDispatch dispatch{ ucode, {} };
    for (size_t i = 0; i < dispatch.handlers.size(); ++i) {
        const auto opcode = static_cast<int8_t>(i);
        // Match the interpreter's OTR, RDP, then microcode precedence.
        if (otrHandlers.contains(opcode)) {
            dispatch.handlers[i] = otrHandlers.at(opcode).second;
        } else if (rdpHandlers.contains(opcode)) {
            dispatch.handlers[i] = rdpHandlers.at(opcode).second;
        } else if (ucode != nullptr) {
            dispatch.handlers[i] = ucode->at(opcode).second;
        }
    }
    return dispatch;
}

static constexpr auto f3dDispatch = BuildOpcodeDispatch(&f3dHandlers);
static constexpr auto f3dexDispatch = BuildOpcodeDispatch(&f3dexHandlers);
static constexpr auto f3dex2Dispatch = BuildOpcodeDispatch(&f3dex2Handlers);
static constexpr auto s2dexDispatch = BuildOpcodeDispatch(&s2dexHandlers);
static constexpr auto invalidUcodeDispatch = BuildOpcodeDispatch(nullptr);

static constexpr std::array ucode_dispatch = {
    &f3dDispatch,    // ucode_f3db
    &f3dDispatch,    // ucode_f3d
    &f3dexDispatch,  // ucode_f3dex
    &f3dexDispatch,  // ucode_f3dexb
    &f3dex2Dispatch, // ucode_f3dex2
    &s2dexDispatch,  // ucode_s2dex
};

const char* GfxGetOpcodeName(int8_t opcode) {
    if (otrHandlers.contains(opcode)) {
        return otrHandlers.at(opcode).first;
    }

    if (rdpHandlers.contains(opcode)) {
        return rdpHandlers.at(opcode).first;
    }

    if (ucode_handler_index < ucode_dispatch.size()) {
        const auto* names = ucode_dispatch[ucode_handler_index]->names;
        if (names->contains(opcode)) {
            return names->at(opcode).first;
        } else {
            SPDLOG_CRITICAL("Unhandled OP code: 0x{:X}, for loaded ucode: {}", (uint8_t)opcode,
                            (uint32_t)ucode_handler_index);
        }
    } else {
        SPDLOG_CRITICAL("Unhandled OP code: 0x{:X}, invalid ucode: {}", (uint8_t)opcode, (uint32_t)ucode_handler_index);
    }

    return nullptr;
}

// TODO, implement a system where we can get the current opcode handler by writing to the GWords. If the powers that be
// are OK with that...
static void gfx_set_ucode_handler(UcodeHandlers ucode) {
    // Loaded ucode must be in range of the supported ucode_handlers
    assert(ucode < ucode_max);
    Interpreter* gfx = mInstance.lock().get();
    ucode_handler_index = ucode;

    // Reset some RSP state values upon ucode load to deal with hardware quirks discovered by emulators
    switch (ucode) {
        case ucode_f3d:
        case ucode_f3db:
        case ucode_f3dex:
        case ucode_f3dexb:
        case ucode_f3dex2:
            gfx->mRsp->fog_mul = 0;
            gfx->mRsp->fog_offset = 0;
            break;
        default:
            break;
    }
}

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(USE_GBI_TRACE)
static std::array<uint8_t, 6> DecodeTri2(const F3DGfx* cmd) {
    return { static_cast<uint8_t>(C0(17, 7)), static_cast<uint8_t>(C0(9, 7)), static_cast<uint8_t>(C0(1, 7)),
             static_cast<uint8_t>(C1(17, 7)), static_cast<uint8_t>(C1(9, 7)), static_cast<uint8_t>(C1(1, 7)) };
}

template <bool Normals, bool Alpha, bool Textured = true>
static size_t PackReadyTri2Run(F3DGfx* cmd, LoadedVertex* loaded, const int8_t* batchSlots, float* output, size_t limit) {
    constexpr auto tri2Opcode = static_cast<uint8_t>(F3DEX_G_TRI2);
    static_assert(f3dDispatch.handlers[tri2Opcode] == gfx_tri2_handler_f3dex);
    size_t commands = 0;
    for (; commands < limit && static_cast<uint8_t>(cmd->words.w0 >> 24) == tri2Opcode; ++cmd, ++commands) {
        const auto indices = DecodeTri2(cmd);
        // Fallback before touching the loaded-vertex pool if any index is outside
        // the normal slots. Both triangles must be writable without a flush.
        if ((indices[0] | indices[1] | indices[2] | indices[3] | indices[4] | indices[5]) >= MAX_VERTICES) {
            break;
        }
        LoadedVertex* const vertices[6] = { &loaded[indices[0]], &loaded[indices[1]], &loaded[indices[2]],
                                            &loaded[indices[3]], &loaded[indices[4]], &loaded[indices[5]] };
        const uint8_t history = vertices[0]->mtx_slot;
        const int8_t slot = batchSlots[history];
        if (slot < 0 || vertices[1]->mtx_slot != history || vertices[2]->mtx_slot != history ||
            vertices[3]->mtx_slot != history || vertices[4]->mtx_slot != history || vertices[5]->mtx_slot != history) {
            break;
        }
        const uint8_t matrix = static_cast<uint8_t>(slot);
        const uint8_t slots[6] = { matrix, matrix, matrix, matrix, matrix, matrix };
        output += PackShadedVertices<Normals, Alpha, 6, Textured>(output, vertices, slots);
    }
    return commands;
}

constexpr size_t kMaxCachedTri2Commands = 16;
constexpr size_t kMinCachedTri2Commands = 4;

// The history number can rotate across frames. Compare every packed source
// byte while requiring all live history bytes to change to one common number.
// The caller separately checks its resolved draw-palette selector.
static bool SamePackedInputs(const LoadedVertex* live, const LoadedVertex* saved, size_t count,
                             uint8_t history, uint8_t oldHistory) {
    static_assert(sizeof(LoadedVertex) == 32 && offsetof(LoadedVertex, mtx_slot) == 31);
#if defined(__aarch64__)
    const uint8x16_t zero = vdupq_n_u8(0);
    const uint8x16_t historyDelta = vsetq_lane_u8(history ^ oldHistory, zero, 15);
    uint8x16_t differences = zero;
    for (size_t i = 0; i < count; ++i) {
        const auto* a = reinterpret_cast<const uint8_t*>(live + i);
        const auto* b = reinterpret_cast<const uint8_t*>(saved + i);
        differences = vorrq_u8(differences, veorq_u8(vld1q_u8(a), vld1q_u8(b)));
        const auto high = veorq_u8(vld1q_u8(a + 16), vld1q_u8(b + 16));
        differences = vorrq_u8(differences, veorq_u8(high, historyDelta));
    }
    return vmaxvq_u8(differences) == 0;
#else
    for (size_t i = 0; i < count; ++i) {
        if (live[i].mtx_slot != history || saved[i].mtx_slot != oldHistory ||
            memcmp(live + i, saved + i, offsetof(LoadedVertex, mtx_slot)) != 0) {
            return false;
        }
    }
    return true;
#endif
}

struct PackedTri2Run {
    uintptr_t address = 0;
    uint8_t mode = 0;
    uint8_t firstVertex = 0;
    uint8_t history = 0;
    int8_t matrix = -1;
    std::vector<std::array<uintptr_t, 2>> commands;
    std::vector<LoadedVertex> input;
    std::shared_ptr<std::vector<float>> output;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    std::vector<F3DVtx> rawInput;
    Vertex::RenderPayload sealedInput;
    size_t sealedInputIndex = 0;
    uint16_t rawScaleS = 0;
    uint16_t rawScaleT = 0;

    bool InRender96Load() const {
        const auto& leaf = sRender96Lazy;
        return leaf.groupCount != 0 && firstVertex >= leaf.groupFirst &&
               firstVertex + input.size() <= leaf.groupFirst + leaf.groupCount;
    }

    void RememberRender96RawInput() {
        if (InRender96Load()) {
            const auto& leaf = sRender96Lazy;
            if (leaf.pendingBorrowed) {
                sealedInput = leaf.sealedPayload;
                sealedInputIndex = leaf.groupSourceIndex + firstVertex - leaf.groupFirst;
                rawInput.clear();
            } else {
                sealedInput.reset();
                rawInput.resize(input.size());
                memcpy(rawInput.data(), leaf.raw.data() + firstVertex, input.size() * sizeof(F3DVtx));
            }
            rawScaleS = leaf.scaleS;
            rawScaleT = leaf.scaleT;
        }
    }

    size_t CopyRender96RawIfValid(const F3DGfx* cmd, uint8_t currentMode, const int8_t* batchSlots,
                                 float* destination, size_t limit) const {
        const auto& leaf = sRender96Lazy;
        if (address != reinterpret_cast<uintptr_t>(cmd) || mode != currentMode || input.empty() ||
            commands.size() > limit || !InRender96Load() || matrix < 0 || batchSlots[leaf.history] != matrix ||
            leaf.scaleS != rawScaleS || leaf.scaleT != rawScaleT) {
            return 0;
        }
        if (leaf.pendingBorrowed) {
            if (!sealedInput || sealedInput.get() != leaf.sealedPayload.get() ||
                sealedInputIndex != leaf.groupSourceIndex + firstVertex - leaf.groupFirst) {
                return 0;
            }
        } else if (rawInput.size() != input.size() ||
                   memcmp(rawInput.data(), leaf.raw.data() + firstVertex, rawInput.size() * sizeof(F3DVtx)) != 0) {
            return 0;
        }
        for (const auto& words : commands) {
            if (cmd->words.w0 != words[0] || cmd->words.w1 != words[1]) {
                return 0;
            }
            ++cmd;
        }
        if (sRender96LazyVerify) {
            for (size_t i = 0; i < input.size(); ++i) {
                const auto& expected = leaf.expected[firstVertex + i];
                const auto& cached = input[i];
                // The normals layout does not use the inherited RGB lanes.
                if (expected.mtx_slot != leaf.history || cached.mtx_slot != history ||
                    memcmp(&expected, &cached, offsetof(LoadedVertex, color)) != 0 ||
                    expected.color.a != cached.color.a ||
                    memcmp(expected.normal, cached.normal, sizeof(expected.normal)) != 0) {
                    fputs("Render96 lazy packed inputs mismatch\n", stderr);
                    abort();
                }
            }
#ifdef GHOSTSHIP_SWITCH_TRACE
            sRender96AuditedPairs += commands.size();
#endif
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        sRender96RawHitPairs += commands.size();
        if (leaf.pendingBorrowed) {
            sRender96SealedHitPairs += commands.size();
        }
#endif
        if (destination) {
            memcpy(destination, output->data(), output->size() * sizeof(float));
        }
        return commands.size();
    }
#endif

    size_t CopyIfValid(const F3DGfx* cmd, uint8_t currentMode, const LoadedVertex* loaded,
                       const int8_t* batchSlots, float* destination, size_t limit) const {
        if (address != reinterpret_cast<uintptr_t>(cmd) || mode != currentMode || commands.size() > limit) {
#ifdef GHOSTSHIP_SWITCH_TRACE
            ++sTraceTri2LookupRejects;
#endif
            return 0;
        }
        const uint8_t liveHistory = loaded[firstVertex].mtx_slot;
        if (batchSlots[liveHistory] != matrix) {
#ifdef GHOSTSHIP_SWITCH_TRACE
            ++sTraceTri2MatrixRejects;
#endif
            return 0;
        }
        if (!SamePackedInputs(loaded + firstVertex, input.data(), input.size(), liveHistory, history)) {
#ifdef GHOSTSHIP_SWITCH_TRACE
            ++sTraceTri2VertexRejects;
#endif
            return 0;
        }
        // A different or shorter list can reuse the same address. Compare one
        // word pair at a time so a changed opcode stops the check before a read
        // past that command, including at an earlier end-of-list.
        for (const auto& words : commands) {
            if (cmd->words.w0 != words[0] || cmd->words.w1 != words[1]) {
#ifdef GHOSTSHIP_SWITCH_TRACE
                ++sTraceTri2CommandRejects;
#endif
                return 0;
            }
            ++cmd;
        }
        if (destination) {
            memcpy(destination, output->data(), output->size() * sizeof(float));
        }
        return commands.size();
    }

    bool Store(const F3DGfx* cmd, size_t count, uint8_t currentMode, const LoadedVertex* loaded,
               const int8_t* batchSlots, const float* packed, size_t packedFloats) {
        static_assert(sizeof(LoadedVertex) == 32);
        if (count < kMinCachedTri2Commands) {
            return false;
        }
        const uint8_t firstHistory = loaded[DecodeTri2(cmd)[0]].mtx_slot;
        uint8_t low = MAX_VERTICES;
        uint8_t high = 0;
        // PackReadyTri2Run has already validated these commands and indices.
        for (size_t i = 0; i < count; ++i) {
            for (const auto vertex : DecodeTri2(cmd + i)) {
                if (loaded[vertex].mtx_slot != firstHistory) {
                    return false;
                }
                low = std::min(low, vertex);
                high = std::max(high, vertex);
            }
        }

        for (unsigned vertex = low; vertex <= high; ++vertex) {
            if (loaded[vertex].mtx_slot != firstHistory) {
                return false;
            }
        }

#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        rawInput.clear();
        sealedInput.reset();
#endif
        address = reinterpret_cast<uintptr_t>(cmd);
        mode = currentMode;
        firstVertex = low;
        history = firstHistory;
        matrix = batchSlots[history];
        commands.resize(count);
        for (size_t i = 0; i < count; ++i) {
            commands[i] = { cmd[i].words.w0, cmd[i].words.w1 };
        }
        input.resize(high - low + 1);
        memcpy(input.data(), loaded + low, input.size() * sizeof(LoadedVertex));
        if (!output || output.use_count() > 1) {
            output = std::make_shared<std::vector<float>>();
        }
        output->assign(packed, packed + packedFloats);
        return true;
    }
};

// Fixed-size table of owned data. It holds no references to mutable
// display-list or texture storage. Each entry has at most 16 commands and
// 64 live inputs, with an optional identity for an immutable vertex payload.
static PackedTri2Run& FindPackedTri2Run(const F3DGfx* cmd) {
    static std::array<PackedTri2Run, 4096> cache;
    const auto address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cmd));
    return cache[((address >> 4) * UINT64_C(11400714819323198485)) >> 52];
}
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
#include "render96-prepared-slices.inc"
#if !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
#include "render96-whole-leaf.inc"
#endif
#endif
#endif

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
static_assert(ucode_dispatch[ucode_f3d] == &f3dDispatch);
static_assert(f3dDispatch.handlers[static_cast<uint8_t>(RDP_G_RDPLOADSYNC)] == gfx_stubbed_command_handler);
static_assert(f3dDispatch.handlers[static_cast<uint8_t>(RDP_G_RDPPIPESYNC)] == gfx_stubbed_command_handler);
static_assert(f3dDispatch.handlers[static_cast<uint8_t>(RDP_G_RDPTILESYNC)] == gfx_stubbed_command_handler);
static_assert(f3dDispatch.handlers[static_cast<uint8_t>(OTR_G_MARKER)] == gfx_marker_handler_otr);

void Interpreter::Step(bool debuggerActive) {
    if (!sShortStepEnabled || debuggerActive || ucode_handler_index != ucode_f3d
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        || sRender96Lazy.first != 0
#endif
    ) {
        StepFull(debuggerActive);
        return;
    }

    auto& cmd = g_exec_stack.cmd_stack.top();
    const auto opcode = static_cast<int8_t>(cmd->words.w0 >> 24);

    auto& run = mAdjacentTriangles;
    // Short commands break triangle and vertex runs just as in StepFull.
    const auto startShortStep = [&run] {
        run.previous = 0;
        run.active = false;
        run.seeded = false;
        ++sShortStepDispatches;
    };

    switch (opcode) {
        case RDP_G_RDPLOADSYNC:
        case RDP_G_RDPPIPESYNC:
        case RDP_G_RDPTILESYNC:
            // These RDP handlers are stubs. Advance only the current command.
            startShortStep();
            ++cmd;
            return;
        case OTR_G_MARKER:
            // Keep the interpreter lookup and audit inside the stock handler.
            startShortStep();
            if (!gfx_marker_handler_otr(&cmd)) {
                ++cmd;
            }
            return;
        default:
            break;
    }

    const auto handler = f3dDispatch.handlers[static_cast<uint8_t>(opcode)];
    if (opcode == F3DEX2_G_LOAD_UCODE || !handler || handler == gfx_tri1_handler_f3d ||
        handler == gfx_tri2_handler_f3dex || handler == gfx_vtx_hash_handler_custom) {
        StepFull(debuggerActive);
        return;
    }

    startShortStep();
    if (handler(&cmd)) {
        return;
    }
    ++cmd;
    run.active = false;
}

void Interpreter::StepFull(bool debuggerActive) {
#elif defined(GHOSTSHIP_SWITCH_DEKO3D)
void Interpreter::Step(bool debuggerActive) {
#else
static void gfx_step() {
#endif
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    auto& cmd = g_exec_stack.cmd_stack.top();
#else
    auto& cmd = g_exec_stack.currCmd();
#endif
    int8_t opcode = (int8_t)(cmd->words.w0 >> 24);

#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    if (sRender96Lazy.first) {
        CheckRender96LazyStep(*this, cmd, opcode, debuggerActive);
    }
#endif
#if defined(GHOSTSHIP_SWITCH_TRACE) && defined(GHOSTSHIP_SWITCH_DEKO3D)
    CheckRender96LiveStep(cmd, opcode, debuggerActive);
#endif

#ifdef USE_GBI_TRACE
    if (cmd->words.trace.valid && mConsoleVariable->GetInteger("gEnableGFXTrace", 0)) {
#define TRACE                                  \
    "\n====================================\n" \
    " - CMD: {:02X}\n"                         \
    " - Path: {}:{}\n"                         \
    " - W0: {:08X}\n"                          \
    " - W1: {:08X}\n"                          \
    "===================================="
        SPDLOG_INFO(TRACE, (uint8_t)opcode, cmd->words.trace.file, cmd->words.trace.idx, cmd->words.w0, cmd->words.w1);
    }
#endif

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    auto& run = mAdjacentTriangles;
    const uintptr_t previous = run.previous;
    run.previous = 0;
    run.active = false;
#endif
    if (opcode == F3DEX2_G_LOAD_UCODE) {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        run.seeded = false;
#endif
        gfx_set_ucode_handler((UcodeHandlers)(cmd->words.w0 & 0xFFFFFF));
        ++cmd;
        return;
        // Instead of having a handler for each ucode for switching ucode, just check for it early and return.
    }

    const bool validUcode = ucode_handler_index < ucode_dispatch.size();
    const auto* dispatch = validUcode ? ucode_dispatch[ucode_handler_index] : &invalidUcodeDispatch;
    const auto handler = dispatch->handlers[static_cast<uint8_t>(opcode)];
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    const bool tri2 = ucode_handler_index == ucode_f3d && handler == gfx_tri2_handler_f3dex;
    run.active = run.enabled && !debuggerActive && ucode_handler_index == ucode_f3d &&
                 (handler == gfx_tri1_handler_f3d || tri2);
#ifdef GHOSTSHIP_SWITCH_TRACE
    sTraceTri2Commands += tri2;
#endif
    const auto address = reinterpret_cast<uintptr_t>(cmd);
    const bool consecutive = previous != 0 && address > previous && address - previous == sizeof(F3DGfx);
    // A cached vertex load writes vertex slots. Keep setup only while it has
    // no light coefficients to refresh and preserves the pending draw batch.
    const bool canContinueVertex = run.seeded && consecutive && run.enabled && !debuggerActive &&
                                   ucode_handler_index == ucode_f3d && handler == gfx_vtx_hash_handler_custom &&
                                   !mRsp->lights_changed;
    const bool cachedVertexSource = canContinueVertex && cmd->words.w1 > 0xFFFFF;
    bool vertexContinuation = cachedVertexSource;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    if (canContinueVertex && !cachedVertexSource && sRender96Lazy.sealedPayload) {
        sRender96Lazy.borrowedCommand = 0;
        vertexContinuation = true;
    }
#endif
    const uint64_t drawsBeforeLoad = vertexContinuation ? mFrameTiming.draws : 0;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    const bool considerPrepared = sRender96PreparedEnabled && run.active && tri2 && sRender96Lazy.first != 0;
    const size_t queuedBeforePair = considerPrepared ? mBufVboNumTris : 0;
    const bool firstPreparedPair = considerPrepared && (sRender96PreparedFirstBatches || sRender96PreparedTails) &&
                                   sRender96Lazy.firstTriangle == address;
    const uint64_t drawsBeforeFirstPair = firstPreparedPair ? mFrameTiming.draws : 0;
    if (considerPrepared) {
        sRender96PreparedCapacity = false;
    }
#endif
    run.seeded = run.seeded && consecutive && (run.active || vertexContinuation);
#ifndef USE_GBI_TRACE
    const auto& packing = run.packing;
    // Leave the flush-triggering triangle to the interpreter. Consumed commands
    // then cannot change the batch palette or need a different setup mid-TRI2.
    const size_t availablePairs = (MAX_TRI_BUFFER - 1 - mBufVboNumTris) / 2;
    if (run.active && run.seeded && tri2 && availablePairs &&
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        !firstPreparedPair &&
#endif
        !(packing.usedTextures[0] && packing.usedTextures[1]) && (packing.usedShade || packing.normalsInShade)) {
        const bool textured = packing.usedTextures[0] || packing.usedTextures[1];
        const auto mode = static_cast<uint8_t>((textured << 2) | (packing.normalsInShade << 1) | packing.useAlpha);
        const size_t limit = std::min(availablePairs, kMaxCachedTri2Commands);
        const size_t floatsPerPair = 6 * (8 + 2 * textured + packing.useAlpha);
        float* const output = mBufVbo + mBufVboLen;
        auto& cache = FindPackedTri2Run(cmd);
        size_t consumed = 0;
        float* const cachedDestination = mDeferVertexCopies ? nullptr : output;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        const bool rawEligible = packing.normalsInShade && sRender96Lazy.groupCount != 0;
        if (rawEligible) {
            const size_t leafCommands = (sRender96Lazy.last - address) / sizeof(F3DGfx);
            consumed = cache.CopyRender96RawIfValid(cmd, mode, mBatchSlotForHistory, cachedDestination,
                                                   std::min(limit, leafCommands));
        }
#endif
        if (consumed == 0) {
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (sRender96Lazy.pending) {
                PublishRender96Slots(*this);
            }
#endif
            consumed = cache.CopyIfValid(cmd, mode, mRsp->loaded_vertices, mBatchSlotForHistory,
                                         cachedDestination, limit);
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (consumed != 0 && rawEligible) {
                cache.RememberRender96RawInput();
            }
#endif
        }
        if (mDeferVertexCopies && consumed != 0) {
            assert(cache.output->size() == floatsPerPair * consumed);
            mDeferredVertices.push_back({ mBufVboLen, cache.output });
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        const bool render96CacheHit = consumed != 0;
#endif
        if (consumed == 0) {
#ifdef GHOSTSHIP_SWITCH_TRACE
            if (sRender96Live.serial) {
                // A fresh pack attempt can read current loaded vertices even
                // when it rejects the first pair. Bound it by the whole group.
                sRender96Live.group.readMask |= Render96LiveGroupMask();
            }
#endif
            const auto pack = [&]<bool Textured, bool Normals, bool Alpha> {
                return PackReadyTri2Run<Normals, Alpha, Textured>(
                    cmd, mRsp->loaded_vertices, mBatchSlotForHistory, output, limit);
            };
            const auto byShading = [&]<bool Textured> {
                return packing.normalsInShade
                           ? (packing.useAlpha ? pack.template operator()<Textured, true, true>()
                                               : pack.template operator()<Textured, true, false>())
                           : (packing.useAlpha ? pack.template operator()<Textured, false, true>()
                                               : pack.template operator()<Textured, false, false>());
            };
            consumed = textured ? byShading.template operator()<true>() : byShading.template operator()<false>();
            [[maybe_unused]] const bool stored = cache.Store(cmd, consumed, mode, mRsp->loaded_vertices,
                                                               mBatchSlotForHistory, output, consumed * floatsPerPair);
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (stored && rawEligible) {
                cache.RememberRender96RawInput();
            }
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
            sTraceStoredTri2Runs += stored;
#endif
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        else {
            sTraceCachedTri2Commands += consumed;
            sTraceCachedUntexturedPairs += textured ? 0 : consumed;
            ++sTraceCachedTri2Runs;
        }
#endif
        if (consumed != 0) {
            mBufVboNumTris += 2 * consumed;
            mBufVboLen += floatsPerPair * consumed;
            cmd += consumed;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
            if (sRender96Lazy.first) {
                sRender96Lazy.next = reinterpret_cast<uintptr_t>(cmd);
            }
#endif
            run.previous = reinterpret_cast<uintptr_t>(cmd - 1);
            run.active = false;
#ifdef GHOSTSHIP_SWITCH_TRACE
            RecordRender96PackedAdvance(cmd, consumed, render96CacheHit);
            sTraceTri2Commands += consumed - 1;
            sTraceTriangleReuses += 2 * consumed;
            sTracePackedTri2Commands += consumed;
            sTraceUntexturedPairs += textured ? 0 : consumed;
            ++sTracePackedTri2Runs;
#endif
            return;
        }
    }
#endif
    if (run.active) {
        // Step already owns the active interpreter. Use the same decoders as
        // the dispatch table without another lookup through the global instance.
        if (tri2) {
            SubmitF3dexTriangles(*this, cmd);
        } else {
            SubmitF3dTriangle(*this, cmd);
        }
    } else
#endif
    if (handler != nullptr) {
        if (handler(&cmd)) {
            return;
        }
    } else if (validUcode) {
        SPDLOG_CRITICAL("Unhandled OP code: 0x{:X}, for loaded ucode: {}", (uint8_t)opcode,
                        (uint32_t)ucode_handler_index);
    } else {
        SPDLOG_CRITICAL("Unhandled OP code: 0x{:X}, invalid ucode: {}", (uint8_t)opcode, (uint32_t)ucode_handler_index);
    }

    ++cmd;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (run.active && reinterpret_cast<uintptr_t>(cmd) == address + sizeof(F3DGfx)) {
        run.previous = address;
    } else if (vertexContinuation && drawsBeforeLoad == mFrameTiming.draws &&
               reinterpret_cast<uintptr_t>(cmd) == address + 2 * sizeof(F3DGfx)) {
        bool loaded = cachedVertexSource;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        loaded |= sRender96Lazy.borrowedCommand == address;
#endif
        if (loaded) {
            // Hashed vertices consume a second word with the resource key.
            run.previous = address + sizeof(F3DGfx);
#ifdef GHOSTSHIP_SWITCH_TRACE
            ++sTraceVertexContinuations;
#endif
        }
    }
    run.active = false;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    if (considerPrepared && sRender96Lazy.first != 0) {
        if (sRender96PreparedCapacity && queuedBeforePair == MAX_TRI_BUFFER - 2 && mBufVboNumTris == 0) {
            sRender96Lazy.capacityBoundary = reinterpret_cast<uintptr_t>(cmd);
        } else if (firstPreparedPair && !sRender96PreparedCapacity && mBufVboNumTris == 2 &&
                   mFrameTiming.draws - drawsBeforeFirstPair == uint64_t(queuedBeforePair != 0)) {
            // The stock first pair either began in an empty batch or flushed
            // the inherited batch before appending both of its triangles.
#if !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
            if (!sRender96WholeEnabled || !TryRender96WholeLeaf(*this, cmd))
#endif
            {
                TryRender96PreparedSlice(*this, cmd, true);
            }
        } else if (queuedBeforePair == 0 && mBufVboNumTris == 2) {
            TryRender96PreparedSlice(*this, cmd, false);
        }
    }
#endif
#endif
}

void Interpreter::SpReset() {
    while (!mShaderStack.empty()) {
        mShaderStack.pop();
    }
    mDlShaderScopes.clear();
    mRsp->modelview_matrix_stack_size = 1;
    mRsp->current_num_lights = 2;
    mRsp->lights_changed = true;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    mDirectionalLightingValid = false;
#endif
    mMtxCurrentValid = false;
    mRsp->lookat[0].dir[0] = 0;
    mRsp->lookat[0].dir[1] = 127;
    mRsp->lookat[0].dir[2] = 0;
    mRsp->lookat[1].dir[0] = 127;
    mRsp->lookat[1].dir[1] = 0;
    mRsp->lookat[1].dir[2] = 0;
    CalculateNormalDir(&mRsp->lookat[0], mRsp->current_lookat_coeffs[0]);
    CalculateNormalDir(&mRsp->lookat[1], mRsp->current_lookat_coeffs[1]);
}

void Interpreter::RegisterFbTexture(const void* cpuAddr, int fbId) {
    mFbTextures[(uintptr_t)cpuAddr] = fbId;
}

void Interpreter::UnregisterFbTexture(const void* cpuAddr) {
    mFbTextures.erase((uintptr_t)cpuAddr);
}

void Interpreter::GetDimensions(uint32_t* width, uint32_t* height, int32_t* posX, int32_t* posY) {
    mWapi->GetDimensions(width, height, posX, posY);
}

void Interpreter::Init(class GfxWindowBackend* wapi, class GfxRenderingAPI* rapi, const char* game_name,
                       bool start_in_fullscreen, uint32_t width, uint32_t height, uint32_t posX, uint32_t posY,
                       std::shared_ptr<Ship::ConsoleVariable> consoleVariable,
                       std::shared_ptr<Ship::ResourceManager> resourceManager) {
    mWapi = wapi;
    mRapi = rapi;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    mDirectionalLightingValid = false;
#ifndef GHOSTSHIP_SWITCH_TRACE
    mLightingPrefixEnabled = false;
    mLightingPrefixSynchronized = false;
#endif
#endif
    mResourceManager = std::move(resourceManager);
    sResourceManager = mResourceManager;
    mConsoleVariable = std::move(consoleVariable);
    mWapi->Init(game_name, rapi->GetName(), start_in_fullscreen, width, height, posX, posY);
    mRapi->Init();
    mRapi->UpdateFramebufferParameters(0, width, height, 1, false, true, true, true);
    mCurDimensions.internal_mul = mConsoleVariable->GetFloat(CVAR_INTERNAL_RESOLUTION, 1);
    SetMsaaLevel(mConsoleVariable->GetInteger(CVAR_MSAA_VALUE, 1));

    mCurDimensions.width = width;
    mCurDimensions.height = height;

    mGameFb = mRapi->CreateFramebuffer();
    mGameFbMsaaResolved = mRapi->CreateFramebuffer();

    mNativeDimensions.width = SCREEN_WIDTH;
    mNativeDimensions.height = SCREEN_HEIGHT;

    for (int i = 0; i < MAX_SEGMENT_POINTERS; i++) {
        mSegmentPointers[i] = 0;
    }

    if (mTexUploadBuffer == nullptr) {
        // We cap texture max to 8k, because why would you need more?
        int max_tex_size = std::min(8192, mRapi->GetMaxTextureSize());
        mTexUploadBuffer = (uint8_t*)malloc(max_tex_size * max_tex_size * 4);
    }

    ucode_handler_index = UcodeHandlers::ucode_f3dex2;

    // Pre-allocate texture cache buckets to prevent rehash-induced iterator invalidation.
    mTextureCache.map.reserve(TEXTURE_CACHE_MAX_SIZE);
}

void Interpreter::Destroy() {
    // TODO: should also destroy rapi, and any other resources acquired in fast3d
    free(mTexUploadBuffer);
    mWapi->Destroy();

    // Texture cache and loaded textures store references to Resources which need to be unreferenced.
    TextureCacheClear();
    mRdp->texture_to_load.raw_tex_metadata.resource = nullptr;
    mRdp->loaded_texture[0].raw_tex_metadata.resource = nullptr;
    mRdp->loaded_texture[1].raw_tex_metadata.resource = nullptr;
}

GfxRenderingAPI* Interpreter::GetCurrentRenderingAPI() {
    return mRapi;
}

void Interpreter::SetGfxDebugger(std::shared_ptr<GfxDebugger> debugger) {
    mGfxDebugger = std::move(debugger);
}

std::shared_ptr<GfxDebugger> Interpreter::GetGfxDebugger() const {
    return mGfxDebugger;
}

void Interpreter::SetFast3dWindow(std::shared_ptr<Fast3dWindow> window) {
    mFast3dWindow = std::move(window);
}

std::shared_ptr<Fast3dWindow> Interpreter::GetCurrentWindow() {
    if (auto inst = mInstance.lock()) {
        return inst->mFast3dWindow.lock();
    }
    return nullptr;
}

void Interpreter::HandleWindowEvents() {
    mWapi->HandleEvents();
}

bool Interpreter::IsFrameReady() {
    return mWapi->IsFrameReady();
}

bool Interpreter::ViewportMatchesRendererResolution() {
#if defined(__APPLE__) || defined(__EMSCRIPTEN__)
    // Always treat the viewport as not matching the render resolution on mac and in
    // browsers (points vs. device pixels) to avoid issues with retina scaling.
    return false;
#else
    if (mCurDimensions.width == mGameWindowViewport.width && mCurDimensions.height == mGameWindowViewport.height) {
        return true;
    }
    return false;
#endif
}

void Interpreter::StartFrame() {
    mWapi->GetDimensions(&mGfxCurrentWindowDimensions.width, &mGfxCurrentWindowDimensions.height, &mCurWindowPosX,
                         &mCurWindowPosY);
    if (mCurDimensions.height == 0) {
        // Avoid division by zero
        mCurDimensions.height = 1;
    }
    mCurDimensions.aspect_ratio = (float)mCurDimensions.width / (float)mCurDimensions.height;

    // Update the framebuffer sizes when the viewport or native dimension changes
    if (mCurDimensions.width != mPrvDimensions.width || mCurDimensions.height != mPrvDimensions.height ||
        mNativeDimensions.width != mPrevNativeDimensions.width ||
        mNativeDimensions.height != mPrevNativeDimensions.height) {

        for (auto& fb : mFrameBuffers) {
            uint32_t width = fb.second.orig_width, height = fb.second.orig_height;
            if (fb.second.resize) {
                AdjustWidthHeightForScale(width, height, fb.second.native_width, fb.second.native_height);
            }
            if (width != fb.second.applied_width || height != fb.second.applied_height) {
                mRapi->UpdateFramebufferParameters(fb.first, width, height, 1, true, true, true, true);
                fb.second.applied_width = width;
                fb.second.applied_height = height;
            }
        }
    }

    mPrvDimensions = mCurDimensions;
    mPrevNativeDimensions = mNativeDimensions;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (strcmp(mRapi->GetName(), "deko3d") == 0) {
        mCrtFilterActive = static_cast<GfxRenderingAPIDeko3d*>(mRapi)->SetCrtFilterEnabled(
            mConsoleVariable->GetInteger("gEnhancements.Graphics.CrtFilter", 0) != 0);
    }
#endif
    const bool needsGameTexture = !ViewportMatchesRendererResolution() || HasPostPasses() || mCrtFilterActive;
    if (needsGameTexture || mMsaaLevel > 1) {
        mRendersToFb = true;
        if (needsGameTexture) {
            mRapi->UpdateFramebufferParameters(mGameFb, mCurDimensions.width, mCurDimensions.height, mMsaaLevel, true,
                                               true, true, true);
        } else {
            // MSAA framebuffer needs to be resolved to an equally sized target when complete, which must therefore
            // match the window size.
            mRapi->UpdateFramebufferParameters(mGameFb, mGfxCurrentWindowDimensions.width,
                                               mGfxCurrentWindowDimensions.height, mMsaaLevel, false, true, true, true);
        }
        if (mMsaaLevel > 1 && needsGameTexture) {
            // Single-sample game image for post effects or GUI compositing.
            mRapi->UpdateFramebufferParameters(mGameFbMsaaResolved, mCurDimensions.width, mCurDimensions.height, 1,
                                               false, false, false, false);
        }
    } else {
        mRendersToFb = false;
    }

#ifdef GHOSTSHIP_SWITCH_TRACE
    SwitchTraceInternal(mRendersToFb ? mCurDimensions.width : mGfxCurrentWindowDimensions.width,
                        mRendersToFb ? mCurDimensions.height : mGfxCurrentWindowDimensions.height);
    SwitchTraceViewport(mGameWindowViewport.width, mGameWindowViewport.height);
#endif
    mFbActive = false;
}

GfxExecStack g_exec_stack = {};

void Interpreter::RunGuiOnly() {
    SpReset();

    // Engine built-in custom uniform registers (see CustomUniforms):
    // [0] = frame count / elapsed seconds / delta seconds, [1] = fb dimensions
    {
        static auto sCustomTimeStart = std::chrono::steady_clock::now();
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - sCustomTimeStart).count();
        const double delta = mCustomFrameCount == 0 ? 0.0 : now - mCustomTimeSeconds;
        mCustomTimeSeconds = now;
        mCustomFrameCount++;
        mCustomUniforms.regs[0][0] = (float)mCustomFrameCount;
        mCustomUniforms.regs[0][1] = (float)now;
        mCustomUniforms.regs[0][2] = (float)delta;
        mCustomUniforms.regs[0][3] = 0.0f;
        mCustomUniforms.regs[1][0] = (float)mCurDimensions.width;
        mCustomUniforms.regs[1][1] = (float)mCurDimensions.height;
        mCustomUniforms.regs[1][2] = mCurDimensions.width > 0 ? 1.0f / mCurDimensions.width : 0.0f;
        mCustomUniforms.regs[1][3] = mCurDimensions.height > 0 ? 1.0f / mCurDimensions.height : 0.0f;
    }

    mGetPixelDepthPending.clear();
    mGetPixelDepthCached.clear();

    mRapi->UpdateFramebufferParameters(0, mGfxCurrentWindowDimensions.width, mGfxCurrentWindowDimensions.height, 1,
                                       false, true, true, !mRendersToFb);
    mRapi->StartFrame();
    // Previous frame's GPU work is submitted; ids freed by mid-frame invalidation
    // last frame are now safe to reuse.
    if (!mTextureCache.deferred_free_texture_ids.empty()) {
        mTextureCache.free_texture_ids.insert(mTextureCache.free_texture_ids.end(),
                                              mTextureCache.deferred_free_texture_ids.begin(),
                                              mTextureCache.deferred_free_texture_ids.end());
        mTextureCache.deferred_free_texture_ids.clear();
    }
    mRapi->StartDrawToFramebuffer(mRendersToFb ? mGameFb : 0, (float)mCurDimensions.height / mNativeDimensions.height);
    mRapi->ClearFramebuffer(true, true);
    mRdp->viewport_or_scissor_changed = true;
    mRenderingState.viewport = {};
    mRenderingState.scissor = {};

    Flush();
    mGfxFrameBuffer = 0;

    if (mRendersToFb) {
        mRapi->StartDrawToFramebuffer(0, 1);
        mRapi->ClearFramebuffer(true, true);
        if (mMsaaLevel > 1) {
            if (!ViewportMatchesRendererResolution() || mCrtFilterActive) {
                mRapi->ResolveMSAAColorBuffer(mGameFbMsaaResolved, mGameFb);
                mGfxFrameBuffer = (uintptr_t)mRapi->GetFramebufferTextureId(mGameFbMsaaResolved);
            } else {
                mRapi->ResolveMSAAColorBuffer(0, mGameFb);
            }
        } else {
            mGfxFrameBuffer = (uintptr_t)mRapi->GetFramebufferTextureId(mGameFb);
        }
    } else if (mFbActive) {
        // Failsafe reset to main framebuffer to prevent softlocking the renderer
        mFbActive = 0;
        mRapi->StartDrawToFramebuffer(0, 1);

        assert(0 && "active framebuffer was never reset back to original");
    }
}

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
#include "ccm-pan-witness.inc"
#endif

void Interpreter::Run(Gfx* commands, const MatrixReplacements& mtx_replacements,
                      const DisplayListReplacements& dl_replacements) {
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    const bool ccmWorkload = CcmPanEligible(PhaseCcmProbeWorkload);
    CcmRunCounters ccmRunStart{};
    if (ccmWorkload) {
        ccmRunStart = {mFrameTiming.draws, mFrameTiming.tris, 0, 0};
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        ccmRunStart.leaves = sRender96WholeBucket.leaves;
        ccmRunStart.tri2 = sRender96WholeBucket.tri2;
#endif
    }
#endif
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    mAdjacentTriangles = {};
    mAdjacentTriangles.enabled = strcmp(mRapi->GetName(), "deko3d") == 0;
    static const bool hashOwnerFlag = [] {
        if (FILE* flag = fopen("./render96-hash-owner-reuse.on", "r")) {
            fclose(flag);
            return true;
        }
        return false;
    }();
    static const bool hashOwnerAudit = [] {
        if (FILE* flag = fopen("./render96-hash-owner-audit.on", "r")) {
            fclose(flag);
            return true;
        }
        return false;
    }();
    static const bool resolvedHashRequests = [] {
        if (FILE* flag = fopen("./fast3d-resolved-hash-requests.on", "r")) {
            fclose(flag);
            return true;
        }
        return false;
    }();
    static const bool resolvedHashRequestsAudit = [] {
        if (FILE* flag = fopen("./fast3d-resolved-hash-requests-audit.on", "r")) {
            fclose(flag);
            return true;
        }
        return false;
    }();
    HashOwnerFrame<sFast3dHashListOwners> ownerFrame(hashOwnerFlag && mAdjacentTriangles.enabled, hashOwnerAudit,
                                                    resolvedHashRequests, resolvedHashRequestsAudit);
#ifndef GHOSTSHIP_SWITCH_TRACE
    static const auto materialMarker = [](const char* path) {
        if (FILE* flag = fopen(path, "r")) {
            fclose(flag);
            return true;
        }
        return false;
    };
    if (mAdjacentTriangles.enabled) {
        static const bool lightingPrefix = [] {
            if (FILE* flag = fopen("./render96-lighting-prefix.on", "r")) {
                fclose(flag);
                SPDLOG_INFO("Render96 lighting prefix preparation enabled");
                return true;
            }
            return false;
        }();
        mLightingPrefixEnabled = lightingPrefix;
    }
    static const bool materialTextureReuse = materialMarker("./render96-material-texture-reuse.on");
    static const bool materialLightReuse = materialMarker("./render96-material-light-reuse.on");
    static const bool materialSelectionAudit = materialMarker("./render96-material-selection-audit.on");
#ifndef USE_GBI_TRACE
    static const bool shortStep = materialMarker("./fast3d-short-step.on");
    sShortStepEnabled = shortStep;
    static const bool commandInterpreterBorrow = materialMarker("./fast3d-command-interpreter-borrow.on");
    static const bool commandInterpreterAudit = materialMarker("./fast3d-command-interpreter-audit.on");
    sCommandInterpreterBorrowEnabled = mAdjacentTriangles.enabled && commandInterpreterBorrow;
#endif
    MaterialOwnerScope<sMaterialTextureOwners> materialTextures(mAdjacentTriangles.enabled && materialTextureReuse,
                                                               materialSelectionAudit);
    MaterialOwnerScope<sMaterialLightOwners> materialLights(mAdjacentTriangles.enabled && materialLightReuse,
                                                           materialSelectionAudit);
#endif
    static const bool deferVertices = [] {
        if (FILE* flag = fopen("./deferred-vertex-upload.on", "r")) {
            fclose(flag);
            return true;
        }
        return false;
    }();
    mDeferVertexCopies = mAdjacentTriangles.enabled && deferVertices;
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    FinishRender96LazyLeaf(*this);
    static const bool preparedInputs = HasRender96Flag("./render96-prepared-inputs.on");
    static const bool preparedGeometry = HasRender96Flag("./render96-prepared-slices.on");
    static const bool preparedTails = HasRender96Flag("./render96-prepared-tail.on");
    sRender96PreparedCapacity = false;
#ifdef GHOSTSHIP_SWITCH_TRACE
    static const bool lazyVertices = HasRender96Flag("./render96-lazy-vertices.on");
    static const bool verifyLazyVertices = HasRender96Flag("./render96-lazy-verify.on");
    static const bool sealedSource = HasRender96Flag("./render96-sealed-source.on");
    static const bool rangeJournal = HasRender96Flag("./render96-range-journal.on");
    static const bool preparedAudit = HasRender96Flag("./render96-prepared-audit.on");
    static const bool observeLeaves = HasRender96Flag("./render96-leaf-observe.on");
    sRender96LazyEnabled = mAdjacentTriangles.enabled && lazyVertices && !observeLeaves;
    sRender96LazyVerify = sRender96LazyEnabled && verifyLazyVertices;
    sRender96SealedEnabled = sRender96LazyEnabled && sealedSource;
    sRender96RangeEnabled = sRender96SealedEnabled && rangeJournal;
    sRender96PreparedInputs = sRender96SealedEnabled && preparedInputs;
    sRender96PreparedEnabled = sRender96PreparedInputs && preparedGeometry && mDeferVertexCopies &&
                              !sRender96LazyVerify;
    sRender96PreparedVerify = sRender96PreparedEnabled && preparedAudit;
    sRender96PreparedAttempts = sRender96PreparedBuilds = sRender96PreparedHits = sRender96PreparedAudited = 0;
    sRender96TailAttempts = sRender96TailHits = sRender96TailAudited = 0;
    sRender96RangeLoads = sRender96RangePeak = sRender96RangePublished = 0;
    sRender96SealedRecords = sRender96SealedHitPairs = sRender96SealedLeaves = 0;
    sRender96LazyRecords = sRender96PublishedRecords = sRender96OverwrittenRecords = 0;
    sRender96RawHitPairs = sRender96AuditedPairs = sRender96AuditedLeaves = 0;
#else
    static const bool filterLeaves = HasRender96Flag("./render96-prepared-leaf-filter.on");
    static const bool preparedFirstBatches = HasRender96Flag("./render96-prepared-first-batch.on");
    sRender96PreparedInputs = mAdjacentTriangles.enabled && preparedInputs;
    sRender96PreparedFilterLeaves = sRender96PreparedInputs && filterLeaves;
    sRender96LazyEnabled = sRender96SealedEnabled = sRender96PreparedInputs;
    sRender96PreparedEnabled = sRender96PreparedInputs && preparedGeometry && mDeferVertexCopies;
    sRender96PreparedFirstBatches = sRender96PreparedEnabled && preparedFirstBatches;
#ifndef USE_GBI_TRACE
    static const bool wholeLeaf = HasRender96Flag("./render96-whole-leaf.on");
    static const bool wholeUnshaded = HasRender96Flag("./render96-whole-leaf-unshaded.on");
    static const bool wholeTexgen = wholeLeaf && HasRender96Flag("./render96-whole-leaf-lighting.on");
    sRender96WholeEnabled = sRender96PreparedEnabled && wholeLeaf;
    sRender96WholeUnshaded = sRender96WholeEnabled && wholeUnshaded;
    sRender96WholeTexgenEnabled = sRender96WholeEnabled && wholeTexgen;
#endif
#endif
    sRender96PreparedTails = sRender96PreparedEnabled && preparedTails;
#ifndef GHOSTSHIP_SWITCH_TRACE
    static const bool resolvedVertexRequests = HasRender96Flag("./render96-resolved-vertex-requests.on");
    static const bool auditResolvedVertexRequests =
        resolvedVertexRequests && HasRender96Flag("./render96-resolved-vertex-requests-audit.on");
    HashOwnerFrame<sFast3dVertexHashOwners> vertexOwners(sRender96SealedEnabled && resolvedVertexRequests,
                                                        false, true, auditResolvedVertexRequests);
#endif
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
    sObserveRender96ThisRun = ObserveRender96ThisRun();
    sRender96NextSerial = 0;
    sTraceTri2Commands = 0;
    sTraceTriangleSetups = 0;
    sTraceTriangleReuses = 0;
    sTraceVertexContinuations = 0;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(GBI_FLOATS) && defined(__aarch64__) && defined(__AARCH64EL__)
    sTraceVertexDecodeEligible = sTraceVertexDecodeOptimized = sTraceVertexDecodeVerified = 0;
#endif
    sTracePackedTri2Commands = 0;
    sTracePackedTri2Runs = 0;
    sTraceCachedTri2Commands = 0;
    sTraceCachedTri2Runs = 0;
    sTraceStoredTri2Runs = 0;
    sTraceUntexturedPairs = sTraceCachedUntexturedPairs = 0;
    sTraceTri2LookupRejects = sTraceTri2MatrixRejects = sTraceTri2VertexRejects = sTraceTri2CommandRejects = 0;
#endif
#endif
    const auto runStart = std::chrono::steady_clock::now();
    const double sinceLastRunMs = mLastRunStart.time_since_epoch().count() == 0
                                      ? 0.0
                                      : std::chrono::duration<double, std::milli>(runStart - mLastRunStart).count();
    mLastRunStart = runStart;
    SpReset();

    // Cache the RGB-dither toggle once per frame; the per-draw uniform block reads
    // mRgbDitherEnabled (hot path, so no CVar lookup there).
    mRgbDitherEnabled =
        mConsoleVariable->GetInteger("gEnhancements.Graphics.DitherNoise", 0) != 0;

    // Per-frame budget for new HD-replacement texture uploads (0 = unlimited / original
    // behavior). Spreads big 4K uploads across frames; the base renders until ready.
    mReplacementUploadBudget =
        mConsoleVariable->GetInteger("gEnhancements.Graphics.TextureUploadBudget", 1);
    mFrameReplacementUploads = 0;

    // Debug visualization of HD-replacement state (per-draw fragment tint).
    mTextureReplacementDebug =
        mConsoleVariable->GetInteger("gEnhancements.Graphics.TextureReplacementDebug",
                                                                        0) != 0;

    // Async texture loading: decode HD/replacement textures off-thread, render vanilla until ready.
    mAsyncTextureLoad =
        mConsoleVariable->GetInteger("gEnhancements.Graphics.AsyncTextureLoad", 0) !=
        0;

    // Engine built-in custom uniform registers (see CustomUniforms):
    // [0] = frame count / elapsed seconds / delta seconds, [1] = fb dimensions
    {
        static auto sCustomTimeStart = std::chrono::steady_clock::now();
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - sCustomTimeStart).count();
        const double delta = mCustomFrameCount == 0 ? 0.0 : now - mCustomTimeSeconds;
        mCustomTimeSeconds = now;
        mCustomFrameCount++;
        mCustomUniforms.regs[0][0] = (float)mCustomFrameCount;
        mCustomUniforms.regs[0][1] = (float)now;
        mCustomUniforms.regs[0][2] = (float)delta;
        mCustomUniforms.regs[0][3] = 0.0f;
        mCustomUniforms.regs[1][0] = (float)mCurDimensions.width;
        mCustomUniforms.regs[1][1] = (float)mCurDimensions.height;
        mCustomUniforms.regs[1][2] = mCurDimensions.width > 0 ? 1.0f / mCurDimensions.width : 0.0f;
        mCustomUniforms.regs[1][3] = mCurDimensions.height > 0 ? 1.0f / mCurDimensions.height : 0.0f;
    }

    mGetPixelDepthPending.clear();
    mGetPixelDepthCached.clear();

    struct RestoreReplacements {
        const MatrixReplacements*& matrixSlot;
        const DisplayListReplacements*& displayListSlot;
        const MatrixReplacements* previousMatrix = matrixSlot;
        const DisplayListReplacements* previousDisplayList = displayListSlot;

        ~RestoreReplacements() {
            matrixSlot = previousMatrix;
            displayListSlot = previousDisplayList;
        }
    } restoreReplacements{ mCurMtxReplacements, mCurDlReplacements };

    mCurMtxReplacements = &mtx_replacements;
    mCurDlReplacements = &dl_replacements;

    mRapi->UpdateFramebufferParameters(0, mGfxCurrentWindowDimensions.width, mGfxCurrentWindowDimensions.height, 1,
                                       false, true, true, !mRendersToFb);
    mRapi->StartFrame();
    // Previous frame's GPU work is submitted; ids freed by mid-frame invalidation
    // last frame are now safe to reuse.
    if (!mTextureCache.deferred_free_texture_ids.empty()) {
        mTextureCache.free_texture_ids.insert(mTextureCache.free_texture_ids.end(),
                                              mTextureCache.deferred_free_texture_ids.begin(),
                                              mTextureCache.deferred_free_texture_ids.end());
        mTextureCache.deferred_free_texture_ids.clear();
    }
    mRapi->StartDrawToFramebuffer(mRendersToFb ? mGameFb : 0, (float)mCurDimensions.height / mNativeDimensions.height);
    mRapi->ClearFramebuffer(false, true);
    mRdp->viewport_or_scissor_changed = true;
    mRenderingState.viewport = {};
    mRenderingState.scissor = {};

    auto dbg = mGfxDebugger;
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    auto* const ccmPan = BeginCcmPanSlot();
    TextureSplitSlotScope textureSplitScope;
    const bool legacyFlushSample = gPhaseWitnessEnabled && gPhaseWitnessSlot != PhaseNoSlot &&
                                   gPhaseWitnessPush % PhaseFlushPeriod == 0;
    PhaseWitnessMarkSlot(PhaseLoopBegin, 0, 0);
    sMeasurePhaseFlush = legacyFlushSample || ccmPan != nullptr;
    if (sMeasurePhaseFlush) {
        sPhaseFlushTicks = 0;
        sPhaseFlushCount = 0;
    }
#endif
    {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        Ship::Fast3dResourceLoadScope resources;
#endif
        g_exec_stack.start((F3DGfx*)commands);
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE) && !defined(USE_GBI_TRACE)
        CommandInterpreterScope commandInterpreter(this, sCommandInterpreterBorrowEnabled && !dbg->IsDebugging(),
                                                  commandInterpreterAudit);
#endif
        while (!g_exec_stack.cmd_stack.empty()) {
            auto cmd = g_exec_stack.cmd_stack.top();

            const bool debuggerActive = dbg->IsDebugging();
            if (debuggerActive) {
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
                FinishRender96LazyLeaf(*this);
#endif
                g_exec_stack.gfx_path.push_back(cmd);
                if (dbg->HasBreakPoint(g_exec_stack.gfx_path)) {
                    // On a breakpoint with the active framebuffer still set, we need to reset back to prevent
                    // soft locking the renderer
                    if (mFbActive) {
                        mFbActive = 0;
                        mRapi->StartDrawToFramebuffer(mRendersToFb ? mGameFb : 0, 1);
                    }

                    break;
                }
                g_exec_stack.gfx_path.pop_back();
            }
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
            if (ccmPan) {
                const auto opcode = (uint8_t)(cmd->words.w0 >> 24);
                const auto ucode = (unsigned)ucode_handler_index;
                const uint64_t priorFlush = sPhaseFlushTicks;
                const uint64_t start = PhaseWitnessNow();
                Step(debuggerActive);
                const uint64_t elapsed = PhaseWitnessNow() - start;
                RecordCcmPanStep(*ccmPan, opcode, ucode, elapsed, sPhaseFlushTicks - priorFlush);
            } else {
                Step(debuggerActive);
            }
#elif defined(GHOSTSHIP_SWITCH_DEKO3D)
            Step(debuggerActive);
#else
            gfx_step();
#endif
        }
    }

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    PhaseWitnessMarkSlot(PhaseLoopEnd, 0, 0);
    textureSplitScope.Finish();
    sMeasurePhaseFlush = false;
    if (legacyFlushSample) {
        PhaseWitnessMarkSlot(PhaseLoopFlushSample, sPhaseFlushCount, sPhaseFlushTicks);
    }
    if (ccmPan) {
        EndCcmPanSlot(*ccmPan, sPhaseFlushCount, sPhaseFlushTicks);
    }
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
    EndRender96LiveLeaf(Render96IncompleteLeaf);
#endif
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    FinishRender96LazyLeaf(*this);
#endif
    Flush();
    mGfxFrameBuffer = 0;
    currentDir = std::stack<std::string>();

    if (!mPostManifestChecked) {
        LoadPostPassManifest();
    }
    const int postOutputFb = RunPostPasses();

    if (mRendersToFb) {
        mRapi->StartDrawToFramebuffer(0, 1);
        mRapi->ClearFramebuffer(true, true);
        if (postOutputFb >= 0) {
            // Post-processed image; MSAA was already resolved inside the chain
            mGfxFrameBuffer = (uintptr_t)mRapi->GetFramebufferTextureId(postOutputFb);
        } else if (mMsaaLevel > 1) {
            if (!ViewportMatchesRendererResolution() || mCrtFilterActive) {
                mRapi->ResolveMSAAColorBuffer(mGameFbMsaaResolved, mGameFb);
                mGfxFrameBuffer = (uintptr_t)mRapi->GetFramebufferTextureId(mGameFbMsaaResolved);
            } else {
                mRapi->ResolveMSAAColorBuffer(0, mGameFb);
            }
        } else {
            mGfxFrameBuffer = (uintptr_t)mRapi->GetFramebufferTextureId(mGameFb);
        }
    } else if (mFbActive) {
        // Failsafe reset to main framebuffer to prevent softlocking the renderer
        mFbActive = 0;
        mRapi->StartDrawToFramebuffer(0, 1);

        assert(0 && "active framebuffer was never reset back to original");
    }

#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    if (ccmWorkload) {
        CcmRunCounters ccmRunEnd{mFrameTiming.draws, mFrameTiming.tris, 0, 0};
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        ccmRunEnd.leaves = sRender96WholeBucket.leaves;
        ccmRunEnd.tri2 = sRender96WholeBucket.tri2;
#endif
        RecordCcmRunCounters(ccmRunStart, ccmRunEnd);
    }
#endif
    ReportSpike(sinceLastRunMs,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - runStart).count());
}

// Logs what a slow frame spent its time on: the gap since the previous Run covers the game logic, the
// previous present and this Run's draws; the stats cover everything since the previous report.
void Interpreter::ReportSpike(double sinceLastRunMs, double renderMs) {
    constexpr double kSpikeMs = 50.0;
    if (sinceLastRunMs > kSpikeMs || renderMs > kSpikeMs) {
        SPDLOG_WARN("Frame spike: {:.1f} ms since last frame, {:.1f} ms drawing; {} shader compile(s) {:.1f} ms, {} "
                    "texture import(s) {:.1f} ms (slowest {:.1f} ms {})",
                    sinceLastRunMs, renderMs, mSpikeStats.shaders, mSpikeStats.shaderMs, mSpikeStats.textures,
                    mSpikeStats.textureMs, mSpikeStats.slowestTextureMs, mSpikeStats.slowestTexture);
    }
#ifdef GHOSTSHIP_SWITCH_TRACE
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    SwitchTraceEvent("tri_setup_work", sTraceTri2Commands, sTraceTriangleSetups, sTraceTriangleReuses);
    if (sObserveRender96ThisRun) {
        SwitchTraceEvent("render96_leaf_sample", kRender96LeafSamplePeriod, 0, 0);
    }
    SwitchTraceEvent("tri_vertex_continuations", sTraceVertexContinuations, 0, 0);
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    SwitchTraceEvent("render96_lazy_writes", sRender96LazyRecords, sRender96PublishedRecords,
                     sRender96OverwrittenRecords);
    SwitchTraceEvent("render96_lazy_hits", sRender96RawHitPairs, sRender96AuditedPairs, sRender96AuditedLeaves);
    SwitchTraceEvent("render96_sealed_source", sRender96SealedRecords, sRender96SealedHitPairs, sRender96SealedLeaves);
    SwitchTraceEvent("render96_range_journal", sRender96RangeLoads, sRender96RangePeak, sRender96RangePublished);
    if (sRender96PreparedAudit.entry != nullptr) {
        fputs("Render96 prepared slice audit missed its stock boundary\n", stderr);
        abort();
    }
    SwitchTraceEvent("render96_prepared_slices", sRender96PreparedAttempts, sRender96PreparedHits,
                     sRender96PreparedAudited);
    SwitchTraceEvent("render96_prepared_builds", sRender96PreparedBuilds, 0, 0);
    SwitchTraceEvent("render96_tail_slices", sRender96TailAttempts, sRender96TailHits, sRender96TailAudited);
#endif
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && defined(GBI_FLOATS) && defined(__aarch64__) && defined(__AARCH64EL__)
    SwitchTraceEvent("vertex_decode_neon", sTraceVertexDecodeEligible, sTraceVertexDecodeOptimized,
                     sTraceVertexDecodeVerified);
#endif
    SwitchTraceEvent("tri_packed_runs", sTracePackedTri2Commands, sTracePackedTri2Runs, 0);
    SwitchTraceEvent("tri_cached_runs", sTraceCachedTri2Commands, sTraceCachedTri2Runs, sTraceStoredTri2Runs);
    SwitchTraceEvent("tri_untextured_runs", sTraceUntexturedPairs, sTraceCachedUntexturedPairs, 0);
    SwitchTraceEvent("tri_cached_rejects", sTraceTri2LookupRejects, sTraceTri2MatrixRejects, sTraceTri2VertexRejects);
    SwitchTraceEvent("tri_cached_cmd_rejects", sTraceTri2CommandRejects, 0, 0);
#endif
    // These are synchronous imports after a texture-cache miss, including backend waits.
    SwitchTraceEvent("texture_import_work", mSpikeStats.textures,
                     static_cast<uint64_t>(mSpikeStats.textureMs * 1000000.0),
                     static_cast<uint64_t>(mSpikeStats.slowestTextureMs * 1000000.0));
#endif
    mSpikeStats = {};

    const auto now = std::chrono::steady_clock::now();
    if (mFrameTiming.since.time_since_epoch().count() == 0) {
        mFrameTiming.since = now;
    }
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    if (sFast3dHashListOwners) {
        const auto& counts = sFast3dHashListOwners->counts;
        sHashListOwnerBucket.requests += counts.requests;
        sHashListOwnerBucket.reused += counts.reused;
        sHashListOwnerBucket.stockWarm += counts.stockWarm;
        sHashListOwnerBucket.fallbacks += counts.fallbacks;
        sHashListOwnerBucket.publications += counts.publications;
        sHashListOwnerBucket.audited += counts.audited;
        sHashListOwnerBucket.resolved += counts.resolved;
        sHashListOwnerBucket.resolvedAudited += counts.resolvedAudited;
        sHashListOwnerBucket.materialRequests += counts.materialRequests;
        sHashListOwnerBucket.emptyMaterialSkips += counts.emptyMaterialSkips;
    }
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
    if (sFast3dVertexHashOwners) {
        const auto& counts = sFast3dVertexHashOwners->counts;
        sVertexHashOwnerBucket.requests += counts.requests;
        sVertexHashOwnerBucket.resolved += counts.resolved;
        sVertexHashOwnerBucket.stockWarm += counts.stockWarm;
        sVertexHashOwnerBucket.fallbacks += counts.fallbacks;
        sVertexHashOwnerBucket.publications += counts.publications;
        sVertexHashOwnerBucket.resolvedAudited += counts.resolvedAudited;
    }
#endif
#endif
    mFrameTiming.frames++;
    mFrameTiming.frameMs += sinceLastRunMs;
    mFrameTiming.maxFrameMs = std::max(mFrameTiming.maxFrameMs, sinceLastRunMs);
    mFrameTiming.drawMs += renderMs;
    if (now - mFrameTiming.since >= std::chrono::seconds(5)) {
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        PhaseWitnessMarkSlot(PhaseTimingBucket, mFrameTiming.frames, mFrameTiming.tris);
#endif
        const double n = mFrameTiming.frames;
        const double other =
            (mFrameTiming.frameMs - mFrameTiming.drawMs - mFrameTiming.presentMs - mFrameTiming.waitMs) / n;
        SPDLOG_WARN("Frame timing: {} frames, avg {:.1f} ms (max {:.1f}); draw {:.1f}, present {:.1f}, swap wait "
                    "{:.1f}, logic+gui {:.1f}; {:.0f} draw calls, {:.0f} tris per frame; target {} fps",
                    mFrameTiming.frames, mFrameTiming.frameMs / n, mFrameTiming.maxFrameMs, mFrameTiming.drawMs / n,
                    mFrameTiming.presentMs / n, mFrameTiming.waitMs / n, other, mFrameTiming.draws / n,
                    mFrameTiming.tris / n, mWapi->GetTargetFps());
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        if (sFast3dHashListOwners) {
            const auto& counts = sHashListOwnerBucket;
            SPDLOG_WARN("Render96 hashed list owners: {} requests in {} frames, {} reused, {} stock, {} fallbacks, "
                        "{} publications, {} audited",
                        counts.requests, mFrameTiming.frames, counts.reused, counts.stockWarm, counts.fallbacks,
                        counts.publications, counts.audited);
            if (sFast3dHashListOwners->resolveRequests) {
                SPDLOG_WARN("Fast3D resolved hash requests: {} direct owner hits in {} frames, {} audited, "
                            "{} material requests, {} empty-material skips",
                            counts.resolved, mFrameTiming.frames, counts.resolvedAudited, counts.materialRequests,
                            counts.emptyMaterialSkips);
            }
        }
        sHashListOwnerBucket = {};
#ifdef GHOSTSHIP_RENDER96_LAZY_VERTICES
        if (sFast3dVertexHashOwners) {
            const auto& counts = sVertexHashOwnerBucket;
            SPDLOG_WARN("Render96 resolved vertex requests: {} requests in {} frames, {} direct hits, {} stock, "
                        "{} fallbacks, {} publications, {} audited",
                        counts.requests, mFrameTiming.frames, counts.resolved, counts.stockWarm, counts.fallbacks,
                        counts.publications, counts.resolvedAudited);
        }
        sVertexHashOwnerBucket = {};
#endif
        ReportMaterialSelection("Render96 material texture owners", sMaterialTextureOwners, mFrameTiming.frames);
        ReportMaterialSelection("Render96 material light owners", sMaterialLightOwners, mFrameTiming.frames);
#ifndef USE_GBI_TRACE
        if (sShortStepEnabled) {
            SPDLOG_WARN("Fast3D short steps: {} dispatched in {} frames", sShortStepDispatches, mFrameTiming.frames);
        }
        sShortStepDispatches = 0;
        if (sCommandInterpreterBorrowEnabled) {
            SPDLOG_WARN("Fast3D command interpreter borrow: {} admitted in {} frames, {} audited reads",
                        sCommandInterpreterAdmissions, mFrameTiming.frames, sCommandInterpreterAuditedReads);
        }
        sCommandInterpreterAdmissions = sCommandInterpreterAuditedReads = 0;
#endif
#endif
#if defined(GHOSTSHIP_RENDER96_LAZY_VERTICES) && !defined(GHOSTSHIP_SWITCH_TRACE)
        if (sRender96PreparedInputs) {
            SPDLOG_WARN("Render96 prepared slices: {} hits in {} frames",
                        sRender96PreparedBucketHits, mFrameTiming.frames);
            SPDLOG_WARN("Render96 sealed vertex leases: {} in {} frames",
                        sRender96PreparedBucketLeases, mFrameTiming.frames);
            if (sRender96PreparedFirstBatches) {
                SPDLOG_WARN("Render96 first batches: {} hits in {} frames",
                            sRender96FirstBatchBucketHits, mFrameTiming.frames);
            }
            if (sRender96PreparedTails) {
                SPDLOG_WARN("Render96 leaf tails: {} hits in {} frames, {} middle triangles",
                            sRender96TailBucketHits, mFrameTiming.frames, sRender96TailBucketTriangles);
            }
            sRender96PreparedBucketHits = 0;
            sRender96PreparedBucketLeases = 0;
            sRender96FirstBatchBucketHits = 0;
            sRender96TailBucketHits = 0;
            sRender96TailBucketTriangles = 0;
#ifndef USE_GBI_TRACE
            if (sRender96WholeEnabled) {
                const auto& whole = sRender96WholeBucket;
                SPDLOG_WARN("Render96 whole leaves: {} replays in {} frames, {} capacity draws, {} TRI2 commands, "
                            "{} vertex loads, {} builds",
                            whole.leaves, mFrameTiming.frames, whole.fullDraws, whole.tri2,
                            whole.loads, whole.builds);
                sRender96WholeBucket = {};
                if (sRender96WholeUnshaded) {
                    const auto& signpost = sRender96UnshadedWholeBucket;
                    SPDLOG_WARN("Render96 unshaded signpost leaves: {} replays in {} frames, {} capacity draws, "
                                "{} TRI2 commands, {} vertex loads, {} builds",
                                signpost.leaves, mFrameTiming.frames, signpost.fullDraws, signpost.tri2,
                                signpost.loads, signpost.builds);
                    sRender96UnshadedWholeBucket = {};
                }
                if (sRender96WholeTexgenEnabled) {
                    const auto& texgen = sRender96TexgenWholeBucket;
                    SPDLOG_WARN("Render96 standard texgen leaves: {} replays in {} frames, {} capacity draws, "
                                "{} TRI2 commands, {} vertex loads, {} builds",
                                texgen.leaves, mFrameTiming.frames, texgen.fullDraws, texgen.tri2,
                                texgen.loads, texgen.builds);
                    SPDLOG_WARN("Render96 whole texgen: {} completed leaves in {} frames",
                                sRender96TexgenReturns, mFrameTiming.frames);
                    sRender96TexgenWholeBucket = {};
                    sRender96TexgenReturns = 0;
                }
            }
#endif
        }
#endif
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (mFrameTiming.unmappedAltTextures > 0) {
            SPDLOG_WARN("Fast3D absent alternate textures: {} worker calls skipped in {} frames",
                        mFrameTiming.unmappedAltTextures, mFrameTiming.frames);
        }
#endif
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (mAdjacentTriangles.enabled) {
            static_cast<GfxRenderingAPIDeko3d*>(mRapi)->ReportPreparedVertexAtlas(mFrameTiming.frames);
        }
#endif
        mFrameTiming = {};
        mFrameTiming.since = now;
    }
}

void Interpreter::EndFrame() {
    const auto t0 = std::chrono::steady_clock::now();
    mRapi->EndFrame();
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    PhaseWitnessMarkSlot(PhaseBackendEndReturned, 0, 0);
#endif
    mWapi->SwapBuffersBegin();
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    PhaseWitnessMarkSlot(PhaseSwapBeginReturned, 0, 0);
#endif
    mRapi->FinishRender();
    const auto t1 = std::chrono::steady_clock::now();
    mWapi->SwapBuffersEnd();
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
    PhaseWitnessMarkSlot(PhaseSwapEndReturned, 0, 0);
#endif
    const auto t2 = std::chrono::steady_clock::now();
    mFrameTiming.presentMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
    mFrameTiming.waitMs += std::chrono::duration<double, std::milli>(t2 - t1).count();
}

void gfx_set_target_ucode(UcodeHandlers ucode) {
    ucode_handler_index = ucode;
}

int Interpreter::GetTargetFps() {
    return mWapi->GetTargetFps();
}

void Interpreter::SetTargetFps(int fps) {
    mWapi->SetTargetFps(fps);
}

void Interpreter::SetMaxFrameLatency(int latency) {
    mWapi->SetMaxFrameLatency(latency);
}

int Interpreter::CreateFrameBuffer(uint32_t width, uint32_t height, uint32_t native_width, uint32_t native_height,
                                   uint8_t resize, bool forceFixedAspect) {
    uint32_t orig_width = width, orig_height = height;
    if (resize) {
        AdjustWidthHeightForScale(width, height, native_width, native_height);
    }

    int fb = mRapi->CreateFramebuffer();
    mRapi->UpdateFramebufferParameters(fb, width, height, 1, true, true, true, true);

    mFrameBuffers[fb] = {
        orig_width, orig_height, width, height, native_width, native_height, static_cast<bool>(resize), forceFixedAspect
    };
    return fb;
}

void Interpreter::SetFrameBuffer(int fb, float noiseScale) {
    mRapi->StartDrawToFramebuffer(fb, noiseScale);
    mRapi->ClearFramebuffer(false, true);
}

void Interpreter::CopyFrameBuffer(int fb_dst_id, int fb_src_id, bool copyOnce, bool* hasCopiedPtr) {
    // Do not copy again if we have already copied before
    if (copyOnce && hasCopiedPtr != nullptr && *hasCopiedPtr) {
        return;
    }

    if (fb_src_id == 0 && mRendersToFb) {
        // read from the framebuffer we've been rendering to
        fb_src_id = mGameFb;
    }

    int srcX0, srcY0, srcX1, srcY1;
    int dstX0, dstY0, dstX1, dstY1;

    // When rendering to the main window buffer or MSAA is enabled with a buffer size equal to the view port,
    // then the source coordinates must account for any docked ImGui elements
    if (fb_src_id == 0 || (mMsaaLevel > 1 && mCurDimensions.width == mGameWindowViewport.width &&
                           mCurDimensions.height == mGameWindowViewport.height)) {
        srcX0 = mGameWindowViewport.x;
        srcY0 = mGameWindowViewport.y;
        srcX1 = mGameWindowViewport.x + mGameWindowViewport.width;
        srcY1 = mGameWindowViewport.y + mGameWindowViewport.height;
    } else {
        srcX0 = 0;
        srcY0 = 0;
        srcX1 = mCurDimensions.width;
        srcY1 = mCurDimensions.height;
    }

    dstX0 = 0;
    dstY0 = 0;
    dstX1 = mCurDimensions.width;
    dstY1 = mCurDimensions.height;

    mRapi->CopyFramebuffer(fb_dst_id, fb_src_id, srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1);

    // Set the copied pointer if we have one
    if (hasCopiedPtr != nullptr) {
        *hasCopiedPtr = true;
    }
}

void Interpreter::ResetFrameBuffer() {
    mRapi->StartDrawToFramebuffer(0, (float)mCurDimensions.height / mNativeDimensions.height);
}

void Interpreter::AdjustPixelDepthCoordinates(float& x, float& y) {
    x = x * RATIO_X(mActiveFrameBuffer, mCurDimensions) -
        (mNativeDimensions.width * RATIO_X(mActiveFrameBuffer, mCurDimensions) - mCurDimensions.width) / 2;
    y *= RATIO_Y(mActiveFrameBuffer, mCurDimensions);
    if (!mRendersToFb || (!mCrtFilterActive && mMsaaLevel > 1 &&
                          mCurDimensions.width == mGameWindowViewport.width &&
                          mCurDimensions.height == mGameWindowViewport.height)) {
        x += mGameWindowViewport.x;
        y += mGfxCurrentWindowDimensions.height - (mGameWindowViewport.y + mGameWindowViewport.height);
    }
}

void Interpreter::GetPixelDepthPrepare(float x, float y) {
    AdjustPixelDepthCoordinates(x, y);
    mGetPixelDepthPending.emplace(x, y);
}

uint16_t Interpreter::GetPixelDepth(float x, float y) {
    AdjustPixelDepthCoordinates(x, y);

    if (auto it = mGetPixelDepthCached.find(std::make_pair(x, y)); it != mGetPixelDepthCached.end()) {
        return it->second;
    }

    mGetPixelDepthPending.emplace(x, y);

    std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff> res =
        mRapi->GetPixelDepth(mRendersToFb ? mGameFb : 0, mGetPixelDepthPending);
    mGetPixelDepthCached.merge(res);
    mGetPixelDepthPending.clear();

    return mGetPixelDepthCached.find(std::make_pair(x, y))->second;
}

void gfx_push_current_dir(char* path) {
    if (gfx_check_image_signature(path) == 1)
        path = &path[7];

    currentDir.push(GetPathWithoutFileName(path));
}

int32_t gfx_check_image_signature(const char* imgData) {
    uintptr_t i = (uintptr_t)(imgData);

    if ((i & 1) == 1) {
        return 0;
    }

    // Filter addresses that are obviously not valid string pointers before
    // attempting to dereference for the "__OTR__" check.
    if (i == 0 || i < 0x10000) {
        return 0;
    }
#if UINTPTR_MAX > 0xFFFFFFFFu
    // On 64-bit: filter kernel/sentinel addresses. Upper bound covers all
    // user-space layouts (x86_64 47-bit canonical, ARM64 48-bit VA, etc.).
    //
    // The top byte is masked off first because arm64 ignores it when
    // dereferencing (top-byte-ignore), and Android's allocator uses that to tag
    // heap pointers — they come back looking like 0xb4000070_0179c830. Without
    // the mask every heap pointer reads as a kernel address and gets rejected,
    // so any asset reached through a heap-allocated path string (skybox tiles,
    // the title background, HUD glyphs) was silently drawn as raw texture data.
    if ((i & 0x00FFFFFFFFFFFFFFull) > 0x0000FFFFFFFFFFFFull) {
        return 0;
    }
#endif

    return sResourceManager->OtrSignatureCheck(imgData);
}

void Interpreter::RegisterBlendedTexture(const char* name, uint8_t* mask, uint8_t* replacement) {
    if (gfx_check_image_signature(name)) {
        name += 7;
    }

    if (gfx_check_image_signature(reinterpret_cast<char*>(replacement))) {
        Fast::Texture* tex = std::static_pointer_cast<Fast::Texture>(
                                 mResourceManager->LoadResourceProcess(reinterpret_cast<char*>(replacement)))
                                 .get();

        replacement = tex->ImageData;
    }

    mMaskedTextures[name] = MaskedTextureEntry{ mask, replacement };
}

void Interpreter::UnregisterBlendedTexture(const char* name) {
    if (gfx_check_image_signature(name)) {
        name += 7;
    }

    mMaskedTextures.erase(name);
}

// New getters and setters
void Interpreter::SetNativeDimensions(float width, float height) {
    mNativeDimensions.width = width;
    mNativeDimensions.height = height;
}

void Interpreter::SetResolutionMultiplier(float multiplier) {
    mCurDimensions.internal_mul = multiplier;
}

void Interpreter::SetMsaaLevel(uint32_t level) {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    mMsaaLevel = 1;
#else
    mMsaaLevel = level;
#endif
}

void Interpreter::GetCurDimensions(uint32_t* width, uint32_t* height) {
    *width = mCurDimensions.width;
    *height = mCurDimensions.height;
}

} // namespace Fast

void gfx_cc_get_features(uint64_t shader_id0, uint64_t shader_id1, struct CCFeatures* cc_features) {
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            for (int k = 0; k < 4; k++) {
                cc_features->c[i][j][k] = shader_id0 >> i * 32 + j * 16 + k * 4 & 0xf;
            }
        }
    }

    cc_features->opt_alpha = (shader_id1 & SHADER_OPT(ALPHA)) != 0;
    cc_features->opt_fog = (shader_id1 & SHADER_OPT(FOG)) != 0;
    cc_features->opt_texture_edge = (shader_id1 & SHADER_OPT(TEXTURE_EDGE)) != 0;
    cc_features->opt_noise = (shader_id1 & SHADER_OPT(NOISE)) != 0;
    cc_features->opt_2cyc = (shader_id1 & SHADER_OPT(_2CYC)) != 0;
    cc_features->opt_alpha_threshold = (shader_id1 & SHADER_OPT(ALPHA_THRESHOLD)) != 0;
    cc_features->opt_invisible = (shader_id1 & SHADER_OPT(INVISIBLE)) != 0;
    cc_features->opt_grayscale = (shader_id1 & SHADER_OPT(GRAYSCALE)) != 0;
    cc_features->opt_prim_depth = (shader_id1 & SHADER_OPT(PRIM_DEPTH)) != 0;
    cc_features->opt_tex_lod = (shader_id1 & SHADER_OPT(TEX_LOD)) != 0;
    cc_features->opt_mip_lod = (shader_id1 & SHADER_OPT(MIP_LOD)) != 0;
    cc_features->opt_lighting = (shader_id1 & SHADER_OPT(LIGHTING)) != 0;
    cc_features->opt_point_lighting = (shader_id1 & SHADER_OPT(POINT_LIGHTING)) != 0;
    cc_features->opt_texgen = (shader_id1 & SHADER_OPT(TEXGEN)) != 0;
    cc_features->opt_texgen_linear = (shader_id1 & SHADER_OPT(TEXGEN_LINEAR)) != 0;

    cc_features->clamp[0][0] = shader_id1 & SHADER_OPT(TEXEL0_CLAMP_S);
    cc_features->clamp[0][1] = shader_id1 & SHADER_OPT(TEXEL0_CLAMP_T);
    cc_features->clamp[1][0] = shader_id1 & SHADER_OPT(TEXEL1_CLAMP_S);
    cc_features->clamp[1][1] = shader_id1 & SHADER_OPT(TEXEL1_CLAMP_T);

    cc_features->usedTextures[0] = false;
    cc_features->usedTextures[1] = false;
    cc_features->used_masks[0] = false;
    cc_features->used_masks[1] = false;
    cc_features->used_blend[0] = false;
    cc_features->used_blend[1] = false;
    cc_features->numInputs = 0;
    cc_features->uses_lod_frac = false;
    cc_features->opt_shade = false;

    for (int c = 0; c < 2; c++) {
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 4; j++) {
                // INPUT_1..6 are per-draw uniform slots; INPUT_7 is the shade varying
                if (cc_features->c[c][i][j] >= SHADER_INPUT_1 && cc_features->c[c][i][j] <= SHADER_INPUT_6) {
                    if (cc_features->c[c][i][j] > cc_features->numInputs) {
                        cc_features->numInputs = cc_features->c[c][i][j];
                    }
                }
                if (cc_features->c[c][i][j] == SHADER_INPUT_7) {
                    cc_features->opt_shade = true;
                }
                if (cc_features->c[c][i][j] == SHADER_TEXEL0 || cc_features->c[c][i][j] == SHADER_TEXEL0A) {
                    cc_features->usedTextures[0] = true;
                    if (cc_features->opt_2cyc) {
                        cc_features->usedTextures[1] = true;
                    }
                }
                if (cc_features->c[c][i][j] == SHADER_TEXEL1 || cc_features->c[c][i][j] == SHADER_TEXEL1A) {
                    cc_features->usedTextures[1] = true;
                    if (cc_features->opt_2cyc) {
                        cc_features->usedTextures[0] = true;
                    }
                }
                if (cc_features->c[c][i][j] == SHADER_LOD_FRAC) {
                    cc_features->uses_lod_frac = true;
                }
            }
        }
    }

    // In MIP_LOD mode TEXEL1 reads the next mip level of texture 0; the second
    // texture slot is never bound (mirrors GenerateCC).
    if (cc_features->opt_mip_lod && cc_features->usedTextures[1]) {
        cc_features->usedTextures[0] = true;
        cc_features->usedTextures[1] = false;
    }

    for (int c = 0; c < 2; c++) {
        cc_features->do_single[c][0] = cc_features->c[c][0][2] == SHADER_0;
        cc_features->do_single[c][1] = cc_features->c[c][1][2] == SHADER_0;
        cc_features->do_multiply[c][0] = cc_features->c[c][0][1] == SHADER_0 && cc_features->c[c][0][3] == SHADER_0;
        cc_features->do_multiply[c][1] = cc_features->c[c][1][1] == SHADER_0 && cc_features->c[c][1][3] == SHADER_0;
        cc_features->do_mix[c][0] = cc_features->c[c][0][1] == cc_features->c[c][0][3];
        cc_features->do_mix[c][1] = cc_features->c[c][1][1] == cc_features->c[c][1][3];
        cc_features->color_alpha_same[c] = (shader_id0 >> c * 32 & 0xffff) == (shader_id0 >> c * 32 + 16 & 0xffff);
    }

    if (cc_features->usedTextures[0] && shader_id1 & SHADER_OPT(TEXEL0_MASK)) {
        cc_features->used_masks[0] = true;
    }
    if (cc_features->usedTextures[1] && shader_id1 & SHADER_OPT(TEXEL1_MASK)) {
        cc_features->used_masks[1] = true;
    }

    if (cc_features->usedTextures[0] && shader_id1 & SHADER_OPT(TEXEL0_BLEND)) {
        cc_features->used_blend[0] = true;
    }
    if (cc_features->usedTextures[1] && shader_id1 & SHADER_OPT(TEXEL1_BLEND)) {
        cc_features->used_blend[1] = true;
    }

    cc_features->used_palette[0] = cc_features->usedTextures[0] && (shader_id1 & SHADER_OPT(TEXEL0_PALETTE)) != 0;
    cc_features->used_palette[1] = cc_features->usedTextures[1] && (shader_id1 & SHADER_OPT(TEXEL1_PALETTE)) != 0;

    cc_features->shader_id = Fast::ShaderIdUnmask(shader_id1);
}

extern "C" int gfx_create_framebuffer(uint32_t width, uint32_t height, uint32_t native_width, uint32_t native_height,
                                      uint8_t resize, bool forceFixedAspect) {
    return Fast::mInstance.lock().get()->CreateFrameBuffer(width, height, native_width, native_height, resize,
                                                           forceFixedAspect);
}

extern "C" void gfx_texture_cache_clear() {
    Fast::mInstance.lock().get()->TextureCacheClear();
}

extern "C" void gfx_set_custom_uniform(uint8_t idx, const float values[4]) {
    if (auto gfx = Fast::mInstance.lock()) {
        gfx->SetCustomUniform(idx, values);
    }
}

extern "C" int gfx_register_post_pass(const char* o2rShaderPath) {
    if (auto gfx = Fast::mInstance.lock()) {
        return gfx->RegisterPostPass(o2rShaderPath);
    }
    return -1;
}

extern "C" void gfx_unregister_post_pass(int id) {
    if (auto gfx = Fast::mInstance.lock()) {
        gfx->UnregisterPostPass(id);
    }
}

extern "C" void gfx_clear_post_passes() {
    if (auto gfx = Fast::mInstance.lock()) {
        gfx->ClearPostPasses();
    }
}

extern "C" void gfx_shader_cache_clear() {
    auto instance = Fast::mInstance.lock().get();
    instance->Flush();
    instance->mColorCombinerPool.clear();
    instance->mPrevCombiner = Fast::mInstance.lock().get()->mColorCombinerPool.end();
    instance->mPendingCombiner = nullptr;
    instance->mRenderingState.mShaderProgram = nullptr;
    instance->mRapi->ClearShaderCache();
}

extern "C" void gfx_register_fb_texture(const void* cpuAddr, int fbId) {
    Fast::mInstance.lock().get()->RegisterFbTexture(cpuAddr, fbId);
}

extern "C" void gfx_unregister_fb_texture(const void* cpuAddr) {
    Fast::mInstance.lock().get()->UnregisterFbTexture(cpuAddr);
}
