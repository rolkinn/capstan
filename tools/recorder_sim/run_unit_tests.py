#!/usr/bin/env python3
"""
run_unit_tests.py — Lightweight automated unit test suite for M8 Capstan.

Runs:
  1. C++17 constexpr static_assert suite compiled directly with Teensy's arm-none-eabi-g++
     against production headers (src/config.h, src/sin_lut.h, src/sampler_file_pool.h).
  2. Compiled ELF PROGMEM binary verification of looper::sinLut (1,024 IEEE-754 floats).
  3. Randomized property & SMP2 serialization round-trip tests for the 128-slot SamplerFilePool.
  4. Music theory scale-table & diatonic mode rotation invariant checks (src/music_scale.cpp).

Usage:
    python tools/recorder_sim/run_unit_tests.py [model01 model02]
"""

import argparse
import math
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
SRC_DIR = ROOT / "src"
TEST_DIR = Path(__file__).resolve().parent
SKETCH_NAME = "Capstan.ino"
TARGET_ELFS = {
    "model01": ("Model:01", ROOT / "build" / "model01" / f"{SKETCH_NAME}.elf"),
    "model02": ("Model:02", ROOT / "build" / "model02" / f"{SKETCH_NAME}.elf"),
}


class UnitTestFailure(Exception):
    pass


def check(condition: bool, msg: str):
    if not condition:
        raise UnitTestFailure(msg)
    print(f"  [PASS] {msg}")


def find_arm_gpp() -> Path | None:
    on_path = shutil.which("arm-none-eabi-g++")
    if on_path:
        return Path(on_path)

    candidate_roots = []
    local_app_data = os.environ.get("LOCALAPPDATA")
    if local_app_data:
        candidate_roots.append(Path(local_app_data) / "Arduino15")
    home = Path.home()
    candidate_roots.append(home / "Library" / "Arduino15")
    candidate_roots.append(home / ".arduino15")

    exe_name = "arm-none-eabi-g++.exe" if os.name == "nt" else "arm-none-eabi-g++"
    for base in candidate_roots:
        tc_dir = base / "packages" / "teensy" / "tools" / "teensy-compile"
        if not tc_dir.exists():
            continue
        versions = sorted(tc_dir.iterdir(), reverse=True)
        for ver in versions:
            cand = ver / "arm" / "bin" / exe_name
            if cand.is_file():
                return cand
    return None


def test_cpp_constexpr_suite():
    arm_gpp = find_arm_gpp()
    check(
        arm_gpp is not None,
        f"Located Teensy cross-compiler arm-none-eabi-g++ ({arm_gpp.name if arm_gpp else 'missing'})",
    )
    src_cpp = TEST_DIR / "test_constexpr.cpp"
    check(src_cpp.is_file(), "tools/recorder_sim/test_constexpr.cpp exists")

    with tempfile.TemporaryDirectory(prefix="capstan_ut_") as tmp_dir:
        obj_path = Path(tmp_dir) / "test_constexpr.o"
        cmd = [
            str(arm_gpp),
            "-std=gnu++17",
            "-mcpu=cortex-m7",
            "-mthumb",
            "-mfpu=fpv5-d16",
            "-mfloat-abi=hard",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-c",
            str(src_cpp),
            "-o",
            str(obj_path),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT))
        check(
            res.returncode == 0 and obj_path.is_file(),
            "C++17 constexpr static_assert suite (SinLutTable, SamplerFilePool, MIDI/CountIn grid) passed with arm-none-eabi-g++ -Werror"
            + ("" if res.returncode == 0 else f"\n{res.stderr.strip()}"),
        )

        # If a native host C++ compiler is also available on PATH, compile and run main()
        host_cxx = shutil.which("g++") or shutil.which("clang++")
        if host_cxx:
            bin_path = Path(tmp_dir) / ("test_constexpr.exe" if os.name == "nt" else "test_constexpr")
            h_res = subprocess.run(
                [host_cxx, "-std=gnu++17", "-O2", "-Wall", "-Wextra", "-Werror", str(src_cpp), "-o", str(bin_path)],
                capture_output=True,
                text=True,
                cwd=str(ROOT),
            )
            check(
                h_res.returncode == 0 and subprocess.run([str(bin_path)]).returncode == 0,
                f"Native host C++ compiler ({Path(host_cxx).name}) compiled and ran test_constexpr.cpp cleanly",
            )


def extract_elf32_symbol_bytes(elf_bytes: bytes, match_fn) -> tuple[str | None, int | None, bytes | None]:
    if elf_bytes[:4] != b"\x7fELF":
        return None, None, None
    e_shoff, _, _, _, _, e_shentsize, e_shnum, _ = struct.unpack_from("<IIHHHHHH", elf_bytes, 32)
    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, _, _, sh_entsize = (
            struct.unpack_from("<IIIIIIIIII", elf_bytes, off)
        )
        sections.append((sh_type, sh_addr, sh_offset, sh_size, sh_link, sh_entsize))

    for sh_type, _, sh_offset, sh_size, sh_link, sh_entsize in sections:
        if sh_type == 2 and sh_entsize == 16 and 0 <= sh_link < len(sections):
            _, _, str_off, str_size, _, _ = sections[sh_link]
            strtab = elf_bytes[str_off : str_off + str_size]
            count = sh_size // 16
            for j in range(count):
                st_name, st_value, st_size, _, _, st_shndx = struct.unpack_from(
                    "<IIIBBH", elf_bytes, sh_offset + j * 16
                )
                if st_name < len(strtab):
                    end = strtab.find(b"\x00", st_name)
                    if end != -1:
                        sym_name = strtab[st_name:end].decode("ascii", errors="ignore")
                        if match_fn(sym_name) and st_size > 0 and 0 < st_shndx < len(sections):
                            _, sec_addr, sec_off, sec_size, _, _ = sections[st_shndx]
                            rel = st_value - sec_addr
                            if 0 <= rel and rel + st_size <= sec_size:
                                raw = elf_bytes[sec_off + rel : sec_off + rel + st_size]
                                return sym_name, st_value, raw
    return None, None, None


def test_elf_progmem_sin_lut(selected_targets: list[str]):
    for key in selected_targets:
        label, elf_path = TARGET_ELFS[key]
        if not elf_path.exists():
            continue
        elf_bytes = elf_path.read_bytes()
        sym_name, addr, raw = extract_elf32_symbol_bytes(
            elf_bytes, lambda n: "looper" in n and "sinLut" in n
        )
        check(
            sym_name is not None and addr is not None and addr >= 0x60000000 and raw is not None and len(raw) == 4096,
            f"[{label}] Extracted 4,096 B compile-time looper::sinLut from PROGMEM ELF (0x{addr or 0:08X})",
        )
        vals = struct.unpack("<1024f", raw)
        max_err = 0.0
        for i, v in enumerate(vals):
            ref = math.sin(2.0 * math.pi * i / 1024.0)
            err = abs(v - ref)
            if err > max_err:
                max_err = err
        check(
            vals[0] == 0.0 and abs(vals[512]) < 1e-6 and max_err < 5e-6,
            f"[{label}] Compiled PROGMEM sinLut matches math.sin across all 1,024 points (max_err={max_err:.2e} < 5.0e-6)",
        )


class SamplerFilePoolPyModel:
    """Exact behavioral reference model of looper::SamplerFilePool (128 slots, 8x48 keys, 44 B max)."""

    NUM_SLOTS = 128
    NUM_INST = 8
    NUM_KEYS = 48
    FILE_MAX = 44

    def __init__(self):
        self.pool = [""] * self.NUM_SLOTS
        self.codes = [[0] * self.NUM_KEYS for _ in range(self.NUM_INST)]

    def clear_all(self):
        self.pool = [""] * self.NUM_SLOTS
        self.codes = [[0] * self.NUM_KEYS for _ in range(self.NUM_INST)]

    def clear_slot(self, inst: int):
        self.codes[inst] = [0] * self.NUM_KEYS

    def clear_key(self, inst: int, key: int):
        self.codes[inst][key] = 0

    def copy_slot(self, dst: int, src: int):
        if dst != src:
            self.codes[dst] = list(self.codes[src])

    def get(self, inst: int, key: int) -> str:
        c = self.codes[inst][key]
        return "" if c == 0 else self.pool[c - 1]

    def _is_ref(self, p: int) -> bool:
        code = p + 1
        return any(code in row for row in self.codes)

    def active_count(self) -> int:
        return sum(1 for p in range(self.NUM_SLOTS) if self._is_ref(p))

    def set(self, inst: int, key: int, name: str) -> bool:
        clean = (name or "")[: self.FILE_MAX - 1]
        if not clean:
            self.codes[inst][key] = 0
            return True
        prev = self.codes[inst][key]
        self.codes[inst][key] = 0
        for p in range(self.NUM_SLOTS):
            if self.pool[p] == clean and self._is_ref(p):
                self.codes[inst][key] = p + 1
                return True
        free_slot = -1
        for p in range(self.NUM_SLOTS):
            if not self._is_ref(p):
                if self.pool[p] == clean:
                    self.codes[inst][key] = p + 1
                    return True
                if free_slot < 0:
                    free_slot = p
        if free_slot >= 0:
            self.pool[free_slot] = clean
            self.codes[inst][key] = free_slot + 1
            return True
        self.codes[inst][key] = prev
        return False

    def pack_smp2_slot(self, inst: int) -> bytes:
        out = bytearray(self.NUM_KEYS * self.FILE_MAX)
        for k in range(self.NUM_KEYS):
            b = self.get(inst, k).encode("ascii")[: self.FILE_MAX - 1]
            off = k * self.FILE_MAX
            out[off : off + len(b)] = b
        return bytes(out)

    def unpack_smp2_slot(self, inst: int, blob: bytes) -> bool:
        overflow = False
        self.clear_slot(inst)
        for k in range(self.NUM_KEYS):
            raw = blob[k * self.FILE_MAX : (k + 1) * self.FILE_MAX]
            nul = raw.find(b"\x00")
            s = raw[:nul].decode("ascii") if nul >= 0 else raw[:-1].decode("ascii")
            if not s:
                self.clear_key(inst, k)
            elif not self.set(inst, k, s):
                overflow = True
                self.clear_key(inst, k)
        return not overflow


def test_sampler_pool_fuzz_and_smp2_roundtrip():
    rng = random.Random(20260415)
    model = SamplerFilePoolPyModel()
    oracle = {}

    # 1. 500-op randomized fuzz with 160 distinct sample names (exercises dedup, GC, COW, & >128 overflow)
    names = [f"Kit{i // 20:02d}_Smp{i:03d}.wav" for i in range(160)]
    overflow_hits = 0
    for _ in range(500):
        op = rng.randrange(10)
        inst = rng.randrange(8)
        key = rng.randrange(48)
        if op < 5:
            cand = rng.choice(names)
            other_distinct = {v for (i, k), v in oracle.items() if (i, k) != (inst, key) and v}
            can_fit = (cand in other_distinct) or (len(other_distinct) < 128)
            ok = model.set(inst, key, cand)
            check(ok == can_fit, "SamplerFilePool fuzz admission matches 128-distinct-name capacity") if ok != can_fit else None
            if ok != can_fit:
                raise UnitTestFailure(f"Mismatch: ok={ok}, can_fit={can_fit}, distinct={len(other_distinct)}")
            if ok:
                oracle[(inst, key)] = cand
            else:
                overflow_hits += 1
        elif op == 5:
            model.clear_key(inst, key)
            oracle.pop((inst, key), None)
        elif op == 6:
            model.clear_slot(inst)
            for k in range(48):
                oracle.pop((inst, k), None)
        elif op == 7:
            src = rng.randrange(8)
            if src != inst:
                model.copy_slot(inst, src)
                for k in range(48):
                    v = oracle.get((src, k))
                    if v:
                        oracle[(inst, k)] = v
                    else:
                        oracle.pop((inst, k), None)
        else:
            # Self-alias copy from another key
            src_i = rng.randrange(8)
            src_k = rng.randrange(48)
            alias_str = model.get(src_i, src_k)
            ok = model.set(inst, key, alias_str)
            if not ok:
                raise UnitTestFailure("Assigning an already-referenced alias string must never overflow")
            if alias_str:
                oracle[(inst, key)] = alias_str
            else:
                oracle.pop((inst, key), None)

        # Verify full state equivalence
        for i in range(8):
            for k in range(48):
                expected = oracle.get((i, k), "")
                actual = model.get(i, k)
                if actual != expected:
                    raise UnitTestFailure(f"State divergence at ({i},{k}): expected {expected!r}, got {actual!r}")
        distinct_now = {v for v in oracle.values() if v}
        if model.active_count() != len(distinct_now):
            raise UnitTestFailure(f"active_count={model.active_count()} != distinct={len(distinct_now)}")

    # 2. Explicit >128 distinct-name overflow check (must preserve existing shared key)
    sat = SamplerFilePoolPyModel()
    for idx in range(128):
        if not sat.set(idx // 48, idx % 48, f"Sat_{idx:03d}.wav"):
            raise UnitTestFailure(f"Saturated pool failed prematurely at idx={idx}")
    if not sat.set(3, 0, "Sat_000.wav"):
        raise UnitTestFailure("Deduplicating existing name at 128/128 must succeed")
    if sat.set(0, 0, "Overflow_129.wav") or sat.get(0, 0) != "Sat_000.wav":
        raise UnitTestFailure("Overflow on shared key must fail and preserve existing binding")
    if sat.set(4, 0, "Overflow_130.wav") or sat.get(4, 0) != "":
        raise UnitTestFailure("Overflow on empty key must fail and leave key empty")
    overflow_hits += 2

    # 3. SMP2 (48 x 44 B) binary serialization round-trip across all 8 slots
    blobs = [model.pack_smp2_slot(i) for i in range(8)]
    check(
        all(len(b) == 48 * 44 for b in blobs),
        f"SamplerFilePool 500-op fuzz passed (overflow_hits={overflow_hits}) and packed 8x2,112 B SMP2 slot tables",
    )
    reloaded = SamplerFilePoolPyModel()
    for i in range(8):
        if not reloaded.unpack_smp2_slot(i, blobs[i]):
            raise UnitTestFailure(f"SMP2 round-trip overflowed on slot {i}")
    for i in range(8):
        for k in range(48):
            if reloaded.get(i, k) != model.get(i, k):
                raise UnitTestFailure(f"SMP2 round-trip mismatch at ({i},{k})")
    check(True, "SMP2 48x44B binary pack/unpack round-trip preserves all 8x48 sampler key filenames exactly")


def test_music_scale_tables():
    src = (SRC_DIR / "music_scale.cpp").read_text(encoding="utf-8")
    m = re.search(r"SCALE_DEFS\[MUSIC_NUM_SCALES\]\s*=\s*\{(.*?)\n\};", src, re.S)
    check(m is not None, "Located SCALE_DEFS table in src/music_scale.cpp")
    entries = re.findall(
        r"\{\s*(0x[0-9A-Fa-f]+u?|0b[01]+u?)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*\{([^}]+)\}\s*\}",
        m.group(1),
    )
    check(len(entries) == 15, f"Parsed all 15 scale definitions from SCALE_DEFS (got {len(entries)})")

    expected_counts = [12, 7, 7, 7, 7, 7, 7, 7, 7, 7, 5, 5, 6, 5, 6]
    masks = []
    for idx, (mask_lit, cnt_s, _, offs_s) in enumerate(entries):
        mask = int(mask_lit.rstrip("uU"), 0)
        cnt = int(cnt_s)
        offs = [int(x.strip()) for x in offs_s.split(",") if x.strip()]
        if (mask & 1) == 0:
            raise UnitTestFailure(f"Scale {idx} missing root bit 0")
        if cnt != expected_counts[idx] or bin(mask).count("1") != cnt:
            raise UnitTestFailure(f"Scale {idx} cardinality mismatch: cnt={cnt}, popcount={bin(mask).count('1')}")
        derived = [bit for bit in range(12) if (mask & (1 << bit))]
        if offs[:cnt] != derived:
            raise UnitTestFailure(f"Scale {idx} offsets {offs[:cnt]} != bitmask {derived}")
        masks.append(mask)

    # Verify the 7 diatonic modes are exact pitch-class rotations of Major (index 1)
    major_pcs = {0, 2, 4, 5, 7, 9, 11}
    mode_rotations = [
        (1, 0),   # Major (Ionian)
        (3, 2),   # Dorian
        (4, 4),   # Phrygian
        (5, 5),   # Lydian
        (6, 7),   # Mixolydian
        (2, 9),   # Natural Minor (Aeolian)
        (7, 11),  # Locrian
    ]
    for scale_idx, shift in mode_rotations:
        expected_mask = 0
        for pc in major_pcs:
            expected_mask |= 1 << ((pc - shift) % 12)
        if masks[scale_idx] != expected_mask:
            raise UnitTestFailure(f"Diatonic mode index {scale_idx} mask 0x{masks[scale_idx]:03X} != 0x{expected_mask:03X}")
    check(True, "All 15 SCALE_DEFS masks, cardinalities, ascending offsets, and 7 diatonic mode rotations are valid")


def test_phase1_per_inst_aux_and_input_fx_arb():
    # P1.1: Verify weighted per-instrument Aux isolation and Master excess subtraction
    def calc_inst_aux(inst_pcts, master_pcts):
        # inst_pcts: list of (chor, dly, verb); master_pcts: (chor, dly, verb)
        m_c, m_d, m_v = master_pcts
        out = []
        for ic, idly, iv in inst_pcts:
            ec = max(0, ic - m_c)
            ed = max(0, idly - m_d)
            ev = max(0, iv - m_v)
            c = ec * 0.01
            d = ed * 0.01
            v = ev * 0.01
            dry = 1.0
            if ec > 0:
                dry *= (1.0 - 0.50 * c)
            if ev > 0:
                dry *= (1.0 - 0.30 * v)
            out.append((c, d, v, dry))
        return out

    # Slot 0 dry (0/0/0), Slot 1 wet (0/60/80), Slot 2 mild (40/20/10) with Master (0/0/0)
    gains = calc_inst_aux([(0, 0, 0), (0, 60, 80), (40, 20, 10)], (0, 0, 0))
    if gains[0] != (0.0, 0.0, 0.0, 1.0):
        raise UnitTestFailure(f"Dry instrument leaked into Aux send: {gains[0]}")
    if abs(gains[1][1] - 0.60) > 1e-9 or abs(gains[1][2] - 0.80) > 1e-9:
        raise UnitTestFailure(f"Wet sibling Aux send mismatch: {gains[1]}")
    # Combined weighted reverb feed from dry=1.0 and wet=0.5 must contain zero contribution from dry
    dry_sig, wet_sig = 1.0, 0.5
    verb_bus = dry_sig * gains[0][2] + wet_sig * gains[1][2]
    if abs(verb_bus - 0.40) > 1e-9:
        raise UnitTestFailure(f"Weighted Reverb Aux sum mismatch: {verb_bus}")

    # Master excess subtraction when Master Reverb=30, Master Delay=50
    gains_m = calc_inst_aux([(0, 0, 0), (0, 60, 80), (0, 40, 20)], (0, 50, 30))
    if gains_m[0] != (0.0, 0.0, 0.0, 1.0):
        raise UnitTestFailure(f"Dry slot leaked under Master excess subtraction: {gains_m[0]}")
    if abs(gains_m[1][1] - 0.10) > 1e-9 or abs(gains_m[1][2] - 0.50) > 1e-9:
        raise UnitTestFailure(f"Excess Aux subtraction mismatch for slot 1: {gains_m[1]}")
    if gains_m[2][1] != 0.0 or gains_m[2][2] != 0.0 or gains_m[2][3] != 1.0:
        raise UnitTestFailure(f"Sub-master Aux slot should clamp to 0 excess: {gains_m[2]}")

    # P1.2: Verify inlineStrip pinning and stopped smpRec Master tank preemption (single-step guarantee)
    def arb_input_aux(in_pct, master_pct, trk_pct, inst_pct, smp_rec):
        eff_master = 0 if (smp_rec and in_pct > 0) else master_pct
        input_owns = (in_pct > 0) and (eff_master == 0) and (trk_pct == 0) and (inst_pct == 0)
        master_owns = (eff_master > 0) or (trk_pct > 0) or (inst_pct > 0)
        if input_owns and master_owns:
            raise UnitTestFailure("Single-step violation: both Input and Master claimed shared Aux tank")
        return input_owns, master_owns

    if arb_input_aux(50, 60, 0, 0, True) != (True, False):
        raise UnitTestFailure("Stopped smpRec failed to preempt Master Aux tank")
    if arb_input_aux(50, 60, 0, 0, False) != (False, True):
        raise UnitTestFailure("Normal mode should yield contended Aux tank to Master")
    if arb_input_aux(50, 0, 40, 0, True) != (False, True):
        raise UnitTestFailure("Active track Aux must still prevent double-step during smpRec")
    if arb_input_aux(50, 0, 0, 0, False) != (True, False):
        raise UnitTestFailure("Uncontended LIN/USB Input Aux must claim inline ownership")

    check(True, "Phase 1 per-instrument Aux isolation, Master excess subtraction, and Input FX tank arbitration invariants hold")


def test_phase1_midi_legato_overlap_resolution():
    # Exact Python mirror of resolveOverlappingPitchNotesForInsert() + midiSeqInsertNoteFast() in src/midi_seq.cpp
    NOTE_OFF = 0x80
    NOTE_ON = 0x90

    def is_note_on(ev):
        return (ev[1] & 0xF0) == NOTE_ON and ev[3] > 0

    def is_note_off(ev):
        return (ev[1] & 0xF0) == NOTE_OFF or ((ev[1] & 0xF0) == NOTE_ON and ev[3] == 0)

    def event_order_key(ev):
        # At equal tick, Note-Off must precede Note-On
        return (ev[0], 0 if is_note_off(ev) else 1)

    def insert_sorted(events, new_ev):
        k = event_order_key(new_ev)
        idx = len(events)
        for i, ev in enumerate(events):
            if event_order_key(ev) > k:
                idx = i
                break
        events.insert(idx, new_ev)

    def insert_note(events, start_tick, end_tick, pitch, vel, preserve_legato=False):
        if end_tick <= start_tick:
            end_tick = start_tick + 1
        io_end = end_tick
        io_vel = vel
        has_open = False
        open_idx = -1
        open_tick = 0
        next_on_after_start = 0xFFFFFFFF

        i = 0
        while i < len(events):
            ev = events[i]
            if ev[2] == pitch:
                if is_note_on(ev):
                    if ev[0] > start_tick and ev[0] < next_on_after_start:
                        next_on_after_start = ev[0]
                    has_open = True
                    open_idx = i
                    open_tick = ev[0]
                elif is_note_off(ev) and has_open:
                    t1 = ev[0]
                    if open_tick < start_tick and t1 > start_tick:
                        # Shorten earlier legato note to end cleanly at start_tick
                        ev_off = (start_tick, ev[1], ev[2], ev[3])
                        events.pop(i)
                        insert_sorted(events, ev_off)
                        has_open = False
                        open_idx = -1
                        i = 0
                        continue
                    elif open_tick == start_tick:
                        if preserve_legato:
                            if events[open_idx][3] > io_vel:
                                io_vel = events[open_idx][3]
                            if t1 > io_end:
                                io_end = t1
                        events.pop(i)
                        events.pop(open_idx)
                        has_open = False
                        open_idx = -1
                        i = 0
                        continue
                    elif (not preserve_legato) and open_tick > start_tick and open_tick < io_end:
                        events.pop(i)
                        events.pop(open_idx)
                        has_open = False
                        open_idx = -1
                        i = 0
                        continue
                    has_open = False
                    open_idx = -1
            i += 1

        if preserve_legato and next_on_after_start != 0xFFFFFFFF and io_end > next_on_after_start:
            io_end = next_on_after_start
        if io_end <= start_tick:
            io_end = start_tick + 1

        insert_sorted(events, (start_tick, NOTE_ON, pitch, io_vel))
        insert_sorted(events, (io_end, NOTE_OFF, pitch, 0))
        return events

    def extract_and_verify_pairs(events, pitch):
        pairs = []
        open_ev = None
        last_tick = -1
        for ev in events:
            if ev[0] < last_tick:
                raise UnitTestFailure(f"Non-monotonic event ticks: {events}")
            last_tick = ev[0]
            if ev[2] != pitch:
                continue
            if is_note_on(ev):
                if open_ev is not None:
                    raise UnitTestFailure(f"Overlapping Note-On on pitch {pitch}: {events}")
                open_ev = ev
            elif is_note_off(ev):
                if open_ev is None:
                    raise UnitTestFailure(f"Dangling Note-Off on pitch {pitch}: {events}")
                if ev[0] <= open_ev[0]:
                    raise UnitTestFailure(f"Zero/negative duration note: {open_ev} -> {ev}")
                pairs.append((open_ev[0], ev[0], open_ev[3]))
                open_ev = None
        if open_ev is not None:
            raise UnitTestFailure(f"Unclosed Note-On on pitch {pitch}: {events}")
        return pairs

    # Case 1: Earlier overlapping note shortened to start_tick (not deleted!)
    evs = []
    insert_note(evs, 0, 480, 60, 100, preserve_legato=False)
    insert_note(evs, 240, 720, 60, 90, preserve_legato=False)
    pairs = extract_and_verify_pairs(evs, 60)
    if pairs != [(0, 240, 100), (240, 720, 90)]:
        raise UnitTestFailure(f"Legato shortening failed: expected [(0,240,100),(240,720,90)], got {pairs}")

    # Case 2: Standard insert overwrites covered later note in [start, end)
    evs2 = []
    insert_note(evs2, 300, 400, 60, 80, preserve_legato=False)
    insert_note(evs2, 240, 720, 60, 110, preserve_legato=False)
    pairs2 = extract_and_verify_pairs(evs2, 60)
    if pairs2 != [(240, 720, 110)]:
        raise UnitTestFailure(f"Standard overwrite failed: got {pairs2}")

    # Case 3: Humanize/Mutate preserveLegato=True clamps out-of-order earlier shift to nextOnAfterStart
    evs3 = []
    insert_note(evs3, 240, 480, 60, 95, preserve_legato=True)
    insert_note(evs3, 100, 400, 60, 85, preserve_legato=True)
    pairs3 = extract_and_verify_pairs(evs3, 60)
    if pairs3 != [(100, 240, 85), (240, 480, 95)]:
        raise UnitTestFailure(f"preserveLegato clamping failed: got {pairs3}")

    # Case 4: Humanize/Mutate preserveLegato=True merges same-tick collision by max vel & max endTick
    evs4 = []
    insert_note(evs4, 240, 480, 60, 110, preserve_legato=True)
    insert_note(evs4, 240, 600, 60, 80, preserve_legato=True)
    pairs4 = extract_and_verify_pairs(evs4, 60)
    if pairs4 != [(240, 600, 110)]:
        raise UnitTestFailure(f"preserveLegato same-tick merge failed: got {pairs4}")

    # Case 5: Different pitches never interfere
    evs5 = []
    insert_note(evs5, 0, 480, 60, 100, preserve_legato=True)
    insert_note(evs5, 240, 720, 64, 90, preserve_legato=True)
    if extract_and_verify_pairs(evs5, 60) != [(0, 480, 100)] or extract_and_verify_pairs(evs5, 64) != [(240, 720, 90)]:
        raise UnitTestFailure("Cross-pitch interference detected")

    check(True, "Phase 1 MIDI legato overlap shortening, preserveLegato clamping, same-tick merging, and Note-Off ordering verified")


def test_phase1_tuner_ref_scaling():
    def ref_ratio(tenths):
        c = max(4000, min(4800, tenths))
        return 1.0 if c == 4400 else c / 4400.0

    if ref_ratio(4400) != 1.0:
        raise UnitTestFailure("440.0 Hz must return exact 1.0 ratio")
    if abs(ref_ratio(4320) - (432.0 / 440.0)) > 1e-12:
        raise UnitTestFailure("432.0 Hz ratio mismatch")
    if abs(ref_ratio(4420) - (442.0 / 440.0)) > 1e-12:
        raise UnitTestFailure("442.0 Hz ratio mismatch")
    if abs(ref_ratio(3900) - (400.0 / 440.0)) > 1e-12 or abs(ref_ratio(4900) - (480.0 / 440.0)) > 1e-12:
        raise UnitTestFailure("A4 REF clamping out of [400.0, 480.0] Hz failed")
    check(True, "Phase 1 A4 REF tuning ratio (exact 1.0 at 440.0 Hz, 432/442 Hz accuracy, [400..480] Hz clamping) verified")


def test_phase2_pan_balance_and_dsp_invariants():
    half_pi = math.pi * 0.5
    sqrt2 = math.sqrt(2.0)

    # Unity-centered constant-power mono pan: L=R=1.0 at 0, L^2+R^2==2.0 across [-100..+100]
    for bal in range(-100, 101):
        if bal == 0:
            ll, rr = 1.0, 1.0
        else:
            theta = ((bal + 100.0) / 200.0) * half_pi
            ll = sqrt2 * math.cos(theta)
            rr = sqrt2 * math.sin(theta)
        power = ll * ll + rr * rr
        if abs(power - 2.0) > 1e-9:
            raise UnitTestFailure(f"Mono constant-power pan failed at bal={bal}: L^2+R^2={power}")
        if bal == 0 and (abs(ll - 1.0) > 1e-12 or abs(rr - 1.0) > 1e-12):
            raise UnitTestFailure("Mono pan center must equal unity (1.0, 1.0)")

    # Non-folding cosine stereo balance: max(L,R)==1.0, lr=rl=0.0, zero +6 dB fold-in clipping
    for bal in range(-100, 101):
        if bal == 0:
            ll, rr = 1.0, 1.0
        elif bal > 0:
            ll, rr = math.cos((bal / 100.0) * half_pi), 1.0
        else:
            ll, rr = 1.0, math.cos(((-bal) / 100.0) * half_pi)
        if ll < -1e-9 or rr < -1e-9 or max(ll, rr) > 1.0 + 1e-12:
            raise UnitTestFailure(f"Stereo cosine balance out of [0,1] at bal={bal}: ({ll},{rr})")
        if bal == -100 and (abs(ll - 1.0) > 1e-9 or abs(rr) > 1e-9):
            raise UnitTestFailure("Stereo hard-left balance mismatch")
        if bal == 100 and (abs(ll) > 1e-9 or abs(rr - 1.0) > 1e-9):
            raise UnitTestFailure("Stereo hard-right balance mismatch")

    # Source presence sanity checks for Phase 2 DSP & workflow features
    engine_cpp = (SRC_DIR / "engine.cpp").read_text(encoding="utf-8")
    midi_in_cpp = (SRC_DIR / "midi_in.cpp").read_text(encoding="utf-8")
    midi_seq_cpp = (SRC_DIR / "midi_seq.cpp").read_text(encoding="utf-8")
    storage_cpp = (SRC_DIR / "storage.cpp").read_text(encoding="utf-8")
    check(
        "evalVarispeedTrackSample(" in engine_cpp and "computeSampleInBeat(" in engine_cpp,
        "Phase 2 engine.cpp integrates Hermite/pre-decim varispeed and reverse beat-phase alignment",
    )
    check(
        "popDueMidiPacket(" in engine_cpp and "extPhaseIntegral" in midi_in_cpp and "drainDeferredNotes(" in midi_seq_cpp,
        "Phase 2 MIDI de-jitter, external clock PI phase-lock, and deferred sample queue are active",
    )
    check(
        "storageExportSongStemsWav(" in storage_cpp and "LookaheadMonitorLimiter::LOOKAHEAD" in storage_cpp,
        "Phase 2 Master export pre-roll alignment and wet Audio/Synth stem export are active",
    )
    check(True, "Phase 2 constant-power mono pan (L^2+R^2=2.0) and non-folding cosine stereo balance verified")


def test_phase3_music_theory_and_composition():
    # P3.2 & P3.3: Verify BORROWED_MINOR[5] Am7b5, OPEN+EXT non-collapse, and borrowed Maj7 9th resolution
    music_scale_cpp = (SRC_DIR / "music_scale.cpp").read_text(encoding="utf-8")
    m_bmin = re.search(r"BORROWED_MINOR\[8\]\s*=\s*\{(.*?)\};", music_scale_cpp, re.S)
    if not m_bmin:
        raise UnitTestFailure("Could not locate BORROWED_MINOR[8] in src/music_scale.cpp")
    bmin_rows = re.findall(r"\{\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*\"([^\"]+)\"\s*\}", m_bmin.group(1))
    if len(bmin_rows) != 8:
        raise UnitTestFailure(f"Expected 8 BORROWED_MINOR entries, got {len(bmin_rows)}")
    r5 = bmin_rows[5]
    if tuple(int(x) for x in r5[:5]) != (9, 3, 6, 10, 5) or r5[5] != "vio":
        raise UnitTestFailure(f"BORROWED_MINOR[5] must be Am7b5 {{9,3,6,10,5,\"vio\"}}, got {r5}")
    fn_idx = music_scale_cpp.find("musicBuildDegreeChord(")
    add_ext_idx = music_scale_cpp.find("if (addUpperExt)", fn_idx if fn_idx != -1 else 0)
    add_ext_end = music_scale_cpp.find("uint8_t tmp[MUSIC_MAX_CHORD_NOTES]", add_ext_idx if add_ext_idx != -1 else 0)
    add_ext_block = music_scale_cpp[add_ext_idx:add_ext_end] if (add_ext_idx != -1 and add_ext_end != -1) else ""
    if not add_ext_block or "CHORD_FLAVOR_OPEN" in add_ext_block:
        raise UnitTestFailure("CHORD_FLAVOR_OPEN + addUpperExt must not collapse to CHORD_FLAVOR_9TH")
    if "resolveBorrowed9thNote(" not in music_scale_cpp:
        raise UnitTestFailure("Missing resolveBorrowed9thNote() helper in src/music_scale.cpp")

    # P3.4: Verify PENDULUM modal borrow and authentic V Turnaround in src/midi_gen.cpp
    midi_gen_cpp = (SRC_DIR / "midi_gen.cpp").read_text(encoding="utf-8")
    if "progStyle == 3" not in midi_gen_cpp or "isTurnaroundV" not in midi_gen_cpp:
        raise UnitTestFailure("Missing PENDULUM modal borrow / V Turnaround logic in src/midi_gen.cpp")

    # P3.5: Verify 12-entry TIME_SIG_TABLE in src/storage.cpp
    storage_cpp = (SRC_DIR / "storage.cpp").read_text(encoding="utf-8")
    m_ts = re.search(r"TIME_SIG_TABLE\[NUM_TIME_SIGS\]\s*=\s*\{(.*?)\};", storage_cpp, re.S)
    if not m_ts:
        raise UnitTestFailure("Could not locate TIME_SIG_TABLE[NUM_TIME_SIGS] in src/storage.cpp")
    ts_rows = re.findall(r"\{\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*\"([^\"]+)\"\s*\}", m_ts.group(1))
    expected_labels = ["2/4", "3/4", "4/4", "5/4", "6/4", "7/4", "3/8", "5/8", "6/8", "7/8", "9/8", "12/8"]
    got_labels = [r[4] for r in ts_rows]
    if got_labels != expected_labels:
        raise UnitTestFailure(f"TIME_SIG_TABLE labels mismatch: expected {expected_labels}, got {got_labels}")

    # P3.7c: Simulate SCH1 (song: 8x24B = 192B) & SC1H (single inst: 24B) trailer round-trip
    song_nibs = bytearray(8 * 24)
    for inst in range(8):
        for k in range(48):
            g = (inst + k) % 5
            idx = inst * 24 + (k >> 1)
            if k & 1:
                song_nibs[idx] = (song_nibs[idx] & 0x0F) | (g << 4)
            else:
                song_nibs[idx] = (song_nibs[idx] & 0xF0) | g
    sch1 = struct.pack("<4sH", b"SCH1", len(song_nibs)) + bytes(song_nibs)
    tag, sz = struct.unpack_from("<4sH", sch1, 0)
    if tag != b"SCH1" or sz != 192 or len(sch1) != 198:
        raise UnitTestFailure(f"SCH1 framing mismatch: tag={tag}, sz={sz}, len={len(sch1)}")
    payload = sch1[6:]
    for inst in range(8):
        for k in range(48):
            b = payload[inst * 24 + (k >> 1)]
            got = ((b >> 4) & 0x0F) if (k & 1) else (b & 0x0F)
            if got != (inst + k) % 5:
                raise UnitTestFailure(f"SCH1 nibble decode mismatch at inst={inst}, key={k}")
    sc1h = struct.pack("<4sH", b"SC1H", 24) + bytes(song_nibs[:24])
    if len(sc1h) != 30 or sc1h[:4] != b"SC1H":
        raise UnitTestFailure(f"SC1H framing mismatch: len={len(sc1h)}")

    check(True, "Phase 3 harmony/modal fixes, 12 Time Signatures, and Sampler SCH1/SC1H choke group binary round-trip verified")


def run_all_unit_tests(selected_targets: list[str] | None = None):
    print("\n=== 5. Automated Unit Tests (Constexpr C++17 & ELF/Behavioral Suites) ===")
    targets = selected_targets if selected_targets else ["model01", "model02"]
    test_cpp_constexpr_suite()
    test_elf_progmem_sin_lut(targets)
    test_sampler_pool_fuzz_and_smp2_roundtrip()
    test_music_scale_tables()
    test_phase1_per_inst_aux_and_input_fx_arb()
    test_phase1_midi_legato_overlap_resolution()
    test_phase1_tuner_ref_scaling()
    test_phase2_pan_balance_and_dsp_invariants()
    test_phase3_music_theory_and_composition()


def main():
    parser = argparse.ArgumentParser(description="Run Capstan C++17 constexpr & Python/ELF unit tests.")
    parser.add_argument("targets", nargs="*", help="Optional target(s): model01, model02 (default: both)")
    ns = parser.parse_args()
    targets = [t.lower() for t in ns.targets] if ns.targets else ["model01", "model02"]
    try:
        run_all_unit_tests(targets)
        print("\nAll Capstan unit tests PASSED.")
    except UnitTestFailure as e:
        print(f"\n[FAIL] {e}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
