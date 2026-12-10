#include "fast/resource/type/Vertex.h"
#include "libultraship/libultra/gbi.h"
#include <utility>

namespace Fast {
Vertex::Vertex() : Resource(std::shared_ptr<Ship::ResourceInitData>()) {
}

Vertex::RenderPayload Vertex::BorrowRenderVertices() {
    const std::lock_guard lock(mPayloadMutex);
    if (!CanBorrowRenderVertices()) {
        return {};
    }
    if (!mRenderPayload) {
        mRenderPayload = std::make_shared<const std::vector<Vtx>>(std::move(VertexList));
    }
    return mRenderPayload;
}

Vtx* Vertex::GetPointer() {
    if (CanBorrowRenderVertices()) {
        const std::lock_guard lock(mPayloadMutex);
        if (CanBorrowRenderVertices()) {
            if (mRenderPayload) {
                // Previous render leases retain their original immutable data.
                VertexList = *mRenderPayload;
                mRenderPayload.reset();
            }
            mWritableExposed.store(true, std::memory_order_release);
        }
    }
    return VertexList.data();
}

size_t Vertex::GetPointerSize() {
    if (CanBorrowRenderVertices()) {
        const std::lock_guard lock(mPayloadMutex);
        if (mRenderPayload) {
            return mRenderPayload->size() * sizeof(Vtx);
        }
        return VertexList.size() * sizeof(Vtx);
    }
    return VertexList.size() * sizeof(Vtx);
}
} // namespace Fast
