#include "report.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
extern char** _environ;
#else
#include <unistd.h> // environ
#endif

namespace host::report {

namespace {

constexpr size_t kLines = 800; // of the output's end kept
std::mutex g_mutex;
std::deque<std::string> g_lines;
std::string g_partial[2], g_rom, g_module;
bool g_on = false;

void keep(int which, const char* data, int size) {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::string& line = g_partial[which];
  for (int i = 0; i < size; ++i) {
    if (data[i] == '\n') {
      g_lines.push_back(std::move(line));
      line.clear();
      if (g_lines.size() > kLines) g_lines.pop_front();
    } else if (data[i] != '\r' && line.size() < 600) line.push_back(data[i]);
  }
}

#if defined(_WIN32)
// stdout and stderr each through a pipe: a thread writes what comes out of it where it went before, and keeps it
struct Tee {
  int fd = -1, original = -1, read_end = -1;
  std::thread reader;
} g_tee[2];

void tee(int which, int fd, FILE* stream) {
  Tee& t = g_tee[which];
  int ends[2];
  if (_pipe(ends, 1 << 16, _O_BINARY | _O_NOINHERIT) != 0) return;
  t.fd = fd, t.original = _dup(fd), t.read_end = ends[0];
  if (t.original < 0 || _dup2(ends[1], fd) != 0) return;
  _close(ends[1]);
  std::setvbuf(stream, nullptr, _IONBF, 0); // each write out at once: the two streams stay in order, a crash loses none
  t.reader = std::thread([which, &t] {
    char data[4096];
    for (int n; (n = _read(t.read_end, data, sizeof data)) > 0;) {
      _write(t.original, data, static_cast<unsigned>(n));
      keep(which, data, n);
    }
  });
}
#endif

} // namespace

void start(const std::string& rom, const std::string& module) {
  if (std::getenv("CTRN_NO_REPORT")) return;
  g_rom = rom, g_module = module;
#if defined(_WIN32)
  std::fflush(stdout), std::fflush(stderr);
  tee(0, 1, stdout), tee(1, 2, stderr);
  g_on = true;
  std::atexit(finish); // whichever way main returns
#elif defined(__ANDROID__)
  g_on = true; // the output is a file there (host.log, android.cpp): read back for a report
#endif
}

void finish() {
#if defined(_WIN32)
  if (!g_on) return;
  g_on = false;
  std::fflush(stdout), std::fflush(stderr);
  for (Tee& t : g_tee) {
    if (t.original < 0) continue;
    _dup2(t.original, t.fd); // the pipe's last writing end closed: the reader ends once it has read everything
    if (t.reader.joinable()) t.reader.join();
  }
#endif
}

std::string write(const std::string& reason) {
  if (!g_on) return {};
#if defined(_WIN32)
  finish(); // everything written so far kept; what follows goes straight to the original output
  char** variables = _environ;
#else
  // Android: host.log holds the whole output, but only until the app starts again: its end read back and kept
  g_on = false;
  std::fflush(stdout), std::fflush(stderr);
  {
    std::ifstream log("/proc/self/fd/1");
    for (std::string line; std::getline(log, line);) line += '\n', keep(0, line.data(), int(line.size()));
  }
  char** variables = environ;
#endif
  namespace fs = std::filesystem;
  std::error_code ignored;
  fs::path dir;
  if (const char* d = std::getenv("CTRN_REPORT_DIR")) dir = d;
  else if (const char* u = std::getenv("CTRN_USER_DIR")) dir = fs::path(u).parent_path() / "rapports-plantage";
  else dir = "rapports-plantage";
  fs::create_directories(dir, ignored);
  char stamp[32];
  const std::time_t now = std::time(nullptr);
  std::strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", std::localtime(&now));
  const fs::path path = dir / (std::string(stamp) + "_" + fs::path(g_rom).stem().string().substr(0, 40) + ".txt");
  FILE* out = std::fopen(path.string().c_str(), "w");
  if (!out) return {};
  std::fprintf(out, "Rapport de plantage ctrnative\nDate : %s\nJeu : %s\nModule : %s\nHote construit le : %s %s\nCause : %s\n\nReglages :\n",
               stamp, g_rom.c_str(), g_module.c_str(), __DATE__, __TIME__, reason.c_str());
  for (char** e = variables; e && *e; ++e)
    if (!std::strncmp(*e, "CTRN_", 5) || !std::strncmp(*e, "PN_", 3)) std::fprintf(out, "  %s\n", *e);
  std::lock_guard<std::mutex> lock(g_mutex);
  std::fprintf(out, "\nLes %zu dernieres lignes ecrites par l'hote :\n", g_lines.size());
  for (const std::string& line : g_lines) std::fprintf(out, "%s\n", line.c_str());
  for (const std::string& line : g_partial)
    if (!line.empty()) std::fprintf(out, "%s\n", line.c_str());
  std::fclose(out);
  std::fprintf(stderr, "[host] crash report: %s\n", path.string().c_str());
  std::fflush(stderr);
  return path.string();
}

} // namespace host::report
