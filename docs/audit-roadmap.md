# Capstan (`v2.3`) — Audit Handoff & Phased Implementation Roadmap

This document is the living technical handoff and phased execution ledger generated from the comprehensive **Capstan `v2.3`** codebase audit (evaluated from both an experienced hardware musician/producer perspective and a music-software/DSP/embedded-firmware architecture perspective).

---

## 1. How to Start Any Phase Conversation

Start a fresh Orchestrator conversation for each phase (or every 1–2 phases) with:

> `Read @docs/audit-roadmap.md and begin Phase <N> following the Mandatory 3-Step Phase-Gate Protocol.`

### Mandatory 3-Step Phase-Gate Protocol

Before editing **any** firmware source, header, or build script in a phase, every phase **MUST** begin with these three steps and pause for user confirmation:

1. **Confirm Phase Item List**: Present the numbered list of items (`PN.1`, `PN.2`, ...) scheduled for the phase with concise impact and memory/CPU summaries, allowing the user to explicitly approve, decline, or defer any individual item.
2. **Questions, Decisions & Clarifications**: Present all open architectural, DSP, UX, or music-theory trade-offs, design decisions, and points of uncertainty needing user input.
3. **Proposed Implementation & Verification Plan**: Provide the ordered file/symbol implementation plan and verification criteria, and **STOP to wait for explicit user confirmation** before executing edits.

### Post-Phase Wrap-Up & Invariant Rules

- **Dual-Target Build & Verification**: After executing an approved phase, always build and verify both hardware models using `python build_all.py` (which runs `python tools/recorder_sim/verify_firmware.py` against both `build/model01/Capstan.ino.elf` and `build/model02/Capstan.ino.elf`).
- **Update This Roadmap**: At the end of every completed phase, update the [Phase Log & Decision Ledger](#8-phase-log--decision-ledger) below with accepted/declined items, resolved design decisions, and the newly measured `ITCM`, `DTCM`, and `RAM2` telemetry.
- **Firmware Version Discipline**: Never increment or modify `CAPSTAN_VERSION` (`"2.3"` in [src/config.h](../src/config.h)) unless the user explicitly asks to bump or set the version.
- **Public Cleanliness Discipline**: All files under `src/`, `docs/`, `tools/`, and `.agents/` must pass Suite 4 of [tools/recorder_sim/verify_firmware.py](../tools/recorder_sim/verify_firmware.py) (refer to hardware strictly as `M8`, `M8 Model:01`, and `M8 Model:02`, and use repo-relative paths rather than local user paths).

---

## 2. Verified `v2.3` Hardware & ELF Memory Baseline Snapshot

Measured directly from compiled `v2.3` ELF binaries (`build/model01/Capstan.ino.elf` and `build/model02/Capstan.ino.elf`) via [tools/recorder_sim/verify_firmware.py](../tools/recorder_sim/verify_firmware.py):

| Memory Region | Hard Ceiling / Floor (`verify_firmware.py`) | Live `v2.3` Model:01 (`teensy40`) | Live `v2.3` Model:02 (`teensyMM`) | Remaining Margin Before Build Failure |
|---|---|---|---|---|
| **ITCM (`RAM1` hot code)** | `<= 163,840 B` (5 FlexRAM banks) | `163,512 B` (`_etext = 0x00027EB8`) | `163,512 B` (`_etext = 0x00027EB8`) | **`328 B`** *(329 B spills into bank 6, stealing 32 KB from DTCM!)* |
| **DTCM (`RAM1` data + stack)** | `>= 58,000 B` free stack | `73,248 B` free (`_ebss = 0x200461E0`) | `58,176 B` free (`_ebss = 0x20049CC0`) | **`+15,248 B` (M01) / `176 B` (M02)** |
| **RAM2 (`DMAMEM` buffers + heap)** | `>= 6,500 B` free | `6,880 B` free | `6,880 B` free | **`380 B`** |

> **Stack Safety Note (Model:02)**: `runYinDetectStep()` in [src/tuner.cpp](../src/tuner.cpp#L283-L287) allocates `~8.5 KB` of local float arrays (`~15+ KB` combined across `uiRefresh() -> drawSongTunerView() -> Surface` call frames). Preserving the 5-bank ITCM boundary and expanding DTCM headroom on Model:02 is critical before adding new features.

### Top `v2.3` ELF Symbol Footprints (Model:02 Reference)

| Region | Top Symbols & Verified Sizes |
|---|---|
| **ITCM (`0x00000000..0x00027EB8`)** | `LooperEngine::update` (`8,096 B`) + inner lambda `runBatchedTrackInserts` (`3,448 B`) = `11,544 B`; `prepareAudioTrackFxBlockSlow` (`6,584 B`); `noiseDroneRenderVoice` (`5,368 B`); `_svfiprintf_r` (`4,364 B`); `sf2ApplyVoiceMods` (`4,134 B`); `sf2RenderVoice` (`4,108 B`); `processReverbBlock` (`3,300 B`); `fmSynthRenderBlock` (`3,008 B`); `phaseDistRenderVoice` (`2,936 B`); `processTapeBlock` (`2,892 B`); `fm2OpRenderVoice` (`2,644 B`); `processAudioInputFxBlockSlow` (`2,508 B`) + inner lambda (`1,776 B`); `processDelayBlock` (`2,328 B`); `fmSynthProcessQueuedEvents` (`2,112 B`); `processCompBlock` (`1,898 B`); `samplerRenderVoice` (`1,872 B`); `midiSeqDispatchPlayback` (`1,840 B`); `processChorusBlock` (`1,720 B`); `_malloc_r` (`1,452 B`) + `_realloc_r` (`812 B`) + `_free_r` (`536 B`); `ExFatFormatter::format` (`1,280 B`); `syncAudioTrackAuxTargetsSlow` (`616 B`); `FatFormatter::makeFat32` (`440 B`); `Surface::drawText` (`436 B`). |
| **DTCM (`0x20000000..0x20049CC0`)** | `sf2PreRoll` (`41,088 B`); `samplerStreams` (`34,112 B`); `inputRing` (`32,768 B`); `cellBuf` (`30,000 B` on Model:02 / `14,800 B` on Model:01); `delayBufL` (`28,880 B`); `samplerKeyFile` (`16,896 B`); `chunk` (`16,384 B`); `verbAp3BufR`/`verbAp2BufL`/`verbAp1BufR`/`verbAp1BufL` (`16,816 B`); `sf2Voices` (`4,736 B`); `tunerRing` (`4,096 B`); `voices` (`2,432 B`); `sf2Slots` (`1,472 B`); `chorBufL`/`chorBufR` (`2,752 B`); `tracks` (`1,376 B`); `SD` (`1,236 B`); `samplerDirs` (`1,152 B`); `__malloc_av_` (`1,032 B`); `sf2ModPool` (`1,024 B`); `sf2CcVal` (`1,024 B`); `inRing` (`1,024 B`). |
| **RAM2 (`0x20200000..0x20280000`)** | `rings` (`258,048 B`); `eventPool` (`155,648 B` = `19,456` events); `delayBufR` (`28,880 B`); `wavePeakPool` (`21,312 B`); `sf2ZonePool` (`12,192 B`); `verbAp3BufL` (`4,616 B`); `rx_ring` (`4,096 B`); `sinLut` (`4,096 B`); `verbAp2BufR` (`3,824 B`); `tx_ring` (`3,072 B`); `sharedBrowserPool` (`2,048 B`); `sf2InstZoneIds` (`2,032 B`); `tapeWowPoolDma` (`1,936 B`); `ndVoices` (`1,536 B`); `selNotes` (`1,536 B`). |

### Non-Negotiable Teensy 4 & M8 Invariants

1. **SDIO DMA vs. `DMAMEM` (`RAM2`) Cache Coherency**: Never pass any `DMAMEM` (`RAM2`) buffer directly to `FsFile::read()` / `FsFile::write()`. Stage through `storageSharedChunkBuf()` (`chunk` in uncached `RAM1` DTCM) or a `RAM1` stack buffer, and explicitly `memset` any new `DMAMEM` (`NOLOAD`) buffer at boot/init.
2. **`FLASHMEM` & `PROGMEM` Placement**: Mark cold/UI/storage/config functions `FLASHMEM` (including helper lambdas inside `FLASHMEM` functions); **never** mark a function `FLASHMEM` if it contains (or inlines a helper containing) a `static` local variable (GCC `.progmem` section type conflict). Mark read-only lookup tables `PROGMEM`.
3. **3-Tier Real-Time Threading Boundary**:
   - Tier 1: `LooperEngine::update()` (`IRQ_SOFTWARE` prio `208`, `128` samples = `2.902 ms`).
   - Tier 2: `midi_usb.cpp::poll()` (`IntervalTimer` at `250 µs` / `4 kHz`, prio `224`; drives `midiSeqIsrTick()` every 4th tick at `1 kHz`).
   - Tier 3: `loop()` (SDIO, I2C keys/charger, SPI TFT). Never access `SdFat`, `Wire`, or `SPI` from Tier 1 or Tier 2; communicate via lock-free ring indices, `SeqEditGuard`, and short `saveIrq()`/`restoreIrq()` sections.
4. **`SdFat::seekSet()` EOF Rule**: Never seek past `file.fileSize()`; pad with `padTrackFileToBytePos()` **before** staging recording samples into shared `chunk`.
5. **Flicker-Free `Surface` Compositing**: Never erase regions before periodic `uiRefresh()` redraws; composite into `Surface` (`cellBuf`), guard with `hashMix()` dirty keys, and interleave `keepStreaming()`.
6. **Manual-Save-Only Song Persistence**: Never auto-save `SONG.DAT` / `MIDI.DAT` / `INST.DAT` on stop/load/idle; call `syncSdCard()` after explicit saves.

---

## 3. Phase 0: Headroom Unlock & Architectural Debt Foundations (`P0.1`–`P0.8`)

**Goal**: Eliminate the `328 B` ITCM / `176 B` Model:02 DTCM / `380 B` RAM2 build cliff and lay clean structural foundations before modifying DSP, MIDI, and music-theory behavior.

| ID | Item | Target Files & Symbols | Root Cause / Rationale | Expected Impact |
|---|---|---|---|---|
| **P0.1** | **Move Cold/Block-Rate Helpers Out of ITCM** | [src/master_fx.cpp](../src/master_fx.cpp#L3374-L3540) (`prepareAudioTrackFxBlockSlow`, `syncAudioTrackAuxTargetsSlow`); [src/ui.h](../src/ui.h) / [src/ui.cpp](../src/ui.cpp) (`Surface::drawText`) | `prepareAudioTrackFxBlockSlow` (`6,584 B`) and `syncAudioTrackAuxTargetsSlow` (`616 B`) run at most once per `2.902 ms` audio block (verified zero `static` locals); `Surface::drawText` (`436 B`) is pure UI code. | **`+7,636 B` ITCM** (negligible `<0.1%` CPU via 32 KB L1 I-cache) |
| **P0.2** | **Move Read-Only `sinLut[1024]` from `RAM2` to `PROGMEM`** | [src/instruments.cpp](../src/instruments.cpp#L23-L25), [src/instruments.h](../src/instruments.h#L164-L166), [tools/recorder_sim/verify_firmware.py](../tools/recorder_sim/verify_firmware.py#L1383-L1386) | `DMAMEM float sinLut[1024]` consumes `4,096 B` of scarce `RAM2` (`380 B` margin!) for a read-only constant table. Moving it to compile-time `PROGMEM constexpr float` uses the same Cortex-M7 32 KB L1 D-cache and updates `verify_firmware.py` to assert Flash (`>= 0x60000000`). | **`+4,096 B` RAM2** (11× RAM2 margin expansion) |
| **P0.3** | **Eliminate `new M8Display(...)` Heap Allocation** | [src/M8Board.cpp](../src/M8Board.cpp#L98-L105) | Single `new M8Display(...)` call is the firmware's dynamic allocation site. Replacing with static `alignas(M8Display)` storage + placement `new` ensures zero firmware heap allocations (and eliminates `_malloc_r` `1,452 B` ITCM / `__malloc_av_` `1,032 B` DTCM if no library code retains `malloc`). | Cleaner static-allocation invariant; up to `+1.4 KB` ITCM / `+1 KB` DTCM if unreferenced by newlib |
| **P0.4** | **Compact `samplerKeyFile` in DTCM** | [src/inst_sampler.cpp](../src/inst_sampler.cpp#L59) | `samplerKeyFile[8][48][44]` consumes **`16,896 B` of RAM1 DTCM** (despite docs/code staging it as `DMAMEM`). Replacing the sparse 384-slot 3D array with a deduplicated indexed filename pool (`128` or `192` × `44 B` + `uint8_t keyFileIdx[8][48]`, `0xFF` = empty) frees massive DTCM on both models. | **`+8.1–10.9 KB` DTCM** on both Model:01 & Model:02 |
| **P0.5** | **Per-Function `FLASHMEM` Subsections (`--gc-sections`) & Unused `SdFat` Formatters** | [src/config.h](../src/config.h), optional [tools/teensy_msc/patch.py](../tools/teensy_msc/patch.py) | Teensyduino maps all `FLASHMEM` functions per `.cpp` into one `.progmem` section, blocking `--gc-sections` dead-code stripping. A unique `.progmem.fn.*` subsection macro restores per-function GC; optionally patching `SdFat` formatters (`ExFatFormatter::format` `1,280 B`, `FatFormatter::makeFat32` `440 B`) out of ITCM reclaims another `~1.7 KB` ITCM. | Automatic dead-code stripping + up to **`+1.7 KB` ITCM** |
| **P0.6** | **Deduplicate `LooperEngine::update()` Hot Audio Loop** | [src/engine.cpp](../src/engine.cpp#L1293-L1989) | `LooperEngine::update()` (`1,032` lines / `11,544 B` ITCM) duplicates the entire transport step, loop wrap, `0xF8` clock queue, ring decode, overdub, aux-send, and master FX loop across `runBatchedTrackInserts` (`3,448 B`) and the `else` fallback loop. Unifying into one 3-stage block pipeline eliminates divergence hazards and shrinks ITCM. | **`+3.2–3.5 KB` ITCM** + single source of truth for Phases 1–4 |
| **P0.7** | **Unified Modal Lifecycle Registry (`ModalOps`)** | [src/app.h](../src/app.h), [src/app.cpp](../src/app.cpp#L433-L490), [src/input.cpp](../src/input.cpp#L657-L685), [src/ui.cpp](../src/ui.cpp) | Replaces 22 ad-hoc global modal booleans and manual `setPage()` / `canOptScrubTimeline()` / `pollKeys()` cascades that directly caused data-loss bugs like `resetMidiGenModal()`. | Prevents missed modal teardown bugs; simplifies all future UI phases |
| **P0.8** | **Host C++ Unit Test Harness & `v2.3` Doc/Skill Sync** | `tools/recorder_sim/`, [GEMINI.md](../GEMINI.md), [docs/architecture.md](../docs/architecture.md), [Capstan.ino](../Capstan.ino#L10-L12), `.agents/skills/*/SKILL.md` | `verify_firmware.py` has zero C++ behavioral/DSP tests and zero coverage of `v2.3` `music_scale.*`, `midi_gen.*`, `midi_perf.*`; docs/skills lag at `v1.5`/`v1.6`/`v2.2`. | Automated regression safety for Phases 1–4 + accurate docs |

---

## 4. Phase 1: Critical Audio/DSP Routing & Data-Integrity Bug Fixes (`P1.1`–`P1.5`)

**Goal**: Resolve every confirmed high/critical audio bleed, silent recording drop, tuning mismatch, and MIDI data-loss defect.

| ID | Severity | Item & Target Files | Root Cause & Proposed Fix |
|---|---|---|---|
| **P1.1** | **CRITICAL** | **Isolate Per-Instrument FX Bus Bleed** ([src/instruments.cpp](../src/instruments.cpp#L1590-L1608), [src/instruments.cpp](../src/instruments.cpp#L1812-L1909), [src/master_fx.cpp](../src/master_fx.cpp)) | **Bug**: Every instrument with `hasBusFx` (`chorus/delay/reverb/tape/comp > 0`) sums 100% into one shared `fxSendL/R` inline bus driven by `max()` across all slots—so `I02`'s 80% Reverb/Delay/Tape drenches `I01`'s dry `COMP`-only drums, and `I01`'s compressor pumps `I02`'s pad. **Fix**: Route per-instrument Chorus/Delay/Reverb via weighted Aux sends (`0.0f` when `0`, matching `AudioTrackFxBlockCtx` in `src/master_fx.cpp:3450-3464`) and process `Tape`/`Comp` independently of Aux sends (per-instrument `CompUnit` costs `8 × 56 B = 448 B` DTCM). |
| **P1.2** | **CRITICAL** | **Fix Audio Input FX (`CHORUS`, `DELAY`, `REVERB`) Recording Parity (`LIN`, `USB`, & Sampler Key Rec)** ([src/engine.cpp](../src/engine.cpp#L923-L943), [src/engine.cpp](../src/engine.cpp#L1220-L1234), [src/engine.cpp](../src/engine.cpp#L1270-L1272), [src/page_song_settings.cpp](../src/page_song_settings.cpp#L658-L665)) | **Bug**: UI claims `"PRE-MONITOR & PRE-RECORD"`, yet `SRC = USB` always drops Input Chorus/Delay/Reverb onto tape (`uL/uR` has no aux return); `SRC = LIN` silently drops them whenever `MONITOR LINE == OFF` or any track/synth uses Aux FX (and bleeds monitored USB wet return into `LIN` recordings when both are monitored); Sampler key recording (`smpRec` via `recSampleL/R`) also drops Input Aux FX. **Fix**: Add `srcUsbGetsAuxWet` and `smpRec` parity, isolate active recording source Aux return when tanks are uncontended, and show an explicit `"AUX FX: MON ONLY"` badge whenever playback tracks occupy the shared Chorus/Delay/Reverb tanks. |
| **P1.3** | **HIGH** | **Fix `resetMidiGenModal()` Silently Committing Unapplied Previews** ([src/midi_gen.cpp](../src/midi_gen.cpp#L784-L791), [src/track_edit.cpp](../src/track_edit.cpp#L740-L746), [src/app.cpp](../src/app.cpp#L465)) | **Bug**: Calling `setPage()` or `trackEditReset()` while `MidiGenModal` is previewing calls `resetMidiGenModal()`, which clears `hasUndoSnapshot = false` without restoring `_GENUNDO.TMP`, permanently overwriting the user's original MIDI region without pressing `[ APPLY ]`. **Fix**: Restore `_GENUNDO.TMP` / backup clip and clean temp files inside `resetMidiGenModal()` whenever `genKind != MidiGenKind::None`. |
| **P1.4** | **HIGH** | **Fix `Humanize` & `Mutate` Deleting Legato Repeated Notes** ([src/midi_gen.cpp](../src/midi_gen.cpp#L554-L604), [src/midi_seq.cpp](../src/midi_seq.cpp#L2765-L2853), [src/midi_seq.cpp](../src/midi_seq.cpp#L2914-L2939)) | **Bug**: `midiSeqInsertNoteFast()` calls `removeOverlappingPitchNotes()`, which deletes any prior same-pitch note whose `[openTick, t1)` touches `[startTick, endTick)`. Legato repeated drums/bass notes whose timing/gate jitter overlaps by even 1 tick delete the preceding note. **Fix**: Shorten an overlapping earlier note's Note-Off to `startTick` (`openTick < startTick && t1 > startTick`, matching `midiSeqQuantizeRegion()` at line `2720`) instead of deleting the entire note. |
| **P1.5** | **HIGH** | **Apply Per-Song `A4 REF` (`400.0..480.0 Hz`) to All Internal Instruments** ([src/instruments.cpp](../src/instruments.cpp#L45-L58), [src/instruments.cpp](../src/instruments.cpp#L563-L576), [src/inst_sf2.cpp](../src/inst_sf2.cpp#L3303-L3309), [src/tuner.cpp](../src/tuner.cpp#L570-L581)) | **Bug**: `semitoneStepOct9[]` hardcodes `A4 = 440.0 Hz` and SF2/Sampler ignore `tunerRefTenths()`, causing all internal instruments to clash with song `A4 REF` pitch-matching and read out-of-tune in Capstan's own Tuner. **Fix**: Cache `tunerRefRatio = tunerRefTenths() / 4400.0f` and scale synth/SF2/pitched-Sampler frequency steps (`0 B` RAM, 1 float multiply/block). |

---

## 5. Phase 2: Tape/Clock Precision, Gain Staging, Synth DSP & Workflow Polish (`P2.1`–`P2.7`)

**Goal**: Elevate audio fidelity, external hardware timing/sync, mixing gain staging, synth DSP quality, and export/import ergonomics to studio-grade standards.

| ID | Severity | Item & Target Files | Technical Diagnosis & Proposed Fix |
|---|---|---|---|
| **P2.1** | **HIGH** | **Interpolated Continuous Varispeed + Master Export Speed & Limiter Pre-Roll Alignment** ([src/engine.cpp](../src/engine.cpp#L1493-L1512), [src/engine.cpp](../src/engine.cpp#L1787-L1809), [src/storage.cpp](../src/storage.cpp#L4417)) | Add linear/4-pt Hermite fractional ring interpolation + lightweight decimation LP for `|speed| > 1.0x` to eliminate ZOH mirror imaging (`0.50x`) and `11.025 kHz` sideband whine (`0.75x`/`1.25x`). Preserve positive varispeed (or offer `[1.00X / CUR SPEED]`) in `storageExportMasterAudioWav()` and trim the 64-sample `postFxLimiter` lookahead pre-roll at frame `0`. |
| **P2.2** | **HIGH** | **Fix Reverse Playback `sampleInBeat` Modulo Phase & 23-Tick `0xF8` Skip** ([src/engine.cpp](../src/engine.cpp#L880-L885), [src/engine.cpp](../src/engine.cpp#L1450-L1462), [src/engine.cpp](../src/engine.cpp#L1969-L1981), [src/storage.cpp](../src/storage.cpp#L3505-L3515)) | Compute reverse elapsed-in-beat phase consistently via `(safeSpb - 1u) - (tf % safeSpb)` (or reverse-aligned phase) on reverse loop wrap, `storageSeekTape()`, and speed sign flips so downbeats and all 24 `0xF8` ticks/beat stay in phase in reverse. |
| **P2.3** | **MEDIUM** | **External MIDI Sub-Block `dueUs` De-Jitter, External Clock PI Phase-Lock & ISR Non-Blocking Sample Queue** ([src/midi_seq.cpp](../src/midi_seq.cpp#L311-L315), [src/midi_seq.cpp](../src/midi_seq.cpp#L1388-L1400), [src/midi_usb.cpp](../src/midi_usb.cpp), [src/midi_in.cpp](../src/midi_in.cpp#L498-L525)) | Stamp external TRS/USB `MidiOutPkt` with `dueUs` derived from `sampleOffset` and drain in `250 µs` `usbTimer` (eliminating `2.902 ms` block bursts). Add bounded PI phase-error trim (`±1..4` samples/beat) locked to incoming `0xF8` edges to prevent deadband drift. Queue deferred uncached Sampler/SF2 Note-Ons without stalling same-tick Note-Offs/CCs in `midiSeqIsrTick()`. |
| **P2.4** | **MEDIUM** | **Constant-Power Audio Track Pan/Balance Law & Smooth Mute Tail Hold** ([src/engine.cpp](../src/engine.cpp#L91-L118), [src/master_fx.cpp](../src/master_fx.cpp#L2579-L2599), [src/master_fx.cpp](../src/master_fx.cpp#L3321-L3337)) | Port constant-power `sin/cos` mono pan and cosine stereo balance (eliminating `+3 dB` mono center bulge and `+6 dB` stereo fold-in clipping, matching `src/inst_sf2.cpp:3322-3338`). Scale `trackAuxHoldBlocks` with `effVerb` (up to `~3 s`) so muting a wet track lets its tail decay smoothly instead of collapsing at `383 ms`. |
| **P2.5** | **MEDIUM** | **Decouple Metronome Click from Program `monLimiter` Detector** ([src/engine.cpp](../src/engine.cpp#L2028-L2031)) | Limit `progMonL/R` through `monLimiter` first, then mix the woodblock click with a zero-release soft-clip guard so loud clicks never pump backing mixes during overdubs. |
| **P2.6** | **MEDIUM** | **PolyBLEP Oscillators, Linear-Interpolated `instSinLutAt` & Synth `FLT` UX Fix** ([src/instruments.h](../src/instruments.h#L164-L166), [src/instruments.h](../src/instruments.h#L231-L244), [src/inst_fm2op.cpp](../src/inst_fm2op.cpp#L104-L127), [src/inst_fm2op.cpp](../src/inst_fm2op.cpp#L189-L220), [src/inst_noisedrone.cpp](../src/inst_noisedrone.cpp#L351-L353)) | Add 4-line PolyBLEP anti-aliasing to `Saw`/`Square`, add linear fractional interpolation to `instSinLutAt()`, and decouple `FLT AMT = 0` from muffling the voice at `~200 Hz` / killing FM modulator index. |
| **P2.7** | **LOW** | **Multi-Paste Instrument Clipboard, Format-1 `.mid` Multi-Track Import & Audio Stem Export** ([src/instruments.cpp](../src/instruments.cpp#L410-L413), [src/inst_sampler.cpp](../src/inst_sampler.cpp#L2135), [src/inst_sf2.cpp](../src/inst_sf2.cpp#L2818), [src/midi_seq.cpp](../src/midi_seq.cpp#L3434-L3591), [src/storage.cpp](../src/storage.cpp)) | Keep Instrument clipboard intact across multiple pastes; offer `[MERGED -> M#]` vs `[SPLIT -> M1..M8 + BPM]` on Format-1 `.mid` import; add per-track wet Audio/Synth stem export to `<Song>/STEMS/`. |

---

## 6. Phase 3: Music Theory Alignment & Composition Enhancements (`P3.1`–`P3.7`)

**Goal**: Unify musical terminology across the device, fix harmonic/voice-leading bugs, and unlock non-`4/4` meters, triplet/swung rhythms, tempo-safe looping, and melodic sampling.

| ID | Item & Target Files | Technical Diagnosis & Proposed Enhancement |
|---|---|---|
| **P3.1** | **Unify Device-Wide Octave Naming (`C4 = 60` Scientific Pitch vs `C5 = 60`)** ([src/page_song_settings.cpp](../src/page_song_settings.cpp#L321-L328), [src/music_scale.cpp](../src/music_scale.cpp#L271), [src/page_midi.cpp](../src/page_midi.cpp), [src/inst_sampler.h](../src/inst_sampler.h#L8), [src/inst_sampler.cpp](../src/inst_sampler.cpp#L22-L34)) | Resolve the 1-octave split where MIDI `69` (`440 Hz`) displays `A 4` in the Tuner (`n/12 - 1`) but `A5` in Piano Roll, Scale Engine, Performer, and Sampler (`n/12`). Standardize on Scientific Pitch (`C4 = 60`, `A4 = 69`) or expose a single System Settings toggle (`STD C4=60` / `TRK C5=60`) governing all views uniformly. |
| **P3.2** | **Fix `CHORD_FLAVOR_OPEN` + `UPPER EXT` Spread-7th Voicings** ([src/music_scale.cpp](../src/music_scale.cpp#L835-L842), [src/music_scale.cpp](../src/music_scale.cpp#L943-L946), [src/music_scale.cpp](../src/music_scale.cpp#L962-L998)) | Stop rewriting `CHORD_FLAVOR_OPEN` to close-voiced 5-note `CHORD_FLAVOR_9TH` when `addUpperExt == true` (which rendered lines `839-842` dead code), and support `addUpperExt` cleanly on borrowed `OPEN`/`POWER`/`9TH` chords. |
| **P3.3** | **Fix Borrowed Minor `vi` (`Adim7` -> `♮viø7` `Am7b5`) & Borrowed `bIIMaj7(b9)` Clash** ([src/music_scale.cpp](../src/music_scale.cpp#L142), [src/music_scale.cpp](../src/music_scale.cpp#L312), [src/music_scale.cpp](../src/music_scale.cpp#L994-L996)) | Change `BORROWED_MINOR[5]` `off7` from `9` (`Gb`, foreign `b5` in C minor) to `10` (`G` -> Dorian/Melodic-Minor `♮viø7`, `Am7b5`). Prevent downward scale-snap tie-break from snapping borrowed `bIIMaj7` 9th extensions onto `b9` (`+13`); snap major-quality borrowed extensions to `Maj9` (`+14`) or `#11` (`+18`). |
| **P3.4** | **Fix `"PENDULUM"` & `"V Turnaround"` Modal Progression Bugs** ([src/midi_gen.cpp](../src/midi_gen.cpp#L54), [src/midi_gen.cpp](../src/midi_gen.cpp#L170), [src/midi_gen.cpp](../src/midi_gen.cpp#L185-L186)) | Make `"PENDULUM"` (`{0, 6, 5, 6}`) borrow `bVII`/`bVI` in Major/Harmonic Minor instead of emitting `I - vii° - vi - vii°`, and enforce authentic dominant `V7` on cadential turnarounds (`borr = false` in Major, `borr = true` in Natural Minor). |
| **P3.5** | **Per-Song Time Signatures (`3/4`, `4/4`, `5/4`, `6/8`, `7/8`, etc.)** ([src/config.h](../src/config.h#L62), [src/storage.h](../src/storage.h#L26-L28), [src/engine.cpp](../src/engine.cpp), [src/ui.cpp](../src/ui.cpp), [src/midi_gen.cpp](../src/midi_gen.cpp)) | Replace hardcoded `BEATS_PER_BAR = 4` with per-song numerator/denominator encoded inside unused legacy bytes of 40-byte `SongSettings` (preserving exact `232 B` `SONG.DAT v3` layout), aligning metronome downbeats, bar locators, timeline ticks, Piano Roll bars, and generators. |
| **P3.6** | **Triplet Grids (`1/8T`, `1/16T`), Swing % & Quantize Strength %** ([src/page_midi.cpp](../src/page_midi.cpp#L50-L55), [src/track_edit.cpp](../src/track_edit.cpp#L31-L39), [src/midi_seq.cpp](../src/midi_seq.cpp#L2583-L2761)) | Leverage `MIDI_PPQN = 480` exact triplet divisibility (`1/8T = 160`, `1/16T = 80` ticks) to add Piano Roll grid selection and Track Edit Quantize `8thT`/`16thT`, `STRENGTH 25%..100%`, and `SWING 50%..75%`. |
| **P3.7** | **BPM-Locked Bar Loops, Tempo-Synced Delay Subdivisions & Chromatic/Choke WAV Sampler** ([src/app.cpp](../src/app.cpp#L1283-L1292), [src/master_fx.cpp](../src/master_fx.cpp#L478-L480), [src/inst_sampler.h](../src/inst_sampler.h), [src/inst_sampler.cpp](../src/inst_sampler.cpp#L3435-L3439)) | Rescale bar-mode `punchInFrame`/`punchOutFrame` when changing BPM on MIDI sketches; add BPM-synced Delay subdivisions (`1/16`, `1/8T`, `1/8`, `1/8D`, `1/4` w/ 2x Lo-Fi Dub clock inside existing `14,440`-sample buffer, `0 B` RAM); add Chromatic pitch-spread mode and Hi-Hat Choke groups to the 48-Key WAV Sampler. |

---

## 7. Phase 4: Uniquely-Capstan Character-Adding Portable Features (`P4.1`–`P4.6`)

**Goal**: Deliver distinctive, low-risk, cassette-portastudio creative workflows tailored to the 8-button M8 form factor.

| ID | Feature | Summary & Resource Budget |
|---|---|---|
| **P4.1** | **"Capstan Pinch-Roller" Chromatic Varispeed + `0.5x`/`2.0x` Recording + `TAPE+MIDI` Pitch-Link** | 12-TET semitone (`-12..+12 st`) + fine-cent varispeed via 16.16 fixed-point accumulator; optional `TAPE+MIDI` lockstep tempo+pitch link across all 8 Audio + 8 MIDI/Synth tracks; unlock half-speed (`0.5x`) and double-speed (`2.0x`) overdub/replace tape recording. **Budget**: `0 B` RAM2, `~8 B` DTCM, `<1%` CPU. |
| **P4.2** | **Mechanical Tape Stop / Spin-Up Motor Inertia & Live Brake** | Configurable capstan motor slew (`INSTANT`, `CASSETTE 65ms`, `REEL 220ms`, `BRAKE 450ms`) on transport start/stop plus playable momentary `"TAPE BRAKE"` trigger / MIDI CC. **Budget**: `12 B` DTCM, `0 B` buffers. |
| **P4.3** | **1-Gesture "Bounce Loop to Sampler Key / 4-8-16 Auto-Chopper"** | Action inside Track Edit Menu that bounces the highlighted Audio/MIDI loop region directly into `<Song>/SAMPLES/` and assigns it to the next empty Sampler key (1-slice) or auto-chops across `4`/`8`/`16` consecutive keys with zero-crossing fades. **Budget**: `0 B` new RAM (offline in `loop()` via `chunk`). |
| **P4.4** | **Non-Destructive "Undo Last Tape Pass" (`_UNDO.TMP` Shadow Take)** | Preserves pre-pass overwritten audio sectors to `<Song>/AUDIO/_UNDO.TMP` during Replace/Overdub passes and exposes `UNDO / REDO LAST PASS` (Take A/B swap) in Track `OPT+EDIT`. **Budget**: `24 B` DTCM metadata, `0 B` buffers. |
| **P4.5** | **32-Sample Loop/Punch Micro-Splice Declicker & Oxide Age Tape Modes** | Adds a 32-sample (`0.73 ms`) crossfade tail across loop wraps and punch boundaries to eliminate splice clicks, plus selectable `STUDIO / CHROME / WORN 4-TRK` saturation/head-bump tone profiles in `TapeUnit`. **Budget**: `64 B` DTCM, `0 B` RAM2. |
| **P4.6** | **Momentary "Tape Dub Perform" 6-Button Live Macros** | Extends the `6-PERFORM` overlay model to Audio/Master with spring-loaded momentary dub controls (Dub Delay Throw, Tape Flutter Gust, Radio/Telephone EQ Isolate, 1-Beat Tape Stutter, Tape Brake) snapping cleanly back to mix baselines on release. **Budget**: `~48 B` DTCM snapshot, `0 B` RAM2. |

---

## 8. Phase Log & Decision Ledger

Update this table at the end of every completed phase after running `python build_all.py` and `python tools/recorder_sim/verify_firmware.py`.

| Phase | Status | Accepted Items | Declined / Deferred Items | Key Design Decisions | Post-Phase ELF Telemetry (`Model:01` / `Model:02`) |
|---|---|---|---|---|---|
| **Baseline (`v2.3`)** | Verified | — | — | Audit completed; `docs/audit-roadmap.md` initialized | ITCM: `163,512 B` (`328 B` free) · DTCM free: `73,248 B` (M01) / `58,176 B` (M02) · RAM2 free: `6,880 B` |
| **Phase 0** | Completed | `P0.1`, `P0.2`, `P0.3`, `P0.4`, `P0.5`, `P0.6`, `P0.8a` | `P0.7` (`ModalOps` deferred), `P0.8b` (doc/skill baseline sync deferred) | 1: Option A (`128`-slot `SamplerFilePool`); 2: Option A (`LooperEngine::update` unified in Phase 0); 3: Option A (per-fn `.flashmem.fn.*` sections, `patch.py` untouched); 4: Option A (`P0.8a` `constexpr` C++17 + ELF/Python unit tests now) | ITCM: `151,688 B` (`12,152 B` free, M01) / `151,816 B` (`12,024 B` free, M02) · DTCM free: `84,096 B` (M01) / `69,024 B` (M02) · RAM2 free: `10,976 B` |
| **Phase 1** | Completed | `P1.1`, `P1.2`, `P1.3`, `P1.4`, `P1.5` | — | 1: Option A (per-inst `TapeUnit[8]` + `CompUnit[8]` + weighted Aux); 2: Option A (inline uncontended `LIN`/`USB`/`smpRec` + zero-bleed contended capture + `AUX FX: MON ONLY` badge); 3: Option A (shorten earlier legato Note-Offs + `preserveLegato` in Humanize/Mutate); 4: Option A (live `A4 REF` on Fm2Op/PD/NoiseDrone + pitched SF2 `scaleTuning > 0`) | ITCM: `152,680 B` (`11,160 B` free, M01) / `152,744 B` (`11,096 B` free, M02) · DTCM free: `79,168 B` (M01) / `64,064 B` (M02) · RAM2 free: `8,928 B` |
| **Phase 2** | Completed | `P2.1`, `P2.2`, `P2.3`, `P2.4`, `P2.5`, `P2.6`, `P2.7a`, `P2.7c` | `P2.7b` (Format-1 `.mid` merge/split import declined) | 1: Option A (conditional speed modal when `!= +1.00x`, w/ reverse + 32-samp lookahead pre-roll trim); 2: Option A (`FLT AMT=0` open bypass / static FM index, 100% parity at `AMT=127`); 3: Option A (`EXPORT AUDIO STEMS` row, wet audible `A1..A8` & `M1..M8` stems w/ Master FX bypassed); 4: `P2.7b` Format-1 `.mid` split declined | ITCM: `158,248 B` (`5,592 B` free, M01) / `158,312 B` (`5,528 B` free, M02) · DTCM free: `76,928 B` (M01) / `61,824 B` (M02) · RAM2 free: `8,928 B` |
| **Phase 3** | Pending | *TBD* | *TBD* | *TBD* | *TBD* |
| **Phase 4** | Pending | *TBD* | *TBD* | *TBD* | *TBD* |
