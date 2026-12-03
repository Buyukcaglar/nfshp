/* SPU program, second job: draw-command digests (run 88; src/render/common/draw_digest.h).
 * For each chunk of the frame's commands in draw order it fetches the commands, the solid
 * strips they draw and their textures' authored records, and writes one flat record a command
 * and the chunk's distinct local-to-clip matrices. It only copies and compares bits: every
 * decision and all arithmetic stay with the draw list builder on the PPU. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <stdint.h>
#include <string.h>

#include "particle_job.h"
#include "spu_shared.h"
#include "../../../render/common/draw_digest.h"

#define CHUNK HP2_DRAW_DIGEST_CHUNK
#define MAX_COMMAND 768u
#define MAX_STRIP 512u
#define MAX_TEXTURE 256u
#define RECORD_FIRST 0x4eu /* the authored record's bytes read: [0x4e, 0x7a) */
#define RECORD_BYTES 0x2cu
#define CACHE_ENTRIES 512u
#define EXTRA_BYTES 40960u      /* one chunk's state 2 blocks */
#define PAYLOAD_LIMIT 4096u     /* a block's particle quads or strip vertices */

typedef struct TextureDigest {
    uint32_t ea;
    uint32_t generation;
    uint32_t record;       /* the authored record, 0: not usable */
    uint8_t requiresDepthSort, drawFlag4Enabled;
    uint8_t wire[RECORD_BYTES]; /* the record's bytes from RECORD_FIRST */
} TextureDigest;
#define WIRE(digest, offset) ((digest)->wire[(offset) - RECORD_FIRST])

static Hp2DrawDigestJob job __attribute__((aligned(128)));
static uint8_t commandBytes[CHUNK * (MAX_COMMAND + 32u)] __attribute__((aligned(128)));
static uint8_t stripBytes[CHUNK * (MAX_STRIP + 32u)] __attribute__((aligned(128)));
static uint8_t textureBytes[2 * CHUNK * (MAX_TEXTURE + 32u)] __attribute__((aligned(128)));
static uint8_t pointerBytes[2 * CHUNK * 32u] __attribute__((aligned(128)));
static uint8_t recordBytes[2 * CHUNK * 80u] __attribute__((aligned(128)));
static uint8_t orderBytes[CHUNK * 4u + 32u] __attribute__((aligned(128)));
static uint8_t headerBytes[CHUNK * 32u] __attribute__((aligned(128)));
static uint8_t extraBytes[EXTRA_BYTES] __attribute__((aligned(128)));
static Hp2DrawDigest records[CHUNK] __attribute__((aligned(128)));
static float matrices[CHUNK][16] __attribute__((aligned(128)));
static Hp2DrawDigestChunk chunkResult __attribute__((aligned(128)));
static mfc_list_element_t list[2 * CHUNK] __attribute__((aligned(8)));
static TextureDigest cache[CACHE_ENTRIES];
static TextureDigest misses[2 * CHUNK];
static const uint8_t* commandAt[CHUNK];
static const uint8_t* stripAt[CHUNK];
static const uint8_t* headerAt[CHUNK];
static const uint8_t* fetched[2 * CHUNK];
static uint32_t missCount;

enum { kTagA = 6, kTagB = 7 };

static inline uint32_t R32(const uint8_t* bytes)
{
    uint32_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}
static inline uint16_t R16(const uint8_t* bytes)
{
    uint16_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}
static inline uint64_t R64(const uint8_t* bytes)
{
    uint64_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

/* A pointer or size_t of the game: its low 32 bits. */
static inline uint32_t RP(const uint8_t* bytes) { return R32(bytes + job.layout.pointerSize - 4u); }

/* Adds [ea, ea + size) to the transfer list as its enclosing 16-byte-aligned range; returns
 * where the first byte arrives. The list's pieces arrive one after the other from `base`. */
static uint32_t listCount, listBytes;
static const uint8_t* ListAdd(uint8_t* base, uint32_t ea, uint32_t size)
{
    const uint32_t start = ea & ~15u;
    const uint32_t length = ((ea + size + 15u) & ~15u) - start;
    list[listCount].notify = 0;
    list[listCount].reserved = 0;
    list[listCount].size = length;
    list[listCount].eal = start;
    ++listCount;
    const uint8_t* at = base + listBytes + (ea & 15u);
    listBytes += length;
    return at;
}
static void ListFetch(uint8_t* base, uint32_t tag)
{
    if (listCount) mfc_getl(base, 0, list, listCount * sizeof(mfc_list_element_t), tag, 0, 0);
    Hp2SpuWaitTag(tag); /* the list itself must stay until the transfer is complete */
    listCount = 0;
    listBytes = 0;
}

static inline uint32_t CacheSlot(uint32_t ea) { return ((ea >> 3) * 0x9e3779b1u) >> 23; }

/* The digest of a texture seen in an earlier chunk, or this chunk's (pending) entry for it. */
static TextureDigest* Texture(uint32_t ea)
{
    TextureDigest* entry = &cache[CacheSlot(ea)];
    if (entry->ea == ea && entry->generation == job.generation) return entry;
    for (uint32_t index = 0; index < missCount; ++index)
        if (misses[index].ea == ea) return &misses[index];
    TextureDigest* miss = &misses[missCount++];
    memset(miss, 0, sizeof(*miss));
    miss->ea = ea;
    miss->generation = job.generation;
    return miss;
}

/* The packed commands of one chunk. */
static uint32_t payloadEa[CHUNK];
static uint8_t payloadKind[CHUNK];

/* A pointer of the game written into a copy. */
static void WP(uint8_t* bytes, uint32_t value)
{
    memset(bytes, 0, job.layout.pointerSize);
    memcpy(bytes + job.layout.pointerSize - 4u, &value, 4u);
}

/* The chunk's state 2 blocks (draw_digest.h): laid out, their space taken from the job's
 * extras, the payloads fetched into place, the copies written and the whole put. */
static void Pack(uint64_t controlEa, uint32_t count, TextureDigest** textureOf)
{
    const Hp2DrawDigestLayout* layout = &job.layout;
    const uint32_t commandBytesRounded = (layout->commandSize + 15u) & ~15u;
    uint32_t blockAt[CHUNK], payloadAt[CHUNK], payloadData[CHUNK], payloadSize[CHUNK];
    uint32_t total = 0, packed = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!payloadKind[i]) continue;
        const TextureDigest* texture = textureOf[i];
        uint32_t data = payloadEa[i], size = layout->polygonSize;
        if (payloadKind[i] != 1) {
            const uint32_t begin = RP(headerAt[i]), end = RP(headerAt[i] + layout->pointerSize);
            data = begin;
            size = end - begin;
        }
        const uint32_t header = payloadKind[i] != 1 ? 32u : 0u;
        const uint32_t start = data & ~15u;
        const uint32_t length = size ? ((data + size + 15u) & ~15u) - start : 0u;
        const uint32_t block = commandBytesRounded + HP2_DRAW_DIGEST_WIRE + header + length;
        if ((texture && !texture->record) || !size || size > PAYLOAD_LIMIT || total + block > EXTRA_BYTES) {
            payloadKind[i] = 0;
            continue;
        }
        blockAt[i] = total;
        payloadAt[i] = total + commandBytesRounded + HP2_DRAW_DIGEST_WIRE + header;
        payloadData[i] = data;
        payloadSize[i] = size;
        total += block;
        ++packed;
    }
    if (!packed) return;
    const uint32_t base = Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_EXTRA_NEXT, total / 16u) * 16u;
    if (base + total > job.extraCapacity) return; /* the builder reads these commands itself */
    for (uint32_t i = 0; i < count; ++i) {
        if (!payloadKind[i] || !payloadSize[i]) continue;
        const uint32_t start = payloadData[i] & ~15u;
        mfc_get(extraBytes + payloadAt[i], start, ((payloadData[i] + payloadSize[i] + 15u) & ~15u) - start, kTagB, 0, 0);
    }
    Hp2SpuWaitTag(kTagB);
    for (uint32_t i = 0; i < count; ++i) {
        if (!payloadKind[i]) continue;
        uint8_t* block = extraBytes + blockAt[i];
        const uint32_t blockEa = job.extras + base + blockAt[i];
        memcpy(block, commandAt[i], layout->commandSize);
        uint8_t* wire = block + commandBytesRounded;
        memset(wire, 0, HP2_DRAW_DIGEST_WIRE);
        if (textureOf[i]) {
            memcpy(wire, textureOf[i]->wire, RECORD_BYTES);
            wire[HP2_DRAW_DIGEST_WIRE_BYTES] = textureOf[i]->requiresDepthSort;
            wire[HP2_DRAW_DIGEST_WIRE_BYTES + 1] = textureOf[i]->drawFlag4Enabled;
        }
        const uint32_t dataEa = job.extras + base + payloadAt[i] + (payloadData[i] & 15u);
        if (payloadKind[i] == 1) {
            WP(block + layout->polygon, dataEa);
        } else {
            /* A vector of the game: begin, end, end of storage. */
            uint8_t* vector = wire + HP2_DRAW_DIGEST_WIRE;
            memset(vector, 0, 32u);
            WP(vector, dataEa);
            WP(vector + layout->pointerSize, dataEa + payloadSize[i]);
            WP(vector + 2u * layout->pointerSize, dataEa + payloadSize[i]);
            WP(block + (payloadKind[i] == 2 ? layout->particleGroup : layout->worldStrip),
                blockEa + commandBytesRounded + HP2_DRAW_DIGEST_WIRE);
        }
        records[i].state = 2;
        records[i].extra = base + blockAt[i];
    }
    for (uint32_t done = 0; done < total; done += 16384u)
        mfc_put(extraBytes + done, job.extras + base + done, total - done < 16384u ? total - done : 16384u, kTagA, 0, 0);
}

static uint32_t VectorCount(const uint8_t* strip, uint32_t offset, uint32_t elementSize)
{
    const uint32_t begin = RP(strip + offset), end = RP(strip + offset + job.layout.pointerSize);
    return (end - begin) / elementSize;
}

static void Chunk(uint64_t controlEa, uint32_t index)
{
    const Hp2DrawDigestLayout* layout = &job.layout;
    const uint32_t first = index * CHUNK;
    const uint32_t count = job.count - first < CHUNK ? job.count - first : CHUNK;
    const uint8_t* order = 0;
    if (job.order) {
        const uint32_t ea = job.order + first * 4u, start = ea & ~15u;
        mfc_get(orderBytes, start, ((ea + count * 4u + 15u) & ~15u) - start, kTagA, 0, 0);
        Hp2SpuWaitTag(kTagA);
        order = orderBytes + (ea & 15u);
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t command = order ? R32(order + i * 4u) : first + i;
        commandAt[i] = ListAdd(commandBytes, job.commands + command * layout->commandSize, layout->commandSize);
    }
    ListFetch(commandBytes, kTagA);

    /* The strips and the textures not seen yet. */
    TextureDigest* textureOf[CHUNK];
    TextureDigest* scrollOf[CHUNK];
    missCount = 0;
    memset(records, 0, sizeof(records));
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* command = commandAt[i];
        Hp2DrawDigest* record = &records[i];
        const uint32_t kind = layout->kindSize == 1 ? command[layout->kind] : R32(command + layout->kind);
        stripAt[i] = 0;
        headerAt[i] = 0;
        payloadKind[i] = 0;
        textureOf[i] = scrollOf[i] = 0;
        if (kind != layout->solidKinds[0] && kind != layout->solidKinds[1] && kind != layout->solidKinds[2]) {
            /* The other packed kinds: a polygon, particle quads or world strip vertices. */
            uint32_t payload = 0, at = 0;
            for (uint32_t k = 0; k < 6; ++k)
                if (kind == layout->polygonKinds[k]) payload = 1, at = layout->polygon;
            if (kind == layout->particleKind) payload = 2, at = layout->particleGroup;
            if (kind == layout->stripKinds[0] || kind == layout->stripKinds[1]) payload = 3, at = layout->worldStrip;
            if (!payload) continue;
            record->kind = (uint8_t)kind;
            record->texture = RP(command + layout->texture);
            record->target = RP(command + layout->target);
            record->sampledTarget = RP(command + layout->sampledTarget);
            payloadEa[i] = RP(command + at);
            if (!payloadEa[i] || !record->target || (record->sampledTarget ? record->texture != 0 : !record->texture))
                continue;
            payloadKind[i] = (uint8_t)payload;
            if (record->texture) textureOf[i] = Texture(record->texture);
            continue;
        }
        record->kind = (uint8_t)kind;
        record->strip = RP(command + layout->strip);
        record->texture = RP(command + layout->texture);
        record->orderingTexture = RP(command + layout->orderingTexture);
        record->target = RP(command + layout->target);
        record->sampledTarget = RP(command + layout->sampledTarget);
        if (!record->strip || !record->target) continue;
        /* A command samples a texture or a render target; the solid pass always a texture. */
        if (record->sampledTarget ? (record->texture || kind == layout->solidKinds[0]) : !record->texture) continue;
        record->state = 1;
        stripAt[i] = ListAdd(stripBytes, record->strip, layout->stripSize);
        if (record->texture) textureOf[i] = Texture(record->texture);
        if (record->orderingTexture) scrollOf[i] = Texture(record->orderingTexture);
        else scrollOf[i] = textureOf[i];
    }
    if (listCount) mfc_getl(stripBytes, 0, list, listCount * sizeof(mfc_list_element_t), kTagB, 0, 0);
    Hp2SpuWaitTag(kTagB);
    listCount = 0;
    listBytes = 0;
    /* The vectors of the particle and strip commands: where their elements are. */
    for (uint32_t i = 0; i < count; ++i)
        if (payloadKind[i] > 1) headerAt[i] = ListAdd(headerBytes, payloadEa[i], 2u * layout->pointerSize);
    ListFetch(headerBytes, kTagA);

    /* The new textures: the texture, its descriptor's record pointer, the record's bytes. */
    if (missCount) {
        for (uint32_t m = 0; m < missCount; ++m) fetched[m] = ListAdd(textureBytes, misses[m].ea, layout->textureSize);
        ListFetch(textureBytes, kTagA);
        uint32_t descriptors[2 * CHUNK];
        for (uint32_t m = 0; m < missCount; ++m) {
            misses[m].requiresDepthSort = fetched[m][layout->requiresDepthSort];
            misses[m].drawFlag4Enabled = fetched[m][layout->drawFlag4Enabled];
            descriptors[m] = RP(fetched[m] + layout->descriptor);
        }
        for (uint32_t m = 0; m < missCount; ++m)
            fetched[m] = descriptors[m] ? ListAdd(pointerBytes, descriptors[m] + layout->authoredRecord, layout->pointerSize) : 0;
        ListFetch(pointerBytes, kTagA);
        for (uint32_t m = 0; m < missCount; ++m) misses[m].record = fetched[m] ? RP(fetched[m]) : 0;
        for (uint32_t m = 0; m < missCount; ++m)
            fetched[m] = misses[m].record ? ListAdd(recordBytes, misses[m].record + RECORD_FIRST, RECORD_BYTES) : 0;
        ListFetch(recordBytes, kTagA);
        for (uint32_t m = 0; m < missCount; ++m) {
            if (!fetched[m]) continue;
            memcpy(misses[m].wire, fetched[m], RECORD_BYTES);
        }
    }

    /* The records, and the chunk's distinct matrices (the builder's own sharing rule:
     * sharedTransform in draw_list.cpp). */
    struct {
        uint32_t target;
        uint8_t index, used;
    } slots[32];
    memset(slots, 0, sizeof(slots));
    uint32_t matrixCount = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Hp2DrawDigest* record = &records[i];
        if (!record->state) continue;
        const uint8_t* command = commandAt[i];
        const uint8_t* strip = stripAt[i];
        const TextureDigest* texture = textureOf[i];
        const TextureDigest* scroll = scrollOf[i];
        if ((texture && !texture->record) || (scroll && !scroll->record)) {
            record->state = 0;
            continue;
        }
        const uint32_t positions = VectorCount(strip, layout->positions, 12u);
        const uint32_t normals = VectorCount(strip, layout->normals, 12u);
        const uint32_t coordinates = VectorCount(strip, layout->textureCoordinates, 8u);
        const uint32_t colors = VectorCount(strip, layout->colors, 2u);
        const uint32_t triangleOrder = VectorCount(strip, layout->triangleOrder, 1u);
        if ((positions | normals | coordinates | colors | triangleOrder) > 0xFFFFu) {
            record->state = 0;
            continue;
        }
        record->sampledPreviousFrame = command[layout->sampledPreviousFrame];
        record->showcaseEnvironmentBlend = command[layout->showcaseEnvironmentBlend];
        record->overlay = command[layout->overlay];
        record->depthSorted = command[layout->depthSorted];
        record->zWriteEnabled = command[layout->zWriteEnabled];
        record->nativeRenderEggState = R32(command + layout->nativeRenderEggState);
        record->lightMaterial = RP(command + layout->lightMaterial);
        record->lightContext = RP(command + layout->lightContext);
        const uint8_t* projection = command + layout->clipToScreen;
        memcpy(&record->depthProjection[0], projection + 10 * 4, 8);
        memcpy(&record->depthProjection[2], projection + 14 * 4, 8);
        memcpy(record->rasterState, command + layout->rasterState, 8);
        memcpy(&record->alphaScale, command + layout->alphaScale, 4);
        memcpy(&record->textureQScale, command + layout->textureQScale, 4);
        record->drawFlags = R32(command + layout->drawFlags);
        record->positions = (uint16_t)positions;
        record->normals = (uint16_t)normals;
        record->textureCoordinates = (uint16_t)coordinates;
        record->colors = (uint16_t)colors;
        record->triangleOrder = (uint16_t)triangleOrder;
        record->autoK = (int16_t)R16(strip + layout->autoK);
        record->topologyCount = RP(strip + layout->topologyCount);
        record->topologyMaskMatches = R64(strip + layout->topologyMask) == R64(strip + layout->drawDisableMask);
        record->revision = R64(strip + layout->revision);
        record->residencyRevision = R64(strip + layout->residencyRevision);
        record->residencyGeneration = R32(strip + layout->residencyGeneration);
        record->residencyIndexOffset = R32(strip + layout->residencyIndexOffset);
        record->residencyIndexCount = R32(strip + layout->residencyIndexCount);
        if (texture) {
            record->requiresDepthSort = texture->requiresDepthSort;
            record->drawFlag4Enabled = texture->drawFlag4Enabled;
            record->wire4e = WIRE(texture, 0x4e);
            record->wire4f = WIRE(texture, 0x4f);
            record->wire50 = WIRE(texture, 0x50);
            record->wire70 = WIRE(texture, 0x70);
            record->wire71 = WIRE(texture, 0x71);
            record->wire72 = WIRE(texture, 0x72);
            record->wire73 = WIRE(texture, 0x73);
            record->wire76 = WIRE(texture, 0x76);
            record->wire77 = WIRE(texture, 0x77);
        }
        if (scroll) {
            record->scrollMode = (int8_t)WIRE(scroll, 0x79);
            record->scrollRecord = scroll->record;
        }
        /* The matrix: the bits of the three translation floats and the target select a slot. */
        const uint8_t* matrix = command + layout->localToClip;
        const uint32_t key = (R32(matrix + 48) * 0x9e3779b1u) ^ (R32(matrix + 52) * 0x85ebca6bu) ^ R32(matrix + 56) ^
            (record->target >> 4);
        const uint32_t slot = (key * 0x27d4eb2fu) >> 27;
        if (!slots[slot].used || slots[slot].target != record->target ||
            memcmp(matrices[slots[slot].index], matrix, 64) != 0) {
            memcpy(matrices[matrixCount], matrix, 64);
            slots[slot].target = record->target;
            slots[slot].index = (uint8_t)matrixCount++;
            slots[slot].used = 1;
        }
        record->transform = slots[slot].index;
    }
    Pack(controlEa, count, textureOf);
    for (uint32_t m = 0; m < missCount; ++m) cache[CacheSlot(misses[m].ea)] = misses[m];

    chunkResult.error = 0;
    chunkResult.matrixCount = matrixCount;
    chunkResult.matrixBase = matrixCount ? Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_MATRIX_NEXT, matrixCount) : 0;
    if (chunkResult.matrixBase + matrixCount > job.matrixCapacity) chunkResult.error = 1;
    else if (matrixCount)
        mfc_put(matrices, job.matrices + chunkResult.matrixBase * 64u, matrixCount * 64u, kTagA, 0, 0);
    if (!chunkResult.error) mfc_put(records, job.records + first * sizeof(Hp2DrawDigest), count * sizeof(Hp2DrawDigest), kTagA, 0, 0);
    Hp2SpuWaitTag(kTagA);
    /* The chunk's result last: the builder reads the records once it sees it. */
    chunkResult.done = job.generation;
    mfc_put(&chunkResult, job.chunks + index * sizeof(Hp2DrawDigestChunk), sizeof(Hp2DrawDigestChunk), kTagA, 0, 0);
    Hp2SpuWaitTag(kTagA);
}

void Hp2SpuDigestRun(uint64_t controlEa, uint64_t jobEa)
{
    mfc_get(&job, jobEa, sizeof(job), kTagA, 0, 0);
    Hp2SpuWaitTag(kTagA);
    const Hp2DrawDigestLayout* layout = &job.layout;
    const int usable = layout->commandSize <= MAX_COMMAND && layout->stripSize <= MAX_STRIP &&
        layout->textureSize <= MAX_TEXTURE && (layout->pointerSize == 4 || layout->pointerSize == 8);
    /* Chunks alternately from the start and from the second builder thread's first chunk. */
    const uint32_t total = job.chunkCount, split = job.splitChunk < total ? job.splitChunk : total;
    const uint32_t back = total - split, paired = split < back ? split : back;
    for (;;) {
        const uint32_t taken = Hp2SpuAtomicAdd(controlEa, HP2_SPU_CONTROL_NEXT_CHUNK, 1);
        if (taken >= total) break;
        uint32_t index;
        if (taken < 2u * paired) index = (taken & 1u) ? split + taken / 2u : taken / 2u;
        else index = (split > back ? paired : split + paired) + (taken - 2u * paired);
        if (usable) {
            Chunk(controlEa, index);
        } else {
            chunkResult.error = 2;
            chunkResult.matrixBase = chunkResult.matrixCount = 0;
            chunkResult.done = job.generation;
            mfc_put(&chunkResult, job.chunks + index * sizeof(Hp2DrawDigestChunk), sizeof(Hp2DrawDigestChunk), kTagA, 0, 0);
            Hp2SpuWaitTag(kTagA);
        }
    }
}
