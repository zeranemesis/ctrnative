#pragma once

// A decrypted game ROM (.3ds/.cci: an NCSD holding the game's NCCH, or a bare
// .cxi NCCH): what the host needs from it to start the game.
#include <cstdint>
#include <string>
#include <vector>

namespace host {

struct Rom {
  std::vector<uint8_t> code;     // the ExeFS .code, decompressed
  std::vector<uint8_t> exheader; // 0x800 bytes: the system control info, then the access control info
  std::string title;             // the icon's English short title, else the exheader's name
  uint64_t title_id = 0;
  uint32_t regions = 0;          // the icon's region lockout: bit 0 Japan, 1 the Americas, 2 Europe, 3 Australia... (0: none)

  // false with the reason when the file is not a decrypted game ROM
  bool load(const std::string& path, std::string& error);
};

// the ExeFS code's compression (a backwards LZ, its footer at the end), in place; false if malformed
bool decompress_code(std::vector<uint8_t>& data);

// a system module a FIRM holds (Luma3DS's boot.firm: its rosalina), by its exheader's name: its exheader and code
bool firm_module(const std::vector<uint8_t>& firm, const char* name, Rom& out);

} // namespace host
