// Built with -O2 -fomit-frame-pointer. hold_at_entry is a 4-byte loop at the
// symbol, so RIP stays inside the 8-byte replace window.
extern "C" __attribute__((noinline)) void hold_replacement() {
    for (;;) {
        asm volatile("pause");
    }
}

extern "C" __attribute__((noinline)) void hold_at_entry() {
    for (;;) {
        asm volatile("pause");
    }
}
