// Built with -O2 -fomit-frame-pointer. The live loop is pinned in the first
// 8 bytes of the function so hookso's RIP-window check can see it:
//   no CET:  pause; jmp  (4 bytes)
//   CET:     endbr64; pause; jmp  (exactly 8 bytes)
// A C for-loop is not used: -fcf-protection plus 16-byte loop alignment
// would place the pause at entry+0x10, outside the patch window.
extern "C" __attribute__((noinline)) void hold_replacement() {
    asm volatile(
        "1:\n\t"
        "pause\n\t"
        "jmp 1b"
        ::: "memory"
    );
}

extern "C" __attribute__((noinline)) void hold_at_entry() {
    asm volatile(
        "1:\n\t"
        "pause\n\t"
        "jmp 1b"
        ::: "memory"
    );
}
