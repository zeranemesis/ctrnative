#pragma once

// The 3DS kernel, natively: the game's threads are host threads, its
// synchronization objects are ours, and time is the host's clock. One game
// thread runs at a time (the console's application core: the recompiled
// ldrex/strex are not atomic across host threads), chosen by priority as the
// console's scheduler chooses. The rules follow what Zakuro does, which this
// game is known to run with (see the notes at each one).
#include "abi.hpp"
#include "memory.hpp"
#include "module.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace host {

using Clock = std::chrono::steady_clock;
constexpr uint64_t kTicksPerSecond = 268111856; // the CPU clock, GetSystemTick's unit

enum : uint32_t {
  kOk = 0,
  kInvalidHandle = 0xD8E007F7,
  kOutOfMemory = 0xD86007F3,
  kInvalidEnum = 0xD8E00405,
  kInvalidAddress = 0xE0E01BF5,
  kMisalignedSize = 0xE0E01BF2,
  kTimeout = 0x09401BFE,
};

struct Thread;

// CTRN_TEST_STALL (kernel.cpp): the calling host thread starved a while, for tests
void test_stall();

struct Object {
  enum class Kind { Thread, Event, Mutex, Semaphore, Timer, Arbiter, SharedMemory, Session, Port, Process, ResourceLimit };
  explicit Object(Kind k) : kind(k) {}
  virtual ~Object() = default;
  const Kind kind;
};

struct Event : Object {
  Event() : Object(Kind::Event) {}
  explicit Event(Kind k) : Object(k) {}
  int reset = 0; // 0 one-shot, 1 sticky, 2 pulse
  bool signaled = false;
};
struct Timer : Event { // signaled as an event when its time comes (pass), then every interval
  Timer() : Event(Kind::Timer) {}
  Clock::time_point at = Clock::time_point::max();
  Clock::duration interval{};
};
struct Mutex : Object {
  Mutex() : Object(Kind::Mutex) {}
  Thread* owner = nullptr;
  uint32_t count = 0;
};
struct Semaphore : Object {
  Semaphore() : Object(Kind::Semaphore) {}
  int32_t count = 0, max = 0;
};
struct Arbiter : Object {
  Arbiter() : Object(Kind::Arbiter) {}
  std::deque<std::pair<Thread*, uint32_t>> waiting; // in arrival order, with the address
};
struct SharedMemory : Object {
  SharedMemory() : Object(Kind::SharedMemory) {}
  uint32_t physical = 0, size = 0, own_address = 0;
  uint32_t mapped_at = 0; // where the game mapped it, once it has
};
struct Session : Object { // a client session to a service, or a port
  explicit Session(Kind k, std::string n) : Object(k), name(std::move(n)) {}
  std::string name;
  uint32_t sub = 0;
};
struct Simple : Object { // process, resource limit
  explicit Simple(Kind k) : Object(k) {}
  uint32_t pid = 0x22; // a process's: the game's, or a system module's (OpenProcess)
};

struct Thread : Object {
  Thread() : Object(Kind::Thread) {}
  enum class State { Ready, Running, Sleeping, WaitSync, WaitArbiter, Dead } state = State::Ready;
  Context ctx{};
  uint32_t vfp[32] = {}, fpscr = 0;
  int priority = 0;
  int core = 0; // 0 the application's core, 1 the system core (its share of time is the APT's limit)
  uint32_t id = 0, index = 0, tls_slot = 0;
  std::condition_variable baton; // notified when it may run
  void* fiber = nullptr;         // with fibers: its stack and registers, switched to when it may run
  // a wait
  std::vector<std::shared_ptr<Object>> waiting; // the objects of a WaitSynchronization, or the arbiter waited on
  bool wait_all = false;
  uint32_t arbiter_address = 0; // the address waited on, with an arbiter
  int32_t grant = 1 << 20; // the instructions of its slice (fixed step: up to the next event, spend_slice)
  Clock::time_point wake_at = Clock::time_point::max();
  uint32_t result0 = 0, result1 = 0; // what the blocking svc returns when it wakes
  Clock::time_point running_since{};
  // a loop with no call, where the last looks at the scheduler found it (give_way's rest for the idle priority)
  uint32_t spin_pc = 0, spins = 0, yields = 0;
  Clock::time_point spun_since{};
  // threads on their own host threads (no fibers): the core is this thread's (hand_to), read without the lock by
  // wait_for_core, which looks for it a moment before sleeping when the thread's last wait was a short one (a
  // sleeping thread's wake took the AYN Thor longer than the wait itself: seven a picture, for the game's GPU
  // interrupt thread)
  std::atomic<bool> core_given{false};
  bool waits_short = false;
  uint32_t last_pc = 0; // the last address the host loop dispatched, for a bad-pc report
  // save states: the svc it last called (what a wait returns when it wakes, put in its registers by a thread made
  // again from a save state), whether it stopped with hand-written code on its stack (no safe point), and whether it
  // was made again waiting (its results then in its registers when it runs)
  uint32_t last_svc = 0;
  bool on_hand_code = false, results_owed = false;
  // fixed step: where it gave the core up, for what the host does when it gets it back (a thread made again does it
  // first): 0 elsewhere, 1 a wait (block), 2 a slice spent (spend_slice); both fit its next slice (fit_slice)
  uint8_t stopped_in = 0;
  bool restartable = false; // stopped at an override's first question to the host: run again from its entry when made again
  // its host registers where it last let the core go (Windows' CONTEXT), from which a save state unwinds its stack to
  // look for hand-written code; captured only where the module has some (set_hand_code)
  alignas(16) unsigned char stop_context[1232];
  bool stop_captured = false;
  uintptr_t hand_frame = 0; // the frame of hand-written code found there (an offset in its section), for the log
};

// What a service answers: the command buffer is at TLS + 0x80; returns false
// when the service or command is not there yet (the run stops, saying which).
using ServiceHandler = std::function<bool(class Kernel&, Thread&, const std::string& service, uint32_t* command)>;

class Kernel {
public:
  Kernel(Memory& memory, const Module& module);

  // the process as the exheader describes it, the main thread ready at entry
  struct Image {
    const uint8_t* code;
    uint32_t code_size;
    uint32_t text_address, text_pages, ro_address, ro_pages, data_address, data_pages, data_size, bss_size;
    uint32_t stack_size;
    int priority;
    uint32_t app_memory; // bytes of FCRAM for the application
    bool new_3ds;        // a game for the New 3DS alone: it is told it runs on one
    char name[8];        // the exheader's code set name (Luma's process name)
    uint64_t program_id; // the exheader's
    uint32_t kernel_version; // the exheader's (its kernel descriptors), 0: none
  };
  void load(const Image& image);

  // starts the game's threads; the host's own loop runs meanwhile
  void start();
  bool stopped() const { return stopped_; }
  // waits for the game to stop; returns why
  std::string wait();

  void set_services(ServiceHandler handler) { services_ = std::move(handler); }
  // the natives library functions are replaced by (svc 0xF0 from the launcher's overrides, see docs/RENDU-NATIF.md):
  // true when one took the call (its results in the registers), false to run the game's own function
  using NativeHandler = std::function<bool(Thread&, uint32_t which)>;
  void set_natives(NativeHandler handler) { natives_ = std::move(handler); }
  // code reached that has no translation: true when the host has it now (code the game wrote at run time, translated
  // again from what is there), the thread then goes on
  std::function<bool(uint32_t address)> on_missing_code;
  // the instruction cache invalidated over [address, address + size) (svc 0x93, 0x94): code written may run now
  std::function<void(uint32_t address, uint32_t size)> on_code_written;
  // the game's Store/FlushProcessDataCache (address, size): what its CPU wrote, for the GPU to see
  std::function<void(uint32_t address, uint32_t size)> on_cache_flushed;
  bool game_code(uint32_t address) const { return address >= code_.text && address < code_.end; }
  // what the game asked of the 3DS system: svcs by number and return address,
  // service requests by service and command (what is left to make native)
  void report() const;
  // a native call from the game's platform layer in place of a service request:
  // runs `work` with the lock, then lets the others run a little while, as a
  // request does (so scheduling stays as it was)
  void native_call(Thread& self, const std::function<void()>& work);
  // a service, with the lock: the console takes this long to answer the request under way (its client waits)
  void delay_reply(uint64_t ns) { reply_delay_ns_ = ns; }

  // for services and the host: objects, handles, events
  uint32_t add_handle(std::shared_ptr<Object> object);
  std::shared_ptr<Object> resolve(uint32_t handle);
  std::shared_ptr<Thread> current() { return running_ ? threads_[running_->index] : nullptr; }
  void signal(Event& event, bool by_game = false); // with the lock held; by_game: a game thread's, a reschedule follows
  // with the lock: a thread waiting on what was just signaled may preempt
  // the running one at its next budget check (for the host's own signals)
  void wake();
  // called at each pass (with the lock): what another thread left for the kernel's own to do (Gsp's worker: the
  // interrupts of the requests it ended; it calls wake(), which needs no lock)
  std::function<void()> on_pass;
  // with the lock, from a host thread that just left something for on_pass: the pass and the choice of the thread
  // to run made here, not by waking the timekeeper to make them (one thread woken less at each interrupt: the
  // AYN Thor had seven command lists an image, three threads woken in turn after each)
  void nudge();
  std::unique_lock<std::mutex> lock() { return std::unique_lock<std::mutex>(mutex_); }
  // the lock if it is free now (Gsp's worker: the thread it would wait for may be waiting for the worker)
  std::unique_lock<std::mutex> try_lock() { return std::unique_lock<std::mutex>(mutex_, std::try_to_lock); }
  void stop(const std::string& why);   // ends the run with this reason
  void print_threads(bool calls = false); // each thread's state and what it waits for (the lock held); calls: what
                                          // its stack holds that points into the game's code, its callers among them
  void sample_waits(double period);     // CTRN_WAIT_STATS: where the game's threads spend their time
  Memory& memory() { return memory_; }
  uint64_t ticks() const;
  // CTRN_FIXED_STEP: the game's time is virtual (set before start); the host moves it to `ns` (from the start) and
  // waits until the game can do nothing more before then (with the lock)
  void set_virtual_time(bool on) { virtual_ = on; }
  bool virtual_time() const { return virtual_; }
  void advance_to(uint64_t ns, std::unique_lock<std::mutex>& lock);
  // physical memory from the process's regions (bottom or top), 0 when out
  uint32_t allocate(int region, uint32_t size, bool top);
  void release(uint32_t physical, uint32_t size); // pages allocate gave, free again
  enum { kApplication, kSystem, kBase };
  // the last `size` bytes of FCRAM, past the game's share, in its linear mapping (native 84): its address there, 0 when
  // taken. Always the same place, mapped again if a save state from before took it away
  uint32_t work_area(uint32_t size);
  bool new_3ds() const { return image_.new_3ds; }
  uint32_t linear_base() const { return linear_base_; } // where FCRAM's start appears in the linear mapping
  // the guest code the running thread last entered, for diagnostics (read without the lock)
  uint32_t running_pc() const { return running_ ? running_->last_pc : 0; }
  // fixed step: an image the host's engine adds between two steps is being drawn by that thread (natives 52 to 54):
  // the PC's work, not the console's (which shows no such image), so what it does costs the game's time nothing, nor
  // what the more urgent threads do meanwhile (the GPU's interrupts it brings, handled at once; the sound thread they
  // held up a whole audio frame lost a buffer's end, Pokémon X's stream then added a buffer still queued: a frozen
  // game). Less urgent threads still move time on (one polling memory waits for it)
  // `self`, the thread asking (the drawing one): its slice so far is charged as it ran, still or not; charged at the
  // slice's end by what held then, an image's whole drawing was (Pokémon Super Mystery Dungeon: steps of one refresh
  // became two, 795 steps in 1500 refreshes against 855)
  void set_time_still(const Thread* drawing, Thread& self);
  bool still_for(const Thread& t) const { return time_still_ && t.priority <= time_still_->priority; }
  // the percentage of the system core the application's threads may have (APT SetAppCpuTimeLimit), with the lock
  uint32_t core1_limit = 0;
  std::string exit_note; // why the run stops when the title exits, when not just that (a jump to another title)
  // before the game's first instruction, the main thread first runs function then the game, its registers as they
  // were (Luma's plugin loader: its hook at the game's entry calls the plugin's, as that hook does)
  void run_first(uint32_t function);
  // runs guest code that calls no svc to its return, on the host's thread, in the game's memory (Rosalina's code
  // Luma runs in its own process: the function unpacking a plugin); false when it cannot (no code, an svc)
  bool call(uint32_t function, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t& result);

  // save states (savestate.hpp). The module's hand-written code: a thread stopped with it on its stack holds state
  // only that C code has, so no save state is taken while one is (a thread made again starts from its registers).
  void set_hand_code(uintptr_t begin, uintptr_t end) { hand_begin_ = begin, hand_end_ = end; }
  uint64_t elapsed_ns() const { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now() - start_).count()); }
  bool save_states() const { return hand_end_ != 0 && fibers_; }
  // with the lock: no game thread runs from the next switch on, once none is in hand-written code when `safe`; true
  // once that is so (false past the limit, or the run stopped); thaw lets them run again
  // keep: not there yet, the freeze stays asked for (the threads go on and stop at their next safe places; fixed step,
  // where no thread runs while the host waits here)
  bool freeze(std::unique_lock<std::mutex>& lock, bool safe, std::chrono::milliseconds limit, bool keep = false);
  void thaw();
  void say_unsafe() const; // the log: which threads were in hand-written code, and where
  void collect(class Writer& w); // its objects named, before the others'
  void save(class Writer& w);    // the objects all named, then its own state (frozen, with the lock)
  bool load(class Reader& r);    // the same back; the threads made again (frozen, with the lock)

private:
  friend struct Callbacks;
  void svc(Thread& self, uint32_t number);
  void thread_main(Thread* self);
  Thread& current(Context* ctx) { return *static_cast<Thread*>(ctx->user); }
  std::shared_ptr<Thread> create_thread(uint32_t entry, uint32_t stack, uint32_t argument, int priority);
  void end_thread(Thread& thread);
  // with the lock: wakes what can wake, then picks who runs
  void pass();
  Thread* pick();
  bool core_busy(int core) const;
  void share_cores(Thread& self);
  // with the lock: gives the core to whoever should have it, and waits
  // until this thread has it again (when it is still alive)
  void reschedule(Thread& self, std::unique_lock<std::mutex>& lock);
  void hand_to(Thread* next);
  void block(Thread& self, std::unique_lock<std::mutex>& lock);
  void give_way(Thread& self, std::unique_lock<std::mutex>& lock);
  void after_request(Thread& self, std::unique_lock<std::mutex>& lock);
  uint64_t reply_delay_ns_ = 0;
  void spend_slice(Thread& self, std::unique_lock<std::mutex>& lock);
  void fit_slice(Thread& self);
  bool signaled(const Object& object, const Thread& waiter) const;
  void acquire(Object& object, Thread& waiter);
  void timekeeper();
  void virtual_keeper(std::unique_lock<std::mutex>& lock);
  Clock::time_point now() const; // the host's clock, or the game's virtual one
  void map_tls(Thread& thread);
  uintptr_t hand_begin_ = 0, hand_end_ = 0;
  bool hand_code_on_stack(const Thread& thread) const;
  void note_stop(Thread& self);
  std::atomic<int> freeze_{0}; // 0 none, 1 any moment, 2 a safe one (save states); read by svc 0xF0 without the lock
  bool freeze_ready() const;
  std::condition_variable frozen_;

  Memory& memory_;
  const Module& module_;
  Host host_{};
  ServiceHandler services_;
  NativeHandler natives_;

  std::mutex mutex_;
  std::condition_variable wake_timekeeper_, finished_;
  std::thread keeper_;
  std::vector<std::shared_ptr<Thread>> threads_;
  Context first_{}; // the main thread's registers for the game's entry, while run_first's function runs
  Thread* running_ = nullptr;
  // the host runs one thread at a time: the core whose threads alone may run this slice (share_cores), -1 both
  int slice_core_ = -1;
  int64_t core1_share_ns_ = 0, core1_share_at_ = 0; // the system core's share left, and when it was counted
  std::atomic<int> core1_threads_{0}; // living threads of the system core (read by running game threads)
  std::atomic<bool> preempt_{false}, stopped_{false}; // read by running game threads without the lock
  // Windows and arm64 (Android): the game's threads are fibers of the timekeeper's thread (CTRN_NO_FIBERS=1: a
  // thread each, as elsewhere). Handing the core over is then a switch of stacks, not a thread woken by the
  // system (half of the PC's time went there; on the AYN Thor a thread waiting for the core looked for it in a
  // loop, two thirds of the time of Mario Kart 7's video thread, and the game's threads were busy 71 % of the
  // time in its menus for 63 %). Every switch is made with the lock held, and each fiber resumes holding it.
  bool fibers_ = false;
  void* keeper_fiber_ = nullptr;
  std::vector<void*> dead_fibers_;          // ended threads' stacks, freed by the timekeeper
  std::atomic<bool> poked_{false};          // the host changed something a waiting thread may be woken by
  Clock::time_point check_at_{};            // real time: when the running fiber next looks for a more urgent one
  void wait_for_core(Thread& self, std::unique_lock<std::mutex>& lock);
  void run_fiber(Thread* next);
  void look_ahead();
public:
  void leave_fiber(Thread& self);
private:
  std::string why_;
  std::map<uint32_t, std::shared_ptr<Object>> handles_;
  uint32_t next_handle_ = 0x10000, next_thread_id_ = 0;
  std::vector<uint32_t> free_tls_;
  uint32_t next_tls_ = 0;
  std::vector<Event*> pulsed_;
  std::vector<std::weak_ptr<Timer>> timers_; // the set ones (svc 0x1B)
  Clock::time_point timer_due() const;       // the earliest set timer's time, as a waiting thread's deadline
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> svc_sites_;
  std::map<std::string, uint64_t> requests_;
  std::shared_ptr<Object> process_ = std::make_shared<Simple>(Object::Kind::Process);
  Clock::time_point start_ = Clock::now();
  bool virtual_ = false;
  uint64_t vt_ns_ = 0, target_ns_ = 0;
  static constexpr uint64_t kSvcNanoseconds = 1000;
  bool holding_ = false; // fixed step: the running thread spent its slice up to the host's target and waits for it
  bool host_turn_ = false; // fixed step: the host's target reached, the host at its turn; no game thread gets the core
  const Thread* time_still_ = nullptr; // set_time_still
  uint32_t text_ = 0, text_end_ = 0; // the game's code (print_threads)
  uint32_t still_sleeps_ = 0; // the sleeps not slept in this image added between two steps (SleepThread)
  std::condition_variable reached_;
  Clock::time_point idle_since_{};
  Clock::time_point keeper_until_ = Clock::time_point::max(); // when the real-time timekeeper wakes by itself
  Clock::duration idle_{};

public:
  // seconds so far no game thread could run (with the lock): the game waited for the console,
  // not for the host's CPU; the busy share of a stretch of time is the rest
  double idle_seconds() const {
    auto idle = idle_;
    if (idle_since_ != Clock::time_point{}) idle += Clock::now() - idle_since_;
    return std::chrono::duration<double>(idle).count();
  }

  // physical memory: the process's regions, page by page
  struct Region {
    uint32_t base, size;
    std::vector<bool> used;
  } regions_[3];
  struct { uint32_t text, text_end, ro_end, end; } code_{}; // the game's segments, .text first
  uint32_t heap_top_ = 0x08000000;
  uint32_t linear_base_ = 0x14000000; // kLinearNew for a game made for the kernel 8.0 (2.44) or later
  static constexpr uint32_t kLinearNew = 0x30000000; // an older game sees its linear heap again there
  char name_[8] = {}; // the game's code set name
  Image image_{};     // the game's code set (Luma's GetProcessInfo 0x10001 to 0x10007)
  // a console module that runs beside the game on a console with Luma, from the SD card's boot.firm (rosalina, pid
  // 0x21): its code set in the base region, for MapProcessMemoryEx and GetProcessInfo; nothing of it runs here
  struct SystemModule {
    Image image{};
    uint32_t physical = 0, span = 0; // its code set's pages, .text first, as at its addresses
  };
  bool rosalina_read_ = false;
  std::unique_ptr<SystemModule> rosalina_, loader_;
  uint32_t luma_version_ = 13u << 24 | 3u << 16 | 2u << 8; // SYSTEM_VERSION; the SD's boot.firm's when it says
  uint32_t luma_commit_ = 0;                                // its commit hash (GetSystemInfo 0x10000, 1)
  std::shared_ptr<Event> layout_event_;                     // Luma's onMemoryLayoutChangeEvent (ControlProcess 2)
  uint32_t layout_maps_ = 0;                                // the mappings it was last signaled at
  SystemModule* system_module(uint32_t pid);
  // rosalina's three 32-word function slots its plugin loader copies a caller's functions into (Luma's swapFunc.s:
  // saveSwapFunc 0, loadSwapFunc 1, loadExeFunc 2, each "bx lr" then 31 NOPs as built): their bytes in its code set's
  // pages, nullptr without them
  uint8_t* rosalina_slot(int which);
  uint32_t rosalina_slot_address(int which); // where that slot is in rosalina's process, 0 without it
  // the kernel as code run by Luma's CustomBackdoor sees it (make_kernel_view): 0 until one asks
  uint32_t svc_table_ = 0;
  void make_kernel_view();
};

} // namespace host
