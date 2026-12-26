"""
Function boundary detection for the disassembler.

Implements multi-pass function detection with confidence scoring:
1. Known addresses (entry point)
2. Standard prologues (push ebp; mov ebp, esp)
3. CC padding boundaries (CC run after ret)
4. Call targets (destinations of call instructions)
5. Cross-validation and overlap resolution
"""

import bisect
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple

from . import config
from .engine import DisasmEngine, Instruction
from .loader import BinaryImage, SectionInfo
from .xrefs import XRefTracker
from .labels import LabelManager, Label, LabelType


@dataclass
class Function:
    """A detected function with boundaries and metadata."""
    start: int
    end: int           # Address after last instruction
    name: str
    section: str = ""
    confidence: float = 0.0
    detection_method: str = ""

    # Call graph data
    calls_to: List[int] = field(default_factory=list)     # Functions this calls
    called_by: List[int] = field(default_factory=list)     # Functions that call this

    # Instruction stats
    num_instructions: int = 0
    has_prologue: bool = False

    @property
    def size(self) -> int:
        return self.end - self.start

    def to_dict(self) -> dict:
        return {
            "start": f"0x{self.start:08X}",
            "end": f"0x{self.end:08X}",
            "size": self.size,
            "name": self.name,
            "section": self.section,
            "confidence": self.confidence,
            "detection_method": self.detection_method,
            "num_instructions": self.num_instructions,
            "has_prologue": self.has_prologue,
            "calls_to": [f"0x{a:08X}" for a in self.calls_to],
            "called_by": [f"0x{a:08X}" for a in self.called_by],
        }


class FunctionDetector:
    """
    Multi-pass function boundary detector.

    Identifies function start addresses through multiple heuristics,
    then determines function boundaries by following instruction flow
    until the next function or a terminal instruction.
    """

    # Instruction budgets for probing a code pointer read out of a data
    # section; see _pass_data_ptr_targets.
    DATA_PTR_PROBE_INSNS = 64
    DATA_PTR_TABLE_PROBE_INSNS = 512
    DATA_PTR_MIN_NEIGHBOURS = 1

    def __init__(self, engine: DisasmEngine, image: BinaryImage,
                 xrefs: XRefTracker, labels: LabelManager):
        self.engine = engine
        self.image = image
        self.xrefs = xrefs
        self.labels = labels

        # Candidate function starts: address -> (confidence, method)
        self._candidates: Dict[int, Tuple[float, str]] = {}
        # Never function starts ("not_function" seed entries).
        self.not_functions: Set[int] = set()

        # Final function list
        self.functions: Dict[int, Function] = {}

        # Tail-jump targets landing inside another function: addr -> that
        # function's end. Kept out of self._candidates so they cannot truncate
        # the function they land in.
        self._alias_entries: Dict[int, int] = {}

        # --store-aliases: a code address stored into memory makes an alias
        # entry even where the code before it is not a clean start
        # (_pass_imm_ref_targets). Off by default: on MA2 and Maximum Chase
        # many such stores are push-buffer method headers, not callbacks.
        self.store_aliases = False

        # --xdk-sigs: name XDK library functions from the per-build tables in
        # xdk/ (tools/xdk/match.py) and take the byte matches as known starts.
        # Off by default until measured on every game. xdk_matches can be
        # handed in (a tools.xdk.match.Result); otherwise the pass matches the
        # image itself. xdk_build overrides the table the image's libraries pick.
        self.xdk_sigs = False
        self.xdk_build: Optional[int] = None
        self.xdk_matches = None
        # start -> signature length, the function-end check in _build_functions
        self._xdk_len: Dict[int, int] = {}
        # start -> (detector end, signature end) where they differ
        self.xdk_end_mismatch: Dict[int, Tuple[int, int]] = {}
        self.xdk_end_extended: Set[int] = set()
        self.xdk_rejected: List[str] = []

        # --harvest-code-ptrs: a code pointer read out of data that lands
        # right after a function's end becomes a start
        # (_pass_harvest_code_ptrs). Off by default until measured.
        self.harvest_code_ptrs = False
        # The starts it added, for reporting.
        self.harvested: Set[int] = set()

        # --harvest-imm-ptrs: the same rule for a code address that is an
        # instruction's immediate (`push imm32`, `mov r32, imm32`, `mov r/m32,
        # imm32`) rather than a data word (_pass_harvest_code_ptrs). Off by
        # default until measured.
        self.harvest_imm_ptrs = False
        # The starts only an immediate gave, for reporting (also in harvested).
        self.imm_harvested: Set[int] = set()
        self._imm_ptr_sites: Optional[List[Tuple[int, int]]] = None

    def detect_all(self, sections: Optional[List[SectionInfo]] = None) -> int:
        """
        Run all detection passes and build the function database.

        Args:
            sections: Sections to analyze. If None, uses all executable sections.

        Returns:
            Number of functions detected.
        """
        if sections is None:
            sections = self.image.get_code_sections()

        # Pass 1: Known addresses
        self._pass_known_addresses()

        # Pass 1b: XDK library functions named by signature (--xdk-sigs)
        self._pass_xdk_signatures()

        # Pass 2: Prologue patterns
        for sec in sections:
            self._pass_prologues(sec)

        # Pass 3: CC padding boundaries
        for sec in sections:
            self._pass_cc_boundaries(sec)

        # Pass 4: Call targets
        self._pass_call_targets(sections)

        # Pass 4b: Function addresses installed into indirect-call slots
        self._pass_indirect_call_slots()

        # Pass 5: Build functions from candidates
        self._build_functions(sections)

        # Pass 6: Tail-jump targets. A function reached only by "jmp" and never
        # by "call" is invisible to every pass above, so it is emitted as a stub
        # that returns without unwinding the frame its jumping caller built --
        # silently corrupting the simulated stack for everything upstream. Halo
        # had 127 of these; one of them (the CRT two-arg error handler) leaked
        # 0x24 bytes per call and turned a 6-iteration init loop into 21,938
        # allocations that exhausted the heap.
        #
        # Needs the bodies from pass 5 to tell a tail jump from an ordinary
        # intra-function branch, so it runs after and rebuilds. Iterate: a newly
        # found function can itself tail-jump somewhere new.
        for _round in range(8):
            before = len(self._candidates)
            if not self._pass_tail_jump_targets(sections):
                break
            print(f"  tail-jump pass {_round}: "
                  f"+{len(self._candidates) - before} standalone, "
                  f"{len(self._alias_entries)} aliases")
            self.functions.clear()
            self._build_functions(sections)

        # Function addresses taken as an immediate. Runs once, after the
        # bodies exist: the test is whether the target lands in a gap, which
        # needs the gaps to be known. One rebuild picks up what it finds.
        if self._pass_imm_ref_targets(sections):
            self.functions.clear()
            self._build_functions(sections)

        # Thread routines passed to the functions that create threads.
        if self._pass_thread_routines(sections):
            self.functions.clear()
            self._build_functions(sections)

        # A function that begins immediately after an embedded switch table.
        if self._pass_jump_table_followers(sections):
            self.functions.clear()
            self._build_functions(sections)

        # A function that begins immediately after a ret, with no padding.
        if self._pass_gap_prologues(sections):
            self.functions.clear()
            self._build_functions(sections)

        # Code pointers in data that land right after a function's end
        # (--harvest-code-ptrs). Rounds, because a start found here gives the
        # next callback packed after it the end it needs.
        for _round in range(32):
            if not self._pass_harvest_code_ptrs(sections):
                break
            self.functions.clear()
            self._build_functions(sections)

        # The tail-jump pass again: it follows only branches recursive descent
        # reaches from a known start, and the passes since (immediates, thread
        # routines, gap prologues) found starts whose tail jumps it has not
        # seen. MechAssault 2's sub_003271CB, an immediate, tail-jumps to
        # 0x0009C1D0, which nothing else reaches (census, sweep L75 follow-up).
        for _round in range(8):
            if not self._pass_tail_jump_targets(sections):
                break
            self.functions.clear()
            self._build_functions(sections)

        # Then the same for addresses that only ever exist as table entries.
        # After the immediate pass, so its results narrow the gaps first. These
        # become aliases rather than function starts, so no rebuild: aliases are
        # materialised by _build_alias_entries once boundaries are final.
        self._pass_data_ptr_targets(sections)

        # Seeds that landed inside a function rather than on its start.
        self._pass_seed_aliases()

        # Branches that leave an alias, or jump into the middle of another
        # function, need an entry at the place they land.
        self._pass_branch_alias_closure()

        self._build_alias_entries()

        self._name_xdk_constant_matches()

        # Populate call graph
        self._build_call_graph()

        return len(self.functions)

    # MSVC's alignment fillers: int3, nop, `mov edi, edi`, and `lea r, [r]`
    # in its 3-, 4-, 6- and 7-byte encodings.
    _PADDING = (bytes.fromhex("8da42400000000"), bytes.fromhex("8d9b00000000"),
                bytes.fromhex("8d642400"), bytes.fromhex("8d4900"),
                bytes.fromhex("8bff"), b"\xcc", b"\x90")

    def _skip_padding(self, addr: int, limit: int = 16) -> int:
        """First address at or after `addr` that is not alignment padding.

        Reads bytes rather than decoded instructions: after a table the
        sweep's decode is often out of phase, and an instruction that starts
        inside the table can swallow the padding."""
        data = self.image.read_bytes_at_va(addr, limit + 7) or b""
        off = 0
        while off < limit:
            for pad in self._PADDING:
                # `mov edi, edi` is also the first instruction of a hot-patch
                # function. As table padding it fills exactly two bytes up to
                # a dword boundary, so it only sits 2 bytes past one. A
                # function start is aligned, so the two never coincide.
                if pad == b"\x8b\xff" and (addr + off) % 4 != 2:
                    continue
                if data.startswith(pad, off):
                    off += len(pad)
                    break
            else:
                break
        return addr + off

    # Frame setups that end an index-table walk early: `push ebp; mov ebp,
    # esp`, with or without the hot-patch pad in front.
    _FRAME_STARTS = (bytes.fromhex("558bec"), bytes.fromhex("8bff558bec"))

    def _index_table_end(self, addr: int, arms: int) -> Optional[int]:
        """End of the byte index table at `addr` feeding `arms` dword entries,
        or None when it cannot be sized safely.

        The bound check in front of the load gives the length exactly; see
        engine.index_table_length. Without it, the entries are known only to
        be below `arms`, and the first byte that is not marks the end. That is
        safe only when no opcode that starts a function is below `arms`. For a
        switch of 16 arms or fewer it is: such bytes are `add` and `or`. For a
        larger one a walk can run into the next function. A 96-arm switch
        walks over `push ebp` (0x55) and starts the function one byte late,
        without its frame. So a large walk also stops at a frame setup or a
        known start, and otherwise is trusted only when padding or another
        dword table follows it.
        """
        data = self.image.read_bytes_at_va(addr, 1024) or b""
        length = self.engine.index_table_length(addr)
        if length is not None:
            if length == 0 or length > len(data):
                return None
            if any(b >= arms for b in data[:length]):
                return None                 # not the table the bound guards
            return addr + length
        off = 0
        stopped = False
        while off < len(data) and data[off] < arms:
            if arms > 0x0F and off and (
                    any(data.startswith(f, off) for f in self._FRAME_STARTS)
                    or addr + off in self._candidates):
                stopped = True
                break
            off += 1
        if off == 0:
            return None
        end = addr + off
        if arms <= 0x0F or stopped:
            return end
        if self._skip_padding(end) != end:
            return end
        if end % 4 == 0 and (end in self.engine.jump_tables
                             or self.engine.is_jump_table_ref(end)):
            return end
        return None

    def _past_switch_data(self, addr: int, arms: int) -> Optional[int]:
        """Skip the padding and switch tables that follow a measured table.

        The tables of several switches in one function sit together after
        its last ret. Each dword table may have a byte index table after it,
        and padding goes between them. Some dword tables have fewer than 3
        entries, so resync_jump_tables did not measure them, but a
        `jmp [reg*4 + disp]` still names them. Returns the first address past
        all of that, or None when the bytes cannot be sized.
        """
        for _ in range(16):
            addr = self._skip_padding(addr)
            if addr in self.engine.jump_tables:
                end = self.engine.jump_tables[addr]
                arms = (end - addr) // 4
                addr = end
                continue
            if self.engine.is_jump_table_ref(addr):
                section = self.image.get_section_at_va(addr)
                if section is None:
                    return None
                lo = section.virtual_addr
                hi = lo + section.virtual_size
                arms = 0
                while arms < 512:
                    value = self.image.read_u32_at_va(addr + arms * 4)
                    if value is None or not (lo <= value < hi):
                        break
                    arms += 1
                if arms == 0:
                    return None
                addr += arms * 4
                continue
            data = self.image.read_bytes_at_va(addr, 2) or b""
            # An index table: one a load names, or two bytes below `arms`
            # when nothing does. Those are a table even when no instruction
            # names them: a switch whose lowest case is not 0 folds
            # the bias into the displacement, so the reference points a few
            # bytes before the table instead of at it.
            #
            # Only for a small switch, though: a byte below `arms` has to be
            # implausible as the start of a function, and 0x0F and 0x33
            # (`movzx`, `xor eax, eax`) are not.
            if addr in self.engine.byte_tables or (
                    arms <= 0x0F and len(data) >= 2
                    and data[0] < arms and data[1] < arms):
                end = self._index_table_end(addr, arms)
                if end is None:
                    return None
                addr = end
                continue
            return addr
        return None

    def _pads_into_jump_table(self, addr: int) -> bool:
        """Is `addr` padding that runs straight into a measured switch table?"""
        tables = self.engine.jump_tables
        if not tables:
            return False
        after = self._skip_padding(addr)
        return after != addr and after in tables

    def _tail_calls_known_function(self, addr: int) -> bool:
        """Does the straight-line body at `addr` end in a direct jmp to the
        exact start of a function already built?"""
        target = self.engine.probe_tail_call(addr)
        return (target is not None and target != addr
                and target in self.functions)

    # Kernel routines that never return: a body ends at a call to one.
    NORETURN_IMPORTS = frozenset({
        "HalReturnToFirmware", "KeBugCheck", "KeBugCheckEx",
        "PsTerminateSystemThread",
    })

    def _noreturn_thunks(self) -> Set[int]:
        cached = self.__dict__.get("_noreturn_thunk_set")
        if cached is None:
            cached = self._noreturn_thunk_set = {
                ki.thunk_addr for ki in getattr(self.image, "kernel_imports", ())
                if ki.name in self.NORETURN_IMPORTS}
        return cached

    def _branch_targets(self) -> Set[int]:
        """Every address a decoded branch or a measured switch table names
        (cached per instruction count: the engine only grows)."""
        n, targets = self.__dict__.get("_branch_target_cache", (-1, None))
        if n != len(self.engine.instructions):
            targets = {i.jump_target for i in self.engine.instructions.values()
                       if i.is_branch and i.jump_target is not None}
            for tbl in self.engine.jump_tables:
                targets.update(self.engine.jump_table_entries(tbl))
            self._branch_target_cache = (len(self.engine.instructions), targets)
        return targets

    def _is_noreturn_call(self, insn: Instruction) -> bool:
        """Does the path end at this call?

        A call through a noreturn kernel import's thunk (HalReturnToFirmware,
        KeBugCheck(Ex), PsTerminateSystemThread). Or a direct call with an
        int3 right behind it that no branch reaches: MSVC emits nothing after
        a call it knows never returns (exit, _CxxThrowException, ExitThread),
        so when that call ends a function the alignment int3 follows it.
        Their own bodies read as returning; their callers say otherwise.
        After MisterAlex95/Xrecomp 96e99113 and b0eac087 (MIT; NOTICE)."""
        if not getattr(insn, "is_call", False):
            return False
        ref = getattr(insn, "memory_ref", None)
        if ref is not None and ref in self._noreturn_thunks():
            return True
        if getattr(insn, "call_target", None) is None:
            return False
        after = insn.end_address
        byte = self.image.read_bytes_at_va(after, 1)
        return byte == b"\xcc" and after not in self._branch_targets()

    def _follows_a_boundary(self, addr: int) -> bool:
        """Does a ret, an unconditional jmp or int3 padding end exactly at
        `addr`? Those are the places the previous function can stop."""
        for back in range(1, 16):
            insn = self.engine.instructions.get(addr - back)
            if insn is None or insn.end_address != addr:
                continue
            if insn.is_ret or (insn.is_jump and not insn.is_cond_jump):
                return True
            if insn.mnemonic.lower() == "int3":
                return True
        return False

    def _starts_clean(self, addr: int) -> bool:
        """Can execution only arrive at `addr` by a branch? True when the
        code before it ends in a ret, an unconditional jmp or int3, with only
        alignment padding between; when a switch table ends there; or when
        nothing before it decodes (a section start, data)."""
        a = addr
        for _ in range(16):
            prev = None
            for back in range(1, 16):
                insn = self.engine.instructions.get(a - back)
                if insn is not None and insn.end_address == a:
                    prev = insn
                    break
            if prev is None:
                return True
            if prev.is_ret or (prev.is_jump and not prev.is_cond_jump):
                return True
            if prev.mnemonic.lower() == "int3":
                return True
            if prev.is_nop or bytes.fromhex(prev.bytes_hex) in self._PADDING:
                a = prev.address
                continue
            return a in self._table_ends()
        return False

    def _table_ends(self) -> set:
        n, ends = getattr(self, "_table_end_set", (-1, None))
        if n != len(self.engine.jump_tables):
            ends = set(self.engine.jump_tables.values())
            self._table_end_set = (len(self.engine.jump_tables), ends)
        return ends

    def _switch_arms(self) -> set:
        """Every code address a measured jump table points at.

        A switch arm is code of the function that dispatches to it, and
        MSVC's memcpy keeps arms straight after a table or a ret. A start
        there clamps the function it belongs to, so neither the follower pass
        nor the gap pass starts one on an arm.
        """
        arms = set()
        for tbl in self.engine.jump_tables:
            arms.update(self.engine.jump_table_entries(tbl))
        return arms

    def _pass_jump_table_followers(self, sections: List[SectionInfo]) -> bool:
        """A function that starts right after an embedded switch table.

        MSVC parks a function's jump table after its last ret, aligned with
        int3 or `mov edi, edi`, and the linker packs the next function straight
        after the table. Nothing marks that start. _pass_cc_boundaries wants
        a ret or jmp in front of an int3 run, and finds a table instead;
        _pass_gap_prologues looks only after a ret. A function whose address
        is only ever stored into a callback slot is reached by no call or jmp
        either. BLiNX 2's 0x000AEC20 is that shape: frameless, after
        sub_000ADF80's four-entry table, and it needed a hand seed.

        The address is the first byte past the table and anything packed
        after it: padding, further dword tables, and byte index tables. It
        becomes a start when it is in a gap, is not a switch arm, and decodes
        to a terminator, the same test a realigned call target gets. The gap
        is the important test. A table in the middle of a function is followed
        by more of that function, and that function's body already covers the
        address. The data is the main risk: index tables decode as `add` and
        reach a `retf` soon enough. They are stepped over or refused, never
        probed.

        On BLiNX 2 this finds 37 starts. 35 were reachable before only as
        aliases inside a false function that _pass_gap_prologues had started
        on the `mov edi, edi` in front of a table.

        Returns whether anything was added, so the caller can rebuild.
        """
        if not self.engine.jump_tables:
            return False
        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]
        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections]

        def in_a_gap(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return not (i >= 0 and addr < bounds[i][1])

        arms = self._switch_arms()

        found = 0
        for tbl, end in sorted(self.engine.jump_tables.items()):
            addr = self._past_switch_data(end, (end - tbl) // 4)
            if addr is None or addr in arms:
                continue
            # Opcodes 0x00-0x0E are `add`, `or` and segment pushes. No function
            # starts with one, but every index table does, because its bytes
            # are small arm numbers. This catches the ones the walk above could
            # not size.
            first = self.image.read_bytes_at_va(addr, 1)
            if not first or first[0] < 0x0F:
                continue
            if addr in self._candidates or addr in self.functions:
                continue
            if not any(lo <= addr < hi for lo, hi in code_ranges):
                continue
            if not in_a_gap(addr):
                continue
            # The sweep may have decoded the tables as code and run across
            # this address. A decode that starts inside the tables says
            # nothing. One that starts before them does, as it does for an
            # immediate.
            covering = self.engine.instruction_covering(addr)
            if (covering is not None and covering.address < tbl
                    and not self.engine.probes_as_prologue(addr)):
                continue
            if not self.engine.probes_as_function_body(addr):
                continue
            if addr not in self.engine.instructions \
                    and not self.engine.decode_at(addr):
                continue
            self._add_candidate(addr, config.CONFIDENCE_CC_BOUNDARY,
                                "jump_table_follower")
            found += 1

        if found:
            print(f"  {found} function(s) found right after a switch table")
        return found > 0

    def _pass_gap_prologues(self, sections: List[SectionInfo]) -> bool:
        """A function that starts right after a ret, with no padding between.

        _pass_cc_boundaries only recognises a boundary when the compiler left
        int3 padding to the next alignment. It usually does -- but not when the
        next function happens to start on the boundary already, and then a
        clean prologue sits immediately after the previous function's ret with
        nothing to mark it.

        Nothing else covers that case either. Such a function is not a call
        target if it is only ever reached through a vtable, and the prologue
        pass looks for "push ebp; mov ebp, esp", which an FPO function like
        "sub esp, 0x18" does not have.

        Restricted to addresses in an unclaimed gap, which makes it safe by
        construction rather than by judgement: MSVC parks out-of-line tails
        after a ret too, and those look identical from here. The difference is
        that a tail belongs to the function above it, so _find_function_end has
        already walked over it and it is not in a gap. Half-Life 2 has 20 of
        these; 12 are in gaps and 8 are tails, and the gap test separates them.

        The one that mattered was 0x00476EB0, a material-system method reached
        only through a shader's vtable. Unresolved, the call was skipped rather
        than made, so eax kept a stale value that the caller then used as a
        string pointer.
        """
        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]

        def in_a_gap(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return not (i >= 0 and addr < bounds[i][1])

        # A switch arm after a ret is the next case of the function above,
        # whose dispatch reaches it through the table: a start there clamps
        # that function and leaves the arms past it owned by nothing
        # (apexJCL/xboxrecomp 804060e, 609be93, MIT: SSX 3's memcpy).
        arms = self._switch_arms()
        added = False
        for insn in list(self.engine.instructions.values()):
            if not insn.is_ret:
                continue
            nxt = insn.end_address
            if (nxt in self._candidates or nxt in self.functions
                    or nxt in arms):
                continue
            section = self.image.get_section_at_va(nxt)
            if section is None or not section.executable:
                continue
            if not in_a_gap(nxt):
                continue                    # an out-of-line tail, not a start
            # `mov edi, edi` is also what MSVC pads with to align a switch
            # table parked after the ret. Taking it for a hot-patch prologue
            # starts a function on the padding, and _find_function_end then
            # steps over the table and swallows whatever follows it: BLiNX 2's
            # sub_000AEC0E ate the frameless callback at 0x000AEC20.
            if self._pads_into_jump_table(nxt):
                continue
            # A prologue, or a whole small function.
            #
            # MSVC packs runs of constant-returning accessors -- "mov eax,
            # <address>; ret", six bytes each -- back to back with no padding,
            # and they are reached only through vtables. There is no prologue
            # to recognise because there is no frame; the entire function is
            # two instructions. Half-Life 2 has 3,147 of that exact shape, of
            # which 19 land in a gap and are found by nothing else.
            #
            # The gap restriction is what makes this safe. The same two
            # instructions appear 795 times *inside* larger functions as a
            # return path, and splitting one of those would cut a function in
            # half -- but those are covered, so they are not in a gap.
            if not (self.engine.probes_as_prologue(nxt)
                    or self.engine.probes_as_constant_stub(nxt)):
                continue
            self._add_candidate(nxt, config.CONFIDENCE_CC_BOUNDARY,
                                "gap_prologue")
            added = True

        if added:
            print("  functions recovered that follow a ret with no padding")
        return added

    def _pass_seed_aliases(self) -> None:
        """
        Turn seeded addresses that fell inside a function into alias entries.

        A seed is usually a function start the detector could not reach, but an
        indirect-branch target need not be one: Wreckless's D3DX calls
        0x0010E9C3 and 0x0010EA2D, each in the middle of a function, as
        alternate entry points that share the tail.

        Splitting the enclosing function is not an option -- that truncates the
        code the call wanted to reach. Neither is dropping it, which leaves the
        ICALL unresolved and its stub returning without the epilogue, walking
        esp off by the callee's argument bytes. An alias body, exactly as the
        tail-jump pass builds for the same shape, is callable and keeps the
        original intact.

        Runs after the bodies exist, since "inside a function" is not knowable
        before that.
        """
        seeded = sorted(addr for addr, (_conf, method) in self._candidates.items()
                        if method == "seed_vtable_thunk")
        if not seeded:
            return
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        for addr in seeded:
            if addr in self.functions:
                continue
            i = bisect.bisect_right(starts, addr) - 1
            if i < 0:
                continue
            body_start, body_end = bodies[i]
            if not (body_start < addr < body_end):
                continue
            if addr not in self._alias_entries:
                self._alias_entries[addr] = body_end

    def _add_candidate(self, addr: int, confidence: float, method: str) -> None:
        """Add a function start candidate, keeping highest confidence."""
        if addr in self.not_functions:
            return
        existing = self._candidates.get(addr)
        if existing is None or confidence > existing[0]:
            self._candidates[addr] = (confidence, method)

    def _pass_known_addresses(self) -> None:
        """Pass 1: Add known function addresses."""
        # Entry point
        self._add_candidate(
            self.image.entry_point,
            config.CONFIDENCE_KNOWN,
            "entry_point"
        )

    # XDK matches that only name a function found otherwise: constants alone
    # pick the closest unclaimed start, and an OOVPA checks a few bytes only
    XDK_NAME_ONLY = ("constants", "oovpa")

    def _pass_xdk_signatures(self) -> None:
        """Pass 1b: XDK library functions found by the signature tables.

        A byte match (or the image's own .XTLID) is as good as a known
        address: the masked bytes of the whole function and its callees'
        agree with the library it was signed from. Those become starts with
        method "xdk_sig" and their names go to the label manager. A match by
        constants alone is weaker -- it picks the closest unclaimed start --
        and so is an OOVPA (XbSymbolDatabase, a few bytes per function; its
        names are ODbL-1.0-derived), so those only name a function the other
        passes find anyway (_name_xdk_constant_matches); they never make a
        start. Where the tables and the OOVPAs disagree, neither names it.

        A match landing inside an instruction the sweep decoded is refused
        and reported: the sweep and the signature disagree on the stream, and
        a start there would clamp the function it sits in (the same guard the
        seed loop in disasm.py applies).
        """
        if not self.xdk_sigs:
            return
        if self.xdk_matches is None:
            from tools.xdk.match import match_for_detector
            self.xdk_matches = match_for_detector(self.image.raw_data,
                                                  self.xdk_build)
        res = self.xdk_matches
        for va, m in sorted(res.matches.items()):
            if m.kind != "function" or m.method in self.XDK_NAME_ONLY:
                continue
            if va in self.not_functions:
                self.xdk_rejected.append(f"{m.name} at 0x{va:08X}: not_function seed")
                continue
            if self.image.get_section_at_va(va) is None:
                continue
            if va not in self.engine.instructions:
                if self.engine.instruction_covering(va) is not None:
                    self.xdk_rejected.append(
                        f"{m.name} at 0x{va:08X}: inside a decoded instruction")
                    continue
                if not self.engine.decode_at(va):
                    self.xdk_rejected.append(f"{m.name} at 0x{va:08X}: does not decode")
                    continue
            self._add_candidate(va, max(m.confidence, config.CONFIDENCE_PROLOGUE + 0.01),
                                "xdk_sig")
            self._name_xdk(va, m)
            if m.len:
                self._xdk_len[va] = m.len

    def _name_xdk(self, va: int, m) -> None:
        sec = self.image.get_section_at_va(va)
        self.labels.add(Label(address=va, name=m.name,
                              label_type=LabelType.FUNCTION,
                              section=sec.name if sec else "",
                              confidence=m.confidence))
        f = self.functions.get(va)
        if f is not None:
            f.name = m.name

    def _name_xdk_constant_matches(self) -> None:
        """Names matched by constants alone, on functions found otherwise."""
        if not self.xdk_sigs or self.xdk_matches is None:
            return
        for va, m in self.xdk_matches.matches.items():
            if m.kind == "function" and m.method in self.XDK_NAME_ONLY and va in self.functions:
                self._name_xdk(va, m)

    def _pass_prologues(self, section: SectionInfo) -> None:
        """
        Pass 2: Scan for standard function prologues.

        Looks for: push ebp (0x55); mov ebp, esp (0x8BEC or 0x89E5)
        """
        data = self.image.get_section_data(section)
        if not data:
            return

        va_start = section.virtual_addr
        i = 0
        while i < len(data) - 2:
            # Check for push ebp; mov ebp, esp
            if data[i] == 0x55:
                if (i + 2 < len(data) and
                        data[i + 1] == 0x8B and data[i + 2] == 0xEC):
                    addr = va_start + i
                    # Verify this address has a decoded instruction
                    if addr in self.engine.instructions:
                        self._add_candidate(
                            addr,
                            config.CONFIDENCE_PROLOGUE,
                            "prologue"
                        )
                    i += 3
                    continue
                elif (i + 2 < len(data) and
                      data[i + 1] == 0x89 and data[i + 2] == 0xE5):
                    addr = va_start + i
                    if addr in self.engine.instructions:
                        self._add_candidate(
                            addr,
                            config.CONFIDENCE_PROLOGUE,
                            "prologue_alt"
                        )
                    i += 3
                    continue
            i += 1

    def _pass_cc_boundaries(self, section: SectionInfo) -> None:
        """
        Pass 3: Find function boundaries at CC padding.

        Pattern: ret instruction, followed by one or more 0xCC bytes,
        followed by the start of the next function.
        """
        data = self.image.get_section_data(section)
        if not data:
            return

        va_start = section.virtual_addr
        i = 0

        while i < len(data):
            # Look for CC padding runs
            if data[i] == config.CC_PADDING:
                cc_start = i
                while i < len(data) and data[i] == config.CC_PADDING:
                    i += 1

                cc_run_length = i - cc_start

                if cc_run_length >= config.MIN_CC_RUN and i < len(data):
                    # Check what the CC run interrupts.
                    #
                    # A `ret` is the obvious terminator, but a tail call ends a
                    # function just as completely: MSVC turns "return f(x)" into
                    # a bare `jmp f` and pads to the next boundary exactly as it
                    # would after a `ret`. Only accepting `ret` left the
                    # function before such a jmp running on through the padding
                    # and swallowing the next function whole -- and a vtable
                    # slot pointing into the middle of that merged range then
                    # has no function to resolve to, so the indirect call is
                    # skipped at runtime rather than made.
                    #
                    # The back-scan has to reach 5 bytes for `jmp rel32`; at 3
                    # it could not have seen one even if it had looked. Only
                    # instructions the sweep actually decoded at that address
                    # are considered, so this cannot invent a misaligned one.
                    before_addr = va_start + cc_start
                    found_ret = False
                    for check_offset in range(1, 8):
                        check_addr = before_addr - check_offset
                        insn = self.engine.get_instruction(check_addr)
                        if (insn and insn.end_address == before_addr
                                and (insn.is_ret or insn.is_jump
                                     or self._is_noreturn_call(insn))):
                            found_ret = True
                            break

                    if found_ret:
                        next_addr = va_start + i
                        # After a noreturn call the int3 is padding only
                        # when nothing branches past it: `jz over; call
                        # exit; int3; over:` goes on in the same body.
                        if (not insn.is_ret and not insn.is_jump
                                and next_addr in self._branch_targets()):
                            next_addr = None
                        if (next_addr is not None
                                and next_addr in self.engine.instructions):
                            self._add_candidate(
                                next_addr,
                                config.CONFIDENCE_CC_BOUNDARY,
                                "cc_boundary"
                            )
            else:
                i += 1

    def _direct_jmp_target(self, addr: int) -> Optional[int]:
        """Where a `jmp rel32` / `jmp rel8` at addr goes, read from the bytes
        (the sweep may not have decoded addr), or None."""
        sec = self.image.get_section_at_va(addr)
        if sec is None or not sec.executable:
            return None
        # By address, not name: a title can carry several sections of one
        # name (Bink's four BINKYUY2 in MechAssault 2 and Test Drive 2002).
        cache = self.__dict__.setdefault("_jmp_sec_bytes", {})
        data = cache.get(sec.virtual_addr)
        if data is None:
            data = cache[sec.virtual_addr] = self.image.get_section_data(sec)
        o = addr - sec.virtual_addr
        if o + 2 <= len(data) and data[o] == 0xEB:
            rel = data[o + 1] - 0x100 if data[o + 1] & 0x80 else data[o + 1]
            return (addr + 2 + rel) & 0xFFFFFFFF
        if o + 5 <= len(data) and data[o] == 0xE9:
            rel = int.from_bytes(data[o + 1:o + 5], "little", signed=True)
            return (addr + 5 + rel) & 0xFFFFFFFF
        return None

    def _pass_call_targets(self, sections: List[SectionInfo]) -> None:
        """
        Pass 4: Add destinations of direct call instructions as function starts.
        """
        # Build set of valid code ranges
        code_ranges = set()
        for sec in sections:
            for addr in range(sec.virtual_addr,
                              sec.virtual_addr + sec.virtual_size):
                code_ranges.add(addr)

        call_targets = list(self.engine.get_call_targets())
        # A call target that is only a direct jmp (an import-style thunk:
        # XAPI's XInitDevices is `jmp USBD_Init`) makes the jmp's target a
        # call target too. In XPP the real body can sit right after a
        # descriptor table the sweep walked as code, out of phase; BLACK's
        # 0x0027D058 became an unresolved stub that way. Only targets reached
        # like this are decoded, so XPP's data stays undecoded.
        seen = set(call_targets)
        for target in list(call_targets):
            t = target
            for _hop in range(4):
                t = self._direct_jmp_target(t)
                if t is None or t in seen:
                    break
                seen.add(t)
                # Only where the sweep stepped over the target: a jmp into a
                # body the sweep decoded is left to the tail-jump pass (an
                # entry `jmp` to a rotated loop test must not split its
                # function). The realign below still wants a function body.
                if t not in self.engine.instructions:
                    call_targets.append(t)
        realigned = unaligned = 0
        for target in call_targets:
            section = self.image.get_section_at_va(target)
            if not (section and section.executable):
                continue
            # A direct call to an executable address is the strongest evidence
            # of a function start there is -- stronger than a prologue match,
            # which is a guess about bytes. It used to be discarded whenever the
            # linear sweep had stepped over that exact address, which happens
            # wherever the sweep passes through data and comes out of phase.
            # Decode there instead of dropping the candidate; see
            # Engine.decode_at. On Halo 2276 this is 46 functions that were
            # becoming `g_esp += 4` no-op stubs.
            if target not in self.engine.instructions:
                # Manufacturing an instruction here is creating evidence, not
                # reading it, so require corroboration: the bytes there have to
                # decode as a function body, reaching a ret or a tail jump
                # without hitting something undecodable. A call operand read
                # out of data usually does not.
                #
                # Alignment used to be the corroboration. It is a weaker test
                # in both directions, and it silently dropped Wreckless's
                # _mtinitlocks at 0x000F211A -- a CRT function packed right
                # after a jump table at no alignment at all. Stubbed out, it
                # left the lock table all zeroes, and _lock(_LOCKTAB_LOCK)
                # recursed into _mtinitlocknum until the stack overflowed.
                # Targets that already decoded are untouched -- pre-existing
                # behaviour.
                if not self.engine.probes_as_function_body(target):
                    unaligned += 1
                    continue
                if self.engine.decode_at(target):
                    realigned += 1
                else:
                    continue  # genuinely undecodable: not code
            self._add_candidate(
                target,
                config.CONFIDENCE_CALL_TARGET,
                "call_target"
            )
        if realigned or unaligned:
            print(f"  Realigned {realigned} call targets the sweep stepped over"
                  f" ({unaligned} rejected: bytes do not decode as a function)")

    def _pass_indirect_call_slots(self) -> None:
        """
        Pass 4b: An immediate written into a memory slot that is elsewhere the
        operand of an indirect call is a function address.

        A function whose address is only ever taken -- never the operand of a
        direct call, never the target of a jump -- is invisible to every other
        pass. It gets no dispatch entry, and every indirect call to it lands on
        a target the recompiler cannot resolve.

        Only immediates stored into a slot something actually calls through
        count. That is the whole of the evidence: the value is provably used as
        a call target. Promoting every in-image immediate would drag in string
        and table addresses, and a spurious start inside a real function
        truncates it, which is worse than missing one.

        Wreckless: `mov dword ptr [0x1D1938], 0xF643B` installs the
        InitializeCriticalSectionAndSpinCount fallback thunk, which
        `call dword ptr [0x1D1938]` six instructions later invokes. Unresolved,
        the call returned 0, _mtinitlocks read that as failure and bailed after
        lock 0, and _lock(_LOCKTAB_LOCK) then recursed through _mtinitlocknum
        until the stack overflowed.
        """
        slots = set(self.engine.get_indirect_call_refs())
        if not slots:
            return
        found = 0
        for insn in list(self.engine.instructions.values()):
            if insn.memory_ref not in slots or insn.imm_ref is None:
                continue
            target = insn.imm_ref
            section = self.image.get_section_at_va(target)
            if not (section and section.executable):
                continue
            if target not in self.engine.instructions:
                if not self.engine.probes_as_function_body(target):
                    continue
                if not self.engine.decode_at(target):
                    continue
            self._add_candidate(
                target,
                config.CONFIDENCE_CALL_TARGET,
                "indirect_call_slot"
            )
            found += 1
        if found:
            print(f"  {found} function address(es) installed into"
                  f" indirect-call slots")

    @staticmethod
    def _stores_imm_to_memory(insn) -> bool:
        """`mov dword ptr [...], imm32` (C7 /0 with a memory ModRM)."""
        raw = bytes.fromhex(insn.bytes_hex)
        i = 0
        while i < len(raw) and raw[i] in (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65):
            i += 1                      # segment override
        return (insn.mnemonic.lower() == "mov" and i + 1 < len(raw)
                and raw[i] == 0xC7 and (raw[i + 1] >> 6) != 3
                and (raw[i + 1] >> 3) & 7 == 0)

    @staticmethod
    def _imm32_ptr_form(insn) -> bool:
        """`push imm32` (68), `mov r32, imm32` (B8+r) or `mov r/m32, imm32`
        (C7 /0): the forms that move an address around as a value. Not an
        operand-size prefix (a 16-bit immediate), and not the arithmetic and
        compare forms, whose immediates are sizes, masks and IDs far more
        often than code."""
        raw = bytes.fromhex(insn.bytes_hex)
        i = 0
        while i < len(raw) and raw[i] in (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65):
            i += 1                      # segment override
        if i >= len(raw):
            return False
        op = raw[i]
        if op == 0x68 or 0xB8 <= op <= 0xBF:
            return True
        return op == 0xC7 and i + 1 < len(raw) and (raw[i + 1] >> 3) & 7 == 0

    def _imm_ptr_sites_list(self) -> List[Tuple[int, int]]:
        """(instruction address, immediate) for every instruction of the
        sweep in an _imm32_ptr_form whose immediate is an image address.
        Collected once: the sweep's instructions do not change between
        harvest rounds, only which of them a function covers."""
        if self._imm_ptr_sites is None:
            self._imm_ptr_sites = [
                (insn.address, insn.imm_ref)
                for insn in self.engine.instructions.values()
                if insn.imm_ref is not None and self._imm32_ptr_form(insn)]
        return self._imm_ptr_sites

    def _on_body_stream(self, start: int, target: int,
                        max_insns: int = 65536) -> bool:
        """Is target an instruction boundary of the straight decode from
        start? Stepping by instruction length from the body's first byte
        must land on it exactly; a gap in the decode (an embedded table)
        is a refusal."""
        addr = start
        for _ in range(max_insns):
            if addr >= target:
                return addr == target
            insn = self.engine.instructions.get(addr)
            if insn is None:
                return False
            addr = insn.end_address
        return False

    def _pass_imm_ref_targets(self, sections: List[SectionInfo]) -> bool:
        """
        An immediate that points into unclaimed executable bytes and decodes as
        a whole function body is a function whose address was taken.

        _pass_indirect_call_slots already promotes an immediate stored into a
        slot that something calls through by name. That is the strong evidence,
        and it misses the ordinary C++ case entirely: a function pointer written
        into an object field and later invoked as `call dword ptr [reg]` has no
        fixed slot to match against.

        Half-Life 2's CUtlRBTree constructor does exactly that --
        `mov dword ptr [esi], 1D0F8h` installs the comparator, and the tree
        calls it through `this`. Both of its comparators sat in a 42-byte hole
        between two detected functions, so neither existed. Every tree search
        called an address the recompiler could not resolve, got 0 back, and
        descended into a node that was never there.

        The evidence here is weaker than a named slot, so the filter carries the
        weight, and it is the *gap* that does most of the work: the target has
        to land in executable bytes that no function already covers, and decode
        from there to a ret or a tail jump without hitting anything invalid. A
        string or table address fails the decode; an offset into a real function
        fails the gap. A spurious start inside a function would truncate it,
        which is worse than missing one -- hence testing coverage rather than
        just membership.

        Runs after _build_functions for that reason, and returns whether it
        added anything so the caller can rebuild.
        """
        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]

        def inside_a_function(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return i >= 0 and addr < bounds[i][1]

        # Collect distinct targets first. The instruction dict holds millions of
        # entries and the same address is taken over and over, so probing per
        # instruction rather than per address is the difference between seconds
        # and not finishing.
        # Only the sections actually being analysed as code. An XBE marks
        # .rdata and .data executable, so `section.executable` alone lets a
        # string or a vtable through -- and .rdata disassembles happily into
        # bound/popal/arpl, which then fails to compile. The caller's section
        # list is the real answer to "is this code".
        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections]

        def in_code_section(addr: int) -> bool:
            return any(lo <= addr < hi for lo, hi in code_ranges)

        targets = set()
        inside = set()
        stored = set()
        for insn in self.engine.instructions.values():
            target = insn.imm_ref
            if target is None or target in self.functions:
                continue
            if not in_code_section(target):
                continue
            if inside_a_function(target):
                inside.add(target)
                if self._stores_imm_to_memory(insn):
                    stored.add(target)
                continue
            targets.add(target)

        # Inside a function: an alias, never a start. A function that ends
        # in a ret and nop padding runs on into the next one when only int3
        # runs split bodies (_pass_cc_boundaries), and a routine taken only as
        # an immediate there was lost. Test Drive (2002) passes its thread
        # routines to CreateThread as `push imm32` (0x0004B700, its stream
        # service loop, among six), and the thread found nothing to run and
        # ended; 97 of the 475 starts Midtown Madness 3 had to seed follow
        # nop padding the same way. An alias shares the enclosing end and
        # cannot clamp anyone (as _pass_data_ptr_targets' do), so the same
        # evidence a start needs is enough: a clean start (only a ret, jmp or
        # int3 and padding before it) on an instruction the sweep decoded,
        # probing as a body.
        aliased = 0
        for target in sorted(inside):
            if target in self._alias_entries:
                continue
            if target not in self.engine.instructions:
                continue
            j = bisect.bisect_right(starts, target) - 1
            if j < 0 or not bounds[j][0] < target < bounds[j][1]:
                continue
            # A code address the guest stores into memory, `mov [esi+0x10],
            # imm32`, is a callback being installed into a struct or vtable
            # slot that is later called through: the guest's own evidence,
            # and it lands where the compiler put the code, often mid-body
            # (Halo 2's 0x310389; AlexXT/XboxXBERecomp fecb7db, 5c6c3f5,
            # cc510ae, MIT). An alias cannot clamp the body it sits in, so
            # the clean-start test is dropped for a store -- but only on an
            # instruction of the body's own decode stream, so an integer
            # that happens to land mid-instruction or in an overlapping
            # decode never makes an entry.
            if not (self._starts_clean(target)
                    or (self.store_aliases and target in stored
                        and self._on_body_stream(bounds[j][0], target))):
                continue
            if self.engine.reads_flags_on_entry(target):
                continue
            if not (self.engine.probes_as_returning_body(target)
                    or self.engine.probes_as_vcall_thunk(target)
                    or self._tail_calls_known_function(target)):
                continue
            self._alias_entries[target] = bounds[j][1]
            aliased += 1
        if aliased:
            print(f"  {aliased} immediate(s) inside a function taken as an alias entry")

        found = 0
        for target in sorted(targets):
            # Nothing may run into it. Code reached by falling through from the
            # instruction before is the middle of a function, however well the
            # bytes from there probe: an immediate is any constant at all, and
            # this pass runs before the bodies reached only through pointers
            # exist, so the gap test cannot see them. Wreckless lost a 3.5 KB
            # vtable method this way (0x0007F290): the constants 0x7FFFF and
            # 0x80000 landed on its "push ebp" and the "add ecx" after it, and
            # its branches to the shared epilogue beyond them became empty
            # stubs; and 113178 (0x1BA1A) cut a callback in the same pass that
            # found it, so two of its returns were stubs too.
            if not self._starts_clean(target):
                continue
            # No function begins by reading flags: no caller hands it any.
            # _starts_clean already refuses the jcc straight after another
            # body's cmp; this is the one that cannot see the compare -- a
            # block MSVC moved out of line after a jmp or ret, entered only
            # by branches from code that set the flags (spriteice 3d838fd:
            # JSRF's IOCTL code 0x74004 named such a jne).
            if self.engine.reads_flags_on_entry(target):
                continue
            # An immediate alone cannot justify splitting an instruction the
            # sweep already decoded. It may be an integer constant that happens
            # to fall in an as-yet unclaimed code gap. Keep the same prologue
            # exception as explicit seeds so an out-of-phase sweep can recover.
            if (self.engine.instruction_covering(target) is not None
                    and not (self.engine.probes_as_prologue(target)
                             or self.engine.probes_as_constant_stub(target)
                             or self.engine.probes_as_vcall_thunk(target))):
                continue
            # A ret, not merely a terminator: an immediate is weak evidence,
            # so the probe has to reject data that happens to disassemble. The
            # cap also keeps a wrong guess from walking the rest of the section.
            # ...or a virtual-call thunk, which never reaches a ret: it
            # dispatches through the vtable and is gone. Those are taken by
            # address and passed around as values, so an immediate is exactly
            # how they show up.
            #
            # ...or a body that ends by tail-jumping to the exact start of a
            # known function. "return f(...)" compiles to that, and so does
            # every C++ EH handler thunk, `mov eax, <FuncInfo>; jmp
            # __CxxFrameHandler`, whose address the function's SEH prologue
            # pushes as an immediate. A stray jmp decoded out of data almost
            # never lands precisely on a function start, so the destination is
            # the corroboration the missing ret would have been. BLiNX 2 lost
            # three such thunks and a frameless 79-byte callback this way.
            if not (self.engine.probes_as_returning_body(target)
                    or self.engine.probes_as_vcall_thunk(target)
                    or self._tail_calls_known_function(target)):
                continue
            if target not in self.engine.instructions:
                if not self.engine.decode_at(target):
                    continue
            self._add_candidate(target, config.CONFIDENCE_IMM_REF,
                                "imm_ref_target")
            found += 1

        if found:
            print(f"  {found} function address(es) taken as an immediate")
        return found > 0 or aliased > 0

    def _pass_thread_routines(self, sections: List[SectionInfo]) -> bool:
        """
        A thread's start routine, pushed as an argument to the function that
        creates the thread (and an interrupt, DPC or APC routine, pushed to
        KeInitializeInterrupt, KeInitializeDpc, KeInitializeApc or
        NtQueueApcThread).

        _pass_imm_ref_targets wants a body that reaches a ret in a straight
        line, and a thread routine is a loop: its back jmp comes before any
        ret. Test Drive (2002) passes six such routines to CreateThread
        (0x0004B700, its stream service loop, among them) and nothing found
        them, so each thread ended at once and the game waited on it forever
        [verified: TD2002's scan and run, 2026-11-30].

        The argument is better evidence than any immediate. The functions that
        create threads are the ones that call PsCreateSystemThread(Ex) (XAPI's
        CreateThread among them), plus small wrappers around those; an
        address pushed in the few instructions before a call to one of them,
        landing on a clean start in code, is a routine. A start in a gap, an
        alias inside a body (it then shares the body's end).
        """
        # And the routines a kernel object is initialised with: D3D's GPU
        # interrupt routine is only a push before KeInitializeInterrupt, and
        # without it BlockUntilVerticalBlank waited forever after the first
        # flip ("[NV2A] vblank -> ISR not callable"; TD2002's 0x000B5DC0 and
        # 0x000F0430, MM3's 0x00348000, all seeded by hand).
        thunks = {ki.thunk_addr for ki in getattr(self.image, "kernel_imports", ())
                  if ki.name in ("PsCreateSystemThreadEx", "PsCreateSystemThread",
                                 "KeInitializeInterrupt", "KeInitializeDpc",
                                 "KeInitializeApc", "NtQueueApcThread")}
        if not thunks:
            return False
        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]

        def owner(addr: int) -> Optional[int]:
            i = bisect.bisect_right(starts, addr) - 1
            return bounds[i][0] if i >= 0 and addr < bounds[i][1] else None

        calls = [i for i in self.engine.instructions.values() if i.is_call]
        creators = {owner(i.address) for i in calls if i.memory_ref in thunks}
        creators.discard(None)
        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections]

        def in_code(addr: int) -> bool:
            return any(lo <= addr < hi for lo, hi in code_ranges)

        def before(addr: int):
            for back in range(1, 16):
                insn = self.engine.instructions.get(addr - back)
                if insn is not None and insn.end_address == addr:
                    return insn
            return None

        def pushes_before(call_insn):
            """The (up to 8) instructions before a call, nearest first."""
            out, a = [], call_insn.address
            for _ in range(8):
                prev = before(a)
                if prev is None:
                    break
                out.append(prev)
                a = prev.address
            return out

        def forwards_an_argument(call_insn) -> bool:
            """Does a push before the call hand on the caller's own stack
            argument (`push [ebp+n]` / `push [esp+n]`)?"""
            for prev in pushes_before(call_insn):
                if prev.mnemonic.lower() != "push":
                    continue
                op = prev.op_str.replace(" ", "")
                if op.startswith("dwordptr[ebp+") or op.startswith("dwordptr[esp+"):
                    return True
            return False

        def small(f: int) -> bool:
            end = bounds[bisect.bisect_right(starts, f) - 1][1]
            return end - f <= 0x200

        # Wrappers, kept small: a big function that calls CreateThread itself
        # pushes its routine right there, at a call already counted. The
        # first level as before; deeper ones only when the wrapper hands on
        # an argument of its own (XAPI's CreateThread under a title's own
        # thread helper under another; after MisterAlex95/Xrecomp 55e7cfa7,
        # MIT; NOTICE).
        wrappers = set()
        level = set(creators)
        for depth in range(4):
            found_level = set()
            for i in calls:
                if i.call_target in level:
                    f = owner(i.address)
                    if (f is not None and f not in creators and f not in wrappers
                            and small(f)
                            and (depth == 0 or forwards_an_argument(i))):
                        found_level.add(f)
            if not found_level:
                break
            wrappers |= found_level
            level = found_level
        targets_of = creators | wrappers

        routines = set()
        for i in calls:
            if not (i.call_target in targets_of or i.memory_ref in thunks):
                continue
            window = pushes_before(i)
            for k, prev in enumerate(window):
                if prev.mnemonic.lower() != "push":
                    continue
                if prev.imm_ref is not None and in_code(prev.imm_ref):
                    routines.add(prev.imm_ref)
                    continue
                # push reg, after mov reg, offset routine
                reg = prev.op_str.strip()
                for load in window[k + 1:]:
                    if load.op_str.replace(" ", "").startswith(reg + ","):
                        if (load.mnemonic.lower() == "mov"
                                and load.imm_ref is not None
                                and in_code(load.imm_ref)):
                            routines.add(load.imm_ref)
                        break

        found = aliased = 0
        for target in sorted(routines):
            if target in self.functions or target in self._alias_entries:
                continue
            if target not in self.engine.instructions and not self.engine.decode_at(target):
                continue
            if not self._starts_clean(target):
                continue
            if not self.engine.probes_as_function_body(target):
                continue
            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bounds[j][0] < target < bounds[j][1]:
                self._alias_entries[target] = bounds[j][1]
                aliased += 1
            else:
                self._add_candidate(target, config.CONFIDENCE_IMM_REF,
                                    "thread_routine")
                found += 1
        if found or aliased:
            print(f"  {found + aliased} thread routine(s) from the calls that create threads"
                  f" ({len(creators)} creators, {len(wrappers)} wrappers)")
        return found + aliased > 0

    def _pass_tail_jump_targets(self, sections: List[SectionInfo]) -> bool:
        """
        Pass 6: Add the target of every unconditional jmp that leaves the body
        of the function containing it.

        Deliberately NOT conditional branches. A jcc is not a terminator, so a
        jcc target past the end of its own function almost always means the
        body was measured short, not that a function starts there -- and
        registering it splits the function instead of extending it. Tried on
        Halo 2276: +15 functions, but two of them landed inside an existing
        body and a third function lost 0xA0 bytes off its end.

                Returns True if any new candidate was added.
        """
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        added = False
        # A measured range can hold inline data and padding the sweep decoded
        # into branch shapes. Follow only branches reachable from an entry, a
        # switch arm or an alias (after MisterAlex95/Xrecomp afb99af0, MIT;
        # NOTICE).
        reachable = self._reachable(sections)

        for insn in list(self.engine.instructions.values()):
            if insn.address not in reachable:
                continue
            if not insn.is_jump or insn.is_cond_jump:
                continue
            target = insn.jump_target
            if target is None or target in self._candidates:
                continue

            # The jump is a tail jump only if it leaves its own function.
            i = bisect.bisect_right(starts, insn.address) - 1
            if i < 0:
                continue
            body_start, body_end = bodies[i]
            if insn.address >= body_end:
                continue            # not inside any known function
            if body_start <= target < body_end:
                continue            # ordinary intra-function branch

            section = self.image.get_section_at_va(target)
            if section is None or not section.executable:
                continue

            # Does the target land inside some *other* function? The CRT does
            # this constantly -- _startOneArgErrorHandling jumps into the middle
            # of _startTwoArgErrorHandling to share its tail. Registering that
            # address as an ordinary candidate would truncate the function it
            # lands in, breaking the very code it wanted to reach. Record it as
            # an alias entry instead: same end address, translated separately.
            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bodies[j][0] < target < bodies[j][1]:
                if target not in self.engine.instructions:
                    continue
                if target not in self._alias_entries:
                    self._alias_entries[target] = bodies[j][1]
                    added = True
                continue

            # A reachable tail jump into a gap the sweep decoded out of phase:
            # decode there, when the bytes read as a body. Only in a gap,
            # never inside another body (after MisterAlex95/Xrecomp
            # 2674824f, MIT; NOTICE). The old decode stays, as decode_at
            # always leaves overlaps.
            if target not in self.engine.instructions:
                if not self.engine.probes_as_function_body(target):
                    continue
                if not self.engine.decode_at(target):
                    continue

            self._add_candidate(target, config.CONFIDENCE_TAIL_JUMP,
                                "tail_jump_target")
            added = True

        added = self._pass_cond_branch_orphans(bodies, starts, reachable) or added
        return added

    def _reachable(self, sections: List[SectionInfo]) -> Set[int]:
        """Instructions reachable from every function start, alias entry
        and measured switch arm (engine.recursive_descent)."""
        entries = list(self.functions) + list(self._alias_entries)
        for table in self.engine.jump_tables:
            entries.extend(self.engine.jump_table_entries(table))
        return self.engine.recursive_descent(entries, [
            (sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
            for sec in sections])

    def _pass_data_ptr_targets(self, sections: List[SectionInfo]) -> bool:
        """
        A code pointer stored in a data section is a function whose address is
        only ever taken at run time.

        _pass_imm_ref_targets catches an address that appears as an immediate in
        code. It cannot catch one that only ever exists as a *value in a table*
        -- a vtable the compiler emitted into .rdata, a callback array, a
        dispatch table. RTTI recovery covers vtables belonging to polymorphic
        classes; nothing covers the rest.

        Half-Life 2 shows why that matters. Its boot reached module loading and
        then stopped on one unresolved indirect call after another --
        0x00427F80, 0x005AC780, 0x00581CC0 -- each a clean function reached
        through a table, each found only by running the title and reading the
        indirect-call feedback. There are 4,892 of them in this binary.

        Same filter as the immediate pass, and the gap does the same work: the
        target must land in executable bytes no function already covers, and
        must decode to a ret. A data word that happens to fall in a code
        section's range fails the decode; an offset into a real function fails
        the gap.
        """
        # A library's own data section can be disassembled as code -- the XBE
        # marks nearly every section executable and only the conventional PE
        # names are excluded (loader.DATA_SECTION_NAMES) -- but its tables are
        # still tables. Midtown Madness 3's BINKDATA holds 110 pointers to Bink
        # functions nothing else names, and skipping it as "code" lost every
        # one [verified: MM3 seed list against default.xbe, 2026-11-25]. Scan
        # such sections, and never take a target inside one.
        data_named = self._data_named

        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections if not data_named(sec.name)]
        code_names = {sec.name for sec in sections if not data_named(sec.name)}

        def in_code_section(addr: int) -> bool:
            return any(lo <= addr < hi for lo, hi in code_ranges)

        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]

        def inside_a_function(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return i >= 0 and addr < bounds[i][1]

        # Deliberately NOT filtering out targets inside a function. That guard
        # belongs to the immediate pass, which creates function *starts* and
        # would split whatever it landed in. This pass creates aliases, and
        # inside-a-function is precisely what an alias is for: an alternate
        # entry point sharing the enclosing body.
        #
        # It matters. MSVC merges runs of tiny C++ constructor thunks into one
        # body -- sub_005C10D6 covers 2,246 bytes of them -- so 45 of Half-Life
        # 2's static initialisers are addresses inside another function and
        # nowhere else. Excluding them left those constructors with no body at
        # all, and _initterm silently skipped every one.
        targets = set()
        # Where each target was read, for the table-context test below.
        seen_at: Dict[int, List[Tuple[bytes, int]]] = {}
        for sec in self.image.sections:
            data = self.image.get_section_data(sec)
            if not data:
                continue
            if sec.name in code_names:
                # A library's tables can sit in its own code section: XDK
                # 4361's D3D keeps its device method tables in D3D, and
                # Test Drive (2002) reached 20 of them only by pointer, which
                # nothing found [verified: TD2002's observed seeds, stored in
                # D3D and XPP, 2026-11-30]. Code is not a table, so only
                # aligned runs of three or more code pointers, in bytes no
                # function covers. And only what lands on a function start
                # or in a gap: a switch's jump table sits in code after its
                # function too, and its entries are case labels inside that
                # body, not entry points (taking them added ~950 aliases to
                # MM3, nearly all mid-function).
                base = sec.virtual_addr
                run = []

                def take(r):
                    if len(r) < 3:
                        return
                    for o, v in r:
                        if v in self.functions or not inside_a_function(v):
                            targets.add(v)
                            seen_at.setdefault(v, []).append((data, o))

                for off in range(0, len(data) - 3, 4):
                    value = int.from_bytes(data[off:off + 4], "little")
                    if in_code_section(value) and not inside_a_function(base + off):
                        run.append((off, value))
                        continue
                    take(run)
                    run = []
                take(run)
                continue
            for off in range(0, len(data) - 3, 4):
                value = int.from_bytes(data[off:off + 4], "little")
                if in_code_section(value):
                    targets.add(value)
                    seen_at.setdefault(value, []).append((data, off))

        def known_neighbours(target: int) -> int:
            """Known function starts beside `target` in its own table.

            Walks out from each place the target was stored, through the
            contiguous run of code pointers it sits in, up to four entries
            each way."""
            best = 0
            for data, off in seen_at.get(target, ()):
                n = 0
                for step in (-4, 4):
                    pos = off + step
                    for _ in range(4):
                        if not (0 <= pos <= len(data) - 4):
                            break
                        value = int.from_bytes(data[pos:pos + 4], "little")
                        if not in_code_section(value):
                            break
                        if value in self.functions and value not in \
                                self._alias_entries:
                            n += 1
                        pos += step
                best = max(best, n)
            return best

        # Alias entries, not candidates.
        #
        # Registering these as function starts measurably hurt: Half-Life 2
        # went from 5,305 constructors to 5,260 and from 1 clobbered
        # callee-saved register to 13, and the generated code shrank by 70%.
        # A start inside a gap does not truncate an already-measured body, but
        # it does stop its neighbour *extending* into that gap on the rebuild,
        # and plenty of bodies legitimately reach past their first measurement
        # via an out-of-line tail.
        #
        # An alias is the whole point: a callable entry that shares the
        # enclosing extent, built after every boundary is fixed, so it cannot
        # clamp anyone. Exactly what the tail-jump pass does for the same shape.
        # By address, not name (several sections can share one, as in
        # _direct_jmp_target).
        section_end = {}
        for sec in sections:
            section_end[sec.virtual_addr] = sec.virtual_addr + sec.virtual_size

        found = 0
        for target in sorted(targets):
            if target in self.functions or target in self._alias_entries:
                continue
            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bounds[j][0] < target < bounds[j][1]:
                # Inside a function, so the bytes are known to be code and the
                # only real question is whether the address is an instruction
                # boundary rather than the middle of one. Requiring a ret here
                # would be wrong: MSVC's constructor thunks are
                # `mov ecx, <this>; jmp <ctor>` and end in a tail jump, which
                # is exactly what the strict probe rejects. Share the enclosing
                # end, as the tail-jump pass does.
                if target not in self.engine.instructions:
                    continue
                end = bounds[j][1]
            else:
                # In a gap there is no enclosing body vouching for the bytes,
                # so require two things instead of one: the address is an
                # instruction boundary the sweep already found, and the stream
                # from it reaches a ret *or* a tail jump.
                #
                # Insisting on a ret was too strict. MSVC emits C++ constructor
                # thunks as `mov ecx, <this>; jmp <ctor>`, and a whole run of
                # them can sit between two detected functions -- 45 of Half-Life
                # 2's static initialisers are exactly that, in the gap after
                # sub_005C0FB0. Their `push .. call .. ret` siblings passed the
                # strict probe and they did not, which is a distinction with no
                # meaning: both are entry points named by the same table.
                #
                # Padding is what the boundary check buys: a run of int3 is not
                # an instruction the sweep records a start for, and a table does
                # not point into it anyway.
                #
                # Except where the sweep came out of data one byte off:
                # Burnout 3's XPP section opens with its class-driver tables,
                # the sweep decoded `00 55 8B` one byte early, and the XID
                # driver's Init (`push ebp; mov ebp, esp`), named only by a
                # table word, was no boundary (_realign_table_target).
                realigned = []
                if target not in self.engine.instructions:
                    realigned = self._realign_table_target(target)
                    if not realigned:
                        continue

                def drop_realigned():
                    for address in realigned:
                        self.engine.instructions.pop(address, None)
                    if realigned:
                        self.engine._sorted_addrs = None

                first = self.engine.instructions[target]
                if first.mnemonic.lower() in ("int3", "nop"):
                    continue
                # The walk is capped because a data word is weak evidence and
                # a long walk through junk eventually finds a jmp. 64 is
                # enough for most functions, but not all: BLiNX 2's
                # 0x00158BE0 needs 67 instructions to reach its first ret.
                # Raising the cap for everyone is not the answer. At 128,
                # BLiNX gained 87 aliases, and nearly all of them were runs of
                # odd addresses in zero-filled data that happened to fall in
                # a code section.
                #
                # So the longer walk needs two more pieces of evidence. First,
                # the word sits beside a known function start in its own
                # table. Second, the address is where a function could start:
                # straight after a ret, a tail jmp or int3 padding. 0x00158BE0
                # has both, with 0x001589F0 beside it in .data and a ret in
                # front of it. Junk that falls in a code section has neither.
                budget = self.DATA_PTR_PROBE_INSNS
                if (known_neighbours(target) >= self.DATA_PTR_MIN_NEIGHBOURS
                        and self._follows_a_boundary(target)):
                    budget = self.DATA_PTR_TABLE_PROBE_INSNS
                if not self.engine.probes_as_function_body(target,
                                                           max_insns=budget):
                    drop_realigned()
                    continue
                i = bisect.bisect_right(starts, target)
                sec = self.image.get_section_at_va(target)
                end = starts[i] if i < len(starts) else section_end.get(
                    sec.virtual_addr if sec else -1, target + 4)
                if end <= target:
                    drop_realigned()
                    continue
            if end <= target:
                continue
            self._alias_entries[target] = end
            found += 1

        if found:
            print(f"  {found} function address(es) found in data tables")
        return found > 0

    def _realign_table_target(self, target: int, max_bytes: int = 32) -> List[int]:
        """Decode a table-named address the linear sweep stepped over.

        Only for a target right after a byte of zero fill or padding (00, 90,
        CC: the sweep swallowed it into an instruction that runs into the
        target), that opens with a prologue (the one shape that does not
        occur by accident), and whose own stream lands on an instruction
        boundary of the sweep's within `max_bytes` through ordinary
        instructions: from there the two streams agree, so only the
        out-of-phase head is new. The fill byte keeps out a word naming the
        middle of real code (Burnout 3's 0x00230012, the `53` of
        `mov edx, [ebx+0xc]`, reads as push ebx). After
        MisterAlex95/Xrecomp 1f021dc9 (MIT; NOTICE).

        Returns the addresses newly decoded (empty: nothing done), so the
        caller can drop them again when the body probe rejects the target.
        """
        section = self.image.get_section_at_va(target)
        data = self.image.get_section_data(section) if section else None
        if not data:
            return []
        offset = target - section.virtual_addr
        if not (0 < offset < len(data)) or data[offset - 1] not in (0x00, 0x90, 0xCC):
            return []
        if not self.engine.probes_as_prologue(target):
            return []
        head = []
        for insn in self.engine._cs.disasm(data[offset:offset + max_bytes], target):
            if insn.address != target and insn.address in self.engine.instructions:
                break                       # back in step with the sweep
            if insn.mnemonic in ("int3", "nop", "ret", "retn", "jmp"):
                return []                   # padding, or it ends before rejoining
            head.append(insn.address)
        else:
            return []                       # undecodable, or no rejoin in reach
        known = set(self.engine.instructions)
        self.engine.decode_at(target, max_insns=len(head))
        return [a for a in head if a in self.engine.instructions and a not in known]

    @staticmethod
    def _data_named(name: str) -> bool:
        """A library's data section the XBE marks executable (BINKDATA,
        XGRPH_RD): disassembled, but its words are a table's."""
        upper = name.upper()
        return upper.endswith("DATA") or upper.endswith("_RD")

    def _loose_switch_arms(self, max_entries: int = 512) -> set:
        """Entries of every table a `jmp [reg*4 + disp]` names, read until
        a value leaves the table's section. Wider than _switch_arms, which
        knows only the tables resync_jump_tables measured: for refusing a
        start, not for making one."""
        arms = set()
        for tbl in self.engine._jt_candidates:
            sec = self.image.get_section_at_va(tbl)
            if sec is None:
                continue
            lo, hi = sec.virtual_addr, sec.virtual_addr + sec.virtual_size
            for k in range(max_entries):
                value = self.image.read_u32_at_va(tbl + 4 * k)
                if value is None or not (lo <= value < hi):
                    break
                arms.add(value)
        return arms

    def _pass_harvest_code_ptrs(self, sections: List[SectionInfo]) -> bool:
        """
        A code pointer in data, landing right after a function's end, is a
        function start (--harvest-code-ptrs).

        XPP's USB class drivers are reached only through descriptor tables
        that XAPI hands to the USB stack: BLACK's 0x0027CF20-0x0027D057 names
        six callbacks (0x0027DC96, 0x0027E397, 0x0027E3E9, 0x0027E7DD,
        0x0027EDFC, 0x00282EF5). Each is frameless, packed straight after the
        previous function's ret with no padding (XPP is not aligned), and
        nothing calls or jumps to it. No pass makes a start there:
        _pass_gap_prologues wants a prologue, and _pass_data_ptr_targets reads
        a code section's words only in runs of three and makes aliases of
        what it finds, never starts. Without this pass four of the six are
        aliases running to the next start, and 0x0027E397 and 0x0027E3E9
        are nothing at all [verified: antbox c1dcd154, 2026-12-07]. The same
        pair sits in MC3, Burnout 3 and TD2002's XPP.

        The words read are every dword of a section that is not code, and the
        dwords of a code section that no function covers (a table the sweep
        walked as code). The XBE has no relocations, so a value that happens
        to fall in code is told from a pointer only by where it lands. It
        becomes a start only when all of these hold:

          - it lands in a code section, in a gap no function covers. Inside
            a function it would cut that function short, and most false
            values land there: BLACK's 0x0027D02C holds 0x000A0200, which is
            the middle of an instruction in .text;
          - a function built from the other passes ends right in front of it
            in a ret or an unconditional jmp, with at most alignment padding
            between. That is where a linker puts the next function. A value
            in a gap anywhere else is left to _pass_data_ptr_targets;
          - it is not a switch arm (of any table an indexed jmp names,
            measured or not), a jump or index table, padding, or a
            "not_function" address, and the jmp in front is not a switch
            dispatch;
          - the bytes probe as a function body, the test a realigned call
            target gets. Where the sweep came out of phase there, the stream
            is realigned (decode_at), as for a call target.

        With --harvest-imm-ptrs the values also include the immediates of
        `push imm32`, `mov r32, imm32` and `mov r/m32, imm32` inside a built
        function (_imm_ptr_sites), under the same gates plus one: an
        immediate must not land inside an instruction the sweep decoded.
        _pass_imm_ref_targets already takes immediates, but wants a ret
        within 64 straight-line instructions; BLACK's 0x001D6EF0, a callback
        pushed at 0x001EDF4A and packed after a `ret 10h`, reaches its first
        ret at the 75th, and was missed ("Failed to resolve VA", job
        20261207-182807-661). The function ending right in front is the
        corroboration the short probe stood in for.

        Returns whether anything was added, so the caller can rebuild.
        """
        if not (self.harvest_code_ptrs or self.harvest_imm_ptrs):
            return False
        code = [sec for sec in sections if not self._data_named(sec.name)]
        code_names = {sec.name for sec in code}
        code_ranges = []
        for sec in code:
            raw = len(self.image.get_section_data(sec) or b"")
            code_ranges.append((sec.virtual_addr,
                                sec.virtual_addr + min(raw, sec.virtual_size)))

        def in_code(addr: int) -> bool:
            return any(lo <= addr < hi for lo, hi in code_ranges)

        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]
        ends = {}
        for f in self.functions.values():
            ends.setdefault(f.end, f.start)

        def in_a_gap(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return not (i >= 0 and addr < bounds[i][1])

        # Every value that falls in code, from data sections and from the
        # gaps of code sections.
        values = set()
        for sec in (self.image.sections if self.harvest_code_ptrs else ()):
            data = self.image.get_section_data(sec)
            if not data:
                continue
            base = sec.virtual_addr
            if sec.name in code_names:
                # Only words no function covers: a table the sweep walked
                # as code. A function's own bytes are instructions.
                for off in range(0, len(data) - 3, 4):
                    va = base + off
                    if not (in_a_gap(va) and in_a_gap(va + 3)):
                        continue
                    v = int.from_bytes(data[off:off + 4], "little")
                    if in_code(v):
                        values.add(v)
                continue
            for off in range(0, len(data) - 3, 4):
                v = int.from_bytes(data[off:off + 4], "little")
                if in_code(v):
                    values.add(v)

        # Immediates of instructions inside a built function: code the
        # detector has, not a decode of data or of a gap.
        imm_only = set()
        if self.harvest_imm_ptrs:
            for site, v in self._imm_ptr_sites_list():
                if v not in values and in_code(v) and not in_a_gap(site):
                    imm_only.add(v)
            values |= imm_only

        # Switch arms, from every table an indexed jmp names, measured or
        # not: an arm parked after its function's last ret looks exactly like
        # a packed callback, and BLACK's 0x0002B3B0 dispatches through a
        # six-entry table resync_jump_tables did not measure.
        arms = self._switch_arms() | self._loose_switch_arms()
        found = 0
        n_imm = 0
        added = []     # (start, end) of what this round found
        for v in sorted(values):
            if (v in self._candidates or v in self.functions
                    or v in self.not_functions or v in arms):
                continue
            # A pointer to a table is not a pointer to code.
            if (v in self.engine.jump_tables or self.engine.is_jump_table_ref(v)
                    or v in self.engine.byte_tables):
                continue
            if not in_a_gap(v) or any(lo < v < hi for lo, hi in added):
                continue
            # A function ends right in front: at v, or before padding
            # that runs to v.
            prev_end = None
            if v in ends:
                prev_end = v
            else:
                # The nearest end in front: of a built function, or of one
                # this round found (a run of aligned callbacks).
                i = bisect.bisect_right(starts, v) - 1
                near = bounds[i][1] if i >= 0 else None
                if added and added[-1][1] < v and (
                        near is None or added[-1][1] > near):
                    near = added[-1][1]
                if near is not None and near < v \
                        and self._skip_padding(near) == v:
                    prev_end = near
            if prev_end is None:
                continue
            # A ret or an unconditional jmp, but not a switch dispatch: what
            # follows that is its arms (or its table).
            last = self.engine._instruction_ending_at(prev_end)
            if last is None or not (
                    last.is_ret or (last.is_jump and not last.is_cond_jump)):
                continue
            if last.jump_table is not None:
                continue
            # Alignment padding is not a start, and the padding in front of
            # a switch table is where junk words land most: MA2's 0x00040326
            # is the `mov edi, edi` before one, DS2's 0x00080019 a `lea ecx,
            # [ecx]`.
            if self._skip_padding(v) != v:
                continue
            # An immediate is any constant at all; one that lands inside an
            # instruction the sweep decoded is an integer, not a pointer
            # (the guard _pass_imm_ref_targets applies too).
            if v in imm_only and \
                    self.engine.instruction_covering(v) is not None:
                continue
            if not self.engine.probes_as_function_body(v):
                continue
            if v not in self.engine.instructions \
                    and not self.engine.decode_at(v):
                continue
            self._add_candidate(v, config.CONFIDENCE_DATA_PTR,
                                "imm_ptr" if v in imm_only else "code_ptr")
            if v in self._candidates:
                self.harvested.add(v)
                if v in imm_only:
                    self.imm_harvested.add(v)
                    n_imm += 1
                found += 1
                # Its end, so a callback packed straight after it is found
                # in this round rather than the next (the values go up).
                i = bisect.bisect_right(starts, v)
                sec = self.image.get_section_at_va(v)
                end = self._find_function_end(
                    v, starts[i] if i < len(starts) else None,
                    sec.virtual_addr + sec.virtual_size if sec else None)
                if end > v:
                    ends.setdefault(end, v)
                    added.append((v, end))

        if found:
            print(f"  {found} function(s) harvested from code pointers in data"
                  + (f" ({n_imm} of them immediates)" if n_imm else ""))
        return found > 0

    def _pass_cond_branch_orphans(self, bodies, starts, reachable=None) -> bool:
        """
        A conditional branch out of its function into unclaimed bytes.

        The pass above excludes jcc for a good reason -- a jcc target past the
        end of its own function usually means the body was measured short, and
        registering a function start there splits it instead of extending it.
        But the code still has to exist somewhere, and when it does not, the
        branch is lifted as a call to a stub that pops a return address and
        returns.

        That is not a small loss. MSVC parks an out-of-line block of realloc
        (sub_005B2C88) at 0x005B2D38 and reaches it with `jne`. Half-Life 2's
        realloc was truncated at 0x005B2D2A because a helper at 0x005B2D2F is
        separately called, so the block became orphaned and the branch went to
        a stub -- meaning the *common* path of realloc never ran its SEH
        epilogue. esp came back unrestored and ebx/esi/edi were never popped,
        so every CUtlMemory::Grow got a garbage buffer and every growable
        container in the game was quietly corrupt.

        Registering an alias rather than a candidate is what makes this safe:
        aliases are built after the bodies are measured, so they cannot clamp
        anyone's end, which is precisely the failure the jcc exclusion was
        protecting against. The target must also land in a gap -- inside
        another function is the alias case the pass above already handles --
        and must decode to a ret, so a mis-measured body's interior does not
        qualify on the strength of one branch.
        """
        added = False
        for insn in list(self.engine.instructions.values()):
            if reachable is not None and insn.address not in reachable:
                continue
            if not insn.is_cond_jump:
                continue
            target = insn.jump_target
            if target is None or target in self._alias_entries:
                continue
            if target in self._candidates or target in self.functions:
                continue

            i = bisect.bisect_right(starts, insn.address) - 1
            if i < 0:
                continue
            body_start, body_end = bodies[i]
            if insn.address >= body_end:
                continue                    # not inside any known function
            if body_start <= target < body_end:
                continue                    # ordinary intra-function branch

            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bodies[j][0] <= target < bodies[j][1]:
                continue                    # inside a function: handled above

            section = self.image.get_section_at_va(target)
            if section is None or not section.executable:
                continue
            # A block that ends in an unconditional jmp instead of a ret is
            # the other half of this shape, and rejecting it left the branch
            # pointing at a stub just the same. Half-Life 2's _lock helper
            # (sub_005BE146) exits its scan loop into two such blocks at
            # 0x005BE244 and 0x005BE250; both were emitted as stubs that
            # returned without running the function's __finally, so _unlock
            # never ran. The CRT lock was taken 15 times and released none,
            # and the next thread to want it waited forever -- a level load
            # that deadlocked two thirds of the way in, with nothing in the
            # log to connect it to a missed function boundary.
            tail = self.engine.block_tail_jump(target)
            if not (self.engine.probes_as_returning_body(target, max_insns=256)
                    or self.engine.probes_as_vcall_thunk(target)
                    or tail is not None):
                continue

            # Run to the next known function start, or the section end.
            k = bisect.bisect_right(starts, target)
            end = starts[k] if k < len(starts) else (section.virtual_addr
                                                    + section.virtual_size)
            self._alias_entries[target] = end
            added = True

            # Where that jump lands has to be addressable too, or the block we
            # just recovered ends in a call to a stub and nothing is gained.
            # Landing inside a function is the ordinary case -- it is the rest
            # of the loop -- and the alias mechanism already exists for it.
            if tail is not None and tail not in self._alias_entries                     and tail not in self._candidates and tail not in self.functions:
                m = bisect.bisect_right(starts, tail) - 1
                if m >= 0 and bodies[m][0] < tail < bodies[m][1]:
                    self._alias_entries[tail] = bodies[m][1]

        if added:
            print("  conditional-branch orphans recovered as alias entries")
        return added

    def _pass_branch_alias_closure(self, max_rounds: int = 16) -> int:
        """
        Give every direct branch that leaves its lifted body somewhere to land.

        The translator lifts each function and each alias as its own C body,
        covering [start, end). A jmp or jcc whose target is outside that range
        becomes a tail call to sub_<target>. When nothing starts there, the
        call goes to an unresolved stub, and the stub behaves like a `ret` that
        the guest never executed. The native call chain unwinds while the guest
        stack does not: the frame the function built is leaked, and ebx, esi
        and edi come back holding whatever was in the frame.

        The passes above miss two shapes:

        - A jcc into the middle of another function. The tail-jump pass only
          looks at unconditional jumps, and the orphan pass only looks at
          gaps.
        - Any branch from an alias body. The other passes test "leaves its
          function" against the primary bodies. An alias starts partway into
          its primary, so a branch back to a label before the alias start
          looks intra-function to them. It still leaves the alias's own
          lifted body.

        A function split at a lone int3 (a switch default that lands on a CC
        boundary) can have both: the two halves and their aliases branch into
        each other's interiors, and every such target was a stub. In one title
        the common path left its frame on the guest stack and returned a
        zeroed register, so its caller re-walked a tree from a stale pointer
        until the native stack overflowed.

        Each target found here becomes an alias that runs to the end of the
        function it lands in, as the tail-jump pass does. New aliases can
        branch out in turn, so this repeats until nothing new turns up.
        Targets in gaps are left to the orphan pass, which probes them first.
        """
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        if not bodies:
            return 0

        def containing_end(addr: int):
            j = bisect.bisect_right(starts, addr) - 1
            if j >= 0 and bodies[j][0] < addr < bodies[j][1]:
                return bodies[j][1]
            return None

        ranges = list(bodies) + list(self._alias_entries.items())
        scanned = set()
        total = 0
        for _round in range(max_rounds):
            new = {}
            for lo, hi in ranges:
                if (lo, hi) in scanned:
                    continue
                scanned.add((lo, hi))
                for insn in self.engine.get_instructions_in_range(lo, hi):
                    if not (insn.is_jump or insn.is_cond_jump):
                        continue
                    target = insn.jump_target
                    if target is None or lo <= target < hi:
                        continue
                    if (target in self.functions
                            or target in self._alias_entries
                            or target in new):
                        continue
                    if target not in self.engine.instructions:
                        continue
                    end = containing_end(target)
                    if end is None:
                        continue
                    new[target] = end
            if not new:
                break
            self._alias_entries.update(new)
            total += len(new)
            ranges = list(new.items())
        if total:
            print(f"  {total} branch target(s) inside other bodies "
                  f"recovered as alias entries")
        return total

    def _build_alias_entries(self) -> None:
        """
        Emit a Function for each tail-jump target that lands inside another
        function, running from the target to that function's end.

        The overlap is deliberate: the translator produces a second body for the
        shared tail, which costs a little code size and makes the entry point
        callable. The alternative -- a stub that returns immediately -- silently
        skips the epilogue and leaks the caller's frame.
        """
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        body_starts = [b[0] for b in bodies]
        for addr, end in sorted(self._alias_entries.items()):
            if addr in self.functions:
                continue
            end = self._gap_alias_end(addr, end, bodies, body_starts)
            insns = self.engine.get_instructions_in_range(addr, end)
            if not insns:
                continue
            section = self.image.get_section_at_va(addr)
            sec_name = section.name if section else ""
            label = self.labels.get(addr)
            name = label.name if label else f"sub_{addr:08X}"
            if not label:
                self.labels.auto_name_function(
                    addr, sec_name, config.CONFIDENCE_TAIL_JUMP)
            self.functions[addr] = Function(
                start=addr,
                end=end,
                name=name,
                section=sec_name,
                confidence=config.CONFIDENCE_TAIL_JUMP,
                detection_method="tail_jump_alias",
                num_instructions=len(insns),
                has_prologue=False,
            )

    def _gap_alias_end(self, addr, end, bodies, body_starts):
        """An alias outside every body (a gap) keeps its end, but never past
        its own section's bytes.

        An alias inside a body shares that body's tail. One in a gap could
        end in a later section: Test Drive 2002's three small BINKYUY2
        sections, one alias each, all ended at 0xE7140. Clamped to the
        section's raw bytes after MisterAlex95/Xrecomp ca86c0f6 (MIT).

        Not cut at the next alias or body start (Xrecomp 1446779c): gap
        aliases overlap the code after them as aliases in a body do, and a
        call into that code resolves through the alias's decode. Cut there,
        the farm census (2026-12-14) found new stubs: Test Drive 2002
        0x8BD70/0x8BD98, Maximum Chase 0x1FEB43/0x1FEB5E (each fell to a
        later alias whose decode starts misaligned) and Wreckless 0x119596
        (4 bytes after a body, covered only by the alias before it)."""
        i = bisect.bisect_right(body_starts, addr) - 1
        if i >= 0 and bodies[i][0] < addr < bodies[i][1]:
            return end
        sec = self.image.get_section_at_va(addr)
        if sec is not None:
            backed = getattr(sec, "raw_size", 0) or sec.virtual_size
            end = min(end, sec.virtual_addr + backed)
        return max(end, addr + 1)

    def _build_functions(self, sections: List[SectionInfo]) -> None:
        """
        Pass 5: Build Function objects from candidates.

        Determines function boundaries by finding the extent of each
        function (up to the next function start or unreachable point).
        """
        # Sort candidates by address
        sorted_starts = sorted(self._candidates.keys())
        if not sorted_starts:
            return

        # Build section boundary lookup
        sec_ranges = {}
        for sec in sections:
            sec_ranges[sec.name] = (sec.virtual_addr,
                                    sec.virtual_addr + sec.virtual_size)

        # Create functions
        for idx, start_addr in enumerate(sorted_starts):
            confidence, method = self._candidates[start_addr]

            # Determine section
            section = self.image.get_section_at_va(start_addr)
            sec_name = section.name if section else ""

            # Determine end address:
            # Walk instructions until we hit the next function start,
            # leave the section, or reach an unconditional terminator
            # with no fall-through.
            if idx + 1 < len(sorted_starts):
                next_func = sorted_starts[idx + 1]
            else:
                next_func = None

            # Section end boundary
            sec_end = None
            if section:
                sec_end = section.virtual_addr + section.virtual_size

            end_addr = self._find_function_end(start_addr, next_func, sec_end)

            # A signature's length is the reachable code of that library
            # function in the title it was signed from. Shorter here means
            # the walk stopped early; take the signed extent when no other
            # start sits inside it. Any other difference is reported only.
            sig_len = self._xdk_len.get(start_addr)
            if sig_len:
                sig_end = start_addr + sig_len
                if (end_addr < sig_end and (next_func is None or next_func >= sig_end)
                        and (sec_end is None or sig_end <= sec_end)):
                    self.xdk_end_extended.add(start_addr)
                    self.xdk_end_mismatch[start_addr] = (end_addr, sig_end)
                    end_addr = sig_end
                elif end_addr != sig_end:
                    self.xdk_end_mismatch[start_addr] = (end_addr, sig_end)
                else:
                    self.xdk_end_mismatch.pop(start_addr, None)

            # Count instructions
            insns = self.engine.get_instructions_in_range(start_addr, end_addr)
            num_insns = len(insns)

            if num_insns == 0:
                continue

            # Check for prologue
            first_insn = self.engine.get_instruction(start_addr)
            has_prologue = (first_insn is not None and
                            first_insn.mnemonic == "push" and
                            first_insn.op_str == "ebp")

            # Get or create name
            label = self.labels.get(start_addr)
            if label:
                name = label.name
            else:
                name = f"sub_{start_addr:08X}"
                self.labels.auto_name_function(
                    start_addr, sec_name, confidence)

            func = Function(
                start=start_addr,
                end=end_addr,
                name=name,
                section=sec_name,
                confidence=confidence,
                detection_method=method,
                num_instructions=num_insns,
                has_prologue=has_prologue,
            )
            self.functions[start_addr] = func

    def _find_function_end(self, start: int, next_func: Optional[int],
                           sec_end: Optional[int]) -> int:
        """
        Determine where a function ends.

        Walks forward from start, tracking the furthest reachable point
        through fall-through and internal jumps.
        """
        max_addr = start   # exclusive end of the code decoded so far
        max_target = start  # highest branch target that must be *inside* it
        addr = start

        # Upper bound
        upper = sec_end if sec_end else start + 0x100000
        if next_func and next_func < upper:
            upper = next_func

        while addr < upper:
            # An embedded switch table is data sitting on the fall-through
            # path. engine.resync_jump_tables() removed the instructions the
            # sweep hallucinated over it, so there is nothing to decode here --
            # step over the table and carry on with the real code after it.
            # Without this the function ends at its own switch and loses the
            # epilogue, which is how callers of memcpy lost esi/edi.
            tbl_end = self.engine.jump_tables.get(addr)
            if tbl_end is not None and tbl_end <= upper:
                if tbl_end > max_addr:
                    max_addr = tbl_end
                addr = tbl_end
                continue

            insn = self.engine.get_instruction(addr)
            if insn is None:
                break

            end = insn.end_address
            if end > max_addr:
                max_addr = end

            # Track internal forward jumps to extend function bounds.
            #
            # Unconditional jumps count too, not just conditional ones. A body
            # ending in "jmp <forward>" - the tail of an if/else, or a jump
            # over an interleaved block - otherwise hit the break below with
            # max_addr still short of the target, truncating the function
            # mid-body. Everything past the cut then looked like separate code,
            # and the function's own jump targets became calls to empty stubs.
            #
            # `upper` is already clamped to the next known function start, so a
            # target inside these bounds is internal rather than a tail call.
            # is_jump and is_cond_jump are mutually exclusive; is_branch is both.
            if insn.is_branch and insn.jump_target is not None:
                target = insn.jump_target
                if start <= target < upper and target > max_target:
                    # This jump goes forward within bounds, extend
                    max_target = target

            # A switch dispatch's case bodies are jump targets too, they are
            # just held in a table rather than encoded in the instruction.
            # Without them the terminator check below ends the function on the
            # dispatch itself, dropping every case and the shared epilogue --
            # MSVC's memcpy loses its "pop edi / pop esi", so every caller is
            # left with those registers clobbered.
            if insn.jump_table is not None:
                for target in self.engine.jump_table_entries(insn.jump_table):
                    if start <= target < upper and target > max_target:
                        max_target = target

            # A switch dispatch is an unconditional jump, so the terminator
            # check below would end the function on it -- but the table it
            # reads is parked immediately after, and the case bodies and the
            # epilogue follow that. Step over the table instead of stopping.
            if insn.is_jump and not insn.is_cond_jump:
                skipped = self._table_after(insn.end_address, upper)
                if skipped is not None:
                    if skipped > max_addr:
                        max_addr = skipped
                    addr = skipped
                    continue

            if (insn.is_ret or (insn.is_jump and not insn.is_cond_jump)
                    or self._is_noreturn_call(insn)):
                # A call that never returns (_is_noreturn_call) ends a path
                # as a ret does.
                #
                # Stop only once we have decoded *past* every internal branch
                # target. A target is an address that must be inside the
                # function, so landing exactly on it is not coverage -- the
                # instruction there still has to be decoded. Using the target
                # as an exclusive end cut functions off at their own
                # out-of-line tail: MSVC routinely emits "jmp <backward>" and
                # then parks a conditional branch's target after it. Halo's
                # get_edge_vertex ended at the branch target, so the tail was
                # lifted as a separate function and the jump to it became a
                # tail call that returned without running the epilogue --
                # leaking the whole 28-byte frame on every call.
                if insn.end_address > max_target:
                    break
                # There might be more code after (jumped over)
                addr = insn.end_address
                continue

            addr = insn.end_address

        return max_addr

    def _table_after(self, addr: int, upper: int) -> Optional[int]:
        """End of an embedded jump table starting at or just after `addr`.

        MSVC usually parks the table directly after the dispatching jump, but
        it may align first, so allow a few padding bytes.
        """
        for start in range(addr, addr + 16):
            end = self.engine.jump_tables.get(start)
            if end is not None and end <= upper:
                return end
        return None

    def _build_call_graph(self) -> None:
        """Populate calls_to and called_by for all functions."""
        func_starts = set(self.functions.keys())

        for func in self.functions.values():
            insns = self.engine.get_instructions_in_range(func.start, func.end)
            callees = set()
            for insn in insns:
                if insn.call_target is not None:
                    callees.add(insn.call_target)

            func.calls_to = sorted(callees)

            for callee_addr in callees:
                callee = self.functions.get(callee_addr)
                if callee is not None:
                    callee.called_by.append(func.start)

        # Sort called_by lists
        for func in self.functions.values():
            func.called_by = sorted(set(func.called_by))

    def get_function_at(self, addr: int) -> Optional[Function]:
        """Get the function containing an address."""
        # First check direct match
        if addr in self.functions:
            return self.functions[addr]
        # Search for containing function
        for func in self.functions.values():
            if func.start <= addr < func.end:
                return func
        return None

    def get_functions_in_section(self, section_name: str) -> List[Function]:
        """Get all functions in a section, sorted by address."""
        return sorted(
            [f for f in self.functions.values() if f.section == section_name],
            key=lambda f: f.start
        )

    def summary(self) -> dict:
        """Return summary statistics."""
        by_method: Dict[str, int] = {}
        by_section: Dict[str, int] = {}
        total_insns = 0
        with_prologue = 0

        for func in self.functions.values():
            by_method[func.detection_method] = by_method.get(
                func.detection_method, 0) + 1
            by_section[func.section] = by_section.get(func.section, 0) + 1
            total_insns += func.num_instructions
            if func.has_prologue:
                with_prologue += 1

        return {
            "total_functions": len(self.functions),
            "total_instructions_in_functions": total_insns,
            "with_prologue": with_prologue,
            "by_detection_method": by_method,
            "by_section": by_section,
        }
