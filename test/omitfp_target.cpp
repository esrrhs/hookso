#include <stdio.h>
#include <unistd.h>

extern "C" void hold_at_entry();

int main() {
    printf("HOLD_ADDR=%lu\n", (unsigned long) (void *) &hold_at_entry);
    printf("READY\n");
    fflush(stdout);
    hold_at_entry();
    return 0;
}
