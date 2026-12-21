/* forced into each file of hand-written code (overrides) by build_module.py: its functions in a section of their own,
   which the host looks for on the game threads' stacks (a save state is taken only while none is in one), and its
   variables in sections of their own too, which a save state keeps (Module::save) */
#pragma clang section text = "ovtext" data = "ovdata" bss = "ovbss"
