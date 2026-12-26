# Guest CPUs: `RECOMP_DEBUG=guest_cpus=...`

The Xbox has one CPU. Two threads of a title never run at the same instant,
and a lower-priority thread does not run while a higher-priority one is
ready. Titles lean on that without saying so. Here the title's threads are
host threads, and this switch decides how many host CPUs they may use at
once.

The threads it covers are the ones the title schedules: the main guest
thread and every `PsCreateSystemThreadEx` worker. The kernel timer thread
(DPCs, timer routines, the vblank) and the device threads (APU, OHCI,
NV2A) are left out on purpose. They stand in for interrupts and are
ordered against guest code by the one-CPU gate (`kernel_hal.c`), not by
this switch. Details and measurements are in the comment above
`xbox_GuestCpuMask` in `src/kernel/kernel_thread.c`.

## Values

| value | what happens |
|---|---|
| unset | the toolkit default: every guest thread pinned to one host core. A title can opt out with `xbox_GuestCpusDefaultUnpinned()` (Burnout 3 does on Windows); then unset means unpinned. |
| `all` | unpinned: guest threads run on every core, side by side. |
| `<n>` | pinned to core `n`, if the process may use it. |
| `token` | one guest thread runs at a time, on any core (see below). |

`guest_cpus` overrides a title's `xbox_GuestCpusDefaultUnpinned()`.
`all` and `token` are the two sides of an A/B: if a crash shows up
unpinned and never with `token`, it is in the "priority or one CPU was the
lock" class, and the fix is a lock around the structure.

## `token` on each platform

| host | how `token` holds the guest threads to one CPU |
|---|---|
| macOS | a token (`win32_compat.c`, from vyanhursky/xboxrecomp dc00f70). Every blocking primitive gives it up; a thread that waited 1 ms preempts the holder at once in the lifted code (`__TEXT,__guest`), at its next kernel call in host code. |
| Linux, Steam Deck, Android | the same token. Preemption in the lifted code needs the `guest_text` section: build the generated sources with clang and `-include templates/runtime/recomp_guest_section.h`. Without it a guest thread changes over only at kernel calls and waits, and one that spins with no kernel call keeps the token. |
| Windows | no token: the system's own blocking calls cannot give it up. `token` pins the guest threads to one core (the first even core from 2 on), the same as an unset value without the title's opt-out. The log says so once: `guest_cpus=token on Windows: the guest threads are pinned to one core`. |

The startup log names the mode:

- `guest threads take turns on one guest CPU (guest_cpus=token); preempted in the lifted code`: token with the section.
- `... no guest code section (recomp_guest_section.h), so they change over only at kernel calls and waits`: token without it.
- `guest threads on one host core (cpu N)`: pinned.
- nothing about guest threads: unpinned.

## Setting it

```
RECOMP_DEBUG=guest_cpus=token ./Takedawn ...
RECOMP_DEBUG=guest_cpus=all   ./Takedawn ...
```

`RECOMP_GUEST_CPUS=<value>` is the older spelling of the same switch.

Several `RECOMP_DEBUG` switches go in one variable, comma-separated
(`src/platform/recomp_env.h`; `RECOMP_DEBUG=help` prints the table).
Tests: `tests/guest_turn_posix` (the token), `tests/guest_section` (the
section is found).

## Priorities on the pinned core: `RECOMP_DEBUG=thread_prio=1` (Linux)

With the default pin, the guest threads share one host core under the
host's own scheduler. On Windows that scheduler honours the priorities the
title sets (`KeSetBasePriorityThread` reaches `SetThreadPriority`), so a
higher-priority thread runs first. On POSIX the priority is only recorded:
raising a thread needs privileges. So a low-priority thread that never
blocks takes an equal share of the core from the title's other threads,
where on the console it runs only while they all block. Maximum Chase's
priority -2 counting thread is the case that showed it.

`thread_prio=1` puts a guest thread the title sets to priority -2 or below
(`THREAD_PRIORITY_LOWEST`, `_IDLE`) in `SCHED_IDLE`: the host runs it only
when nothing else on the core can run. `thread_prio=2` also puts -1 at nice
10. Normal and above are left alone. `RECOMP_THREAD_PRIO=1` works too, for
scripts that set `RECOMP_DEBUG` themselves.

Lowering needs no privilege, but going back up does: without
`CAP_SYS_NICE`, a thread can leave `SCHED_IDLE` (or take its nice value back
down) only if `RLIMIT_NICE` allows nice 0 (`ulimit -e` 20; most
distributions default to 0). A thread the title raises again then stays
lowered, and the log says so once per thread (`[THREAD] ... the host keeps
it SCHED_IDLE`). The startup line says which case applies (`reversible` or
`one-way`). Off by default. `cpu=one` has its own scheduler and ignores it.

Test: `tests/thread_prio_posix`.

# One guest CPU: `RECOMP_DEBUG=cpu=one`

An opt-in second model, beside the one above (rtaranu/xboxrecomp's
scheduler, MIT; `NOTICE`). Off by default; nothing changes without it.
`RECOMP_CPU=one` is the older spelling and works too.

With it, every guest thread has a slot in a scheduler that keeps the
console's rules (`src/kernel/kernel_sched.c`): the highest-priority ready
thread runs, a 20 ms quantum among equals, wake boosts that wear off,
suspend and resume as counts. A guest thread runs guest code only while the
scheduler names it the owner (`src/kernel/kernel_cpu.c`):

- A kernel call that cannot block keeps the CPU. Waits that block, sleeps,
  file I/O and a contended critical section give it up for their length.
- The owner hands over at a safe point: a kernel call's entry and return, a
  lowered spin-wait pass, and, in code generated with `--back-edge-yield`,
  every loop back edge. Without that flag a thread that loops in guest code
  with no kernel call keeps the CPU until it makes one.
- Device interrupts (vblank, APU, OHCI) are posted to the CPU: on an idle
  CPU the posting thread runs the routine; otherwise the owner does at its
  next safe point, when the line's IRQL is above the CPU's. DPCs run where
  the level drops below DISPATCH_LEVEL. The one-CPU gate takes no lock, the
  wake hand-off (`kernel_wake.c`) is off, and `guest_cpus=token` is ignored
  (the pin still applies).
- A clock thread charges the quantum and takes the CPU from an owner that
  has sat 3 ms in a kernel call not on the blocking list, with a `[CPU]`
  line naming the ordinal.

Switches: `cpu_settle_ms` (how long a signaller waits for the threads it
woke; default 2), `cpu_dump=1` (every thread as the scheduler has it).
The `[CPU]` summary line comes beside the `[NV2A] vblank` line every 600
vblanks.

A/B: run the same build with and without the switch:

```
RECOMP_DEBUG=cpu=one ./Takedawn ...
```

Tests: `tests/kernel_sched` (the scheduler alone), `tests/cpu_one` (real
threads through the runtime's entry points), `tests/kernel_thunk_reentry`.
