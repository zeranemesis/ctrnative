// The PC's camera, as the console's cameras' picture: read on a thread of its own once a game starts capturing
// (Windows: Media Foundation, the first video capture device). Elsewhere, none (the game gets black pictures).
#pragma once
#include <cstdint>
#include <vector>

namespace host::pc_camera {

// turned on (the camera's light comes on) or off; on again: the same device
void run(bool on);
// the newest picture, RGB with 8 bits a channel, top line first, and its size; false while there is none
bool latest(std::vector<uint8_t>& rgb, int& width, int& height);

} // namespace host::pc_camera
