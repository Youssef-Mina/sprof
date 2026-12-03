# sprof: how the code works, file by file

Every team member should be able to explain every part of this guide.
`[L4]` means "Lecture 4", and the same tags appear in the code comments.

---

## 0. The 30-second explanation (say this first)

> A sampling profiler answers "where does my program spend its time?".
> We don't change the program. We use `ptrace`, the same system call `gdb` uses.
> About 99 times per second we stop each thread, read its registers, and follow
> the chain of stack frames to get the list of active function calls. We turn
> each address into a function name using `/proc/pid/maps` and the ELF symbol
> table, count the result in hash tables, and let the thread continue. At the
> end we print the functions that appeared most often.

Why "sampling"? Recording *every* function call is very slow. Looking at a few
random moments is cheap, and with enough samples the percentages are accurate.
It works like an opinion poll.

---

## 1. The life of ONE sample

Follow this path through the code. It covers the whole project.

| Step | What happens | Code |
|---|---|---|
| 1 | Sleep until the next tick (≈10 ms, randomly moved ±25%) | `main.c`, `clock_nanosleep` |
| 2 | Handle anything that happened meanwhile: new threads, signals, exits | `tracer_drain()` |
| 3 | (cpu mode) Is the thread running? `pread` its `/proc/.../stat` | `thread_running()` |
| 4 | `ptrace(PTRACE_INTERRUPT, tid)`: ask the thread to stop | `tracer_sample()` |
| 5 | `waitpid(tid)` until the kernel says "stopped, event STOP" | `tracer_sample()` → `handle_status()` |
| 6 | `ptrace(PTRACE_GETREGS)` gives `rip`, `rbp`, `rsp` | `handle_status()` |
| 7 | Walk the frames: `pread(/proc/pid/mem)` at `rbp` and `rbp+8` | `unwind_stack()` |
| 8 | Each address → function name | `symtab_resolve()` |
| 9 | Each name → small integer id (hash table) | `profile_intern()` |
| 10 | Count: self, total, and the whole stack (hash table) | `profile_add()` |
| 11 | `ptrace(PTRACE_CONT)`: the thread runs again | `resume()` |

---

## 2. `tracer.c`: talking to the kernel

### 2.1 Starting the program (`tracer_launch`)

This is the shell's "fork, then exec" from Lecture 7, with one extra problem:
**we must become the tracer before the child runs `exec`.**
If the child ran exec first, we would miss the start of the program.

The solution is a **pipe used as a starting gun**:

```
parent: pipe(p); fork();
child : close(p[1]); read(p[0]) ...      <- blocks: the pipe is empty
parent: PTRACE_SEIZE(child); close(p[1]);
child : read() returns 0 (EOF)           <- [L7] "returns 0 once every writer has closed"
child : [dup2 file onto fd 1]; execvp()
```

Discussion points:

- **Why does the child close `p[1]` first?** `fork` copies the descriptor
  table [L6], so the child also holds a write end. A pipe reaches EOF only
  when *every* write end is closed. If the child kept its own copy, it would
  wait forever.
- **Why `fflush(stdout)` before `fork`?** The child gets a copy of our stdio
  buffer. Unflushed text could then be printed twice [L7 buffering].
- **Why `_exit(127)` and not `exit` when exec fails?** `exit` would flush the
  copied stdio buffers a second time. 127 is the shell's "command not found" code.
- **`-O file`** is exactly the "How the shell runs `ls -l > out.txt`" slide:
  `open` → `dup2(fd, 1)` → `close(fd)` → `exec`. exec keeps the descriptor
  table, so the program writes into the file without knowing it.
- **Options:** `TRACECLONE` follows new threads. `TRACEEXEC` tells us when exec
  happened, so we start sampling only then. `EXITKILL` kills the program if
  sprof crashes, so it is not left stopped forever.

### 2.2 Attaching (`tracer_attach`)

Each thread has its own id in `/proc/PID/task/`. We `PTRACE_SEIZE` every one.
New threads may appear while we read the directory, so we repeat the scan
until it finds nothing new. After that, `TRACECLONE` makes the kernel attach
every new thread for us.

### 2.3 `handle_status()`: decoding `waitpid`

`waitpid` returns one integer `status` that packs several pieces of information:

| Test | Meaning | What we do |
|---|---|---|
| `WIFEXITED / WIFSIGNALED` | the thread ended | mark it dead, and save the exit code if it is the main thread |
| `WIFSTOPPED` and `status>>16 == PTRACE_EVENT_STOP` | our interrupt arrived | GETREGS → take the sample → CONT |
| `status>>16 == PTRACE_EVENT_CLONE` | the program created a thread [L5] | `GETEVENTMSG` gives the new tid; add it |
| `status>>16 == PTRACE_EVENT_EXEC` | the program called exec | new address space: reopen `/proc/pid/mem`, re-read maps |
| `status>>16 == 0` | a normal signal for the program (e.g. SIGINT) | **give it back**: `PTRACE_CONT(tid, sig)`. Otherwise we would swallow it |

### 2.4 Why one thread at a time?

`tracer_sample` stops one thread and calls `waitpid(tid)` for **that** thread
only. Events from other threads stay queued in the kernel until the next
`tracer_drain()`. The other threads keep running, so the program is disturbed
less.

**Pointer trap:** `handle_status` can add a thread, and `realloc` may then move
the `threads` array. That is why we keep an *index* and look the thread up
again each time, instead of keeping a `Thread *` pointer.

### 2.5 The end (`tracer_finish`)

- Launched: we started it, so we end it with `SIGKILL`, then `waitpid` until all
  threads are reaped (no zombies).
- Attached: we interrupt each thread and `PTRACE_DETACH` it. If a signal was
  waiting, we deliver it during detach. The program keeps running as if nothing
  happened. The tests check this.

---

## 3. `unwind.c`: walking the stack [L4]

With `-fno-omit-frame-pointer`, every function starts with
`push %rbp; mov %rsp,%rbp`, so the frames form a **linked list**:

```
[rbp]     = the caller's rbp    (pointer to the next node)
[rbp + 8] = the return address  (where the caller continues)
```

The loop:

```c
pcs[0] = rip;                       // where the thread is now
while (...) {
    pread(memfd, frame, 16, fp);    // frame[0] = saved rbp, frame[1] = ret
    pcs[n++] = frame[1];
    fp = frame[0];                  // go to the caller
}
```

Safety checks, so garbage can't make us loop or crash:

- `fp == 0`: the outermost frame
- `fp & 7`: not 8-byte aligned
- `fp < rsp`: below the stack pointer
- `next_fp <= fp`: frames must move *up*, because the stack grows down

**Why `pread` on `/proc/pid/mem`?** It is a file whose offset equals the
target's virtual address ("everything is a file" [L6]). `pread` takes the
offset as an argument and never moves a shared offset [L7].

### Bonus: leaf-frame recovery

GCC skips `push rbp` in **leaf** functions (functions that call nothing). So
`rbp` still points to the *caller's* frame, and the walk would skip the caller:
we would see `main > heavy_math` instead of `main > work > heavy_math`.

The `call` instruction pushed the return address, and it is usually still at
`[rsp]`. But `[rsp]` could be any data, so we **verify** it:

- A direct call is the 5 bytes `E8 <rel32>`, and its target is `ret + rel32`.
- Read the 5 bytes before the candidate. If the first is `E8` and
  `candidate + rel32` equals the start of the function we are stopped in, then
  this really is the call that entered our function.
- Random data passes with a probability of about 1 in 2^40.

If the function *did* build a frame, the normal walk finds the same address
again, so we skip the duplicate.

---

## 4. `symbols.c`: address → name

### Step 1: which file? (`/proc/pid/maps` [L4 virtual memory])

```
55d3a1c01000-55d3a1c02000 r-xp 00001000 08:01 1234  /home/u/hot
start        end          perm offset              path
```

We keep the lines with `x` (code) and search them with binary search
(the file is already sorted).

### Step 2: undo the loader's relocation [L2 loader]

The linker compiled `heavy_math` for address `0x1189`. Because of ASLR (random
load addresses), the loader put the file at a random base. So at run time the
function is at `0x55d3a1c01189`. Lecture 2 described this: "Expected address
1000, actual 5000: address-dependent references must be adjusted". We do the
reverse:

```
file_offset = runtime_addr - mapping.start + mapping.offset
link_addr   = file_offset  - segment.p_offset + segment.p_vaddr
```

### Step 3: which function? (ELF symbol table [L3])

- `mmap` the whole file [L4 file-backed mmap], then read it like an array of
  structs: `Elf64_Ehdr` → section headers → `.symtab` (or `.dynsym` if the
  file is stripped) → its string table.
- Keep only `STT_FUNC` symbols that are defined in this file. Sort them, then
  use binary search: O(log n).
- Every offset read from the file is checked with `in_file()`. A broken file
  must never make us read past the mapping, which would be a buffer over-read [L4].
- `close(fd)` right after `mmap`: the mapping stays valid on its own.
- Names are **not copied**. They point into the mapped file (zero copy).

Why `addr - 1` for return addresses? A return address points to the
instruction *after* the call. If the call was the last instruction of a
function, that address already belongs to the next function.

Libraries are cached by path: libc appears on several lines of `maps` but is
parsed once. If an address is in no known mapping (a library loaded later,
e.g. libc right after exec, or `dlopen`), we re-read `maps`, at most every 2 ms.

---

## 5. `profile.c`: hash tables [L3]

Lecture 3: the symbol table "interacts with almost every phase … access must be
constant-time … one or several hash tables are often used". We have two:

| Table | Key | Value |
|---|---|---|
| function table | name (string) | id, `self`, `total` |
| stack table | array of ids | how many samples had exactly this stack |

**Open addressing, linear probing:** `slot = hash % capacity`. If the slot is
used by another key, try `slot+1`, and so on. When the table is more than 70%
full we double it and re-insert everything. That keeps lookups at about 1–2
probes.

**Hash function: FNV-1a.** For each byte: `h ^= byte; h *= prime`. It is fast
and spreads bits well. It is *not* cryptographic. That is fine here, because
nobody attacks our table. Compare with Lab 7, where SHA-256 is needed for security.

**self vs. total:**

- `self` = samples where the function was *running* (`ids[0]`).
- `total` = samples where it was *anywhere* on the stack. With recursion
  `f > f > f`, it must count only once per sample. The **stamp** trick handles
  this: `stamp[f]` remembers the number of the last sample that counted `f`.
  This takes O(depth) time and needs no extra memory per sample.

**Interning:** turning each name into a small integer means a stack is just
an array of `uint32_t`, which is cheap to hash and compare.

---

## 6. `report.c`

- `open_memstream` gives a `FILE *` that writes into a growing buffer in
  memory. We use `fprintf` [L7 stdio], then decide where the bytes go.
  **The buffer is complete only after `fclose`**, which does the final flush.
- Flat profile: functions sorted by `self` (`qsort`).
- Hot paths: stacks sorted by count, printed root first. Very deep stacks are
  shortened in the middle.
- **Bonus, the ±95% column:** k samples out of n gives an estimate `p = k/n`,
  and the true share is within `p ± 1.96·√(p(1−p)/n)` with 95% confidence.
  With 100 samples a "50%" function could really be 40–60%.
- **Folded stacks:** `main;work;heavy_math 103` is the standard input for
  flame graphs (speedscope, flamegraph.pl).

---

## 7. `util.c`

- `write_all`: the Lecture 6 loop. A short write is not an error, so we advance
  the pointer and write the rest. On `EINTR` we retry.
- `save_atomic`: Lecture 7 durability plus atomicity, in four steps:
  1. `open(tmp, O_CREAT|O_EXCL, 0644)`: check and create in one atomic step (no TOCTOU).
  2. `write_all` then `fsync`: the data reaches the disk, not just the page cache.
  3. `rename(tmp, path)`: atomic. Readers see the old file or the new one, never half.
  4. `fsync` of the directory, so the new *name* is also durable.
- `xmalloc`: [L4] "check return values".

## 8. `main.c`: the loop

- `clock_nanosleep(..., TIMER_ABSTIME, ...)` sleeps until an **absolute** time.
  If we slept "10 ms from now", the time spent sampling would slowly shift the
  schedule.
- If we fall behind (a very slow sample), we reset `next = now` instead of
  firing many samples in a row.
- **Bonus, jitter:** each period is randomly moved by ±25% (xorshift random
  numbers). A program with a 10 ms timer can no longer line up with our
  samples. The default of 99 Hz instead of 100 Hz exists for the same reason.
- **Ctrl-C:** a `sigaction` handler sets `volatile sig_atomic_t g_stop`. This
  is the only kind of variable that is safe to write in a signal handler. We
  install it without `SA_RESTART`, so the sleep returns with `EINTR` and the
  loop notices at once. After the loop we still detach or kill properly and
  print the report.

---

## 9. Questions you may be asked (with answers)

1. **Sampling vs. instrumenting profiler?** Instrumenting (like the call counting that `gcc -pg` adds)
   adds code to every function: exact counts, but large overhead, and you must
   recompile. Sampling looks at random moments: small overhead, no recompile,
   but the results are statistical.
2. **Why 99 Hz?** It is enough samples for useful percentages, with low
   overhead, and it avoids lining up with 100 Hz timers in programs.
3. **What does `PTRACE_SEIZE` do that `PTRACE_ATTACH` doesn't?** SEIZE does not
   stop the thread, and it allows `PTRACE_INTERRUPT` (a clean, recognisable
   stop). ATTACH sends SIGSTOP, which is hard to tell apart from a real SIGSTOP.
4. **What is in `status >> 16`?** The ptrace event number (STOP, CLONE, EXEC…).
   The low bits hold the stop signal.
5. **What if we didn't re-inject signals?** The program would never receive
   them. For example, Ctrl-C would stop working on it.
6. **Why does the profile change with `-O2`?** Inlining removes functions as
   separate frames, so they disappear from the profile. Our examples use
   `noinline`.
7. **What breaks without frame pointers?** `rbp` becomes an ordinary register,
   so the walk stops early or reads garbage. Our checks stop it safely.
   Real tools then use DWARF unwind tables (`.eh_frame`).
8. **Why `[libc.so.6]` instead of names?** libc on Ubuntu keeps only `.dynsym`
   (exported names). Its internal functions have no symbols unless the debug
   package is installed.
9. **How do threads fit the lectures?** Linux uses the one-to-one model [L5].
   Every pthread is a kernel thread with its own tid, registers and stack, and
   ptrace works per thread. That is why we seize each tid and why the report
   has a thread table.
10. **What is the cost per sample?** About 20–200 µs, mostly two context
    switches (stop and resume) plus the `waitpid` round trip. The report shows
    the measured average.
11. **CPU vs. wall mode?** CPU mode only samples threads in state `R`, which
    answers "what uses the CPU". Wall mode samples everything, which answers
    "where is the time going, including waiting".
12. **Why can CPU mode still show a few `nanosleep` samples?** We read the state,
    then interrupt. The thread can go to sleep in between (a race). It's
    statistically small, and the test allows under 15%.
13. **Why `pread` instead of `lseek` + `read`?** One system call instead of two,
    and no shared offset that could race [L7 atomicity].
14. **Why is the hash table kept under 70% full?** With linear probing, probe
    chains grow quickly as the table fills. At 70% the average stays around 2 probes.
15. **What happens if the target calls `fork`?** We do not follow child
    processes (no `TRACEFORK`), so the child runs untraced. Only the original
    process is profiled.
16. **Could the profiler damage the target?** It only reads memory and
    registers. If sprof crashes in launch mode, `EXITKILL` kills the target. In
    attach mode, the kernel detaches automatically when the tracer exits.
17. **How do you know it is correct?** Our demo programs have known profiles
    (60/30/10 and 1:3 between threads). The tests check that sprof finds them.
18. **What is the folded format?** One line per unique stack, `a;b;c count`.
    Flame-graph tools turn it into a picture where width means time.

---

## 10. Demo plan for the discussion (5 minutes)

```bash
make && make test                                   # builds, 20 PASS
./sprof -- ./examples/hot                           # 60/30/10 found
./sprof -- ./examples/threads                       # per-thread table, 1:3 ratio
./examples/server & sudo ./sprof -p $! -d 3         # attach, detach
sudo ./sprof -p $(pgrep server) -d 3 --wall         # now the sleep shows
./sprof -f hot.folded -- ./examples/hot             # open hot.folded in speedscope.app
make asan && make test                              # no memory errors
```

## 11. Suggested split for presenting

| Member(s) | Part |
|---|---|
| A | `main.c` loop, jitter, signals, CLI |
| B | `tracer.c` launch (fork / pipe / dup2 / exec) and attach |
| C | `tracer.c` `handle_status`, sampling, detach |
| D | `unwind.c` frames + leaf recovery |
| E | `symbols.c` maps, relocation, ELF, mmap |
| F | `profile.c` hash tables |
| G | `report.c` + statistics + `util.c` atomic save |

Everybody should still be able to explain section 1 (the life of one sample).
