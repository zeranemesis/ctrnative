// Android: SDL's activity calls SDL_main in libmain.so. The game's files live
// in the app's own folder (/storage/emulated/0/Android/data/<package>/files):
// rom.3ds (a decrypted dump), code.bin and exh.bin (from its ExeFS), user/ for
// the saves, cache/ for the shaders, host.log for what the host prints, and an
// optional env.txt of NAME=value lines (settings, automated runs).
#include <SDL3/SDL.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <sys/stat.h>

#include "picanative/api.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

int host_main(int argc, char** argv); // main.cpp's main, renamed for Android
// src/menu/menu.cpp: the game chosen (empty: none) and the settings picked there, NAME and value (empty: unset)
std::string ctrn_menu(const std::string& base, std::vector<std::pair<std::string, std::string>>& passed);

// LowerScreen.java: the second display's surface (null when it goes away) and its touches. The menu (no game yet)
// draws there itself: a reference and the touches kept for it too
static std::mutex g_lower_lock;
static ANativeWindow* g_lower = nullptr;
static bool g_lower_down = false;
static float g_lower_u = 0, g_lower_v = 0;
static unsigned g_lower_presses = 0; // each press counted, and where: one shorter than the menu's look is not lost
static float g_lower_press_u = 0, g_lower_press_v = 0;
extern "C" JNIEXPORT void JNICALL Java_fr_portnatif_sm3dl_LowerScreen_nativeSurface(JNIEnv* env, jclass, jobject surface) {
  ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
  {
    std::lock_guard<std::mutex> hold(g_lower_lock);
    if (g_lower) ANativeWindow_release(g_lower);
    g_lower = window;
    if (g_lower) ANativeWindow_acquire(g_lower);
  }
  pn_android_second_screen(window);
}
extern "C" JNIEXPORT void JNICALL Java_fr_portnatif_sm3dl_LowerScreen_nativeTouch(JNIEnv*, jclass, jboolean down, jfloat u,
                                                                                    jfloat v) {
  {
    std::lock_guard<std::mutex> hold(g_lower_lock);
    if (down && !g_lower_down) ++g_lower_presses, g_lower_press_u = u, g_lower_press_v = v;
    g_lower_down = down, g_lower_u = u, g_lower_v = v;
  }
  pn_android_second_touch(down, u, v);
}
// for the menu: the second display's window (a reference the caller releases; null: none) and its touch
ANativeWindow* ctrn_lower_window() {
  std::lock_guard<std::mutex> hold(g_lower_lock);
  if (g_lower) ANativeWindow_acquire(g_lower);
  return g_lower;
}
bool ctrn_lower_touch(float& u, float& v, unsigned& presses, float& press_u, float& press_v) {
  std::lock_guard<std::mutex> hold(g_lower_lock);
  u = g_lower_u, v = g_lower_v, presses = g_lower_presses, press_u = g_lower_press_u, press_v = g_lower_press_v;
  return g_lower_down;
}

// The app started again in a new process: the app's launch intent in a new task over the old one, then this process
// ended at once. Android makes the new activity once the process is gone (it has not been made yet, so it is not
// dropped with the process), in a process of its own. Between the menu and a game each has its process: the game's
// threads cannot be stopped and started again in one, and the second display, drawn by the menu through the CPU,
// is a new window for the game's GPU.
static void start_again() {
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
  if (!env || !activity) return;
  jclass context = env->FindClass("android/content/Context");
  jclass manager = env->FindClass("android/content/pm/PackageManager");
  jclass intent_class = env->FindClass("android/content/Intent");
  jobject packages = env->CallObjectMethod(activity, env->GetMethodID(context, "getPackageManager", "()Landroid/content/pm/PackageManager;"));
  jobject name = env->CallObjectMethod(activity, env->GetMethodID(context, "getPackageName", "()Ljava/lang/String;"));
  jobject intent = packages && name ? env->CallObjectMethod(packages, env->GetMethodID(manager, "getLaunchIntentForPackage", "(Ljava/lang/String;)Landroid/content/Intent;"), name) : nullptr;
  if (intent) {
    env->CallObjectMethod(intent, env->GetMethodID(intent_class, "addFlags", "(I)Landroid/content/Intent;"), 0x10000000 | 0x00008000); // NEW_TASK | CLEAR_TASK
    env->CallVoidMethod(activity, env->GetMethodID(context, "startActivity", "(Landroid/content/Intent;)V"), intent);
  }
  if (env->ExceptionCheck()) env->ExceptionDescribe(), env->ExceptionClear();
  std::printf("[android] the app started again%s\n", intent ? "" : ": no launch intent");
  std::fflush(stdout);
}

#if defined(CTRN_VERSION)
// a published build: tools/release/Maj.java, in the APK, looks for a newer release on GitHub in the background and has
// Android install it (the player confirms). Looked for from the menu only: each game runs in a process of its own
static void look_for_update() {
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
  if (!env || !activity) return;
  // the app's own class loader: FindClass from this thread sees the system's classes only
  jobject loader = env->CallObjectMethod(activity, env->GetMethodID(env->FindClass("java/lang/Class"), "getClassLoader",
                                         "()Ljava/lang/ClassLoader;"), env->GetObjectClass(activity));
  jstring name = env->NewStringUTF("fr.portnatif.ctrnative.Maj");
  jclass maj = loader ? static_cast<jclass>(env->CallObjectMethod(loader, env->GetMethodID(env->FindClass("java/lang/ClassLoader"),
                                            "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"), name)) : nullptr;
  if (maj && !env->ExceptionCheck())
    env->CallStaticVoidMethod(maj, env->GetStaticMethodID(maj, "chercher", "(Landroid/app/Activity;Ljava/lang/String;)V"),
                              activity, env->NewStringUTF(CTRN_VERSION));
  const bool failed = env->ExceptionCheck();
  if (failed) env->ExceptionDescribe(), env->ExceptionClear();
  std::printf("[maj] version %s, %s\n", CTRN_VERSION, failed ? "no Maj class: no update" : "a newer release looked for");
  env->DeleteLocalRef(activity);
}
#endif

// the game was chosen in the menu: when it stops (host_main ends the process just after), the menu again
static bool g_from_menu = false;
static std::string g_base, g_name;
static std::vector<std::pair<std::string, std::string>> g_settings; // the menu's, for the game started again
void ctrn_android_game_over(const std::string& why) {
  // code the game reached that is not translated yet (a function, a module it unpacked), as the PC's launcher learns
  // it: apprendre.txt tells the menu, which prepares the game again with it, then starts it again
  if (why.rfind("no recompiled code at ", 0) == 0 || (why.rfind("module ", 0) == 0 && why.ends_with(" saved for translation"))) {
    {
      // then the settings it ran with (a test's copy of the saves among them), the same once it starts again
      std::ofstream learn(g_base + "/apprendre.txt");
      learn << g_name << '\n' << why << '\n';
      for (const auto& [key, value] : g_settings) learn << key << '=' << value << '\n';
    }
    std::printf("[android] to learn: %s\n", why.c_str());
    return start_again();
  }
  if (g_from_menu) start_again(); // a test run (jeu.txt): the app just stops
}

extern "C" __attribute__((visibility("default"))) int SDL_main(int, char**) {
  const char* storage = SDL_GetAndroidExternalStoragePath();
  const std::string base = storage ? storage : ".";
  // the last run's output kept (host.log.1): a game's, once the menu that comes after it has started
  std::rename((base + "/host.log").c_str(), (base + "/host.log.1").c_str());
  umask(007); // what the game writes (saves, captures, logs) readable by adb too (their group), as what it pushed
  std::freopen((base + "/host.log").c_str(), "w", stdout);
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  dup2(fileno(stdout), 2); // stderr too
  const auto read_settings = [](const std::string& path) {
    std::ifstream settings(path);
    for (std::string line; std::getline(settings, line);) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const auto equals = line.find('=');
      if (equals != std::string::npos) setenv(line.substr(0, equals).c_str(), line.substr(equals + 1).c_str(), 1);
    }
  };
  // jeu.txt: one line, the game to run (its module is lib<game>_aot.so among the app's libraries, its files the
  // folder <game> of the app's own). Without it Super Mario 3D Land, its files in the app's folder itself, as the
  // app was first made.
  std::string name = "sm3dl";
  std::vector<std::pair<std::string, std::string>> menu_settings;
  {
    // menu.txt: the game the menu chose before the app started again (its name, then NAME=value lines), read once
    std::ifstream from_menu(base + "/menu.txt");
    std::ifstream chosen(base + "/jeu.txt");
    std::string line;
    // apprendre.txt: the last run stopped at code not translated yet: the menu first, which learns it (even in a test run)
    const bool to_learn = std::filesystem::exists(base + "/apprendre.txt");
    if (!to_learn && std::getline(chosen, line)) { // a test run
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (!line.empty()) name = line;
    } else if (!to_learn && std::getline(from_menu, line)) {
      name = line;
      for (std::string setting; std::getline(from_menu, setting);)
        if (const auto equals = setting.find('='); equals != std::string::npos)
          menu_settings.emplace_back(setting.substr(0, equals), setting.substr(equals + 1));
      from_menu.close();
      std::remove((base + "/menu.txt").c_str());
      g_from_menu = true;
    } else {
      // no jeu.txt (it is the test scripts'): the menu, as the PC's (src/menu), where the player picks the game
#if defined(CTRN_VERSION)
      look_for_update();
#endif
      name = ctrn_menu(base, menu_settings);
      if (name.empty()) return 0; // left without a game
      {
        std::ofstream to_game(base + "/menu.txt");
        to_game << name << '\n';
        for (const auto& [key, value] : menu_settings) to_game << key << '=' << value << '\n';
      }
      start_again();
      std::_Exit(0);
    }
  }
  const std::string game = name == "sm3dl" ? base : base + "/" + name;
  g_base = base, g_name = name, g_settings = menu_settings;
  // game.env: what tools/ctrn.py found in the game's code for its natives (CTRN_COMMAND_CURSOR), made with the
  // module; env.txt: settings and test runs, read after it (the app's, then the game's own)
  read_settings(game + "/game.env");
  read_settings(base + "/env.txt");
  if (game != base) read_settings(game + "/env.txt");
  for (const auto& [key, value] : menu_settings) // the menu's, after the files': what the player picked
    value.empty() ? unsetenv(key.c_str()) : setenv(key.c_str(), value.c_str(), 1);
  setenv("CTRN_ROM", (game + "/rom.3ds").c_str(), 0);
  setenv("CTRN_USER_DIR", (game + "/user").c_str(), 0);
  setenv("PICANATIVE_CACHE_DIR", (game + "/cache").c_str(), 0);
  setenv("CTRN_MODULES_DIR", (game + "/modules").c_str(), 0); // modules the game unpacks, saved for the menu to learn
  setenv("CTRN_SYSDATA", (base + "/sysdata").c_str(), 0); // the console's system data: <title id>.romfs (the PC's sysdata folders)
  // the player's amiibo dumps (the in-game menu goes through them) and the crash reports: one folder each for every game
  setenv("CTRN_AMIIBO_DIR", (base + "/amiibo").c_str(), 0);
  setenv("CTRN_REPORT_DIR", (base + "/rapports-plantage").c_str(), 0);
  setenv("PN_PAD_MAP", (base + "/manette.txt").c_str(), 0); // the gamepad's buttons the player chose, for every game
  setenv("PN_MOTION_CAL", (base + "/capteurs.txt").c_str(), 0); // the motion sensors' calibration, lying flat
  {
    std::error_code ignored;
    std::filesystem::create_directories(base + "/amiibo", ignored);
  }
  setenv("CTRN_LAYOUT", "large", 0); // the Thor's 16:9 screen: the top screen large, the bottom one beside it
  // the module is found by name in the app's libraries; shaders.pnvs and pipelines.pnpl, beside its name, in the game's folder
  if (chdir(game.c_str()) != 0) std::printf("[android] %s: no such folder, shaders and pipelines not kept\n", game.c_str());
  std::printf("[android] game %s, its files in %s\n", name.c_str(), game.c_str());
  std::string module = "lib" + name + "_aot.so", code = game + "/code.bin", exheader = game + "/exh.bin";
  // the module beside the game's files (the published APK carries none, so an update keeps the games): Android runs no
  // code from the shared storage, so it is copied to the app's internal folder and loaded from there (module.cpp)
  if (const char* internal = SDL_GetAndroidInternalStoragePath(); internal && std::filesystem::exists(game + "/" + module)) {
    namespace fs = std::filesystem;
    const fs::path from = game + "/" + module, to = fs::path(internal) / module;
    std::error_code error;
    if (!fs::exists(to) || fs::file_size(to) != fs::file_size(from) || fs::last_write_time(from) > fs::last_write_time(to))
      fs::copy_file(from, to, fs::copy_options::overwrite_existing, error);
    if (!error) setenv("CTRN_MODULE_FILE", to.c_str(), 1);
    std::printf("[android] module %s%s\n", from.c_str(), error ? (": not copied, " + error.message()).c_str() : ", copied in");
  }
  char* argv[] = {name.data(), module.data(), code.data(), exheader.data(), nullptr};
  return host_main(4, argv);
}
