/* tools/libc: what Visual Studio's C runtime gives every module and Windows' ucrtbase.dll does not */

int _fltused = 0;  /* the linker's mark that floating point is used */

/* the stack probe clang calls before a frame of 4 KiB or more: rax bytes, each page touched in turn so the stack's
   guard page grows it; every register kept (compiler-rt's ___chkstk_ms, under the name MSVC's targets call) */
__attribute__((naked)) void __chkstk(void) {
  __asm__ volatile(
      "push %rcx\n"
      "push %rax\n"
      "cmp $0x1000, %rax\n"
      "lea 24(%rsp), %rcx\n"
      "jb 1f\n"
      "2:\n"
      "sub $0x1000, %rcx\n"
      "orq $0, (%rcx)\n"
      "sub $0x1000, %rax\n"
      "cmp $0x1000, %rax\n"
      "ja 2b\n"
      "1:\n"
      "sub %rax, %rcx\n"
      "orq $0, (%rcx)\n"
      "pop %rax\n"
      "pop %rcx\n"
      "ret\n");
}
