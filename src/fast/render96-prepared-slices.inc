// Included after the stock TRI2 decoder and packer. Recipes identify a
// measured command interval. A cache entry is certified against live words,
// source identity, scale, packing, and the slots read before any skipped load.
#include "render96-prepared-recipes.inc"

#ifndef GHOSTSHIP_SWITCH_TRACE
static bool HasRender96PreparedRecipes(uint64_t hash) {
    auto* recipe = std::lower_bound(std::begin(kRender96SliceRecipes), std::end(kRender96SliceRecipes), hash,
        [](const Render96SliceRecipe& entry, uint64_t leafHash) { return entry.leafHash < leafHash; });
    for (; recipe != std::end(kRender96SliceRecipes) && recipe->leafHash == hash; ++recipe) {
        if (recipe->tail ? sRender96PreparedTails : (!recipe->firstBatch || sRender96PreparedFirstBatches)) {
            return true;
        }
    }
    return false;
}
#endif

struct Render96PreparedEntry {
    Vertex::RenderPayload source;
    std::vector<F3DGfx> words;
    std::shared_ptr<std::vector<float>> vertices;
    std::array<LoadedVertex, MAX_VERTICES> entrySlots{};
    std::array<LoadedVertex, MAX_VERTICES> exitSlots{};
    uint64_t exitMask = 0;
    uint64_t sourceHash = 0;
    size_t sourceBegin = 0, sourceEnd = 0;
    uint16_t scaleS = 0, scaleT = 0;
    uint8_t mode = 0;
};

static std::array<Render96PreparedEntry, std::size(kRender96SliceRecipes)> sRender96PreparedCache;

#ifdef GHOSTSHIP_SWITCH_TRACE
struct Render96PreparedAudit {
    const Render96PreparedEntry* entry = nullptr;
    uintptr_t leafNext = 0;
    size_t prefixFloats = 0;
    size_t draws = 0;
    uint8_t history = 0;
    bool tail = false;
    size_t triangles = 0;
    TransformUniforms transform{};
    std::array<LoadedVertex, MAX_VERTICES> finalSlots{};
};

static Render96PreparedAudit sRender96PreparedAudit;
#endif

static bool SamePreparedLitVertex(const LoadedVertex& live, const LoadedVertex& stored) {
    return memcmp(&live, &stored, offsetof(LoadedVertex, color)) == 0 &&
           live.color.a == stored.color.a &&
           memcmp(live.normal, stored.normal, sizeof(live.normal)) == 0;
}

static void ApplyPreparedSlots(uint64_t mask, const std::array<LoadedVertex, MAX_VERTICES>& saved,
                               LoadedVertex* slots, uint8_t history) {
    for (; mask; mask &= mask - 1) {
        const size_t slot = std::countr_zero(mask);
        auto& output = slots[slot];
        const auto& input = saved[slot];
        // Lit G_VTX does not overwrite the inherited RGB bytes.
        memcpy(&output, &input, offsetof(LoadedVertex, color));
        output.color.a = input.color.a;
        memcpy(output.normal, input.normal, sizeof(output.normal));
        output.mtx_slot = history;
    }
}

static size_t PackPreparedLitPair(float* out, LoadedVertex* const vertices[6], bool textured, bool alpha) {
    const uint8_t palette[6] = {};
    if (textured) {
        return alpha ? PackShadedVertices<true, true, 6, true>(out, vertices, palette)
                     : PackShadedVertices<true, false, 6, true>(out, vertices, palette);
    }
    return alpha ? PackShadedVertices<true, true, 6, false>(out, vertices, palette)
                 : PackShadedVertices<true, false, 6, false>(out, vertices, palette);
}

static bool MatchesPreparedEntry(const Render96PreparedEntry& entry, const Render96SliceRecipe& recipe,
                                 const F3DGfx* first, const LoadedVertex* slots, uint8_t history,
                                 uint16_t scaleS, uint16_t scaleT, uint8_t mode) {
    const auto& leaf = sRender96Lazy;
    const size_t count = recipe.endWord - recipe.firstTriangleWord - 1;
    if (entry.source != leaf.sealedPayload || entry.sourceHash != leaf.sealedHash || entry.scaleS != scaleS || entry.scaleT != scaleT ||
        entry.mode != mode || entry.sourceBegin != leaf.sealedEnd || entry.words.size() != count ||
        memcmp(first, entry.words.data(), count * sizeof(F3DGfx)) != 0) {
        return false;
    }
    for (uint64_t mask = recipe.suffixEntryReadMask; mask; mask &= mask - 1) {
        const size_t slot = std::countr_zero(mask);
        if (slots[slot].mtx_slot != history || !SamePreparedLitVertex(slots[slot], entry.entrySlots[slot])) {
            return false;
        }
    }
    return true;
}

static bool BuildRender96PreparedEntry(Render96PreparedEntry& entry, const Render96SliceRecipe& recipe,
                                      const F3DGfx* leafStart, const LoadedVertex* slots, uint8_t history,
                                      uint16_t scaleS, uint16_t scaleT, uint8_t mode) {
    const auto& leaf = sRender96Lazy;
    const auto* first = leafStart + recipe.firstTriangleWord + 1;
    const auto* last = leafStart + recipe.endWord - 1;
    const auto* load = kRender96SliceLoads + recipe.firstLoad;
    const auto* endLoad = load + recipe.loadCount;
    while (load != endLoad && load->commandWord <= recipe.firstTriangleWord) {
        ++load;
    }

    memcpy(entry.entrySlots.data(), slots, sizeof(entry.entrySlots));
    entry.exitSlots = entry.entrySlots;
    entry.sourceBegin = entry.sourceEnd = leaf.sealedEnd;
    uint64_t entryReads = 0;
    size_t pairs = 0;
    const bool textured = (mode & 2) != 0;
    const bool alpha = (mode & 1) != 0;
    const size_t stride = 8 + 2 * textured + alpha;
    const size_t middleTriangles = recipe.triangles - 4;
    const size_t middlePairs = middleTriangles / 2;
    auto vertices = std::make_shared<std::vector<float>>(middleTriangles * 3 * stride);
    size_t written = 0;

    for (const F3DGfx* cmd = first; cmd <= last; ++cmd) {
        const int8_t opcode = static_cast<int8_t>(cmd->words.w0 >> 24);
        if (opcode == OTR_G_VTX_OTR_HASH && cmd + 1 < last) {
            const size_t count = (cmd->words.w0 >> 12) & 255;
            const size_t end = (cmd->words.w0 >> 1) & 127;
            const auto offset = cmd->words.w1;
            const auto hash = (uint64_t(cmd[1].words.w0) << 32) + cmd[1].words.w1;
            if (load == endLoad || load->commandWord != cmd - leafStart || load->count != count ||
                end != size_t(load->firstSlot) + count || offset != size_t(load->sourceFirst) * 16 ||
                hash != leaf.sealedHash || hash != load->sourceHash ||
                !Render96SlotRangeIsValid(load->firstSlot, count) || load->sourceFirst < entry.sourceEnd ||
                size_t(load->sourceFirst) + count > leaf.sealedPayload->size()) {
                return false;
            }
            const auto* source = reinterpret_cast<const F3DVtx*>(leaf.sealedPayload->data() + load->sourceFirst);
            for (size_t i = 0; i < count; ++i) {
                DecodeRender96LitScalar(entry.exitSlots[load->firstSlot + i], source[i], scaleS, scaleT, history);
            }
            entry.exitMask |= Render96SlotMask(load->firstSlot, count);
            entry.sourceEnd = size_t(load->sourceFirst) + count;
            ++load;
            ++cmd;
            continue;
        }
        if (opcode != F3DEX_G_TRI2 || ++pairs > middlePairs + 1) {
            return false;
        }
        const auto indices = DecodeTri2(cmd);
        LoadedVertex* input[6];
        for (size_t i = 0; i < indices.size(); ++i) {
            const uint64_t slot = Render96SlotBit(indices[i]);
            if (!slot || entry.exitSlots[indices[i]].mtx_slot != history) {
                return false;
            }
            entryReads |= slot & ~entry.exitMask;
            input[i] = &entry.exitSlots[indices[i]];
        }
        if (cmd != last) {
            if (pairs > middlePairs) {
                return false;
            }
            written += PackPreparedLitPair(vertices->data() + written, input, textured, alpha);
        }
    }

    if (load != endLoad || pairs != middlePairs + 1 ||
        entryReads != recipe.suffixEntryReadMask || written != vertices->size()) {
        return false;
    }
    entry.source = leaf.sealedPayload;
    entry.sourceHash = leaf.sealedHash;
    entry.words.resize(last - first + 1);
    memcpy(entry.words.data(), first, entry.words.size() * sizeof(F3DGfx));
    entry.vertices = std::move(vertices);
    entry.scaleS = scaleS;
    entry.scaleT = scaleT;
    entry.mode = mode;
    return true;
}

#ifdef GHOSTSHIP_SWITCH_TRACE
static void VerifyRender96PreparedBoundary(const Interpreter& gfx, bool leafEnd) {
    auto& audit = sRender96PreparedAudit;
    if (audit.entry == nullptr) {
        return;
    }
    const auto& predicted = *audit.entry->vertices;
    const size_t end = audit.prefixFloats + predicted.size();
    const auto* actualSlots = gfx.mRsp->loaded_vertices;
    if (audit.tail != leafEnd || gfx.mBufVboNumTris != audit.triangles ||
        gfx.mBufVboLen != end + audit.prefixFloats ||
        sRender96Lazy.next != audit.leafNext || gfx.mBatchMtxCount != 1 ||
        gfx.mFrameTiming.draws != audit.draws || gfx.mMtxHistoryCurrent != audit.history ||
        gfx.mRsp->lights_changed || !gfx.mMtxCurrentValid || sRender96Lazy.pending != 0 ||
        gfx.mBatchSlotForHistory[audit.history] != 0 || sRender96Lazy.sealedEnd != audit.entry->sourceEnd ||
        memcmp(&gfx.mTransform, &audit.transform, sizeof(audit.transform)) != 0 ||
        memcmp(actualSlots, audit.finalSlots.data(), sizeof(audit.finalSlots)) != 0) {
        fputs("Render96 prepared slice state disagrees with stock boundary\n", stderr);
        abort();
    }
    auto compare = [&](const float* actual, size_t first, size_t last) {
        if (first < last && memcmp(actual, predicted.data() + first - audit.prefixFloats,
                                   (last - first) * sizeof(float)) != 0) {
            fputs("Render96 prepared slice bytes disagree with stock flush\n", stderr);
            abort();
        }
    };
    size_t cursor = audit.prefixFloats;
    for (const auto& span : gfx.mDeferredVertices) {
        if (span.wordOffset >= end) {
            break;
        }
        const size_t start = std::max(cursor, span.wordOffset);
        const size_t limit = std::min(end, span.wordOffset + span.payload->size());
        if (start < limit) {
            compare(gfx.mBufVbo + cursor, cursor, start);
            compare(span.payload->data() + start - span.wordOffset, start, limit);
            cursor = limit;
        }
    }
    compare(gfx.mBufVbo + cursor, cursor, end);
    audit.entry = nullptr;
    ++sRender96PreparedAudited;
    sRender96TailAudited += audit.tail;
}
#endif

static void TryRender96PreparedSlice(Interpreter& gfx, F3DGfx*& next, bool firstBatch) {
    auto& run = gfx.mAdjacentTriangles;
    auto& leaf = sRender96Lazy;
    auto& rsp = *gfx.mRsp;
    const auto& packing = run.packing;
    if (!run.seeded || !leaf.sealedPayload || leaf.pending != 0 || !gfx.mShaderStack.empty() ||
        !packing.normalsInShade || (packing.usedTextures[0] && packing.usedTextures[1]) || rsp.lights_changed ||
        !(rsp.geometry_mode & G_LIGHTING) || !gfx.mMtxCurrentValid || gfx.mBatchMtxCount != 1 ||
        gfx.AdjXForAspectRatio(1.0f) != gfx.mMtxCurrentAspect ||
        gfx.mMtxHistoryCurrent >= Interpreter::MTX_HISTORY_SIZE ||
        gfx.mBatchSlotForHistory[gfx.mMtxHistoryCurrent] != 0 ||
        leaf.next != reinterpret_cast<uintptr_t>(next) || (!firstBatch && !leaf.capacityBoundary) ||
        !leaf.sealedOwner->CanBorrowRenderVertices()) {
        return;
    }

    const auto* leafStart = reinterpret_cast<const F3DGfx*>(leaf.first);
    const size_t firstTriangle = next - leafStart - 1;
    const auto key = std::pair{leaf.hash, firstTriangle};
    const auto* selected = std::lower_bound(std::begin(kRender96SliceRecipes), std::end(kRender96SliceRecipes), key,
        [](const Render96SliceRecipe& recipe, const auto& needle) {
            return std::pair{recipe.leafHash, size_t(recipe.firstTriangleWord)} < needle;
        });
    if (selected == std::end(kRender96SliceRecipes) || selected->leafHash != leaf.hash ||
        selected->firstTriangleWord != firstTriangle || selected->firstBatch != firstBatch ||
        selected->endWord > (leaf.last - leaf.first) / sizeof(F3DGfx) ||
        (!firstBatch && leaf.capacityBoundary != reinterpret_cast<uintptr_t>(leafStart + selected->beginWord))) {
        return;
    }

    if (selected->triangles < 6 || selected->triangles > MAX_TRI_BUFFER || (selected->triangles & 1) ||
        (selected->tail != (selected->triangles < MAX_TRI_BUFFER))) {
        return;
    }
    if (selected->tail) {
        // The original batch remains pending across ENDDL. A later stock
        // command may append more vertices or issue its real draw.
        if (!sRender96PreparedTails ||
            reinterpret_cast<uintptr_t>(leafStart + selected->endWord) != leaf.last ||
            static_cast<int8_t>(leafStart[selected->endWord].words.w0 >> 24) != F3DEX_G_ENDDL) {
            return;
        }
    } else if (firstBatch && !sRender96PreparedFirstBatches) {
        return;
    }

#ifdef GHOSTSHIP_SWITCH_TRACE
    ++sRender96PreparedAttempts;
    sRender96TailAttempts += selected->tail;
#endif
    const bool textured = packing.usedTextures[0] || packing.usedTextures[1];
    const auto mode = static_cast<uint8_t>((textured << 1) | packing.useAlpha);
    const auto scale = rsp.texture_scaling_factor;
    const auto history = gfx.mMtxHistoryCurrent;
    auto& entry = sRender96PreparedCache[selected - std::begin(kRender96SliceRecipes)];
    if (!MatchesPreparedEntry(entry, *selected, next, rsp.loaded_vertices, history, scale.s, scale.t, mode)) {
        Render96PreparedEntry replacement;
        if (!BuildRender96PreparedEntry(replacement, *selected, leafStart, rsp.loaded_vertices,
                                        history, scale.s, scale.t, mode)) {
            return;
        }
        entry = std::move(replacement);
#ifdef GHOSTSHIP_SWITCH_TRACE
        ++sRender96PreparedBuilds;
#endif
    }

#ifdef GHOSTSHIP_SWITCH_TRACE
    if (sRender96PreparedVerify) {
        auto& audit = sRender96PreparedAudit;
        if (audit.entry != nullptr) {
            abort();
        }
        audit.entry = &entry;
        audit.leafNext = reinterpret_cast<uintptr_t>(leafStart + selected->endWord);
        audit.prefixFloats = gfx.mBufVboLen;
        audit.draws = gfx.mFrameTiming.draws;
        audit.history = history;
        audit.tail = selected->tail;
        audit.triangles = selected->triangles;
        audit.transform = gfx.mTransform;
        memcpy(audit.finalSlots.data(), rsp.loaded_vertices, sizeof(audit.finalSlots));
        ApplyPreparedSlots(entry.exitMask, entry.exitSlots, audit.finalSlots.data(), history);
        return;
    }
#endif

    // Keep the final TRI2 on the stock path. For a full batch it reaches
    // the capacity flush. Otherwise ENDDL still sees the pending geometry.
    const size_t middleTriangles = selected->triangles - 4;
    gfx.mDeferredVertices.push_back({gfx.mBufVboLen, entry.vertices, true});
    gfx.mBufVboLen += entry.vertices->size();
    gfx.mBufVboNumTris += middleTriangles;
    ApplyPreparedSlots(entry.exitMask, entry.exitSlots, rsp.loaded_vertices, history);
    leaf.sealedEnd = entry.sourceEnd;
    next = const_cast<F3DGfx*>(leafStart + selected->endWord - 1);
    leaf.next = reinterpret_cast<uintptr_t>(next);
    run.previous = reinterpret_cast<uintptr_t>(next - 1);
#ifdef GHOSTSHIP_SWITCH_TRACE
    sTraceTri2Commands += middleTriangles / 2;
    sTraceTriangleReuses += middleTriangles;
    ++sRender96PreparedHits;
    sRender96TailHits += selected->tail;
#else
    ++sRender96PreparedBucketHits;
    if (selected->tail) {
        ++sRender96TailBucketHits;
        sRender96TailBucketTriangles += middleTriangles;
    } else {
        sRender96FirstBatchBucketHits += firstBatch;
    }
#endif
}
