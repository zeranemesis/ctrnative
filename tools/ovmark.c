/* linked into every game module by build_module.py: its section of hand-written code (ovtext.h) is there even without
   overrides, so the host knows the module was built this way and that save states can be taken (Module::hand_code) */
#pragma clang section text = "ovtext"
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
void ctrn_ovtext_marker(void) {}
#if !defined(_WIN32)
/* off Windows the loaded module keeps no section table: the linker's bounds of each section (weak: a module without
   override variables has no ovdata or ovbss), read by Module::hand_code and Module::writable */
#pragma clang section text = ""
#include <stdint.h>
extern char __start_ovtext[] __attribute__((weak)), __stop_ovtext[] __attribute__((weak));
extern char __start_ovdata[] __attribute__((weak)), __stop_ovdata[] __attribute__((weak));
extern char __start_ovbss[] __attribute__((weak)), __stop_ovbss[] __attribute__((weak));
__attribute__((visibility("default"))) void ctrn_ov_sections(uintptr_t out[6]) {
  out[0] = (uintptr_t)__start_ovtext, out[1] = (uintptr_t)__stop_ovtext;
  out[2] = (uintptr_t)__start_ovdata, out[3] = (uintptr_t)__stop_ovdata;
  out[4] = (uintptr_t)__start_ovbss, out[5] = (uintptr_t)__stop_ovbss;
}
#endif
