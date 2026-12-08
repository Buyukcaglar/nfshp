// PS Vita GXM renderer: draws the engine's EcstasyFrame at 960x544.
//
// The frame is turned into a plain draw list by render::DrawListBuilder (shared with
// the PS3 renderer), then drawn with one pass-through vertex program and one fragment
// program that implements the PS2 texture functions and alpha tests. Shaders are Cg,
// compiled once by the console's own runtime compiler (libshacccg.suprx) and cached
// as .gxp files; builds that bundle those files need no compiler. See
// docs/RENDERER_CONTRACT.md for what is and is not drawn yet.
#ifndef NFSHP2_RENDER_GXM_DEVICE_HPP
#define NFSHP2_RENDER_GXM_DEVICE_HPP

#include <memory>

namespace hp2 {
class EcstasyFrame;

namespace render {
namespace gxm {

using LogFunction = void (*)(const char* event, const char* detail);

class GxmDevice {
public:
    // Returns null (after logging why) when GXM or the shaders are unavailable;
    // the host then keeps running without a picture.
    // residentStrips: solid strips are uploaded once and transformed and lit by a vertex
    // program (the PS3's path); false keeps every strip on the CPU path (an A/B).
    // threaded: the GXM commands of a frame are built on a render thread after the frame is
    // retired, overlapping the game's next frame (the PS3's design); false renders serially.
    static std::unique_ptr<GxmDevice> Create(LogFunction log, bool residentStrips = true, bool threaded = true);
    ~GxmDevice();
    GxmDevice(const GxmDevice&) = delete;
    GxmDevice& operator=(const GxmDevice&) = delete;

    // Draws and presents one frame. Returns once the frame is retired (MarkSubmitted +
    // Complete: its geometry and textures copied to GPU memory); with the render thread the
    // rest of the frame's GPU work is queued while the caller goes on. Paced to vblank.
    void Render(EcstasyFrame& frame);

    // Deferred retirement (overlap): Render hands the frame to the render thread and returns at
    // once; the caller must call WaitRetired before it touches the frame or anything the
    // frame's commands borrow. check: the borrowed objects are digested at the hand-off and
    // again at retirement, and every kind that changed in between is counted (gxm.overlap).
    void SetDeferredRetirement(bool deferred, bool check);
    bool DeferredRetirement() const noexcept;
    void WaitRetired();

    struct Impl;

private:
    explicit GxmDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace gxm
} // namespace render
} // namespace hp2

#endif
