#pragma once

// The graphics libraries' functions done natively, in place of the PICA200 commands they would make (see
// docs/RENDU-NATIF.md): the launcher finds them in a game's code by their bytes and replaces each with an override
// that hands the call here (svc 0xF0, r12: which one, r15: the function). One done here becomes a native operation
// of the host's: what it sets in picanative, directly. Its mark (register 0x2F0, which the PICA200 has not) goes where
// the game writes its commands, so that lists the game records and replays carry it too; picanative runs the
// operation where the mark is. One not done (yet) runs as the game's own code.
#include "engine_interp.hpp"
#include "kernel.hpp"

#include <picanative/api.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace host {

class GfxNatives {
public:
  // the natives, numbered as tools/ctrn.py numbers them
  enum : uint32_t {
    kNngxCopyPreparedList = 1,
    kLytFlushBatch = 2,
    kLytMaterial = 3,
    kLytTextures = 4,
    kLytMatrices = 5,
    kFontMatrix = 6,
    kFontColors = 7,
    kFontBuilt = 8, // after the game's function
    kLytDrawBegin = 9,
    kLytDrawEnd = 10,
    kLytBeginProjected = 11,
    kNngxAdd3DCommand = 12,
    kNngxAddBlock = 13,
    kViewport = 14,
    kScissor = 15,
    kCopyUnaligned = 16, // copies: asked only for a block copied where the next command goes
    kCopyAligned = 17,
    kCopy = 18,
    kGfxCamera = 19,
    kGfxUniformBlock = 20,
    kGfxRows3 = 21,
    kGfxRows4 = 22,
    kGfxVec3 = 23,
    kNngxSaveStart = 24, // notices: the game's own function runs after
    kNngxSaveStop = 25,
    kNngxClear = 26,
    kGfxRows3Data = 27,
    kGfxVec4 = 28,
    kGameDraw = 29,
    kGameVertexFormat = 30, // after the game's function
    kAroundFirst = 31,      // 31-41: around the game's function (tools/ctrn.py AROUND_NATIVES)
    // 50-62: engine-level 144 Hz decoupled rendering hooks (sm3dl_144hz.c)
    kEngineQuery = 50,
    kEngineTickStart = 51,
    kEngineSubframeBegin = 52,
    kEngineSubframeEnd = 53,
    kEngineSubframePresent = 54,
    kEngineCamera = 55,
    kEngineLightMulBegin = 56,
    kEnginePtclBegin = 57,
    kEnginePtclKill = 58,
    kEnginePtclTimeBegin = 59,
    kEngineLightMulEnd = 60,
    kEnginePtclEnd = 61,
    kEnginePtclTimeEnd = 62,
    kEngineSubframePace = 63,
    kEngineLytMtxBegin = 64,
    kEngineLytMtxEnd = 65,
    kEngineCpuPtclBegin = 66,
    kEngineCpuPtclEnd = 67,
    kEngineVshUniformBegin = 68,
    kEngineVshUniformEnd = 69,
    kEngineVshRecordBaked = 70,
    kEngineCalc = 72,       // r0 1: the step begins; 0: it is done, r1..r2 what it wrote into the list
    kEngineCalcReplay = 73, // r0: the address of the list's cursor; the step's commands written there again
    kEngineBottomKept = 75, // the game draws its bottom screen at a step's last image only: the last one made is shown
    kEngineStepWait = 74,   // the game is about to wait for the refresh that ends its step (EngineInterp::step_waiting)
    kEngineRows3 = 71, // kGfxRows3 for a game where it is right only while the engine mode draws (Mario Kart 7)
    kEngineNativeFrame = 76, // true native-Hz frame present & metronomic pace (zero interpolation)
    kEngineRows3Keyed = 77, // kEngineRows3 for a matrix sent from a copy on the stack: r3 the name it is followed by
    kEngineRows3DataKeyed = 78, // the same for kGfxRows3Data (no header)
    kEngineAhead = 79, // r0 0: does the game draw an image while the one before's list runs (CTRN_ENGINE_AHEAD)? 1: it goes to wait for that list
    kEngineStepRefreshes = 81, // r0: how many refreshes the game's step lasts (1 to 3), told by the game (EngineInterp::set_step_refreshes)
    kEngineValuesBegin = 82, // r0 where, r1 how many words, r2 1: colours (RGBA8), 0: texture matrices, 2: any floats, 3: a vertex array placed already (the list pass leaves it); +0x100: followed by the name r3 (a copy on the stack), not by r0; on their way until 69 (EngineInterp::values_begin)
    kEngineEffectList = 83, // r0 where, r1 bytes: the step's own piece of command list (its effects), about to be drawn (EngineInterp::effect_list)
    kEngineQuietJob = 80, // r0: 8 words, a request of the GPU's queue (id, its 7 words), run now without its interrupts (Gsp::run_quiet)
    kEngineWorkArea = 84, // r0: bytes wanted; r0: memory of the host's own the game and its GPU see, for the added images' commands, or 0 (Kernel::work_area)
  };

  GfxNatives(Kernel& kernel, pn_engine* engine);
  void set_engine_interp(EngineInterp* interp) { engine_interp_ = interp; }
  // a call handed over: true when done here, false to run the game's own function
  bool call(Thread& thread, uint32_t which);
  // how often each one was called, and how often done here
  void report() const;
  // a frame went by: what only past frames' lists held is freed
  void frame();

private:
  struct Program;
  static void run(void* self, uint32_t operation);
  // the program's operation (one done before is reused)
  uint32_t operation(const Program& program);
  // the program as an operation, marked at the game's command cursor
  void emit(Program& program);
  // an operation's mark written at `where` (a place the game reserved in its list); the word after it
  // holder 0: what marks now (the frame, or the list being recorded); kAtItsPlace: the place itself
  static constexpr uint64_t kAtItsPlace = ~uint64_t{0};
  uint32_t mark_at(uint32_t where, uint32_t operation, uint64_t holder = 0);
  // who keeps operations alive: a frame's lists, a recorded list, a text's list; one lives while one holds it
  uint64_t holder() const;
  void hold(uint64_t who, uint32_t id);
  void release(uint64_t who);
  void unref(uint32_t id);
  // what a block of commands the game keeps sets; false if it runs other lists
  bool commands(Program& program, uint32_t address, uint32_t bytes);

  // NSMB2's nw::lyt drawer (docs/NSMB2-LYT.md): its addresses, learnt from its batch flush
  struct Lyt {
    uint32_t flush = 0, cursor = 0, draw_block = 0, draw_begin = 0;
  } lyt_;
  void learn_lyt(uint32_t flush);
  void lyt_flush(Program& program, uint32_t drawer);
  void lyt_flush_pending(Program& program, uint32_t drawer);
  bool lyt_material(Program& program, uint32_t function, uint32_t drawer, uint32_t material);
  // a block in memory as an operation, translated once (0: not one)
  uint32_t translated(uint32_t address, uint32_t size);
  bool list_copy(uint32_t destination, uint32_t source, uint32_t size);
  struct Palette {
    uint32_t start = 0, next = 0, rows = 0, first = 0;
    bool geometry = false;
    std::vector<uint32_t> words;
  } palette_;
  bool palette_rows(uint32_t where, uint32_t source, bool first, uint32_t header);
  void pad(uint32_t at, uint32_t words);
  bool written(uint32_t start, uint32_t end, uint64_t holder);
  bool uniform_rows(uint32_t where, uint32_t source, uint32_t rows, uint32_t header, bool vec3);
  bool nngx_add(Program& program, uint32_t function, uint32_t address, uint32_t size, bool copy);
  bool lyt_block(Program& program, uint32_t block);
  bool lyt_begin(Program& program, uint32_t function, uint32_t drawer, uint32_t flag);
  bool lyt_textures(Program& program, uint32_t function, uint32_t drawer, uint32_t material, bool flag);

  Kernel& kernel_;
  pn_engine* engine_;
  EngineInterp* engine_interp_ = nullptr;
  // operations by number - 1; by what they do, to reuse one
  // shortcut: never forgotten; menus animating make new ones for good, evict the unused if memory grows
  struct Op {
    std::vector<uint32_t> words;
    uint32_t refs = 0, generation = 0; // refs: holders other than frames, and operations that run it
    uint64_t frame = 0;                // the last frame a mark of it was made in (frames hold by this stamp)
    pn_operation* native = nullptr;    // the words made once into picanative's operation: what runs at its marks
    bool live = false;
  };
  struct WordsHash {
    size_t operator()(const std::vector<uint32_t>& w) const {
      uint64_t h = 0xCBF29CE484222325ull ^ w.size();
      for (uint32_t x : w) h = (h ^ x) * 0x100000001B3ull;
      return static_cast<size_t>(h);
    }
  };
  std::vector<Op> ops_;        // by number - 1
  std::vector<uint32_t> free_; // numbers to use again
  size_t live_ = 0;
  std::unordered_map<std::vector<uint32_t>, uint32_t, WordsHash> known_;
  std::vector<uint32_t> program_buffer_; // reused, no allocation per call
  std::unordered_map<uint64_t, std::unordered_set<uint32_t>> holders_;
  uint64_t frame_ = 0;
  uint32_t recording_ = 0;     // the list nngx records, or 0
  std::recursive_mutex mutex_; // game threads call
  // the operations' table alone: picanative runs them (run, an operation may run others), on Gsp's worker with
  // CTRN_GPU_THREAD, while a game thread is in call() with mutex_ and may wait for the engine. Never held while
  // asking for the engine's lock.
  std::recursive_mutex ops_mutex_;
  // run()'s own view of the table, read with no lock: each number's operation, or null (none, or beyond the
  // table: then run() looks under ops_mutex_). An operation freed is destroyed 8 frames later (graveyard_): a
  // run that read its pointer just before ends long before.
  static constexpr uint32_t kFast = 1u << 16;
  std::unique_ptr<std::atomic<pn_operation*>[]> fast_ = std::make_unique<std::atomic<pn_operation*>[]>(kFast);
  std::vector<std::pair<uint64_t, pn_operation*>> graveyard_;
  static constexpr uint32_t kNatives = 128; // power of two (call() masks with kNatives - 1)
  std::array<uint64_t, kNatives> calls_{}, done_{};
  uint64_t unknown_marks_ = 0;
  // CTRN_GFX_PROFILE
  std::array<double, kNatives> prof_call_{};
  double prof_run_ = 0, prof_lookup_ = 0, prof_translated_ = 0, prof_hashed_ = 0, prof_compare_ = 0,
         prof_retranslate_ = 0;
  uint64_t prof_runs_ = 0;
  int run_depth_ = 0;
  // blocks translated once: (address, size) â†’ their content's hash and operation (while it lives)
  struct Translated {
    std::vector<uint8_t> bytes; // the block as translated: compared, not hashed, each time
    uint32_t id = 0, generation = 0;
  };
  struct PairHash {
    size_t operator()(const std::pair<uint32_t, uint32_t>& p) const {
      // splitmix64: every bit of the address and the size in the low bits the table uses
      uint64_t x = (uint64_t{p.first} << 32 | p.second) + 0x9E3779B97F4A7C15ull;
      x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
      x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
      return static_cast<size_t>(x ^ (x >> 31));
    }
  };
  std::unordered_map<std::pair<uint32_t, uint32_t>, Translated, PairHash> translated_;
  std::map<uint32_t, uint64_t> refused_copies_; // by size (bit 31: not translatable)
  uint64_t uncopied_words_ = 0, translated_words_ = 0, copied_words_ = 0;
};

} // namespace host
