#pragma once

// The system services the game asks for through srv:, natively. Each one is
// added when the game reaches it; until then the run stops there, saying
// which service and command, rather than inventing an answer.
#include "cro.hpp"
#include "overlay.hpp"
#include "kernel.hpp"
#include "module.hpp"

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <vector>

namespace host {

class Services {
public:
  uint64_t program_id = 0; // the game's title ID, from its exheader (ACI, 0x200)
  Module* module = nullptr; // the translated code, where ldr:ro places the CRO modules' own
  bool handle(Kernel& kernel, Thread& thread, const std::string& service, uint32_t* command);
  // once a frame, with the kernel's lock: what the services signal at each refresh
  // a frame's inputs, as the console's HID reports them (picanative's pn_input layout)
  struct Input {
    uint32_t buttons = 0;
    float circle_x = 0, circle_y = 0; // -1 to 1, up and right positive
    uint16_t touch_x = 0, touch_y = 0;
    bool touching = false;
    // the motion sensors, in the console's axes: acceleration in G (a console lying still, screen up: gravity,
    // -1 on y, as Citra reads it, inferred) and angular rate in degrees per second
    float accel[3] = {0, -1, 0}, gyro[3] = {0, 0, 0};
  };
  // the screens' vertical blank: the inputs into HID's shared memory, then its events
  void vblank(Kernel& kernel, const Input& input);
  // the software keyboard shown to the player (a window in real time, set by main): a game opening it waits until
  // keyboard_answer; otherwise it answers at once, a name typed and confirmed
  bool keyboard_on = false;
  bool keyboard_waiting() const { return keyboard_.waiting; }
  // with the kernel's lock: the keyboard the game opened, through ui (what it shows, the text, the button pressed);
  // false when ui says the window closed
  bool keyboard_answer(Kernel& kernel, const std::function<bool(KeyboardAsk&, std::u16string&, int&)>& ui);
  // the pad, the touch screen and the sensors into HID's shared memory (vblank's own, and between two refreshes:
  // the console's HID module samples the pad every 4 ms, a host doing it at each refresh hands the game buttons up
  // to 16.7 ms old)
  void hid(Kernel& kernel, const Input& input);
  // a command of a peripheral service (network, friends, StreetPass, cameras...) not native yet: success and
  // zeros, as a console offline with nothing to report, said once in the log; false for the core services
  // (files, GPU, sound, applets, inputs), whose wrong answers would corrupt the game. CTRN_STRICT=1: never
  bool answer_neutrally(const std::string& service, uint32_t* command);
  // save states (savestate.hpp): collect names its kernel objects, save and load its state
  void collect(class Writer& w);
  void save(class Writer& w);
  bool load(class Reader& r, Kernel& kernel);

private:
  bool apt(Kernel& kernel, Thread& thread, uint32_t* command);
  // ldr:ro, the CRO modules: each loaded one runs from memory of its own at the address the game asked for, a copy
  // of its buffer (ldr:ro takes the buffer's pages away meanwhile); by address: the buffer, the memory, what fixing left
  bool ldr_ro(Kernel& kernel, uint32_t* command);
  struct CroCopy {
    uint32_t buffer, physical, size, fixed;
  };
  std::unique_ptr<Cro> cro_;
  // the system's shared font: a dump of the console's, or the stand-in tools/shared_font.py makes (CTRN_SHARED_FONT),
  // in the system's memory where the linear mapping shows it, its pointers moved there
  bool load_shared_font(Kernel& kernel);
  std::shared_ptr<SharedMemory> shared_font_;
  std::map<uint32_t, CroCopy> cro_copies_;
  bool cfg(Kernel& kernel, uint32_t* command);
  bool cecd(Kernel& kernel, uint32_t* command);
  bool camera(Kernel& kernel, uint32_t* command);
  struct CameraPort {
    uint32_t address = 0, size = 0, transfer_bytes = 256;
    bool active = false;
    bool trimming = false;
    int16_t trim[4] = {0, 0, 0, 0}; // x0, y0, x1, y1 in the camera's picture
    std::shared_ptr<Event> vsync, error, complete;
  };
  CameraPort camera_ports_[2];
  // the three cameras (outer right, inner, outer left), as the game set them: size (CAMU_Size), output format (0
  // YUV422, 1 RGB565), flip (CAMU_Flip). shortcut: one set of settings, not context A and B apart
  struct CameraSettings {
    uint32_t size = 0, format = 0, flip = 0;
  } cameras_[3];
  uint32_t cameras_active_ = 0; // ActivateCamera: CAMU_CameraSelect bits
public:
  bool camera_on = false; // the PC's camera as the console's (a window in real time, set by main); else black
  bool mic_on = false;    // the PC's microphone as the console's (a window in real time, set by main); else silence
private:
  // a camera port's picture at the next refresh, into the game's buffer
  void camera_picture(Kernel& kernel, unsigned port);

public:
  // the console's settings: its region (CFG's: 2 Europe, set by main from the game's, console_region in tr.hpp), its
  // country as that region's (the United States, the United Kingdom...)
  uint8_t region = 2;
  uint8_t country() const {
    static const uint8_t kCountry[7] = {1, 49, 110, 65, 160, 136, 128};
    return region < 7 ? kCountry[region] : 110;
  }
  uint8_t language = 2; // CFG's: 2 French; set by main from the player's (console_language in tr.hpp)
private:
  // StreetPass: idle, two events the service keeps
  uint32_t cecd_state_ = 1, fs_priority_ = 0;
  // HID: its shared block, which vblank fills with each frame's inputs, and its events
  bool hid(Kernel& kernel, uint32_t* command);
  uint32_t accelerometer_users_ = 0, gyroscope_users_ = 0;
  uint32_t hid_physical_ = 0;     // where the shared block lies
  uint32_t hid_previous_ = 0;     // the buttons of the last entry
  uint32_t hid_index_ = 7;        // the last entry written, of 8
  uint64_t hid_reset_tick_ = 0;   // when the index last came back to 0
  // the accelerometer's and gyroscope's rings (8 and 32 entries): the last index, the last reset, the next sample
  uint32_t accel_index_ = 7, gyro_index_ = 31;
  uint64_t accel_reset_tick_ = 0, gyro_reset_tick_ = 0, accel_next_ = 0, gyro_next_ = 0;
  std::shared_ptr<Event> hid_events_[5];
  std::shared_ptr<Event> ir_events_[3]; // ir:USER's receive, send and connection status: never signaled, nothing plugged
  // nfc:u, the amiibo reader: the tag found and gone events, its state (GetStatus), mode, connection, the game's
  // data on the amiibo open
  bool nfc(Kernel& kernel, Thread& thread, uint32_t* command);
  // plg:ldr, Luma3DS's plugin loader (Rosalina's, version 1.0.3): what a launcher sets for the next plugin it loads
  bool plgldr(Kernel& kernel, uint32_t* command);
  bool ps_aes(Kernel& kernel, uint32_t* command); // ps:ps EncryptDecryptAes
  struct PluginLoader {
    bool enabled = false, user_params = false;
    uint8_t no_flash = 0, strategy = 0, persistent = 0;
    uint32_t low_title_id = 0;
    char path[256] = {};
    uint32_t config[32] = {};
    char plugin_path[256] = {}; // the plugin last loaded
    // the functions handed to it are copied into rosalina's code (Kernel::rosalina_slot); set or not, their arguments
    bool exe_load_set = false, swap_set = false;
    uint32_t exe_load_args[4] = {}, swap_args[4] = {};
    char swap_file[256] = {};
  } plg_;
  bool add_code(Kernel& kernel, uint32_t base, const std::vector<uint8_t>& bytes, uint32_t entry);
  uint32_t plg_words_ = 0;            // the plugin's event and reply words (physical), the loader's own page
  bool next_game_unpatched_ = false; // Luma's loader 0x100 (DisableNextGamePatch): no /luma/titles patch on the next game
  // a title's jump to another (APT PrepareToDoApplicationJump, DoApplicationJump): the title, its media and what a
  // console keeps across it, written for the next run (CTRN_HANDOFF) and read back by it (CTRN_JUMPED_FROM)
  struct Jump {
    char magic[8] = {'C', 'T', 'R', 'N', 'J', 'U', 'M', 'P'};
    uint64_t title = 0, from = 0;
    uint32_t media = 0, memory_mode = 0, parameter_size = 0;
    PluginLoader plg;
    bool unpatched = false, slots_set = false;
    uint8_t slots[3][128] = {}; // rosalina's saveSwapFunc, loadSwapFunc, loadExeFunc as the launcher left them
    uint8_t parameter[0x1000] = {}, hmac[0x20] = {};
  } jump_;
  bool jumped_ = false; // started by a jump: its parameter for ReceiveDeliverArg
public:
  void read_jump(Kernel& kernel); // at start: a jump's state, when this run is one (CTRN_JUMPED_FROM)
  void load_plugin(Kernel& kernel); // at start, after read_jump: Luma's plugin for this game, when its loader is on
  bool plugin_loaded() const { return plg_.plugin_path[0] != 0; }
private:
  std::shared_ptr<Arbiter> plg_arbiter_;
  uint32_t plg_arbiter_handle_ = 0;
  void amiibo_found(Kernel& kernel);
  void amiibo_save();
  std::shared_ptr<Event> nfc_events_[2];
  uint8_t nfc_state_ = 0, nfc_mode_ = 0, nfc_comm_ = 0;
  bool nfc_open_ = false;
  struct Amiibo {
    std::filesystem::path file; // the player's dump; empty: none on the reader
    std::vector<uint8_t> dump;
    std::u16string name;
    uint32_t access_id = 0; // a game's data on it: its id, written how many times, made, the bytes
    uint16_t app_writes = 0;
    bool created = false;
    std::vector<uint8_t> app = std::vector<uint8_t>(0xD8);
  } amiibo_;
public:
  // the amiibo the player puts on the reader (a .bin dump), or lifts (empty); with the kernel's lock held
  void amiibo_place(Kernel& kernel, const std::filesystem::path& file);
  const std::filesystem::path& amiibo_file() const { return amiibo_.file; }
  // what happened to it since the last look, for the screen (StateUi::amiibo): bits of these
  enum : int { kAmiiboPlaced = 1, kAmiiboRead = 2, kAmiiboWritten = 4, kAmiiboLifted = 8, kAmiiboWrong = 16 };
  std::atomic<int> amiibo_did{0};
  // its name, whole ("[AC] AF1 - Stitches": Stitches), and whether it is a card; with the kernel's lock held
  std::wstring amiibo_label() const;
  // its picture, the player's own: beside the dump under its name, else images/icon_<its model>.png in the amiibo
  // folder; empty: none
  std::filesystem::path amiibo_picture() const;
  std::string amiibo_picture_name() const; // icon_<its model>.png; empty: no amiibo
  bool amiibo_card() const { return amiibo_.dump.size() > 0x57 && amiibo_.dump[0x57] == 1; }
private:
  std::shared_ptr<SharedMemory> hid_shared_;
  // fs: the archives on host folders laid out as Zakuro lays them out, and their files' sessions
  bool fs_file(Kernel& kernel, uint32_t file, uint32_t* command);
  struct HostFile;
  bool section_in_rom(uint32_t kind, const char* name, HostFile& out, bool no_update = false);
  // CTRN_USER_DIR/savedata/<title ID>: the game's save data, as Zakuro keeps it
  std::filesystem::path save_root() const { return save_root(program_id); }
  std::filesystem::path save_root(uint64_t id) const;
  // CTRN_USER_DIR/extdata/{shared,game}/<id>: extra data, shared between titles (7) or a game's own (6)
  std::filesystem::path extdata_root(bool shared, uint64_t id) const;
  std::map<uint64_t, std::filesystem::path> archives_;
  // a host file, or a read-only slice of one (the game's RomFS in the ROM)
  struct HostFile {
    std::filesystem::path path;
    uint64_t base = 0, size = 0;
    bool slice = false;
  };
  std::map<uint32_t, HostFile> files_;
  static constexpr const char* kSelfNcch = "<self ncch>"; // the archive of the game's own RomFS
  std::map<uint32_t, std::vector<uint8_t>> memory_files_; // the system titles' stand-ins
  // a directory the game opened: its entries, listed when opened, and how many it read
  struct HostDirectory {
    std::vector<std::filesystem::directory_entry> entries;
    size_t next = 0;
  };
  std::map<uint32_t, HostDirectory> directories_;
  bool fs_directory(Kernel& kernel, uint32_t id, uint32_t* c);
  uint64_t next_archive_ = 0x100000000ull;
  uint32_t next_file_ = 1;
  std::shared_ptr<Event> cecd_events_[2];
  // StreetPass: cecd's save data (<user>/cec, laid out as on the console) and what the last Open named
  std::filesystem::path cecd_file_;
  uint32_t cecd_title_ = 0, cecd_type_ = 0, cecd_flags_ = 0;
  std::filesystem::path cecd_root() const;

  uint32_t notification_ = 0;
  // APT: the lock, the events, the parameter waiting for the title
  struct Parameter {
    uint32_t sender = 0, signal = 0;
    std::vector<uint8_t> buffer;
    uint32_t handle = 0; // a handle handed along (an applet's shared memory), 0 when none
  };
  // a parameter for the title, from an applet or the system: it waits there until received
  void post_parameter(Kernel& kernel, Parameter parameter);
  // a library applet the title starts (keyboard, Mii selector, error display...): it ends at once,
  // answering as a player who confirms would; returns what the applet hands back
  std::vector<uint8_t> run_applet(Kernel& kernel, uint32_t applet, std::vector<uint8_t> config, uint32_t memory);
  std::shared_ptr<Event> apt_parameter_event_;
  uint32_t apt_lock_ = 0;
  bool has_parameter_ = false;
  Parameter parameter_;
  std::vector<uint8_t> capture_info_;
  std::shared_ptr<struct SharedMemory> capture_block_; // what a library applet would draw into
  struct { // the software keyboard a game opened, waiting for the player
    bool waiting = false;
    std::vector<uint8_t> config;
    uint32_t memory = 0;
  } keyboard_;
  // the keyboard's answer written as the applet does: the text into its shared memory, the button into config
  void keyboard_result(Kernel& kernel, std::vector<uint8_t>& config, uint32_t memory, std::u16string text, int button);
  struct { // mic:u
    std::shared_ptr<struct SharedMemory> block;
    std::shared_ptr<struct Event> event;
    bool sampling = false, loop = false, power = false, clamp = false;
    uint32_t encoding = 0, rate = 0, offset = 0, size = 0, at = 0, gain = 43;
    double owed = 0;
  } mic_;
  uint32_t library_applet_ = 0;
  uint64_t debug_title_ = 0; // APT MapProgramIdForDebug's for the application (Azahar's), its media
  uint32_t debug_media_ = 0;
};

} // namespace host
