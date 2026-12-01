# Engine-to-renderer contract

Reference for the console renderers (GXM on Vita, RSX on PS3). Read from the upstream
Vulkan backend at `808f638`; line numbers are in `src/ecstasy/ecstasye.cpp` (E) and
`indep/inc/Ecstasy.hpp` (H) and will drift as the code is split.

## Frame and lifecycle

- The engine fills an `EcstasyFrame`. `Commands()` (H:792-842) is a list of
  `EcstasyDrawCommand` in final draw order; alpha sorting is already done on the CPU
  (`AttachAlphaPolys`, E:2214-2288).
- The device records and submits, then calls `frame.MarkSubmitted()` and
  `frame.Complete()` itself (E:12660, E:12666). After that the frame's geometry and
  texture bytes must not be read again: the device copies what it needs.

## Draw kinds and geometry

`EcstasyDrawKind` (H:779): FlailerPolygon, SolidStrip, WorldPolygon, RenderTargetPolygon,
ParticleGroup, MirrorOverlayPolygon, WorldStrip, RenderTargetStrip, SolidReflectionStrip,
ScreenFilterPolygon, SolidSpecularStrip, ScreenPolygon, FogPass, FocusMaskPass,
DepthOfFieldPass, BlackAndWhitePass, DestinationFilterPass.

- Polygons: 4 vertices (pos float4, uvq float3, colour RGBA u32). Triangles 0,1,3 / 1,3,2 (E:11441).
- World strips: up to 130 vertices. Solid strips (`EditorMarkerSolidGeometry::Strip`,
  H:642-673): up to 48 vertices, normals, RGB555 colours, `drawDisableMask`.
  Strips become triangle lists with alternating winding (E:11433-11435).
- Particles: clip-space quads TL,TR,BL,BR, triangles 0,1,2 / 1,3,2 (E:11420).
- No index buffer comes from the engine; Vulkan builds u32 indices. Consoles use u16
  per batch.

## Per-draw state

- `rasterState[0]`: PS2 GS ALPHA (A-B)*C+D selectors; A/B/D 0=Cs 1=Cd 2=0, C 0=As 1=Ad 2=FIX.
  `rasterState[1]` low byte = FIX/128, bit 0x01000000 = coordinates scaled from 640x480.
  `rasterState[2]&255` = UI layer. Fixed-function mapping: E:10628-10666; alpha written ONE/ZERO.
- World/strip/particle draws take the blend from texture descriptor byte 0x76, FIX from 0x77.
- Alpha test: 1 = discard a==0; 2 = discard a <= 48/128 (E:4110-4113).
- Depth: reversed, compare LESS_OR_EQUAL, no culling; per-draw depth range
  (`ecstasyNativeDepthRange`, E:1903-1921); UI layers at fixed depths (E:11268-11284).
- `drawFlags`: 0x80 lit RGB, 0x40 specular alpha, 0x100 env reflection, 4 material alpha.
- Texture descriptor bytes: 0x24/0x26 size, 0x48/0x49 log2 size, 0x4a PSM, 0x4b CLUT PSM,
  0x4c repeat bits, 0x4e TFX 0..3, 0x4f alpha-test context, 0x50 Z write, 0x6e mips-1,
  0x6f/0x70 mag/min filter, 0x71 L, 0x72 K, 0x75 projection selector, 0x79-0x84 UV scroll.

## Render targets

- 0-6: sub-rectangles of the display image (all map to target 0). 7: rear-view mirror,
  256x64 logical. 8-13: 64x64 environment cube faces. 14: 256x256 mapped environment image,
  kept between frames. Sizes double with reflections=2.
- History copies exist only for 0 (motion blur, `DisplayBlendPrevious`) and 14, made only
  when a draw samples the previous frame.
- Fog/focus (TFX 5/6) read the depth buffer through a 256-entry palette; B&W (TFX 9) and
  destination filter (TFX 10) read a copy of current colour; DoF (TFX 7/8) uses a half-size
  blur; `TransferZBufferRect` reads a depth rectangle back to the CPU (sun occlusion).
- PC-only, not needed on consoles: SMAA, FXAA, MSAA, colour correction (TFX 11),
  anisotropic/trilinear filtering, sharp scaling, letterbox blit.

## Textures

- Engine provides raw pixels + CLUT: PSM 0/1 (32-bit), 0x13 PSMT8, 0x14 PSMT4, RGBA32 CLUT
  (PSMT8 CLUT swizzle unless `nativeLinearPalette`).
- Vulkan decodes to RGBA8 per authored mip (`DecodeTextureMipRgba`, E:3592-3710); alpha kept
  raw (0x80 = 1.0), the shader scales by 255/128. Vertex colours are divided by 128.
- Cache key `{TextureInfo*, repeatedPadding}`; re-upload when descriptor or bytes change
  (movies, CLUT changes, animated textures), E:8557-8578, E:10763-10775.
- Consoles: keep 8-bit and 4-bit paletted textures paletted on the GPU (GXM and RSX both
  support palette lookups) instead of expanding to RGBA8 - this is the main video-memory saving.

## Shading

- Vulkan vertex shader does 3-light diffuse, specular (1025-entry response table),
  RGB555x128 quantisation and sphere-map env UVs (E:3797-3924). The same maths exists on the
  CPU (`EcstasyLitVertexColor`, `EcstasyReflectVertex`, H:846-855); consoles can start there.
- Fragment shader: projected-Q LOD with L/K, TFX 0-3 (modulate, decal, highlight,
  highlight2), alpha tests, clamp-top-left, special functions 5-10.

## First GXM backend scope

- Menus: target 0, polygon/screen/render-target-strip kinds, texture decode, TFX 0-3, GS blend
  reduction, alpha tests, UI layer depths and placement, Select Car solid strips with lighting
  and the showcase env blend, movie re-uploads.
- Races add: world/solid strips, particles, targets 7-14 with history 14, fog palette pass,
  depth readback for the sun, motion-blur history, B&W/filter feedback, projection selectors,
  UV scroll, mip L/K.
- Deferred: DoF and all PC-only enhancements.

## Shared code to extract from the Vulkan device

Texture decode and validation, the Gather step (state from descriptor bytes, viewport/scissor,
depth range, triangulation, E:10841-11478), batching (E:8642-8674), fog depth planning
(E:8682), shading-record packing (E:7879-8013), target dependency order (E:12572-12585),
depth-palette conversion (E:9157).
