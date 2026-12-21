// A file from the Internet, over HTTPS, by the system's own client.
#pragma once
#include <filesystem>
#include <string>

namespace host {

// host "raw.example.com", path "/a/b.png": written to `to` once whole, never in part. False: not there, no network, over
// `most` bytes. Waits: call it on a thread of its own
bool fetch(const std::string& server, const std::string& path, const std::filesystem::path& to, size_t most);

} // namespace host
