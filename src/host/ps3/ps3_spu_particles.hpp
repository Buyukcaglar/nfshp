// Particle projection on the SPUs (run 86): see ps3_spu_particles.cpp.
#pragma once

using Ps3SpuLog = void (*)(const char* event, const char* detail);

// Starts the SPU thread group and installs the engine's particle projector; false (logged) if
// the SPUs are not available, and the engine projects on the PPU as before.
bool Ps3SpuParticlesStart(Ps3SpuLog log);
// Stops the SPU threads (the engine projects on the PPU from then on).
void Ps3SpuParticlesStop();
