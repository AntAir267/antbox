# The lockstep gate: does the game's core still do the same thing?

The maintainer's rule: a game's core (logic, physics, timing) must always match exactly;
only the visuals change. Frame dumps show what the screen did, not what the
game did. This gate checks the game itself, tick by tick: a run under a fixed
clock and a scripted pad writes a hash of the title's state at every vblank,
and two such runs are compared.

## What it does

`RECOMP_DEBUG=lockstep=1` (src/platform/host_time.h):

- **One vblank per flip released.** The guest's clock reaches the next vblank
  only when the executor holds a flip for it (`xbox_VblankWaitUntil` ->
  `xbox_TimeWarpTo`). A fast renderer does not wait for real time (it is a
  time warp); a slow one does not let the title's time run on without it.
  Each release is a *tick*.
- **The guest's clocks are a function of the ticks.** Between releases the
  clock holds still (`lockstep=1`), or runs at most to 1 ns before the next
  edge (`lockstep=2`, for a title that spins on the clock inside a frame;
  reads inside a tick then vary). rdtsc, the performance counter,
  KeTickCount, the interrupt and system times all read the one clock, from
  fixed starting values (lockstep implies `detseed`; the clocks start a day
  ahead of the host's so a slow run still has a skew that is not negative).
- **Pads latched per tick.** A `RECOMP_PAD_SCRIPT` step's time is the tick's
  time, so each press starts and ends on the same tick in every run.
- **Hold.** When nothing releases a vblank for `lockstep_hold` ms (default 500:
  a load that flips nothing, a title that waits for a vblank without a flip),
  the clock runs at the host's rate until the next release, and that tick is
  flagged `free` in the trace. Frozen boot code runs this way once.

At each release, before the clock moves, `src/platform/lockstep.c` hashes the
declared state in 4 KB chunks, once it has stopped changing (two hashes 1 ms
apart agree, up to `lockstep_settle` ms, default 20: the title's thread is then
parked in its flip; a tick that never settles is flagged `unsettled`). The
record holds only the chunks that changed since the last.

What is hashed, first match wins:

1. `RECOMP_DEBUG=lockstep_ranges=0x12000-0x34000,0x50000+0x2000`
2. ranges the title declares from its main, before its first frame:
   `xbox_LockstepDeclare(va, len, "name")` (platform/lockstep.h)
3. the XBE's `.data` and `.bss` sections (the loader names them)

A title with a better sync point than the release (the top of its main loop,
from a game-only hook) calls `xbox_LockstepHashPoint()` there; the releases
then hash nothing.

Other keys: `lockstep_trace=path` (default `lockstep.trace`),
`lockstep_ticks=n` (end the run after n ticks: the gate's route length).

## Using it

Two runs of the same build must match (the run is deterministic):

```sh
S="RECOMP_HEADLESS=1 RECOMP_PAD_SCRIPT=@route.pad"
env $S RECOMP_DEBUG=lockstep=1,lockstep_ticks=3600,lockstep_trace=a.trace ./game
env $S RECOMP_DEBUG=lockstep=1,lockstep_ticks=3600,lockstep_trace=b.trace ./game
python3 tools/lockstep/compare.py a.trace b.trace
```

Then a run before and after a change that must not touch game logic (a
renderer change, a `--plain-mem` regen, the per-thread icall trace) must match
the same way. `compare.py` prints the first record that differs, its tick, the
chunks and their guest address ranges (`--ignore LO-HI` skips a range known to
be host-dependent, `--info` describes one trace), and notes ticks flagged
`free` or `unsettled`, where a difference may be the gate's rather than the
game's. Exit 0 same, 1 different, 2 unreadable.

If two runs of one build already differ, the first differing chunk is where
to look: a global the title fills from something outside the lockstep (a
host thread's timing, a file read's completion order, an uninitialised read),
or a range to `--ignore` (D3D's own globals in `.data` follow the GPU's
progress).

## Cost

Off unless set. While off, each guest clock read costs one more load and
branch (`xbox_GuestSkewNs`, `xbox_GuestNowNs`), and each vblank one call
(`xbox_LockstepNextEdge`). On, every clock read takes a lock and each tick
hashes the declared state two or more times.

## Limits [guess until a game has run it]

- A title that waits for a vblank without a flip in flight (BlockUntilVertical
  Blank between frames) gets the hold instead of a release each time:
  slow, and flagged `free`.
- The settle test sees memory, not threads: a title thread computing for
  more than a millisecond without writing the hashed ranges can be hashed
  mid-frame. A game-only `xbox_LockstepHashPoint` is exact.
- Host threads that write guest memory on their own clock (the APU, file
  I/O completions) are not lockstepped.

Tests: `tests/lockstep` (the hash, trace writer, clock, and a simulated title
whose traces from different renderer speeds match and whose changed logic is
found at its tick), `tools/lockstep/test_compare.py`.
