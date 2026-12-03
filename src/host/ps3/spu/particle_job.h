/* Particle projection on the SPUs (runs 86-87): the layout the PPU host
 * (src/host/ps3/ps3_spu_particles.cpp) and the SPU program (particle_spu.c) share.
 *
 * The SPU threads sleep on the control line (one 128-byte lock line) and wake when the PPU
 * changes it. The PPU copies the view's particles, group after group in list order, into one
 * flat array and cuts each group into chunks of up to 32 particles; the SPUs take chunks from
 * the control line's counter, project each chunk's particles as RenderWorldParticles does
 * (src/acidfxe.cpp), and write the chunk's quads and their depth terms at the chunk's own
 * slots (one slot a particle, drawn quads packed at the chunk's start) and the chunk's counts
 * into its result. The PPU sums each group's depth terms in list order, as projectGroup does.
 *
 * Exactness: the SPU's single-precision arithmetic rounds towards zero and has no denormals,
 * so every float operation runs in double precision and is rounded back to single (round to
 * nearest): for +, -, * and / that is the IEEE single result (53 >= 2 * 24 + 2 bits). */
#ifndef HP2_PS3_SPU_PARTICLE_JOB_H
#define HP2_PS3_SPU_PARTICLE_JOB_H

#include <stdint.h>

#define HP2_SPU_PARTICLE_MAX_THREADS 6
#define HP2_SPU_PARTICLE_CHUNK 32      /* particles a chunk; a multiple of 4 */
#define HP2_SPU_PARTICLE_GROUP_ALIGN 4 /* a group starts at a slot that is a multiple of this */

typedef struct Hp2SpuParticleControl {
    uint32_t generation;     /* the PPU adds one per job */
    uint32_t nextChunk;      /* the next chunk to take (SPU atomic) */
    uint32_t chunkCount;
    uint32_t done;           /* SPUs finished with this generation (SPU atomic) */
    uint64_t viewEa;         /* Hp2SpuParticleView */
    uint64_t groupsEa;       /* Hp2SpuParticleGroup[] */
    uint64_t chunksEa;       /* Hp2SpuParticleChunk[chunkCount] */
    uint64_t resultsEa;      /* Hp2SpuParticleChunkResult[chunkCount] */
    uint64_t particlesEa;    /* Hp2SpuParticleRecord[slots] */
    uint64_t quadsEa;        /* Hp2SpuParticleQuad[slots] */
    uint64_t depthsEa;       /* float[slots]: floatOfTruncatedInt32(camera z) of each drawn quad */
    uint32_t quit;
    uint32_t threads;
    uint32_t job;            /* 0: particles; 1: draw digests (digestEa, see digest_spu.c);
                              * 2: the particle step (digestEa: Hp2SpuStepJob; matrixNext counts
                              * the SPUs that could not do it exactly) */
    uint32_t matrixNext;     /* draw digests: the next free matrix (SPU atomic) */
    uint64_t digestEa;       /* Hp2DrawDigestJob */
    uint32_t extraNext;      /* draw digests: the next free 16 bytes of the extras (SPU atomic) */
    uint8_t pad[128 - 100];
} __attribute__((aligned(128))) Hp2SpuParticleControl;

typedef struct Hp2SpuParticleView {
    float worldToClip[16];
    float worldToView[16];
    float pixelScale;
    float projection0, projection5, projection11, projection15;
    float depth0, depth1;
    uint32_t keepOffCenter;
} __attribute__((aligned(128))) Hp2SpuParticleView;

typedef struct Hp2SpuParticleGroup {
    float inverseLifetime;
    float maximum;           /* pixel cap, already scaled */
    float interestDistance;
    float du, dv;
    uint32_t widthPower, heightPower;
    uint32_t pad;
    float sizeCurve[16];
    float colorCurve[16];
} __attribute__((aligned(16))) Hp2SpuParticleGroup;

/* One particle, copied from WorldParticle by the PPU (20 bytes: four are 80, 16-byte aligned). */
typedef struct Hp2SpuParticleRecord {
    float position[3];
    int16_t remainingTicks;
    uint16_t rotation;
    uint8_t atlasFrame;
    uint8_t pad[3];
} Hp2SpuParticleRecord;

/* The particle step (run 107): advanceParticleGrouped (src/acidfxe.cpp) for the live particles
 * the engine gathered, 64 records a chunk, each SPU writing its chunks' records back in place.
 * A group's constants are the engine's ParticleGroupConstants. */
#define HP2_SPU_STEP_CHUNK 64
typedef struct Hp2SpuStepRecord {
    float position[3];
    int16_t remainingTicks;
    uint16_t speed;
    int8_t direction[3];
    uint8_t atlasFrame;
    uint8_t carMotionScale;
    uint8_t pad;
    uint16_t group;          /* never decreasing along the records */
    uint32_t pad2[2];
} Hp2SpuStepRecord;          /* 32 bytes */

typedef struct Hp2SpuStepGroup {
    uint32_t animated;
    int32_t period;          /* not 0 when animated */
    uint32_t cellMask;
    uint32_t follows;
    float drag, gravity;
    float follow[3];
    uint32_t pad[3];
} Hp2SpuStepGroup;           /* 48 bytes */

typedef struct Hp2SpuStepJob {
    uint64_t recordsEa;      /* Hp2SpuStepRecord[count], 16-byte aligned */
    uint64_t groupsEa;       /* Hp2SpuStepGroup[], 16-byte aligned */
    uint32_t count;
    float elapsed;
    int32_t ticks;
    /* The step's constants as the PPU's compiler rounds them (0.0078125f,
     * 0.007874015718698502f, 0.003921568859368563f). */
    float speedScale, directionScale, influenceScale;
    uint8_t pad[128 - 40];
} __attribute__((aligned(128))) Hp2SpuStepJob;

typedef struct Hp2SpuParticleChunk {
    uint32_t start;          /* first slot; a multiple of HP2_SPU_PARTICLE_GROUP_ALIGN */
    uint32_t count;          /* 1..HP2_SPU_PARTICLE_CHUNK */
    uint32_t group;
    uint32_t pad;
} __attribute__((aligned(16))) Hp2SpuParticleChunk;

typedef struct Hp2SpuParticleChunkResult {
    uint16_t drawn, centerClipped, sizeClipped, distanceClipped;
    uint32_t error;          /* nonzero: the PPU projects this view itself */
    uint32_t pad;
} __attribute__((aligned(16))) Hp2SpuParticleChunkResult;

/* EcstasyParticleQuad's layout (72 bytes). */
typedef struct Hp2SpuParticleQuad {
    float clipXY[4][2];
    float uv[4][2];
    float depth;
    uint32_t color;
} Hp2SpuParticleQuad;

#endif
