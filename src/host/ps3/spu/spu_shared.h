/* Shared by the SPU program's jobs (particle_spu.c has the main loop). */
#ifndef HP2_PS3_SPU_SHARED_H
#define HP2_PS3_SPU_SHARED_H

#include <stdint.h>

/* Word indices in the control line (Hp2SpuParticleControl) of the counters SPUs change. */
#define HP2_SPU_CONTROL_NEXT_CHUNK 1
#define HP2_SPU_CONTROL_DONE 3
#define HP2_SPU_CONTROL_MATRIX_NEXT 21
#define HP2_SPU_CONTROL_EXTRA_NEXT 24

/* Adds to a counter of the control line atomically; returns its value before. */
uint32_t Hp2SpuAtomicAdd(uint64_t controlEa, int field, uint32_t delta);
/* Waits for every transfer of one tag. */
void Hp2SpuWaitTag(uint32_t tag);
/* The draw-digest job (digest_spu.c). */
void Hp2SpuDigestRun(uint64_t controlEa, uint64_t jobEa);

#endif
