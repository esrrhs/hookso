#include <string>
#include <list>
#include <vector>
#include <map>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <iostream>
#include <string>
#include <cstdlib>
#include <cstring>
#include <typeinfo>
#include <stdio.h>
#include <time.h>
#include <stdarg.h>
#include <assert.h>
#include <math.h>
#include <sys/time.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <unordered_map>
#include <fcntl.h>
#include <sstream>
#include <algorithm>
#include <vector>
#include <unordered_set>
#include <set>
#include <unistd.h>
#include <linux/limits.h>
#include <inttypes.h>
#include <cctype>
#include <stdexcept>
#include <elf.h>
#include <sys/uio.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <dirent.h>
#include <stddef.h>

#define PROCMAPS_LINE_MAX_LENGTH (PATH_MAX + 100)

#define __FILENAME__ (strrchr(__FILE__, '/') ? strrchr(__FILE__, '/') + 1 : __FILE__)

//#define DEBUG_LOG

#ifdef DEBUG_LOG
#define LOG(...) log(stdout, "[DEBUG]", __FILENAME__, __FUNCTION__, __LINE__, __VA_ARGS__)
#else
#define LOG(...)
#endif
int g_err_quiet = 0;
#define ERR(...) do { if (!g_err_quiet) log(stderr, "[ERROR]", __FILENAME__, __FUNCTION__, __LINE__, __VA_ARGS__); } while (0)

static bool linux_syscall_failed(uint64_t retval) {
    return retval >= (uint64_t) -4095ULL;
}

static bool rel32_out_of_range(uint64_t from_next_insn, uint64_t to) {
    int64_t diff = (int64_t) to - (int64_t) from_next_insn;
    return diff > (int64_t) INT32_MAX || diff < (int64_t) INT32_MIN;
}

// ET_EXEC (non-PIE) symbol values are linked virtual addresses.
// ET_DYN (PIE / .so) symbol values are relative to the maps load base.
static uint64_t runtime_sym_addr(uint64_t sobeginvalue, const Elf64_Ehdr &ehdr, uint64_t st_value) {
    if (ehdr.e_type == ET_EXEC) {
        return st_value;
    }
    return sobeginvalue + st_value;
}

void log(FILE *fd, const char *header, const char *file, const char *func, int pos, const char *fmt, ...) {
    time_t clock1;
    struct tm *tptr;
    va_list ap;

    clock1 = time(0);
    tptr = localtime(&clock1);

    struct timeval tv;
    gettimeofday(&tv, NULL);

    fprintf(fd, "%s[%d.%d.%d,%d:%d:%d,%llu]%s:%d,%s: ", header,
            tptr->tm_year + 1900, tptr->tm_mon + 1,
            tptr->tm_mday, tptr->tm_hour, tptr->tm_min,
            tptr->tm_sec, (long long) ((tv.tv_usec) / 1000) % 1000, file, pos, func);

    va_start(ap, fmt);
    vfprintf(fd, fmt, ap);
    fprintf(fd, "\n");
    va_end(ap);
}

int remote_process_vm_readv(int remote_pid, void *address, void *buffer, size_t len) {
    struct iovec local[1] = {};
    struct iovec remote[1] = {};
    ssize_t nread = 0;

    local[0].iov_len = len;
    local[0].iov_base = (void *) buffer;

    remote[0].iov_base = address;
    remote[0].iov_len = local[0].iov_len;

    nread = process_vm_readv(remote_pid, local, 1, remote, 1, 0);

    if (nread != (ssize_t) len) {
        if (nread < 0) {
            return errno;
        }
        return EIO;
    }

    return 0;
}

int remote_process_ptrace_read(int remote_pid, void *address, void *buffer, size_t len) {
    int errsv = 0;

    char file[PATH_MAX];
    sprintf(file, "/proc/%d/mem", remote_pid);
    int fd = open(file, O_RDONLY);
    if (fd < 0) {
        errsv = errno;
        return errsv;
    }

    ssize_t nread = pread(fd, buffer, len, (off_t) address);
    if (nread < 0) {
        errsv = errno;
        close(fd);
        return errsv;
    }
    if ((size_t) nread != len) {
        close(fd);
        return EIO;
    }

    int ret = close(fd);
    if (ret < 0) {
        errsv = errno;
        return errsv;
    }

    return 0;
}

int remote_process_ptrace_word_read(int remote_pid, void *address, void *buffer, size_t len) {
    char *dest = (char *) buffer;
    char *addr = (char *) address;
    while (len >= sizeof(long)) {
        errno = 0;
        long data = ptrace(PTRACE_PEEKTEXT, remote_pid, addr, 0);
        if (data == -1 && errno != 0) {
            return errno;
        }
        *(long *) dest = data;
        addr += sizeof(long);
        dest += sizeof(long);
        len -= sizeof(long);
    }
    if (len != 0) {
        long data = 0;
        char *src = (char *) &data;
        errno = 0;
        data = ptrace(PTRACE_PEEKTEXT, remote_pid, addr, 0);
        if (data == -1 && errno != 0) {
            return errno;
        }
        while (len--) {
            *(dest++) = *(src++);
        }
    }
    return 0;
}

int remote_process_read(int remote_pid, void *address, void *buffer, size_t len, bool silent = false) {
    int ret = 0;
    ret = remote_process_vm_readv(remote_pid, address, buffer, len);
    if (ret == 0) {
        return ret;
    }
    ret = remote_process_ptrace_read(remote_pid, address, buffer, len);
    if (ret == 0) {
        return ret;
    }
    ret = remote_process_ptrace_word_read(remote_pid, address, buffer, len);
    if (ret == 0) {
        return ret;
    }

    if (!silent) {
        ERR("remote_process_read fail %p %d %s", address, ret, strerror(ret));
    }
    return ret;
}

int remote_process_vm_writev(int remote_pid, void *address, void *buffer, size_t len) {
    struct iovec local[1] = {};
    struct iovec remote[1] = {};
    ssize_t nread = 0;

    local[0].iov_len = len;
    local[0].iov_base = (void *) buffer;

    remote[0].iov_base = address;
    remote[0].iov_len = local[0].iov_len;

    nread = process_vm_writev(remote_pid, local, 1, remote, 1, 0);

    if (nread != (ssize_t) len) {
        if (nread < 0) {
            return errno;
        }
        return EIO;
    }

    return 0;
}

int remote_process_ptrace_write(int remote_pid, void *address, void *buffer, size_t len) {
    int errsv = 0;

    char file[PATH_MAX];
    sprintf(file, "/proc/%d/mem", remote_pid);
    int fd = open(file, O_RDWR);
    if (fd < 0) {
        errsv = errno;
        return errsv;
    }

    ssize_t nwritten = pwrite(fd, buffer, len, (off_t) address);
    if (nwritten < 0) {
        errsv = errno;
        close(fd);
        return errsv;
    }
    if ((size_t) nwritten != len) {
        close(fd);
        return EIO;
    }

    int ret = close(fd);
    if (ret < 0) {
        errsv = errno;
        return errsv;
    }

    return 0;
}

int remote_process_ptrace_word_write(int remote_pid, void *address, void *buffer, size_t len) {
    const char *src = (const char *) buffer;
    char *addr = (char *) address;
    while (len >= sizeof(long)) {
        int ret = ptrace(PTRACE_POKETEXT, remote_pid, addr, *(long *) src);
        if (ret != 0) {
            return errno;
        }
        addr += sizeof(long);
        src += sizeof(long);
        len -= sizeof(long);
    }
    if (len != 0) {
        long data = ptrace(PTRACE_PEEKTEXT, remote_pid, addr, 0);
        char *dest = (char *) &data;
        if (data == -1 && errno != 0) {
            return errno;
        }
        while (len--) {
            *(dest++) = *(src++);
        }
        int ret = ptrace(PTRACE_POKETEXT, remote_pid, addr, data);
        if (ret != 0) {
            return errno;
        }
    }
    return 0;
}

int remote_process_write(int remote_pid, void *address, void *buffer, size_t len) {
    int ret = 0;
    ret = remote_process_vm_writev(remote_pid, address, buffer, len);
    if (ret == 0) {
        return ret;
    }
    ret = remote_process_ptrace_write(remote_pid, address, buffer, len);
    if (ret == 0) {
        return ret;
    }
    ret = remote_process_ptrace_word_write(remote_pid, address, buffer, len);
    if (ret == 0) {
        return ret;
    }
    ERR("remote_process_write fail %p %d %s", address, ret, strerror(ret));
    return ret;
}

template<typename T>
class arrayholder {
public:
    arrayholder(int n) {
        m_p = (T *) malloc(sizeof(T) * n);
        m_n = n;
    }

    ~arrayholder() {
        free(m_p);
    }

    T &operator[](int n) {
        return m_p[n];
    }

    T *operator&() {
        return m_p;
    }

    size_t size() {
        return m_n * sizeof(T);
    }

private:
    T *m_p;
    int m_n;
};


static uint64_t elf_load_bias(uint64_t maps_base, const Elf64_Phdr *phdrs, int phnum) {
    uint64_t min_vaddr = UINT64_MAX;
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_vaddr < min_vaddr) {
            min_vaddr = phdrs[i].p_vaddr;
        }
    }
    if (min_vaddr == UINT64_MAX) {
        return maps_base;
    }
    return maps_base - min_vaddr;
}

// DT_* pointer tags in a loaded image are usually already relocated.
// Unrelocated vaddrs are below the maps base for typical ET_DYN objects.
static uint64_t dyn_tag_ptr(uint64_t d_ptr, uint64_t bias, uint64_t maps_base) {
    if (d_ptr >= maps_base) {
        return d_ptr;
    }
    return bias + d_ptr;
}

static int gnu_hash_symbol_count(int pid, uint64_t addr, int &nsym) {
    uint32_t hdr[4];
    int ret = remote_process_read(pid, (void *) addr, hdr, sizeof(hdr));
    if (ret != 0) {
        return -1;
    }
    uint32_t nbuckets = hdr[0];
    uint32_t symoffset = hdr[1];
    uint32_t bloom_size = hdr[2];
    if (nbuckets > 0x1000000u || bloom_size > 0x1000000u) {
        ERR("invalid DT_GNU_HASH");
        return -1;
    }
    if (nbuckets == 0) {
        nsym = (int) symoffset;
        return 0;
    }
    uint64_t buckets_addr = addr + sizeof(hdr) + (uint64_t) bloom_size * 8;
    std::vector<uint32_t> buckets(nbuckets);
    ret = remote_process_read(pid, (void *) buckets_addr, buckets.data(), buckets.size() * sizeof(uint32_t));
    if (ret != 0) {
        return -1;
    }
    uint32_t max_idx = 0;
    bool any = false;
    for (uint32_t i = 0; i < nbuckets; ++i) {
        if (buckets[i] != 0 && (!any || buckets[i] > max_idx)) {
            max_idx = buckets[i];
            any = true;
        }
    }
    if (!any) {
        nsym = (int) symoffset;
        return 0;
    }
    if (max_idx < symoffset) {
        ERR("invalid DT_GNU_HASH chain index");
        return -1;
    }
    uint64_t chains_addr = buckets_addr + (uint64_t) nbuckets * 4;
    uint32_t idx = max_idx;
    const uint32_t hard_cap = symoffset + 10000000u;
    for (;;) {
        if (idx < symoffset || idx > hard_cap) {
            ERR("invalid DT_GNU_HASH chain");
            return -1;
        }
        uint32_t chain = 0;
        uint64_t entry_addr = chains_addr + (uint64_t) (idx - symoffset) * 4;
        ret = remote_process_read(pid, (void *) entry_addr, &chain, sizeof(chain));
        if (ret != 0) {
            return -1;
        }
        if (chain & 1) {
            if (idx + 1u > 10000000u) {
                ERR("invalid DT_GNU_HASH symbol count");
                return -1;
            }
            nsym = (int) idx + 1;
            return 0;
        }
        idx++;
    }
}

static int sysv_hash_symbol_count(int pid, uint64_t addr, int &nsym) {
    uint32_t hdr[2];
    int ret = remote_process_read(pid, (void *) addr, hdr, sizeof(hdr));
    if (ret != 0) {
        return -1;
    }
    uint32_t nchain = hdr[1];
    if (nchain == 0 || nchain > 10000000u) {
        ERR("invalid DT_HASH");
        return -1;
    }
    nsym = (int) nchain;
    return 0;
}

static int remote_read_cstring(int pid, uint64_t addr, std::string &out, size_t max_len = 1024) {
    out.clear();
    if (addr == 0) {
        return -1;
    }
    while (out.size() < max_len) {
        char ch = 0;
        int ret = remote_process_read(pid, (void *) (addr + out.size()), &ch, 1, true);
        if (ret != 0) {
            return out.empty() ? -1 : 0;
        }
        if (ch == 0) {
            return 0;
        }
        out.push_back(ch);
    }
    return 0;
}

static int collect_reloc_slots(int pid, uint64_t addr, uint64_t size, uint64_t ent,
                               int symfuncindex, bool plt_style, uint64_t bias,
                               const std::string &funcname, const std::string &soname,
                               void *&funcaddr, std::vector<void *> &funcaddr_plt) {
    if (addr == 0 || size == 0) {
        return 0;
    }
    if (ent != sizeof(Elf64_Rela) || (size % sizeof(Elf64_Rela)) != 0) {
        ERR("unsupported relocation entry size %lu %s", ent, soname.c_str());
        return -1;
    }
    size_t n = (size_t) (size / sizeof(Elf64_Rela));
    if (n > 10000000) {
        ERR("relocation table too large %s", soname.c_str());
        return -1;
    }
    std::vector<Elf64_Rela> rela(n);
    int ret = remote_process_read(pid, (void *) addr, rela.data(), n * sizeof(Elf64_Rela));
    if (ret != 0) {
        return -1;
    }
    for (size_t j = 0; j < n; ++j) {
        Elf64_Rela &r = rela[j];
        if ((int) ELF64_R_SYM(r.r_info) != symfuncindex) {
            continue;
        }
        if (!plt_style) {
            unsigned typ = ELF64_R_TYPE(r.r_info);
            if (typ != R_X86_64_64 && typ != R_X86_64_GLOB_DAT) {
                continue;
            }
        }
        void *func = 0;
        uint64_t slot = bias + r.r_offset;
        ret = remote_process_read(pid, (void *) slot, &func, sizeof(func));
        if (ret != 0) {
            return -1;
        }
        if (funcaddr == 0) {
            funcaddr = func;
        } else if (funcaddr != func) {
            ERR("diff func addr %s in .rela.plt .rela.dyn %s", funcname.c_str(), soname.c_str());
            return -1;
        }
        funcaddr_plt.push_back((void *) slot);
        if (plt_style) {
            break;
        }
    }
    return 0;
}

int find_so_func_addr_by_mem(int pid, const std::string &soname,
                             const std::string &funcname,
                             std::vector<void *> &funcaddr_plt, void *&funcaddr) {

    char maps_path[PATH_MAX];
    sprintf(maps_path, "/proc/%d/maps", pid);
    FILE *fd = fopen(maps_path, "r");
    if (!fd) {
        ERR("cannot open the memory maps, %s", strerror(errno));
        return -1;
    }

    std::string sobeginstr;
    char buf[PROCMAPS_LINE_MAX_LENGTH];
    while (!feof(fd)) {
        if (fgets(buf, PROCMAPS_LINE_MAX_LENGTH, fd) == NULL) {
            break;
        }

        std::vector<std::string> tmp;

        const char *sep = "\t \r\n";
        char *line = NULL;
        for (char *token = strtok_r(buf, sep, &line); token != NULL; token = strtok_r(NULL, sep, &line)) {
            tmp.push_back(token);
        }

        if (tmp.empty()) {
            continue;
        }

        std::string path = tmp[tmp.size() - 1];
        if (path == "(deleted)") {
            if (tmp.size() < 2) {
                continue;
            }
            path = tmp[tmp.size() - 2];
        }

        int pos = path.find_last_of("/");
        if (pos == -1) {
            continue;
        }
        std::string targetso = path.substr(pos + 1);
        targetso.erase(std::find_if(targetso.rbegin(), targetso.rend(), [](int ch) {
            return !std::isspace(ch);
        }).base(), targetso.end());
        if (targetso == soname) {
            sobeginstr = tmp[0];
            pos = sobeginstr.find_last_of("-");
            if (pos == -1) {
                fclose(fd);
                ERR("parse /proc/%d/maps %s fail", pid, soname.c_str());
                return -1;
            }
            sobeginstr = sobeginstr.substr(0, pos);
            break;
        }
    }

    fclose(fd);

    if (sobeginstr.empty()) {
        ERR("find /proc/%d/maps %s fail", pid, soname.c_str());
        return -1;
    }

    uint64_t sobeginvalue = std::strtoul(sobeginstr.c_str(), 0, 16);

    LOG("find target so, begin with 0x%s %lu", sobeginstr.c_str(), sobeginvalue);

    Elf64_Ehdr targetso;
    int ret = remote_process_read(pid, (void *) sobeginvalue, &targetso, sizeof(targetso));
    if (ret != 0) {
        return -1;
    }

    if (targetso.e_ident[EI_MAG0] != ELFMAG0 ||
        targetso.e_ident[EI_MAG1] != ELFMAG1 ||
        targetso.e_ident[EI_MAG2] != ELFMAG2 ||
        targetso.e_ident[EI_MAG3] != ELFMAG3) {
        ERR("not valid elf header /proc/%d/maps %lu ", pid, sobeginvalue);
        return -1;
    }

    LOG("read head ok %lu", sobeginvalue);
    LOG("program header offset %lu", targetso.e_phoff);
    LOG("program header num %d", targetso.e_phnum);
    LOG("program header size %d", targetso.e_phentsize);

    if (targetso.e_phentsize != sizeof(Elf64_Phdr) || targetso.e_phnum == 0 ||
        targetso.e_phnum == PN_XNUM) {
        ERR("invalid program headers /proc/%d/maps %s", pid, soname.c_str());
        return -1;
    }

    arrayholder<Elf64_Phdr> phdrs(targetso.e_phnum);
    int ret2 = remote_process_read(pid, (void *) (sobeginvalue + targetso.e_phoff), &phdrs, phdrs.size());
    if (ret2 != 0) {
        return -1;
    }
    ret = ret2;

    uint64_t bias = elf_load_bias(sobeginvalue, &phdrs[0], targetso.e_phnum);
    const Elf64_Phdr *dynph = 0;
    for (int i = 0; i < targetso.e_phnum; ++i) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dynph = &phdrs[i];
            break;
        }
    }
    if (!dynph || dynph->p_memsz < sizeof(Elf64_Dyn)) {
        ERR("not find PT_DYNAMIC %s", soname.c_str());
        return -1;
    }

    size_t ndyn = dynph->p_memsz / sizeof(Elf64_Dyn);
    if (ndyn == 0 || ndyn > 100000) {
        ERR("invalid PT_DYNAMIC size %s", soname.c_str());
        return -1;
    }

    arrayholder<Elf64_Dyn> dyns((int) ndyn);
    // p_vaddr is an unrelocated vaddr; always apply the load bias.
    uint64_t dynaddr = bias + dynph->p_vaddr;
    ret = remote_process_read(pid, (void *) dynaddr, &dyns, dyns.size());
    if (ret != 0) {
        return -1;
    }

    uint64_t dt_symtab = 0, dt_strtab = 0, dt_strsz = 0, dt_syment = sizeof(Elf64_Sym);
    uint64_t dt_jmprel = 0, dt_pltrelsz = 0, dt_pltrel = DT_RELA;
    uint64_t dt_rela = 0, dt_relasz = 0, dt_relaent = sizeof(Elf64_Rela);
    uint64_t dt_hash = 0, dt_gnu_hash = 0;

    for (size_t i = 0; i < ndyn; ++i) {
        Elf64_Dyn &d = dyns[(int) i];
        if (d.d_tag == DT_NULL) {
            break;
        } else if (d.d_tag == DT_SYMTAB) {
            dt_symtab = d.d_un.d_ptr;
        } else if (d.d_tag == DT_STRTAB) {
            dt_strtab = d.d_un.d_ptr;
        } else if (d.d_tag == DT_STRSZ) {
            dt_strsz = d.d_un.d_val;
        } else if (d.d_tag == DT_SYMENT) {
            dt_syment = d.d_un.d_val;
        } else if (d.d_tag == DT_JMPREL) {
            dt_jmprel = d.d_un.d_ptr;
        } else if (d.d_tag == DT_PLTRELSZ) {
            dt_pltrelsz = d.d_un.d_val;
        } else if (d.d_tag == DT_PLTREL) {
            dt_pltrel = d.d_un.d_val;
        } else if (d.d_tag == DT_RELA) {
            dt_rela = d.d_un.d_ptr;
        } else if (d.d_tag == DT_RELASZ) {
            dt_relasz = d.d_un.d_val;
        } else if (d.d_tag == DT_RELAENT) {
            dt_relaent = d.d_un.d_val;
        } else if (d.d_tag == DT_HASH) {
            dt_hash = d.d_un.d_ptr;
        } else if (d.d_tag == DT_GNU_HASH) {
            dt_gnu_hash = d.d_un.d_ptr;
        }
    }

    if (dt_symtab == 0 || dt_strtab == 0) {
        ERR("not find DT_SYMTAB/DT_STRTAB %s", soname.c_str());
        return -1;
    }
    if (dt_syment != sizeof(Elf64_Sym)) {
        ERR("unsupported DT_SYMENT %lu %s", dt_syment, soname.c_str());
        return -1;
    }

    dt_symtab = dyn_tag_ptr(dt_symtab, bias, sobeginvalue);
    dt_strtab = dyn_tag_ptr(dt_strtab, bias, sobeginvalue);
    if (dt_jmprel != 0) {
        dt_jmprel = dyn_tag_ptr(dt_jmprel, bias, sobeginvalue);
    }
    if (dt_rela != 0) {
        dt_rela = dyn_tag_ptr(dt_rela, bias, sobeginvalue);
    }
    if (dt_hash != 0) {
        dt_hash = dyn_tag_ptr(dt_hash, bias, sobeginvalue);
    }
    if (dt_gnu_hash != 0) {
        dt_gnu_hash = dyn_tag_ptr(dt_gnu_hash, bias, sobeginvalue);
    }

    int nsym = 0;
    if (dt_gnu_hash != 0) {
        ret = gnu_hash_symbol_count(pid, dt_gnu_hash, nsym);
        if (ret != 0) {
            return -1;
        }
    } else if (dt_hash != 0) {
        ret = sysv_hash_symbol_count(pid, dt_hash, nsym);
        if (ret != 0) {
            return -1;
        }
    } else {
        ERR("not find DT_GNU_HASH/DT_HASH %s", soname.c_str());
        return -1;
    }
    if (nsym <= 0 || nsym > 10000000) {
        ERR("invalid symbol count %d %s", nsym, soname.c_str());
        return -1;
    }
    if (dt_strsz == 0 || dt_strsz > 64 * 1024 * 1024) {
        ERR("invalid DT_STRSZ %s", soname.c_str());
        return -1;
    }

    arrayholder<Elf64_Sym> sym(nsym);
    ret = remote_process_read(pid, (void *) dt_symtab, &sym, sym.size());
    if (ret != 0) {
        return -1;
    }

    arrayholder<char> dynstr((int) dt_strsz);
    ret = remote_process_read(pid, (void *) dt_strtab, &dynstr, dynstr.size());
    if (ret != 0) {
        return -1;
    }

    int symfuncindex = -1;
    for (int j = 0; j < nsym; ++j) {
        Elf64_Sym &s = sym[j];
        if (s.st_name >= dt_strsz) {
            continue;
        }
        std::string name = &dynstr[(int) s.st_name];
        if (name == funcname && (ELF64_ST_TYPE(s.st_info) == STT_FUNC || ELF64_ST_TYPE(s.st_info) == STT_NOTYPE)) {
            symfuncindex = j;
            break;
        }
    }

    if (symfuncindex < 0) {
        ERR("not find %s in .dynsym %s", funcname.c_str(), soname.c_str());
        return -1;
    }

    Elf64_Sym &targetsym = sym[symfuncindex];
    if (targetsym.st_shndx != SHN_UNDEF && targetsym.st_shndx != SHN_COMMON && targetsym.st_value != 0) {
        void *func = (void *) (targetso.e_type == ET_EXEC ? targetsym.st_value : (bias + targetsym.st_value));
        LOG("target text func addr %p", func);
        funcaddr_plt.clear();
        funcaddr = func;
        return 0;
    }

    if (dt_jmprel != 0 && dt_pltrel != DT_RELA) {
        ERR("unsupported DT_PLTREL %lu %s", dt_pltrel, soname.c_str());
        return -1;
    }
    if (dt_jmprel == 0 && dt_rela == 0) {
        ERR("not find %s in .rela.plt or .rela.dyn %s", funcname.c_str(), soname.c_str());
        return -1;
    }

    funcaddr = 0;
    funcaddr_plt.clear();
    if (dt_jmprel != 0 && dt_pltrelsz != 0) {
        ret = collect_reloc_slots(pid, dt_jmprel, dt_pltrelsz, sizeof(Elf64_Rela),
                                  symfuncindex, true, bias, funcname, soname, funcaddr, funcaddr_plt);
        if (ret != 0) {
            return -1;
        }
    }
    if (dt_rela != 0 && dt_relasz != 0) {
        ret = collect_reloc_slots(pid, dt_rela, dt_relasz, dt_relaent,
                                  symfuncindex, false, bias, funcname, soname, funcaddr, funcaddr_plt);
        if (ret != 0) {
            return -1;
        }
    }
    if (funcaddr == 0 && funcaddr_plt.empty()) {
        ERR("not find %s in .rela.plt or .rela.dyn %s", funcname.c_str(), soname.c_str());
        return -1;
    }

    return 0;
}


int find_so_func_addr_by_file(int pid, const std::string &targetsopath,
                              const std::string &funcname,
                              std::vector<void *> &funcaddr_plt, void *&funcaddr, int sofd) {
    std::string soname = targetsopath;
    int pos = targetsopath.find_last_of("/");
    if (pos != -1) {
        soname = targetsopath.substr(pos + 1);
    }
    soname.erase(std::find_if(soname.rbegin(), soname.rend(), [](int ch) {
        return !std::isspace(ch);
    }).base(), soname.end());

    char maps_path[PATH_MAX];
    sprintf(maps_path, "/proc/%d/maps", pid);
    FILE *fd = fopen(maps_path, "r");
    if (!fd) {
        ERR("cannot open the memory maps, %s", strerror(errno));
        return -1;
    }

    std::string sobeginstr;
    char buf[PROCMAPS_LINE_MAX_LENGTH];
    while (!feof(fd)) {
        if (fgets(buf, PROCMAPS_LINE_MAX_LENGTH, fd) == NULL) {
            break;
        }

        std::vector<std::string> tmp;

        const char *sep = "\t \r\n";
        char *line = NULL;
        for (char *token = strtok_r(buf, sep, &line); token != NULL; token = strtok_r(NULL, sep, &line)) {
            tmp.push_back(token);
        }

        if (tmp.empty()) {
            continue;
        }

        std::string path = tmp[tmp.size() - 1];
        if (path == "(deleted)") {
            if (tmp.size() < 2) {
                continue;
            }
            path = tmp[tmp.size() - 2];
        }

        int pos = path.find_last_of("/");
        if (pos == -1) {
            continue;
        }
        std::string targetso = path.substr(pos + 1);
        targetso.erase(std::find_if(targetso.rbegin(), targetso.rend(), [](int ch) {
            return !std::isspace(ch);
        }).base(), targetso.end());
        if (targetso == soname) {
            sobeginstr = tmp[0];
            pos = sobeginstr.find_last_of("-");
            if (pos == -1) {
                fclose(fd);
                ERR("parse /proc/%d/maps %s fail", pid, soname.c_str());
                return -1;
            }
            sobeginstr = sobeginstr.substr(0, pos);
            break;
        }
    }

    fclose(fd);

    if (sobeginstr.empty()) {
        ERR("find /proc/%d/maps %s fail", pid, soname.c_str());
        return -1;
    }

    uint64_t sobeginvalue = std::strtoul(sobeginstr.c_str(), 0, 16);

    LOG("find target so, begin with 0x%s %lu", sobeginstr.c_str(), sobeginvalue);

    Elf64_Ehdr targetso;
    int ret = remote_process_read(pid, (void *) sobeginvalue, &targetso, sizeof(targetso));
    if (ret != 0) {
        return -1;
    }

    if (targetso.e_ident[EI_MAG0] != ELFMAG0 ||
        targetso.e_ident[EI_MAG1] != ELFMAG1 ||
        targetso.e_ident[EI_MAG2] != ELFMAG2 ||
        targetso.e_ident[EI_MAG3] != ELFMAG3) {
        ERR("not valid elf header /proc/%d/maps %lu ", pid, sobeginvalue);
        return -1;
    }

    LOG("read head ok %lu", sobeginvalue);
    LOG("section offset %lu", targetso.e_shoff);
    LOG("section num %d", targetso.e_shnum);
    LOG("section size %d", targetso.e_shentsize);
    LOG("section header string table index %d", targetso.e_shstrndx);

    struct stat st;
    ret = fstat(sofd, &st);
    if (ret < 0) {
        ERR("fstat fail /proc/%d/maps %s", pid, targetsopath.c_str());
        return -1;
    }

    int sofilelen = st.st_size;
    LOG("so file len %s %d", targetsopath.c_str(), sofilelen);

    char *sofileaddr = (char *) mmap(NULL, sofilelen, PROT_READ, MAP_PRIVATE, sofd, 0);
    if (sofileaddr == MAP_FAILED) {
        ERR("mmap fail /proc/%d/maps %s", pid, targetsopath.c_str());
        return -1;
    }

    if (memcmp(sofileaddr, &targetso, sizeof(targetso)) != 0) {
        munmap(sofileaddr, sofilelen);
        ERR("mmap diff /proc/%d/maps %s", pid, targetsopath.c_str());
        return -1;
    }

    arrayholder<Elf64_Shdr> setions(targetso.e_shnum);
    memcpy(&setions, sofileaddr + targetso.e_shoff, setions.size());

    Elf64_Shdr &shsection = setions[targetso.e_shstrndx];
    LOG("section header string table offset %ld", shsection.sh_offset);
    LOG("section header string table size %ld", shsection.sh_size);

    arrayholder<char> shsectionname(shsection.sh_size);
    memcpy(&shsectionname, sofileaddr + shsection.sh_offset, shsectionname.size());

    int pltindex = -1;
    int dynsymindex = -1;
    int dynstrindex = -1;
    int relapltindex = -1;
    int reladynindex = -1;
    for (int i = 0; i < targetso.e_shnum; ++i) {
        Elf64_Shdr &s = setions[i];
        std::string name = &shsectionname[s.sh_name];
        if (name == ".plt") {
            pltindex = i;
        }
        if (name == ".dynsym") {
            dynsymindex = i;
        }
        if (name == ".dynstr") {
            dynstrindex = i;
        }
        if (name == ".rela.plt") {
            relapltindex = i;
        }
        if (name == ".rela.dyn") {
            reladynindex = i;
        }
    }

    if (dynsymindex < 0) {
        munmap(sofileaddr, sofilelen);
        ERR("not find .dynsym %s", soname.c_str());
        return -1;
    }
    if (dynstrindex < 0) {
        munmap(sofileaddr, sofilelen);
        ERR("not find .dynstr %s", soname.c_str());
        return -1;
    }

    if (pltindex >= 0) {
        Elf64_Shdr &pltsection = setions[pltindex];
        (void) pltsection;
        LOG("plt index %d", pltindex);
        LOG("plt section offset %ld", pltsection.sh_offset);
        LOG("plt section size %ld", pltsection.sh_size);
    }

    Elf64_Shdr &dynsymsection = setions[dynsymindex];
    LOG("dynsym index %d", dynsymindex);
    LOG("dynsym section offset %ld", dynsymsection.sh_offset);
    LOG("dynsym section size %ld", dynsymsection.sh_size / sizeof(Elf64_Sym));

    arrayholder<Elf64_Sym> sym(dynsymsection.sh_size / sizeof(Elf64_Sym));
    memcpy(&sym, sofileaddr + dynsymsection.sh_offset, sym.size());

    Elf64_Shdr &dynstrsection = setions[dynstrindex];
    LOG("dynstr index %d", dynstrindex);
    LOG("dynstr section offset %ld", dynstrsection.sh_offset);
    LOG("dynstr section size %ld", dynstrsection.sh_size);

    arrayholder<char> dynstr(dynstrsection.sh_size);
    memcpy(&dynstr, sofileaddr + dynstrsection.sh_offset, dynstr.size());

    int symfuncindex = -1;
    for (int j = 0; j < (int) (dynsymsection.sh_size / sizeof(Elf64_Sym)); ++j) {
        Elf64_Sym &s = sym[j];
        std::string name = &dynstr[s.st_name];
        if (name == funcname && (ELF64_ST_TYPE(s.st_info) == STT_FUNC || ELF64_ST_TYPE(s.st_info) == STT_NOTYPE)) {
            symfuncindex = j;
            break;
        }
    }

    if (symfuncindex < 0) {
        munmap(sofileaddr, sofilelen);
        ERR("not find %s in .dynsym %s", funcname.c_str(), soname.c_str());
        return -1;
    }

    Elf64_Sym &targetsym = sym[symfuncindex];
    // Defined symbols are resolved from st_value; reloc sections are optional.
    if (targetsym.st_shndx != SHN_UNDEF && targetsym.st_shndx != SHN_COMMON && targetsym.st_value != 0) {
        munmap(sofileaddr, sofilelen);
        void *func = (void *) runtime_sym_addr(sobeginvalue, targetso, targetsym.st_value);
        LOG("target text func addr %p", func);
        funcaddr_plt.clear();
        funcaddr = func;
        return 0;
    }

    if (relapltindex < 0 && reladynindex < 0) {
        munmap(sofileaddr, sofilelen);
        ERR("not find %s in .rela.plt or .rela.dyn %s", funcname.c_str(), soname.c_str());
        return -1;
    }

    int relafuncindex = -1;
    std::vector<Elf64_Rela> rela;
    if (relapltindex >= 0) {
        Elf64_Shdr &relapltsection = setions[relapltindex];
        LOG("relaplt index %d", relapltindex);
        LOG("relaplt section offset %ld", relapltsection.sh_offset);
        LOG("relaplt section size %ld", relapltsection.sh_size / sizeof(Elf64_Rela));
        size_t nrela = (size_t) (relapltsection.sh_size / sizeof(Elf64_Rela));
        rela.resize(nrela);
        if (nrela != 0) {
            memcpy(rela.data(), sofileaddr + relapltsection.sh_offset, nrela * sizeof(Elf64_Rela));
        }
        for (int j = 0; j < (int) nrela; ++j) {
            Elf64_Rela &r = rela[j];
            if ((int) ELF64_R_SYM(r.r_info) == symfuncindex) {
                relafuncindex = j;
                break;
            }
        }
    }

    std::vector<Elf64_Rela> reladyn;
    std::vector<int> reladynfuncindexs;
    if (reladynindex >= 0) {
        Elf64_Shdr &reladynsection = setions[reladynindex];
        LOG("reladyn index %d", reladynindex);
        LOG("reladyn section offset %ld", reladynsection.sh_offset);
        LOG("reladyn section size %ld", reladynsection.sh_size / sizeof(Elf64_Rela));
        size_t nreladyn = (size_t) (reladynsection.sh_size / sizeof(Elf64_Rela));
        reladyn.resize(nreladyn);
        if (nreladyn != 0) {
            memcpy(reladyn.data(), sofileaddr + reladynsection.sh_offset, nreladyn * sizeof(Elf64_Rela));
        }
        for (int j = 0; j < (int) nreladyn; ++j) {
            Elf64_Rela &r = reladyn[j];
            if ((int) ELF64_R_SYM(r.r_info) == symfuncindex &&
                (ELF64_R_TYPE(r.r_info) == R_X86_64_64 || ELF64_R_TYPE(r.r_info) == R_X86_64_GLOB_DAT)) {
                reladynfuncindexs.push_back(j);
            }
        }
    }

    if (relafuncindex < 0 && reladynfuncindexs.size() <= 0) {
        munmap(sofileaddr, sofilelen);
        ERR("not find %s in .rela.plt or .rela.dyn %s", funcname.c_str(), soname.c_str());
        return -1;
    }

    if (relafuncindex >= 0) {
        Elf64_Rela &relafunc = rela[relafuncindex];
        LOG("target rela index %d", relafuncindex);
        LOG("target rela addr %ld", relafunc.r_offset);

        void *func;
        ret = remote_process_read(pid, (void *) (sobeginvalue + relafunc.r_offset), &func, sizeof(func));
        if (ret != 0) {
            munmap(sofileaddr, sofilelen);
            return -1;
        }

        LOG("target got.plt func old addr %p", func);

        funcaddr_plt.push_back((void *) (sobeginvalue + relafunc.r_offset));
        funcaddr = func;
    }

    if (reladynfuncindexs.size() > 0) {
        for (int i = 0; i < (int) reladynfuncindexs.size(); ++i) {
            Elf64_Rela &relafunc = reladyn[reladynfuncindexs[i]];
            LOG("target rela index %d", relafuncindex);
            LOG("target rela addr %ld", relafunc.r_offset);

            void *func;
            ret = remote_process_read(pid, (void *) (sobeginvalue + relafunc.r_offset), &func, sizeof(func));
            if (ret != 0) {
                munmap(sofileaddr, sofilelen);
                return -1;
            }

            if (funcaddr == 0) {
                funcaddr = func;
            } else {
                if (funcaddr != func) {
                    munmap(sofileaddr, sofilelen);
                    ERR("diff func addr %s in .rela.plt .rela.dyn %s", funcname.c_str(), soname.c_str());
                    return -1;
                }
            }

            funcaddr_plt.push_back((void *) (sobeginvalue + relafunc.r_offset));
        }
    }

    munmap(sofileaddr, sofilelen);

    return 0;
}

int find_so_func_addr(int pid, const std::string &so,
                      const std::string &funcname,
                      std::vector<void *> &funcaddr_plt, void *&funcaddr) {

    int sofd = open(so.c_str(), O_RDONLY);
    if (sofd == -1) {
        return find_so_func_addr_by_mem(pid, so, funcname, funcaddr_plt, funcaddr);
    }
    int ret = find_so_func_addr_by_file(pid, so, funcname, funcaddr_plt, funcaddr, sofd);
    close(sofd);
    return ret;
}

bool ends_with(const std::string &str, const std::string &suffix) {
    return str.size() >= suffix.size() && 0 == str.compare(str.size() - suffix.size(), suffix.size(), suffix);
}

bool starts_with(const std::string &str, const std::string &prefix) {
    return str.size() >= prefix.size() && 0 == str.compare(0, prefix.size(), prefix);
}

bool is_libc_soname(const std::string &targetso) {
    if (targetso == "libc.so.6" || targetso == "libc.so") {
        return true;
    }
    if (starts_with(targetso, "libc.so.")) {
        return true;
    }
    return starts_with(targetso, "libc-") && ends_with(targetso, ".so");
}

bool is_libdl_soname(const std::string &targetso) {
    if (targetso == "libdl.so.2" || targetso == "libdl.so") {
        return true;
    }
    if (starts_with(targetso, "libdl.so.")) {
        return true;
    }
    return starts_with(targetso, "libdl-") && ends_with(targetso, ".so");
}

int find_mapped_so(int pid, bool (*match)(const std::string &), const char *what,
                   std::string &name, void *&psostart) {

    char maps_path[PATH_MAX];
    sprintf(maps_path, "/proc/%d/maps", pid);
    FILE *fd = fopen(maps_path, "r");
    if (!fd) {
        ERR("cannot open the memory maps, %s", strerror(errno));
        return -1;
    }

    name = "";
    std::string sobeginstr;

    char buf[PROCMAPS_LINE_MAX_LENGTH];
    while (!feof(fd)) {
        if (fgets(buf, PROCMAPS_LINE_MAX_LENGTH, fd) == NULL) {
            break;
        }

        std::vector<std::string> tmp;

        const char *sep = "\t \r\n";
        char *line = NULL;
        for (char *token = strtok_r(buf, sep, &line); token != NULL; token = strtok_r(NULL, sep, &line)) {
            tmp.push_back(token);
        }

        if (tmp.empty()) {
            continue;
        }

        std::string path = tmp[tmp.size() - 1];
        if (path == "(deleted)") {
            if (tmp.size() < 2) {
                continue;
            }
            path = tmp[tmp.size() - 2];
        }

        int pos = path.find_last_of("/");
        if (pos == -1) {
            continue;
        }
        std::string targetso = path.substr(pos + 1);
        targetso.erase(std::find_if(targetso.rbegin(), targetso.rend(), [](int ch) {
            return !std::isspace((unsigned char) ch);
        }).base(), targetso.end());

        if (match(targetso)) {
            name = path;
            sobeginstr = tmp[0];
            pos = sobeginstr.find_last_of("-");
            if (pos == -1) {
                ERR("parse /proc/%d/maps fail", pid);
                fclose(fd);
                return -1;
            }
            sobeginstr = sobeginstr.substr(0, pos);
            break;
        }
    }

    fclose(fd);

    if (name.empty()) {
        ERR("not find %s name in /proc/%d/maps", what, pid);
        return -1;
    }

    uint64_t sobeginvalue = std::strtoul(sobeginstr.c_str(), 0, 16);
    psostart = (void *) sobeginvalue;

    return 0;
}

int find_libc_name(int pid, std::string &name, void *&psostart) {
    return find_mapped_so(pid, is_libc_soname, "libc", name, psostart);
}

int find_libdl_name(int pid, std::string &name, void *&psostart) {
    return find_mapped_so(pid, is_libdl_soname, "libdl", name, psostart);
}

static bool maps_perms_exec(const std::string &perms) {
    return perms.size() >= 3 && perms[2] == 'x';
}

int find_call_trampoline(int pid, const std::string &libcpath, void *libc_base, char *&out_addr) {
    char maps_path[PATH_MAX];
    sprintf(maps_path, "/proc/%d/maps", pid);
    FILE *fd = fopen(maps_path, "r");
    if (!fd) {
        ERR("cannot open the memory maps, %s", strerror(errno));
        return -1;
    }

    std::string libc_base_name = libcpath;
    int slash = libcpath.find_last_of("/");
    if (slash != -1) {
        libc_base_name = libcpath.substr(slash + 1);
    }

    uint64_t vdso_rx = 0;
    uint64_t libc_rx_hdr = 0;
    uint64_t libc_rx_text = 0;

    char buf[PROCMAPS_LINE_MAX_LENGTH];
    while (!feof(fd)) {
        if (fgets(buf, PROCMAPS_LINE_MAX_LENGTH, fd) == NULL) {
            break;
        }

        std::vector<std::string> tmp;
        const char *sep = "\t \r\n";
        char *line = NULL;
        for (char *token = strtok_r(buf, sep, &line); token != NULL; token = strtok_r(NULL, sep, &line)) {
            tmp.push_back(token);
        }
        if (tmp.size() < 2) {
            continue;
        }

        std::string range = tmp[0];
        std::string perms = tmp[1];
        if (!maps_perms_exec(perms)) {
            continue;
        }

        int pos = range.find_last_of("-");
        if (pos == -1) {
            continue;
        }
        uint64_t start = std::strtoul(range.substr(0, pos).c_str(), 0, 16);

        std::string path = tmp[tmp.size() - 1];
        if (path == "(deleted)" && tmp.size() >= 2) {
            path = tmp[tmp.size() - 2];
        }

        if (path == "[vdso]" && vdso_rx == 0) {
            vdso_rx = start;
            continue;
        }

        int slashpos = path.find_last_of("/");
        std::string soname = (slashpos == -1) ? path : path.substr(slashpos + 1);
        if (soname == libc_base_name || is_libc_soname(soname)) {
            if (start == (uint64_t) libc_base && libc_rx_hdr == 0) {
                libc_rx_hdr = start;
            } else if (libc_rx_text == 0) {
                libc_rx_text = start;
            }
        }
    }
    fclose(fd);

    // Prefer [vdso]+8 (ELF ident padding on an RX page). Modern libc maps the
    // ELF header as r--p, so libc_base+8 is not executable and SIGSEGVs.
    if (vdso_rx != 0) {
        out_addr = (char *) (vdso_rx + 8);
        return 0;
    }
    if (libc_rx_hdr != 0) {
        out_addr = (char *) (libc_rx_hdr + 8);
        return 0;
    }
    if (libc_rx_text != 0) {
        out_addr = (char *) libc_rx_text;
        return 0;
    }

    ERR("not find executable trampoline in /proc/%d/maps", pid);
    return -1;
}

int get_mem_mapping(int pid, std::vector<std::pair<uint64_t, uint64_t>> &mapping) {

    mapping.clear();

    char maps_path[PATH_MAX];
    sprintf(maps_path, "/proc/%d/maps", pid);
    FILE *fd = fopen(maps_path, "r");
    if (!fd) {
        ERR("cannot open the memory maps, %s", strerror(errno));
        return -1;
    }

    char buf[PROCMAPS_LINE_MAX_LENGTH];
    while (!feof(fd)) {
        if (fgets(buf, PROCMAPS_LINE_MAX_LENGTH, fd) == NULL) {
            break;
        }

        std::vector<std::string> tmp;

        const char *sep = "\t \r\n";
        char *line = NULL;
        for (char *token = strtok_r(buf, sep, &line); token != NULL; token = strtok_r(NULL, sep, &line)) {
            tmp.push_back(token);
        }

        if (tmp.empty()) {
            continue;
        }

        std::string range = tmp[0];
        int pos = range.find_last_of("-");
        if (pos == -1) {
            continue;
        }

        std::string beginstr = range.substr(0, pos);
        std::string endstr = range.substr(pos + 1);

        uint64_t begin = (uint64_t) std::strtoul(beginstr.c_str(), 0, 16);
        uint64_t end = (uint64_t) std::strtoul(endstr.c_str(), 0, 16);
        mapping.push_back(std::make_pair(begin, end));
    }

    fclose(fd);

    return 0;
}

std::string glibcname = "";
char *gpcalladdr = 0;
uint64_t gbackupcode = 0;
char *gpcallstack = 0;
const int callstack_len = 8 * 1024 * 1024;
std::map<uint64_t, int> gallocmem;

const int syscall_sys_mmap = 9;
const int syscall_sys_mprotect = 10;
const int syscall_sys_munmap = 11;

// ptrace is per-thread. Do not freeze lock owners and then dlopen: currently
// require a target that is and remains single-threaded throughout injection.
static int target_thread_count(int pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", pid);
    DIR *d = opendir(path);
    if (!d) {
        return -1;
    }
    int n = 0;
    while (dirent *e = readdir(d)) {
        if (isdigit((unsigned char) e->d_name[0])) {
            ++n;
        }
    }
    closedir(d);
    return n;
}

static bool target_single_thread(int pid) {
    int n = target_thread_count(pid);
    if (n != 1) {
        ERR("unsupported multithreaded target (%d threads); use a cooperative safe point", n);
    }
    return n == 1;
}
static volatile sig_atomic_t gcancel = 0;
static bool gattached = false, gstopped = false, gremote_failed = false;
static int gdetach_signal = 0;
static siginfo_t gdetach_info;
static void request_cancel(int sig) { gcancel = sig; }
static double monotime() {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static double wait_timeout() {
    const char *v = getenv("HOOKSO_TIMEOUT_MS");
    if (!v) return 10.0;
    char *end = NULL; long ms = strtol(v, &end, 10);
    return end != v && *end == 0 && ms > 0 && ms <= 3600000 ? ms / 1000.0 : 10.0;
}
// Interrupt obtains a recovery stop without delivering a business SIGSTOP.
static int wait_stop(int pid, int &status, double deadline) {
    bool interrupted = false;
    double recovery_deadline = 0;
    for (;;) {
        int r = waitpid(pid, &status, __WALL | WNOHANG);
        if (r == pid) {
            gstopped = WIFSTOPPED(status);
            if (!gstopped) { ERR("target exited during injection (status %#x)", status); gattached = false; }
            return gstopped && !interrupted ? 0 : -1;
        }
        if (r < 0 && errno != EINTR) { ERR("waitpid failed: %s", strerror(errno)); return -1; }
        if (!interrupted) {
            int nthreads = target_thread_count(pid);
            if (nthreads != 1) {
                ERR("unsupported multithreaded target (%d threads); use a cooperative safe point", nthreads);
                if (ptrace(PTRACE_INTERRUPT, pid, 0, 0) < 0) return -1;
                interrupted = true; recovery_deadline = monotime() + 2.0;
            } else if (monotime() >= deadline || gcancel) {
                ERR("%s waiting for target", gcancel ? "cancelled" : "timeout");
                if (ptrace(PTRACE_INTERRUPT, pid, 0, 0) < 0) return -1;
                interrupted = true; recovery_deadline = monotime() + 2.0;
            }
        }
        if (interrupted && monotime() >= recovery_deadline) {
            ERR("cannot stop target for recovery; cleanup incomplete"); return -1;
        }
        struct timespec pause = {0, 1000000}; nanosleep(&pause, NULL);
    }
}
static int continue_target(int pid, int sig = 0) {
    if (ptrace(PTRACE_CONT, pid, 0, sig) < 0) { ERR("PTRACE_CONT: %s", strerror(errno)); return -1; }
    gstopped = false;
    return 0;
}
static bool breakpoint_stop(int pid, int status, uint64_t rip, int code) {
    if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGTRAP || (status >> 16)) return false;
    siginfo_t si; struct user_regs_struct regs;
    return ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 &&
           (si.si_code == code || (code == TRAP_BRKPT && si.si_code == SI_KERNEL)) &&
           ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && regs.rip == rip;
}
static void preserve_stop_signal(int pid, int status) {
    if (WIFSTOPPED(status) && !(status >> 16)) {
        siginfo_t si;
        if (ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0) {
            gdetach_signal = WSTOPSIG(status); gdetach_info = si;
        }
    }
}
static int remote_invoke(int pid, uint64_t &retval, bool syscall_call, uint64_t address,
                         uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    retval = (uint64_t)-1;
    if (syscall_call && (address == 56 || address == 57 || address == 58 || address == 59 ||
                         address == 322 || address == 435)) {
        ERR("fork/clone/exec syscalls cannot safely run on the injection trampoline"); return -1;
    }
    if (gremote_failed || !gstopped || !target_single_thread(pid)) return -1;
    struct user_regs_struct saved, regs;
    uint64_t mask = 0;
    std::vector<unsigned char> xstate(65536);
    struct iovec xio = {xstate.data(), xstate.size()};
    // NT_X86_XSTATE covers x87/SSE/AVX and enabled extended features.
    if (ptrace(PTRACE_GETREGS, pid, 0, &saved) < 0 ||
        ptrace(PTRACE_GETREGSET, pid, (void *)0x202, &xio) < 0 ||
        ptrace(PTRACE_GETSIGMASK, pid, sizeof(mask), &mask) < 0) {
        ERR("cannot save complete remote context: %s", strerror(errno)); return -1;
    }
    uint64_t blocked = ~(uint64_t)0;
    // Do not block synchronous fault signals: force_sig() can reset a blocked
    // signal's disposition to SIG_DFL. ptrace intercepts these before handlers
    // run; unexpected stops abort, with external signals delivered on detach.
    const int unblocked[] = {SIGKILL, SIGSTOP, SIGTRAP, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGSYS};
    for (int sig : unblocked) blocked &= ~(1ULL << (sig-1));
    if (ptrace(PTRACE_SETSIGMASK, pid, sizeof(blocked), &blocked) < 0) {
        ERR("cannot block signals during remote execution: %s", strerror(errno)); return -1;
    }
    char code[8] = {char(syscall_call ? 0x0f : 0xff), char(syscall_call ? 0x05 : 0xd0), char(0xcc),
                    char(0x90), char(0x90), char(0x90), char(0x90), char(0x90)};
    regs = saved; regs.rip = (uint64_t)gpcalladdr;
    // Prevent a host syscall restart from overwriting the trampoline registers.
    // Restore original orig_rax/rax/rip as a unit afterwards.
    regs.orig_rax = (uint64_t)-1; regs.rax = address;
    regs.rdi = a1; regs.rsi = a2; regs.rdx = a3;
    if (syscall_call) regs.r10 = a4;
    else {
        regs.rcx = a4;
        regs.rbp = (uint64_t)(gpcallstack + callstack_len - 16);
        regs.rsp = (uint64_t)(gpcallstack + callstack_len - 32);
    }
    regs.r8 = a5; regs.r9 = a6;
    bool ok = remote_process_write(pid, gpcalladdr, code, sizeof(code)) == 0 &&
              ptrace(PTRACE_SETREGS, pid, 0, &regs) == 0 && continue_target(pid) == 0;
    int status = 0;
    if (ok) {
        ok = wait_stop(pid, status, monotime() + wait_timeout()) == 0 &&
             breakpoint_stop(pid, status, (uint64_t)gpcalladdr + 3, TRAP_BRKPT);
        if (!ok) {
            ERR("remote operation did not reach its completion breakpoint; restoring context (callee side effects cannot be rolled back)");
            // Retain external signals, but do not deliver an injection's own
            // synchronous fault as if it originated in the restored host code.
            if (gstopped && !(status >> 16)) {
                siginfo_t si;
                if (ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 &&
                    (si.si_code <= 0 || WSTOPSIG(status) == SIGSTOP)) preserve_stop_signal(pid, status);
            }
        } else if (ptrace(PTRACE_GETREGS, pid, 0, &regs) < 0) ok = false;
        else retval = regs.rax;
    }
    bool restored = gstopped;
    if (gstopped) {
        // Unblock only after memory, extended state and host registers are back.
        if (remote_process_write(pid, gpcalladdr, &gbackupcode, sizeof(gbackupcode)) < 0) restored = false;
        if (ptrace(PTRACE_SETREGSET, pid, (void *)0x202, &xio) < 0) restored = false;
        if (ptrace(PTRACE_SETREGS, pid, 0, &saved) < 0) restored = false;
        if (restored && ptrace(PTRACE_SETSIGMASK, pid, sizeof(mask), &mask) < 0) restored = false;
    }
    if (!restored) ERR("remote context recovery incomplete");
    if (!ok || !restored) { gremote_failed = true; return -1; }
    return 0;
}
int funccall_so(int pid, uint64_t &retval, void *funcaddr, uint64_t arg1 = 0, uint64_t arg2 = 0, uint64_t arg3 = 0,
                uint64_t arg4 = 0, uint64_t arg5 = 0, uint64_t arg6 = 0) {
    return remote_invoke(pid, retval, false, (uint64_t)funcaddr, arg1, arg2, arg3, arg4, arg5, arg6);
}
int syscall_so(int pid, uint64_t &retval, uint64_t syscallno, uint64_t arg1 = 0, uint64_t arg2 = 0,
               uint64_t arg3 = 0, uint64_t arg4 = 0, uint64_t arg5 = 0, uint64_t arg6 = 0) {
    return remote_invoke(pid, retval, true, syscallno, arg1, arg2, arg3, arg4, arg5, arg6);
}

#pragma pack(1)
struct GlobalMemHead {
    uint64_t magic;
    char magic_name[8];
    uint64_t curlen;
    uint64_t maxlen;
};
struct GlobalMemBody {
    char name[8];
    uint64_t key;
    uint64_t len;
    uint64_t value[0];
};
struct GlobalMem {
    GlobalMemHead head;
    GlobalMemBody body[1];
};
const uint64_t GLOBAL_MEM_HEAD_MAGIC = 0xdead0dad0dadbeef;
const char GLOBAL_MEM_HEAD_MAGIC_NAME[] = "hookso00";
#pragma pack(1)

int alloc_global_mem(int pid, const std::string &namestr, uint64_t key, int len, void *&targetaddr, int &targetlen) {
    char name[8];
    name[sizeof(name) - 1] = 0;
    strncpy(name, namestr.c_str(), sizeof(name) - 1);

    int pagesize = sysconf(_SC_PAGESIZE);

    if (sizeof(GlobalMemHead) + sizeof(GlobalMemBody) + (size_t) len > (size_t) pagesize) {
        ERR("alloc_global_mem fail len %d too big, pagesize is %d", len, pagesize);
        return -1;
    }

    std::vector<std::pair<uint64_t, uint64_t>> mapping;
    int ret = get_mem_mapping(pid, mapping);
    if (ret < 0) {
        return -1;
    }

    for (int i = 0; i < (int) mapping.size(); ++i) {
        if (mapping[i].first >= 0xFFFFFFFF || mapping[i].second >= 0xFFFFFFFF) {
            continue;
        }

        for (uint64_t mapping_start = mapping[i].first; mapping_start < mapping[i].second; mapping_start += pagesize) {

            GlobalMemHead head;
            ret = remote_process_read(pid, (void *) mapping_start, &head, sizeof(head));
            if (ret != 0) {
                continue;
            }

            if (head.magic != GLOBAL_MEM_HEAD_MAGIC ||
                memcmp(head.magic_name, GLOBAL_MEM_HEAD_MAGIC_NAME, sizeof(head.magic_name)) != 0) {
                LOG("get_mem_mapping diff head %llu %llu", mapping_start, mapping[i].second);
                continue;
            }

            void *p = malloc(pagesize);
            ret = remote_process_read(pid, (void *) mapping_start, p, pagesize);
            if (ret != 0) {
                free(p);
                return -1;
            }

            GlobalMem *gm = (GlobalMem *) p;
            for (int i = sizeof(gm->head); i < (int) gm->head.curlen && i < (int) gm->head.maxlen;) {
                GlobalMemBody *body = (GlobalMemBody *) ((uint64_t) gm + i);
                if (body->key == (uint64_t) key && memcmp(body->name, name, sizeof(body->name)) == 0) {
                    targetaddr = (void *) (mapping_start + i + sizeof(GlobalMemBody));
                    targetlen = body->len - sizeof(GlobalMemBody);
                    LOG("get_mem_mapping find old one %llu %d %p %d", mapping_start, i, targetaddr, targetlen);
                    free(p);
                    return 0;
                }
                i += body->len;
                LOG("get_mem_mapping find old diff %llu %llu %llu", body->key, gm->head.curlen, body->len);
            }

            free(p);
        }
    }

    LOG("get_mem_mapping not find old one, start alloc");

    for (int i = 0; i < (int) mapping.size(); ++i) {
        if (mapping[i].first >= 0xFFFFFFFF || mapping[i].second >= 0xFFFFFFFF) {
            continue;
        }

        for (uint64_t mapping_start = mapping[i].first; mapping_start < mapping[i].second; mapping_start += pagesize) {
            GlobalMemHead head;
            ret = remote_process_read(pid, (void *) mapping_start, &head, sizeof(head));
            if (ret != 0) {
                continue;
            }

            if (head.magic != GLOBAL_MEM_HEAD_MAGIC ||
                memcmp(head.magic_name, GLOBAL_MEM_HEAD_MAGIC_NAME, sizeof(head.magic_name)) != 0) {
                LOG("get_mem_mapping diff head %llu %llu", mapping_start, mapping[i].second);
                continue;
            }

            void *p = malloc(pagesize);
            ret = remote_process_read(pid, (void *) mapping_start, p, pagesize);
            if (ret != 0) {
                free(p);
                return -1;
            }

            GlobalMem *gm = (GlobalMem *) p;
            if (gm->head.curlen + len + sizeof(GlobalMemBody) > gm->head.maxlen) {
                free(p);
                LOG("get_mem_mapping full head %llu", mapping_start);
                continue;
            }

            GlobalMemBody *body = (GlobalMemBody *) ((uint64_t) gm + gm->head.curlen);
            memcpy(body->name, name, sizeof(body->name));
            body->key = key;
            body->len = len + sizeof(GlobalMemBody);

            ret = remote_process_write(pid, (void *) (mapping_start + gm->head.curlen), body, sizeof(GlobalMemBody));
            if (ret != 0) {
                free(p);
                return -1;
            }

            int targetpos = gm->head.curlen;
            gm->head.curlen += body->len;

            ret = remote_process_write(pid, (void *) (mapping_start), gm, sizeof(GlobalMemHead));
            if (ret != 0) {
                free(p);
                return -1;
            }

            targetaddr = (void *) (mapping_start + targetpos + sizeof(GlobalMemBody));
            targetlen = len;

            LOG("get_mem_mapping find new one %llu %p %d", mapping_start, targetaddr, targetlen);
            free(p);

            return 0;
        }
    }

    LOG("get_mem_mapping not alloc from old, start alloc new page");

    uint64_t find = (uint64_t) 0x00400000;
    for (int i = 0; i < (int) mapping.size(); ++i) {
        if (mapping[i].first >= 0xFFFFFFFF || mapping[i].second >= 0xFFFFFFFF) {
            continue;
        }
        if (mapping[i].second <= find) {
            continue;
        }
        if (find >= mapping[i].first && find < mapping[i].second) {
            find = mapping[i].second;
            continue;
        }
        break;
    }

    if (find == 0 || find >= 0xFFFFFFFFULL - (uint64_t) pagesize) {
        ERR("alloc_global_mem fail can no find page");
        return -1;
    }

    LOG("get_mem_mapping alloc new page at %p", (void *) find);

    uint64_t retval = 0;
    ret = syscall_so(pid, retval, syscall_sys_mmap, find, pagesize, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ret != 0) {
        return -1;
    }
    if (linux_syscall_failed(retval) || retval >= 0xFFFFFFFFULL) {
        if (!linux_syscall_failed(retval) && retval != 0) {
            uint64_t ignored = 0;
            syscall_so(pid, ignored, syscall_sys_munmap, retval, pagesize);
        }
        retval = 0;
        ret = syscall_so(pid, retval, syscall_sys_mmap, find, pagesize, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (ret != 0) {
            return -1;
        }
        if (linux_syscall_failed(retval) || retval >= 0xFFFFFFFFULL) {
            ERR("alloc_global_mem fail mmap low page");
            return -1;
        }
    }

    LOG("get_mem_mapping alloc new page return %p", (void *) retval);

    uint64_t mapping_start = retval;

    void *p = malloc(pagesize);

    GlobalMem *gm = (GlobalMem *) p;
    gm->head.magic = GLOBAL_MEM_HEAD_MAGIC;
    memcpy(gm->head.magic_name, GLOBAL_MEM_HEAD_MAGIC_NAME, sizeof(gm->head.magic_name));
    gm->head.curlen = sizeof(GlobalMemHead);
    gm->head.maxlen = pagesize;

    GlobalMemBody *body = (GlobalMemBody *) ((uint64_t) gm + sizeof(gm->head));
    memcpy(body->name, name, sizeof(body->name));
    body->key = key;
    body->len = len + sizeof(GlobalMemBody);

    ret = remote_process_write(pid, (void *) (mapping_start + gm->head.curlen), body, sizeof(GlobalMemBody));
    if (ret != 0) {
        free(p);
        return -1;
    }

    int targetpos = gm->head.curlen;
    gm->head.curlen += body->len;

    ret = remote_process_write(pid, (void *) (mapping_start), gm, sizeof(GlobalMemHead));
    if (ret != 0) {
        free(p);
        return -1;
    }

    targetaddr = (void *) (mapping_start + targetpos + sizeof(GlobalMemBody));
    targetlen = len;

    LOG("get_mem_mapping alloc new one %llu %p %d", mapping_start, targetaddr, targetlen);
    free(p);

    return 0;
}

int alloc_so_string_mem(int pid, const std::string &str, void *&targetaddr, int &targetlen) {

    int slen = str.length() + 1;
    int pagesize = sysconf(_SC_PAGESIZE);
    int len = ((slen + pagesize - 1) / pagesize) * pagesize;

    LOG("start syscall sys_mmap %d %d", str.length(), len);

    uint64_t retval = 0;
    int ret = syscall_so(pid, retval, syscall_sys_mmap, 0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ret != 0) {
        return -1;
    }
    if (linux_syscall_failed(retval)) {
        return -1;
    }

    gallocmem[retval] = len;

    ret = remote_process_write(pid, (void *) retval, (void *) str.c_str(), str.length());
    if (ret != 0) {
        return -1;
    }

    targetaddr = (void *) retval;
    targetlen = len;

    LOG("syscall sys_mmap ok %d %d %p", str.length(), len, targetaddr);

    return 0;
}

int free_so_string_mem(int pid, void *targetaddr, int targetlen, bool erasemap = true) {

    LOG("start syscall sys_munmap %p %d", targetaddr, targetlen);

    uint64_t retval = 0;
    int ret = syscall_so(pid, retval, syscall_sys_munmap, (uint64_t) targetaddr, (uint64_t) targetlen);
    if (ret != 0) {
        return -1;
    }
    if (linux_syscall_failed(retval)) {
        return -1;
    }

    if (erasemap) {
        gallocmem.erase((uint64_t) targetaddr);
    }

    LOG("syscall sys_munmap ok %p %d", targetaddr, targetlen);

    return 0;
}

int get_callstack_func(int pid, std::vector<uint64_t> &cs) {

    struct user_regs_struct oldregs;
    int ret = ptrace(PTRACE_GETREGS, pid, 0, &oldregs);
    if (ret < 0) {
        ERR("ptrace %d PTRACE_GETREGS fail", pid);
        return -1;
    }

    uint64_t ip = (uint64_t) oldregs.rip;
    uint64_t bp = (uint64_t) oldregs.rbp;

    cs.clear();
    cs.push_back(ip);
    LOG("get_callstack_func %p", (void *) ip);

    while (true) {

        void *caller_bp_pointer = (void *) (bp);
        uint64_t caller_bp = 0;
        ret = remote_process_read(pid, caller_bp_pointer, &caller_bp, sizeof(caller_bp), true);
        if (ret != 0 || caller_bp == 0) {
            break;
        }

        void *caller_func_pos = (void *) (bp + sizeof(uint64_t *));
        uint64_t caller_func = 0;
        ret = remote_process_read(pid, caller_func_pos, &caller_func, sizeof(caller_func), true);
        if (ret != 0 || caller_func == 0) {
            break;
        }

        bp = caller_bp;
        cs.push_back(caller_func);
        LOG("get_callstack_func %p", (void *) caller_func);
    }

    return 0;
}

int check_callstack_func_running(int pid, uint64_t modify_ip, int range, bool &running) {
    running = false;
    // Only RIP is trustworthy: frame-pointer walks miss or invent frames when
    // the target is built with -fomit-frame-pointer. The danger window is the
    // 8-byte patch itself; a function merely present deeper on the stack is safe.
    struct user_regs_struct regs;
    int ret = ptrace(PTRACE_GETREGS, pid, 0, &regs);
    if (ret < 0) {
        ERR("ptrace %d PTRACE_GETREGS fail", pid);
        return -1;
    }
    uint64_t ip = (uint64_t) regs.rip;
    if (range > 0 && ip >= modify_ip && ip < modify_ip + (uint64_t) range) {
        running = true;
    }
    return 0;
}

int find_dl_func(int pid, const char *legacy_name, const char *public_name, void *&funcaddr) {
    std::vector<void *> plt;
    funcaddr = 0;

    g_err_quiet = 1;
    int ret = find_so_func_addr(pid, glibcname, legacy_name, plt, funcaddr);
    if (ret == 0 && funcaddr != 0) {
        g_err_quiet = 0;
        LOG("libc %s func %s is %p", glibcname.c_str(), legacy_name, funcaddr);
        return 0;
    }

    plt.clear();
    funcaddr = 0;
    ret = find_so_func_addr(pid, glibcname, public_name, plt, funcaddr);
    g_err_quiet = 0;
    if (ret == 0 && funcaddr != 0) {
        LOG("libc %s func %s is %p", glibcname.c_str(), public_name, funcaddr);
        return 0;
    }

    std::string libdlname;
    void *libdlstart = 0;
    g_err_quiet = 1;
    ret = find_libdl_name(pid, libdlname, libdlstart);
    g_err_quiet = 0;
    if (ret == 0) {
        plt.clear();
        funcaddr = 0;
        ret = find_so_func_addr(pid, libdlname, public_name, plt, funcaddr);
        if (ret == 0 && funcaddr != 0) {
            LOG("libdl %s func %s is %p", libdlname.c_str(), public_name, funcaddr);
            return 0;
        }
    }

    ERR("not find %s/%s in libc/libdl", legacy_name, public_name);
    return -1;
}

int inject_so(int pid, const std::string &sopath, uint64_t &handle) {

    char abspath[PATH_MAX];
    if (realpath(sopath.c_str(), abspath) == NULL) {
        ERR("failed to get the full path of %s : %s", sopath.c_str(), strerror(errno));
        return -1;
    }
    LOG("start inject so %s", abspath);

    void *libc_dlopen_mode_funcaddr = 0;
    int ret = find_dl_func(pid, "__libc_dlopen_mode", "dlopen", libc_dlopen_mode_funcaddr);
    if (ret != 0) {
        return -1;
    }

    void *dlopen_straddr = 0;
    int dlopen_strlen = 0;
    ret = alloc_so_string_mem(pid, abspath, dlopen_straddr, dlopen_strlen);
    if (ret != 0) {
        return -1;
    }

    uint64_t retval = 0;
    ret = funccall_so(pid, retval, libc_dlopen_mode_funcaddr, (uint64_t) dlopen_straddr, RTLD_LAZY);
    if (ret != 0) {
        return -1;
    }
    if (retval == (uint64_t) (-1)) {
        return -1;
    }

    ret = free_so_string_mem(pid, dlopen_straddr, dlopen_strlen);
    if (ret != 0) {
        return -1;
    }

    LOG("inject so %s ok handle=%lu", abspath, retval);
    handle = retval;

    if (handle == 0) {
        void *dlerror_funcaddr = 0;
        if (find_dl_func(pid, "__libc_dlerror", "dlerror", dlerror_funcaddr) == 0) {
            uint64_t errptr = 0;
            std::string errmsg;
            if (funccall_so(pid, errptr, dlerror_funcaddr) == 0 &&
                errptr != 0 && errptr != (uint64_t) -1 &&
                remote_read_cstring(pid, errptr, errmsg) == 0 && !errmsg.empty()) {
                ERR("dlopen %s fail: %s", sopath.c_str(), errmsg.c_str());
            } else {
                ERR("dlopen %s fail: dlerror returned empty", sopath.c_str());
            }
        } else {
            ERR("dlopen %s fail: dlerror unavailable", sopath.c_str());
        }
        return -1;
    }

    return 0;
}

int usage() {
    printf("\n"
           "hookso: type pid params\n"
           "\n"
           "eg:\n"
           "\n"
           "show help (pid is not required): \n"
           "# ./hookso help \n"
           "\n"
           "print /proc/<pid>/maps: \n"
           "# ./hookso maps pid \n"
           "\n"
           "do syscall: \n"
           "# ./hookso syscall pid syscall-number i=int-param1 s=\"string-param2\" \n"
           "\n"
           "call .so function: \n"
           "# ./hookso call pid target-so target-func i=int-param1 s=\"string-param2\" \n"
           "\n"
           "dlopen .so: \n"
           "# ./hookso dlopen pid target-so-path \n"
           "\n"
           "dlclose .so: \n"
           "# ./hookso dlclose pid handle \n"
           "\n"
           "open .so and call function and close: \n"
           "# ./hookso dlcall pid target-so-path target-func i=int-param1 s=\"string-param2\" \n"
           "\n"
           "replace src.so old-function to target.so new-function: \n"
           "# ./hookso replace pid src-so src-func target-so-path target-func \n"
           "\n"
           "replace target-function-addr to target.so new-function: \n"
           "# ./hookso replacep pid func-addr target-so-path target-func \n"
           "\n"
           "set target.so target-function new value : \n"
           "# ./hookso setfunc pid target-so target-func value \n"
           "\n"
           "set target-function-addr new value : \n"
           "# ./hookso setfuncp pid func-addr value \n"
           "\n"
           "find target.so target-function : \n"
           "# ./hookso find pid target-so target-func \n"
           "\n"
           "get target.so target-function call argument: \n"
           "# ./hookso arg pid target-so target-func arg-index \n"
           "\n"
           "get target-function-addr call argument: \n"
           "# ./hookso argp pid func-addr arg-index \n"
           "\n"
           "before call target.so target-function, do syscall/call/dlcall/dlopen/dlclose with params: \n"
           "# ./hookso trigger pid target-so target-func syscall syscall-number @1 i=int-param2 s=\"string-param3\" \n"
           "# ./hookso trigger pid target-so target-func call trigger-target-so trigger-target-func @1 i=int-param2 s=\"string-param3\" \n"
           "# ./hookso trigger pid target-so target-func dlcall trigger-target-so trigger-target-func @1 i=int-param2 s=\"string-param3\" \n"
           "# ./hookso trigger pid target-so target-func dlopen target-so-path\n"
           "# ./hookso trigger pid target-so target-func dlclose handle\n"
           "\n"
           "before call target-function-addr, do syscall/call/dlcall/dlopen/dlclose with params: \n"
           "# ./hookso triggerp pid func-addr syscall syscall-number @1 i=int-param2 s=\"string-param3\" \n"
           "# ./hookso triggerp pid func-addr call trigger-target-so trigger-target-func @1 i=int-param2 s=\"string-param3\" \n"
           "# ./hookso triggerp pid func-addr dlcall trigger-target-so trigger-target-func @1 i=int-param2 s=\"string-param3\" \n"
           "# ./hookso triggerp pid func-addr dlopen target-so-path\n"
           "# ./hookso triggerp pid func-addr dlclose handle\n"
           "\n"
    );
    return -1;
}

int parse_u64(const char *s, uint64_t &out) {
    if (!s || !*s) {
        ERR("parse number fail");
        return -1;
    }
    try {
        size_t idx = 0;
        out = std::stoull(s, &idx, 0);
        if (idx == 0) {
            ERR("parse number fail %s", s);
            return -1;
        }
        return 0;
    } catch (...) {
        ERR("parse number fail %s", s);
        return -1;
    }
}

int parse_arg_to_so(int pid, const std::string &arg, uint64_t &retval) {

    if (arg.size() < 3 || arg[1] != '=') {
        ERR("parse arg fail %s", arg.c_str());
        return -1;
    }

    // i=1234
    if (arg[0] == 'i') {
        return parse_u64(arg.c_str() + 2, retval);
    }

    // s=a b c d
    if (arg[0] == 's') {
        void *arg_straddr = 0;
        int arg_strlen = 0;
        int ret = alloc_so_string_mem(pid, arg.substr(2), arg_straddr, arg_strlen);
        if (ret != 0) {
            return -1;
        }
        retval = (uint64_t) arg_straddr;
        return 0;
    }

    ERR("parse arg fail %s", arg.c_str());
    return -1;
}

int close_so(int pid, uint64_t handle) {

    LOG("start close so %lu", handle);

    void *libc_dlclose_funcaddr = 0;
    int ret = find_dl_func(pid, "__libc_dlclose", "dlclose", libc_dlclose_funcaddr);
    if (ret != 0) {
        return -1;
    }

    uint64_t retval = 0;
    ret = funccall_so(pid, retval, libc_dlclose_funcaddr, handle);
    if (ret != 0) {
        return -1;
    }
    if (retval == (uint64_t) (-1)) {
        return -1;
    }

    LOG("close so %lu ok", handle);

    return 0;
}

int program_dlclose_impl(int pid, uint64_t handle) {
    int ret = close_so(pid, handle);
    if (ret != 0) {
        return -1;
    }

    printf("%lu\n", handle);

    return 0;
}

int program_dlclose(int argc, char **argv) {

    if (argc < 4) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string handlestr = argv[3];

    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", handlestr.c_str());

    LOG("start remove so file %s", handlestr.c_str());

    int pid = atoi(pidstr.c_str());
    uint64_t handle = 0;
    if (parse_u64(handlestr.c_str(), handle) != 0) {
        return -1;
    }

    return program_dlclose_impl(pid, handle);
}

int program_dlopen_impl(int pid, const std::string &targetso) {
    uint64_t handle = 0;
    int ret = inject_so(pid, targetso, handle);
    if (ret != 0) {
        return -1;
    }

    printf("%lu\n", handle);

    return 0;
}

int program_dlopen(int argc, char **argv) {

    if (argc < 4) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];

    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", targetso.c_str());

    LOG("start inject so file %s", targetso.c_str());

    int pid = atoi(pidstr.c_str());

    return program_dlopen_impl(pid, targetso);
}

int program_dlcall_impl(int pid, const std::string &targetso, const std::string &targetfunc, uint64_t arg[]) {

    LOG("start inject so file %s %s", targetso.c_str(), targetfunc.c_str());

    uint64_t handle = 0;
    int ret = inject_so(pid, targetso, handle);
    if (ret != 0) {
        return -1;
    }

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> target_funcaddr_plt;
    void *target_funcaddr = 0;
    ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), target_funcaddr_plt, target_funcaddr);
    if (ret != 0) {
        close_so(pid, handle);
        return -1;
    }

    LOG("start call so file %s %s", targetso.c_str(), targetfunc.c_str());

    uint64_t retval = 0;
    ret = funccall_so(pid, retval, target_funcaddr, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5]);
    if (ret != 0) {
        close_so(pid, handle);
        return -1;
    }
    if (retval == (uint64_t) (-1)) {
        close_so(pid, handle);
        return -1;
    }

    LOG("start close so file %s %s", targetso.c_str(), targetfunc.c_str());

    ret = close_so(pid, handle);
    if (ret != 0) {
        return -1;
    }

    printf("%" PRIu64 "\n", retval);

    return 0;
}

int program_dlcall(int argc, char **argv) {

    if (argc < 5) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];
    std::string targetfunc = argv[4];
    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());

    int pid = atoi(pidstr.c_str());

    uint64_t arg[6] = {0};
    if (argc - 5 > 6) {
        ERR("too many arguments, max 6");
        return -1;
    }
    for (int i = 5; i < argc; ++i) {
        std::string argstr = argv[i];
        int ret = parse_arg_to_so(pid, argstr, arg[i - 5]);
        if (ret != 0) {
            return -1;
        }
        LOG("parse %d arg %lu", i - 4, arg[i - 5]);
    }

    int ret = program_dlcall_impl(pid, targetso, targetfunc, arg);
    if (ret < 0) {
        return -1;
    }

    return 0;
}

int program_call_impl(int pid, const std::string &targetso, const std::string &targetfunc, uint64_t arg[]) {

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> target_funcaddr_plt;
    void *target_funcaddr = 0;
    int ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), target_funcaddr_plt, target_funcaddr);
    if (ret != 0) {
        return -1;
    }

    uint64_t retval = 0;
    ret = funccall_so(pid, retval, target_funcaddr, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5]);
    if (ret != 0) {
        return -1;
    }
    if (retval == (uint64_t) (-1)) {
        return -1;
    }

    printf("%" PRIu64 "\n", retval);

    return 0;
}

int program_call(int argc, char **argv) {

    if (argc < 5) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];
    std::string targetfunc = argv[4];
    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());

    int pid = atoi(pidstr.c_str());

    uint64_t arg[6] = {0};
    if (argc - 5 > 6) {
        ERR("too many arguments, max 6");
        return -1;
    }
    for (int i = 5; i < argc; ++i) {
        std::string argstr = argv[i];
        int ret = parse_arg_to_so(pid, argstr, arg[i - 5]);
        if (ret != 0) {
            return -1;
        }
        LOG("parse %d arg %lu", i - 4, arg[i - 5]);
    }

    int ret = program_call_impl(pid, targetso, targetfunc, arg);
    if (ret != 0) {
        return -1;
    }

    return 0;
}

int program_syscall_impl(int pid, int syscallno, uint64_t arg[]) {

    LOG("start syscall %d", syscallno);

    uint64_t retval = 0;
    int ret = syscall_so(pid, retval, syscallno, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5]);
    if (ret != 0) {
        return -1;
    }
    if (linux_syscall_failed(retval)) {
        return -1;
    }

    printf("%" PRIu64 "\n", retval);

    return 0;
}

int program_syscall(int argc, char **argv) {

    if (argc < 4) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string syscallnostr = argv[3];
    LOG("pid=%s", pidstr.c_str());
    LOG("syscall no=%s", syscallnostr.c_str());

    int pid = atoi(pidstr.c_str());

    uint64_t arg[6] = {0};
    if (argc - 4 > 6) {
        ERR("too many arguments, max 6");
        return -1;
    }
    for (int i = 4; i < argc; ++i) {
        std::string argstr = argv[i];
        int ret = parse_arg_to_so(pid, argstr, arg[i - 4]);
        if (ret != 0) {
            return -1;
        }
        LOG("parse %d arg %lu", i - 3, arg[i - 4]);
    }

    int syscallno = atoi(syscallnostr.c_str());

    int ret = program_syscall_impl(pid, syscallno, arg);
    if (ret != 0) {
        return -1;
    }

    return 0;
}

int program_find(int argc, char **argv) {

    if (argc < 5) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];
    std::string targetfunc = argv[4];

    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());

    int pid = atoi(pidstr.c_str());

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> old_funcaddr_plt;
    void *old_funcaddr = 0;
    int ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), old_funcaddr_plt, old_funcaddr);
    if (ret != 0) {
        return -1;
    }

    LOG("old %s %s=%p offset=%d", targetso.c_str(), targetfunc.c_str(), old_funcaddr, old_funcaddr_plt.size());

    printf("%p\t%lu\n", old_funcaddr, (uint64_t) old_funcaddr);

    return 0;
}

int program_setfunc(int argc, char **argv) {

    if (argc < 6) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];
    std::string targetfunc = argv[4];
    std::string valuestr = argv[5];

    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());
    LOG("valuestr=%s", valuestr.c_str());

    int pid = atoi(pidstr.c_str());
    uint64_t value = 0;
    if (parse_u64(valuestr.c_str(), value) != 0) {
        return -1;
    }

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> old_funcaddr_plt;
    void *old_funcaddr = 0;
    int ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), old_funcaddr_plt, old_funcaddr);
    if (ret != 0) {
        return -1;
    }

    LOG("old %s %s=%p offset=%d", targetso.c_str(), targetfunc.c_str(), old_funcaddr, old_funcaddr_plt.size());

    if (old_funcaddr_plt.size() == 0) {
        // func in .so
        uint64_t backup = 0;
        ret = remote_process_read(pid, old_funcaddr, &backup, sizeof(backup));
        if (ret != 0) {
            return -1;
        }

        ret = remote_process_write(pid, old_funcaddr, &value, sizeof(value));
        if (ret != 0) {
            return -1;
        }

        LOG("set text func %s %s ok from %p to %lu", targetso.c_str(), targetfunc.c_str(), old_funcaddr, value);
        printf("%lu\n", backup);
    } else {
        // func out .so
        for (int i = 0; i < (int) old_funcaddr_plt.size(); ++i) {
            void *new_funcaddr = (void *) value;
            ret = remote_process_write(pid, old_funcaddr_plt[i], &new_funcaddr, sizeof(new_funcaddr));
            if (ret != 0) {
                return -1;
            }
            LOG("set plt func %s %s ok from %p to %p", targetso.c_str(), targetfunc.c_str(), old_funcaddr,
                new_funcaddr);
        }
        printf("%lu\n", (uint64_t) old_funcaddr);
    }

    return 0;
}

int program_setfuncp(int argc, char **argv) {

    if (argc < 5) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetaddr = argv[3];
    std::string valuestr = argv[4];

    LOG("pid=%s", pidstr.c_str());
    LOG("target addr=%s", targetaddr.c_str());
    LOG("valuestr=%s", valuestr.c_str());

    int pid = atoi(pidstr.c_str());
    uint64_t funcaddr = 0;
    uint64_t value = 0;
    if (parse_u64(targetaddr.c_str(), funcaddr) != 0 || parse_u64(valuestr.c_str(), value) != 0) {
        return -1;
    }

    void *old_funcaddr = (void *) funcaddr;
    LOG("old %p", old_funcaddr);

    // func in .so
    uint64_t backup = 0;
    int ret = remote_process_read(pid, old_funcaddr, &backup, sizeof(backup));
    if (ret != 0) {
        return -1;
    }

    ret = remote_process_write(pid, old_funcaddr, &value, sizeof(value));
    if (ret != 0) {
        return -1;
    }

    LOG("set text func from %p to %lu", old_funcaddr, value);
    printf("%lu\n", backup);

    return 0;
}


// Patch remote .text at old_funcaddr so it jumps to new_funcaddr.
// Prefer near jmp (e9 rel32); if out of range, allocate nearby memory for an
// absolute pointer and use far jmp (ff 25 / jmpq *rel32(%rip)), same as replacep.
static int patch_remote_text_jmp(int pid, void *old_funcaddr, void *new_funcaddr) {
    char code[8] = {0};
    int ret = 0;

    if (rel32_out_of_range((uint64_t) old_funcaddr + 5, (uint64_t) new_funcaddr)) {
        void *far_jmpq_addr_pointer = 0;
        int far_jmpq_addr_pointer_len = 0;
        ret = alloc_global_mem(pid, "replace", (uint64_t) old_funcaddr, sizeof(new_funcaddr), far_jmpq_addr_pointer,
                               far_jmpq_addr_pointer_len);
        if (ret < 0) {
            return -1;
        }

        LOG("far jump addr pointer=%p", far_jmpq_addr_pointer);

        if (rel32_out_of_range((uint64_t) old_funcaddr + 6, (uint64_t) far_jmpq_addr_pointer)) {
            ERR("far jmp offset too far from %p to %p", old_funcaddr, far_jmpq_addr_pointer);
            return -1;
        }

        int offset = (int) ((uint64_t) far_jmpq_addr_pointer - (uint64_t) old_funcaddr - 6);
        LOG("far jump offset=%d", offset);

        code[0] = 0xff;
        code[1] = 0x25;
        memcpy(&code[2], &offset, sizeof(offset));

        struct user_regs_struct oldregs;
        ret = ptrace(PTRACE_GETREGS, pid, 0, &oldregs);
        if (ret < 0) {
            ERR("ptrace %d PTRACE_GETREGS fail", pid);
            return -1;
        }

        LOG("cur rip=%lu", (uint64_t) oldregs.rip);

        bool running = false;
        ret = check_callstack_func_running(pid, (uint64_t) old_funcaddr, sizeof(code), running);
        if (ret < 0) {
            return -1;
        }

        if (running) {
            ERR("%d target func %p %u is running, try again", pid, old_funcaddr, (uint64_t) old_funcaddr);
            return -1;
        }

        ret = remote_process_write(pid, far_jmpq_addr_pointer, &new_funcaddr, sizeof(new_funcaddr));
        if (ret != 0) {
            return -1;
        }

        ret = remote_process_write(pid, old_funcaddr, code, sizeof(code));
        if (ret != 0) {
            return -1;
        }

        LOG("patch far text jmp ok from %p to %p via %p", old_funcaddr, new_funcaddr, far_jmpq_addr_pointer);
        return 0;
    }

    int offset = (int) ((uint64_t) new_funcaddr - ((uint64_t) old_funcaddr + 5));

    code[0] = 0xe9;
    memcpy(&code[1], &offset, sizeof(offset));

    struct user_regs_struct oldregs;
    ret = ptrace(PTRACE_GETREGS, pid, 0, &oldregs);
    if (ret < 0) {
        ERR("ptrace %d PTRACE_GETREGS fail", pid);
        return -1;
    }

    LOG("cur rip=%lu", (uint64_t) oldregs.rip);

    bool running = false;
    ret = check_callstack_func_running(pid, (uint64_t) old_funcaddr, sizeof(code), running);
    if (ret < 0) {
        return -1;
    }

    if (running) {
        ERR("%d target func %p %u is running, try again", pid, old_funcaddr, (uint64_t) old_funcaddr);
        return -1;
    }

    ret = remote_process_write(pid, old_funcaddr, code, sizeof(code));
    if (ret != 0) {
        return -1;
    }

    LOG("patch near text jmp ok from %p to %p", old_funcaddr, new_funcaddr);
    return 0;
}

int program_replace(int argc, char **argv) {

    if (argc < 7) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string srcso = argv[3];
    std::string srcfunc = argv[4];
    std::string targetso = argv[5];
    std::string targetfunc = argv[6];

    LOG("pid=%s", pidstr.c_str());
    LOG("src so=%s", srcso.c_str());
    LOG("src function=%s", srcfunc.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());

    LOG("start parse so file %s %s", srcso.c_str(), srcfunc.c_str());

    int pid = atoi(pidstr.c_str());

    std::vector<void *> old_funcaddr_plt;
    void *old_funcaddr = 0;
    int ret = find_so_func_addr(pid, srcso.c_str(), srcfunc.c_str(), old_funcaddr_plt, old_funcaddr);
    if (ret != 0) {
        return -1;
    }

    LOG("old %s %s=%p offset=%lu", srcso.c_str(), srcfunc.c_str(), old_funcaddr, old_funcaddr_plt);

    LOG("start inject so file %s", targetso.c_str());

    uint64_t handle = 0;
    ret = inject_so(pid, targetso, handle);
    if (ret != 0) {
        return -1;
    }

    LOG("inject so file %s ok", targetso.c_str());

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> new_funcaddr_plt;
    void *new_funcaddr = 0;
    ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), new_funcaddr_plt, new_funcaddr);
    if (ret != 0) {
        close_so(pid, handle);
        return -1;
    }

    LOG("new %s %s=%p offset=%d", targetso.c_str(), targetfunc.c_str(), new_funcaddr, new_funcaddr_plt.size());

    if (old_funcaddr_plt.size() == 0) {
        // func in .text (local definition)
        uint64_t backup = 0;
        ret = remote_process_read(pid, old_funcaddr, &backup, sizeof(backup));
        if (ret != 0) {
            close_so(pid, handle);
            return -1;
        }

        ret = patch_remote_text_jmp(pid, old_funcaddr, new_funcaddr);
        if (ret != 0) {
            close_so(pid, handle);
            return -1;
        }

        LOG("replace text func ok from %s %s=%p to %s %s=%p", srcso.c_str(), srcfunc.c_str(), old_funcaddr,
            targetso.c_str(), targetfunc.c_str(), new_funcaddr);
        printf("%lu\t%lu\n", handle, backup);
    } else {
        // func out .so
        for (int i = 0; i < (int) old_funcaddr_plt.size(); ++i) {
            ret = remote_process_write(pid, old_funcaddr_plt[i], &new_funcaddr, sizeof(new_funcaddr));
            if (ret != 0) {
                close_so(pid, handle);
                return -1;
            }
        }

        LOG("replace plt func ok from %s %s=%p to %s %s=%p", srcso.c_str(), srcfunc.c_str(), old_funcaddr,
            targetso.c_str(), targetfunc.c_str(), new_funcaddr);
        printf("%lu\t%lu\n", handle, (uint64_t) old_funcaddr);
    }

    return 0;
}

int program_replacep(int argc, char **argv) {

    if (argc < 6) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string srcaddr = argv[3];
    std::string targetso = argv[4];
    std::string targetfunc = argv[5];

    LOG("pid=%s", pidstr.c_str());
    LOG("src function addr=%s", srcaddr.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());

    int pid = atoi(pidstr.c_str());

    uint64_t srcaddr_val = 0;
    if (parse_u64(srcaddr.c_str(), srcaddr_val) != 0) {
        return -1;
    }
    void *old_funcaddr = (void *) srcaddr_val;

    LOG("old %s=%p", srcaddr.c_str(), old_funcaddr);

    LOG("start inject so file %s", targetso.c_str());

    uint64_t handle = 0;
    int ret = inject_so(pid, targetso, handle);
    if (ret != 0) {
        return -1;
    }

    LOG("inject so file %s ok", targetso.c_str());

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> new_funcaddr_plt;
    void *new_funcaddr = 0;
    ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), new_funcaddr_plt, new_funcaddr);
    if (ret != 0) {
        close_so(pid, handle);
        return -1;
    }

    LOG("new %s %s=%p offset=%d", targetso.c_str(), targetfunc.c_str(), new_funcaddr, new_funcaddr_plt.size());

    uint64_t backup = 0;
    ret = remote_process_read(pid, old_funcaddr, &backup, sizeof(backup));
    if (ret != 0) {
        close_so(pid, handle);
        return -1;
    }

    // check is got
    uint8_t *backup_code = (uint8_t *) &backup;
    if ((uint64_t) old_funcaddr < (uint64_t) 0xFFFFFFFF && backup_code[0] == (uint8_t) 0xFF &&
        backup_code[1] == (uint8_t) 0x25 && // jmpq   *0x200912(%rip)
        backup_code[6] == (uint8_t) 0x68) { // pushq  $0x2

        uint64_t offset = (int) (backup >> 16);
        LOG("got offset=%llu", offset);
        void *gotaddr = (void *) ((uint64_t) old_funcaddr + offset + 6);
        LOG("gotaddr =%p", gotaddr);

        ret = remote_process_read(pid, gotaddr, &backup, sizeof(backup));
        if (ret != 0) {
            close_so(pid, handle);
            return -1;
        }

        ret = remote_process_write(pid, gotaddr, &new_funcaddr, sizeof(new_funcaddr));
        if (ret != 0) {
            close_so(pid, handle);
            return -1;
        }

        LOG("replace got func ok from %s=%p to %s %s=%p", srcaddr.c_str(), old_funcaddr, targetso.c_str(),
            targetfunc.c_str(), new_funcaddr);
        printf("%lu\t%lu\t%lu\n", handle, (uint64_t) gotaddr, backup);

    } else {
        // .text near or far jump
        ret = patch_remote_text_jmp(pid, old_funcaddr, new_funcaddr);
        if (ret != 0) {
            close_so(pid, handle);
            return -1;
        }

        LOG("replace text func ok from %s=%p to %s %s=%p", srcaddr.c_str(), old_funcaddr, targetso.c_str(),
            targetfunc.c_str(), new_funcaddr);
        printf("%lu\t%lu\t%lu\n", handle, (uint64_t) old_funcaddr, backup);
    }

    return 0;
}

// A thread-local hardware breakpoint leaves no temporary int3 in a fork
// child's code. Linux clears ptrace hardware breakpoints in the new child.
int wait_funccall_addr(int pid, void *old_funcaddr, uint64_t args[]) {
    if (!target_single_thread(pid)) return -1;
    const size_t dr0off = offsetof(struct user, u_debugreg[0]);
    const size_t dr6off = offsetof(struct user, u_debugreg[6]);
    const size_t dr7off = offsetof(struct user, u_debugreg[7]);
    errno = 0;
    long dr0 = ptrace(PTRACE_PEEKUSER, pid, dr0off, 0);
    if (errno) return -1;
    long dr6 = ptrace(PTRACE_PEEKUSER, pid, dr6off, 0);
    if (errno) return -1;
    long dr7 = ptrace(PTRACE_PEEKUSER, pid, dr7off, 0);
    if (errno) return -1;
    if (dr7 & 0xff) { ERR("hardware breakpoint already in use; refusing arg/trigger"); return -1; }
    int result = -1;
    bool armed = ptrace(PTRACE_POKEUSER, pid, dr0off, old_funcaddr) == 0 &&
                 ptrace(PTRACE_POKEUSER, pid, dr7off, (dr7 & ~0xf000fL) | 1L) == 0;
    if (!armed) ERR("cannot install hardware execution breakpoint: %s", strerror(errno));
    const double deadline = monotime() + wait_timeout();
    int status = 0;
    if (armed && continue_target(pid) == 0) {
        while (wait_stop(pid, status, deadline) == 0) {
            if (breakpoint_stop(pid, status, (uint64_t)old_funcaddr, TRAP_HWBKPT)) {
                struct user_regs_struct regs;
                if (ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0) {
                    args[0] = regs.rdi; args[1] = regs.rsi; args[2] = regs.rdx;
                    args[3] = regs.rcx; args[4] = regs.r8; args[5] = regs.r9;
                    result = 0;
                }
                break;
            }
            if (status >> 16) { ERR("unexpected ptrace event while waiting for function"); break; }
            siginfo_t si;
            if (ptrace(PTRACE_GETSIGINFO, pid, 0, &si) < 0) { ERR("unsupported group stop"); gremote_failed = true; break; }
            if (WSTOPSIG(status) == SIGSTOP || WSTOPSIG(status) == SIGTSTP ||
                WSTOPSIG(status) == SIGTTIN || WSTOPSIG(status) == SIGTTOU) {
                preserve_stop_signal(pid, status); gremote_failed = true;
                ERR("job-control signal interrupted function wait; preserving on detach"); break;
            }
            // Business context: deliver real signals (including application
            // SIGTRAP), never confuse them with our execution breakpoint.
            if (continue_target(pid, WSTOPSIG(status)) < 0) break;
        }
    }
    bool restored = gstopped;
    if (gstopped) {
        if (ptrace(PTRACE_POKEUSER, pid, dr7off, dr7) < 0) restored = false;
        if (ptrace(PTRACE_POKEUSER, pid, dr0off, dr0) < 0) restored = false;
        if (ptrace(PTRACE_POKEUSER, pid, dr6off, dr6) < 0) restored = false;
    }
    if (!restored) ERR("hardware breakpoint recovery incomplete");
    return restored ? result : -1;
}

int wait_funccall_so(int pid, const std::string &targetso, const std::string &targetfunc, uint64_t args[]) {

    LOG("start parse so file %s %s", targetso.c_str(), targetfunc.c_str());

    std::vector<void *> old_funcaddr_plt;
    void *old_funcaddr = 0;
    int ret = find_so_func_addr(pid, targetso.c_str(), targetfunc.c_str(), old_funcaddr_plt, old_funcaddr);
    if (ret != 0) {
        return -1;
    }

    return wait_funccall_addr(pid, old_funcaddr, args);
}

int program_argp(int argc, char **argv) {

    if (argc < 5) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetaddr = argv[3];
    std::string argindexstr = argv[4];

    LOG("pid=%s", pidstr.c_str());
    LOG("target targetaddr=%s", targetaddr.c_str());
    LOG("arg index=%s", argindexstr.c_str());

    int pid = atoi(pidstr.c_str());
    int argindex = atoi(argindexstr.c_str());

    uint64_t targetaddr_val = 0;
    if (parse_u64(targetaddr.c_str(), targetaddr_val) != 0) {
        return -1;
    }
    void *old_funcaddr = (void *) targetaddr_val;

    uint64_t args[6] = {0};
    int ret = wait_funccall_addr(pid, old_funcaddr, args);
    if (ret != 0) {
        return -1;
    }

    if (argindex >= 1 && argindex <= 6) {
        printf("%lu\n", args[argindex - 1]);
    }

    return 0;
}

int program_arg(int argc, char **argv) {

    if (argc < 6) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];
    std::string targetfunc = argv[4];
    std::string argindexstr = argv[5];

    LOG("pid=%s", pidstr.c_str());
    LOG("target so=%s", targetso.c_str());
    LOG("target function=%s", targetfunc.c_str());
    LOG("arg index=%s", argindexstr.c_str());

    int pid = atoi(pidstr.c_str());
    int argindex = atoi(argindexstr.c_str());

    uint64_t args[6] = {0};
    int ret = wait_funccall_so(pid, targetso, targetfunc, args);
    if (ret != 0) {
        return -1;
    }

    if (argindex >= 1 && argindex <= 6) {
        printf("%lu\n", args[argindex - 1]);
    }

    return 0;
}

int
program_trigger_impl(int argc, char **argv, int pid, std::string calltype, int calltypeindex, uint64_t target_args[]) {

    std::string trigger_syscallnostr;

    std::string trigger_targetso;
    std::string trigger_targetfunc;

    uint64_t trigger_targethandle = 0;

    int argstart = 0;

    if (calltype == "syscall") {
        if (argc < calltypeindex + 2) {
            return usage();
        }
        trigger_syscallnostr = argv[calltypeindex + 1];
        argstart = calltypeindex + 2;
    } else if (calltype == "dlcall" || calltype == "call") {
        if (argc < calltypeindex + 3) {
            return usage();
        }
        trigger_targetso = argv[calltypeindex + 1];
        trigger_targetfunc = argv[calltypeindex + 2];
        argstart = calltypeindex + 3;
    } else if (calltype == "dlopen") {
        if (argc < calltypeindex + 2) {
            return usage();
        }
        trigger_targetso = argv[calltypeindex + 1];
        argstart = calltypeindex + 2;
    } else if (calltype == "dlclose") {
        if (argc < calltypeindex + 2) {
            return usage();
        }
        if (parse_u64(argv[calltypeindex + 1], trigger_targethandle) != 0) {
            return -1;
        }
        argstart = calltypeindex + 2;
    } else {
        ERR("calltype %s must be syscall/dlcall/call", calltype.c_str());
        return -1;
    }

    uint64_t arg[6] = {0};
    if (argc - argstart > 6) {
        ERR("too many arguments, max 6");
        return -1;
    }
    for (int i = argstart; i < argc; ++i) {
        std::string argstr = argv[i];
        if (argstr[0] == '@') {
            int target_index = std::stoi(argstr.substr(1).c_str());
            if (target_index >= 1 && target_index <= 6) {
                arg[i - argstart] = target_args[target_index - 1];
            } else {
                ERR("parse arg fail %s", argstr.c_str());
                return -1;
            }
        } else {
            int ret = parse_arg_to_so(pid, argstr, arg[i - argstart]);
            if (ret != 0) {
                return -1;
            }
        }
        LOG("parse %d arg %d", i - 7, arg[i - argstart]);
    }

    if (calltype == "syscall") {
        int syscallno = atoi(trigger_syscallnostr.c_str());
        int ret = program_syscall_impl(pid, syscallno, arg);
        if (ret != 0) {
            return -1;
        }
    } else if (calltype == "call") {
        int ret = program_call_impl(pid, trigger_targetso, trigger_targetfunc, arg);
        if (ret != 0) {
            return -1;
        }
    } else if (calltype == "dlcall") {
        int ret = program_dlcall_impl(pid, trigger_targetso, trigger_targetfunc, arg);
        if (ret != 0) {
            return -1;
        }
    } else if (calltype == "dlopen") {
        int ret = program_dlopen_impl(pid, trigger_targetso);
        if (ret != 0) {
            return -1;
        }
    } else if (calltype == "dlclose") {
        int ret = program_dlclose_impl(pid, trigger_targethandle);
        if (ret != 0) {
            return -1;
        }
    }

    return 0;
}

int program_triggerp(int argc, char **argv) {

    if (argc < 5) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetaddr = argv[3];
    std::string calltype = argv[4];

    int pid = atoi(pidstr.c_str());

    uint64_t targetaddr_val = 0;
    if (parse_u64(targetaddr.c_str(), targetaddr_val) != 0) {
        return -1;
    }
    void *old_funcaddr = (void *) targetaddr_val;

    uint64_t target_args[6] = {0};
    int ret = wait_funccall_addr(pid, old_funcaddr, target_args);
    if (ret != 0) {
        return -1;
    }

    return program_trigger_impl(argc, argv, pid, calltype, 4, target_args);
}

int program_trigger(int argc, char **argv) {

    if (argc < 6) {
        return usage();
    }

    std::string pidstr = argv[2];
    std::string targetso = argv[3];
    std::string targetfunc = argv[4];
    std::string calltype = argv[5];

    int pid = atoi(pidstr.c_str());

    uint64_t target_args[6] = {0};
    int ret = wait_funccall_so(pid, targetso, targetfunc, target_args);
    if (ret != 0) {
        return -1;
    }

    return program_trigger_impl(argc, argv, pid, calltype, 5, target_args);
}

int ini_hookso_env(int pid) {

    LOG("start ini hookso env");

    glibcname = "";
    gpcalladdr = 0;
    gbackupcode = 0;
    gpcallstack = 0;

    if (!target_single_thread(pid)) return -1;
    gattached = gstopped = gremote_failed = false;
    gdetach_signal = 0; gcancel = 0;
    signal(SIGINT, request_cancel); signal(SIGTERM, request_cancel);
    signal(SIGHUP, request_cancel); signal(SIGQUIT, request_cancel);
    // No attach-generated SIGSTOP racing with business SIGCHLD/SIGPROF.
    int ret = ptrace(PTRACE_SEIZE, pid, 0, 0);
    if (ret < 0) { ERR("PTRACE_SEIZE failed: %s", strerror(errno)); return -1; }
    gattached = true;
    if (ptrace(PTRACE_INTERRUPT, pid, 0, 0) < 0) return -1;
    int status = 0;
    const double deadline = monotime() + wait_timeout();
    while ((ret = wait_stop(pid, status, deadline)) == 0) {
        if ((status >> 16) == PTRACE_EVENT_STOP && WSTOPSIG(status) == SIGTRAP) break;
        if (status >> 16) { ERR("unsupported attach stop"); ret = -1; break; }
        if (WSTOPSIG(status) == SIGSTOP || WSTOPSIG(status) == SIGTSTP ||
            WSTOPSIG(status) == SIGTTIN || WSTOPSIG(status) == SIGTTOU) {
            preserve_stop_signal(pid, status); gremote_failed = true;
            ERR("job-control signal during attach; preserving on detach"); ret = -1; break;
        }
        // A real signal can beat INTERRUPT; deliver in unmodified host context.
        if (continue_target(pid, WSTOPSIG(status)) < 0 || ptrace(PTRACE_INTERRUPT, pid, 0, 0) < 0) { ret = -1; break; }
    }
    if (ret < 0 || !target_single_thread(pid)) {
        return -1;
    }

    std::string libcname;
    void *plibcaddr = 0;
    ret = find_libc_name(pid, libcname, plibcaddr);
    if (ret != 0) {
        return -1;
    }

    glibcname = libcname;
    ret = find_call_trampoline(pid, libcname, plibcaddr, gpcalladdr);
    if (ret != 0) {
        return -1;
    }

    uint64_t code = 0;
    ret = remote_process_read(pid, gpcalladdr, &code, sizeof(code));
    if (ret != 0) {
        return -1;
    }
    gbackupcode = code;

    uint64_t retval = 0;
    ret = syscall_so(pid, retval, syscall_sys_mmap, 0, callstack_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_GROWSDOWN,
                     -1, 0);
    if (ret != 0 || linux_syscall_failed(retval)) {
        return -1;
    }
    gpcallstack = (char *) retval;

    LOG("ini hookso env glibcname=%s gpcalladdr=%p backupcode=%lu stack=%p", glibcname.c_str(), gpcalladdr,
        gbackupcode,
        gpcallstack);

    return 0;
}

int fini_hookso_env(int pid) {
    int result = 0;
    // After abort the callee may hold runtime locks. Do not reenter it merely
    // to reclaim mappings: diagnose the leak instead of pretending rollback.
    if (!gremote_failed && gstopped && !gcancel) {
        for (const auto &kv: gallocmem)
            if (free_so_string_mem(pid, (void *)kv.first, kv.second, false) < 0) { result = -1; break; }
        uint64_t retval = 0;
        if (!gremote_failed && gpcallstack &&
            (syscall_so(pid, retval, syscall_sys_munmap, (uint64_t)gpcallstack, callstack_len) < 0 ||
             linux_syscall_failed(retval))) result = -1;
    } else if (gpcallstack || !gallocmem.empty()) {
        ERR("aborted operation: temporary target mappings retained; callee side effects may remain"); result = -1;
    }
    gallocmem.clear(); gpcallstack = 0;
    if (gattached) {
        if (!gstopped) {
            int status = 0;
            if (ptrace(PTRACE_INTERRUPT, pid, 0, 0) == 0)
                wait_stop(pid, status, monotime() + 2.0);
        }
        if (gdetach_signal && ptrace(PTRACE_SETSIGINFO, pid, 0, &gdetach_info) < 0) result = -1;
        if (!gstopped || ptrace(PTRACE_DETACH, pid, 0, gdetach_signal) < 0) {
            ERR("detach failed: %s", strerror(errno)); result = -1;
        }
        gattached = false;
    }
    return result;
}

static bool is_help_cmd(const char *s) {
    return s && (strcmp(s, "help") == 0 || strcmp(s, "-h") == 0 || strcmp(s, "--help") == 0);
}

int program_maps(int pid) {
    char maps_path[PATH_MAX];
    sprintf(maps_path, "/proc/%d/maps", pid);
    FILE *fd = fopen(maps_path, "r");
    if (!fd) {
        ERR("cannot open the memory maps, %s", strerror(errno));
        return -1;
    }
    char buf[PROCMAPS_LINE_MAX_LENGTH];
    while (fgets(buf, sizeof(buf), fd) != NULL) {
        fputs(buf, stdout);
    }
    fclose(fd);
    return 0;
}

int main(int argc, char **argv) {

    if (argc < 2 || is_help_cmd(argv[1])) {
        return usage();
    }

    std::string type = argv[1];
    if (type == "maps") {
        if (argc < 3) {
            return usage();
        }
        int maps_pid = atoi(argv[2]);
        if (maps_pid <= 0) {
            ERR("invalid pid");
            return -1;
        }
        return program_maps(maps_pid);
    }

    if (argc < 3) {
        return usage();
    }

    std::string pidstr = argv[2];

    int pid = atoi(pidstr.c_str());

    int ret = ini_hookso_env(pid);
    if (ret != 0) {
        if (gattached) fini_hookso_env(pid);
        return -1;
    }

    if (type == "replace") {
        ret = program_replace(argc, argv);
    } else if (type == "replacep") {
        ret = program_replacep(argc, argv);
    } else if (type == "syscall") {
        ret = program_syscall(argc, argv);
    } else if (type == "call") {
        ret = program_call(argc, argv);
    } else if (type == "dlopen") {
        ret = program_dlopen(argc, argv);
    } else if (type == "dlclose") {
        ret = program_dlclose(argc, argv);
    } else if (type == "dlcall") {
        ret = program_dlcall(argc, argv);
    } else if (type == "setfunc") {
        ret = program_setfunc(argc, argv);
    } else if (type == "setfuncp") {
        ret = program_setfuncp(argc, argv);
    } else if (type == "find") {
        ret = program_find(argc, argv);
    } else if (type == "arg") {
        ret = program_arg(argc, argv);
    } else if (type == "argp") {
        ret = program_argp(argc, argv);
    } else if (type == "trigger") {
        ret = program_trigger(argc, argv);
    } else if (type == "triggerp") {
        ret = program_triggerp(argc, argv);
    } else {
        usage();
        ret = -1;
    }

    if (ret != 0) {
        fini_hookso_env(pid);
    } else {
        ret = fini_hookso_env(pid);
    }

    if (ret != 0) {
        return -1;
    }

    return ret;
}
