/*
 * nv2a_ptimer.h - the NV2A's PTIMER: its TIME counter and its alarm
 * interrupt, over the register aperture as plain memory.
 *
 * The XDK's D3D drives two things off the PTIMER alarm, not off the vblank:
 * D3DDevice_SetTimerCallback (a one-shot callback at a given CPU time) and,
 * in some display modes, its own vblank (CMiniport::SetVideoMode sets a
 * 16.68 or 20 ms period and the timer interrupt calls CMiniport::VBlank).
 * D3D reads TIME, adds the delay in nanoseconds, writes the low word to
 * ALARM_0 and sets PTIMER_INTR_EN_0; the alarm raises PTIMER_INTR_0, which
 * shows in PMC_INTR_0 bit 20, the NV2A's interrupt line goes up, and the
 * DPC's CMiniport::ServiceTimerInterrupt acks with PTIMER_INTR_0 = 1 and
 * calls the callback [verified: D3D 5849 library code; xemu ptimer.c for the
 * register behaviour]. Nothing here moved TIME or raised the alarm, so a title's
 * timer callback never ran at all.
 *
 * Pure apart from the register words it is given: tests/nv2a_ptimer drives
 * it against a plain buffer. kernel_bridge.c runs xbox_PtimerStep and
 * xbox_PtimerAck on the timer thread and raises the line; the ke-tick
 * thread (xbox_memory_layout.c) publishes TIME every millisecond.
 */
#ifndef XBOX_NV2A_PTIMER_H
#define XBOX_NV2A_PTIMER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Offsets in the NV2A register aperture (0xFD000000). */
#define NV2A_PMC_INTR_0_OFF     0x000100u
#define NV2A_PMC_INTR_PTIMER    (1u << 20)
#define NV2A_PTIMER_INTR_0      0x009100u
#define NV2A_PTIMER_INTR_ALARM  (1u << 0)
#define NV2A_PTIMER_INTR_EN_0   0x009140u
#define NV2A_PTIMER_TIME_0      0x009400u
#define NV2A_PTIMER_TIME_1      0x009410u
#define NV2A_PTIMER_ALARM_0     0x009420u
/* The register span the helpers touch, for a test's buffer. */
#define NV2A_PTIMER_SPAN        0x009424u

/* How far behind the clock an alarm may be written and still fire at once.
 * The hardware's comparator fires when TIME_0 reaches ALARM_0, so an alarm
 * written in the past waits for the next wrap, 4.3 s; D3D never writes one
 * there because it reads TIME exactly. Here TIME is a copy refreshed every
 * millisecond, up to a pass behind, so D3D's TIME + delay can land just
 * behind the real clock: that is fired now, not after a wrap. */
#define XBOX_PTIMER_PAST_NS     250000000u

typedef struct {
    int armed;               /* an alarm is being watched */
    uint32_t alarm;          /* ALARM_0 as last seen (bits 31:5) */
    uint64_t due_ns;         /* when it fires, on the caller's clock */
    int owned;               /* PMC_INTR_0 bit 20 is this model's (fired once) */
    uint64_t fired, acks;
} XboxPtimer;

/* TIME_0 / TIME_1 for now_ns: nanoseconds, bits 4:0 zero, 61 bits. Low word
 * first: D3D reads TIME_1, TIME_0, TIME_1 and keeps the second TIME_1. */
void xbox_PtimerPublish(volatile uint8_t *regs, uint64_t now_ns);

/* One look at the alarm at now_ns. Returns 1 when it fired: PMC_INTR_0's
 * PTIMER bit is set and the caller raises the NV2A line. *next_due_ns is
 * when to look again (0: no alarm armed). Disabled, nothing is watched; a
 * new ALARM_0 value, or the enable coming on, re-arms. After a fire the
 * next is the comparator's next match, 2^32 ns on, as on the hardware. */
int xbox_PtimerStep(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns,
                    uint64_t *next_due_ns);

/* The DPC's ack: PTIMER_INTR_0 is write-1-to-clear, and against plain
 * memory the write sets the bit, which this model never sets itself. When
 * it is there, it and PMC_INTR_0's PTIMER bit are taken down. Returns 1 for
 * an ack. Run after the DPCs, on the thread that raises the alarm, so a
 * later alarm cannot be acked by an earlier write. */
int xbox_PtimerAck(XboxPtimer *t, volatile uint8_t *regs);

/* The runtime's instance (kernel_bridge.c): whether PMC_INTR_0's PTIMER bit
 * belongs to the alarm model, so the nv2a-ack pass leaves it latched until
 * the DPC's ack, and the ke-tick thread's TIME publish. */
int xbox_PtimerOwned(void);
int xbox_PtimerOn(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NV2A_PTIMER_H */
