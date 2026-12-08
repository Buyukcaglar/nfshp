#pragma once

namespace hp2 {

// Resources that a submitted frame may still borrow (models, strips, textures, Flailer screens)
// are retired only once the renderer has let the frame go. A runtime whose host retires frames
// after SubmitFrame returns (Host::SubmitRetiresLater) installs its settle step here; the
// resource owners call SettleBorrowedResources before they retire anything. Game thread only.
inline void (*frameRetireBarrier)(void*) = nullptr;
inline void* frameRetireBarrierContext = nullptr;
inline void SettleBorrowedResources()
{
    if (frameRetireBarrier) frameRetireBarrier(frameRetireBarrierContext);
}

} // namespace hp2
