// The PC's microphone, as the console's: recorded while a game samples (Windows: the default recording device,
// 32 kHz, 16 bits, mono). Elsewhere, none (the game hears silence).
#pragma once
#include <cstdint>

namespace host::pc_mic {

// turned on (recording starts) or off
void run(bool on);
// count samples at rate (Hz) for the game, signed 16 bits: what was recorded, resampled, the oldest first; silence
// where none is waiting (none recorded yet, or the device fell behind)
void take(int16_t* out, uint32_t count, double rate);

} // namespace host::pc_mic
