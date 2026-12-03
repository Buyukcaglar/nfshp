/* SPU program: particle projection (runs 86-87). The layout and the protocol are in particle_job.h;
 * the arithmetic is RenderWorldParticles' projectGroup (src/acidfxe.cpp), operation for
 * operation and in the same order, each float operation done in double precision and rounded
 * to single, which gives the PPU's IEEE results bit for bit. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <stdint.h>
#include <string.h>

#include "particle_job.h"
#include "spu_shared.h"

void spu_thread_exit(int status);

static Hp2SpuParticleControl control __attribute__((aligned(128)));
static Hp2SpuParticleControl atomicLine __attribute__((aligned(128)));
static Hp2SpuParticleView view __attribute__((aligned(128)));
static Hp2SpuParticleGroup group __attribute__((aligned(128)));
static Hp2SpuParticleChunk chunk __attribute__((aligned(128)));
static Hp2SpuParticleRecord records[HP2_SPU_PARTICLE_CHUNK] __attribute__((aligned(128)));
/* Two output sets: one chunk's puts stay in flight while the next chunk is projected. */
static Hp2SpuParticleQuad quadBuffer[2][HP2_SPU_PARTICLE_CHUNK] __attribute__((aligned(128)));
static float depthBuffer[2][HP2_SPU_PARTICLE_CHUNK] __attribute__((aligned(128)));
static Hp2SpuParticleChunkResult resultBuffer[2] __attribute__((aligned(128)));

enum { kTagOutput0 = 1, kTagOutput1 = 2, kTagMisc = 5 };

static uint32_t nonFinite; /* a rounded result had the all-ones exponent */
static uint32_t tiny;      /* a rounded result below the normal floats (the SPU has no denormals) */

/* A float constant from its IEEE bits: spu-gcc rounds decimal float constants towards zero
 * (SPU single precision), the PPU's compiler to nearest. */
static inline float K(uint32_t bits)
{
    union { uint32_t u; float f; } value = {bits};
    return value.f;
}

/* The single-precision result of a double-precision value (frds, round to nearest). */
static inline float Round(double value)
{
    const float rounded = (float)value;
    union { float f; uint32_t u; } bits = {rounded};
    nonFinite |= (bits.u & 0x7F800000u) == 0x7F800000u;
    if (__builtin_expect((bits.u & 0x7F800000u) == 0, 0) && value != 0.0) tiny = 1;
    return rounded;
}
static inline float Add(float a, float b) { return Round((double)a + (double)b); }
static inline float Sub(float a, float b) { return Round((double)a - (double)b); }
static inline float Mul(float a, float b) { return Round((double)a * (double)b); }
static inline float Div(float a, float b) { return Round((double)a / (double)b); }
static inline int Greater(float a, float b) { return (double)a > (double)b; }
static inline float Abs(float value)
{
    union { float f; uint32_t u; } bits = {value};
    bits.u &= 0x7FFFFFFFu;
    return bits.f;
}
static inline float Negate(float value)
{
    union { float f; uint32_t u; } bits = {value};
    bits.u ^= 0x80000000u;
    return bits.f;
}

/* floorExact (acidfxe.cpp): floor for |value| < 2^23, the value itself otherwise and for zero. */
static inline float FloorExact(float value)
{
    if (!((double)Abs(value) < 8388608.0) || (double)value == 0.0) return value;
    const float truncated = (float)(int32_t)value; /* exact below 2^23 */
    return Greater(truncated, value) ? Sub(truncated, 1.0f) : truncated;
}
static inline float TruncExact(float value)
{
    return (double)value < 0.0 ? Negate(FloorExact(Negate(value))) : FloorExact(value);
}
/* convertFloatToInt32 (bMath.hpp); the inputs here are never NaN (nonFinite catches those). */
static inline int32_t ConvertFloatToInt32(float value)
{
    if ((double)value >= 2147483648.0) return INT32_MAX;
    if ((double)value < -2147483648.0) return INT32_MIN;
    return (int32_t)value;
}
static inline float FloatOfTruncatedInt32(float value)
{
    if ((double)Abs(value) < 2147483648.0) return Add(TruncExact(value), 0.0f);
    return (float)ConvertFloatToInt32(value); /* +-2^31, exact */
}

/* motionSineRadians (src/ecstasy/emathe.cpp). */
static float SineRadians(float radians)
{
    const float period = K(0x40c90fdbu);
    while (Greater(radians, period)) radians = Add(radians, Negate(period));
    while ((double)radians < 0.0) radians = Add(radians, period);
    float sign = 1.0f;
    if ((double)K(0x40490fdbu) <= (double)radians) {
        radians = Add(radians, Negate(K(0x40490fdbu)));
        sign = -1.0f;
    }
    if ((double)K(0x3fc90fdbu) <= (double)radians) radians = Add(K(0x40490fdbu), Negate(radians));
    const float squared = Mul(radians, radians);
    const float cubed = Mul(radians, squared);
    const float fifth = Mul(cubed, squared);
    const float seventh = Mul(fifth, squared);
    const float ninth = Mul(seventh, squared);
    const float cubicTerm = Mul(cubed, K(0xbe2aaaa4u));
    const float fifthTerm = Mul(fifth, K(0x3c08873eu));
    const float seventhTerm = Mul(seventh, K(0xb94fb21fu));
    const float ninthTerm = Mul(ninth, K(0x362e9c14u));
    float value = Add(radians, cubicTerm);
    value = Add(value, fifthTerm);
    value = Add(value, seventhTerm);
    value = Add(value, ninthTerm);
    return Mul(value, sign);
}

/* worldParticleHermiteEvaluate (acidfxe.cpp), lanes [0, lanes). */
static inline void Hermite(float* output, const float* coefficients, float parameter, int lanes)
{
    const float square = Mul(parameter, parameter);
    const float cube = Mul(square, parameter);
    for (int lane = 0; lane < lanes; ++lane) {
        const float first = Mul(coefficients[lane], cube);
        const float second = Mul(coefficients[4 + lane], square);
        const float third = Mul(coefficients[8 + lane], parameter);
        output[lane] = Add(Add(Add(first, second), third), coefficients[12 + lane]);
    }
}

/* vectorMatrixTransform (bware/src/bMatrix.cpp), one row, w = 1. */
static inline float Row(const float* matrix, int row, const float* point)
{
    return Add(Add(Add(Mul(matrix[row], point[0]), Mul(matrix[row + 4], point[1])),
                   Mul(matrix[row + 8], point[2])), Mul(matrix[row + 12], 1.0f));
}

/* ---- The particle step (job 2; particle_job.h) ---- */
static Hp2SpuStepJob stepJob __attribute__((aligned(128)));
static Hp2SpuStepRecord stepRecords[HP2_SPU_STEP_CHUNK] __attribute__((aligned(128)));
static Hp2SpuStepGroup stepGroups[HP2_SPU_STEP_CHUNK] __attribute__((aligned(128)));

/* A float the SPU's conversions would read as zero. */
static inline void Input(float value)
{
    union { float f; uint32_t u; } bits = {value};
    if ((bits.u & 0x7F800000u) == 0 && (bits.u & 0x007FFFFFu) != 0) tiny = 1;
    nonFinite |= (bits.u & 0x7F800000u) == 0x7F800000u;
}

/* sqrtf, correctly rounded, for a finite value >= 0: an estimate, then the neighbouring float
 * whose rounding interval holds the root (the squares of the interval's ends are exact in
 * double precision: 25 bits each). */
static inline float Sqrt(float value)
{
    const double d = (double)value;
    if (!(d > 0.0)) {
        if (d < 0.0) nonFinite = 1;
        return value;
    }
    double y = (double)spu_extract(spu_rsqrte(spu_promote(value, 0)), 0);
    y = y * (1.5 - 0.5 * d * y * y);
    y = y * (1.5 - 0.5 * d * y * y);
    union { float f; uint32_t u; } root, other;
    root.f = (float)(d * y);
    for (int step = 0; step < 8; ++step) {
        other.u = root.u - 1u;
        const double low = ((double)other.f + (double)root.f) * 0.5;
        if (d < low * low) { root = other; continue; }
        other.u = root.u + 1u;
        const double high = ((double)root.f + (double)other.f) * 0.5;
        if (d > high * high) { root = other; continue; }
        return Round((double)root.f);
    }
    nonFinite = 1; /* no fixed point: give the step back */
    return root.f;
}

/* dragAcceleration (acidfxe.cpp). */
static inline float Drag(float velocity, float drag)
{
    const float square = Mul(velocity, velocity);
    const float signedDrag = Mul((double)velocity < 0.0 ? 1.0f : -1.0f, drag);
    return Mul(signedDrag, square);
}

/* advanceParticleGrouped (acidfxe.cpp), operation for operation. */
static inline void StepRecord(Hp2SpuStepRecord* particle, const Hp2SpuStepGroup* constants)
{
    const float elapsed = stepJob.elapsed;
    const int32_t previousTicks = particle->remainingTicks;
    const int32_t remainingTicks = previousTicks - stepJob.ticks;
    if (constants->animated) {
        const int32_t frames = previousTicks / constants->period - remainingTicks / constants->period;
        particle->atlasFrame = (uint8_t)(((uint32_t)particle->atlasFrame + (uint32_t)frames) & constants->cellMask);
    }
    Input(particle->position[0]);
    Input(particle->position[1]);
    Input(particle->position[2]);
    const uint32_t speedBits = particle->speed;
    const float speedValue = Add((float)(int32_t)((speedBits >> 8) * 256u), (float)(int32_t)(speedBits & 255u));
    const float magnitude = Mul(speedValue, stepJob.speedScale);
    const float directionScale = Mul(magnitude, stepJob.directionScale);
    const float oldX = Mul((float)(int32_t)particle->direction[0], directionScale);
    const float oldY = Mul((float)(int32_t)particle->direction[1], directionScale);
    const float oldZ = Mul((float)(int32_t)particle->direction[2], directionScale);
    const float deltaX = Mul(Drag(oldX, constants->drag), elapsed);
    const float deltaY = Mul(Drag(oldY, constants->drag), elapsed);
    const float deltaZ = Mul(Add(Negate(constants->gravity), Drag(oldZ, constants->drag)), elapsed);
    const float x = Add(oldX, deltaX);
    const float y = Add(oldY, deltaY);
    const float z = Add(oldZ, deltaZ);
    particle->position[0] = Add(particle->position[0], Mul(x, elapsed));
    particle->position[1] = Add(particle->position[1], Mul(y, elapsed));
    particle->position[2] = Add(particle->position[2], Mul(z, elapsed));
    if (constants->follows) {
        const float influence = Mul((float)(int32_t)particle->carMotionScale, stepJob.influenceScale);
        particle->position[0] = Add(particle->position[0], Mul(constants->follow[0], influence));
        particle->position[1] = Add(particle->position[1], Mul(constants->follow[1], influence));
        particle->position[2] = Add(particle->position[2], Mul(constants->follow[2], influence));
    }
    const float speed = Sqrt(Add(Add(Mul(x, x), Mul(y, y)), Mul(z, z)));
    /* finiteRatio(1.0f, speed): the root is +0 or positive. */
    const float reciprocal = (double)speed == 0.0 ? K(0x7F7FFFFFu) : Div(1.0f, speed);
    particle->speed = (uint16_t)ConvertFloatToInt32(Mul(speed, 128.0f));
    particle->remainingTicks = (int16_t)(uint16_t)remainingTicks;
    const float normalX = Mul(x, reciprocal);
    const float normalY = Mul(y, reciprocal);
    const float normalZ = Mul(z, reciprocal);
    particle->direction[0] = (int8_t)(uint8_t)ConvertFloatToInt32(Mul(normalX, 127.0f));
    particle->direction[1] = (int8_t)(uint8_t)ConvertFloatToInt32(Mul(normalY, 127.0f));
    particle->direction[2] = (int8_t)(uint8_t)ConvertFloatToInt32(Mul(normalZ, 127.0f));
}

void Hp2SpuWaitTag(uint32_t tag);
uint32_t Hp2SpuAtomicAdd(uint64_t controlEa, int field, uint32_t delta);

static void StepRun(uint64_t controlEa, uint64_t jobEa, uint32_t chunkCount)
{
    mfc_get(&stepJob, jobEa, sizeof(stepJob), kTagMisc, 0, 0);
    Hp2SpuWaitTag(kTagMisc);
    nonFinite = 0;
    tiny = 0;
    Input(stepJob.elapsed);
    for (;;) {
        const uint32_t index = Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_NEXT_CHUNK, 1);
        if (index >= chunkCount) break;
        const uint32_t first = index * HP2_SPU_STEP_CHUNK;
        if (first >= stepJob.count) break;
        const uint32_t count = stepJob.count - first < HP2_SPU_STEP_CHUNK ? stepJob.count - first : HP2_SPU_STEP_CHUNK;
        const uint64_t recordsEa = stepJob.recordsEa + (uint64_t)first * sizeof(Hp2SpuStepRecord);
        mfc_get(stepRecords, recordsEa, count * sizeof(Hp2SpuStepRecord), kTagMisc, 0, 0);
        Hp2SpuWaitTag(kTagMisc);
        const uint32_t firstGroup = stepRecords[0].group;
        const uint32_t groups = stepRecords[count - 1].group - firstGroup + 1u;
        if (groups > HP2_SPU_STEP_CHUNK) { nonFinite = 1; break; }
        mfc_get(stepGroups, stepJob.groupsEa + (uint64_t)firstGroup * sizeof(Hp2SpuStepGroup),
                groups * sizeof(Hp2SpuStepGroup), kTagMisc, 0, 0);
        Hp2SpuWaitTag(kTagMisc);
        for (uint32_t g = 0; g < groups; ++g) {
            Input(stepGroups[g].drag);
            Input(stepGroups[g].gravity);
            Input(stepGroups[g].follow[0]);
            Input(stepGroups[g].follow[1]);
            Input(stepGroups[g].follow[2]);
        }
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t group = stepRecords[i].group - firstGroup;
            if (group >= groups) { nonFinite = 1; break; }
            StepRecord(&stepRecords[i], &stepGroups[group]);
        }
        mfc_put(stepRecords, recordsEa, count * sizeof(Hp2SpuStepRecord), kTagMisc, 0, 0);
        Hp2SpuWaitTag(kTagMisc);
    }
    if (nonFinite | tiny) Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_MATRIX_NEXT, 1);
}

void Hp2SpuWaitTag(uint32_t tag)
{
    mfc_write_tag_mask(1u << tag);
    mfc_read_tag_status_all();
}

uint32_t Hp2SpuAtomicAdd(uint64_t controlEa, int field, uint32_t delta)
{
    uint32_t* words = (uint32_t*)&atomicLine;
    uint32_t previous;
    do {
        mfc_getllar(&atomicLine, controlEa, 0, 0);
        mfc_read_atomic_status();
        previous = words[field];
        words[field] = previous + delta;
        mfc_putllc(&atomicLine, controlEa, 0, 0);
    } while (mfc_read_atomic_status() & MFC_PUTLLC_STATUS);
    return previous;
}

static void ProjectChunk(int set)
{
    const float* worldToClip = view.worldToClip;
    const float* worldToView = view.worldToView;
    const uint32_t width = 1u << group.widthPower, height = 1u << group.heightPower;
    Hp2SpuParticleChunkResult* result = &resultBuffer[set];
    memset(result, 0, sizeof(*result));
    nonFinite = 0;
    uint32_t count = 0;
    for (uint32_t index = 0; index < chunk.count; ++index) {
        const Hp2SpuParticleRecord* record = &records[index];
        const float point[4] = {record->position[0], record->position[1], record->position[2], 1.0f};
        const float age = Sub(1.0f, Mul(Mul((float)record->remainingTicks, 0.0009765625f), group.inverseLifetime));
        float clip[4];
        for (int row = 0; row < 4; ++row) clip[row] = Row(worldToClip, row, point);
        if (nonFinite) { result->error = 4; break; } /* the PPU's isfinite(clip[3]) and the rest */
        if (!((double)clip[3] > 0.0) || Greater(Abs(clip[2]), clip[3])) { ++result->centerClipped; continue; }
        const int centerOutside = Greater(Abs(clip[0]), clip[3]) || Greater(Abs(clip[1]), clip[3]);
        if (centerOutside && !view.keepOffCenter) { ++result->centerClipped; continue; }
        const float camera2 = Row(worldToView, 2, point);
        float size[2];
        Hermite(size, group.sizeCurve, age, 2);
        float pixels = (double)size[0] > 0.0 ? Div(Mul(size[0], view.pixelScale), camera2) : 0.0f;
        if (Greater(pixels, group.maximum)) pixels = group.maximum;
        if (!Greater(pixels, 1.0f)) { ++result->sizeClipped; continue; }
        if (!((double)camera2 < (double)group.interestDistance)) { ++result->distanceClipped; continue; }
        const uint16_t delta = (uint16_t)ConvertFloatToInt32(size[1]);
        const uint16_t rotationBits = record->rotation;
        const uint16_t rotation = (uint16_t)((rotationBits & 1u) ? rotationBits - delta : rotationBits + delta);
        Hp2SpuParticleQuad* quad = &quadBuffer[set][count];
        const float z = Div(clip[2], clip[3]);
        const float divisor = Add(Mul(view.projection11, z), view.projection15);
        if ((double)divisor == 0.0) { result->error = 5; break; }
        const float scaleX = Div(view.projection0, divisor), scaleY = Div(view.projection5, divisor);
        const float centerX = FloorExact(Mul(Div(clip[0], clip[3]), scaleX));
        const float centerY = FloorExact(Mul(Div(clip[1], clip[3]), scaleY));
        quad->depth = Add(view.depth0, Mul(Mul(Sub(view.depth1, view.depth0), Add(z, 1.0f)), 0.5f));
        if (rotation == 0) {
            const float halfX = Mul(TruncExact(Mul(pixels, 8.0f)), 1.0f / 16.0f);
            const float halfY = Mul(TruncExact(Mul(pixels, 7.0f)), 1.0f / 16.0f);
            for (int i = 0; i < 4; ++i) {
                quad->clipXY[i][0] = Div(Add(centerX, (i & 1) ? halfX : Negate(halfX)), scaleX);
                quad->clipXY[i][1] = Div(Add(centerY, (i & 2) ? halfY : Negate(halfY)), scaleY);
            }
        } else {
            const float radians = Mul((float)rotation, K(0x38c90fdbu));
            const float cosine = SineRadians(Add(radians, K(0x3fc90fdcu)));
            const float sine = SineRadians(radians);
            for (int i = 0; i < 4; ++i) {
                const float px = (i & 1) ? pixels : Negate(pixels), py = (i & 2) ? pixels : Negate(pixels);
                const float rotatedX = Add(Mul(cosine, px), Mul(Negate(sine), py));
                const float rotatedY = Add(Mul(sine, px), Mul(cosine, py));
                quad->clipXY[i][0] = Div(Mul(FloorExact(Add(Mul(rotatedX, 8.0f), Mul(centerX, 16.0f))), 1.0f / 16.0f), scaleX);
                quad->clipXY[i][1] = Div(Mul(FloorExact(Add(Mul(rotatedY, 7.0f), Mul(centerY, 16.0f))), 1.0f / 16.0f), scaleY);
            }
        }
        if (centerOutside) {
            int outside = 0;
            for (int axis = 0; axis < 2; ++axis) {
                float low = quad->clipXY[0][axis], high = low;
                for (int i = 1; i < 4; ++i) {
                    if (Greater(low, quad->clipXY[i][axis])) low = quad->clipXY[i][axis];
                    if (Greater(quad->clipXY[i][axis], high)) high = quad->clipXY[i][axis];
                }
                outside = outside || Greater(low, 1.0f) || Greater(-1.0f, high);
            }
            if (outside) { ++result->centerClipped; continue; } /* the quad slot is reused */
        }
        float color[4];
        Hermite(color, group.colorCurve, age, 4);
        if (nonFinite) { result->error = 6; break; }
        uint32_t packed = 0;
        for (int lane = 0; lane < 4; ++lane) {
            float value = color[lane];
            if ((double)value < 0.0) value = 0.0f;
            else if (Greater(value, 255.0f)) value = 255.0f;
            packed |= (uint32_t)(int32_t)FloorExact(value) << (8 * lane);
        }
        quad->color = packed;
        const uint32_t atlasFrame = record->atlasFrame;
        const uint32_t column = atlasFrame & (width - 1u), row = (atlasFrame >> group.widthPower) & (height - 1u);
        const float u = Mul((float)column, group.du), v = Mul((float)row, group.dv);
        const float u1 = Add(u, group.du), v1 = Add(v, group.dv);
        quad->uv[0][0] = u;  quad->uv[0][1] = v;
        quad->uv[1][0] = u1; quad->uv[1][1] = v;
        quad->uv[2][0] = u;  quad->uv[2][1] = v1;
        quad->uv[3][0] = u1; quad->uv[3][1] = v1;
        depthBuffer[set][count] = FloatOfTruncatedInt32(camera2);
        ++count;
        if (nonFinite) { result->error = 7; break; }
    }
    result->drawn = (uint16_t)count;
}

int main(uint64_t controlEa, uint64_t threadIndex, uint64_t unused2, uint64_t unused3)
{
    (void)threadIndex;
    (void)unused2;
    (void)unused3;
    uint32_t seen = 0;
    spu_writech(MFC_WrTagMask, 0);
    for (;;) {
        /* Sleep until the PPU changes the control line (its reservation is lost). */
        spu_writech(SPU_WrEventMask, MFC_LLR_LOST_EVENT);
        for (;;) {
            if (spu_readchcnt(SPU_RdEventStat)) spu_writech(SPU_WrEventAck, spu_readch(SPU_RdEventStat));
            mfc_getllar(&control, controlEa, 0, 0);
            mfc_read_atomic_status();
            if (control.quit || control.generation != seen) break;
            const uint32_t events = spu_readch(SPU_RdEventStat);
            spu_writech(SPU_WrEventAck, events);
        }
        spu_writech(SPU_WrEventMask, 0);
        if (spu_readchcnt(SPU_RdEventStat)) spu_writech(SPU_WrEventAck, spu_readch(SPU_RdEventStat));
        if (control.quit) break;
        seen = control.generation;

        if (control.job == 2) {
            StepRun(controlEa, control.digestEa, control.chunkCount);
            mfc_write_tag_mask(0xFFFFFFFFu);
            mfc_read_tag_status_all();
            Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_DONE, 1);
            continue;
        }
        if (control.job == 1) {
            Hp2SpuDigestRun(controlEa, control.digestEa);
            mfc_write_tag_mask(0xFFFFFFFFu);
            mfc_read_tag_status_all();
            Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_DONE, 1);
            continue;
        }
        mfc_get(&view, control.viewEa, sizeof(view), kTagMisc, 0, 0);
        uint32_t loadedGroup = 0xFFFFFFFFu;
        int set = 0;
        for (;;) {
            const uint32_t index = Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_NEXT_CHUNK, 1);
            if (index >= control.chunkCount) break;
            mfc_get(&chunk, control.chunksEa + (uint64_t)index * sizeof(chunk), sizeof(chunk), kTagMisc, 0, 0);
            Hp2SpuWaitTag(kTagMisc);
            if (chunk.group != loadedGroup) {
                mfc_get(&group, control.groupsEa + (uint64_t)chunk.group * sizeof(group), sizeof(group), kTagMisc, 0, 0);
                loadedGroup = chunk.group;
            }
            const uint32_t padded = (chunk.count + 3u) & ~3u;
            mfc_get(records, control.particlesEa + (uint64_t)chunk.start * sizeof(Hp2SpuParticleRecord),
                    padded * sizeof(Hp2SpuParticleRecord), kTagMisc, 0, 0);
            Hp2SpuWaitTag(kTagMisc);
            Hp2SpuWaitTag(kTagOutput0 + set); /* this set's last puts */
            ProjectChunk(set);
            const uint32_t drawn = resultBuffer[set].drawn;
            if (drawn) {
                mfc_put(quadBuffer[set], control.quadsEa + (uint64_t)chunk.start * sizeof(Hp2SpuParticleQuad),
                        ((drawn + 1u) & ~1u) * sizeof(Hp2SpuParticleQuad), kTagOutput0 + set, 0, 0);
                mfc_put(depthBuffer[set], control.depthsEa + (uint64_t)chunk.start * sizeof(float),
                        ((drawn + 3u) & ~3u) * sizeof(float), kTagOutput0 + set, 0, 0);
            }
            mfc_put(&resultBuffer[set], control.resultsEa + (uint64_t)index * sizeof(Hp2SpuParticleChunkResult),
                    sizeof(Hp2SpuParticleChunkResult), kTagOutput0 + set, 0, 0);
            set ^= 1;
        }
        /* Every transfer complete before the PPU may read: then count this SPU done. */
        mfc_write_tag_mask(0xFFFFFFFFu);
        mfc_read_tag_status_all();
        Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_DONE, 1);
    }
    spu_thread_exit(0);
    return 0;
}
