// A whole leaf can only contain pairs of F3DEX triangles and offset-based
// loads from the already-resolved sealed source after its real first pair.
// Keep the material setup and every real draw and return. The live command
// bytes remain writable, so the cache compares the complete suffix. As in
// the ordinary interpreter, display-list readers and writers are expected
// to run serially. Only the borrowed vertex payload itself is immutable.
namespace {
constexpr size_t kRender96WholeMaxWords = 4096;
constexpr size_t kRender96WholeCacheBytes = 24 * 1024 * 1024;

constexpr uint8_t kRender96WholeUnshadedMode = 4;

constexpr size_t Render96WholeStride(uint8_t mode) {
    return mode == kRender96WholeUnshadedMode ? 7 : 8 + 2 * ((mode & 2) != 0) + (mode & 1);
}

bool IsRender96SignpostLeaf(uint64_t hash) {
    return hash == 0x28c0c750232daa04 || hash == 0xdc4bf2aa11042113 || hash == 0x9ebb1341b8ee1780;
}

void PackRender96UnshadedPair(float* out, LoadedVertex* const vertices[6]) {
    for (size_t lane = 0; lane < 6; ++lane) {
        const auto& vertex = *vertices[lane];
        // Match the stock TEXEL0-only AppendTriangle layout with palette slot zero.
        *out++ = vertex.x;
        *out++ = vertex.y;
        *out++ = vertex.z;
        *out++ = vertex.w;
        *out++ = 0.0f;
        *out++ = vertex.u / 32.0f;
        *out++ = vertex.v / 32.0f;
    }
}

struct Render96WholeBatch {
    size_t endWord;
    size_t sourceEnd;
    std::shared_ptr<const std::vector<float>> vertices;
};

struct Render96WholePlan {
    Vertex::RenderPayload source;
    uint64_t sourceHash = 0;
    size_t sourceBegin = 0;
    size_t sourceEnd = 0;
    size_t firstWord = 0;
    size_t triangles = 0;
    size_t loads = 0;
    size_t lastLoadWord = 0;
    size_t bytes = 0;
    uint16_t scaleS = 0, scaleT = 0;
    uint8_t mode = 0;
    uint64_t entryReads = 0, exitWrites = 0;
    std::array<LoadedVertex, MAX_VERTICES> entrySlots{};
    std::array<LoadedVertex, MAX_VERTICES> exitSlots{};
    std::vector<F3DGfx> words;
    std::vector<Render96WholeBatch> fullBatches;
    std::shared_ptr<const std::vector<float>> tail;
};

struct Render96WholeCache {
    std::array<std::unique_ptr<Render96WholePlan>, std::size(kRender96ClosedLeaves)> entries;
    size_t bytes = 0;
};

Render96WholeCache sRender96WholeCache;

bool MatchesRender96WholePlan(const Render96WholePlan& plan, const F3DGfx* command, size_t count,
                              const Interpreter& gfx, uint8_t mode) {
    const auto& leaf = sRender96Lazy;
    const auto scale = gfx.mRsp->texture_scaling_factor;
    const auto* loaded = gfx.mRsp->loaded_vertices;
    const auto history = gfx.mMtxHistoryCurrent;
    if (plan.source != leaf.sealedPayload || plan.sourceHash != leaf.sealedHash ||
        plan.sourceBegin != leaf.sealedEnd || plan.scaleS != scale.s || plan.scaleT != scale.t ||
        plan.mode != mode || plan.words.size() != count ||
        plan.firstWord != (reinterpret_cast<uintptr_t>(command) - leaf.first) / sizeof(F3DGfx) ||
        memcmp(command, plan.words.data(), count * sizeof(F3DGfx)) != 0) {
        return false;
    }
    for (uint64_t mask = plan.entryReads; mask; mask &= mask - 1) {
        const size_t slot = std::countr_zero(mask);
        if (loaded[slot].mtx_slot != history || !SamePreparedLitVertex(loaded[slot], plan.entrySlots[slot])) {
            return false;
        }
    }
    return true;
}

std::unique_ptr<Render96WholePlan> BuildRender96WholePlan(const F3DGfx* first, size_t count,
                                                         const Interpreter& gfx, uint8_t mode) {
    const auto& leaf = sRender96Lazy;
    const auto scale = gfx.mRsp->texture_scaling_factor;
    const auto history = gfx.mMtxHistoryCurrent;
    auto plan = std::make_unique<Render96WholePlan>();
    plan->source = leaf.sealedPayload;
    plan->sourceHash = leaf.sealedHash;
    plan->sourceBegin = plan->sourceEnd = leaf.sealedEnd;
    plan->firstWord = (reinterpret_cast<uintptr_t>(first) - leaf.first) / sizeof(F3DGfx);
    plan->scaleS = scale.s;
    plan->scaleT = scale.t;
    plan->mode = mode;
    // Parse the same immutable command copy that will be used for the hit
    // check. The live bytes are checked again before committing a new plan.
    plan->words.assign(first, first + count);
    memcpy(plan->entrySlots.data(), gfx.mRsp->loaded_vertices, sizeof(plan->entrySlots));
    plan->exitSlots = plan->entrySlots;
    const bool textured = (mode & 2) != 0;
    const bool alpha = (mode & 1) != 0;
    const size_t stride = Render96WholeStride(mode);
    size_t queued = 2;
    std::vector<float> packed;
    for (size_t i = 0; i + 1 < count; ++i) {
        const auto* cmd = &plan->words[i];
        switch (static_cast<int8_t>(cmd->words.w0 >> 24)) {
            case OTR_G_VTX_OTR_HASH: {
                constexpr size_t wireVertexSize = 16;
                const auto offset = cmd->words.w1;
                const size_t loaded = (cmd->words.w0 >> 12) & 255;
                const size_t end = (cmd->words.w0 >> 1) & 127;
                if (i + 2 >= count || offset > 0xFFFFF || offset % wireVertexSize != 0 || end < loaded) {
                    return nullptr;
                }
                const auto hash = (uint64_t(cmd[1].words.w0) << 32) + cmd[1].words.w1;
                const size_t dest = end - loaded;
                const size_t source = offset / wireVertexSize;
                if (hash != plan->sourceHash || !Render96SlotRangeIsValid(dest, loaded) ||
                    source < plan->sourceEnd || source > plan->source->size() ||
                    loaded > plan->source->size() - source) {
                    return nullptr;
                }
                const auto* vertices = reinterpret_cast<const F3DVtx*>(plan->source->data() + source);
                for (size_t v = 0; v < loaded; ++v) {
                    DecodeRender96LitScalar(plan->exitSlots[dest + v], vertices[v], scale.s, scale.t, history);
                }
                plan->exitWrites |= Render96SlotMask(dest, loaded);
                plan->sourceEnd = source + loaded;
                plan->lastLoadWord = plan->firstWord + i;
                ++plan->loads;
                ++i;
                break;
            }
            case F3DEX_G_TRI2: {
                const auto slots = DecodeTri2(cmd);
                LoadedVertex* vertices[6];
                for (size_t v = 0; v < slots.size(); ++v) {
                    const uint64_t bit = Render96SlotBit(slots[v]);
                    if (!bit || plan->exitSlots[slots[v]].mtx_slot != history) {
                        return nullptr;
                    }
                    plan->entryReads |= bit & ~plan->exitWrites;
                    vertices[v] = &plan->exitSlots[slots[v]];
                }
                const size_t start = packed.size();
                packed.resize(start + 6 * stride);
                if (mode == kRender96WholeUnshadedMode) {
                    PackRender96UnshadedPair(packed.data() + start, vertices);
                } else {
                    PackPreparedLitPair(packed.data() + start, vertices, textured, alpha);
                }
                plan->triangles += 2;
                queued += 2;
                if (queued == MAX_TRI_BUFFER) {
                    plan->fullBatches.push_back({plan->firstWord + i, plan->sourceEnd,
                        std::make_shared<std::vector<float>>(std::move(packed))});
                    packed.clear();
                    queued = 0;
                }
                break;
            }
            default:
                return nullptr;
        }
    }
    if (plan->triangles == 0 || static_cast<int8_t>(plan->words.back().words.w0 >> 24) != F3DEX_G_ENDDL) {
        return nullptr;
    }
    plan->tail = std::make_shared<std::vector<float>>(std::move(packed));
    plan->bytes = sizeof(Render96WholePlan) + plan->words.capacity() * sizeof(F3DGfx) +
                  plan->fullBatches.capacity() * sizeof(Render96WholeBatch);
    for (const auto& batch : plan->fullBatches) {
        plan->bytes += sizeof(std::vector<float>) + batch.vertices->capacity() * sizeof(float);
    }
    plan->bytes += sizeof(std::vector<float>) + plan->tail->capacity() * sizeof(float);
    return plan;
}

bool TryRender96WholeLeaf(Interpreter& gfx, F3DGfx*& next) {
    const auto& leaf = sRender96Lazy;
    auto& run = gfx.mAdjacentTriangles;
    const auto& packing = run.packing;
    auto& rsp = *gfx.mRsp;
    const auto address = reinterpret_cast<uintptr_t>(next);
    const bool unshaded = !packing.normalsInShade && sRender96WholeUnshaded && !packing.usedShade &&
                          packing.usedTextures[0] && !packing.usedTextures[1] &&
                          IsRender96SignpostLeaf(leaf.hash) && !gfx.mFbActive && gfx.mRenderingState.mShaderProgram;
    constexpr auto lightingMask = G_LIGHTING | G_LIGHTING_POSITIONAL | G_TEXTURE_GEN;
    const bool plainLighting = (rsp.geometry_mode & lightingMask) == G_LIGHTING;
    // The checked body only loads clean lit vertices and emits triangles.
    // Keep the live uniforms installed by the first stock pair for every draw.
    const bool texgenReplay = sRender96WholeTexgenEnabled && packing.normalsInShade &&
        leaf.firstPairSetTexgenLighting && !gfx.mDirectionalLightingValid &&
        (rsp.geometry_mode & (lightingMask | G_TEXTURE_GEN_LINEAR)) == (G_LIGHTING | G_TEXTURE_GEN);
    const bool lightingSupported = texgenReplay || (plainLighting && (unshaded || gfx.mDirectionalLightingValid));
    if (!run.seeded || !leaf.sealedPayload || !leaf.sealedOwner ||
        !leaf.sealedOwner->CanBorrowRenderVertices() || leaf.pending != 0 || address > leaf.last ||
        address != leaf.next || address != leaf.firstTriangle + sizeof(F3DGfx) ||
        g_exec_stack.cmd_stack.size() != leaf.depth || !gfx.mShaderStack.empty() ||
        (!packing.normalsInShade && !unshaded) || (packing.usedTextures[0] && packing.usedTextures[1]) ||
        !lightingSupported || rsp.lights_changed ||
        !gfx.mMtxCurrentValid || gfx.AdjXForAspectRatio(1.0f) != gfx.mMtxCurrentAspect ||
        gfx.mMtxHistoryCurrent >= Interpreter::MTX_HISTORY_SIZE || gfx.mBatchMtxCount != 1 ||
        gfx.mBatchSlotForHistory[gfx.mMtxHistoryCurrent] != 0 || gfx.mBufVboNumTris != 2 ||
        gfx.mDeferredReplacementUpload || !gfx.mDeferredVertices.empty()) {
        return false;
    }
    const auto history = gfx.mMtxHistoryCurrent;
    const bool textured = packing.usedTextures[0] || packing.usedTextures[1];
    const uint8_t mode = unshaded ? kRender96WholeUnshadedMode : (textured << 1) | packing.useAlpha;
    const size_t stride = Render96WholeStride(mode);
    const size_t count = (leaf.last - address) / sizeof(F3DGfx) + 1;
    if (count < 2 || count > kRender96WholeMaxWords || gfx.mBufVboLen != 6 * stride ||
        gfx.mTransform.y_scale[0] != (gfx.mRapi->GetClipParameters().invertY ? -1.0f : 1.0f) ||
        memcmp(gfx.mTransform.mtx_palette[0], gfx.mMtxHistory[history],
               sizeof(gfx.mTransform.mtx_palette[0])) != 0) {
        return false;
    }
    auto& cached = sRender96WholeCache.entries[leaf.closedIndex];
    if (!cached || !MatchesRender96WholePlan(*cached, next, count, gfx, mode)) {
        auto replacement = BuildRender96WholePlan(next, count, gfx, mode);
        const size_t rest = sRender96WholeCache.bytes - (cached ? cached->bytes : 0);
        if (!replacement || replacement->bytes > kRender96WholeCacheBytes - rest ||
            !MatchesRender96WholePlan(*replacement, next, count, gfx, mode)) {
            return false;
        }
        sRender96WholeCache.bytes = rest + replacement->bytes;
        cached = std::move(replacement);
        ++sRender96WholeBucket.builds;
        sRender96UnshadedWholeBucket.builds += unshaded;
        sRender96TexgenWholeBucket.builds += texgenReplay;
    }
    const auto& plan = *cached;
    const auto queue = [&](const std::shared_ptr<const std::vector<float>>& vertices) {
        if (vertices->empty()) {
            return;
        }
        if (gfx.mBufVboNumTris == 0) {
            gfx.mBatchSlotForHistory[history] = 0;
            gfx.mBatchMtxCount = 1;
            memcpy(gfx.mTransform.mtx_palette[0], gfx.mMtxHistory[history], sizeof(gfx.mTransform.mtx_palette[0]));
        }
        gfx.mDeferredVertices.push_back({gfx.mBufVboLen, vertices, true});
        gfx.mBufVboLen += vertices->size();
        gfx.mBufVboNumTris += vertices->size() / (stride * 3);
    };
    auto* start = reinterpret_cast<F3DGfx*>(leaf.first);
    for (const auto& batch : plan.fullBatches) {
        queue(batch.vertices);
        next = start + batch.endWord;
        sRender96Lazy.next = reinterpret_cast<uintptr_t>(next + 1);
        sRender96Lazy.sealedEnd = batch.sourceEnd;
        sRender96PreparedCapacity = true;
        run.active = run.seeded = true;
        gfx.Flush();
        run.active = run.seeded = false;
        sRender96Lazy.capacityBoundary = sRender96Lazy.next;
    }
    queue(plan.tail);
    ApplyPreparedSlots(plan.exitWrites, plan.exitSlots, rsp.loaded_vertices, history);
    if (plan.loads != 0) {
        sRender96Lazy.borrowedCommand = reinterpret_cast<uintptr_t>(start + plan.lastLoadWord);
        sRender96Lazy.usedSealedSource = true;
    }
    next = reinterpret_cast<F3DGfx*>(leaf.last);
    sRender96Lazy.next = leaf.last;
    sRender96Lazy.sealedEnd = plan.sourceEnd;
    sRender96PreparedCapacity = !plan.fullBatches.empty() && plan.tail->empty();
    run.seeded = gfx.mBufVboNumTris != 0;
    const bool lastWasPair = plan.loads == 0 || plan.lastLoadWord + 2 != plan.firstWord + count - 1;
    run.previous = run.seeded || lastWasPair ? reinterpret_cast<uintptr_t>(next - 1) : 0;
    sRender96Lazy.replayedTexgenBody = texgenReplay;
    ++sRender96WholeBucket.leaves;
    sRender96WholeBucket.fullDraws += plan.fullBatches.size();
    sRender96WholeBucket.tri2 += plan.triangles / 2;
    sRender96WholeBucket.loads += plan.loads;
    if (unshaded) {
        ++sRender96UnshadedWholeBucket.leaves;
        sRender96UnshadedWholeBucket.fullDraws += plan.fullBatches.size();
        sRender96UnshadedWholeBucket.tri2 += plan.triangles / 2;
        sRender96UnshadedWholeBucket.loads += plan.loads;
    } else if (texgenReplay) {
        ++sRender96TexgenWholeBucket.leaves;
        sRender96TexgenWholeBucket.fullDraws += plan.fullBatches.size();
        sRender96TexgenWholeBucket.tri2 += plan.triangles / 2;
        sRender96TexgenWholeBucket.loads += plan.loads;
    }
    return true;
}
} // namespace
