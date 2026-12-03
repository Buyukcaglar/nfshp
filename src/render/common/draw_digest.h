/* Draw-command digests (run 88): what the draw list builder reads through a solid strip
 * command's pointers (the command, its strip, its textures' authored records), gathered into
 * one flat record a command by a host that can do it beside the builder: the PS3's SPUs
 * (src/host/ps3/spu/digest_spu.c). The builder (draw_list.cpp) then builds a resident strip's
 * batch from the record alone, with the results it computes from the objects themselves; any
 * command without a usable record it builds as before.
 *
 * Shared by the builder (C++), the PS3 host and the SPU program (C). Both PS3 sides are
 * big-endian with the same alignment rules; the game's pointers (8 bytes on the PPU) hold
 * 32-bit effective addresses, which is what the records and the job keep. */
#ifndef HP2_RENDER_DRAW_DIGEST_H
#define HP2_RENDER_DRAW_DIGEST_H

#include <stdint.h>

#define HP2_DRAW_DIGEST_CHUNK 32 /* commands a chunk, in draw order */

/* One command (a draw-order position). state 0: not gathered, the builder reads the command.
 * state 1: a solid strip, the fields below. state 2: any other packed kind: `extra` is where,
 * in the job's extras, a block holds a copy of the command, of bytes 0x4e..0x79 of its
 * texture's authored record and the texture's two flags (HP2_DRAW_DIGEST_WIRE bytes), and of
 * the polygon, particle quads or world strip vertices it draws; the copy's pointer to those
 * points into the block (for the two vector kinds: at a begin/end/capacity triple in it). */
#define HP2_DRAW_DIGEST_WIRE_FIRST 0x4e
#define HP2_DRAW_DIGEST_WIRE_BYTES 44   /* then requiresDepthSort, drawFlag4Enabled, 2 spare */
#define HP2_DRAW_DIGEST_WIRE 48
typedef struct Hp2DrawDigest {
    uint8_t state;
    uint8_t kind;                  /* EcstasyDrawKind */
    uint8_t sampledPreviousFrame, showcaseEnvironmentBlend, overlay, depthSorted, zWriteEnabled;
    uint8_t transform;             /* index into the chunk's matrices */
    uint32_t nativeRenderEggState;
    uint32_t strip, texture, orderingTexture, lightMaterial, lightContext, target, sampledTarget;
    float depthProjection[4];      /* clipToScreen 10, 11, 14, 15 */
    uint32_t rasterState[2];
    float alphaScale, textureQScale;
    uint32_t drawFlags;
    /* The strip. */
    uint16_t positions, normals, textureCoordinates, colors, triangleOrder; /* element counts */
    int16_t autoK;
    uint32_t topologyCount;
    uint8_t topologyMaskMatches;   /* nativeTopologyMask == drawDisableMask */
    /* The texture (zero when the command samples a render target). */
    uint8_t requiresDepthSort, drawFlag4Enabled;
    int8_t scrollMode;             /* byte 0x79 of the ordering texture's record, else the texture's */
    uint64_t revision;             /* nativeVertexRevision */
    uint64_t residencyRevision;
    uint32_t residencyGeneration, residencyIndexOffset, residencyIndexCount;
    uint32_t scrollRecord;         /* that record */
    uint8_t wire4e, wire4f, wire50, wire70, wire71, wire72, wire73, wire76, wire77;
    uint8_t pad[3];
    uint32_t extra;                /* state 2: the block's byte offset in the extras */
} Hp2DrawDigest;

/* One chunk; written last, after the chunk's records and matrices are in memory. */
typedef struct Hp2DrawDigestChunk {
    uint32_t done;                 /* the job's generation when complete */
    uint32_t error;                /* nonzero: no record of the chunk is usable */
    uint32_t matrixBase;           /* the chunk's matrices: matrices[matrixBase + record.transform] */
    uint32_t matrixCount;
} Hp2DrawDigestChunk;

/* Where the fields are in the game's objects (offsetof values, filled in by the host). */
typedef struct Hp2DrawDigestLayout {
    uint32_t commandSize, stripSize, textureSize;
    uint32_t solidKinds[3];
    uint16_t kind, kindSize, nativeRenderEggState, strip, texture, orderingTexture, lightMaterial, lightContext,
        target, sampledTarget, sampledPreviousFrame, showcaseEnvironmentBlend, overlay, localToClip, clipToScreen,
        rasterState, alphaScale, textureQScale, drawFlags, depthSorted, zWriteEnabled;
    uint16_t positions, normals, textureCoordinates, colors, triangleOrder, topologyCount, topologyMask,
        drawDisableMask, revision, residencyRevision, residencyGeneration, residencyIndexOffset,
        residencyIndexCount, autoK;
    uint16_t descriptor, requiresDepthSort, drawFlag4Enabled;
    uint16_t authoredRecord;       /* in the descriptor */
    uint16_t pointerSize;          /* of the game's pointers and size_t: 4 or 8 (big-endian) */
    uint16_t polygon, particleGroup, worldStrip;  /* in the command */
    uint16_t polygonSize, stripVertexSize;        /* FlailerPoly, FlailerPolyVertex */
    uint16_t pad[1];
    uint32_t polygonKinds[6], particleKind, stripKinds[2];
} Hp2DrawDigestLayout;

/* One job: the frame's commands in draw order. */
typedef struct Hp2DrawDigestJob {
    Hp2DrawDigestLayout layout;
    uint32_t commands;             /* EcstasyDrawCommand[] */
    uint32_t order;                /* uint32_t[count] indices into it in draw order, or 0: in order */
    uint32_t count;
    uint32_t chunkCount;
    uint32_t splitChunk;           /* chunks are taken alternately from 0 and from here upwards */
    uint32_t records;              /* Hp2DrawDigest[count] */
    uint32_t chunks;               /* Hp2DrawDigestChunk[chunkCount] */
    uint32_t matrices;             /* float[matrixCapacity][16] */
    uint32_t matrixCapacity;
    uint32_t generation;
    uint32_t extras;               /* state 2 blocks, taken in 16-byte units */
    uint32_t extraCapacity;        /* bytes */
} __attribute__((aligned(128))) Hp2DrawDigestJob;

#ifdef __cplusplus
#include <atomic>
#include <cstddef>

namespace hp2 {
struct EcstasyDrawCommand;
namespace render {

struct DrawDigestView {
    const Hp2DrawDigest* records{};
    const volatile Hp2DrawDigestChunk* chunks{};
    const float (*matrices)[16]{};
    const std::uint8_t* extras{};
    std::uint32_t chunkCount{};
    std::uint32_t generation{};
};
// Starts gathering `count` commands (`order`: their indices in draw order, or null); the caller
// reads a chunk's records once its `done` equals the view's generation. splitAt: the position
// the second builder thread starts at. False: nothing was started.
using DrawDigestBegin = bool (*)(const EcstasyDrawCommand* commands, const std::uint32_t* order, std::size_t count,
    std::size_t splitAt, DrawDigestView& view);
// Waits until the host no longer reads the commands or writes the view (every Begin is ended).
using DrawDigestEnd = void (*)();
inline std::atomic<DrawDigestBegin> drawDigestBegin{nullptr};
inline std::atomic<DrawDigestEnd> drawDigestEnd{nullptr};

} // namespace render
} // namespace hp2
#endif

#endif
