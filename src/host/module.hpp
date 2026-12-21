#pragma once

// The recompiled game: the native module 3dsrecomp built from the ROM's code,
// checked against that code before anything runs.
#include "abi.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace host {

class Module {
public:
  // loads the module and checks it was generated from `code` (the ROM's
  // code.bin, as mapped at `base`); false with the reason otherwise. partial: the functions whose code is not that
  // any more left stale (entering one hands its address to the host), the rest runs
  bool load(const std::string& path, const uint8_t* code, uint32_t base, uint32_t size, std::string& error,
            bool partial = false);
  ~Module();

  // the recompiled code for an address (bit 0 set for Thumb), in the executable or a placed CRO module, or null
  Code lookup(uint32_t address) const;
  uint32_t entry_count() const { return count_; }
  // a CRO module ldr:ro loaded at base (0: unloaded): its translated code runs there; false when there is none
  bool place(const std::string& name, uint32_t base);
  // more code translated apart (what the game loads that is not a CRO: Luma's plugin, the function that unpacks it),
  // loaded partial; lookup finds its entries after the game's own. need: an address it must run as it is now (0: none)
  bool add(const std::string& path, const uint8_t* code, uint32_t base, uint32_t size, std::string& error,
           uint32_t need = 0);
  // the code added at base checked again against `code` (as mapped there now): its functions changed since left
  // stale, those back as they were run again; how many are stale, of them all
  uint32_t refresh_added(uint32_t base, const uint8_t* code, uint32_t size);
  // the guest function whose translated code holds a native address (its lowest entry), or 0 when none does;
  // each function's native code taken to run up to the next one's (diagnostics: the command tracer)
  uint32_t guest_function(const void* native) const;
  void* library() const { return library_; } // the loaded module (HMODULE / dlopen handle)
  // what the module wants done before the process ends (a coverage build
  // writes its counts), as the host leaves with _Exit and no atexit runs
  void finish() const { if (finish_) finish_(); }
  // save states: the CRO modules placed and where; the range of its hand-written code (section ovtext), 0 0 without
  void save(class Writer& w) const;
  bool load(class Reader& r);
  std::pair<uintptr_t, uintptr_t> hand_code() const;
  uint64_t run_token() const;                                // this run's, for what only it may put back
  std::vector<std::pair<uintptr_t, size_t>> writable() const; // the overrides' variables (ovdata, ovbss)
  std::vector<std::vector<uint8_t>> fresh_;                   // them as the module starts

private:
  void* library_ = nullptr;
  void (*finish_)() = nullptr;
  const Entry* entries_ = nullptr;
  const Origins* origins_ = nullptr; // what it was translated from (load checks it)
  uint32_t stale_ = 0;               // its functions whose code changed (refresh)
  uint32_t refresh(const uint8_t* code, uint32_t base, uint32_t size);
  uint32_t count_ = 0;
  std::vector<Code> dense_; // entries_ by address - dense_base_, null where none (load)
  uint32_t dense_base_ = 0;
  const ::Module* modules_ = nullptr; // the CRO modules' code, by name (3dsrecomp's recomp_modules)
  uint32_t module_count_ = 0;
  struct Placed {
    uint32_t base, size;
    const ::Module* module;
  };
  std::vector<Placed> placed_;
  // native function starts with their guest address, sorted; built again when a module is placed
  mutable std::vector<std::pair<uintptr_t, uint32_t>> natives_;
  mutable bool natives_stale_ = true;
  // by where each starts, the newest first: code added again there (the game wrote it anew) found before the old, the
  // old's functions whose code changed stale; none unloaded (a thread may be inside one)
  // shortcut: each kept to the end (a plugin's snapshots, ~15 MB each), upgrade when one is to run long on Android
  std::vector<std::pair<uint32_t, std::unique_ptr<Module>>> added_;
  std::string path_; // the file it was loaded from (add loads each once)
};

} // namespace host
