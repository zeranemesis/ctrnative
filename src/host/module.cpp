#include "module.hpp"
#include "savestate.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace host {

namespace {

uint64_t fnv(const uint8_t* bytes, size_t size) {
  uint64_t hash = 14695981039346656037ull;
  for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
  return hash;
}

} // namespace

bool Module::load(const std::string& path, const uint8_t* code, uint32_t base, uint32_t size, std::string& error,
                  bool partial) {
#if defined(_WIN32)
  // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR refuses a relative path (error 87)
  const std::string full = std::filesystem::absolute(path).string();
  HMODULE library = LoadLibraryExA(full.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (!library) {
    error = "cannot load " + path + " (error " + std::to_string(GetLastError()) + ")";
    return false;
  }
  auto symbol = [&](const char* name) { return reinterpret_cast<const void*>(GetProcAddress(library, name)); };
#else
  // CTRN_MODULE_FILE (android.cpp): the module copied out of the game's folder, loaded in place of path
  const char* file = std::getenv("CTRN_MODULE_FILE");
  void* library = dlopen(file && *file ? file : path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    error = "cannot load " + path + ": " + dlerror();
    return false;
  }
  auto symbol = [&](const char* name) { return static_cast<const void*>(dlsym(library, name)); };
#endif
  library_ = library;
  path_ = path;
  const auto* abi = static_cast<const uint32_t*>(symbol("recomp_abi"));
  const auto* count = static_cast<const uint32_t*>(symbol("recomp_entry_count"));
  const auto* origins = static_cast<const Origins*>(symbol("recomp_origins"));
  entries_ = static_cast<const Entry*>(symbol("recomp_entries"));
  if (!abi || *abi != RECOMP_ABI || !count || !*count || !entries_ || !origins || !origins->pieces) {
    error = "not a 3dsrecomp module of ABI " + std::to_string(RECOMP_ABI);
    return false;
  }
  count_ = *count;
  if (const auto* modules = static_cast<const uint32_t*>(symbol("recomp_module_count")); modules && *modules) {
    modules_ = static_cast<const ::Module*>(symbol("recomp_modules"));
    module_count_ = modules_ ? *modules : 0;
  }
  finish_ =reinterpret_cast<void (*)()>(const_cast<void*>(symbol("recomp_finish")));
  origins_ = origins;
  for (auto& [begin, size] : writable()) fresh_.emplace_back(reinterpret_cast<const uint8_t*>(begin), reinterpret_cast<const uint8_t*>(begin) + size);
  for (uint32_t i = 1; i < count_; ++i)
    if (entries_[i - 1].address >= entries_[i].address) {
      error = "the module's entries are not sorted";
      return false;
    }
  // every entry by its address, one slot per byte (Thumb entries are odd): an indirect jump of the game found in one
  // read (the binary search was 6 % of the Thor's time); built once, read by all the game's threads. Not past a
  // spread of 16 MiB (128 MiB of slots: lookup searches then)
  const uint32_t first = entries_[0].address, span = entries_[count_ - 1].address - first;
  if (span < (16u << 20)) {
    dense_base_ = first;
    dense_.assign(span + 1, nullptr);
    for (uint32_t i = 0; i < count_; ++i) dense_[entries_[i].address - first] = entries_[i].code;
  }
  // the module was generated from this very code: every piece's hash matches (partial: those of the functions that
  // run, the others stale)
  if (refresh(code, base, size) && (!partial || !origins->functions)) {
    error = "the module was generated from different code";
    return false;
  }
  std::printf("[host] entries %08x-%08x: %s\n", first, first + span,
              dense_.empty() ? "searched (too spread)" : "found in one read");
  return true;
}

Module::~Module() {
#if defined(_WIN32)
  if (library_) FreeLibrary(static_cast<HMODULE>(library_));
#else
  if (library_) dlclose(library_);
#endif
}

namespace {

const Entry* find_entry(const Entry* entries, uint32_t count, uint32_t address) {
  const Entry* end = entries + count;
  const Entry* at = std::lower_bound(entries, end, address, [](const Entry& e, uint32_t a) { return e.address < a; });
  return at != end && at->address == address ? at : nullptr;
}

Code find(const Entry* entries, uint32_t count, uint32_t address) {
  const Entry* at = find_entry(entries, count, address);
  return at ? at->code : nullptr;
}

} // namespace

Code Module::lookup(uint32_t address) const {
  if (!dense_.empty()) {
    if (const uint32_t at = address - dense_base_; at < dense_.size() && dense_[at]) return dense_[at];
  } else if (const Entry* at = find_entry(entries_, count_, address)) {
    const uint32_t owner = stale_ ? origins_->owners[at - entries_] : NO_ORIGIN;
    if (owner == NO_ORIGIN || !origins_->stale[owner]) return at->code;
  }
  for (const Placed& p : placed_) // a module's entries are offsets from where it was loaded
    if (address - p.base < p.size) return find(p.module->entries, p.module->count, address - p.base);
  for (const auto& more : added_)
    if (Code code = more.second->lookup(address)) return code;
  return nullptr;
}

bool Module::add(const std::string& path, const uint8_t* code, uint32_t base, uint32_t size, std::string& error,
                 uint32_t need) {
  for (const auto& [at, more] : added_)
    if (at == base && more->path_ == path) {
      error = "loaded already";
      return false;
    }
  refresh_added(base, code, size); // the code there now: what changed in those added before is stale
  auto more = std::make_unique<Module>();
  if (!more->load(path, code, base, size, error, true)) return false;
  if (need && !more->lookup(need) && !more->lookup(need | 1)) {
    char why[64];
    std::snprintf(why, sizeof why, "no code as it is now at %08x", need);
    error = why;
    return false;
  }
  // the others at base stay loaded, after it: their functions still as they are run from them (two snapshots of a
  // plugin, each with code the other has stale, no longer replace each other at every call: CTGP-7 in a race), and a
  // thread may be inside one (CTGP-7's plugin unpacking itself twice: the first one freed under it, the host crashed)
  added_.emplace(added_.begin(), base, std::move(more));
  natives_stale_ = true;
  return true;
}

uint32_t Module::refresh_added(uint32_t base, const uint8_t* code, uint32_t size) {
  uint32_t stale = 0;
  for (const auto& [at, more] : added_)
    if (at == base) stale += more->refresh(code, base, size);
  return stale;
}

uint32_t Module::refresh(const uint8_t* code, uint32_t base, uint32_t size) {
  const Origins& o = *origins_;
  std::vector<bool> changed(o.piece_count);
  bool any = false;
  for (uint32_t i = 0; i < o.piece_count; ++i) {
    const Piece& piece = o.pieces[i];
    changed[i] = piece.start < base || piece.end < piece.start || piece.end > base + size ||
                 fnv(code + (piece.start - base), piece.end - piece.start) != piece.hash;
    any = any || changed[i];
  }
  if (!any && !stale_) return 0;
  if (!o.functions) return any; // no functions to tell apart: all of it or none
  // a function is stale when a piece of its code changed: its flag set and its start never matched, so that entering
  // it, from its own module too, unwinds to the host with its address (3dsrecomp's STALE_CHECK)
  stale_ = 0;
  for (uint32_t f = 0; f < o.count; ++f) {
    const Origin& function = o.functions[f];
    bool stale = false;
    for (uint32_t r = function.first; r < function.first + function.count && !stale; ++r)
      for (uint32_t p = o.runs[r].first; p < o.runs[r].end && !stale; ++p) stale = changed[p];
    o.stale[f] = stale, o.starts[f] = stale ? NO_START : function.start;
    stale_ += stale;
  }
  // their entries not found any more: the host's to translate (on_missing_code)
  if (!dense_.empty())
    for (uint32_t i = 0; i < count_; ++i)
      dense_[entries_[i].address - dense_base_] =
          o.owners[i] != NO_ORIGIN && o.stale[o.owners[i]] ? nullptr : entries_[i].code;
  return stale_;
}

uint32_t Module::guest_function(const void* native) const {
  if (natives_stale_) {
    // a function is entered at many labels, one Code for all: its lowest guest address names it
    std::vector<std::pair<uintptr_t, uint32_t>> all;
    auto add = [&](const Entry* entries, uint32_t count, uint32_t base) {
      for (uint32_t i = 0; i < count; ++i)
        if (entries[i].code) all.emplace_back(reinterpret_cast<uintptr_t>(entries[i].code), base + entries[i].address);
    };
    add(entries_, count_, 0);
    for (const Placed& p : placed_) add(p.module->entries, p.module->count, p.base);
    std::sort(all.begin(), all.end());
    natives_.clear();
    for (const auto& e : all)
      if (natives_.empty() || natives_.back().first != e.first) natives_.push_back(e);
      else natives_.back().second = std::min(natives_.back().second, e.second);
    natives_stale_ = false;
  }
  const uintptr_t at = reinterpret_cast<uintptr_t>(native);
  auto it = std::upper_bound(natives_.begin(), natives_.end(), std::pair<uintptr_t, uint32_t>{at, UINT32_MAX});
  if (it == natives_.begin()) return 0;
  --it;
  // past the last function: not this module's code (a 1 MiB margin, generous for one function)
  if (std::next(it) == natives_.end() && at - it->first > 0x100000) return 0;
  return it->second;
}

bool Module::place(const std::string& name, uint32_t base) {
  for (uint32_t i = 0; i < module_count_; ++i) {
    const ::Module& m = modules_[i];
    if (name != m.name) continue;
    *m.base = base; // what the module's code reads on entry
    std::erase_if(placed_, [&](const Placed& p) { return p.module == &m; });
    if (base) placed_.push_back({base, m.size, &m});
    natives_stale_ = true;
    return true;
  }
  return false;
}

// ---- save states ----

void Module::save(Writer& w) const {
  const auto at = w.begin("MODU");
  w.put(uint32_t(placed_.size()));
  for (const Placed& p : placed_) w.str(p.module->name), w.put(p.base);
  // the module's own variables (the hand-written code's tables): put back only in this same run, where the pointers
  // among them still point where they did
  // shortcut: in another run they are as the module starts; upgrade if an override's state must cross runs
  w.put(run_token());
  const auto data = writable();
  w.put(uint32_t(data.size()));
  for (auto& [begin, size] : data) w.put(uint64_t(begin)), w.put(uint64_t(size)), w.raw(reinterpret_cast<const void*>(begin), size);
  w.end(at);
}

bool Module::load(Reader& r) {
  if (!r.section("MODU")) return false;
  for (uint32_t i = 0; i < module_count_; ++i) place(modules_[i].name, 0); // none placed, then the saved ones
  for (uint32_t n = r.get<uint32_t>(); n-- && r.ok;) {
    const std::string name = r.str();
    const uint32_t base = r.get<uint32_t>();
    if (r.ok && !place(name, base)) r.fail("a CRO module this game's module has no code for: " + name);
  }
  const bool same_run = r.get<uint64_t>() == run_token();
  const auto data = writable();
  const uint32_t n = r.get<uint32_t>();
  if (r.ok && same_run && n != data.size()) r.fail("the module's variables");
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    const auto begin = r.get<uint64_t>(), size = r.get<uint64_t>();
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    r.raw(bytes.data(), bytes.size());
    if (same_run && r.ok && begin == data[i].first && size == data[i].second) std::memcpy(reinterpret_cast<void*>(begin), bytes.data(), bytes.size());
  }
  // another run's state: as the module starts, not as the game replaced left them, whose drawing under way is gone
  for (size_t i = 0; !same_run && i < data.size(); ++i) std::memcpy(reinterpret_cast<void*>(data[i].first), fresh_[i].data(), fresh_[i].size());
  return r.section_done("MODU");
}

uint64_t Module::run_token() const {
  static const uint64_t token = uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()) ^ reinterpret_cast<uintptr_t>(library_);
  return token;
}

// the hand-written code's variables (ovtext.h): ovdata and ovbss
std::vector<std::pair<uintptr_t, size_t>> Module::writable() const {
  std::vector<std::pair<uintptr_t, size_t>> out;
#if defined(_WIN32)
  if (!library_) return out;
  const auto base = reinterpret_cast<uintptr_t>(library_);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
  for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
    if (std::strncmp(reinterpret_cast<const char*>(section->Name), "ovdata", 8) == 0 ||
        std::strncmp(reinterpret_cast<const char*>(section->Name), "ovbss", 8) == 0)
      out.emplace_back(base + section->VirtualAddress, section->Misc.VirtualSize);
#else
  uintptr_t s[6] = {};
  if (auto f = library_ ? reinterpret_cast<void (*)(uintptr_t*)>(dlsym(library_, "ctrn_ov_sections")) : nullptr) f(s);
  for (int i = 2; i < 6; i += 2)
    if (s[i] && s[i + 1] > s[i]) out.emplace_back(s[i], s[i + 1] - s[i]);
#endif
  return out;
}

std::pair<uintptr_t, uintptr_t> Module::hand_code() const {
#if defined(_WIN32)
  // shortcut: the game's module only, not those added later (add, a plugin's): their hand-written code is not looked
  // for on the stacks; upgrade when a plugin's module has overrides
  if (!library_) return {0, 0};
  const auto base = reinterpret_cast<uintptr_t>(library_);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
  for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
    if (std::strncmp(reinterpret_cast<const char*>(section->Name), "ovtext", 8) == 0)
      return {base + section->VirtualAddress, base + section->VirtualAddress + section->Misc.VirtualSize};
  return {0, 0};
#else
  uintptr_t s[6] = {}; // a module built before (no ctrn_ov_sections): none, so no save states with it
  if (auto f = library_ ? reinterpret_cast<void (*)(uintptr_t*)>(dlsym(library_, "ctrn_ov_sections")) : nullptr) f(s);
  return s[0] && s[1] > s[0] ? std::pair<uintptr_t, uintptr_t>{s[0], s[1]} : std::pair<uintptr_t, uintptr_t>{0, 0};
#endif
}

} // namespace host
