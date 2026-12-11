#pragma once

// Save states: the whole game as it is at one moment (its memory, its threads and the kernel's objects, the
// services', the GPU's and the sound's state), written to a file and put back later, in this run or another of the
// same game and module. Each part writes itself into a Writer and reads itself back from a Reader, in sections named
// by a tag, so a part that cannot read its section says which.
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace host {

struct Object;

class Writer {
public:
  std::vector<uint8_t> bytes;
  void raw(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    bytes.insert(bytes.end(), p, p + size);
  }
  template <typename T> void put(const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    raw(&value, sizeof value);
  }
  void str(const std::string& s) { put(uint32_t(s.size())), raw(s.data(), s.size()); }
  template <typename T> void vec(const std::vector<T>& v) {
    put(uint32_t(v.size()));
    if (!v.empty()) raw(v.data(), v.size() * sizeof(T));
  }
  // a section: its tag, then its length, filled in by end
  size_t begin(const char (&tag)[5]) {
    raw(tag, 4), put(uint32_t(0));
    return bytes.size();
  }
  void end(size_t at) {
    const uint32_t size = uint32_t(bytes.size() - at);
    std::memcpy(bytes.data() + at - 4, &size, 4);
  }
  // the kernel's objects by identity: 0 none, else one number each, the same for every reference to it. Every part
  // first names the objects it holds (collect), the kernel then writes them all (in this order), then each part its
  // state with their numbers
  std::vector<std::shared_ptr<Object>> objects;
  std::unordered_map<const Object*, uint32_t> ids;
  uint32_t id(const std::shared_ptr<Object>& object) {
    if (!object) return 0;
    auto [it, added] = ids.emplace(object.get(), uint32_t(objects.size() + 1));
    if (added) objects.push_back(object);
    return it->second;
  }
  // one already named (a thread a mutex is held by), 0 when not
  uint32_t id_of(const Object* object) const {
    auto it = object ? ids.find(object) : ids.end();
    return it == ids.end() ? 0 : it->second;
  }
};

class Reader {
public:
  Reader(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}
  bool ok = true;
  std::string error;
  void raw(void* data, size_t size) {
    if (!ok || size_t(end_ - p_) < size) {
      fail("the file ends too soon");
      std::memset(data, 0, size);
      return;
    }
    std::memcpy(data, p_, size), p_ += size;
  }
  template <typename T> T get() {
    static_assert(std::is_trivially_copyable_v<T>);
    T value;
    raw(&value, sizeof value);
    return value;
  }
  template <typename T> void get(T& value) { value = get<T>(); }
  std::string str() {
    const uint32_t n = get<uint32_t>();
    if (!ok || size_t(end_ - p_) < n) return fail("a string past the end"), std::string();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += n;
    return s;
  }
  template <typename T> void vec(std::vector<T>& v) {
    const uint32_t n = get<uint32_t>();
    if (!ok || size_t(end_ - p_) / sizeof(T) < n) return fail("a list past the end"), v.clear();
    v.resize(n);
    if (n) raw(v.data(), n * sizeof(T));
  }
  // the section with this tag, next; false (and ok false) when the file has another there
  bool section(const char (&tag)[5]) {
    char seen[5] = {};
    raw(seen, 4);
    const uint32_t size = get<uint32_t>();
    if (!ok) return false;
    if (std::memcmp(seen, tag, 4) != 0 || size_t(end_ - p_) < size)
      return fail(std::string("section ") + tag + " expected, " + seen + " found"), false;
    section_end_ = p_ + size;
    return true;
  }
  // the section's bytes all read (a part that wrote more than this one reads is another version)
  bool section_done(const char* tag) {
    if (ok && p_ != section_end_) fail(std::string("section ") + tag + ": not the size this host reads");
    return ok;
  }
  void fail(const std::string& why) {
    if (ok) ok = false, error = why;
  }
  // the kernel's objects as the file numbers them, made again by Kernel::load
  std::vector<std::shared_ptr<Object>> objects;
  std::shared_ptr<Object> object(uint32_t id) {
    if (!id) return nullptr;
    if (id > objects.size() || !objects[id - 1]) return fail("an object the file does not have"), nullptr;
    return objects[id - 1];
  }
  template <typename T> std::shared_ptr<T> object_as(uint32_t id) {
    auto o = object(id);
    auto t = std::dynamic_pointer_cast<T>(o);
    if (o && !t) fail("an object of another kind");
    return t;
  }

private:
  const uint8_t* p_;
  const uint8_t* end_;
  const uint8_t* section_end_ = nullptr;
};

} // namespace host
