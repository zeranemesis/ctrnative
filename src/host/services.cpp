#include "services.hpp"
#include "savestate.hpp"
#include "pc_camera.hpp"
#include "pc_mic.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <cstring>
#include <ctime>
#include <random>
#include <map>
#include <set>

namespace host {

namespace {

// A save formatted with its data kept twice (12 games of 13 tried) is, on the console, the last one the game
// committed (ControlArchive): what it writes since is lost if the console stops. Here the game writes a copy of the
// save (<save>.work) and a commit puts that copy in the save's place, whole: written straight into the save's files,
// a game closed in the middle of a write left half a save.
// A commit: the copy copied (<save>.new), the save moved away (<save>.old), the new one named as the save, the old
// one removed. Stopped anywhere in that, save_recover finds the save whole: the last one, or the new one.
void save_recover(const std::filesystem::path& root) {
  std::error_code ignored;
  const std::filesystem::path fresh = root.string() + ".new", old = root.string() + ".old";
  if (!std::filesystem::exists(root, ignored) && std::filesystem::is_directory(old, ignored) && std::filesystem::is_directory(fresh, ignored))
    std::filesystem::rename(fresh, root, ignored); // stopped between the two renames: the new one was whole
  if (!std::filesystem::exists(root, ignored) && std::filesystem::is_directory(old, ignored)) std::filesystem::rename(old, root, ignored);
  std::filesystem::remove_all(fresh, ignored);
  std::filesystem::remove_all(old, ignored);
}

void save_commit(const std::filesystem::path& work) {
  std::filesystem::path root = work;
  root.replace_extension(); // <save>.work: the save
  const std::filesystem::path fresh = root.string() + ".new", old = root.string() + ".old";
  std::error_code error, ignored;
  std::filesystem::remove_all(fresh, ignored);
  std::filesystem::copy(work, fresh, std::filesystem::copy_options::recursive, error);
  if (!error) std::filesystem::rename(root, old, error);
  if (!error) {
    std::filesystem::rename(fresh, root, error);
    if (error) std::filesystem::rename(old, root, ignored); // the save back in its place
  }
  if (error) {
    // not swapped (a folder held by another program): the copy's files over the save's, as before the copy was
    std::printf("[host] fs: the save could not be swapped whole (%s): its files are copied over\n", error.message().c_str());
    std::filesystem::copy(work, root, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ignored);
  }
  std::filesystem::remove_all(fresh, ignored);
  std::filesystem::remove_all(old, ignored);
}

} // namespace

namespace {

constexpr uint32_t kCameraFrameBytes = 640 * 480 * 2;

uint32_t header(uint32_t command, uint32_t normal, uint32_t translate) {
  return command << 16 | (normal & 0x3F) << 6 | (translate & 0x3F);
}

void reply(uint32_t* c, uint32_t command, std::initializer_list<uint32_t> values = {}) {
  c[0] = header(command, static_cast<uint32_t>(values.size()) + 1, 0);
  c[1] = kOk;
  uint32_t i = 2;
  for (uint32_t v : values) c[i++] = v;
}

std::string read_path(Kernel& kernel, uint32_t type, uint32_t size, uint32_t address);

// The console's time for a file request, which its client waits out while its other threads run: Azahar's
// measures of an O3DS (its archives' delay generators), an open by archive, a read by length on the game card
// (RomFS) or the SD card (save data, extra data, SD). A job that reports its progress as it goes is seen going:
// Super Mario Maker's pigeon eats its beans as the 221 course files go by, and waits for the last ones.
constexpr uint64_t kOpenRomFsNs = 9438006, kOpenExtDataNs = 3085068, kOpenSdNs = 269082;
uint64_t read_ns(bool rom, uint32_t size) {
  return rom ? std::max<uint64_t>(uint64_t{size} * 94 + 582778, 663124)
             : std::max<uint64_t>(uint64_t{size} * 183 + 524879, 631826);
}

// A RomFS (level 3) holding files at its root, laid out as Zakuro's builder
// lays them out (its romfs_build.rs): the root, a nameless content directory,
// the files' data 16-aligned after the metadata.
std::vector<uint8_t> romfs(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
  constexpr uint32_t kInvalid = 0xFFFFFFFF;
  auto utf16 = [](const std::string& name) {
    std::vector<uint8_t> out;
    for (char ch : name) out.push_back(static_cast<uint8_t>(ch)), out.push_back(0);
    return out;
  };
  auto align = [](uint32_t v, uint32_t a) { return (v + a - 1) / a * a; };
  auto hash = [](uint32_t parent, const std::string& name) {
    uint32_t h = parent ^ 123456789u;
    for (char ch : name) h = (h >> 5 | h << 27) ^ static_cast<uint8_t>(ch);
    return h;
  };
  auto buckets = [](size_t entries) {
    uint32_t count = static_cast<uint32_t>(std::max<size_t>(entries, 1));
    if (count < 3) return 3u;
    if (count < 19) return count | 1;
    while (count % 2 == 0 || count % 3 == 0 || count % 5 == 0 || count % 7 == 0 || count % 11 == 0 ||
           count % 13 == 0 || count % 17 == 0)
      ++count;
    return count;
  };
  auto put = [](std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  };
  auto put_name = [&](std::vector<uint8_t>& out, const std::string& name) {
    const auto bytes = utf16(name);
    put(out, static_cast<uint32_t>(bytes.size()));
    out.insert(out.end(), bytes.begin(), bytes.end());
    while (out.size() % 4) out.push_back(0);
  };
  // two directories: the root (offset 0) and the content root (offset 0x18), both nameless
  const uint32_t content = 0x18, dir_meta_size = 0x30;
  std::vector<uint32_t> file_offsets;
  uint32_t file_meta_size = 0;
  for (auto& f : files) file_offsets.push_back(file_meta_size), file_meta_size += 0x20 + align(uint32_t(utf16(f.first).size()), 4);
  const uint32_t dir_buckets = buckets(2), file_buckets = buckets(files.size());
  std::vector<uint32_t> dir_hash(dir_buckets, kInvalid), file_hash(file_buckets, kInvalid);
  std::vector<uint8_t> dir_meta, file_meta, data;
  const uint32_t dir_offsets[2] = {0, content};
  for (int d = 0; d < 2; ++d) {
    const uint32_t bucket = hash(0, "") % dir_buckets, next_hash = dir_hash[bucket];
    dir_hash[bucket] = dir_offsets[d];
    put(dir_meta, 0);        // parent: the root
    put(dir_meta, kInvalid); // next sibling
    put(dir_meta, d == 0 ? content : kInvalid);
    put(dir_meta, d == 1 && !files.empty() ? 0u : kInvalid);
    put(dir_meta, next_hash);
    put_name(dir_meta, "");
  }
  for (size_t i = 0; i < files.size(); ++i) {
    while (data.size() % 16) data.push_back(0);
    const uint64_t offset = data.size(), size = files[i].second.size();
    data.insert(data.end(), files[i].second.begin(), files[i].second.end());
    const uint32_t bucket = hash(content, files[i].first) % file_buckets, next_hash = file_hash[bucket];
    file_hash[bucket] = file_offsets[i];
    put(file_meta, content);
    put(file_meta, i + 1 < files.size() ? file_offsets[i + 1] : kInvalid);
    put(file_meta, uint32_t(offset)), put(file_meta, uint32_t(offset >> 32));
    put(file_meta, uint32_t(size)), put(file_meta, uint32_t(size >> 32));
    put(file_meta, next_hash);
    put_name(file_meta, files[i].first);
  }
  const uint32_t dir_hash_offset = 0x28, dir_meta_offset = dir_hash_offset + dir_buckets * 4;
  const uint32_t file_hash_offset = dir_meta_offset + dir_meta_size, file_meta_offset = file_hash_offset + file_buckets * 4;
  const uint32_t file_data_offset = align(file_meta_offset + file_meta_size, 16);
  std::vector<uint8_t> out;
  for (uint32_t v : {0x28u, dir_hash_offset, dir_buckets * 4, dir_meta_offset, dir_meta_size, file_hash_offset,
                     file_buckets * 4, file_meta_offset, file_meta_size, file_data_offset})
    put(out, v);
  for (uint32_t v : dir_hash) put(out, v);
  out.insert(out.end(), dir_meta.begin(), dir_meta.end());
  for (uint32_t v : file_hash) put(out, v);
  out.insert(out.end(), file_meta.begin(), file_meta.end());
  out.resize(file_data_offset, 0);
  out.insert(out.end(), data.begin(), data.end());
  return out;
}

void reply_handle(uint32_t* c, uint32_t command, uint32_t handle) {
  c[0] = header(command, 1, 2);
  c[1] = kOk;
  c[2] = 0x10; // one handle, moved
  c[3] = handle;
}

} // namespace

namespace {
void static_buffer(Kernel& kernel, Thread& thread, uint32_t id, uint32_t& address, uint32_t& capacity);
uint32_t static_descriptor(uint32_t size, uint32_t id);
std::vector<uint8_t> owner_mii();

uint16_t crc16(const uint8_t* bytes, size_t size) { // CCITT (0x1021, from 0), as the Mii data's
  uint16_t crc = 0;
  for (size_t i = 0; i < size; ++i) {
    crc ^= uint16_t(bytes[i] << 8);
    for (int b = 0; b < 8; ++b) crc = crc & 0x8000 ? uint16_t(crc << 1 ^ 0x1021) : uint16_t(crc << 1);
  }
  return crc;
}

// A save's secure values (anti-rollback, FS's Set/GetSaveDataSecureValue): kept by the console outside the save, here
// next to it, <save>.secure, records of {slot, 0, value lo, value hi}; a save's working copy (.work) shares its save's
std::filesystem::path secure_file(std::filesystem::path save) {
  if (save.extension() == ".work") save.replace_extension();
  return save.string() + ".secure";
}

bool secure_get(const std::filesystem::path& save, uint32_t slot, uint64_t& value) {
  std::ifstream in(secure_file(save), std::ios::binary);
  for (uint32_t r[4]; in.read(reinterpret_cast<char*>(r), sizeof r);)
    if (r[0] == slot) return value = r[2] | uint64_t{r[3]} << 32, true;
  return false;
}

void secure_set(const std::filesystem::path& save, uint32_t slot, uint64_t value) {
  std::vector<uint32_t> records;
  {
    std::ifstream in(secure_file(save), std::ios::binary);
    for (uint32_t r[4]; in.read(reinterpret_cast<char*>(r), sizeof r);)
      if (r[0] != slot) records.insert(records.end(), r, r + 4);
  }
  records.insert(records.end(), {slot, 0u, uint32_t(value), uint32_t(value >> 32)});
  std::ofstream(secure_file(save), std::ios::binary)
      .write(reinterpret_cast<const char*>(records.data()), std::streamsize(records.size() * 4));
}

// The console's Mii database (CFL_DB.dat of the shared extra data F000000B), the owner's Mii its first: the games'
// Mii library reads the "personal Mii" there (Super Mario Maker stops without one). Laid out as that library
// writes an empty one (compared byte for byte): "CFOG", 100 Miis of 0x5C from 8, "CFHE" and 3000 empty links,
// a CRC at C81E; "CFRA" and its CRC at E4BE. One the owner already has is kept; an empty first place is filled.
void ensure_mii_database(const std::filesystem::path& folder) {
  constexpr size_t kSize = 0x4BD20, kMiis = 8, kLinks = 0x23F8, kCrc = 0xC81E, kSecond = 0xC820, kSecondCrc = 0xE4BE;
  const std::filesystem::path path = folder / "CFL_DB.dat";
  std::vector<uint8_t> d;
  {
    std::ifstream in(path, std::ios::binary);
    d.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  if (d.size() < kSecond || std::memcmp(d.data(), "CFOG", 4) != 0) {
    d.assign(kSize, 0);
    static const uint8_t head[8] = {'C', 'F', 'O', 'G', 0, 1, 0, 0};
    std::memcpy(d.data(), head, 8);
    static const uint8_t links[8] = {'C', 'F', 'H', 'E', 0xFF, 0xFF, 0xFF, 0xFF};
    std::memcpy(d.data() + kLinks, links, 8);
    for (size_t i = 0; i < 3000; ++i) d[kLinks + 8 + i * 14 + 10] = d[kLinks + 8 + i * 14 + 12] = 0xFF, d[kLinks + 8 + i * 14 + 11] = d[kLinks + 8 + i * 14 + 13] = 0x7F;
    std::memcpy(d.data() + kSecond, "CFRA", 4);
    const uint16_t second = crc16(d.data() + kSecond, kSecondCrc - kSecond);
    d[kSecondCrc] = uint8_t(second >> 8), d[kSecondCrc + 1] = uint8_t(second);
  } else if (d[kMiis] != 0) {
    return; // a Mii there already
  }
  const std::vector<uint8_t> mii = owner_mii();
  std::memcpy(d.data() + kMiis, mii.data(), 0x5C);
  const uint16_t first = crc16(d.data(), kCrc);
  d[kCrc] = uint8_t(first >> 8), d[kCrc + 1] = uint8_t(first);
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
}
} // namespace

bool Services::handle(Kernel& kernel, Thread& thread, const std::string& service, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  if (service == "ldr:ro") return ldr_ro(kernel, c);
  if (service == "cam:u") return camera(kernel, c);
  // the infrared port, for the Circle Pad Pro: a console with nothing plugged, which never connects
  if (service == "ir:USER") {
    switch (command) {
    case 0x0018: { // InitializeIrNopShared(sizes x5, baud rate, handle descriptor, shared memory)
      if (auto o = kernel.resolve(c[8]); o && o->kind == Object::Kind::SharedMemory) {
        const auto& block = static_cast<const SharedMemory&>(*o);
        const uint32_t at = block.mapped_at ? block.mapped_at : block.own_address;
        if (at) kernel.memory().write(at + 0x0E, "\1", 1); // the header's "initialized"
      }
      reply(c, command);
      return true;
    }
    case 0x000A: case 0x000B: case 0x000C: { // GetReceiveEvent, GetSendEvent, GetConnectionStatusEvent
      auto& event = ir_events_[command - 0x000A];
      if (!event) event = std::make_shared<Event>();
      c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0, c[3] = kernel.add_handle(event);
      return true;
    }
    // FinalizeIrNop, clear the buffers, RequireConnection (it never comes: the game's wait times out), AutoConnection,
    // AnyConnection, Disconnect, ReleaseReceivedData, SetOwnMachineId
    case 0x0002: case 0x0003: case 0x0004: case 0x0006: case 0x0007: case 0x0008: case 0x0009: case 0x0019: case 0x001A:
      reply(c, command);
      return true;
    default: return false;
    }
  }
  if (service == "nfc:u" || service == "nfc:m") return nfc(kernel, thread, c); // the amiibo reader
  if (service == "plg:ldr") return plgldr(kernel, c);                           // Luma3DS's plugin loader
  // ps:ps EncryptDecryptAes(size, size, IV, algorithm, key type, input, output): the console's AES engine, with the
  // keys of the player's own console (aes_keys.txt); CTGP-7's plugin unpacks its code so
  if (service == "ps:ps" && c[0] == header(4, 8, 4)) return ps_aes(kernel, c);
  // the Wi-Fi of a console out of reach of any: ConnectAsync and CloseAsync end at once (their event, which Miitopia waited
  // for for ever), and the connection's result is that there is none
  if (service == "ac:u" || service == "ac:i") {
    if (command == 0x0005) {
      c[0] = header(command, 1, 0), c[1] = 0xE0A09D2E; // not connected
      return true;
    }
    if (command != 0x0004 && command != 0x0008) return false;
    if (auto o = kernel.resolve(c[4]); o && o->kind == Object::Kind::Event) kernel.signal(static_cast<Event&>(*o));
    reply(c, command);
    return true;
  }
  if (service == "Loader" && c[0] == header(0x100, 0, 0)) { // Luma3DS's loader: DisableNextGamePatch
    next_game_unpatched_ = true;
    c[0] = header(0x100, 1, 0), c[1] = kOk;
    return true;
  }
  if (service == "srv:") {
    switch (command) {
    case 0x0001: reply(c, command); return true; // RegisterClient
    case 0x0002: {                                // EnableNotification: one semaphore, the same handle each time
      if (!notification_) {
        auto s = std::make_shared<Semaphore>();
        s->max = 16;
        notification_ = kernel.add_handle(s);
      }
      reply_handle(c, command, notification_);
      return true;
    }
    case 0x0005: { // GetServiceHandle(name, name, length, flags)
      char name[9] = {};
      std::memcpy(name, c + 1, 8);
      name[std::min<uint32_t>(c[3], 8)] = 0;
      reply_handle(c, command, kernel.add_handle(std::make_shared<Session>(Object::Kind::Session, name)));
      return true;
    }
    case 0x0009: // Subscribe
    case 0x000A: reply(c, command); return true;      // Unsubscribe
    case 0x000B: reply(c, command, {0}); return true; // ReceiveNotification: none
    case 0x000E: reply(c, command, {1}); return true; // IsServiceRegistered
    default: return false;
    }
  }
  if (service == "APT:U" || service == "APT:A" || service == "APT:S") return apt(kernel, thread, c);
  if (service == "cfg:u" || service == "cfg:s" || service == "cfg:i") return cfg(kernel, c);
  if (service == "cecd:u") return cecd(kernel, c);
  if (service == "hid:USER" || service == "hid:SPVR") return hid(kernel, c);
  if (service == "FSDir") {
    auto session = kernel.resolve(thread.ctx.r[0]);
    if (!session) return false;
    const uint32_t asked = c[1];
    const bool done = fs_directory(kernel, static_cast<Session&>(*session).sub, c);
    static const bool log = std::getenv("CTRN_FS_LOG") != nullptr;
    if (log) std::printf("[fs] directory %u command %04x (%08x) -> %08x %08x%c", static_cast<Session&>(*session).sub, command, asked, c[1], c[2], 10);
    return done;
  }
  if (service == "FSFile") {
    auto session = kernel.resolve(thread.ctx.r[0]);
    if (!session) return false;
    const uint32_t asked[4] = {c[1], c[2], c[3], c[4]};
    const bool done = fs_file(kernel, static_cast<Session&>(*session).sub, c);
    static const bool log = std::getenv("CTRN_FS_LOG") != nullptr; // what the game did with each file, and the answer
    if (log) std::printf("[fs] file %u command %04x (%08x %08x %08x %08x) -> %08x %08x%c", static_cast<Session&>(*session).sub, command, asked[0], asked[1], asked[2], asked[3], c[1], c[2], 10);
    return done;
  }
  // fs: the game's RomFS and ExeFS (in the ROM), its save data and shared extra data (on the host)
  if (service == "fs:USER") {
    static const bool log = std::getenv("CTRN_FS_LOG") != nullptr;
    if (log) std::printf("[fs] command %04x (%08x %08x %08x %08x %08x %08x)%c", command, c[1], c[2], c[3], c[4], c[5], c[6], 10);
    switch (command) {
    case 0x0801: case 0x0861: case 0x0840: case 0x085A: case 0x085D:
      reply(c, command);
      return true;
    case 0x0812: reply(c, command, {512u << 20, 0}); return true;                 // GetFreeBytes
    case 0x0813: reply(c, command, {0}); return true;                             // GetCardType
    case 0x0814: case 0x0815: case 0x0849: reply(c, command, {0x200, 0x4000, 0x80000, 0x80000}); return true;
    case 0x0817: case 0x0818: case 0x0821: case 0x083D: reply(c, command, {1}); return true;
    case 0x0862: fs_priority_ = c[1], reply(c, command); return true;
    // the save's anti-rollback values (secure_get): SetThisSaveDataSecureValue(slot, value) and Get(slot), the game's own
    // save; SetSaveDataSecureValue(archive, slot, value, flush) and Get(archive, slot), an open save's. Get answers
    // exists, not a game card's, the value (0 when never set)
    case 0x086E: secure_set(save_root(), c[1], c[2] | uint64_t{c[3]} << 32), reply(c, command); return true;
    case 0x0875: case 0x0876: {
      const auto found = archives_.find(c[1] | uint64_t{c[2]} << 32);
      if (found == archives_.end() || found->second == kSelfNcch) {
        c[0] = header(command, 1, 0), c[1] = 0xC8804465; // an invalid archive handle
        return true;
      }
      if (command == 0x0875) {
        secure_set(found->second, c[3], c[4] | uint64_t{c[5]} << 32), reply(c, command);
        return true;
      }
      uint64_t value = 0;
      const bool exists = secure_get(found->second, c[3], value);
      reply(c, command, {exists, 0, uint32_t(value), uint32_t(value >> 32)});
      return true;
    }
    case 0x086F: {
      uint64_t value = 0;
      const bool exists = secure_get(save_root(), c[1], value);
      reply(c, command, {exists, 0, uint32_t(value), uint32_t(value >> 32)});
      return true;
    }
    case 0x080C: { // OpenArchive(archive, path type, path size, <path>)
      uint32_t path[3] = {};
      kernel.memory().read(c[5], path, std::min<uint32_t>(c[3], sizeof path));
      if (c[1] == 3) { // SelfNCCH: the game's own RomFS, opened as a file below
        const uint64_t handle = next_archive_++;
        archives_[handle] = kSelfNcch;
        c[0] = header(command, 3, 0), c[1] = kOk, c[2] = uint32_t(handle), c[3] = uint32_t(handle >> 32);
        return true;
      }
      // the save data: the game's own (4), or another title's by binary path {media, id}: 0x567890B2 with the
      // whole title id, 0x567890B4 with its unique id (a title of the 00040000 kind)
      if (c[1] == 4 || c[1] == 0x567890B2 || c[1] == 0x567890B4) {
        uint64_t id = program_id;
        if (c[1] != 4) {
          std::printf("[host] fs: save data of another title, archive %08x path %08x %08x %08x\n", c[1], path[0], path[1], path[2]);
          if (c[2] != 2 || c[3] != 12) {
            c[0] = header(command, 1, 0), c[1] = 0xE0E046BE; // an invalid path
            return true;
          }
          id = c[1] == 0x567890B4 ? 0x0004000000000000ull | uint64_t{path[1]} << 8 : path[1] | uint64_t{path[2]} << 32;
          if (path[0] != 1 && path[0] != 2) { // neither the SD card nor a game card
            c[0] = header(command, 1, 0), c[1] = 0xE0C046F8;
            return true;
          }
        }
        const std::filesystem::path root = save_root(id);
        std::error_code ignored;
        save_recover(root);
        if (!std::filesystem::is_directory(root, ignored)) {
          c[0] = header(command, 1, 0), c[1] = 0xC8A04554; // not formatted: the game formats it
          return true;
        }
        // its data kept twice (the format's last byte): the game is given a copy, the save's own at a commit
        // (save_commit); a copy another archive has open already is that one
        std::filesystem::path opened = root;
        uint32_t format_info[4] = {};
        std::ifstream format(root.string() + ".format", std::ios::binary);
        if (format.read(reinterpret_cast<char*>(format_info), sizeof format_info) && (format_info[3] & 0xFF)) {
          opened = root.string() + ".work";
          if (std::none_of(archives_.begin(), archives_.end(), [&](const auto& a) { return a.second == opened; })) {
            std::filesystem::remove_all(opened, ignored);
            std::filesystem::copy(root, opened, std::filesystem::copy_options::recursive, ignored);
          }
          if (!std::filesystem::is_directory(opened, ignored)) opened = root; // no copy could be made: the save itself
        }
        const uint64_t handle = next_archive_++;
        archives_[handle] = opened;
        c[0] = header(command, 3, 0), c[1] = kOk, c[2] = uint32_t(handle), c[3] = uint32_t(handle >> 32);
        return true;
      }
      if (c[1] == 9 || c[1] == 0xA) { // the SD card (0xA write-only): a directory of the host, always there
        const char* user = std::getenv("CTRN_USER_DIR");
        const std::filesystem::path root = std::filesystem::path(user ? user : "user") / "sdmc";
        std::error_code ignored;
        std::filesystem::create_directories(root, ignored);
        const uint64_t handle = next_archive_++;
        archives_[handle] = root;
        c[0] = header(command, 3, 0), c[1] = kOk, c[2] = uint32_t(handle), c[3] = uint32_t(handle >> 32);
        return true;
      }
      if (c[1] != 6 && c[1] != 7) return false; // other archives: not native yet
      // extra data, the game's own (6) or shared (7): media, then the 64-bit id
      const std::filesystem::path root = extdata_root(c[1] == 7, path[1] | uint64_t{path[2]} << 32);
      std::error_code ignored;
      if (!std::filesystem::is_directory(root, ignored)) {
        // never created on this console: a game's own is "not found" (Mario vs. Donkey Kong took "not formatted" for
        // corrupted extra data and asked to replace it), shared extra data "not formatted"
        if (path[1] != 0xF000000B) {
          c[0] = header(command, 1, 0), c[1] = c[1] == 6 ? 0xC8A04478 : 0xC8A04554;
          return true;
        }
        // the play coins every console has: 42 coins, no steps, as a console that never walked
        std::filesystem::create_directories(root, ignored);
        std::ofstream(root.string() + ".format", std::ios::binary).write("\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16);
        const uint8_t coins[20] = {0x00, 0x4F, 0, 0, 42, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xDE, 0x07, 12, 29};
        std::ofstream(root / "gamecoin.dat", std::ios::binary).write(reinterpret_cast<const char*>(coins), sizeof coins);
      }
      if (path[1] == 0xF000000B) ensure_mii_database(root);
      const uint64_t handle = next_archive_++;
      archives_[handle] = root;
      c[0] = header(command, 3, 0), c[1] = kOk, c[2] = uint32_t(handle), c[3] = uint32_t(handle >> 32);
      return true;
    }
    case 0x0803: { // OpenFileDirectly(transaction, archive, archive path type, size, file path type, size, flags, attributes, <archive path>, <file path>)
      kernel.delay_reply(kOpenRomFsNs); // the game's or a system title's NCCH
      uint32_t archive_path[4] = {}, file_path[5] = {};
      kernel.memory().read(c[10], archive_path, std::min<uint32_t>(c[4], sizeof archive_path));
      kernel.memory().read(c[12], file_path, std::min<uint32_t>(c[6], sizeof file_path));
      if (c[2] == 3) { // SelfNCCH, the game itself: its 12-byte binary file path as OpenFile's below
        if (c[5] != 2 || c[6] != 12) {
          std::printf("[host] fs: SelfNCCH opened with file path type %u size %u (%08x %08x %08x %08x %08x), archive "
                      "path type %u size %u\n", c[5], c[6], file_path[0], file_path[1], file_path[2], file_path[3],
                      file_path[4], c[3], c[4]);
          return false;
        }
        char exefs_name[9] = {};
        std::memcpy(exefs_name, file_path + 1, 8);
        HostFile rom;
        if (!section_in_rom(file_path[0], exefs_name, rom)) {
          std::printf("[host] fs: SelfNCCH section %08x (%08x %08x) not in the ROM\n", file_path[0], file_path[1],
                      file_path[2]);
          return false;
        }
        const uint32_t id = next_file_++;
        files_[id] = rom;
        auto session = std::make_shared<Session>(Object::Kind::Session, "FSFile");
        session->sub = id;
        c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
        return true;
      }
      if (c[2] == 9) { // the SD card, as OpenArchive's and OpenFile's below (homebrew reads its files this way)
        const char* user = std::getenv("CTRN_USER_DIR");
        const std::filesystem::path file = std::filesystem::path(user ? user : "user") / "sdmc" / read_path(kernel, c[5], c[6], c[12]);
        std::error_code ignored;
        if (std::filesystem::is_directory(file, ignored)) { // a folder is not a file (CTGP-7's plugin asks it)
          c[0] = header(command, 1, 0), c[1] = 0xC92044FA;
          return true;
        }
        if (!std::filesystem::exists(file, ignored)) {
          if (!(c[7] & 4)) { // no create flag
            c[0] = header(command, 1, 0), c[1] = 0xC8804470;
            return true;
          }
          std::filesystem::create_directories(file.parent_path(), ignored);
          std::ofstream(file, std::ios::binary);
        }
        const uint32_t id = next_file_++;
        files_[id] = {file};
        auto session = std::make_shared<Session>(Object::Kind::Session, "FSFile");
        session->sub = id;
        c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
        return true;
      }
      // the console's system titles (NCCH archive, NAND, a RomFS): from CTRN_SYSDATA below; without it the Mii
      // data is an empty CFL_Res.dat (titles start, with no Mii to draw) and the others empty files
      // the media type is the low byte (titles leave the rest unset)
      // a title's add-on content (0004008C) not installed: not found, as for a player without the DLC (Smash
      // looks for it at its start and goes on without)
      if (c[2] == 0x2345678A && archive_path[1] == 0x0004008C) {
        c[0] = header(command, 1, 0), c[1] = 0xC8804478; // FS: not found
        return true;
      }
      if (c[2] != 0x2345678A || (archive_path[2] & 0xFF) != 0 || file_path[0] != 0) {
        std::printf("[host] fs: a system file not native yet: archive %08x path %08x %08x %08x %08x, file %08x %08x %08x\n",
                    c[2], archive_path[0], archive_path[1], archive_path[2], archive_path[3], file_path[0], file_path[1],
                    file_path[2]);
        return false;
      }
      // the title's RomFS: <title id>.romfs in one of CTRN_SYSDATA's folders (the owner's dump of their console
      // first, then the open-source stand-ins of sysdata/, as Azahar serves when the console's are missing)
      std::vector<uint8_t> data;
      if (const char* folders = std::getenv("CTRN_SYSDATA")) {
        char name[32];
        std::snprintf(name, sizeof name, "%08X%08X.romfs", archive_path[1], archive_path[0]);
        std::string list = folders;
        for (size_t at = 0; data.empty() && at <= list.size();) {
          const size_t end = std::min(list.find(';', at), list.size());
          std::ifstream in(std::filesystem::path(list.substr(at, end - at)) / name, std::ios::binary);
          data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
          at = end + 1;
        }
        static std::set<std::string> told;
        if (told.insert(name).second) std::printf("[host] system data %s: %zu bytes\n", name, data.size());
      }
      if (data.empty() && archive_path[1] == 0x0004009B && archive_path[0] == 0x00010202)
        data = romfs({{"CFL_Res.dat", std::vector<uint8_t>(0x1000)}});
      const uint32_t id = next_file_++;
      memory_files_[id] = std::move(data);
      auto session = std::make_shared<Session>(Object::Kind::Session, "FSFile");
      session->sub = id;
      c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
      return true;
    }
    case 0x0802: { // OpenFile(transaction, archive, path type, path size, flags, attributes, <path>)
      const uint64_t archive = c[2] | uint64_t{c[3]} << 32;
      const auto found = archives_.find(archive);
      if (found == archives_.end()) return false;
      kernel.delay_reply(found->second == kSelfNcch                                         ? kOpenRomFsNs
                         : found->second.parent_path().parent_path().filename() == "extdata" ? kOpenExtDataNs
                                                                                              : kOpenSdNs);
      const uint32_t flags = c[6];
      if (found->second == kSelfNcch) { // a 12-byte binary path, its first word 0: the RomFS, from its level 3
        // a 12-byte binary path: kind 0 the RomFS (from its level 3), kind 2 an ExeFS file by name
        if (c[4] != 2 || c[5] != 12) return false;
        const uint32_t kind = kernel.memory().read32(c[9]);
        char exefs_name[9] = {};
        kernel.memory().read(c[9] + 4, exefs_name, 8);
        HostFile rom;
        if (!section_in_rom(kind, exefs_name, rom)) return false;
        const uint32_t id = next_file_++;
        files_[id] = rom;
        auto session = std::make_shared<Session>(Object::Kind::Session, "FSFile");
        session->sub = id;
        c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
        return true;
      }
      const std::filesystem::path file = found->second / read_path(kernel, c[4], c[5], c[9]);
      std::error_code ignored;
      // a folder is not a file: the SD card's result
      // shortcut: the same for the other archives, upgrade when a game tells them apart
      if (std::filesystem::is_directory(file, ignored)) {
        c[0] = header(command, 1, 0), c[1] = 0xC92044FA;
        return true;
      }
      if (!std::filesystem::exists(file, ignored)) {
        if (!(flags & 4)) { // no create flag
          c[0] = header(command, 1, 0), c[1] = 0xC8804470;
          return true;
        }
        std::ofstream(file, std::ios::binary);
      }
      const uint32_t id = next_file_++;
      files_[id] = {file};
      auto session = std::make_shared<Session>(Object::Kind::Session, "FSFile");
      session->sub = id;
      c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
      return true;
    }
    case 0x0808: { // CreateFile(transaction, archive, path type, path size, attributes, size, <path>)
      const auto found = archives_.find(c[2] | uint64_t{c[3]} << 32);
      if (found == archives_.end()) return false;
      const std::filesystem::path file = found->second / read_path(kernel, c[4], c[5], c[10]);
      std::error_code ignored;
      if (std::filesystem::exists(file, ignored)) {
        c[0] = header(command, 1, 0), c[1] = 0xC82044B4; // already exists
        return true;
      }
      std::ofstream(file, std::ios::binary);
      std::filesystem::resize_file(file, c[7] | uint64_t{c[8]} << 32, ignored);
      reply(c, command);
      return true;
    }
    case 0x0804: { // DeleteFile(transaction, archive, path type, path size, <path>)
      const auto found = archives_.find(c[2] | uint64_t{c[3]} << 32);
      if (found == archives_.end()) return false;
      std::error_code missing;
      if (!std::filesystem::remove(found->second / read_path(kernel, c[4], c[5], c[7]), missing)) {
        c[0] = header(command, 1, 0), c[1] = 0xC8804470;
        return true;
      }
      reply(c, command);
      return true;
    }
    case 0x0809: // CreateDirectory(transaction, archive, path type, path size, attributes, <path>)
    case 0x0806: // DeleteDirectory(transaction, archive, path type, path size, <path>)
    case 0x0807: { // DeleteDirectoryRecursively
      const auto found = archives_.find(c[2] | uint64_t{c[3]} << 32);
      if (found == archives_.end() || found->second == kSelfNcch) return false;
      const std::filesystem::path path = found->second / read_path(kernel, c[4], c[5], command == 0x0809 ? c[8] : c[7]);
      std::error_code error;
      bool done;
      if (command == 0x0809) done = !std::filesystem::exists(path, error) && std::filesystem::create_directory(path, error);
      else if (command == 0x0806) done = std::filesystem::remove(path, error);
      else done = std::filesystem::remove_all(path, error) > 0;
      if (!done) {
        c[0] = header(command, 1, 0), c[1] = command == 0x0809 ? 0xC82044BE : 0xC8804471; // exists / not found
        return true;
      }
      reply(c, command);
      return true;
    }
    case 0x0805: // RenameFile(transaction, archive, path type, size, archive, path type, size, <path>, <path>)
    case 0x080A: { // RenameDirectory
      const auto from = archives_.find(c[2] | uint64_t{c[3]} << 32), to = archives_.find(c[6] | uint64_t{c[7]} << 32);
      if (from == archives_.end() || to == archives_.end() || from->second == kSelfNcch) return false;
      std::error_code error;
      std::filesystem::rename(from->second / read_path(kernel, c[4], c[5], c[11]),
                              to->second / read_path(kernel, c[8], c[9], c[13]), error);
      if (error) {
        c[0] = header(command, 1, 0), c[1] = 0xC8804470;
        return true;
      }
      reply(c, command);
      return true;
    }
    case 0x080D: { // ControlArchive(archive, action, sizes, <buffers>): action 0 commits the save
      if (const auto found = archives_.find(c[1] | uint64_t{c[2]} << 32);
          found != archives_.end() && c[3] == 0 && found->second.extension() == ".work")
        save_commit(found->second);
      uint32_t descriptors[4];
      for (int i = 0; i < 4; ++i) descriptors[i] = c[6 + i];
      c[0] = header(command, 1, 4), c[1] = kOk;
      for (int i = 0; i < 4; ++i) c[2 + i] = descriptors[i];
      return true;
    }
    case 0x080E: archives_.erase(c[1] | uint64_t{c[2]} << 32), reply(c, command); return true; // CloseArchive
    case 0x080B: { // OpenDirectory(archive, path type, path size, <path>)
      const auto found = archives_.find(c[1] | uint64_t{c[2]} << 32);
      if (found == archives_.end() || found->second == kSelfNcch) return false;
      const std::filesystem::path path = found->second / read_path(kernel, c[3], c[4], c[6]);
      std::error_code ignored;
      if (!std::filesystem::is_directory(path, ignored)) {
        c[0] = header(command, 1, 0), c[1] = 0xC8804471; // path not found
        return true;
      }
      HostDirectory directory;
      for (const auto& entry : std::filesystem::directory_iterator(path, ignored)) directory.entries.push_back(entry);
      const uint32_t id = next_file_++;
      directories_[id] = std::move(directory);
      auto session = std::make_shared<Session>(Object::Kind::Session, "FSDir");
      session->sub = id;
      c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
      return true;
    }
    case 0x0845: { // GetFormatInfo(archive, path type, path size, <path>): the save data, or extra data (6, 7)
      if (c[1] != 4 && c[1] != 6 && c[1] != 7) return false;
      uint32_t path[3] = {};
      kernel.memory().read(c[5], path, std::min<uint32_t>(c[3], sizeof path));
      const std::filesystem::path root = c[1] == 4 ? save_root() : extdata_root(c[1] == 7, path[1] | uint64_t{path[2]} << 32);
      uint32_t info[4] = {};
      std::ifstream format(root.string() + ".format", std::ios::binary);
      std::error_code ignored;
      if (!format.read(reinterpret_cast<char*>(info), sizeof info) || !std::filesystem::is_directory(root, ignored)) {
        c[0] = header(command, 1, 0), c[1] = 0xC8A04554;
        return true;
      }
      reply(c, command, {info[0], info[1], info[2], info[3] & 0xFF}); // size, directories, files, duplicate
      return true;
    }
    case 0x084C:   // FormatSaveData(archive, path type, path size, blocks, directories, files, buckets x2, duplicate, <path>)
    case 0x080F: { // FormatThisUserSaveData(blocks, directories, files, buckets x2, duplicate): the same, its own
      if (command == 0x084C && c[1] != 4) return false;
      const uint32_t* a = command == 0x084C ? c + 4 : c + 1; // from the block count on
      const std::filesystem::path root = save_root();
      std::error_code ignored;
      std::filesystem::remove_all(root, ignored);
      std::filesystem::remove_all(root.string() + ".work", ignored); // the game's copy of the save it had (save_commit)
      std::filesystem::create_directories(root, ignored);
      // as Zakuro keeps it: size in bytes, directories, files, duplicate
      const uint32_t info[4] = {a[0] * 512, a[1], a[2], a[5] & 0xFF};
      std::ofstream(root.string() + ".format", std::ios::binary).write(reinterpret_cast<const char*>(info), sizeof info);
      reply(c, command);
      return true;
    }
    case 0x0830: // CreateExtSaveData before 4.x (media, id low, id high, icon size, directories, files, <icon>)
    case 0x0851: { // CreateExtSaveData(media, id low, id high, _, directories, files, size x2, icon size, <icon>)
      const std::filesystem::path root = extdata_root(false, c[2] | uint64_t{c[3]} << 32);
      std::error_code ignored;
      std::filesystem::create_directories(root, ignored);
      const uint32_t info[4] = {0, c[5], c[6], 0}; // the info is 4 words: media, the 64-bit id, one unknown
      std::ofstream(root.string() + ".format", std::ios::binary).write(reinterpret_cast<const char*>(info), sizeof info);
      reply(c, command);
      return true;
    }
    case 0x0852: { // DeleteExtSaveData(media, _, id low, id high, _)
      const std::filesystem::path root = extdata_root(false, c[2] | uint64_t{c[3]} << 32);
      std::error_code ignored;
      std::filesystem::remove_all(root, ignored);
      std::filesystem::remove(root.string() + ".format", ignored);
      reply(c, command);
      return true;
    }
    case 0x0863: reply(c, command, {fs_priority_}); return true;
    default: return false;
    }
  }
  // daemons and the microphone: nothing to do offline, without a microphone (as Zakuro)
  if (service == "err:f" && command == 0x0001) { // ThrowFatalError(type, result, pc, process, title, app title, ...)
    char why[160];
    std::snprintf(why, sizeof why, "the game threw a fatal error: type %u, result %08x, at %08x", c[1] & 0xFF, c[2], c[3]);
    kernel.stop(why);
    reply(c, command);
    return true;
  }
  // ptm: the power and the pedometer of a console on its charger, lid open, that has counted no step. Answered
  // "neutrally" a battery level of 0 and a closed lid were told, and the step history's buffer was left as it was
  if (service == "ptm:u" || service == "ptm:sysm" || service == "ptm:gets" || service == "ptm:play") {
    switch (command) {
    case 0x0005: reply(c, command, {1}); return true; // GetAdapterState: plugged in
    case 0x0006: reply(c, command, {1}); return true; // GetShellState: open
    case 0x0007: reply(c, command, {5}); return true; // GetBatteryLevel: full
    case 0x0008: reply(c, command, {0}); return true; // GetBatteryChargeState: not charging
    case 0x0009: reply(c, command, {0}); return true; // GetPedometerState: not counting
    case 0x000B: { // GetStepHistory(hours, start time; mapped buffer of a u16 an hour)
      const std::vector<uint8_t> none(std::min<uint32_t>(c[1], 0x1000) * 2, 0);
      if (!none.empty()) kernel.memory().write(c[5], none.data(), static_cast<uint32_t>(none.size()));
      reply(c, command);
      return true;
    }
    case 0x000C: reply(c, command, {0}); return true; // GetTotalStepCount
    default: return false;
    }
  }
  if (service == "ndm:u") {
    switch (command) {
    case 0x0001: case 0x0002: case 0x0006: case 0x0007: case 0x0008: case 0x0009: case 0x000A: case 0x000E:
    case 0x0014: reply(c, command); return true;
    default: return false;
    }
  }
  // frd: the console's friend list, never online: the owner's own data, no friends
  if (service == "frd:u" || service == "frd:a") {
    uint32_t address, capacity;
    switch (command) {
    case 0x0001: case 0x0002: reply(c, command, {0}); return true;       // HasLoggedIn, IsOnline: no
    case 0x0005: reply(c, command, {0, 0, 0, 0}); return true;          // GetMyFriendKey: never registered online
    case 0x0007: reply(c, command, {region | uint32_t{country()} << 8 | uint32_t{language} << 24, 1}); return true; // GetMyProfile: region, country, area, language; platform
    case 0x0008: case 0x0011: { // GetMyPresence, GetFriendKeyList(_, count): an empty presence, no friend
      static_buffer(kernel, thread, 0, address, capacity);
      const uint32_t size = std::min(command == 0x0008 ? 0x12Cu : c[2] * 16, capacity);
      if (size) kernel.memory().write(address, std::vector<uint8_t>(size).data(), size);
      if (command == 0x0008) c[0] = header(command, 1, 2), c[2] = static_descriptor(size, 0), c[3] = address;
      else c[0] = header(command, 2, 2), c[2] = 0, c[3] = static_descriptor(size, 0), c[4] = address;
      c[1] = kOk;
      return true;
    }
    case 0x0009: { // GetMyScreenName: the user's name (cfg's), 11 UTF-16 units
      const char name[] = "Player";
      c[0] = header(command, 7, 0), c[1] = kOk;
      for (int i = 2; i < 8; ++i) c[i] = 0;
      for (size_t i = 0; i + 1 < sizeof name; ++i) c[2 + i / 2] |= uint32_t(uint8_t(name[i])) << (i % 2 * 16);
      return true;
    }
    case 0x000A: { // GetMyMii: the owner's, with its CRC
      const std::vector<uint8_t> mii = owner_mii();
      c[0] = header(command, 25, 0), c[1] = kOk;
      std::memcpy(c + 2, mii.data(), mii.size());
      return true;
    }
    case 0x0020: case 0x0021: case 0x0032: reply(c, command); return true; // AttachToEventNotification, SetNotificationMask, SetClientSdkVersion
    default: return false;
    }
  }
  // act: the console's accounts, with no Nintendo Network ID: the owner's local one
  if (service == "act:u" || service == "act:a") {
    if (command == 0x0006) { // GetAccountDataBlock(slot, size, block, <buffer>): what the block holds, zeros for the rest
      const uint32_t size = std::min<uint32_t>(c[2], 0x1000), block = c[3], address = c[5];
      std::vector<uint8_t> out(size, 0);
      const std::vector<uint8_t> mii = owner_mii();
      // the owner's Mii (0x07) and its name (0x1B, 11 UTF-16 units): a title that finds no name says there is
      // no personal Mii (Super Mario Maker stopped there)
      if (block == 0x07) std::memcpy(out.data(), mii.data(), std::min<size_t>(size, mii.size()));
      if (block == 0x1B) std::memcpy(out.data(), mii.data() + 0x1A, std::min<size_t>(size, 20));
      if (size) kernel.memory().write(address, out.data(), size);
      c[0] = header(command, 1, 2), c[1] = kOk, c[2] = c[4], c[3] = address;
      return true;
    }
  }
  // am:net, am:u, am:sys GetProgramInfos(media, count, <ids>, <infos>): the titles of the cartridge in the slot
  // (CTRN_CARTRIDGE, a .cci dump: its first NCCH's title, the card's title version); none installed on the SD card or the NAND.
  // CTGP-7's launcher looks for Mario Kart 7 so.
  if ((service == "am:net" || service == "am:u" || service == "am:sys") && command == 0x0003 && c[0] == header(3, 2, 4)) {
    struct Cartridge { uint64_t title = 0, size = 0; uint16_t version = 0; };
    static const Cartridge cartridge = [] {
      Cartridge card;
      const char* path = std::getenv("CTRN_CARTRIDGE");
      std::ifstream in(path ? path : "", std::ios::binary);
      uint8_t ncsd[0x400] = {}, ncch[0x200] = {}; // the NCSD header and its card info header
      if (!in.read(reinterpret_cast<char*>(ncsd), sizeof ncsd) || std::memcmp(ncsd + 0x100, "NCSD", 4) != 0) return card;
      uint32_t first;
      std::memcpy(&first, ncsd + 0x120, 4);
      in.seekg(uint64_t{first} * 0x200);
      if (!in.read(reinterpret_cast<char*>(ncch), sizeof ncch) || std::memcmp(ncch + 0x100, "NCCH", 4) != 0) return card;
      std::memcpy(&card.title, ncch + 0x108, 8);
      std::memcpy(&card.version, ncsd + 0x310, 2); // the card info header's title version
      in.seekg(0, std::ios::end);
      card.size = static_cast<uint64_t>(in.tellg());
      std::printf("[host] the cartridge in the slot: %016llx v%u\n", static_cast<unsigned long long>(card.title), card.version);
      return card;
    }();
    // an update installed on the SD card (CTRN_UPDATE, a .cia): its TMD's title and version, its contents' size
    static const Cartridge update = [] {
      Cartridge title;
      const char* path = std::getenv("CTRN_UPDATE");
      std::ifstream in(path ? path : "", std::ios::binary); // the ANSI code page, as getenv gives it
      uint32_t sizes[6] = {}; // the CIA's header: its size, type and version, cert chain, ticket, TMD, meta
      uint8_t tmd[0x240 + 0xC4] = {};
      if (!in.read(reinterpret_cast<char*>(sizes), sizeof sizes)) return title;
      auto align = [](uint64_t x) { return (x + 63) & ~uint64_t{63}; };
      uint64_t content = 0;
      in.read(reinterpret_cast<char*>(&content), 8);
      in.seekg(align(sizes[0]) + align(sizes[2]) + align(sizes[3]));
      if (!in.read(reinterpret_cast<char*>(tmd), sizeof tmd)) return title;
      const uint32_t signature = uint32_t{tmd[0]} << 24 | tmd[1] << 16 | tmd[2] << 8 | tmd[3];
      const uint32_t body = signature == 0x10003 ? 0x240 : signature == 0x10004 ? 0x140 : signature == 0x10005 ? 0x80 : 0;
      if (!body) return title;
      for (int i = 0; i < 8; ++i) title.title = title.title << 8 | tmd[body + 0x4C + i]; // big-endian, as the TMD keeps it
      title.version = static_cast<uint16_t>(tmd[body + 0x9C] << 8 | tmd[body + 0x9D]);
      title.size = content;
      std::printf("[host] installed on the SD card: %016llx v%u\n", static_cast<unsigned long long>(title.title), title.version);
      return title;
    }();
    const uint32_t media = c[1] & 0xFF, count = c[2], ids = c[4], infos = c[6];
    std::vector<uint8_t> out(count * 0x18);
    uint32_t result = kOk;
    for (uint32_t i = 0; i < count && result == kOk; ++i) {
      uint64_t id = 0;
      kernel.memory().read(ids + i * 8, &id, 8);
      const Cartridge& t = media == 2 ? cartridge : update;
      if (media == 0 || !t.title || id != t.title) result = 0xD8A083FA; // AM's "not found"
      else {
        std::memcpy(out.data() + i * 0x18, &t.title, 8);    // AM_TitleEntry: titleID, size, version
        std::memcpy(out.data() + i * 0x18 + 8, &t.size, 8);
        std::memcpy(out.data() + i * 0x18 + 16, &t.version, 2);
      }
    }
    if (result == kOk && count) kernel.memory().write(infos, out.data(), static_cast<uint32_t>(out.size()));
    c[0] = header(command, 1, 4), c[1] = result, c[2] = c[3], c[3] = ids, c[4] = c[5], c[5] = infos;
    return true;
  }
  // am:app: the title's add-on content and updates, none installed on this console
  if (service == "am:app") {
    switch (command) {
    case 0x1001: // GetDLCContentInfoCount(media, title): no such title (its metadata is AM's "not found")
      c[0] = header(command, 1, 0), c[1] = 0xD8A083FA;
      return true;
    case 0x1005: case 0x100D: // GetDLCTitleInfos / GetPatchTitleInfos(media, count, <ids>, <infos>): not found, nothing written
      c[0] = header(command, 1, 4), c[1] = 0xD8A083FA, c[2] = c[3], c[3] = c[4], c[4] = c[5], c[5] = c[6];
      return true;
    case 0x1003: case 0x1007: reply(c, command, {0}); return true; // ListDLCContentInfos, ListDataTitleTicketInfos: none
    default: return false;
    }
  }
  // mic: the console's microphone, the PC's own while the game samples (mic_on); otherwise silence. The buffer the
  // game gave fills at the rate it asked for and its event is raised when full.
  if (service == "mic:u") {
    if (mic_on && (command == 0x0002 || command == 0x0003 || command == 0x0005)) pc_mic::run(command == 0x0003);
    switch (command) {
    case 0x0001: // MapSharedMem(size, handle)
      mic_.block = nullptr;
      if (auto o = kernel.resolve(c[3]); o && o->kind == Object::Kind::SharedMemory) mic_.block = std::static_pointer_cast<SharedMemory>(o);
      reply(c, command);
      return true;
    case 0x0002: mic_.block = nullptr, mic_.sampling = false, reply(c, command); return true; // UnmapSharedMem
    case 0x0003: // StartSampling(encoding, rate, offset, size, loop)
      mic_.encoding = c[1] & 3, mic_.rate = c[2] & 3, mic_.offset = c[3], mic_.size = c[4], mic_.loop = (c[5] & 0xFF) != 0;
      mic_.at = 0, mic_.owed = 0, mic_.sampling = true;
      reply(c, command);
      return true;
    case 0x0004: mic_.rate = c[1] & 3, reply(c, command); return true;  // AdjustSampling
    case 0x0005: mic_.sampling = false, reply(c, command); return true; // StopSampling
    case 0x0006: reply(c, command, {mic_.sampling ? 1u : 0u}); return true; // IsSampling
    case 0x0007: // GetEventHandle: raised when the buffer is full
      if (!mic_.event) mic_.event = std::make_shared<Event>();
      reply_handle(c, command, kernel.add_handle(mic_.event));
      return true;
    case 0x0008: mic_.gain = c[1] & 0xFF, reply(c, command); return true;  // SetGain
    case 0x0009: reply(c, command, {mic_.gain}); return true;              // GetGain
    case 0x000A: mic_.power = (c[1] & 0xFF) != 0, reply(c, command); return true; // SetPower
    case 0x000B: reply(c, command, {mic_.power ? 1u : 0u}); return true;   // GetPower
    case 0x000C: reply(c, command); return true;                           // SetIirFilterMic
    case 0x000D: mic_.clamp = (c[1] & 0xFF) != 0, reply(c, command); return true; // SetClamp
    case 0x000E: reply(c, command, {mic_.clamp ? 1u : 0u}); return true;   // GetClamp
    case 0x000F: case 0x0010: reply(c, command); return true;              // SetAllowShellClosed, SetClientVersion
    default: return false;
    }
  }
  return false; // the services to come, one by one
}

namespace {
// a path the game passes: ASCII (3) or UTF-16 (4), without its leading slash
std::string read_path(Kernel& kernel, uint32_t type, uint32_t size, uint32_t address) {
  std::string name;
  for (uint32_t i = 0; i < size; i += type == 4 ? 2 : 1) {
    uint8_t ch = 0;
    kernel.memory().read(address + i, &ch, 1);
    if (!ch) break;
    name += static_cast<char>(ch);
  }
  while (!name.empty() && name.front() == '/') name.erase(name.begin());
  static const bool log = std::getenv("CTRN_FS_LOG") != nullptr; // the files the game names, for diagnosis
  if (log) std::printf("[fs] path %s%c", name.c_str(), 10);
  return name;
}

// a static buffer the client set up to receive into: TLS + 0x180 + 8 * id
void static_buffer(Kernel& kernel, Thread& thread, uint32_t id, uint32_t& address, uint32_t& capacity) {
  const uint32_t descriptor = kernel.memory().read32(thread.ctx.tls + 0x180 + id * 8);
  address = kernel.memory().read32(thread.ctx.tls + 0x184 + id * 8);
  capacity = descriptor >> 14;
}
uint32_t static_descriptor(uint32_t size, uint32_t id) { return size << 14 | id << 10 | 2; }
} // namespace

// APT, the applet manager: one title, no applets (as Zakuro)
bool Services::apt(Kernel& kernel, Thread& thread, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  switch (command) {
  case 0x0001: { // GetLockHandle(flags) -> attributes, power state, lock
    if (!apt_lock_) apt_lock_ = kernel.add_handle(std::make_shared<Mutex>());
    const uint32_t attributes = c[1];
    c[0] = header(0x0001, 3, 2), c[1] = kOk, c[2] = attributes, c[3] = 0, c[4] = 0, c[5] = apt_lock_;
    return true;
  }
  case 0x0002: { // Initialize(app id, attributes) -> notification event, parameter event
    auto notification = std::make_shared<Event>();
    apt_parameter_event_ = std::make_shared<Event>();
    const uint32_t n = kernel.add_handle(notification), p = kernel.add_handle(apt_parameter_event_);
    post_parameter(kernel, {0, 1}); // a title starts by being handed a Wakeup parameter
    c[0] = header(0x0002, 1, 3), c[1] = kOk, c[2] = 0x04000000, c[3] = n, c[4] = p; // two handles
    return true;
  }
  case 0x000C: { // SendParameter(source, destination, signal, size, handle descriptor, handle, static descriptor, buffer)
    const uint32_t destination = c[2], signal = c[3];
    // to a library applet: its Request (the capture buffer's size) gets the applet's Response, with the
    // memory it would draw into; the applet itself starts with StartLibraryApplet
    if (destination >= 0x400 && destination < 0x500 && signal == 2) {
      uint32_t size = 0;
      if (c[4] >= 4) size = kernel.memory().read32(c[8]);
      // one block kept from an applet to the next: a new one each time was never given back, and the title's memory
      // ran out after a dozen (A Link Between Worlds, the keyboard opened again and again from « Renommer »: no
      // block, its screen captured to address 0 and a crash)
      const uint32_t wanted = std::max<uint32_t>((size + 0xFFF) & ~0xFFFu, 0x1000);
      if (!capture_block_ || capture_block_->size < wanted) {
        capture_block_ = std::make_shared<SharedMemory>();
        capture_block_->size = wanted;
        capture_block_->physical = kernel.allocate(Kernel::kBase, wanted, false);
      }
      const auto& block = capture_block_;
      if (block->physical) std::memset(kernel.memory().physical(block->physical, block->size), 0, block->size);
      // the Response's buffer is the memory's size: the title maps that much (none: a mapping of 0 bytes fails and
      // Majora's Mask then captured its screen to address 0)
      std::vector<uint8_t> told(4);
      std::memcpy(told.data(), &block->size, 4);
      post_parameter(kernel, {destination, 3, std::move(told), block->physical ? kernel.add_handle(block) : 0});
    }
    reply(c, command);
    return true;
  }
  case 0x001E: { // StartLibraryApplet(applet, size, handle descriptor, handle, static descriptor, buffer)
    std::vector<uint8_t> config(std::min<uint32_t>(c[2], 0x10000));
    kernel.memory().read(c[6], config.data(), static_cast<uint32_t>(config.size()));
    const uint32_t applet = c[1], memory = c[4];
    // the keyboard shown to the player: the title waits for its parameter until they confirm (main, keyboard_answer)
    if (applet == 0x401 && keyboard_on && config.size() >= 0x14C) {
      std::printf("[apt] the software keyboard opened: shown to the player\n");
      keyboard_.waiting = true, keyboard_.config = std::move(config), keyboard_.memory = memory;
      reply(c, command);
      return true;
    }
    std::printf("[apt] library applet %03x started (%zu bytes of settings): it answers at once\n", applet, config.size());
    // the applet closes: the title wakes with what it handed back (WakeupByExit)
    post_parameter(kernel, {applet, 0xA, run_applet(kernel, applet, std::move(config), memory), 0});
    reply(c, command);
    return true;
  }
  case 0x0003:
  case 0x0004: reply(c, command); return true;                           // Enable, Finalize
  case 0x0005: reply(c, command, {0, 0, 0x101, 0x300}); return true;     // GetAppletManInfo
  case 0x0006:                                                          // GetAppletInfo
    if (c[1] == 0x300 && debug_title_) // the application's as MapProgramIdForDebug set it
      reply(c, command, {uint32_t(debug_title_), uint32_t(debug_title_ >> 32), debug_media_, 1, 1, 0});
    else
      reply(c, command, {uint32_t(program_id), uint32_t(program_id >> 32), 0, 1, 1, 0});
    return true;
  case 0x0011: // MapProgramIdForDebug(applet, title): a console's does nothing; Azahar's, the host answering as it
    // (CTRN_EMULATOR_ID), gives the applet that title, its media the title's top byte (CTGP-7's plugin: its launcher's)
    if (c[1] == 0x300 && std::getenv("CTRN_EMULATOR_ID"))
      debug_title_ = (c[2] | uint64_t{c[3]} << 32) & 0x00FFFFFFFFFFFFFFull, debug_media_ = c[3] >> 24;
    reply(c, command);
    return true;
  case 0x0009: reply(c, command, {c[1] != 0x400 || library_applet_ ? 1u : 0u}); return true; // IsRegistered
  case 0x000B: reply(c, command, {0}); return true;                      // InquireNotification: none
  case 0x000D:                                                          // ReceiveParameter
  case 0x000E: {                                                        // GlanceParameter
    if (!has_parameter_) {
      c[0] = header(command, 1, 0), c[1] = 0xC8A0CFFC; // no parameter waiting
      return true;
    }
    uint32_t address, capacity;
    static_buffer(kernel, thread, 0, address, capacity);
    const uint32_t size = std::min({static_cast<uint32_t>(parameter_.buffer.size()), c[2], capacity});
    if (size) kernel.memory().write(address, parameter_.buffer.data(), size);
    c[0] = header(command, 4, 4), c[1] = kOk, c[2] = parameter_.sender, c[3] = parameter_.signal, c[4] = size;
    // the handle is moved to the title: a new one at each glance or receive (it may close one before the next)
    uint32_t handed = 0;
    if (parameter_.handle)
      if (auto object = kernel.resolve(parameter_.handle)) handed = kernel.add_handle(object);
    c[5] = 0x10, c[6] = handed, c[7] = static_descriptor(size, 0), c[8] = address;
    if (command == 0x000D) has_parameter_ = false;
    return true;
  }
  case 0x000F: has_parameter_ = false, reply(c, command, {1}); return true; // CancelParameter
  case 0x0016:
  case 0x0018: library_applet_ = c[1], reply(c, command); return true;     // Preload/PrepareToStart LibraryApplet
  case 0x0015: case 0x0017: case 0x0019: case 0x001B: case 0x001F:
  case 0x003E: case 0x003F: case 0x0043: case 0x0055:
    reply(c, command);
    return true;
  case 0x0040: { // SendCaptureBufferInfo(size, buffer)
    const uint32_t size = c[1], address = c[3];
    capture_info_.resize(size);
    kernel.memory().read(address, capture_info_.data(), size);
    reply(c, command);
    return true;
  }
  case 0x0041: { // ReceiveCaptureBufferInfo(size)
    uint32_t address, capacity;
    static_buffer(kernel, thread, 0, address, capacity);
    const uint32_t size = std::min({static_cast<uint32_t>(capture_info_.size()), c[1], capacity});
    if (size) kernel.memory().write(address, capture_info_.data(), size);
    c[0] = header(0x0041, 2, 2), c[1] = kOk, c[2] = size, c[3] = static_descriptor(size, 0), c[4] = address;
    return true;
  }
  case 0x0044: { // GetSharedFont -> where the font's block is, and the block
    if (!shared_font_ && !load_shared_font(kernel)) {
      c[0] = header(0x0044, 1, 0), c[1] = 0xFFFFFFFF; // no font to hand over: what a console without one says
      return true;
    }
    c[0] = header(0x0044, 2, 2), c[1] = kOk, c[2] = shared_font_->own_address, c[3] = 0;
    c[4] = kernel.add_handle(shared_font_);
    return true;
  }
  case 0x0031: // PrepareToDoApplicationJump(flags, title, media)
    jump_.title = c[2] | uint64_t{c[3]} << 32, jump_.media = c[4] & 0xFF;
    reply(c, command);
    return true;
  case 0x0032: { // DoApplicationJump(parameter size, hmac size, parameter, hmac): the title exits, the other starts
    jump_.from = program_id;
    jump_.parameter_size = std::min<uint32_t>(c[1], sizeof jump_.parameter);
    if (jump_.parameter_size) kernel.memory().read(c[4], jump_.parameter, jump_.parameter_size);
    if (const uint32_t size = std::min<uint32_t>(c[2], sizeof jump_.hmac)) kernel.memory().read(c[6], jump_.hmac, size);
    jump_.plg = plg_, jump_.unpatched = next_game_unpatched_;
    // plg:ldr's MODE3 strategy set the loader's override (plgloader.c, SetMode3AppMode): the next title in mode 3
    jump_.memory_mode = plg_.user_params && plg_.strategy == 1 ? 3 : 0;
    for (int i = 0; i < 3; ++i)
      if (const uint8_t* slot = kernel.rosalina_slot(i)) std::memcpy(jump_.slots[i], slot, 128), jump_.slots_set = true;
    if (const char* path = std::getenv("CTRN_HANDOFF")) {
      std::ofstream out(path, std::ios::binary);
      out.write(reinterpret_cast<const char*>(&jump_), sizeof jump_);
    }
    char note[128]; // Luma's loader 0x100 asked: the next title without its /luma/titles patches
    std::snprintf(note, sizeof note, "the game jumped to %016llx (media %u, memory mode %u%s)",
                  static_cast<unsigned long long>(jump_.title), jump_.media, jump_.memory_mode,
                  jump_.unpatched ? ", no patches" : "");
    kernel.exit_note = note; // stopped when the title exits, as the console then starts the other
    reply(c, command);
    return true;
  }
  case 0x0035: { // ReceiveDeliverArg(parameter size, hmac size): what the title that jumped here left
    if (!jumped_) { reply(c, command, {0, 0}); return true; }
    uint32_t address, capacity, hmac_address, hmac_capacity;
    static_buffer(kernel, thread, 0, address, capacity);
    static_buffer(kernel, thread, 1, hmac_address, hmac_capacity);
    const uint32_t size = std::min({c[1], jump_.parameter_size, capacity});
    const uint32_t hmac = std::min({c[2], uint32_t{sizeof jump_.hmac}, hmac_capacity});
    if (size) kernel.memory().write(address, jump_.parameter, size);
    if (hmac) kernel.memory().write(hmac_address, jump_.hmac, hmac);
    c[0] = header(0x0035, 4, 4), c[1] = kOk, c[2] = uint32_t(jump_.from), c[3] = uint32_t(jump_.from >> 32), c[4] = 1;
    c[5] = static_descriptor(size, 0), c[6] = address, c[7] = static_descriptor(hmac, 1), c[8] = hmac_address;
    return true;
  }
  case 0x0045: { // GetWirelessRebootInfo(size): what download play left for a title restarted by it; none here, zeros
    uint32_t address, capacity;
    static_buffer(kernel, thread, 0, address, capacity);
    const uint32_t size = std::min({c[1], 0x1000u, capacity});
    if (size) kernel.memory().write(address, std::vector<uint8_t>(size).data(), size);
    c[0] = header(0x0045, 1, 2), c[1] = kOk, c[2] = static_descriptor(size, 0), c[3] = address;
    return true;
  }
  case 0x0046: case 0x0047: reply(c, command, {0, 0}); return true;
  case 0x004B: reply(c, command, {0}); return true;                      // AppletUtility
  case 0x004F: kernel.core1_limit = c[2], reply(c, command); return true; // SetAppCpuTimeLimit: the system core's share
  case 0x0050: reply(c, command, {kernel.core1_limit}); return true;
  case 0x0051: { // GetStartupArgument(size, type): what a title that jumped here left; started from the menu, none
    uint32_t address, capacity;
    static_buffer(kernel, thread, 0, address, capacity);
    // the console hands back the size asked (at most 0x1000), zeros past what was left
    const uint32_t size = std::min({c[1], 0x1000u, capacity});
    if (size) kernel.memory().write(address, std::vector<uint8_t>(size).data(), size);
    c[0] = header(0x0051, 2, 2), c[1] = kOk, c[2] = 0, c[3] = static_descriptor(size, 0), c[4] = address;
    return true;
  }
  case 0x0056: reply(c, command, {1}); return true;                      // GetScreenCapPostPermission
  case 0x0058: reply(c, command, {uint32_t(program_id), uint32_t(program_id >> 32)}); return true;
  case 0x0101: case 0x0102: reply(c, command, {kernel.new_3ds() ? 1u : 0u}); return true; // a New 3DS?
  case 0x0103: reply(c, command, {kernel.new_3ds() ? 3u : 1u}); return true; // GetApplicationRunningMode
  default: return false;
  }
}

bool Services::load_shared_font(Kernel& kernel) {
  const char* path = std::getenv("CTRN_SHARED_FONT");
  std::vector<uint8_t> font;
  if (path) {
    std::ifstream in(path, std::ios::binary);
    font.assign(std::istreambuf_iterator<char>(in), {});
  }
  if (font.size() <= 0x84 || (std::memcmp(font.data() + 0x80, "CFNU", 4) && std::memcmp(font.data() + 0x80, "CFNT", 4))) {
    std::printf("[host] APT: no shared font (CTRN_SHARED_FONT: %s)\n", path ? path : "not set");
    return false;
  }
  auto get = [&](uint32_t at) { uint32_t v = 0; if (at + 4 <= font.size()) std::memcpy(&v, font.data() + at, 4); return v; };
  auto put = [&](uint32_t at, uint32_t v) { if (at + 4 <= font.size()) std::memcpy(font.data() + at, &v, 4); };
  const uint32_t loaded = 2; // a dump may have been taken before the system finished loading it
  put(0, loaded);
  const uint32_t size = (static_cast<uint32_t>(font.size()) + 0xFFF) & ~0xFFFu;
  const uint32_t physical = kernel.allocate(Kernel::kBase, size, false);
  if (!physical) {
    std::printf("[host] APT: no memory for the shared font\n");
    return false;
  }
  // among the system's memory where the linear mapping shows it: a title's own linear heap never reaches there
  const uint32_t address = kernel.linear_base() + (physical - Memory::kFcram);
  // the font's pointers are absolute: FINF's to TGLP says where it was laid out for (Zakuro's relocate)
  uint16_t header_size = 0;
  std::memcpy(&header_size, font.data() + 0x86, 2);
  uint32_t finf = 0, tglp = 0;
  for (uint32_t at = 0x80 + header_size, n = 0; n < std::min(get(0x90), 16u) && at + 8 <= font.size(); ++n) {
    if (!std::memcmp(font.data() + at, "FINF", 4) && !finf) finf = at;
    if (!std::memcmp(font.data() + at, "TGLP", 4) && !tglp) tglp = at;
    if (!get(at + 4) || (finf && tglp)) break;
    at += get(at + 4);
  }
  if (finf && tglp) {
    const uint32_t laid_out = get(finf + 16) - (tglp + 8), delta = address - laid_out;
    auto moved = [&](uint32_t at) { put(at, get(at) + delta); return get(at); };
    for (uint32_t f : {16u, 20u, 24u}) moved(finf + f);
    moved(tglp + 28);
    // the widths and the maps, each section pointing on to the next one's body
    for (auto [first, link] : {std::pair{finf + 20, 4u}, std::pair{finf + 24, 8u}}) {
      uint32_t body = get(first);
      for (int i = 0; i < 256 && body - address + link + 4 <= font.size() && get(body - address + link); ++i)
        body = moved(body - address + link);
    }
  }
  std::memcpy(kernel.memory().physical(physical, size), font.data(), font.size());
  kernel.memory().map(address, physical, size, false);
  shared_font_ = std::make_shared<SharedMemory>();
  shared_font_->physical = physical, shared_font_->size = size, shared_font_->own_address = address;
  std::printf("[host] APT: the shared font (%s, %zu KiB) at %08x\n", path, font.size() / 1024, address);
  return true;
}

// ldr:ro, as Zakuro does it (services/ldr_ro.rs)
bool Services::ldr_ro(Kernel& kernel, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  Memory& m = kernel.memory();
  if (!cro_) cro_ = std::make_unique<Cro>(m);
  constexpr uint32_t kNotLoaded = 0xD9012402;
  auto pages = [](uint32_t size) { return (size + 0xFFF) & ~0xFFFu; };
  // the buffer visible at address as well, the same memory; where the module is then
  auto mirror = [&](uint32_t address, uint32_t source, uint32_t size) {
    if (!address || address == source || (address | source) & 0xFFF) return source;
    for (uint32_t off = 0; off < pages(size); off += 0x1000)
      if (!m.to_physical(source + off)) return source;
    for (uint32_t off = 0; off < pages(size); off += 0x1000) m.map(address + off, m.to_physical(source + off), 0x1000, true);
    return address;
  };
  switch (command) {
  case 0x0001: { // Initialize(CRS buffer, size, address, <process>)
    const uint32_t base = mirror(c[3], c[1], c[2]);
    if (!cro_->initialize(base, c[2])) {
      c[0] = header(command, 1, 0), c[1] = kNotLoaded;
      return true;
    }
    reply(c, command);
    return true;
  }
  case 0x0002: case 0x0003: reply(c, command); return true; // LoadCRR, UnloadCRR: signatures, not checked
  case 0x0004:   // LoadCRO(buffer, address, size, data, 0, data size, bss, bss size, auto link, fix level, CRR, <process>)
  case 0x0009: { // LoadCRO_New: the same
    const uint32_t source = c[1], address = c[2], size = c[3], data = c[4], data_size = c[6], bss = c[7];
    const uint32_t bss_size = c[8], fix_level = c[10];
    const bool auto_link = (c[9] & 0xFF) != 0;
    // the module as the game hands it, before ldr:ro links it: kept to be translated if it has no code yet
    std::vector<uint8_t> original(size);
    m.read(source, original.data(), size);
    uint32_t base = source;
    if (address && address != source && !(address & 0xFFF)) {
      if (const uint32_t physical = kernel.allocate(Kernel::kSystem, pages(size), false)) {
        std::vector<uint8_t> bytes(size);
        m.read(source, bytes.data(), size);
        m.map(address, physical, pages(size), true);
        m.write_any(address, bytes.data(), size);
        cro_copies_[address] = {source, physical, pages(size), size};
        base = address;
      } else {
        std::printf("[host] ldr:ro: no memory for a %x-byte module, it runs from its buffer\n", size);
        base = mirror(address, source, size);
      }
    }
    uint32_t fixed = 0;
    if (!cro_->load(base, size, data, data_size, bss, bss_size, auto_link, fix_level, fixed)) {
      std::printf("[host] ldr:ro: the buffer at %08x is not a module that loads\n", source);
      if (auto copy = cro_copies_.find(base); copy != cro_copies_.end()) {
        m.unmap(base, copy->second.size), kernel.release(copy->second.physical, copy->second.size);
        cro_copies_.erase(copy);
      }
      c[0] = header(command, 1, 0), c[1] = kNotLoaded;
      return true;
    }
    if (auto found = cro_copies_.find(base); found != cro_copies_.end()) {
      CroCopy& copy = found->second;
      // the module as ldr:ro left it into the buffer too: the game copies its relocated data out of there
      std::vector<uint8_t> bytes(size);
      m.read(base, bytes.data(), size);
      m.write_any(copy.buffer, bytes.data(), size);
      // what fixing dropped goes back: the game maps the next module over it
      copy.fixed = fixed ? fixed : size;
      const uint32_t kept = pages(copy.fixed);
      if (kept < copy.size) {
        m.unmap(base + kept, copy.size - kept);
        kernel.release(copy.physical + kept, copy.size - kept);
        copy.size = kept;
      }
    }
    const std::string& name = cro_->last().name;
    std::printf("[host] ldr:ro: module %s loaded at %08x\n", name.c_str(), base);
    if (!module || !module->place(name, base)) {
      std::printf("[host] ldr:ro: %s loaded at %08x has no translated code: it cannot run\n", name.c_str(), base);
      // a module the RomFS has not as a .cro file (packed, unpacked by the game): saved as the game handed it, the
      // launcher translates it with the others (3dsrecomp --modules) and starts the game again
      if (const char* dir = std::getenv("CTRN_MODULES_DIR")) {
        const std::filesystem::path path = std::filesystem::path(dir) / (name + ".cro");
        std::error_code ignored;
        const bool saved = std::filesystem::exists(path, ignored);
        if (!saved) {
          std::filesystem::create_directories(dir, ignored);
          std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(original.data()),
                                                      static_cast<std::streamsize>(original.size()));
        }
        // saved by an earlier start yet not in the module (one built before it, or with a stale object): built
        // again, once; the launcher names in CTRN_MODULES_REBUILT those it built again this start
        const char* rebuilt = std::getenv("CTRN_MODULES_REBUILT");
        if (!saved || (";" + std::string(rebuilt ? rebuilt : "") + ";").find(";" + name + ";") == std::string::npos)
          kernel.stop("module " + name + " saved for translation");
      }
    }
    static const bool log = std::getenv("CTRN_LOG_CRO") != nullptr;
    if (log) std::printf("[host] ldr:ro: %s at %08x, %x bytes, fixed to %x\n", name.c_str(), base, size, fixed);
    static std::set<std::string> said;
    for (const std::string& missing : cro_->unresolved())
      if (said.insert(missing).second) std::printf("[host] ldr:ro: nothing exports %s yet\n", missing.c_str());
    reply(c, command, {fixed});
    return true;
  }
  case 0x0005: { // UnloadCRO(address, 0, buffer, <process>)
    const uint32_t base = c[1];
    if (const Cro::Module* gone = cro_->module_at(base); gone && module) {
      if (std::getenv("CTRN_LOG_CRO")) std::printf("[host] ldr:ro: module %s unloaded from %08x\n", gone->name.c_str(), base);
      module->place(gone->name, 0);
    }
    cro_->unload(base);
    if (auto found = cro_copies_.find(base); found != cro_copies_.end()) {
      // back into the buffer, what fixing left of it, as ldr:ro left it; its memory goes
      const CroCopy copy = found->second;
      std::vector<uint8_t> bytes(std::min(copy.fixed, copy.size));
      m.read(base, bytes.data(), static_cast<uint32_t>(bytes.size()));
      m.write_any(copy.buffer, bytes.data(), static_cast<uint32_t>(bytes.size()));
      m.unmap(base, copy.size);
      kernel.release(copy.physical, copy.size);
      cro_copies_.erase(found);
    }
    reply(c, command);
    return true;
  }
  case 0x0006: case 0x0007: case 0x0008: reply(c, command); return true; // linked as it loads; Shutdown
  default: return false;
  }
}

bool Services::answer_neutrally(const std::string& service, uint32_t* c) {
  static const bool strict = std::getenv("CTRN_STRICT") != nullptr;
  static const char* const core[] = {"fs:", "FS", "gsp::", "dsp::", "APT:", "srv:", "hid:", "y2r:", "ldr:", "csnd:", "err:", "plg:", "Loader"};
  if (strict) return false;
  for (const char* prefix : core)
    if (service.rfind(prefix, 0) == 0) return false;
  const uint32_t command = c[0] >> 16;
  // once a command and its third word (what an account's or a profile's data getter asks for)
  static std::set<std::tuple<std::string, uint32_t, uint32_t>> said;
  if (said.insert({service, command, c[3]}).second && said.size() < 200)
    std::printf("[host] %s %04x (%08x %08x %08x %08x %08x): not native yet, answered neutrally (success, zeros)\n", service.c_str(), command, c[0], c[1], c[2], c[3], c[4]);
  c[0] = header(command, 8, 0), c[1] = kOk;
  for (int i = 2; i < 9; ++i) c[i] = 0;
  return true;
}

void Services::post_parameter(Kernel& kernel, Parameter parameter) {
  parameter_ = std::move(parameter);
  has_parameter_ = true;
  if (apt_parameter_event_) kernel.signal(*apt_parameter_event_);
}

namespace {
// the console owner's Mii, as frd hands it and the Mii selector offers it first: the 0x5C bytes of a Mii (as 3dbrew
// lays them out), 2 of padding, its CRC
std::vector<uint8_t> owner_mii() {
  std::vector<uint8_t> data(0x60);
  uint8_t* mii = data.data();
  auto put32 = [&](size_t at, uint32_t v) { std::memcpy(mii + at, &v, 4); };
  // the Mii a console's own Mii picker returned (system 11.8.0), as Azahar's GetStandardMiiResult holds it,
  // byte for byte: its words written the other way round (a nose 18, a mouth 40: no such ones) made a Mii the
  // games' library refused (Super Mario Maker: "no personal Mii")
  (void)put32;
  static const uint8_t head[0x1A] = {0x03, 0x00, 0x10, 0x30, 0xD2, 0x85, 0xB6, 0xB3, 0x00, 0xC8, 0x85, 0x0A, 0x98,
                                     0x39, 0x1E, 0xE4, 0x40, 0xF4, 0x07, 0xB7, 0x37, 0x10, 0x00, 0x00, 0xA6, 0x00};
  static const uint8_t looks[0x1A] = {0x40, 0x40, 0x00, 0x00, 0x21, 0x01, 0x02, 0x68, 0x44, 0x18, 0x26, 0x34, 0x46,
                                      0x14, 0x81, 0x12, 0x17, 0x68, 0x0D, 0x00, 0x00, 0x29, 0x00, 0x52, 0x48, 0x50};
  std::memcpy(mii, head, sizeof head);
  const char name[] = "Player";
  for (size_t i = 0; i + 1 < sizeof name; ++i) mii[0x1A + i * 2] = uint8_t(name[i]), mii[0x48 + i * 2] = uint8_t(name[i]);
  std::memcpy(mii + 0x2E, looks, sizeof looks); // height and build, then face to mole
  // the one the owner made or brought from their console (tools/mii_setup.py, asked at the first start): those
  // 0x5C bytes in place of the generic one above
  if (const char* user = std::getenv("CTRN_USER_DIR")) {
    std::ifstream own(std::filesystem::path(user) / "mii.bin", std::ios::binary);
    uint8_t bytes[0x5C];
    const bool read = own.read(reinterpret_cast<char*>(bytes), sizeof bytes) && bytes[0] == 3;
    if (read) std::memcpy(mii, bytes, sizeof bytes);
    static bool told = false;
    if (!told) {
      told = true;
      char shown[11] = {};
      for (size_t i = 0; i < 10 && mii[0x1A + i * 2]; ++i) shown[i] = mii[0x1B + i * 2] || mii[0x1A + i * 2] > 126 ? '?' : char(mii[0x1A + i * 2]);
      std::printf("[host] the owner's Mii: %s (%s)\n", shown, read ? "mii.bin" : "the generic one");
    }
  }
  // the CRC of the Mii and the 2 bytes after it, stored big-endian
  const uint16_t crc = crc16(mii, 0x5E);
  mii[0x5E] = uint8_t(crc >> 8), mii[0x5F] = uint8_t(crc);
  return data;
}
} // namespace

// the layouts are libctru's (SwkbdState, MiiSelectorReturn, errorConf)
std::vector<uint8_t> Services::run_applet(Kernel& kernel, uint32_t applet, std::vector<uint8_t> config, uint32_t memory) {
  auto put32 = [&](std::vector<uint8_t>& b, size_t at, uint32_t v) {
    if (at + 4 <= b.size()) std::memcpy(b.data() + at, &v, 4);
  };
  auto get32 = [&](size_t at) {
    uint32_t v = 0;
    if (at + 4 <= config.size()) std::memcpy(&v, config.data() + at, 4);
    return v;
  };
  switch (applet) {
  case 0x401: { // the software keyboard, no one to show it to: the confirm button, a name typed
    if (config.size() < 0x14C) break;
    keyboard_result(kernel, config, memory, get32(0) == 2 ? u"0" : u"Player", int(std::min<uint32_t>(get32(4), 2)));
    break;
  }
  case 0x402: { // the Mii selector: the console owner's Mii chosen ("none chosen" sends titles back to their menu)
    std::vector<uint8_t> result(0x84);
    put32(result, 8, 0xFFFFFFFF); // not a guest
    const std::vector<uint8_t> mii = owner_mii();
    std::memcpy(result.data() + 0xC, mii.data(), mii.size());
    return result;
  }
  case 0x407: // the error display and the EULA: acknowledged
    put32(config, 0xEFC, 1);
    break;
  default: break; // others: their settings back, unchanged
  }
  return config;
}

// the layout is libctru's SwkbdState: type 0, buttons - 1 at 4, valid input 8, password 0xC, max length 0x20 (16
// bits), button texts 0x26 (3 x 17 UTF-16), hint 0x90 (65), multiline 0x113, initial text's offset 0x120 (in the
// shared memory, -1 none), result 0x138, text's offset 0x144, its length 0x148
void Services::keyboard_result(Kernel& kernel, std::vector<uint8_t>& config, uint32_t memory, std::u16string text, int button) {
  uint32_t buttons = 0, limit = 0;
  std::memcpy(&buttons, config.data() + 4, 4);
  limit = uint32_t(config[0x20]) | uint32_t(config[0x21]) << 8;
  buttons = std::min<uint32_t>(buttons, 2);
  if (limit && text.size() > limit) text.resize(limit);
  auto block = kernel.resolve(memory);
  if (block && block->kind == Object::Kind::SharedMemory) {
    auto& shared = static_cast<SharedMemory&>(*block);
    if (uint8_t* to = kernel.memory().physical(shared.physical, shared.size)) {
      // the text ends with a 0, as the applet leaves it: titles read up to it (A Link Between Worlds showed
      // "Playerous n", the rest of what the block held before)
      if (text.size() * 2 + 2 > shared.size) text.resize(shared.size / 2 - 1);
      for (size_t i = 0; i <= text.size(); ++i) {
        const char16_t ch = i < text.size() ? text[i] : 0;
        to[i * 2] = uint8_t(ch), to[i * 2 + 1] = uint8_t(ch >> 8);
      }
    }
  } else {
    text.clear();
  }
  static const uint32_t first[] = {0, 1, 3}; // SwkbdResult: D0_CLICK; D1_CLICK0, 1; D2_CLICK0, 1, 2
  const uint32_t result = first[buttons] + uint32_t(std::clamp(button, 0, int(buttons)));
  std::memcpy(config.data() + 0x138, &result, 4);
  std::memset(config.data() + 0x144, 0, 4);
  config[0x148] = uint8_t(text.size()), config[0x149] = uint8_t(text.size() >> 8);
}

bool Services::keyboard_answer(Kernel& kernel, const std::function<bool(KeyboardAsk&, std::u16string&, int&)>& ui) {
  if (!keyboard_.waiting) return true;
  std::vector<uint8_t>& config = keyboard_.config;
  auto get32 = [&](size_t at) {
    uint32_t v = 0;
    std::memcpy(&v, config.data() + at, 4);
    return v;
  };
  auto utf16 = [&](const uint8_t* from, size_t most) {
    std::u16string s;
    for (size_t i = 0; i < most; ++i) {
      const char16_t ch = char16_t(from[i * 2] | from[i * 2 + 1] << 8);
      if (!ch) break;
      s += ch;
    }
    return s;
  };
  KeyboardAsk ask;
  ask.numbers = get32(0) == 2; // SwkbdType: normal, QWERTY, numpad, western
  const uint32_t buttons = std::min<uint32_t>(get32(4), 2) + 1;
  ask.valid = int(get32(8));
  ask.password = get32(0xC) != 0;
  ask.max_length = uint32_t(config[0x20]) | uint32_t(config[0x21]) << 8;
  ask.multiline = config[0x113] != 0;
  ask.hint = utf16(config.data() + 0x90, 65);
  static const char16_t* defaults[3][3] = {{u"OK"}, {u"Annuler", u"OK"}, {u"Annuler", u"Je ne sais pas", u"OK"}};
  for (uint32_t i = 0; i < buttons; ++i) {
    std::u16string label = utf16(config.data() + 0x26 + i * 34, 17);
    ask.labels.push_back(label.empty() ? defaults[buttons - 1][i] : label);
  }
  auto block = kernel.resolve(keyboard_.memory);
  const uint32_t initial = get32(0x120);
  if (block && block->kind == Object::Kind::SharedMemory && initial != 0xFFFFFFFFu) {
    auto& shared = static_cast<SharedMemory&>(*block);
    if (const uint8_t* from = kernel.memory().physical(shared.physical, shared.size); from && initial < shared.size)
      ask.text = utf16(from + initial, (shared.size - initial) / 2);
  }
  std::printf("[apt] the keyboard: type %u, %u buttons, valid %d, at most %u, initial %zu characters%c", get32(0), buttons,
              ask.valid, ask.max_length, ask.text.size(), 10);
  if (std::getenv("CTRN_KEYBOARD_LOG")) // its settings as the game wrote them
    for (size_t at = 0; at < 0x150; at += 16) {
      std::printf("[apt]   %03zx:", at);
      for (size_t i = at; i < at + 16; ++i) std::printf(" %02x", config[i]);
      std::printf("%c", 10);
    }
  std::fflush(stdout);
  std::u16string text;
  int button = 0;
  if (!ui(ask, text, button)) return false;
  keyboard_result(kernel, config, keyboard_.memory, text, button);
  std::printf("[apt] the software keyboard closed: button %d, %zu characters\n", button, text.size());
  keyboard_.waiting = false;
  // the applet closes: the title wakes with what it handed back (WakeupByExit)
  post_parameter(kernel, {0x401, 0xA, std::move(config), 0});
  keyboard_.config.clear();
  return true;
}

// cfg: the console's configuration blocks
bool Services::cfg(Kernel& kernel, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  switch (command) {
  case 0x0001: { // GetConfigInfoBlk2(size, block id) into a static buffer
    const uint32_t size = c[1], block = c[2], out = c[4];
    std::vector<uint8_t> data(size);
    auto put = [&](size_t at, uint8_t value) {
      if (at < data.size()) data[at] = value;
    };
    switch (block) {
    case 0x00090000: { // the console's number
      const uint64_t id = 0x0123456789ABCDEFull;
      for (size_t i = 0; i < 8; ++i) put(i, uint8_t(id >> (8 * i)));
      break;
    }
    case 0x000A0000: { // the user's name, UTF-16
      const char name[] = "Player";
      for (size_t i = 0; i + 1 < sizeof name; ++i) put(i * 2, uint8_t(name[i]));
      break;
    }
    case 0x000A0001: put(0, 1), put(1, 1); break; // birthday
    case 0x000A0002: put(0, language); break;
    case 0x000B0000:
    case 0x000B0001: put(3, country()); break; // country: the region's (the United Kingdom in Europe)
    case 0x000D0000: put(0, 1), put(1, 1); break; // EULA version
    case 0x00070001: put(0, 1); break;              // sound: stereo
    case 0x00050005: { // the stereo camera's parameters (zeroes turn the 3D camera into NaN)
      const float values[8] = {62.0f, 289.0f, 76.8f, 46.08f, 10.0f, 5.0f, 55.58f, 21.57f};
      for (size_t i = 0; i < 8 && i * 4 + 4 <= data.size(); ++i) std::memcpy(data.data() + i * 4, &values[i], 4);
      break;
    }
    default: break; // parental controls, 3D settings and the rest: zeroes
    }
    kernel.memory().write(out, data.data(), size);
    reply(c, command);
    return true;
  }
  case 0x0002: reply(c, command, {region}); return true;                   // SecureInfoGetRegion
  case 0x0003: reply(c, command, {0x33415A55, 0x00005255}); return true;   // GenHashConsoleUnique
  case 0x0004: reply(c, command, {region == 1 ? 1u : 0u}); return true;    // GetRegionCanadaUSA
  case 0x0005: reply(c, command, {kernel.new_3ds() ? 2u : 0u}); return true; // GetSystemModel: old 3DS, or New
  case 0x0006: reply(c, command, {1}); return true;                        // not a 2DS
  default: return false;
  }
}

namespace {
// the motion sensors' units in HID's entries. Sure: the gyroscope's, the coefficient a console's hid:USER gives
// (14.375, the ITG-3270's datasheet sensitivity too). Inferred from Citra (measured by its authors on a console, not
// here): 512 per G for the accelerometer, and the sample periods, about 104 Hz and 101 Hz
constexpr float kGyroRawPerDps = 14.375f, kAccelPerG = 512.0f;
constexpr uint64_t kAccelPeriod = kTicksPerSecond / 104, kGyroPeriod = kTicksPerSecond / 101;
} // namespace

bool Services::hid(Kernel& kernel, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  switch (command) {
  case 0x000A: { // GetIPCHandles -> the shared block and five events
    if (!hid_shared_) {
      auto block = std::make_shared<SharedMemory>();
      block->size = 0x1000;
      block->physical = hid_physical_ = kernel.allocate(Kernel::kBase, 0x1000, false);
      std::memset(kernel.memory().physical(block->physical, 0x1000), 0, 0x1000);
      hid_shared_ = block;
      for (int i = 0; i < 5; ++i) hid_events_[i] = std::make_shared<Event>();
    }
    // new handles to the same block and events each time: a game may have closed the last ones
    c[0] = header(command, 1, 7), c[1] = kOk, c[2] = 5u << 26, c[3] = kernel.add_handle(hid_shared_); // six handles
    for (int i = 0; i < 5; ++i) c[4 + i] = kernel.add_handle(hid_events_[i]);
    return true;
  }
  // Enable/DisableAccelerometer, Enable/DisableGyroscopeLow: the sensor is sampled from the first user on (vblank)
  case 0x0011: accel_next_ = accelerometer_users_++ ? accel_next_ : kernel.ticks(), reply(c, command); return true;
  case 0x0012: accelerometer_users_ -= accelerometer_users_ > 0, reply(c, command); return true;
  case 0x0013: gyro_next_ = gyroscope_users_++ ? gyro_next_ : kernel.ticks(), reply(c, command); return true;
  case 0x0014: gyroscope_users_ -= gyroscope_users_ > 0, reply(c, command); return true;
  case 0x0015: { // GetGyroscopeLowRawToDpsCoefficient: the raw units per degree per second the entries hold
    uint32_t bits;
    std::memcpy(&bits, &kGyroRawPerDps, 4);
    reply(c, command, {bits});
    return true;
  }
  case 0x0016: { // GetGyroscopeLowCalibrateParam: per axis (s16) zero point, positive and negative unit points
    // inferred: no drift and +-6700, the values Citra's authors read from a console (their meaning is not documented);
    // all zeros, as before, is no console's calibration
    const int16_t param[10] = {0, 6700, -6700, 0, 6700, -6700, 0, 6700, -6700, 0};
    uint32_t w[5];
    std::memcpy(w, param, sizeof w);
    reply(c, command, {w[0], w[1], w[2], w[3], w[4]});
    return true;
  }
  case 0x0017: reply(c, command, {0x3F}); return true;          // GetSoundVolume
  default: return false;
  }
}

// a directory the service opened: Read gives entries as the console lays them out (0x228 bytes:
// the UTF-16 name, the 8.3 short name and extension, the attributes, the size)
bool Services::fs_directory(Kernel& kernel, uint32_t id, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  const auto found = directories_.find(id);
  if (found == directories_.end()) return false;
  HostDirectory& directory = found->second;
  switch (command) {
  case 0x0801: { // Read(count, <buffer>) -> how many
    const uint32_t count = c[1], to = c[3];
    uint32_t done = 0;
    for (; done < count && directory.next < directory.entries.size(); ++done, ++directory.next) {
      const auto& entry = directory.entries[directory.next];
      uint8_t e[0x228] = {};
      const std::u16string name = entry.path().filename().u16string();
      for (size_t i = 0; i < name.size() && i < 0x105; ++i) std::memcpy(e + 2 * i, &name[i], 2);
      const std::string narrow = entry.path().stem().string(), extension = entry.path().extension().string();
      for (size_t i = 0; i < 8 && i < narrow.size(); ++i) e[0x20C + i] = static_cast<uint8_t>(std::toupper(narrow[i]));
      // the console's entry: the name (0x20C), the short name (9, at 0x20C) and a byte, the short extension (4, at
      // 0x216), a 1 (0x21A) and a byte, then is a directory (0x21C), hidden, archive (0x21E), read-only, the size
      // (0x220). Each of these was a byte early: Mario Kart 7, which looks whether its save's first entry (its
      // "replay" folder) is a directory, took its save for a corrupted one at every start and reset it.
      for (size_t i = 1; i < 4 && i < extension.size(); ++i) e[0x216 + i - 1] = static_cast<uint8_t>(std::toupper(extension[i]));
      e[0x21A] = 1;
      std::error_code ignored;
      const bool folder = entry.is_directory(ignored);
      e[0x21C] = folder;
      e[0x21E] = !folder; // the archive attribute, as the console sets it on files
      const uint64_t size = folder ? 0 : entry.file_size(ignored);
      std::memcpy(e + 0x220, &size, 8);
      kernel.memory().write(to + done * 0x228, e, sizeof e);
    }
    c[0] = header(command, 2, 2), c[1] = kOk, c[2] = done, c[3] = (count * 0x228) << 4 | 0xC, c[4] = to;
    return true;
  }
  case 0x0802: directories_.erase(found), reply(c, command); return true; // Close
  default: return false;
  }
}

// a file of an archive the service opened, on the host
bool Services::fs_file(Kernel& kernel, uint32_t id, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  if (command == 0x080C) { // OpenLinkFile: another session on the same file
    const uint32_t link = next_file_++;
    if (auto memory = memory_files_.find(id); memory != memory_files_.end()) memory_files_[link] = memory->second;
    else if (auto file = files_.find(id); file != files_.end()) files_[link] = file->second;
    else return false;
    auto session = std::make_shared<Session>(Object::Kind::Session, "FSFile");
    session->sub = link;
    c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0x10, c[3] = kernel.add_handle(session);
    return true;
  }
  if (auto memory = memory_files_.find(id); memory != memory_files_.end()) {
    const std::vector<uint8_t>& bytes = memory->second;
    switch (command) {
    case 0x0802: { // Read(offset, size, <buffer>)
      const uint64_t offset = c[1] | uint64_t{c[2]} << 32;
      const uint32_t size = c[3], to = c[5];
      const uint32_t read = offset < bytes.size() ? static_cast<uint32_t>(std::min<uint64_t>(size, bytes.size() - offset)) : 0;
      if (read) kernel.memory().write(to, bytes.data() + offset, read);
      kernel.delay_reply(read_ns(true, size));
      c[0] = header(command, 2, 2), c[1] = kOk, c[2] = read, c[3] = size << 4 | 0xC, c[4] = to;
      return true;
    }
    case 0x0804: reply(c, command, {uint32_t(bytes.size()), 0}); return true;
    case 0x0808: memory_files_.erase(memory), reply(c, command); return true;
    case 0x0806: case 0x080B: reply(c, command, {0}); return true;
    case 0x0807: case 0x0809: case 0x080A: reply(c, command); return true;
    default: return false; // read-only
    }
  }
  const auto found = files_.find(id);
  if (found == files_.end()) return false;
  const HostFile& host_file = found->second;
  const std::filesystem::path& path = host_file.path;
  std::error_code ignored;
  switch (command) {
  case 0x0802: { // Read(offset, size, <buffer>)
    const uint64_t offset = c[1] | uint64_t{c[2]} << 32;
    const uint32_t size = c[3], to = c[5];
    std::ifstream in(path, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(host_file.base + offset));
    const uint32_t wanted = host_file.slice ? static_cast<uint32_t>(offset < host_file.size ? std::min<uint64_t>(size, host_file.size - offset) : 0) : size;
    std::vector<char> bytes(size);
    in.read(bytes.data(), wanted);
    const uint32_t read = static_cast<uint32_t>(std::max<std::streamsize>(in.gcount(), 0));
    kernel.memory().write(to, bytes.data(), read);
    kernel.delay_reply(read_ns(host_file.slice, size));
    c[0] = header(command, 2, 2), c[1] = kOk, c[2] = read, c[3] = size << 4 | 0xC, c[4] = to;
    return true;
  }
  case 0x0803: { // Write(offset, size, flags, <buffer>)
    if (host_file.slice) { // the ROM is read-only
      c[0] = header(command, 2, 2), c[1] = kOk, c[2] = 0, c[3] = c[3] << 4 | 0xA, c[4] = c[6];
      return true;
    }
    const uint64_t offset = c[1] | uint64_t{c[2]} << 32;
    const uint32_t size = c[3], from = c[6];
    std::vector<char> bytes(size);
    kernel.memory().read(from, bytes.data(), size);
    std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(static_cast<std::streamoff>(offset));
    out.write(bytes.data(), size);
    c[0] = header(command, 2, 2), c[1] = kOk, c[2] = out ? size : 0, c[3] = size << 4 | 0xA, c[4] = from;
    return true;
  }
  case 0x0804: { // GetSize
    const uint64_t size = host_file.slice ? host_file.size : std::filesystem::file_size(path, ignored);
    reply(c, command, {uint32_t(size), uint32_t(size >> 32)});
    return true;
  }
  case 0x0805: std::filesystem::resize_file(path, c[1] | uint64_t{c[2]} << 32, ignored), reply(c, command); return true;
  case 0x0806: reply(c, command, {0}); return true;     // GetAttributes: an ordinary file
  case 0x0808: files_.erase(found), reply(c, command); return true; // Close
  case 0x0807: case 0x0809: case 0x080A: reply(c, command); return true;
  case 0x080B: reply(c, command, {0}); return true;
  default: return false;
  }
}

// where a part of the game lies in the ROM (CTRN_ROM, a decrypted .3ds): its RomFS
// level 3 (kind 0) or an ExeFS file by name (kind 2)
bool Services::section_in_rom(uint32_t kind, const char* name, HostFile& out, bool no_update) {
  // an update installed (CTRN_UPDATE, its .cia): the program a console runs is the update's, its ExeFS and its own
  // RomFS (5) from there; the game's RomFS (0) stays the cartridge's
  const char* update = std::getenv("CTRN_UPDATE");
  const bool from_update = update && !no_update && (kind == 2 || kind == 5);
  const char* rom = from_update ? update : std::getenv("CTRN_ROM");
  if (!rom) return false;
  std::ifstream in(rom, std::ios::binary);
  uint8_t h[0x200];
  auto u32 = [&](size_t at) {
    uint32_t v;
    std::memcpy(&v, h + at, 4);
    return v;
  };
  if (!in.read(reinterpret_cast<char*>(h), 0x200)) return false;
  // a cartridge (NCSD: the game in its partition 0), a CIA (its first content), or the game's NCCH alone (an eShop
  // title's dump, as rom.cpp reads)
  uint64_t ncch = std::memcmp(h + 0x100, "NCSD", 4) == 0 ? uint64_t{u32(0x120)} * 0x200 : 0;
  if (u32(0) == 0x2020 && std::memcmp(h + 0x100, "NCCH", 4) != 0) {
    auto align = [](uint64_t x) { return (x + 63) & ~uint64_t{63}; };
    ncch = align(0x2020) + align(u32(0x08)) + align(u32(0x0C)) + align(u32(0x10));
  }
  // an encrypted ROM fails below (no readable ExeFS name, no IVFC): the NoCrypto flag is not asked for, as some
  // tools decrypt and leave it unset (NSMB2 and OoT 3D, « Decrypted » dumps)
  if (!in.seekg(static_cast<std::streamoff>(ncch)).read(reinterpret_cast<char*>(h), 0x200) || std::memcmp(h + 0x100, "NCCH", 4))
    return false;
  // the update of another title (a launcher's run, the game's update installed beside it): not this one's
  if (from_update && u32(0x118) != uint32_t(program_id)) return section_in_rom(kind, name, out, true);
  if (kind == 2) {
    const uint64_t exefs = ncch + uint64_t{u32(0x1A0)} * 0x200;
    if (!in.seekg(static_cast<std::streamoff>(exefs)).read(reinterpret_cast<char*>(h), 0x200)) return false;
    for (int i = 0; i < 10; ++i)
      if (std::strncmp(reinterpret_cast<const char*>(h + i * 16), name, 8) == 0 && h[i * 16]) {
        out = {rom, exefs + 0x200 + u32(i * 16 + 8), u32(i * 16 + 12), true};
        return true;
      }
    return false;
  }
  // 5: the update's RomFS (a patch title installed apart); a cartridge's revision has none, its own RomFS is the
  // game's current data (Smash Rev 5 asks for it first)
  if (kind != 0 && kind != 5) return false;
  // a mod's RomFS (CTRN_ROMFS, built by ctrn.py): the game's files with the mod's in place, a level 3 of its own
  if (const char* mod = std::getenv("CTRN_ROMFS"); mod && !from_update) {
    std::error_code error;
    const uint64_t size = std::filesystem::file_size(mod, error);
    if (!error) {
      out = {mod, 0, size, true};
      return true;
    }
  }
  const uint64_t ivfc = ncch + uint64_t{u32(0x1B0)} * 0x200, size = uint64_t{u32(0x1B4)} * 0x200;
  if (!in.seekg(static_cast<std::streamoff>(ivfc)).read(reinterpret_cast<char*>(h), 0x60) || std::memcmp(h, "IVFC", 4)) return false;
  const uint32_t master = u32(0x08), log2 = u32(0x4C);
  if (log2 > 31) return false;
  const uint64_t block = 1ull << log2, level3 = (0x60 + master + block - 1) & ~(block - 1);
  out = {rom, ivfc + level3, size - level3, true};
  return true;
}

std::filesystem::path Services::save_root(uint64_t id) const {
  const char* user = std::getenv("CTRN_USER_DIR");
  char name[17];
  std::snprintf(name, sizeof name, "%016llX", static_cast<unsigned long long>(id));
  return std::filesystem::path(user ? user : "user") / "savedata" / name;
}

std::filesystem::path Services::extdata_root(bool shared, uint64_t id) const {
  const char* user = std::getenv("CTRN_USER_DIR");
  char name[17];
  std::snprintf(name, sizeof name, "%016llX", static_cast<unsigned long long>(id));
  return std::filesystem::path(user ? user : "user") / "extdata" / (shared ? "shared" : "game") / name;
}

bool Services::camera(Kernel& kernel, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  const uint32_t ports = (command == 7 ? c[2] : c[1]) & 0xFFu;
  auto reject = [&](uint32_t result) { reply(c, command); c[1] = result; return true; };
  switch (command) {
  case 1: case 2: case 9: case 11:
    if (!ports || ports > 3) return reject(kInvalidEnum);
    if (command == 9 && uint64_t{c[2] & 0xFFFFu} * (c[3] & 0xFFFFu) * 2 > kCameraFrameBytes)
      return reject(kMisalignedSize);
    for (unsigned i = 0; i < 2; ++i) {
      if (!(ports & (1u << i))) continue;
      auto& port = camera_ports_[i];
      if (command == 1 || command == 2) {
        port.active = command == 1;
        if (!port.active) port.size = 0;
        // the PC's camera on while a port captures, as the console's light
        if (camera_on) pc_camera::run(camera_ports_[0].active || camera_ports_[1].active);
      } else {
        const uint32_t unit = c[2] & 0xFFFFu;
        port.transfer_bytes = command == 9 ? unit * (c[3] & 0xFFFFu) * 2 : unit;
      }
    }
    reply(c, command);
    return true;
  case 3: case 5: case 6: case 7: case 8: case 12: {
    if (ports != 1 && ports != 2) return reject(kInvalidEnum);
    auto& port = camera_ports_[ports - 1];
    if (command == 3) { reply(c, command, {port.active}); return true; }
    if (command == 8) { reply(c, command, {port.size == 0}); return true; }
    if (command == 12) { reply(c, command, {port.transfer_bytes}); return true; }
    auto& event = command == 5 ? port.vsync : command == 6 ? port.error : port.complete;
    if (command == 7) {
      const uint32_t address = c[1], size = c[3];
      if (!size || size > kCameraFrameBytes || uint64_t{address} + size > (1ull << 32))
        return reject(kInvalidAddress);
      const auto pages = kernel.memory().write_pages();
      const uint32_t last_page = static_cast<uint32_t>((uint64_t{address} + size - 1) >> 12);
      for (uint32_t page = address >> 12; page <= last_page; ++page)
        if (!pages[page]) return reject(kInvalidAddress);
      port.address = address;
      port.size = size;
    }
    if (!event) event = std::make_shared<Event>();
    if (command == 7) event->signaled = false;
    reply_handle(c, command, kernel.add_handle(event));
    return true;
  }
  case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x12: { // trimming: on, is it, its corners, around the centre
    if (ports != 1 && ports != 2 && command != 0x0E && command != 0x10 && command != 0x12) return reject(kInvalidEnum);
    for (unsigned i = 0; i < 2; ++i) {
      if (!(ports & (1u << i))) continue;
      auto& port = camera_ports_[i];
      if (command == 0x0E) port.trimming = c[2] & 0xFF;
      if (command == 0x10)
        for (unsigned k = 0; k < 4; ++k) port.trim[k] = int16_t(c[2 + k]);
      if (command == 0x12) {
        const int16_t tw = int16_t(c[2]), th = int16_t(c[3]), cw = int16_t(c[4]), ch = int16_t(c[5]);
        port.trim[0] = int16_t((cw - tw) / 2), port.trim[1] = int16_t((ch - th) / 2);
        port.trim[2] = int16_t(port.trim[0] + tw), port.trim[3] = int16_t(port.trim[1] + th);
      }
    }
    const auto& port = camera_ports_[(ports & 1) ? 0 : 1];
    if (command == 0x0F) reply(c, command, {port.trimming});
    else if (command == 0x11) reply(c, command, {uint32_t(port.trim[0]), uint32_t(port.trim[1]), uint32_t(port.trim[2]), uint32_t(port.trim[3])});
    else reply(c, command);
    return true;
  }
  case 0x13: cameras_active_ = c[1] & 7, reply(c, command); return true; // Activate(select): 0 turns them off
  case 0x2B: { // GetStereoCameraCalibrationData: a console's factory calibration (as Citra hands it), not zeroes
    struct {
      uint8_t valid_rotation_xy = 0, padding[3] = {};
      float scale = 1.001776f, rotation_z = 0.008322f, translation_x = -87.70484f, translation_y = -7.640977f,
            rotation_x = 0.0f, rotation_y = 0.0f, view_right = 64.66875f, view_left = 64.76067f, chart = 250.0f,
            between = 35.0f;
      int16_t width = 640, height = 480;
      uint8_t reserved[16] = {};
    } data;
    static_assert(sizeof data == 0x40);
    c[0] = header(0x2B, 17, 0), c[1] = kOk;
    std::memcpy(c + 2, &data, sizeof data);
    return true;
  }
  case 0x1D: case 0x1F: case 0x25: // SetFlip, SetSize, SetOutputFormat(select, value, context)
    for (unsigned i = 0; i < 3; ++i)
      if (c[1] & (1u << i)) (command == 0x1D ? cameras_[i].flip : command == 0x1F ? cameras_[i].size : cameras_[i].format) = c[2] & 0xFF;
    reply(c, command);
    return true;
  case 10: { // GetMaxLines: choose a whole number of aligned lines per transfer.
    const uint32_t width = c[1] & 0xFFFFu, height = c[2] & 0xFFFFu;
    uint32_t lines = width ? std::min(height, 2560u / width) : 0;
    for (; lines && (height % lines || (lines * width * 2) % 256); --lines) {}
    if (!lines) return reject(kMisalignedSize);
    reply(c, command, {lines});
    return true;
  }
  default: return false;
  }
}

void Services::vblank(Kernel& kernel, const Input& input) {
  // the microphone's samples of this refresh: silence, written where the game listens (the buffer's last word is
  // where the next sample goes)
  if (mic_.sampling && mic_.block && mic_.size) {
    static const double rates[4] = {32728.498, 16364.479, 10909.499, 8182.1245};
    const uint32_t width = (mic_.encoding & 1) ? 2 : 1;
    const uint32_t base = mic_.block->mapped_at ? mic_.block->mapped_at : mic_.block->own_address;
    mic_.owed += rates[mic_.rate] / 59.834 * width;
    uint32_t count = static_cast<uint32_t>(mic_.owed) & ~(width - 1);
    mic_.owed -= count;
    while (count && mic_.sampling && base) {
      const uint32_t run = std::min(count, mic_.size - mic_.at);
      // the PC's sound (or silence), signed 16-bit, in the game's encoding: 0 PCM8 unsigned, 1 PCM16 unsigned, 2
      // PCM8 signed, 3 PCM16 signed. shortcut: the gain the game set is not applied
      std::vector<int16_t> heard(run / width);
      if (mic_on) pc_mic::take(heard.data(), uint32_t(heard.size()), rates[mic_.rate]);
      static const bool level_log = std::getenv("CTRN_MIC_LOG") != nullptr; // the loudest sample each second, to check
      if (level_log) {
        static int loudest = 0, refreshes = 0;
        for (int16_t s : heard) loudest = std::max(loudest, std::abs(int(s)));
        if (++refreshes >= 60) std::printf("[mic] loudest %d of 32767%c", loudest, 10), loudest = refreshes = 0;
      }
      std::vector<uint8_t> samples(run, 0);
      for (size_t i = 0; i < heard.size(); ++i) {
        const int s = heard[i];
        if (width == 1) samples[i] = uint8_t(mic_.encoding == 0 ? (s >> 8) + 128 : (s >> 8) & 0xFF);
        else {
          const uint16_t v = uint16_t(mic_.encoding == 1 ? s + 32768 : s);
          samples[i * 2] = uint8_t(v), samples[i * 2 + 1] = uint8_t(v >> 8);
        }
      }
      kernel.memory().write(base + mic_.offset + mic_.at, samples.data(), run);
      mic_.at += run, count -= run;
      if (mic_.at >= mic_.size) {
        mic_.at = 0;
        if (mic_.event) kernel.signal(*mic_.event);
        if (!mic_.loop) mic_.sampling = false;
      }
    }
    if (base && mic_.block->size >= 4) {
      const uint32_t next = mic_.offset + mic_.at;
      kernel.memory().write(base + mic_.block->size - 4, &next, 4);
    }
  }
  for (unsigned i = 0; i < 2; ++i) {
    auto& port = camera_ports_[i];
    if (!port.active) continue;
    if (port.vsync) kernel.signal(*port.vsync);
    if (!port.size) continue;
    camera_picture(kernel, i);
    port.size = 0;
    kernel.signal(*port.complete);
  }
  hid(kernel, input);
}

// the picture of a camera port: the PC's camera brought to the size the game set (the middle of the PC's picture
// when their shapes differ), trimmed, flipped, in YUV422 or RGB565; without it, black
void Services::camera_picture(Kernel& kernel, unsigned index) {
  auto& port = camera_ports_[index];
  // port 1 takes the outer right camera or the inner one, port 2 the outer left
  const CameraSettings& cam = cameras_[index == 1 ? 2 : (cameras_active_ & 2) ? 1 : 0];
  static const uint16_t sizes[8][2] = {{640, 480}, {320, 240}, {160, 120}, {352, 288}, {176, 144}, {256, 192}, {512, 384}, {400, 240}};
  const int cw = sizes[cam.size & 7][0], ch = sizes[cam.size & 7][1];
  int x0 = 0, y0 = 0, w = cw, h = ch;
  if (port.trimming && port.trim[2] > port.trim[0] && port.trim[3] > port.trim[1])
    x0 = std::clamp<int>(port.trim[0], 0, cw - 1), y0 = std::clamp<int>(port.trim[1], 0, ch - 1),
    w = std::min<int>(port.trim[2], cw) - x0, h = std::min<int>(port.trim[3], ch) - y0;
  static std::vector<uint8_t> rgb, out;
  int pw = 0, ph = 0;
  const bool seen = camera_on && pc_camera::latest(rgb, pw, ph);
  out.assign(size_t(w) * h * 2, 0);
  // the PC's picture cropped to the camera's shape, then sampled at each of its points
  double sx = 0, sy = 0, step = 1;
  if (seen) {
    step = std::min(double(pw) / cw, double(ph) / ch);
    sx = (pw - cw * step) / 2, sy = (ph - ch * step) / 2;
  }
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      int cx = x0 + x, cy = y0 + y;
      if (cam.flip == 1 || cam.flip == 3) cx = cw - 1 - cx;
      if (cam.flip == 2 || cam.flip == 3) cy = ch - 1 - cy;
      int r = 0, g = 0, b = 0;
      if (seen) {
        const int px = std::clamp(int(sx + (cx + 0.5) * step), 0, pw - 1), py = std::clamp(int(sy + (cy + 0.5) * step), 0, ph - 1);
        const uint8_t* p = rgb.data() + (size_t(py) * pw + px) * 3;
        r = p[0], g = p[1], b = p[2];
      }
      uint8_t* o = out.data() + (size_t(y) * w + x) * 2;
      if (cam.format == 1) { // RGB565, little-endian
        const uint16_t v = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
        o[0] = uint8_t(v), o[1] = uint8_t(v >> 8);
      } else { // YUV422 (Y U Y V), BT.601 studio range as the console's camera
        o[0] = uint8_t(std::clamp(16 + (66 * r + 129 * g + 25 * b + 128) / 256, 16, 235));
        const int chroma = (x & 1) ? 128 + (112 * r - 94 * g - 18 * b + 128) / 256 : 128 + (-38 * r - 74 * g + 112 * b + 128) / 256;
        o[1] = uint8_t(std::clamp(chroma, 16, 240));
      }
    }
  const uint32_t size = std::min<uint32_t>(port.size, uint32_t(out.size()));
  kernel.memory().write(port.address, out.data(), size);
  if (port.size > size) { // a buffer larger than the picture: the rest left black
    std::vector<uint8_t> rest(port.size - size, 0);
    if (cam.format != 1)
      for (size_t i = 0; i < rest.size(); i += 2) rest[i] = 16, rest[i + 1] = 128;
    kernel.memory().write(port.address + size, rest.data(), uint32_t(rest.size()));
  }
}

void Services::hid(Kernel& kernel, const Input& input) {
  // HID's shared memory (3dbrew, "HID Shared Memory"): the pad at 0x00 and the
  // touch screen at 0xA8 each have a ring of 8 entries. The game reads from the
  // latest index, and the tick at the head changes when the index returns to 0.
  if (!hid_events_[0]) return;
  bool accel = false, gyro = false; // new samples
  if (uint8_t* m = kernel.memory().physical(hid_physical_, 0x1000)) {
    auto put32 = [&](uint32_t at, uint32_t v) { std::memcpy(m + at, &v, 4); };
    auto put16 = [&](uint32_t at, int32_t v) { const uint16_t w = static_cast<uint16_t>(v); std::memcpy(m + at, &w, 2); };
    auto put64 = [&](uint32_t at, uint64_t v) { std::memcpy(m + at, &v, 8); };
    hid_index_ = (hid_index_ + 1) % 8;
    if (hid_index_ == 0) {
      const uint64_t now = kernel.ticks();
      put64(0x08, hid_reset_tick_), put64(0xB0, hid_reset_tick_); // the previous reset
      put64(0x00, now), put64(0xA8, now);
      hid_reset_tick_ = now;
    }
    // the circle pad: about 155 at full tilt, and the four directions as buttons
    const auto axis = [](float v) { return static_cast<int32_t>((v > 1 ? 1 : v < -1 ? -1 : v) * 155.0f); };
    const int32_t x = axis(input.circle_x), y = axis(input.circle_y);
    uint32_t buttons = input.buttons;
    if (x > 77) buttons |= 1u << 28;
    if (x < -77) buttons |= 1u << 29;
    if (y > 77) buttons |= 1u << 30;
    if (y < -77) buttons |= 1u << 31;
    put32(0x10, hid_index_);
    put32(0x1C, buttons); // the raw state
    put16(0x20, x), put16(0x22, y);
    const uint32_t pad = 0x28 + hid_index_ * 0x10;
    put32(pad, buttons), put32(pad + 4, buttons & ~hid_previous_), put32(pad + 8, ~buttons & hid_previous_);
    put16(pad + 12, x), put16(pad + 14, y);
    hid_previous_ = buttons;
    const uint32_t touch = 0xC8 + hid_index_ * 8;
    put32(0xB8, hid_index_);
    for (uint32_t at : {0xC0u, touch}) {
      put16(at, input.touching ? input.touch_x : 0), put16(at + 2, input.touching ? input.touch_y : 0);
      put32(at + 4, input.touching ? 1 : 0);
    }
    // the accelerometer at 0x108, a ring of 8, and the gyroscope at 0x158, a ring of 32 (3dbrew; Citra's layout
    // agrees): x, y, z s16 entries from 0x20, the latest at the index (0x10), the head's ticks as the pad's. Sampled
    // at each sensor's own rate up to now, only while a game has it enabled, as the console's HID module does
    const auto s16 = [](float v) { return static_cast<int32_t>(v > 32767 ? 32767 : v < -32768 ? -32768 : v); };
    const auto sample = [&](uint32_t base, uint32_t ring, uint64_t period, uint64_t& next, uint32_t& index,
                            uint64_t& reset, const int32_t (&entry)[3], const int32_t (&raw)[3]) {
      const uint64_t now = kernel.ticks();
      if (now > next + ring * period) next = now - (ring - 1) * period; // a long stall: the ring's worth, not more
      bool any = false;
      for (; next <= now; next += period, any = true) {
        index = (index + 1) % ring;
        if (index == 0) put64(base + 8, reset), put64(base, next), reset = next;
        for (int i = 0; i < 3; ++i) put16(base + 0x20 + index * 6 + i * 2, entry[i]);
        put32(base + 0x10, index);
      }
      for (int i = 0; i < 3; ++i) put16(base + 0x18 + i * 2, raw[i]);
      return any;
    };
    // inferred from Citra (its authors compared with a console): the raw entries, the sensor's own axes, about
    // twice the accelerometer's entries and the gyroscope's as they are, both reordered
    if (accelerometer_users_) {
      const int32_t a[3] = {s16(input.accel[0] * kAccelPerG), s16(input.accel[1] * kAccelPerG),
                            s16(input.accel[2] * kAccelPerG)};
      accel = sample(0x108, 8, kAccelPeriod, accel_next_, accel_index_, accel_reset_tick_, a,
                     {-2 * a[0], -2 * a[2], 2 * a[1]});
    }
    if (gyroscope_users_) {
      const int32_t g[3] = {s16(input.gyro[0] * kGyroRawPerDps), s16(input.gyro[1] * kGyroRawPerDps),
                            s16(input.gyro[2] * kGyroRawPerDps)};
      gyro = sample(0x158, 32, kGyroPeriod, gyro_next_, gyro_index_, gyro_reset_tick_, g, {g[0], g[2], -g[1]});
    }
  }
  kernel.signal(*hid_events_[0]); // the pad
  kernel.signal(*hid_events_[1]); // the touch screen
  if (accel) kernel.signal(*hid_events_[2]);
  if (gyro) kernel.signal(*hid_events_[3]);
}

namespace cec {

namespace fs = std::filesystem;
// cecd's result codes: module CEC (66), summary "not found", level "status"; descriptions NoData and NotAuthorized
constexpr uint32_t kNoData = 0xC8810BEF, kNotAuthorized = 0xC8810BEA;
// path types (3dbrew, CECD Services): files 1-7 and 100+, folders 10-13
enum : uint32_t {
  kMboxList = 1, kMboxInfo = 2, kInboxInfo = 3, kOutboxInfo = 4, kOutboxIndex = 5, kInboxMessage = 6,
  kOutboxMessage = 7, kRootDir = 10, kMboxDir = 11, kInboxDir = 12, kOutboxDir = 13, kMboxData = 100,
};
// the files' headers: box list "hh" (24 names of 16 bytes from 0x0C), box info "bb" (0x20, then the message
// headers), outbox index "gg" (8, then the message ids); a message starts with its 0x70-byte header, id at 0x20
constexpr uint32_t kListSize = 0x18C, kListBoxes = 24, kBoxInfoHeader = 0x20, kIndexHeader = 8,
                   kMessageHeader = 0x70, kMessageId = 0x20;

bool is_dir(uint32_t type) { return type >= kRootDir && type <= kOutboxDir; }

std::string box_name(uint32_t title) {
  char name[9];
  std::snprintf(name, sizeof name, "%08x", title);
  return name;
}

// a message's file name: "_" and its id in cecd's base64 (6 bits a letter, high bits first)
std::string message_name(const std::vector<uint8_t>& id) {
  static const char kLetters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
  std::string out = "_";
  uint32_t bits = 0, held = 0;
  for (uint8_t b : id) {
    bits = bits << 8 | b, held += 8;
    for (; held >= 6; held -= 6) out += kLetters[bits >> (held - 6) & 0x3F];
  }
  if (held) out += kLetters[bits << (6 - held) & 0x3F];
  return out;
}

fs::path path_of(const fs::path& root, uint32_t title, uint32_t type, const std::vector<uint8_t>& id = {}) {
  const fs::path box = root / "CEC" / box_name(title);
  switch (type) {
  case kMboxList: return root / "CEC" / "MBoxList____";
  case kMboxInfo: return box / "MBoxInfo____";
  case kInboxInfo: return box / "InBox___" / "BoxInfo_____";
  case kOutboxInfo: return box / "OutBox__" / "BoxInfo_____";
  case kOutboxIndex: return box / "OutBox__" / "OBIndex_____";
  case kInboxMessage: return box / "InBox___" / message_name(id);
  case kOutboxMessage: return box / "OutBox__" / message_name(id);
  case kRootDir: return root / "CEC";
  case kMboxDir: return box;
  case kInboxDir: return box / "InBox___";
  case kOutboxDir: return box / "OutBox__";
  default: {
    if (type < kMboxData || type > 999) return {};
    char name[16];
    std::snprintf(name, sizeof name, "MBoxData.%03u", type - kMboxData);
    return box / name;
  }
  }
}

std::vector<uint8_t> load(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

void save(const fs::path& path, const std::vector<uint8_t>& bytes) {
  std::error_code e;
  fs::create_directories(path.parent_path(), e);
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

uint32_t get32(const std::vector<uint8_t>& b, size_t at) {
  uint32_t v = 0;
  if (at + 4 <= b.size()) std::memcpy(&v, b.data() + at, 4);
  return v;
}
void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
  if (b.size() < at + 4) b.resize(at + 4);
  std::memcpy(b.data() + at, &v, 4);
}
void put16(std::vector<uint8_t>& b, size_t at, uint16_t v) {
  if (b.size() < at + 2) b.resize(at + 2);
  std::memcpy(b.data() + at, &v, 2);
}

// the messages waiting in a box's outbox (its files other than BoxInfo and OBIndex), at most 8
std::vector<std::vector<uint8_t>> outbox_messages(const fs::path& root, uint32_t title) {
  std::vector<std::vector<uint8_t>> out;
  std::error_code e;
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(path_of(root, title, kOutboxDir), e))
    if (entry.is_regular_file() && entry.path().filename().string().front() == '_') files.push_back(entry.path());
  std::sort(files.begin(), files.end());
  for (const auto& f : files)
    if (out.size() < 8) out.push_back(load(f));
  return out;
}

// what cecd makes of a box file a title writes with the "check" flag (and of the outbox index SetData gives):
// the right magic, the sizes and counts it keeps itself, the box list with the title's box in it
void check_and_update(const fs::path& root, uint32_t title, uint32_t type, std::vector<uint8_t>& data) {
  switch (type) {
  case kMboxList: {
    if (data.size() < kListSize) data.resize(kListSize);
    if (get32(data, 0) != 0x6868) std::fill(data.begin(), data.end(), 0), put16(data, 0, 0x6868);
    put16(data, 4, 1); // version
    uint16_t boxes = static_cast<uint16_t>(get32(data, 8));
    std::vector<std::string> names;
    if (title) {
      names.push_back(box_name(title));
    } else { // a list rebuilt from the boxes there are
      boxes = 0;
      std::error_code e;
      for (const auto& entry : fs::directory_iterator(path_of(root, 0, kRootDir), e))
        if (entry.is_directory()) names.push_back(entry.path().filename().string());
    }
    for (const std::string& name : names) {
      bool there = false;
      for (uint32_t i = 0; i < boxes && i < kListBoxes; ++i)
        there |= std::strncmp(reinterpret_cast<const char*>(data.data() + 0x0C + i * 16), name.c_str(), 16) == 0;
      if (there || boxes >= kListBoxes) continue;
      std::memset(data.data() + 0x0C + boxes * 16, 0, 16);
      std::memcpy(data.data() + 0x0C + boxes * 16, name.data(), std::min<size_t>(name.size(), 16));
      ++boxes;
    }
    put16(data, 8, boxes);
    break;
  }
  case kMboxInfo:
    put16(data, 0, 0x6363);
    break;
  case kInboxInfo:
  case kOutboxInfo: {
    if (data.size() < kBoxInfoHeader) data.resize(kBoxInfoHeader);
    put16(data, 0, 0x6262);
    if (get32(data, 4) != data.size()) {
      put32(data, 4, kBoxInfoHeader);
      if (type == kOutboxInfo) put32(data, 0x14, 0);
    }
    if (!get32(data, 0x18)) put32(data, 0x18, get32(data, 0x10)); // the batch size: the box's message count
    if (type == kOutboxInfo) { // the headers of the messages in the outbox, after its own
      data.resize(kBoxInfoHeader);
      uint32_t count = 0, box = 0;
      for (const auto& message : outbox_messages(root, title)) {
        if (message.size() < kMessageHeader) continue;
        data.insert(data.end(), message.begin(), message.begin() + kMessageHeader);
        ++count, box += static_cast<uint32_t>(message.size());
      }
      put32(data, 4, static_cast<uint32_t>(data.size())), put32(data, 0x14, count), put32(data, 0x0C, box);
    }
    break;
  }
  case kOutboxIndex: {
    data.assign(kIndexHeader, 0);
    put16(data, 0, 0x6767);
    uint32_t count = 0;
    for (const auto& message : outbox_messages(root, title))
      if (message.size() >= kMessageId + 8) {
        data.insert(data.end(), message.begin() + kMessageId, message.begin() + kMessageId + 8);
        ++count;
      }
    put32(data, 4, count);
    break;
  }
  default: break;
  }
}

} // namespace cec

std::filesystem::path Services::cecd_root() const {
  const char* user = std::getenv("CTRN_USER_DIR");
  return std::filesystem::path(user ? user : "user") / "cec";
}

// cecd, StreetPass: this console never meets another, but the boxes a title makes are kept as the system module
// keeps them in its save data (3dbrew "CECD Services", "CECD Save"): the box list, each box's info, inbox and
// outbox with their infos and index, the messages a title leaves to send. A title checks them back (SM3DL turns
// StreetPass on only if its box is there as cecd would have made it).
bool Services::cecd(Kernel& kernel, uint32_t* c) {
  namespace fs = std::filesystem;
  const uint32_t command = c[0] >> 16;
  for (auto& event : cecd_events_)
    if (!event) event = std::make_shared<Event>();
  const fs::path root = cecd_root();
  std::error_code e;
  // the save data as a console has it from the factory: the folder and an empty box list
  if (const fs::path list = cec::path_of(root, 0, cec::kMboxList); !fs::exists(list, e)) {
    std::vector<uint8_t> empty(cec::kListSize, 0);
    cec::put16(empty, 0, 0x6868), cec::put16(empty, 4, 1);
    cec::save(list, empty);
  }
  const auto bytes_at = [&](uint32_t address, uint32_t size) {
    std::vector<uint8_t> v(size);
    if (size) kernel.memory().read(address, v.data(), size);
    return v;
  };
  const auto give = [&](const std::vector<uint8_t>& bytes, uint32_t to, uint32_t size) {
    const uint32_t n = std::min<uint32_t>(size, static_cast<uint32_t>(bytes.size()));
    if (n) kernel.memory().write(to, bytes.data(), n);
    return n;
  };
  // a request's buffers, told apart by their sizes (descriptor: size << 4 | access bits), from word `from` on
  const auto buffer_of_size = [&](uint32_t from, uint32_t words, uint32_t size) -> uint32_t {
    for (uint32_t i = from; i + 1 < from + words; i += 2)
      if ((c[i] >> 4) == size) return c[i + 1];
    return 0;
  };
  const auto fail = [&](uint32_t code, std::initializer_list<uint32_t> values = {}) {
    reply(c, command, values);
    c[1] = code;
  };
  // writes what a title gives to the file the last Open named, as cecd does: checked first when asked
  const auto write_file = [&](std::vector<uint8_t> data, uint32_t flags) {
    if (cecd_file_.empty() || cec::is_dir(cecd_type_)) return fail(cec::kNotAuthorized);
    if (flags & 0x10) cec::check_and_update(root, cecd_title_, cecd_type_, data);
    cec::save(cecd_file_, data);
    reply(c, command);
  };
  const auto open = [&](uint32_t title, uint32_t type, uint32_t flags) {
    cecd_title_ = title, cecd_type_ = type, cecd_flags_ = flags;
    cecd_file_ = cec::path_of(root, title, type);
  };
  switch (command) {
  case 0x0001: { // Open(title, type, flags; pid): the file's size, or a folder's entries
    open(c[1], c[2], c[3]);
    if (cecd_file_.empty()) return fail(cec::kNoData, {0}), true;
    if (cec::is_dir(cecd_type_)) {
      // flags (3dbrew): 2 read, 4 write, 8 create, 0x10 check
      if (!fs::is_directory(cecd_file_, e)) {
        if (!(cecd_flags_ & 8)) return fail(cec::kNoData, {0}), true;
        fs::create_directories(cecd_file_, e);
      }
      uint32_t entries = 0;
      for (auto it = fs::directory_iterator(cecd_file_, e); it != fs::directory_iterator() && entries < 32; ++it) ++entries;
      reply(c, command, {entries});
      return true;
    }
    if (!fs::exists(cecd_file_, e)) cec::save(cecd_file_, {}); // a file is made as it is opened
    if (cecd_type_ == cec::kMboxData + 50) { // the program id: cecd writes the title's own
      std::vector<uint8_t> id(8, 0);
      cec::put32(id, 0, program_id), cec::put32(id, 4, static_cast<uint32_t>(program_id >> 32));
      cec::save(cecd_file_, id);
    }
    reply(c, command, {static_cast<uint32_t>(fs::file_size(cecd_file_, e))});
    return true;
  }
  case 0x0002: // Read(size; buffer): the size read
    if (cecd_file_.empty() || cec::is_dir(cecd_type_)) return fail(cec::kNotAuthorized, {0}), true;
    reply(c, command, {give(cec::load(cecd_file_), c[3], c[1])});
    return true;
  case 0x0003: // ReadMessage(title, outbox, id size, size; id, buffer)
  case 0x0004: { // ReadMessageWithHMAC(...; id, key, buffer)
    const std::vector<uint8_t> id = bytes_at(buffer_of_size(5, command == 3 ? 4 : 6, c[3]), c[3]);
    const fs::path path = cec::path_of(root, c[1], c[2] ? cec::kOutboxMessage : cec::kInboxMessage, id);
    if (!fs::exists(path, e)) return fail(cec::kNoData, {0}), true;
    reply(c, command, {give(cec::load(path), buffer_of_size(5, command == 3 ? 4 : 6, c[4]), c[4])});
    return true;
  }
  case 0x0005: write_file(bytes_at(c[3], c[1]), cecd_flags_); return true; // Write(size; buffer)
  case 0x0006: // WriteMessage(title, outbox, id size, size; buffer, id)
  case 0x0007: { // WriteMessageWithHMAC(...; buffer, key, id)
    // shortcut: the HMAC-SHA256 cecd puts after the body is not computed (no SHA-256 here); only another console
    // checks it, and none is ever met
    const uint32_t words = command == 6 ? 4 : 6;
    const std::vector<uint8_t> message = bytes_at(buffer_of_size(5, words, c[4]), c[4]);
    const std::vector<uint8_t> id = bytes_at(buffer_of_size(5, words, c[3]), c[3]);
    cec::save(cec::path_of(root, c[1], c[2] ? cec::kOutboxMessage : cec::kInboxMessage, id), message);
    reply(c, command);
    return true;
  }
  case 0x0008: { // Delete(title, type, outbox, id size; id)
    const uint32_t type = c[2];
    fs::path path = cec::path_of(root, c[1], type);
    if ((type == cec::kInboxMessage || type == cec::kOutboxMessage) && c[4])
      path = cec::path_of(root, c[1], c[3] ? cec::kOutboxMessage : cec::kInboxMessage, bytes_at(c[6], c[4]));
    if (path.empty()) return fail(cec::kNoData), true;
    if (cec::is_dir(type)) fs::remove_all(path, e);
    else fs::remove(path, e);
    reply(c, command);
    return true;
  }
  case 0x0009: // SetData(title, size, option; buffer): option 2 is the outbox index
    if (c[3] == 2 && c[2]) {
      std::vector<uint8_t> data = bytes_at(c[5], c[2]);
      cec::check_and_update(root, c[1], cec::kOutboxIndex, data);
      cec::save(cec::path_of(root, c[1], cec::kOutboxIndex), data);
    }
    reply(c, command);
    return true;
  case 0x000A: { // ReadData(size, type, ..., out at c[7]): the system's StreetPass settings, as a console sets them
    // 1: the EULA version (cfg's block 0xD0000), 2: EULA agreed, 3: no parental control. A title reading
    // "not agreed" refuses to turn StreetPass on
    const uint32_t size = c[1], type = c[2], out = c[7];
    const uint8_t data[2] = {static_cast<uint8_t>(type == 1 || type == 2), static_cast<uint8_t>(type == 1)};
    if (out && size) kernel.memory().write(out, data, size < 2 ? size : 2);
    reply(c, command);
    return true;
  }
  case 0x000B: // Start / Stop: a title waits for the state change
  case 0x000C:
    cecd_state_ = command == 0x000B ? 2 : 1;
    kernel.signal(*cecd_events_[1]);
    reply(c, command);
    return true;
  case 0x000E: reply(c, command, {cecd_state_}); return true;
  case 0x000F:
  case 0x0010: {
    const uint32_t handle = kernel.add_handle(cecd_events_[command - 0x000F]);
    c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0, c[3] = handle;
    return true;
  }
  case 0x0011: // OpenAndWrite(size, title, type, flags; pid, buffer)
    open(c[2], c[3], c[4]);
    if (!cecd_file_.empty() && !cec::is_dir(cecd_type_)) write_file(bytes_at(c[8], c[1]), c[4]);
    else fail(cec::kNotAuthorized);
    return true;
  case 0x0012: // OpenAndRead(size, title, type, flags; pid, buffer): the size read
    open(c[2], c[3], c[4]);
    if (cecd_file_.empty() || cec::is_dir(cecd_type_)) return fail(cec::kNotAuthorized, {0}), true;
    if (!fs::exists(cecd_file_, e)) return fail(cec::kNoData, {0}), true;
    reply(c, command, {give(cec::load(cecd_file_), c[8], c[1])});
    return true;
  default:
    // the rest (the info buffer, the daemon's state for the system) has nothing to give on a console that meets
    // no other: success, outputs zeroed
    reply(c, command);
    for (int i = 2; i < 8; ++i) c[i] = 0;
    return true;
  }
}

// nfc:u (nfc:m the same): a New 3DS's amiibo reader, with the amiibo the player put on it (F1: amiibo_place). An
// amiibo is the dump of the player's own figure or card (.bin: the 540 bytes of its NTAG215), read without its keys:
// what tells a game which amiibo it is (its UID, its model) is plain there; its owner, nickname and games' data are
// encrypted, so it reads as the console owner's (their Mii), its nickname from the file's name, and the data a game
// writes on it are kept here (<user>/amiibo/<UID>.bin): the player's dump is never written.
// States, result words and layouts as Azahar's NFC service has them.
namespace {
constexpr uint32_t kNfcInvalidOperation = 0xC8A17600, kNfcNeedCreate = 0xC8A17620, kNfcAlreadyCreated = 0xC8A17630,
                   kNfcAccessIdMismatch = 0xC8A17638, kNfcInvalidArgumentValue = 0xC8E17450,
                   kNfcInvalidArgument = 0xC8E17451;
// the reader's states (GetStatus)
enum : uint8_t { kNfcOff, kNfcReady, kNfcSearching, kNfcFound, kNfcRemoved, kNfcMounted, kNfcPartlyMounted };
constexpr uint32_t kAppArea = 0xD8; // a game's data on an amiibo
constexpr uint32_t kAmiiboDump = 0x21C;

// the static buffers a request sent: their address and size, in order
std::vector<std::pair<uint32_t, uint32_t>> sent_statics(const uint32_t* c) {
  std::vector<std::pair<uint32_t, uint32_t>> out;
  const uint32_t first = 1 + (c[0] >> 6 & 0x3F), end = first + (c[0] & 0x3F);
  for (uint32_t i = first; i < end;) {
    const uint32_t d = c[i];
    if ((d & 0xF) == 2) out.push_back({c[i + 1], d >> 14}), i += 2;
    else if ((d & 0xF) == 0) i += 2 + (d >> 26); // handles (or the PID: one word)
    else i += 2;                                 // a buffer mapped
  }
  return out;
}

// today, as the NFC service writes a date: year (16 bits), month, day
void put_today(uint8_t* at) {
  const std::time_t now = std::time(nullptr);
  const std::tm* t = std::localtime(&now);
  const uint16_t year = uint16_t(t ? t->tm_year + 1900 : 2000);
  std::memcpy(at, &year, 2);
  at[2] = uint8_t(t ? t->tm_mon + 1 : 1), at[3] = uint8_t(t ? t->tm_mday : 1);
}

std::filesystem::path amiibo_data_file(const std::vector<uint8_t>& dump) {
  const char* user = std::getenv("CTRN_USER_DIR");
  char name[20];
  std::snprintf(name, sizeof name, "%02X%02X%02X%02X%02X%02X%02X.bin", dump[0], dump[1], dump[2], dump[3], dump[4], dump[5], dump[6]);
  return std::filesystem::path(user ? user : "user") / "amiibo" / name;
}

// the file's name, after the last " - " ("[AC] AF1 - Stitches")
std::u16string amiibo_name(const std::filesystem::path& file) {
  std::u16string name = file.stem().u16string();
  if (const size_t dash = name.rfind(u" - "); dash != std::u16string::npos && dash + 3 < name.size()) name = name.substr(dash + 3);
  return name;
}
} // namespace

// what a game wrote on the amiibo, kept: "CTRA", the access id, the write counter, created, the 0xD8 bytes
void Services::amiibo_save() {
  std::vector<uint8_t> out(16 + kAppArea);
  std::memcpy(out.data(), "CTRA", 4);
  std::memcpy(out.data() + 4, &amiibo_.access_id, 4);
  std::memcpy(out.data() + 8, &amiibo_.app_writes, 2);
  out[10] = amiibo_.created;
  std::memcpy(out.data() + 16, amiibo_.app.data(), kAppArea);
  const std::filesystem::path file = amiibo_data_file(amiibo_.dump);
  std::error_code ignored;
  std::filesystem::create_directories(file.parent_path(), ignored);
  std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}

std::wstring Services::amiibo_label() const { return std::filesystem::path(amiibo_name(amiibo_.file)).wstring(); }

std::string Services::amiibo_picture_name() const {
  if (amiibo_.dump.size() < 0x5C) return {};
  char name[40];
  const uint8_t* m = amiibo_.dump.data() + 0x54;
  std::snprintf(name, sizeof name, "icon_%02x%02x%02x%02x-%02x%02x%02x%02x.png", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
  return name;
}

std::filesystem::path Services::amiibo_picture() const {
  const std::string name = amiibo_picture_name();
  if (name.empty()) return {};
  std::error_code error;
  for (const char* kind : {".png", ".jpg", ".webp"})
    if (auto file = std::filesystem::path(amiibo_.file).replace_extension(kind); std::filesystem::exists(file, error)) return file;
  std::vector<std::filesystem::path> folders;
  if (const char* dir = std::getenv("CTRN_AMIIBO_DIR"); dir && *dir) folders.push_back(dir);
  if (const char* user = std::getenv("CTRN_USER_DIR")) folders.push_back(std::filesystem::path(user).parent_path() / "amiibo");
  for (const auto& folder : folders)
    if (auto file = folder / "images" / name; std::filesystem::exists(file, error)) return file;
  return {};
}

void Services::amiibo_place(Kernel& kernel, const std::filesystem::path& file) {
  if (!amiibo_.file.empty()) { // the one there lifted: a game that read it sees it go
    amiibo_ = Amiibo{};
    if (nfc_state_ == kNfcFound || nfc_state_ == kNfcMounted || nfc_state_ == kNfcPartlyMounted) {
      nfc_state_ = kNfcRemoved, nfc_open_ = false;
      if (nfc_events_[0]) nfc_events_[0]->signaled = false;
      if (nfc_events_[1]) kernel.signal(*nfc_events_[1]);
    }
    std::printf("[host] amiibo: lifted from the reader\n");
    amiibo_did = kAmiiboLifted;
  }
  if (file.empty()) return;
  std::ifstream in(file, std::ios::binary);
  std::vector<uint8_t> dump((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (dump.size() < kAmiiboDump || dump[0x10] != 0xA5) { // NTAG215's user memory starts with A5
    std::printf("[host] amiibo: %s is not an amiibo's dump (540 bytes, A5 at 0x10)\n", file.string().c_str());
    amiibo_did = kAmiiboWrong;
    return;
  }
  amiibo_.file = file, amiibo_.dump = std::move(dump);
  amiibo_did = kAmiiboPlaced;
  // its nickname: 10 characters at most
  amiibo_.name = amiibo_name(file).substr(0, 10);
  std::ifstream kept(amiibo_data_file(amiibo_.dump), std::ios::binary);
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(kept)), std::istreambuf_iterator<char>());
  if (data.size() == 16 + kAppArea && std::memcmp(data.data(), "CTRA", 4) == 0) {
    std::memcpy(&amiibo_.access_id, data.data() + 4, 4);
    std::memcpy(&amiibo_.app_writes, data.data() + 8, 2);
    amiibo_.created = data[10] != 0;
    std::memcpy(amiibo_.app.data(), data.data() + 16, kAppArea);
  }
  std::printf("[host] amiibo: %s on the reader (model %02X%02X%02X%02X%02X%02X%02X%02X)\n", file.filename().string().c_str(),
              amiibo_.dump[0x54], amiibo_.dump[0x55], amiibo_.dump[0x56], amiibo_.dump[0x57], amiibo_.dump[0x58],
              amiibo_.dump[0x59], amiibo_.dump[0x5A], amiibo_.dump[0x5B]);
  if (nfc_state_ == kNfcSearching) amiibo_found(kernel);
}

// the reader, searching, finds the amiibo on it
void Services::amiibo_found(Kernel& kernel) {
  nfc_state_ = kNfcFound;
  if (nfc_events_[1]) nfc_events_[1]->signaled = false;
  if (nfc_events_[0]) kernel.signal(*nfc_events_[0]);
}

void Services::read_jump(Kernel& kernel) {
  const char* path = std::getenv("CTRN_JUMPED_FROM");
  if (!path) return;
  Jump jump;
  std::ifstream in(path, std::ios::binary);
  if (!in.read(reinterpret_cast<char*>(&jump), sizeof jump) || std::memcmp(jump.magic, "CTRNJUMP", 8) != 0) {
    std::printf("[host] %s: not a jump's state from this host, ignored\n", path);
    return;
  }
  jump_ = jump, jumped_ = true;
  // what Rosalina keeps across the jump: its plugin loader's settings and the functions copied into its code
  plg_ = jump.plg, next_game_unpatched_ = jump.unpatched;
  for (int i = 0; i < 3 && jump.slots_set; ++i)
    if (uint8_t* slot = kernel.rosalina_slot(i)) std::memcpy(slot, jump.slots[i], 128);
  std::printf("[host] started by %016llx's jump (plugin loader %s)\n", static_cast<unsigned long long>(jump.from),
              plg_.enabled ? "on" : "off");
}

// code the game runs that is not its own nor a CRO (Luma's plugin, Rosalina's function unpacking it), translated
// apart by the launcher: added when its module is there; else saved (its bytes, where they run and an entry) and the
// run stops for the launcher to translate it and start the game again
bool Services::add_code(Kernel& kernel, uint32_t base, const std::vector<uint8_t>& bytes, uint32_t entry) {
  const char* dir = std::getenv("CTRN_MODULES_DIR");
  if (!dir || !module) return false;
  uint64_t hash = 14695981039346656037ull;
  for (const uint8_t b : bytes) hash = (hash ^ b) * 1099511628211ull;
  char name[32];
  std::snprintf(name, sizeof name, "%08x-%016llx", base, static_cast<unsigned long long>(hash));
  const std::filesystem::path stem = std::filesystem::path(dir) / name;
#if defined(_WIN32)
  const std::filesystem::path library = stem.string() + ".dll";
#else
  // shortcut: Module::load opens CTRN_MODULE_FILE in place of the path on Android, upgrade when a plugin runs there
  const std::filesystem::path library = stem.string() + ".so";
#endif
  std::error_code ignored;
  // the code there now against what was added there before: the entry may run from one of them as it is
  module->refresh_added(base, bytes.data(), static_cast<uint32_t>(bytes.size()));
  if (module->lookup(entry) || module->lookup(entry | 1)) return true;
  if (std::filesystem::exists(library, ignored)) {
    std::string error;
    // the entry wanted among what it translated (a function first run now, past its hints: learned below)
    if (module->add(library.string(), bytes.data(), base, static_cast<uint32_t>(bytes.size()), error, entry)) return true;
    std::printf("[host] %s: %s\n", library.string().c_str(), error.c_str());
  }
  // the same code with other data around it (a plugin's own memory, its variables changing from run to run): one
  // translated before at that base, the newest first, when the code it translated is there as it was
  char prefix[16];
  std::snprintf(prefix, sizeof prefix, "%08x-", base);
  std::vector<std::filesystem::path> before;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ignored)) {
    const std::string file = entry.path().filename().string();
    if (file.rfind(prefix, 0) == 0 && entry.path().extension() == library.extension() && entry.path() != library)
      before.push_back(entry.path());
  }
  std::sort(before.begin(), before.end(), [](const auto& a, const auto& b) {
    std::error_code e;
    return std::filesystem::last_write_time(a, e) > std::filesystem::last_write_time(b, e);
  });
  // (its functions whose code changed left stale; the one wanted, entry, must be there as it is now)
  for (const auto& older : before) {
    std::string error;
    if (module->add(older.string(), bytes.data(), base, static_cast<uint32_t>(bytes.size()), error, entry)) return true;
  }
  // translated before from these very bytes without that entry: one more hint, built again
  bool hint_added = false;
  if (std::filesystem::exists(stem.string() + ".hints", ignored)) {
    bool known = false;
    std::ifstream hints(stem.string() + ".hints");
    for (std::string word; !known && hints >> word;) known = std::strtoul(word.c_str(), nullptr, 16) == entry;
    hints.close();
    if (!known) std::ofstream(stem.string() + ".hints", std::ios::app) << std::hex << std::uppercase << entry << "\n";
    hint_added = !known;
  }
  const char* rebuilt = std::getenv("CTRN_MODULES_REBUILT");
  if (!hint_added && std::filesystem::exists(library, ignored) &&
      (";" + std::string(rebuilt ? rebuilt : "") + ";").find(";" + std::string(name) + ";") != std::string::npos)
    return false; // built again this start and still not right: the launcher's to learn
  std::filesystem::create_directories(dir, ignored);
  std::ofstream(stem.string() + ".bin", std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  // its function starts: the entry, and those learned at that base before (code a plugin writes in its memory as it
  // runs, at places that change: all of them in the one translation). One that is data in these bytes is translated
  // too, and stale (Module::refresh), never run
  if (!std::filesystem::exists(stem.string() + ".hints", ignored)) {
    std::ofstream hints(stem.string() + ".hints");
    hints << std::hex << std::uppercase << entry << "\n";
    for (const auto& older : before) {
      std::ifstream known(std::filesystem::path(older).replace_extension(".hints"));
      for (std::string word; known >> word;) hints << word << "\n";
    }
  }
  kernel.stop("code " + std::string(name) + " saved for translation");
  return false;
}

// Luma's plugin loader as the game starts (plg:ldr 1, Rosalina's TryToLoadPlugin): the 3GX its settings name, its
// code unpacked by the function the launcher set and checked against its checksum, mapped at 0x07000000 with its
// heap; the game's main thread calls the plugin's entry before the game's
void Services::load_plugin(Kernel& kernel) {
  // shortcut: the loader's on/off is Luma's saved setting on a console; here what a jump left, upgrade when a plugin
  // is to load from the HOME Menu's start
  if (!jumped_ || !plg_.enabled) return;
  const uint32_t low = static_cast<uint32_t>(program_id);
  const char* user = std::getenv("CTRN_USER_DIR");
  const std::filesystem::path sd = std::filesystem::path(user ? user : "user") / "sdmc";
  std::filesystem::path path;
  const bool from_user = plg_.user_params && (!plg_.low_title_id || plg_.low_title_id == low);
  if (from_user) {
    if (!plg_.persistent) plg_.user_params = false;
    std::string name = plg_.path;
    if (name.rfind("sdmc:", 0) == 0) name.erase(0, 5);
    while (!name.empty() && name.front() == '/') name.erase(0, 1);
    path = sd / std::filesystem::u8path(name);
  } else { // the title's own: /luma/plugins/<title>/*.3gx, else /luma/plugins/default.3gx
    char title[17];
    std::snprintf(title, sizeof title, "%016llX", static_cast<unsigned long long>(program_id));
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(sd / "luma" / "plugins" / title, error))
      if (entry.path().extension() == ".3gx") { path = entry.path(); break; }
    if (path.empty() && std::filesystem::exists(sd / "luma" / "plugins" / "default.3gx", error))
      path = sd / "luma" / "plugins" / "default.3gx";
    if (path.empty()) return;
  }
  auto fail = [&](const char* why) { std::printf("[host] plugin %s not loaded: %s\n", path.string().c_str(), why); };
  std::ifstream in(path, std::ios::binary);
  std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (file.size() < 0x94) return fail("not a plugin");
  auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= file.size()) std::memcpy(&v, file.data() + at, 4); return v; };
  // "3GX$0002" (Luma reads it as version 3, its header 0x94 bytes) or "3GX$0003" with its header's size
  if (std::memcmp(file.data(), "3GX$000", 7) != 0 || (file[7] != '2' && file[7] != '3')) return fail("not a 3GX of version 2 or 3");
  const uint32_t flags = u32(0x30), checksum = u32(0x34);
  const uint32_t code_offset = u32(0x58), code_size = u32(0x64), rodata_size = u32(0x68), data_size = u32(0x6C),
                 bss_size = u32(0x70), targets = u32(0x80), targets_at = u32(0x84);
  if ((flags >> 4 & 3) == 1) return fail("only for emulators");
  bool compatible = targets == 0;
  for (uint32_t i = 0; i < targets && !compatible; ++i) compatible = u32(targets_at + i * 4) == low;
  if (!compatible) return fail("not for this title");
  if (flags & 1) { // Luma's Read_3gx_EmbeddedPayloads: its own load function (up to a NOP) and arguments, over the launcher's
    uint8_t* to = kernel.rosalina_slot(2);
    if (!to) return fail("no rosalina (Luma's boot.firm on the SD card) to hold its load function");
    int i = 0;
    for (const uint32_t at = u32(0x74); i < 32 && u32(at + i * 4) != 0xE320F000u; ++i) {
      const uint32_t word = u32(at + i * 4);
      std::memcpy(to + i * 4, &word, 4);
    }
    if (i == 32) return fail("invalid save/load payloads (its load function has no end)");
    for (int k = 0; k < 4; ++k) plg_.exe_load_args[k] = u32(0x38 + k * 4);
    plg_.exe_load_set = true;
  }
  const uint32_t sizes[] = {5u << 20, 2u << 20, 10u << 20, 5u << 20}, block = sizes[flags >> 2 & 3];
  const uint32_t size = code_size + rodata_size + data_size;
  const uint32_t exe = (0x100 + size + bss_size + 0x1000) & ~0xFFFu;
  if (exe > block || code_offset + size > file.size()) return fail("too big for its memory region");
  if (!plg_.exe_load_set) return fail("it needs a load function (none set)");
  // the block from the top of the application's memory, taken from what the game is told it has (Luma's mode 3 and
  // New 3DS way; shortcut: the swap strategy's own block, upgrade when a plugin without mode 3 runs)
  const uint32_t physical = kernel.allocate(Kernel::kApplication, block, true);
  if (!physical) return fail("no memory for its block");
  uint8_t* config = kernel.memory().physical(Memory::kAxi, 0x100); // 0x1FF80000, the kernel's configuration
  uint32_t app_memory;
  std::memcpy(&app_memory, config + 0x40, 4);
  app_memory -= block;
  std::memcpy(config + 0x40, &app_memory, 4);
  const uint32_t heap = 0x06000000 | ((physical + exe) & 0xFFFFF), heap_size = block - exe;
  kernel.memory().all_writable(); // Luma's TryToLoadPlugin: the game's pages RWX first (the plugin patches its code)
  // Luma's kernel maps the physical memory at its address | 0x80000000 in every process (its hook runs there, the
  // plugin writes through it)
  for (const auto [at, size] : {std::pair{Memory::kFcram, Memory::fcram_size}, std::pair{Memory::kVram, Memory::kVramSize},
                                std::pair{Memory::kDspRam, Memory::kDspRamSize}, std::pair{Memory::kAxi, Memory::kAxiSize},
                                std::pair{Memory::kGpuIo, Memory::kGpuIoSize}})
    kernel.memory().map(at | 0x80000000u, at, size, true);
  kernel.memory().map(0x07000000, physical, exe, true);
  kernel.memory().map(heap, physical + exe, heap_size, true);
  std::memset(kernel.memory().physical(physical, block), 0, block);
  kernel.memory().write(0x07000100, file.data() + code_offset, size);
  // the code unpacked by rosalina's loadExeFunc (what the launcher left there): rosalina's page that holds it,
  // translated apart and run natively, its arguments in the heap for the time of the call (Luma's g_loadExeArgs)
  const uint32_t slot = kernel.rosalina_slot_address(2);
  if (!slot) return fail("no rosalina (Luma's boot.firm on the SD card) to hold its load function");
  const uint32_t first = slot & ~0xFFFu, last = (slot + 128 + 0xFFF) & ~0xFFFu;
  const uint8_t* text = kernel.rosalina_slot(2) - (slot - first);
  if (!add_code(kernel, first, std::vector<uint8_t>(text, text + (last - first)), slot)) return;
  kernel.memory().write(heap, plg_.exe_load_args, sizeof plg_.exe_load_args);
  uint32_t sum = 0;
  const bool ran = kernel.call(slot, 0x07000100, 0x07000100 + size, heap, sum);
  std::memset(kernel.memory().physical(physical + exe, heap_size), 0, heap_size);
  // Luma's Reset_3gx_LoadParams: the slot back to "bx lr" and NOPs, its arguments gone
  uint8_t* code = kernel.rosalina_slot(2);
  for (int i = 0; i < 32; ++i) std::memcpy(code + i * 4, i ? "\x00\xF0\x20\xE3" : "\x1E\xFF\x2F\xE1", 4);
  std::memset(plg_.exe_load_args, 0, sizeof plg_.exe_load_args), plg_.exe_load_set = false;
  if (!ran) return fail("its load function does not run natively (no code, or an svc)");
  if (sum != checksum) {
    std::printf("[host] plugin: checksum %08x, the plugin says %08x\n", sum, checksum);
    return fail("this plugin file is corrupted (its checksum)");
  }
  // its header (Luma's PluginHeader, 0x100 bytes), then its code from 0x07000100
  uint8_t header[0x100] = {};
  auto put = [&](uint32_t at, uint32_t v) { std::memcpy(header + at, &v, 4); };
  put(0x00, 0x24584733), put(0x04, u32(0x08)), put(0x08, heap), put(0x0C, heap_size), put(0x10, exe);
  // the event and reply words are rosalina's, given as their physical address | 0x80000000 (Luma's PA_FROM_VA_PTR,
  // through the kernel's mirror): here two words of a page of the loader's own, the event PLG_OK (0) as Luma leaves
  // it at load (CTGP-7's plugin works on them atomically: 0 there, it read address 0). Shortcut: no event sent
  // after, upgrade when sleep, the HOME Menu or exit are told to the plugin
  if (!plg_words_) plg_words_ = kernel.allocate(Kernel::kBase, 0x1000, false);
  if (plg_words_) {
    std::memset(kernel.memory().physical(plg_words_, 8), 0, 8);
    put(0x18, plg_words_ | 0x80000000u), put(0x1C, (plg_words_ + 4) | 0x80000000u);
  }
  const uint64_t timeout = 10000000000ull;
  std::memcpy(header + 0x28, &timeout, 8);
  if (from_user) std::memcpy(header + 0x80, plg_.config, sizeof plg_.config);
  kernel.memory().write(0x07000000, header, sizeof header);
  // the plugin last loaded, as the SD card names it (plg:ldr 10)
  std::snprintf(plg_.plugin_path, sizeof plg_.plugin_path, "/%s", std::filesystem::relative(path, sd).generic_string().c_str());
  const uint8_t* exe_bytes = kernel.memory().physical(physical, exe);
  if (!add_code(kernel, 0x07000000, std::vector<uint8_t>(exe_bytes, exe_bytes + exe), 0x07000100)) return;
  // Luma's hook at the game's entry calls the plugin's
  kernel.run_first(0x07000100);
  // the plugin unpacks more of itself over its code: what is there then translated, its old translation dropped
  // code it wrote into memory of its own (CTGP-7's: branches at 01e80000, where a svc of the game's now goes, to its
  // hooks' code in its heap): the mapped pages around it as they are, at most 8 each side (not a whole heap),
  // translated apart the same way
  kernel.on_missing_code = [this, &kernel, exe](uint32_t address) {
    if (address - 0x07000000 < exe) {
      const uint8_t* now = kernel.memory().physical(kernel.memory().to_physical(0x07000000), exe);
      return now && add_code(kernel, 0x07000000, std::vector<uint8_t>(now, now + exe), address & ~1u);
    }
    if (address < 0x00100000 || kernel.game_code(address)) return false;
    uint8_t* const* pages = kernel.memory().read_pages();
    uint32_t first = address >> 12, last = first;
    if (!pages[first]) return false;
    while (first > 0 && pages[first - 1] && (address >> 12) - first < 8) --first;
    while (last < 0xFFFFF && pages[last + 1] && last - (address >> 12) < 8) ++last;
    std::vector<uint8_t> bytes((last - first + 1) << 12);
    kernel.memory().read(first << 12, bytes.data(), static_cast<uint32_t>(bytes.size()));
    return add_code(kernel, first << 12, bytes, address & ~1u);
  };
  // code it writes over its own and runs once it invalidated the instruction cache (CTGP-7's: more of itself
  // unpacked as the menu comes): what was translated before no longer what is there, that is translated
  kernel.on_code_written = [this, &kernel, exe](uint32_t address, uint32_t size) {
    if (address >= 0x07000000 + exe || address + uint64_t{size} <= 0x07000000) return;
    // its functions whose code changed left stale: the first one entered is translated anew (on_missing_code)
    if (const uint8_t* now = kernel.memory().physical(kernel.memory().to_physical(0x07000000), exe))
      module->refresh_added(0x07000000, now, exe);
  };
  std::printf("[host] plugin %s loaded (checksum %08x): its entry runs before the game's\n", path.string().c_str(), sum);
}

namespace {

// AES-128, the console's AES engine's cipher (FIPS-197), for ps:ps
struct Aes {
  uint8_t round[176];
  static const uint8_t* sbox(bool inverse) {
    static uint8_t s[256], inv[256];
    static const bool made = [] {
      auto rotl = [](uint8_t x, int n) { return static_cast<uint8_t>(x << n | x >> (8 - n)); };
      uint8_t p = 1, q = 1;
      do { // p runs through the field's elements, q through their inverses
        p = static_cast<uint8_t>(p ^ (p << 1) ^ (p & 0x80 ? 0x1B : 0));
        q ^= static_cast<uint8_t>(q << 1), q ^= static_cast<uint8_t>(q << 2), q ^= static_cast<uint8_t>(q << 4);
        if (q & 0x80) q ^= 0x09;
        s[p] = static_cast<uint8_t>(q ^ rotl(q, 1) ^ rotl(q, 2) ^ rotl(q, 3) ^ rotl(q, 4) ^ 0x63);
      } while (p != 1);
      s[0] = 0x63;
      for (int i = 0; i < 256; ++i) inv[s[i]] = static_cast<uint8_t>(i);
      return true;
    }();
    (void)made;
    return inverse ? inv : s;
  }
  static uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (; b; b >>= 1, a = static_cast<uint8_t>(a << 1 ^ (a & 0x80 ? 0x1B : 0)))
      if (b & 1) p ^= a;
    return p;
  }
  explicit Aes(const uint8_t key[16]) {
    const uint8_t* s = sbox(false);
    std::memcpy(round, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
      uint8_t t[4] = {round[i - 4], round[i - 3], round[i - 2], round[i - 1]};
      if (i % 16 == 0) {
        const uint8_t first = t[0];
        t[0] = static_cast<uint8_t>(s[t[1]] ^ rcon), t[1] = s[t[2]], t[2] = s[t[3]], t[3] = s[first];
        rcon = mul(rcon, 2);
      }
      for (int j = 0; j < 4; ++j) round[i + j] = round[i - 16 + j] ^ t[j];
    }
  }
  void encrypt(uint8_t b[16]) const {
    const uint8_t* s = sbox(false);
    for (int i = 0; i < 16; ++i) b[i] ^= round[i];
    for (int r = 1; r <= 10; ++r) {
      uint8_t t[16];
      for (int i = 0; i < 16; ++i) t[i] = s[b[(i + 4 * (i % 4)) % 16]]; // SubBytes, ShiftRows
      for (int c = 0; c < 4 && r < 10; ++c) { // MixColumns
        uint8_t* col = t + 4 * c;
        const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        col[0] = mul(a0, 2) ^ mul(a1, 3) ^ a2 ^ a3, col[1] = a0 ^ mul(a1, 2) ^ mul(a2, 3) ^ a3;
        col[2] = a0 ^ a1 ^ mul(a2, 2) ^ mul(a3, 3), col[3] = mul(a0, 3) ^ a1 ^ a2 ^ mul(a3, 2);
      }
      for (int i = 0; i < 16; ++i) b[i] = t[i] ^ round[16 * r + i];
    }
  }
  void decrypt(uint8_t b[16]) const {
    const uint8_t* inv = sbox(true);
    for (int i = 0; i < 16; ++i) b[i] ^= round[160 + i];
    for (int r = 9; r >= 0; --r) {
      uint8_t t[16];
      for (int i = 0; i < 16; ++i) t[(i + 4 * (i % 4)) % 16] = inv[b[i]]; // InvShiftRows, InvSubBytes
      for (int i = 0; i < 16; ++i) t[i] ^= round[16 * r + i];
      for (int c = 0; c < 4 && r > 0; ++c) { // InvMixColumns
        uint8_t* col = t + 4 * c;
        const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        col[0] = mul(a0, 14) ^ mul(a1, 11) ^ mul(a2, 13) ^ mul(a3, 9);
        col[1] = mul(a0, 9) ^ mul(a1, 14) ^ mul(a2, 11) ^ mul(a3, 13);
        col[2] = mul(a0, 13) ^ mul(a1, 9) ^ mul(a2, 14) ^ mul(a3, 11);
        col[3] = mul(a0, 11) ^ mul(a1, 13) ^ mul(a2, 9) ^ mul(a3, 14);
      }
      std::memcpy(b, t, 16);
    }
  }
};

// FIPS-197's example (appendix C.1), once: a cipher that does not give it is not used
bool aes_checked() {
  static const bool ok = [] {
    uint8_t key[16], block[16];
    for (int i = 0; i < 16; ++i) key[i] = static_cast<uint8_t>(i), block[i] = static_cast<uint8_t>(i * 0x11);
    const uint8_t expected[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    const Aes aes(key);
    aes.encrypt(block);
    if (std::memcmp(block, expected, 16) != 0) return false;
    aes.decrypt(block);
    for (int i = 0; i < 16; ++i)
      if (block[i] != i * 0x11) return false;
    return true;
  }();
  return ok;
}

// a keyslot's normal key from the player's console's keys (aes_keys.txt as Azahar keeps it: slot0xNNKeyN, else
// KeyX and KeyY through the console's key scrambler); false without it
bool console_key(uint32_t slot, uint8_t key[16]) {
  static std::map<std::string, std::array<uint8_t, 16>> keys = [] {
    std::map<std::string, std::array<uint8_t, 16>> read;
    std::filesystem::path path;
    if (const char* given = std::getenv("CTRN_AES_KEYS")) path = given;
    else if (const char* appdata = std::getenv("APPDATA")) path = std::filesystem::path(appdata) / "Azahar" / "sysdata" / "aes_keys.txt";
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
      const size_t equal = line.find('=');
      if (equal == std::string::npos || line.size() < equal + 33) continue;
      std::array<uint8_t, 16> value;
      bool hex = true;
      for (int i = 0; i < 16 && hex; ++i) {
        unsigned byte;
        hex = std::sscanf(line.c_str() + equal + 1 + 2 * i, "%2x", &byte) == 1, value[i] = static_cast<uint8_t>(byte);
      }
      std::string name = line.substr(0, equal);
      for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (hex) read[name] = value;
    }
    std::printf("[host] the console's AES keys: %zu from %s\n", read.size(), path.string().c_str());
    return read;
  }();
  char name[24];
  std::snprintf(name, sizeof name, "slot0x%02xkeyn", slot);
  if (auto found = keys.find(name); found != keys.end()) return std::memcpy(key, found->second.data(), 16), true;
  std::snprintf(name, sizeof name, "slot0x%02xkeyx", slot);
  const auto x = keys.find(name);
  std::snprintf(name, sizeof name, "slot0x%02xkeyy", slot);
  const auto y = keys.find(name);
  if (x == keys.end() || y == keys.end()) return false;
  // the scrambler: ((KeyX <<< 2) ^ KeyY) + C <<< 87, 128-bit big-endian numbers
  using U = unsigned __int128;
  auto number = [](const uint8_t* b) { U v = 0; for (int i = 0; i < 16; ++i) v = v << 8 | b[i]; return v; };
  auto rotl = [](U v, int n) { return v << n | v >> (128 - n); };
  const uint8_t constant[16] = {0x1F, 0xF9, 0xE9, 0xAA, 0xC5, 0xFE, 0x04, 0x08, 0x02, 0x45, 0x91, 0xDC, 0x5D, 0x52, 0x76, 0x8A};
  U normal = rotl((rotl(number(x->second.data()), 2) ^ number(y->second.data())) + number(constant), 87);
  for (int i = 15; i >= 0; --i) key[i] = static_cast<uint8_t>(normal), normal >>= 8;
  return true;
}

} // namespace

bool Services::ps_aes(Kernel& kernel, uint32_t* c) {
  const uint32_t size = c[1], algorithm = c[7], type = c[8], from = c[10], to = c[12];
  // the key types' keyslots (3dbrew, PS:EncryptDecryptAes)
  static const uint8_t slots[10] = {0x0D, 0x2D, 0x31, 0x38, 0x32, 0x39, 0x2E, 0, 0x36, 0x39};
  uint8_t key[16];
  const char* missing = !aes_checked() ? "the cipher fails its own check"
                        : type > 9 || !slots[type] ? "an unknown key type"
                        : algorithm > 3 ? "CCM (algorithms 4 and 5) is not native yet"
                        : !console_key(slots[type], key) ? "the console's key for it is not in aes_keys.txt (CTRN_AES_KEYS, else Azahar's)"
                        : nullptr;
  if (missing) {
    char why[200];
    std::snprintf(why, sizeof why, "ps:ps EncryptDecryptAes (algorithm %u, key type %u): %s", algorithm, type, missing);
    kernel.stop(why);
    c[0] = header(4, 1, 0), c[1] = 0xD9001830;
    return true;
  }
  const Aes aes(key);
  uint8_t iv[16];
  std::memcpy(iv, c + 3, 16);
  std::vector<uint8_t> data(size & ~15u);
  kernel.memory().read(from, data.data(), static_cast<uint32_t>(data.size()));
  for (size_t at = 0; at < data.size(); at += 16) {
    uint8_t* block = data.data() + at;
    if (algorithm == 0) { // CBC encrypt
      for (int i = 0; i < 16; ++i) block[i] ^= iv[i];
      aes.encrypt(block);
      std::memcpy(iv, block, 16);
    } else if (algorithm == 1) { // CBC decrypt
      uint8_t cipher[16];
      std::memcpy(cipher, block, 16);
      aes.decrypt(block);
      for (int i = 0; i < 16; ++i) block[i] ^= iv[i];
      std::memcpy(iv, cipher, 16);
    } else { // CTR, its counter big-endian
      uint8_t stream[16];
      std::memcpy(stream, iv, 16);
      aes.encrypt(stream);
      for (int i = 0; i < 16; ++i) block[i] ^= stream[i];
      for (int i = 15; i >= 0 && ++iv[i] == 0; --i) {}
    }
  }
  kernel.memory().write(to, data.data(), static_cast<uint32_t>(data.size()));
  // the IV or counter where the operation left it, then the two buffers back
  c[0] = header(4, 5, 4), c[1] = kOk;
  std::memcpy(c + 2, iv, 16);
  c[6] = (size << 4) | 0xA, c[7] = from, c[8] = (size << 4) | 0xC, c[9] = to;
  return true;
}

bool Services::plgldr(Kernel& kernel, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  static const uint32_t headers[15] = {0, header(1, 2, 0), header(2, 0, 0), header(3, 1, 0), header(4, 2, 4),
      header(5, 1, 8), header(6, 0, 4), header(7, 1, 4), header(8, 0, 0), header(9, 0, 0), header(10, 0, 2),
      header(11, 1, 0), header(12, 2, 4), header(13, 1, 2), header(14, 0, 0)};
  if (command == 0 || command > 14) return false; // Luma answers 0xD900182F: one we do not know of
  if (c[0] != headers[command]) { // a wrong header: Luma's error
    c[0] = header(command, 1, 0), c[1] = 0xD9001830;
    return true;
  }
  const char* user = std::getenv("CTRN_USER_DIR");
  const std::filesystem::path user_params = std::filesystem::path(user ? user : "user") / "sdmc" / "luma" / "plugins" / "user_param.bin";
  // a function Luma copies from the caller's physical memory into one of rosalina's slots, word by word up to a NOP
  // (0xE320F000), 32 words at most (more: refused, what was copied left there); "bx lr" alone when reset.
  // shortcut: without rosalina's code set here (no Luma boot.firm on the SD) it is refused as too large
  auto copy_function = [&](uint32_t pa, int slot) {
    uint8_t* to = kernel.rosalina_slot(slot);
    const uint8_t* from = kernel.memory().physical(pa & ~(1u << 31), 32 * 4);
    for (int i = 0; to && from && i < 32; ++i) {
      if (from[i * 4] == 0x00 && from[i * 4 + 1] == 0xF0 && from[i * 4 + 2] == 0x20 && from[i * 4 + 3] == 0xE3) return true;
      std::memcpy(to + i * 4, from + i * 4, 4);
    }
    return false;
  };
  auto reset_function = [&](int slot) {
    if (uint8_t* to = kernel.rosalina_slot(slot)) std::memcpy(to, "\x1E\xFF\x2F\xE1", 4); // bx lr
  };
  constexpr uint32_t kInvalidAddress = 0xD8E077F5, kTooLarge = 0xD8E077E9; // RM_LDR's RD_INVALID_ADDRESS, RD_TOO_LARGE
  switch (command) {
  case 2: c[0] = header(2, 2, 0), c[1] = kOk, c[2] = plg_.enabled; return true;
  case 3: plg_.enabled = c[1] != 0, reply(c, command); return true;
  case 4: {
    plg_.user_params = true;
    plg_.no_flash = c[1] & 0xFF, plg_.strategy = c[1] >> 8 & 0xFF, plg_.persistent = c[1] >> 16 & 1;
    plg_.low_title_id = c[2];
    std::memset(plg_.path, 0, sizeof plg_.path);
    kernel.memory().read(c[4], plg_.path, 255);
    plg_.path[255] = 0;
    for (size_t i = std::strlen(plg_.path); i < sizeof plg_.path; ++i) plg_.path[i] = 0; // strncpy's zeros
    kernel.memory().read(c[6], plg_.config, sizeof plg_.config);
    if (plg_.persistent) { // Luma's PluginLoadParameters after its magic "PERS", as GCC lays it out (0x18C bytes)
      uint8_t file[4 + 0x18C] = {'P', 'E', 'R', 'S'};
      file[4] = plg_.no_flash, file[5] = plg_.strategy, file[6] = plg_.persistent;
      std::memcpy(file + 4 + 4, &plg_.low_title_id, 4);
      std::memcpy(file + 4 + 8, plg_.path, 256);
      std::memcpy(file + 4 + 0x108, plg_.config, sizeof plg_.config);
      std::error_code error;
      std::filesystem::create_directories(user_params.parent_path(), error);
      std::fstream file_out(user_params, std::ios::binary | std::ios::in | std::ios::out); // written over, not cut
      if (!file_out) file_out.open(user_params, std::ios::binary | std::ios::out);
      file_out.write(reinterpret_cast<char*>(file), sizeof file);
    }
    // PLG_STRATEGY_MODE3: loader's override makes the next game start in memory mode 3 (SYSMODE_DEV2, 80 MiB for the
    // application); kept in plg_.strategy for when that game starts
    reply(c, command);
    return true;
  }
  case 6: case 7: { // a plugin's message, an error's with its code (CTGP-7's when what it reads is not as it wrote it)
    // shortcut: to the log only; Luma draws it on the screens and waits for a button, upgrade with an overlay
    std::string title(c[command == 7 ? 2 : 1] >> 4, '\0'), body(c[command == 7 ? 4 : 3] >> 4, '\0');
    kernel.memory().read(c[command == 7 ? 3 : 2], title.data(), static_cast<uint32_t>(title.size()));
    kernel.memory().read(c[command == 7 ? 5 : 4], body.data(), static_cast<uint32_t>(body.size()));
    if (command == 7) std::fprintf(stderr, "[plugin] error %08X: %s\n%s\n", c[1], title.c_str(), body.c_str());
    else std::fprintf(stderr, "[plugin] %s\n%s\n", title.c_str(), body.c_str());
    c[0] = header(command, 1, 0), c[1] = kOk;
    return true;
  }
  case 8: c[0] = header(8, 2, 0), c[1] = kOk, c[2] = 0x01000300; return true; // PLGLDR_VERSION 1.0.3
  case 9:
    if (!plg_arbiter_) plg_arbiter_ = std::make_shared<Arbiter>(), plg_arbiter_handle_ = kernel.add_handle(plg_arbiter_);
    c[0] = header(9, 1, 2), c[1] = kOk, c[2] = 0, c[3] = plg_arbiter_handle_;
    return true;
  case 10:
    kernel.memory().write(c[2], plg_.plugin_path, 255);
    c[0] = header(10, 1, 2), c[1] = kOk, c[3] = c[2], c[2] = 255 << 4 | 0x8 | 0x6 /* IPC_Desc_Buffer(255, RW) */;
    return true;
  case 11: reply(c, command); return true; // Rosalina's menu blocked or not: no menu here
  case 12: {
    reset_function(0), reset_function(1), std::memset(plg_.swap_args, 0, sizeof plg_.swap_args);
    c[0] = header(12, 1, 0);
    if (!c[1] || !c[2]) { c[1] = kInvalidAddress; return true; }
    kernel.memory().read(c[4], plg_.swap_args, sizeof plg_.swap_args);
    if (!copy_function(c[1], 0) || !copy_function(c[2], 1)) {
      reset_function(0), reset_function(1), std::memset(plg_.swap_args, 0, sizeof plg_.swap_args);
      c[1] = kTooLarge;
      return true;
    }
    plg_.swap_set = true;
    char name[256] = {};
    kernel.memory().read(c[6], name, 255);
    if (name[0]) std::memcpy(plg_.swap_file, name, sizeof name);
    c[1] = kOk;
    return true;
  }
  case 13: {
    reset_function(2), std::memset(plg_.exe_load_args, 0, sizeof plg_.exe_load_args);
    c[0] = header(13, 1, 0);
    if (!c[1]) { c[1] = kInvalidAddress; return true; }
    kernel.memory().read(c[3], plg_.exe_load_args, sizeof plg_.exe_load_args);
    if (!copy_function(c[1], 2)) {
      reset_function(2), std::memset(plg_.exe_load_args, 0, sizeof plg_.exe_load_args);
      c[1] = kTooLarge;
      return true;
    }
    plg_.exe_load_set = true;
    std::printf("[host] plg:ldr: the plugin's load function copied into rosalina's loadExeFunc\n");
    c[1] = kOk;
    return true;
  }
  case 14: {
    plg_.user_params = false;
    plg_.no_flash = plg_.strategy = plg_.persistent = 0, plg_.low_title_id = 0;
    std::memset(plg_.path, 0, sizeof plg_.path), std::memset(plg_.config, 0, sizeof plg_.config);
    std::error_code error;
    std::filesystem::remove(user_params, error);
    c[1] = kOk; // Luma leaves the header as it came
    return true;
  }
  default: return false; // 1 (loading a plugin into a game), 5 to 7 (Rosalina's menus and messages): not native yet
  }
}

bool Services::nfc(Kernel& kernel, Thread& thread, uint32_t* c) {
  const uint32_t command = c[0] >> 16;
  static const bool log = std::getenv("CTRN_NFC_LOG") != nullptr; // each request, and the refused ones' result
  if (log) std::printf("[host] nfc %04X (%08X) state %u\n", command, c[1], nfc_state_);
  auto fail = [&](uint32_t result) {
    if (log) std::printf("[host] nfc %04X refused: %08X\n", command, result);
    reply(c, command);
    c[1] = result;
    return true;
  };
  // an answer of n bytes after the result, zeroed
  auto answer = [&](uint32_t bytes) {
    const uint32_t words = (bytes + 3) / 4;
    c[0] = header(command, words + 1, 0), c[1] = kOk;
    std::memset(c + 2, 0, words * 4);
    return reinterpret_cast<uint8_t*>(c + 2);
  };
  const uint8_t* d = amiibo_.dump.data();
  const bool on = nfc_state_ == kNfcFound || nfc_state_ == kNfcMounted || nfc_state_ == kNfcPartlyMounted;
  const bool amiibo_mode = nfc_mode_ == 2, mounted = nfc_state_ == kNfcMounted;
  // fill the 0xD8 bytes from data, the rest as the reader leaves it (random)
  auto fill_app = [&](uint32_t address, uint32_t size) {
    static std::mt19937 random{std::random_device{}()};
    for (uint8_t& b : amiibo_.app) b = uint8_t(random());
    kernel.memory().read(address, amiibo_.app.data(), size);
    ++amiibo_.app_writes;
  };
  switch (command) {
  case 0x0001: // Initialize(mode): 1 NTAG, 2 amiibo, 3 a train's tag
    if (nfc_mode_) return fail(kNfcInvalidOperation);
    if ((c[1] & 0xFF) < 1 || (c[1] & 0xFF) > 3) return fail(kNfcInvalidArgumentValue);
    nfc_mode_ = uint8_t(c[1]);
    if (nfc_mode_ != 3) nfc_state_ = kNfcReady;
    reply(c, command);
    return true;
  case 0x0002: // Finalize(mode)
    if ((c[1] & 0xFF) != nfc_mode_) return fail(kNfcInvalidOperation);
    nfc_mode_ = 0, nfc_state_ = kNfcOff, nfc_comm_ = 0, nfc_open_ = false;
    reply(c, command);
    return true;
  case 0x0003: // Connect
    if (nfc_state_ != kNfcReady || nfc_comm_) return fail(kNfcInvalidOperation);
    nfc_comm_ = 2;
    reply(c, command);
    return true;
  case 0x0004: // Disconnect
    if (!nfc_comm_) return fail(kNfcInvalidOperation);
    nfc_comm_ = 0, nfc_state_ = kNfcReady, nfc_open_ = false;
    reply(c, command);
    return true;
  case 0x0005: // StartDetection(protocols): an amiibo on the reader is found at once
    if (nfc_mode_ != 1 && nfc_mode_ != 2) return fail(kNfcInvalidArgumentValue);
    if (nfc_state_ != kNfcReady && nfc_state_ != kNfcRemoved && nfc_comm_ != 2) return fail(kNfcInvalidOperation);
    nfc_state_ = kNfcSearching, nfc_open_ = false;
    if (!amiibo_.file.empty()) amiibo_found(kernel);
    reply(c, command);
    return true;
  case 0x0006: // StopDetection
    if (on) {
      if (nfc_events_[0]) nfc_events_[0]->signaled = false;
      if (nfc_events_[1]) kernel.signal(*nfc_events_[1]);
    } else if (nfc_state_ != kNfcSearching && nfc_state_ != kNfcRemoved) {
      return fail(kNfcInvalidOperation);
    }
    nfc_state_ = kNfcReady, nfc_open_ = false;
    reply(c, command);
    return true;
  case 0x0007: case 0x001A: // Mount, MountRom (its identification only)
    if (nfc_state_ != kNfcFound) return fail(kNfcInvalidOperation);
    nfc_state_ = command == 0x0007 ? kNfcMounted : kNfcPartlyMounted;
    amiibo_did |= kAmiiboRead;
    reply(c, command);
    return true;
  case 0x0008: // Unmount
    if (nfc_state_ != kNfcMounted && nfc_state_ != kNfcPartlyMounted) return fail(kNfcInvalidOperation);
    nfc_state_ = kNfcFound, nfc_open_ = false;
    reply(c, command);
    return true;
  case 0x0009: // Flush: what the game wrote, kept
    if (!mounted) return fail(kNfcInvalidOperation);
    amiibo_save();
    amiibo_did |= kAmiiboWritten;
    reply(c, command);
    return true;
  case 0x000B: case 0x000C: { // GetActivateEvent, GetDeactivateEvent: the tag found, the tag gone
    auto& event = nfc_events_[command - 0x000B];
    if (!event) event = std::make_shared<Event>();
    c[0] = header(command, 1, 2), c[1] = kOk, c[2] = 0, c[3] = kernel.add_handle(event);
    return true;
  }
  case 0x000D: reply(c, command, {nfc_state_}); return true;                   // GetStatus
  case 0x000F: reply(c, command, {nfc_comm_ >= 2 ? 2u : nfc_comm_}); return true; // GetTargetConnectionStatus
  case 0x0012: reply(c, command, {0}); return true;                             // GetConnectResult
  case 0x0010: case 0x0011: { // GetTagInfo2 (0x60 bytes, zeros with no tag), GetTagInfo (0x2C)
    if (command == 0x0011 && !on) return fail(kNfcInvalidOperation);
    uint8_t* out = answer(command == 0x0010 ? 0x60 : 0x2C);
    if (on) out[0] = 7, out[3] = 2, std::memcpy(out + 4, d, 7); // the UID's 7 bytes, a type 2 tag
    return true;
  }
  case 0x0013: // OpenApplicationArea(access id)
    if (!amiibo_mode || !mounted) return fail(kNfcInvalidOperation);
    if (!amiibo_.created) return fail(kNfcNeedCreate);
    if (c[1] != amiibo_.access_id) return fail(kNfcAccessIdMismatch);
    nfc_open_ = true;
    reply(c, command);
    return true;
  case 0x0014: { // CreateApplicationArea(access id, size, <data>)
    if (!amiibo_mode || !mounted) return fail(kNfcInvalidOperation);
    if (amiibo_.created) return fail(kNfcAlreadyCreated);
    const auto statics = sent_statics(c);
    const uint32_t size = statics.empty() ? 0 : std::min(c[2], statics.back().second);
    if (size > kAppArea) return fail(kNfcInvalidArgumentValue);
    if (nfc_open_) return fail(kNfcInvalidOperation);
    fill_app(statics.empty() ? 0 : statics.back().first, size);
    amiibo_.created = true, amiibo_.access_id = c[1];
    amiibo_save();
    amiibo_did |= kAmiiboWritten;
    reply(c, command);
    return true;
  }
  case 0x0015: { // ReadApplicationArea(size)
    if (!amiibo_mode || !mounted || !nfc_open_) return fail(kNfcInvalidOperation);
    if (!amiibo_.created) return fail(kNfcNeedCreate);
    uint32_t address = 0, capacity = 0;
    static_buffer(kernel, thread, 0, address, capacity);
    const uint32_t size = std::min({c[1], kAppArea, capacity});
    if (size) kernel.memory().write(address, amiibo_.app.data(), size);
    c[0] = header(command, 1, 2), c[1] = kOk, c[2] = static_descriptor(size, 0), c[3] = address;
    return true;
  }
  case 0x0016: { // WriteApplicationArea(size, <tag's UID>, <data>): kept at the next Flush
    if (!amiibo_mode || !mounted) return fail(kNfcInvalidOperation);
    const auto statics = sent_statics(c);
    const uint32_t size = statics.empty() ? 0 : std::min(c[1], statics.back().second);
    if (!size) return fail(kNfcInvalidArgument);
    if (size > kAppArea) return fail(kNfcInvalidArgumentValue);
    if (!nfc_open_) return fail(kNfcInvalidOperation);
    if (!amiibo_.created) return fail(kNfcNeedCreate);
    fill_app(statics.back().first, size);
    reply(c, command);
    return true;
  }
  case 0x0017: { // GetNfpRegisterInfo: its owner's Mii, its nickname (UTF-16 big-endian), when it was registered
    if (!amiibo_mode || !mounted) return fail(kNfcInvalidOperation);
    uint8_t* out = answer(0xA8);
    const std::vector<uint8_t> mii = owner_mii();
    std::memcpy(out, mii.data(), std::min<size_t>(mii.size(), 0x60));
    for (size_t i = 0; i < amiibo_.name.size(); ++i)
      out[0x60 + i * 2] = uint8_t(amiibo_.name[i] >> 8), out[0x61 + i * 2] = uint8_t(amiibo_.name[i]);
    put_today(out + 0x78);
    return true;
  }
  case 0x0018: { // GetNfpCommonInfo
    if (!amiibo_mode || !mounted) return fail(kNfcInvalidOperation);
    uint8_t* out = answer(0x40);
    put_today(out);
    std::memcpy(out + 4, &amiibo_.app_writes, 2);
    out[6] = d[0x54], out[7] = d[0x55], out[8] = d[0x56]; // character (as on the tag), variant
    out[9] = d[0x5A];                                     // series
    out[10] = d[0x59], out[11] = d[0x58];                 // model number (big-endian on the tag)
    out[12] = d[0x57], out[13] = d[0x13];                 // type, version
    out[14] = kAppArea;
    return true;
  }
  case 0x0019: // InitializeCreateInfo: 0x3C bytes, zeros
    if (!amiibo_mode) return fail(kNfcInvalidOperation);
    answer(0x3C);
    return true;
  case 0x001B: { // GetIdentificationBlock: which amiibo it is
    if (nfc_state_ != kNfcMounted && nfc_state_ != kNfcPartlyMounted) return fail(kNfcInvalidOperation);
    uint8_t* out = answer(0x36);
    out[0] = d[0x54], out[1] = d[0x55], out[2] = d[0x56], out[3] = d[0x5A];
    out[4] = d[0x59], out[5] = d[0x58], out[6] = d[0x57];
    return true;
  }
  default: return false;
  }
}

// ---- save states ----

namespace {
void put_path(Writer& w, const std::filesystem::path& p) {
  const auto u = p.u8string();
  w.str(std::string(u.begin(), u.end()));
}
std::filesystem::path get_path(Reader& r) {
  const std::string s = r.str();
  return std::filesystem::path(std::u8string(s.begin(), s.end()));
}
} // namespace

void Services::collect(Writer& w) {
  w.id(shared_font_), w.id(hid_shared_), w.id(apt_parameter_event_), w.id(capture_block_), w.id(plg_arbiter_);
  w.id(mic_.block), w.id(mic_.event);
  for (auto& port : camera_ports_) w.id(port.vsync), w.id(port.error), w.id(port.complete);
  for (auto& e : hid_events_) w.id(e);
  for (auto& e : ir_events_) w.id(e);
  for (auto& e : nfc_events_) w.id(e);
  for (auto& e : cecd_events_) w.id(e);
}

// shortcut: the amiibo on the reader, the camera's and microphone's PC devices and what the keyboard window shows are
// the player's now, not the save state's; the sessions of the services are the kernel's objects (their names)
void Services::save(Writer& w) {
  const auto at = w.begin("SERV");
  w.put(w.id_of(shared_font_.get())), w.put(w.id_of(hid_shared_.get())), w.put(w.id_of(apt_parameter_event_.get()));
  w.put(w.id_of(capture_block_.get())), w.put(w.id_of(plg_arbiter_.get()));
  w.put(w.id_of(mic_.block.get())), w.put(w.id_of(mic_.event.get()));
  for (auto& port : camera_ports_) {
    w.put(w.id_of(port.vsync.get())), w.put(w.id_of(port.error.get())), w.put(w.id_of(port.complete.get()));
    w.put(port.address), w.put(port.size), w.put(port.transfer_bytes), w.put(uint8_t(port.active)), w.put(uint8_t(port.trimming));
    w.raw(port.trim, sizeof port.trim);
  }
  for (auto& e : hid_events_) w.put(w.id_of(e.get()));
  for (auto& e : ir_events_) w.put(w.id_of(e.get()));
  for (auto& e : nfc_events_) w.put(w.id_of(e.get()));
  for (auto& e : cecd_events_) w.put(w.id_of(e.get()));
  w.raw(cameras_, sizeof cameras_), w.put(cameras_active_);
  w.put(cecd_state_), w.put(fs_priority_), w.put(accelerometer_users_), w.put(gyroscope_users_);
  w.put(hid_physical_), w.put(hid_previous_), w.put(hid_index_), w.put(hid_reset_tick_);
  w.put(accel_index_), w.put(gyro_index_), w.put(accel_reset_tick_), w.put(gyro_reset_tick_), w.put(accel_next_), w.put(gyro_next_);
  w.put(plg_), w.put(plg_words_), w.put(uint8_t(next_game_unpatched_)), w.put(jump_), w.put(uint8_t(jumped_));
  w.put(plg_arbiter_handle_), w.put(nfc_state_), w.put(nfc_mode_), w.put(nfc_comm_), w.put(uint8_t(nfc_open_));
  w.put(uint32_t(cro_copies_.size()));
  for (auto& [k, v] : cro_copies_) w.put(k), w.put(v);
  w.put(uint8_t(cro_ != nullptr));
  if (cro_) cro_->save(w);
  w.put(uint32_t(archives_.size()));
  for (auto& [k, v] : archives_) w.put(k), put_path(w, v);
  w.put(uint32_t(files_.size()));
  for (auto& [k, v] : files_) w.put(k), put_path(w, v.path), w.put(v.base), w.put(v.size), w.put(uint8_t(v.slice));
  w.put(uint32_t(memory_files_.size()));
  for (auto& [k, v] : memory_files_) w.put(k), w.vec(v);
  w.put(uint32_t(directories_.size()));
  for (auto& [k, v] : directories_) {
    w.put(k), w.put(uint64_t(v.next)), w.put(uint32_t(v.entries.size()));
    for (auto& e : v.entries) put_path(w, e.path());
  }
  w.put(next_archive_), w.put(next_file_);
  put_path(w, cecd_file_), w.put(cecd_title_), w.put(cecd_type_), w.put(cecd_flags_);
  w.put(notification_), w.put(apt_lock_), w.put(uint8_t(has_parameter_));
  w.put(parameter_.sender), w.put(parameter_.signal), w.vec(parameter_.buffer), w.put(parameter_.handle);
  w.vec(capture_info_);
  w.put(uint8_t(keyboard_.waiting)), w.vec(keyboard_.config), w.put(keyboard_.memory);
  w.put(uint8_t(mic_.sampling)), w.put(uint8_t(mic_.loop)), w.put(uint8_t(mic_.power)), w.put(uint8_t(mic_.clamp));
  w.put(mic_.encoding), w.put(mic_.rate), w.put(mic_.offset), w.put(mic_.size), w.put(mic_.at), w.put(mic_.gain), w.put(mic_.owed);
  w.put(library_applet_), w.put(debug_title_), w.put(debug_media_);
  w.end(at);
}

bool Services::load(Reader& r, Kernel& kernel) {
  if (!r.section("SERV")) return false;
  auto ev = [&](std::shared_ptr<Event>& e) { e = r.object_as<Event>(r.get<uint32_t>()); };
  auto sm = [&](std::shared_ptr<SharedMemory>& e) { e = r.object_as<SharedMemory>(r.get<uint32_t>()); };
  sm(shared_font_), sm(hid_shared_), ev(apt_parameter_event_), sm(capture_block_);
  plg_arbiter_ = r.object_as<Arbiter>(r.get<uint32_t>());
  sm(mic_.block), ev(mic_.event);
  for (auto& port : camera_ports_) {
    ev(port.vsync), ev(port.error), ev(port.complete);
    r.get(port.address), r.get(port.size), r.get(port.transfer_bytes);
    port.active = r.get<uint8_t>(), port.trimming = r.get<uint8_t>();
    r.raw(port.trim, sizeof port.trim);
  }
  for (auto& e : hid_events_) ev(e);
  for (auto& e : ir_events_) ev(e);
  for (auto& e : nfc_events_) ev(e);
  for (auto& e : cecd_events_) ev(e);
  r.raw(cameras_, sizeof cameras_), r.get(cameras_active_);
  r.get(cecd_state_), r.get(fs_priority_), r.get(accelerometer_users_), r.get(gyroscope_users_);
  r.get(hid_physical_), r.get(hid_previous_), r.get(hid_index_), r.get(hid_reset_tick_);
  r.get(accel_index_), r.get(gyro_index_), r.get(accel_reset_tick_), r.get(gyro_reset_tick_), r.get(accel_next_), r.get(gyro_next_);
  r.get(plg_), r.get(plg_words_);
  next_game_unpatched_ = r.get<uint8_t>();
  r.get(jump_);
  jumped_ = r.get<uint8_t>();
  r.get(plg_arbiter_handle_), r.get(nfc_state_), r.get(nfc_mode_), r.get(nfc_comm_);
  nfc_open_ = r.get<uint8_t>();
  cro_copies_.clear();
  for (uint32_t n = r.get<uint32_t>(); n-- && r.ok;) {
    const auto k = r.get<uint32_t>();
    cro_copies_[k] = r.get<CroCopy>();
  }
  if (r.get<uint8_t>()) {
    if (!cro_) cro_ = std::make_unique<Cro>(kernel.memory());
    cro_->load(r);
  } else {
    cro_.reset();
  }
  archives_.clear();
  for (uint32_t n = r.get<uint32_t>(); n-- && r.ok;) {
    const auto k = r.get<uint64_t>();
    archives_[k] = get_path(r);
  }
  files_.clear();
  for (uint32_t n = r.get<uint32_t>(); n-- && r.ok;) {
    const auto k = r.get<uint32_t>();
    HostFile f;
    f.path = get_path(r), r.get(f.base), r.get(f.size), f.slice = r.get<uint8_t>();
    files_[k] = f;
  }
  memory_files_.clear();
  for (uint32_t n = r.get<uint32_t>(); n-- && r.ok;) r.vec(memory_files_[r.get<uint32_t>()]);
  directories_.clear();
  for (uint32_t n = r.get<uint32_t>(); n-- && r.ok;) {
    auto& d = directories_[r.get<uint32_t>()];
    d.next = size_t(r.get<uint64_t>());
    for (uint32_t m = r.get<uint32_t>(); m-- && r.ok;) d.entries.emplace_back(get_path(r));
  }
  r.get(next_archive_), r.get(next_file_);
  cecd_file_ = get_path(r);
  r.get(cecd_title_), r.get(cecd_type_), r.get(cecd_flags_);
  r.get(notification_), r.get(apt_lock_);
  has_parameter_ = r.get<uint8_t>();
  r.get(parameter_.sender), r.get(parameter_.signal), r.vec(parameter_.buffer), r.get(parameter_.handle);
  r.vec(capture_info_);
  keyboard_.waiting = r.get<uint8_t>();
  r.vec(keyboard_.config), r.get(keyboard_.memory);
  mic_.sampling = r.get<uint8_t>(), mic_.loop = r.get<uint8_t>(), mic_.power = r.get<uint8_t>(), mic_.clamp = r.get<uint8_t>();
  r.get(mic_.encoding), r.get(mic_.rate), r.get(mic_.offset), r.get(mic_.size), r.get(mic_.at), r.get(mic_.gain), r.get(mic_.owed);
  r.get(library_applet_), r.get(debug_title_), r.get(debug_media_);
  return r.section_done("SERV");
}

} // namespace host
