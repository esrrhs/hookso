// Load a .so, then poison the in-memory ELF section-header fields so any
// lookup that still depends on e_shoff would fail. hookso must still find
// defined symbols via PT_DYNAMIC.
#include <elf.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <stdint.h>

static void *so_load_base(const char *path) {
    FILE *fd = fopen("/proc/self/maps", "r");
    if (!fd) {
        return 0;
    }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char line[4096];
    void *found = 0;
    while (fgets(line, sizeof(line), fd)) {
        if (!strstr(line, base)) {
            continue;
        }
        unsigned long start = 0;
        if (sscanf(line, "%lx-", &start) == 1) {
            found = (void *) start;
            break;
        }
    }
    fclose(fd);
    return found;
}

static int poison_section_headers(void *base) {
    if (!base) {
        return -1;
    }
    Elf64_Ehdr *ehdr = (Elf64_Ehdr *) base;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0) {
        fprintf(stderr, "not an ELF header at %p\n", base);
        return -1;
    }
    long pagesize = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t) base & ~((uintptr_t) pagesize - 1);
    if (mprotect((void *) page, (size_t) pagesize, PROT_READ | PROT_WRITE) != 0) {
        fprintf(stderr, "mprotect write failed: %s\n", strerror(errno));
        return -1;
    }
    // Point the section table at an unmapped address and clear counts.
    ehdr->e_shoff = 0x7ffffffff000ULL;
    ehdr->e_shnum = 0;
    ehdr->e_shstrndx = 0;
    if (mprotect((void *) page, (size_t) pagesize, PROT_READ) != 0) {
        fprintf(stderr, "mprotect restore failed: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: hidden_shdr_target /path/to/libtest.so\n");
        return 2;
    }
    void *handle = dlopen(argv[1], RTLD_NOW);
    if (!handle) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 3;
    }
    typedef bool (*libtest_fn)(int);
    libtest_fn libtest = (libtest_fn) dlsym(handle, "libtest");
    if (!libtest) {
        fprintf(stderr, "dlsym libtest failed: %s\n", dlerror());
        return 4;
    }
    void *base = so_load_base(argv[1]);
    if (poison_section_headers(base) != 0) {
        return 5;
    }
    printf("SHDR_POISONED base=%p e_shoff=unmapped\n", base);
    printf("READY\n");
    fflush(stdout);
    int n = 0;
    for (;;) {
        libtest(n++);
        usleep(50000);
    }
}
