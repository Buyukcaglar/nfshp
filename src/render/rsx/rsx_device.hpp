// PS3 RSX renderer: draws the engine's EcstasyFrame through PSL1GHT's librsx (GCM).
//
// The frame is turned into a plain draw list by render::DrawListBuilder (shared with the
// Vita GXM renderer), then drawn with one pass-through vertex program and one fragment
// program that implements the PS2 texture functions and alpha tests. Both programs are
// compiled at build time by cgcomp (src/render/rsx/shaders). Textures are decoded to
// A8R8G8B8 in RSX local memory and cached across frames; geometry is written to RSX
// local memory each frame. See docs/RENDERER_CONTRACT.md for what is not drawn yet.
#ifndef NFSHP2_RENDER_RSX_DEVICE_HPP
#define NFSHP2_RENDER_RSX_DEVICE_HPP

#include <atomic>
#include <memory>

namespace hp2 {
class EcstasyFrame;

namespace render {
namespace rsx {

using LogFunction = void (*)(const char* event, const char* detail);

// The renderer's test switches (docs/DEBUG_CONTROLS.md). Read at start-up, then every 300 frames
// while debugFilePresent holds: the host looks for the file off the render thread and sets it.
constexpr const char* kDebugFile = "/dev_hdd0/game/NFHP30001/USRDIR/rsx_debug.txt";
extern std::atomic<bool> debugFilePresent;

class RsxDevice {
public:
    // Returns null (after logging why) when the RSX or video output cannot be set up;
    // the host then keeps running without a picture.
    static std::unique_ptr<RsxDevice> Create(LogFunction log);
    ~RsxDevice();
    RsxDevice(const RsxDevice&) = delete;
    RsxDevice& operator=(const RsxDevice&) = delete;

    // Draws and presents one frame. Retires the frame (MarkSubmitted + Complete) once its
    // geometry and textures are in RSX memory. Paced by the vsync flip.
    void Render(EcstasyFrame& frame);

    // Writes the next presented frame to a 24-bit BMP at path (read back from RSX memory
    // once the GPU is idle). For remote checks: webMAN can only capture the XMB. flags are
    // rsx_debug.txt-style switches applied to that one frame only (empty: none).
    void RequestScreenshot(const char* path, const char* flags = "");

    // A black frame, for screens the game does not draw (the host's start-up message dialog,
    // which the system draws over the application's flipped frames). Paced by the flip queue.
    void PresentBlank();

    // The picture's size in square pixels, for the engine. The whole output, or with SetFourThree
    // a 4:3 picture: in the 480 and 576 modes, which a 4:3 TV shows over its whole screen, the
    // whole output too (its pixels are not square); in the 16:9 modes the middle of it.
    unsigned Width() const noexcept;
    unsigned Height() const noexcept;
    void SetFourThree(bool on) noexcept; // from the next frame on; game thread
    // rsx_debug.txt M (A/B tests): frames are sealed in draw order instead of being read
    // through EcstasyFrame::DrawOrder. Safe to call from the game thread.
    bool MaterializesDrawOrder() const noexcept;

    struct Impl;

private:
    explicit RsxDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace rsx
} // namespace render
} // namespace hp2

#endif
