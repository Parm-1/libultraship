#pragma once

#include "ship/resource/Resource.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

union Vtx;

namespace Fast {
class Vertex final : public Ship::Resource<Vtx> {
  public:
    using Resource::Resource;

    Vertex();

    using RenderPayload = std::shared_ptr<const std::vector<Vtx>>;
    RenderPayload BorrowRenderVertices();
    bool CanBorrowRenderVertices() const {
        return !mWritableExposed.load(std::memory_order_acquire);
    }

    Vtx* GetPointer() override;
    size_t GetPointerSize() override;

  private:
    friend class ResourceFactoryBinaryVertexV0;
    friend class ResourceFactoryXMLVertexV0;

    // Factories populate the vector before publication. Once a raw pointer
    // has been exposed, the vector never changes size or backing allocation.
    std::vector<Vtx> VertexList;
    std::mutex mPayloadMutex;
    RenderPayload mRenderPayload;
    std::atomic<bool> mWritableExposed{false};
};
} // namespace Fast
