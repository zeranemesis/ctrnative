/* linked into every game module by build_module.py: its section of hand-written code (ovtext.h) is there even without
   overrides, so the host knows the module was built this way and that save states can be taken (Module::hand_code) */
#pragma clang section text = "ovtext"
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
void ctrn_ovtext_marker(void) {}
