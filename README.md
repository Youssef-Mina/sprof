# sprof: a sampling profiler for Linux

**CSC4041 Systems Programming, Project 44: Sampling Profiler.** Written in C.

`sprof` finds where a program spends its time. About 99 times per second it
stops each thread of the program for a few microseconds. It reads the thread's
registers, walks its stack to get the chain of function calls, and then lets
the thread run again. Functions that show up in many samples are where the time goes.

```
$ ./sprof -- ./examples/hot

=== sprof report ===
target   : ./examples/hot (pid 913)
status   : exited with code 0
duration : 1.63 s at 99 Hz (jittered), mode = cpu (running threads only)
samples  : 159 in 7 unique stacks, 11 functions
overhead : target paused 100.2 us per sample on average

Flat profile  (self = running in this function, total = this function or anything it called)
   self%   +-95%    self  total%   total  function
   64.8%    7.4%     103   64.8%     103  heavy_math
   14.5%    5.5%      23  100.0%     159  [libc.so.6]
   11.9%    5.0%      19   11.9%      19  light_loop
    7.5%    4.1%      12    7.5%      12  cmp_int
    1.3%    1.7%       2   23.3%      37  medium_sort

Hottest call paths (root > ... > running function)
   64.8%    103  _start > __libc_start_main > [libc.so.6] > main > work > heavy_math
   13.2%     21  _start > __libc_start_main > [libc.so.6] > main > work > medium_sort > qsort_r > [libc.so.6]
   11.9%     19  _start > __libc_start_main > [libc.so.6] > main > work > light_loop
   ...
```

`examples/hot.c` was written to spend about 60% / 30% / 10% of its time in
`heavy_math` / `medium_sort` / `light_loop`. The profiler finds that split.

## Build and run

You need Linux on x86-64, `gcc` and `make`. Nothing else is required.

```bash
make                 # builds ./sprof and the demo programs in examples/
make test            # 20 automatic checks
```

| Command | What it does |
|---|---|
| `./sprof -- ./examples/hot` | start a program and profile it until it exits |
| `./sprof -- ./examples/threads` | a multithreaded program: one row per thread |
| `./sprof -p PID -d 5` | attach to a running program for 5 seconds, then detach |
| `./sprof --wall -p PID` | also count time the threads spend sleeping or blocked |
| `./sprof -F 499 -- ./prog` | sample 499 times per second instead of 99 |
| `./sprof -o report.txt -f out.folded -- ./prog` | save the report, plus folded stacks for a flame graph |
| `./sprof -O prog_output.txt -- ./prog` | send the program's own output to a file (like `> file`) |

**Flame graph:** open `out.folded` at <https://www.speedscope.app>, or run
`flamegraph.pl out.folded > flame.svg` if you have Brendan Gregg's FlameGraph scripts.

**Attaching to another process** may need `sudo`, or this command:
`echo 0 | sudo tee /proc/sys/kernel/yama/ptrace_scope`.
Launch mode (`sprof -- prog`) never needs it.

**For full stacks, build the program you profile with `-fno-omit-frame-pointer`.**

## How it works

```
                 every ~10 ms (99 Hz, with random jitter)
                                 |
                                 v
  +-------------+   PTRACE_INTERRUPT   +------------------+
  |   sprof     | -------------------> |  target thread   |  (stopped a few us)
  |             | <------------------- |                  |
  |             |   waitpid: stopped   +------------------+
  |             |
  |  1. PTRACE_GETREGS     -> rip, rbp, rsp                        tracer.c
  |  2. walk frames        -> [rip, ret1, ret2, ...]               unwind.c
  |        pread(/proc/pid/mem, rbp)  : saved rbp + return address
  |  3. address -> name    -> [heavy_math, work, main, ...]        symbols.c
  |        /proc/pid/maps  : which file? (program, libc, ...)
  |        undo relocation : run-time address -> link-time address
  |        ELF .symtab     : binary search for the function
  |  4. count the stack    -> two hash tables                      profile.c
  |  5. PTRACE_CONT        -> the thread runs again
  +-------------+
        |  when the program exits, or on Ctrl-C, or after -d seconds
        v
  report.c: flat profile, hot paths, threads, folded stacks (saved atomically)
```

## How the project maps to the course lectures

| Lecture | Concept | Where it is used in sprof |
|---|---|---|
| L1, L2 | compiler, assembler, linker, loader | Makefile builds `.o` files and links them. Loader **relocation** (expected vs. actual address) is undone in `symbols.c: to_link_addr()` |
| L2 | debugger: breakpoints, inspect state | sprof uses the same kernel interface as gdb: `ptrace` |
| L3 | symbol table kept in hash tables | `profile.c`: function table and stack table with open addressing. `symbols.c` reads the ELF symbol table |
| L4 | stack frames, return address | `unwind.c` walks the saved-rbp chain |
| L4 | virtual memory, `/proc`, mmap | `/proc/pid/maps` to find the files, `mmap` of each ELF file, checks for `MAP_FAILED` |
| L4 | malloc/free, check NULL, no leaks | `util.c: xmalloc`; `make asan` and Valgrind report 0 errors and 0 leaks |
| L5 | threads, one-to-one model | each thread is a kernel thread with its own registers and stack. `PTRACE_O_TRACECLONE` follows new threads, and the report has one row per thread |
| L6 | file descriptors, open/read/close, errno | `/proc/.../stat`, `/proc/.../comm`, `perror` everywhere |
| L6 | write_all (short writes, EINTR) | `util.c: write_all()` |
| L6 | fd inherited by fork, kept by exec | `tracer_launch()`: the child must close its copy of the pipe |
| L7 | fork + dup2 + exec (shell redirection) | `-O file` does exactly what `prog > file` does |
| L7 | pipe: read returns 0 when all writers close | used as the "starting gun" between parent and child |
| L7 | pread at an offset | `pread(/proc/pid/mem, addr)` reads the target's stack. `pread(stat_fd, 0)` re-reads the thread state |
| L7 | stdio buffering, fflush before fork | `fflush` before `fork()`, `_exit` in the child, `open_memstream` for reports |
| L7 | durability and atomicity | `save_atomic()`: `O_CREAT\|O_EXCL`, `fsync`, `rename`, `fsync` of the directory |
| Lab 7 | hashing (fingerprints) | FNV-1a hashes stacks. A non-cryptographic hash is fine here; for security you would use SHA-256 |

## Extra work (bonus candidates)

1. **Leaf-frame recovery with call-site verification** (`unwind.c`). GCC builds
   no frame in leaf functions, so a plain frame walk loses the caller
   (`main > heavy_math` instead of `main > work > heavy_math`). sprof reads the
   value on top of the stack and checks that the 5 bytes before it form a
   `call` instruction (`E8 rel32`) whose target is exactly the current
   function. Only then does it accept the value as the missing return address.
2. **Randomised sampling interval (anti-aliasing)** (`main.c`). If a program does
   something every 10 ms and we sample every 10 ms, every sample hits the same
   moment, like a strobe light that makes a wheel look still. Each period is
   randomly moved by up to ±25%, while the average rate stays at the chosen Hz.
3. **95% confidence intervals** (`report.c`). A profile is a statistical estimate,
   so each percentage gets a `±` margin from the binomial standard error.
   It shows when you need more samples before you can trust a ranking.
4. **CPU vs. wall-clock modes**. CPU mode reads the thread state with `pread` and
   only stops running threads. Wall mode also shows where threads block (sleep,
   I/O, locks).

## Testing

`make test` runs `tests/run_tests.sh`, which runs sprof on demo programs whose
profile is known in advance:

- the 60/30/10 split is found, and the path `main > work > heavy_math` is complete;
- the counts in the folded file add up to the number of samples, and no temp file is left;
- with two threads doing 1× and 3× the work, the slow thread gets more samples;
- after attaching and detaching, the target is still alive. CPU mode hides the sleep and wall mode shows it;
- `-O` redirection works, and bad input gives the right exit codes.

`make asan` builds with AddressSanitizer and UBSan. Valgrind reports
`0 errors`, `0 bytes in use at exit`.

## Limitations (known, and why)

- x86-64 Linux only. Frame layout and registers depend on the CPU architecture.
- Code without frame pointers gives shorter stacks. Leaf recovery fixes the most common case.
- libc keeps only its exported names, so its internal functions show as `[libc.so.6]`.
- Each sample pauses a thread for roughly 20–200 µs (mostly two context switches).
  At 99 Hz that is a 0.2–2% slowdown. In-kernel profilers such as `perf` avoid this
  by sampling from a timer interrupt.

## Project layout

```
src/main.c      options, sampling loop, sample callback
src/tracer.c    ptrace: launch (fork/pipe/dup2/exec), attach, sample, detach
src/unwind.c    frame-pointer stack walk + leaf recovery
src/symbols.c   /proc/pid/maps, mmap ELF, relocation, symbol lookup
src/profile.c   hash tables: functions and stacks
src/report.c    text report, folded stacks, confidence intervals
src/util.c      write_all, save_atomic, xmalloc, time, rng
examples/       demo programs with known profiles
tests/          automatic tests
docs/EXPLAIN.md walkthrough of the code, and questions for the discussion
```
