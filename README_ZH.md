# hookso

[<img src="https://img.shields.io/github/license/esrrhs/hookso">](https://github.com/esrrhs/hookso)
[<img src="https://img.shields.io/github/languages/top/esrrhs/hookso">](https://github.com/esrrhs/hookso)
[<img src="https://img.shields.io/github/actions/workflow/status/esrrhs/hookso/c-cpp.yml?branch=master">](https://github.com/esrrhs/hookso/actions)

hookso 用 `ptrace` 接管另一个进程，在它的地址空间里做系统调用、加载/卸载 `.so`、查找符号，以及把函数替换成新实现。核心是 **x86-64 Linux**，实现集中在一个 `main.cpp` 里，方便顺着代码读。

[English](./README.md) · [详细用法](./README_USAGE_ZH.md)

## 能做什么

- 让目标进程执行 syscall，或调用已加载 `.so` 里的函数
- `dlopen` / `dlclose` 挂接、卸载动态库
- 查找函数地址，读取某次调用的参数
- 把旧函数（或任意地址）替换成新 `.so` 里的函数，并可以还原
- 在目标函数**下一次被调用时**触发 syscall / call / dlopen 等动作

## 实现原理

hookso 不把代码注入成独立线程，而是：先把目标停住，再在它已有的可执行内存里临时写几条指令，改 RIP 让它“自己跑完”我们要的事情，然后把现场恢复回去。

```mermaid
flowchart TB
  A[PTRACE_SEIZE + INTERRUPT] --> B[选一块 RX 跳板<br/>优先 vdso+8]
  B --> C[mmap 出调用栈]
  C --> D{要做什么}
  D -->|syscall / call / dlopen| E[写桩 + 改寄存器 + CONT]
  D -->|find / replace| F[解析 maps 和 ELF]
  E --> G[SIGTRAP 后还原现场]
  F --> H[改 GOT 或写入 jmp]
  G --> I[PTRACE_DETACH]
  H --> I
```

### 1. 接管目标进程

`PTRACE_SEIZE` + `PTRACE_INTERRUPT` 会拿到分类过的 ptrace stop，不会注入一次 attach 用的 `SIGSTOP`。和初始 interrupt 赛跑的真实业务信号，会在原来的业务上下文里转发。只支持**全程单线程**的目标；已经是多线程的进程在 attach 前就会被拒绝。读写内存和寄存器都在被跟踪的线程停下之后进行。

### 2. 跳板：在目标里执行 8 字节指令

要让**目标进程自己**执行 `mmap`、`dlopen` 或任意函数，必须在它的地址空间里找到一块 **可执行** 内存，临时写成桩代码。

桩只有两种：

| 用途 | 机器码 | 含义 |
|------|--------|------|
| 远程 syscall | `0f 05 cc` | `syscall; int3` |
| 远程函数调用 | `ff d0 cc` | `callq *%rax; int3` |

`int3` 用来把控制权交回 hookso。完成条件是：收到预期来源的 `SIGTRAP`，并且 **RIP = 跳板 + 3**，不能只看“任意一个 SIGTRAP”。原来的 8 字节、通用寄存器、`orig_rax`、扩展的 x87/SSE/AVX 状态，以及信号掩码都会还原。宿主侧的 syscall restart 状态会保留，不会拿去跑这次注入操作。

远程执行期间，异步业务信号会临时用 `PTRACE_SETSIGMASK` 挡住：`SIGCHLD`/`SIGPROF` 会一直在内核里挂起，直到宿主上下文还原、继续执行。普通信号仍可能合并，这不是精确的事件队列。不会故意让业务 handler 跑在临时寄存器/栈上。同步故障信号保持不屏蔽（避免 Linux 把被屏蔽的故障信号重置成默认处理），但 ptrace 会在 handler 之前截住。外部 `SIGTRAP` 会中止这次操作，并在还原后投递；注入代码里意外的同步 trap 或故障会报成注入失败，而不是成功。

跳板位置按优先级：

1. **`[vdso] + 8`**：vdso 是内核映射的一小块 ELF，几乎总是 `r-xp`。`+8` 落在 `e_ident[8..15]`，一般是填充字节，改掉再还原不影响真正的 vdso 函数。
2. libc 里 **可执行** 且覆盖 ELF 头的映射 `+ 8`（老发行版常见：整段 `r-xp`）。
3. libc 的 `.text` 起始处（会覆盖真实指令，依赖备份/还原；仅当前面都没有时才用）。

```text
e_ident:
  +0  7f E L F     魔数
  +4  class / data / version / osabi
  +8  padding      ← 跳板写在这里
```

不能再用“libc 映射起点 + 8”一刀切。新 glibc 把 ELF 头放在 **`r--p`** 段，那里不可执行，RIP 指过去就是 SIGSEGV。这也是为什么优先用 vdso。

远程 syscall 按 Linux 约定传参：`rax` 系统调用号，`rdi rsi rdx r10 r8 r9`。远程 `call` 按 SysV ABI：`rdi rsi rdx rcx r8 r9`，并在目标里 `mmap` 一块栈，保证 `rsp` 16 字节对齐。

字符串参数会先在目标里 `mmap` 一页，把内容写进去，再把指针当作参数。

### 3. 读写目标内存

按这个顺序试，谁成功用谁：

1. `process_vm_readv` / `process_vm_writev`
2. `/proc/<pid>/mem` 的 `pread` / `pwrite`
3. `PTRACE_PEEKTEXT` / `POKETEXT`（按 `long` 拼）

ptrace poke 可以改 RX 页，所以跳板即使在 vdso / `.text` 上也能写。短读写会当成失败，避免静默截断。

### 4. 怎么找到某个 `.so` 里的函数

```mermaid
flowchart LR
  M["/proc/pid/maps<br/>拿到 so 基址"] --> E[PT_PHDR / PT_DYNAMIC]
  E --> S[DT_SYMTAB / DT_STRTAB]
  S --> T{符号在本 so?}
  T -->|是| A[bias + st_value]
  T -->|否，外部引用| G[DT_JMPREL / DT_RELA<br/>得到 GOT 槽]
```

- 只传 `libtest.so` 这类名字时，从**目标内存**里用 `PT_DYNAMIC` 解析（`DT_SYMTAB`、`DT_STRTAB`、`DT_GNU_HASH`/`DT_HASH`，导入符号再看重定位表）。节头没被 mmap 进来也能查。`./hookso maps <pid>` 会打印 `/proc/<pid>/maps` 且不 attach，方便挑选 soname 或路径。
- 传 **so 的文件路径** 时，从文件解析符号，再用 maps 里的基址加上偏移。指定某个磁盘上的库（例如 `libstdc++`）时走这条路径。已定义符号不依赖 `.plt` / 重定位节。
- libc 在 maps 里可能是 `libc-2.17.so` 或 `libc.so.6`；注入时优先 `__libc_dlopen_mode`，没有再用公开的 `dlopen`（glibc 2.34+ 已去掉前者）。`dlopen` 失败时会把目标进程里的 `dlerror` 字符串打出来；如果为空会明确写出来，不会假装成功。

内部函数和外部函数后面替换方式不一样，所以这里会区分“本 so 里的实现”还是“GOT 里的指针”。

### 5. 替换：GOT、近跳、远跳

先 `dlopen` 新 so，再按旧函数落点选择补丁：

```mermaid
flowchart TB
  F[找到旧函数] --> P{类型}
  P -->|外部符号 在 GOT| G[把 GOT 指针改成新函数]
  P -->|内部 .text| D{距离是否在 ±2GB}
  D -->|是| J["写 jmp rel32<br/>e9 xx xx xx xx"]
  D -->|否| FAR["低地址页放 8 字节指针<br/>写 jmpq *disp32(%rip)"]
```

- **PLT/GOT**：只改本 so 的导入表。`libtest.so` 里的 `puts` 会变成 `putsnew`，进程里其它模块的 `puts` 不动。
- **近跳**：`jmp rel32` 范围是有符号 32 位，约 ±2GB，不是 4GB。
- **远跳**：新 so 往往在 `0x7f...`，可执行文件若是 non-PIE 则在 `0x40...`，相对偏移放不进 `rel32`。这时在低 32 位地址申请一页，存新函数指针，原处写成 `ff 25 disp32`（`jmpq *offset(%rip)`）。

`setfunc` / `setfuncp` 把当时备份的 8 字节或 GOT 旧值写回去，用来还原。

### 6. 拦一次调用：`arg` / `trigger`

用线程局部的硬件执行断点等待下一次进入：

- `SIGTRAP` 必须带 `TRAP_HWBKPT`，并且 RIP 等于要拦的入口
- 真实的业务信号（包括应用自己的 `SIGTRAP`）会正常转发
- 原来的调试寄存器会还原；目标里已有活动硬件断点时会拒绝
- 不会改入口处的指令，Linux 也不会把这种 ptrace 硬件断点复制到 fork 出来的子进程
- 参数从 `rdi, rsi, rdx, rcx, r8, r9` 读取
- `trigger` 可以用 `@1` 表示刚拦到的这次调用的第 1 个参数

因此，单线程的父进程在 `arg` 等待期间可以继续 fork，子进程不会继承临时写在入口的 `int3`。当同一条线程正在执行远程调用时，父进程自己的常规 fork 循环**不会**同时在跑。

`replace` 只会在 RIP 落在要改的 8 字节窗口里时拒绝补丁并提示重试，不再依赖帧指针去走调用栈。

### 取消与支持边界

`HOOKSO_TIMEOUT_MS` 设置每次等待的截止时间（默认 10000 ms，有效范围 1..3600000）。SIGINT/SIGTERM/SIGHUP/SIGQUIT 会请求取消。恢复路径使用 `PTRACE_INTERRUPT`，还原断点和上下文，并检查 detach 错误。业务侧的作业控制信号会中断这次操作，而不会被吞掉。

**不是事务：** 中止一次任意的 C/C++ 调用，无法回滚它已经造成的堆/TLS/errno 改动、已拿到的锁、构造函数、I/O 或其它副作用。远程调用中止后，hookso 不会再执行更多远程清理调用；它会报告留下的临时映射，以及被调用者可能已经产生的副作用。SIGKILL、不可中断的内核等待，以及失败的 ptrace 恢复，都不能保证清理完成。不要注入到任意不可重入的运行时临界区，优先选协作的 Lua/宿主安全点。这并不能让所有程序都变成可安全注入。

目标在整个会话期间不得新建线程；等待循环会周期性检查 `/proc/<pid>/task`，超过 1 个线程就会中止并完整恢复断点/状态。远程被调用者和构造函数不得 fork/exec、不得改信号掩码、也不得等待被挡住的信号/handler；这些行为不受支持。直接注入 fork/clone/exec 系统调用会被明确拒绝。对任意被调用者/构造函数并没有做 syscall 沙箱，所以上述前提不会被动态强制执行。不会冻结所有线程。普通业务 fork 出来的子进程不会被跟踪；它们可能继承未使用的临时数据映射，以及持久的库/hook 状态。父进程清理不会清理子进程里的快照。子进程 exec 成功会替换旧映像；exec 前的窗口以及 exec 失败仍然有影响。pLua 的会话/定时器/输出文件 fork 策略不在这个注入器修复范围内。

## 快速开始

```bash
./build.sh
cd test && ./build.sh && ./test &
PID=$!

# 查地址
../hookso find $PID ./libtest.so libtest

# 让目标自己 write(1, "haha", 4)
../hookso syscall $PID 1 i=1 s="haha" i=4
```

命令一览、逐步示例、参数约定见 **[用法说明](./README_USAGE_ZH.md)**。

```bash
./hookso help
./hookso maps     <pid>
./hookso syscall  <pid> <nr> i=1 s="str"     # 远程 syscall
./hookso call     <pid> so func i=1          # 调已加载的函数
./hookso dlopen   <pid> ./new.so             # 注入
./hookso replace  <pid> old.so old new.so new
./hookso arg      <pid> so func 1            # 读下一次调用的第 1 个参数
```

测试（Linux x86-64，需要能 ptrace；CI 会设置 `yama.ptrace_scope=0`）：

```bash
bash test/run_tests.sh
python3 test/run_fork_tests.py --hookso ./hookso --repeat 5
```

fork 测试套件会在私有临时目录里编译自有夹具。覆盖 fork 和 fork+exec 时父进程存活/收尸、真实 dlopen 构造函数、延迟的 SIGPROF/SIGCHLD、信号风暴、应用/意外 trap、SIMD 状态、阻塞 read 的 restart、超时/取消、作业控制信号保留，以及多线程拒绝。它会回收夹具派生的进程并记录每次清理；不会 attach 到真实服务进程。`HOOKSO`/`TEST_DIR` 可以覆盖旧套件的构建路径。

## 限制

- 只支持 x86-64，syscall / call / dlcall 最多 6 个整数或字符串参数
- `replace` 要求新旧函数签名一致，否则目标会崩
- 只支持单线程目标，并且整个会话期间都必须保持单线程；多线程目标会被拒绝
- soname 查找走 `PT_DYNAMIC`，不依赖已映射的节头；**文件路径** 仍然可用

## 应用

[cLua](https://github.com/esrrhs/cLua) · [pLua](https://github.com/esrrhs/pLua) · [dLua](https://github.com/esrrhs/dlua) · [wLua](https://github.com/esrrhs/wLua)
