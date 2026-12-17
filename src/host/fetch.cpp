#include "fetch.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#elif defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <jni.h>
#endif
#include <algorithm>
#include <fstream>
#include <vector>

namespace host {
namespace {

#if defined(_WIN32)
bool read_all(const std::string& server, const std::string& path, size_t most, std::vector<char>& out) {
  const std::wstring where(server.begin(), server.end()), what(path.begin(), path.end()); // ASCII
  const HINTERNET session = WinHttpOpen(L"ctrnative", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
  if (session) WinHttpSetTimeouts(session, 5000, 5000, 5000, 10000);
  const HINTERNET connection = session ? WinHttpConnect(session, where.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
  const HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", what.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
  bool ok = false;
  DWORD status = 0, size = sizeof status;
  if (request && WinHttpSendRequest(request, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(request, nullptr) &&
      WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr) && status == 200) {
    char block[16384];
    for (DWORD got = 0; WinHttpReadData(request, block, sizeof block, &got) && out.size() + got <= most;) {
      if (!got) { ok = true; break; }
      out.insert(out.end(), block, block + got);
    }
  }
  for (const HINTERNET h : {request, connection, session})
    if (h) WinHttpCloseHandle(h);
  return ok;
}
#elif defined(__ANDROID__)
bool read_all(const std::string& server, const std::string& path, size_t most, std::vector<char>& out) {
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv()); // attaches this thread
  if (!env || env->PushLocalFrame(16) != 0) return false;
  const auto failed = [&] { return env->ExceptionCheck() != JNI_FALSE; };
  bool ok = false;
  const jclass url_class = env->FindClass("java/net/URL"), http = env->FindClass("java/net/HttpURLConnection"), stream = env->FindClass("java/io/InputStream");
  const jobject url = env->NewObject(url_class, env->GetMethodID(url_class, "<init>", "(Ljava/lang/String;)V"), env->NewStringUTF(("https://" + server + path).c_str()));
  const jobject connection = failed() ? nullptr : env->CallObjectMethod(url, env->GetMethodID(url_class, "openConnection", "()Ljava/net/URLConnection;"));
  if (connection && !failed()) {
    env->CallVoidMethod(connection, env->GetMethodID(http, "setConnectTimeout", "(I)V"), jint(5000));
    env->CallVoidMethod(connection, env->GetMethodID(http, "setReadTimeout", "(I)V"), jint(10000));
    const jint status = env->CallIntMethod(connection, env->GetMethodID(http, "getResponseCode", "()I"));
    const jobject in = failed() || status != 200 ? nullptr : env->CallObjectMethod(connection, env->GetMethodID(http, "getInputStream", "()Ljava/io/InputStream;"));
    if (in && !failed()) {
      const jbyteArray block = env->NewByteArray(16384);
      const jmethodID read = env->GetMethodID(stream, "read", "([B)I");
      while (true) {
        const jint got = env->CallIntMethod(in, read, block);
        if (failed() || (got > 0 && out.size() + size_t(got) > most)) break;
        if (got < 0) { ok = true; break; }
        const size_t at = out.size();
        out.resize(at + size_t(got));
        env->GetByteArrayRegion(block, 0, got, reinterpret_cast<jbyte*>(out.data() + at));
      }
    }
    if (failed()) env->ExceptionClear();
    env->CallVoidMethod(connection, env->GetMethodID(http, "disconnect", "()V"));
  }
  if (failed()) env->ExceptionClear(), ok = false;
  env->PopLocalFrame(nullptr);
  return ok;
}
#else
bool read_all(const std::string&, const std::string&, size_t, std::vector<char>&) { return false; }
#endif

} // namespace

bool fetch(const std::string& server, const std::string& path, const std::filesystem::path& to, size_t most) {
  std::vector<char> bytes;
  if (!read_all(server, path, most, bytes) || bytes.empty()) return false;
  std::error_code error;
  std::filesystem::create_directories(to.parent_path(), error);
  const std::filesystem::path part = std::filesystem::path(to) += ".part";
  if (!std::ofstream(part, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size())).flush()) return false;
  std::filesystem::rename(part, to, error);
  return !error;
}

} // namespace host
