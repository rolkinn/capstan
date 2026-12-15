// midi_gen.cpp — MIDI Region GENERATE (4 Archetypes), MUTATE & HUMANIZE Modals with Live Loop Audition
#include "midi_gen.h"
#include "track_edit.h"
#include "inst_sampler.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>

using namespace m8;
using namespace looper;

static constexpr int GEN_BAND_COUNT = 8;

PROGMEM static const char *const ARCH_NAMES[GEN_ARCH_COUNT] = {
  "CHORD PROG", "EUCLIDEAN SEQ", "DRUMMER", "AMBIENT"
};

PROGMEM static const char *const PROG_STYLE_NAMES[5] = {
  "TONIC LED", "JAZZY 7/9", "MINOR LEAN", "PENDULUM", "ROAMING"
};
static constexpr uint8_t PROG_RHY_COUNT = 12;
PROGMEM static const char *const PROG_RHY_NAMES[PROG_RHY_COUNT] = {
  "PAD", "BEAT", "OFFBEAT", "TRESIL",
  "ARP 1/1", "ARP 1/2", "ARP 1/4", "ARP 1/4T",
  "ARP 1/8", "ARP 1/8T", "ARP 1/16", "ARP 1/32"
};
PROGMEM static const uint16_t PROG_ARP_TICKS[8] = {
  1920, 960, 480, 320, 240, 160, 120, 60
};
PROGMEM static const char *const EUCLID_CONT_NAMES[5] = {
  "WALK", "PENDUL", "ARP", "OCT.BAS", "CALL/RSP"
};
PROGMEM static const char *const DRUM_FEEL_NAMES[5] = {
  "BOOMBAP", "4-FLOOR", "BREAK", "EUCLID", "CHOPS"
};
PROGMEM static const char *const AMB_LEN_NAMES[3] = {
  "SHORT", "MED", "LONG"
};
PROGMEM static const char *const AMB_HARM_NAMES[3] = {
  "OPEN 5TH", "CONSON", "FULL SCL"
};
PROGMEM static const char *const MUTATE_TARGET_NAMES[3] = {
  "BOTH", "PITCH", "RHYTHM"
};
static constexpr uint8_t QNT_GRID_COUNT = 6;
PROGMEM static const char *const QNT_GRID_NAMES[QNT_GRID_COUNT] = {
  "1/4", "1/8", "1/8T", "1/16", "1/16T", "1/32"
};
PROGMEM static const uint16_t QNT_GRID_TICKS[QNT_GRID_COUNT] = {
  480, 240, 160, 120, 80, 60
};

// Curated 4-chord degree templates (0..6 = I..vii)
PROGMEM static const uint8_t PROG_TEMPLATES[8][4] = {
  {0, 4, 5, 3}, // I - V - vi - IV
  {1, 4, 0, 5}, // ii - V - I - vi
  {0, 5, 2, 6}, // i - VI - III - VII
  {3, 4, 2, 5}, // IV - V - iii - vi (Royal Road / J-Pop / Lofi)
  {0, 3, 0, 4}, // I - IV - I - V
  {5, 3, 0, 4}, // vi - IV - I - V
  {0, 6, 5, 6}, // i - bVII - bVI - bVII (Modal / Dark)
  {1, 4, 2, 5}  // ii - V - iii - vi (Jazz turnaround)
};
PROGMEM static const int8_t PROG_MARKOV_STEPS[5] = {3, 4, 5, 1, 2}; // +4th, +5th, +6th, +2nd, +3rd
PROGMEM static const uint16_t PROG_TRES_OFFS[3] = {0, 720, 1440};
PROGMEM static const uint16_t PROG_TRES_DURS[3] = {560, 560, 400};
PROGMEM static const uint8_t DRUM_DEF_KIT[6] = {0, 2, 6, 10, 4, 9}; // C, D, F#, A#, E, A
PROGMEM static const uint8_t AMB_CONS_SEMI[4] = {0, 7, 4, 2};       // Root, 5th, 3rd, 9th/2nd

static MidiGenKind genKind = MidiGenKind::None;
static int         genTrack = 0;
static uint32_t    genStartFrame = 0;
static uint32_t    genEndFrame = 0;
static bool        hasBackupClip = false;
static bool        hasUndoSnapshot = false;
static bool        savedSongDirty = false;

static bool     savedLoopOn = false;
static bool     savedPunchOn = false;
static bool     savedInfoPunchOpen = false;
static uint32_t savedPunchIn = 0;
static uint32_t savedPunchOut = 0;
static bool     auditionLoopApplied = false;

static int      genRow = 0; // 0..3 = param rows, 4 = [SEED] / [REROLL] / [APPLY]
static int      genCol = 0;
static uint16_t genSeed = 0x4A9Fu;

// Generator settings
static uint8_t genArch      = GEN_ARCH_CHORDS;
static uint8_t progStyle    = 1;                  // JAZZY 7/9
static uint8_t progRhythm   = 0;                  // PAD
static uint8_t progFlavor   = CHORD_FLAVOR_TRIAD; // TRIAD
static bool    progBass     = true;               // ON
static uint8_t progInvMode  = PERF_INV_VLEAD;     // V.LEAD
static constexpr int8_t GEN_DEFAULT_OCTAVE = 3; // Scientific Pitch: OCT 3 -> MIDI C3 = 48
static int8_t  genOctave    = GEN_DEFAULT_OCTAVE; // 1..6 (OCT 3)

static uint8_t eucSteps     = 16;
static uint8_t eucPulses    = 8;
static uint8_t eucRotate    = 0;
static uint8_t eucContour   = 0;                  // WALK
static uint8_t eucSpanOct   = 2;                  // 1..3 (2 OCT)
static uint8_t eucGatePct   = 50;                 // 10..100% (50%)

static uint8_t drumFeel     = 1;                  // 4-FLOOR
static uint8_t drumDensity  = 65;
static uint8_t drumSwing    = 0;

static uint8_t ambDensity   = 45;                 // 10..90% (45%)
static uint8_t ambGatePct   = 100;                // 50..180% (100%)
static uint8_t ambVoices    = 3;                  // 2..5 (3)
static uint8_t ambSpanOct   = 2;                  // 1..3 (2 OCT)
static uint8_t ambLength    = 1;                  // 0=SHORT, 1=MED, 2=LONG
static uint8_t ambHarmony   = 1;                  // 0=OPEN 5TH, 1=CONSON, 2=FULL SCL

// Mutate, Humanize & Quantize settings
static uint8_t mutAmountPct   = 25;  // 5..75%
static uint8_t mutTarget      = 0;   // 0=BOTH, 1=PITCH, 2=RHYTHM
static uint8_t humTimingTk    = 12;  // 0..35 ticks
static uint8_t humVelSpan     = 14;  // 0..40
static uint8_t humGatePct     = 10;  // 0..30%
static uint8_t qntGridIdx     = 3;   // 0=1/4, 1=1/8, 2=1/8T, 3=1/16, 4=1/16T, 5=1/32
static uint8_t qntStrengthPct = 100; // 10..100% (step 5%)
static uint8_t qntSwingPct    = 50;  // 50..75% (straight grids only; 50% on triplets)

static char genHdrBuf[12] = "M1:GEN";
static uint64_t prevGenBandKey[GEN_BAND_COUNT] = {};

struct DetRng {
  uint32_t s;
  uint32_t next() {
    uint32_t x = s ? s : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s = x;
    return x;
  }
  int range(int lo, int hi) {
    if (hi <= lo) return lo;
    return lo + (int)(next() % (uint32_t)(hi - lo + 1));
  }
};

FLASHMEM static uint32_t seedToState(uint16_t seed16, uint32_t salt) {
  uint32_t h = ((uint32_t)seed16 | 1u) * 2654435761u ^ salt;
  if (h == 0) h = 0x6D2B79F5u;
  return h;
}

FLASHMEM static void restoreSavedLoopState() {
  if (!auditionLoopApplied) return;
  SongSettings &ps = songSettings();
  ps.loopEnabled = savedLoopOn;
  ps.punchEnabled = savedPunchOn;
  ps.punchInFrame = savedPunchIn;
  ps.punchOutFrame = savedPunchOut;
  storageSyncLoopState();
  setInfoPunchWindowVisible(savedInfoPunchOpen);
  auditionLoopApplied = false;
}

static inline void genEmitNote(uint8_t note, uint32_t t0, uint32_t t1,
                               uint8_t vel, uint32_t maxTick, bool &poolFull,
                               bool preserveLegato = false) {
  midiSeqInsertNoteFast(genTrack, note, t0, t1, vel, maxTick, &poolFull, preserveLegato);
}

FLASHMEM static void runChordProgressionGen(uint32_t startTick, uint32_t endTick, uint32_t maxTick, bool &poolFull) {
  DetRng rng{seedToState(genSeed, 0x11A2B3C4u)};
  const uint32_t totalTicks = endTick - startTick;
  const uint32_t barTicks = songTimeSigBarTicks();
  const uint32_t slotTicks = (totalTicks >= 2u * barTicks) ? barTicks : max(MIDI_PPQN, totalTicks / 2u);
  const int numSlots = max(1, (int)((totalTicks + slotTicks - 1u) / slotTicks));

  const uint8_t root = musicRoot();
  const uint8_t scl  = musicScale();
  const uint8_t hScl = (scl == SCALE_CHROMATIC || scl == SCALE_MAJ_PENT) ? (uint8_t)SCALE_MAJOR
                     : (scl == SCALE_MIN_PENT || scl == SCALE_BLUES || scl == SCALE_HIRAJOSHI) ? (uint8_t)SCALE_NAT_MINOR
                                                                                               : (uint8_t)(scl % MUSIC_NUM_SCALES);
  int tmplIdx = 0;
  if (progStyle == 0) tmplIdx = (rng.next() & 1) ? 0 : 4;
  else if (progStyle == 1) tmplIdx = (rng.next() & 1) ? 1 : 3;
  else if (progStyle == 2) tmplIdx = (rng.next() & 1) ? 2 : 5;
  else if (progStyle == 3) tmplIdx = 6;
  else tmplIdx = rng.range(0, 7);

  VoiceLeadState vlState = {};
  int curDeg = PROG_TEMPLATES[tmplIdx][0];
  int arpIdx = 0;

  for (int s = 0; s < numSlots; s++) {
    uint32_t s0 = startTick + (uint32_t)s * slotTicks;
    if (s0 >= endTick) break;
    uint32_t s1 = min(endTick, s0 + slotTicks);

    bool borr = false;
    bool isTurnaroundV = false;
    if (progStyle == 4) {
      // Markov cadence movement with occasional modal-interchange spice
      if (s == 0) curDeg = PROG_TEMPLATES[tmplIdx][0];
      else if (s == numSlots - 1 && rng.range(0, 99) < 60) {
        curDeg = 4; // V turnaround
        isTurnaroundV = true;
      } else {
        curDeg = (curDeg + PROG_MARKOV_STEPS[rng.range(0, 4)]) % 7;
      }
      borr = (!isTurnaroundV && s > 0 && rng.range(0, 99) < 25);
    } else if (progStyle == 3) {
      // Modal Pendulum: I/i - bVII - bVI - bVII (borrow bVII / bVI whenever scale has leading-tone / nat-6th)
      curDeg = PROG_TEMPLATES[6][s & 3];
      if (hScl != SCALE_WHOLE_TONE) {
        const int r0 = (int)musicScaleDegreeNote(0, 3, root, hScl);
        if (curDeg == 6) {
          borr = (((int)musicScaleDegreeNote(6, 3, root, hScl) - r0) != 10);
        } else if (curDeg == 5) {
          borr = (((int)musicScaleDegreeNote(5, 3, root, hScl) - r0) != 8);
        }
      }
    } else {
      curDeg = PROG_TEMPLATES[tmplIdx][s & 3];
      if (s >= 4 && rng.range(0, 99) < 35) {
        curDeg = (curDeg + 2) % 7;
      }
      if (s == numSlots - 1 && curDeg == 4) {
        isTurnaroundV = true;
      } else {
        borr = (progStyle == 1 && s == numSlots - 1 && rng.range(0, 99) < 30);
      }
    }
    if (isTurnaroundV && hScl != SCALE_WHOLE_TONE) {
      // Authentic cadential dominant V/V7: diatonic in Major/Harm.Min/Mel.Min, borrowed in Nat.Min/Dorian/Phryg/Locrian/Mixo
      const int r4 = (int)musicScaleDegreeNote(4, 3, root, hScl);
      const int i3 = (int)musicScaleDegreeNote(6, 3, root, hScl) - r4;
      borr = (i3 != 4) || (hScl == SCALE_MIXOLYDIAN);
    }

    const bool useVLead = (progInvMode == PERF_INV_VLEAD);
    BuiltChord bc;
    musicBuildDegreeChord(curDeg, genOctave, root, scl, progFlavor, borr,
                          (progStyle == 1 && rng.range(0, 99) < 40),
                          useVLead, &vlState, bc, progInvMode);

    if (progRhythm == 0) {
      // Sustained pad with 96% gate (+ optional bass root)
      uint32_t g1 = max(s0 + 12u, s1 - 12u);
      if (progBass) {
        genEmitNote(bc.bassNote, s0, g1, (uint8_t)rng.range(88, 106), maxTick, poolFull);
      }
      for (int i = 0; i < (int)bc.count; i++) {
        uint32_t strumOff = (uint32_t)(i * rng.range(0, 8));
        uint32_t n0 = min(g1 - 2u, s0 + strumOff);
        genEmitNote(bc.notes[i], n0, g1, (uint8_t)rng.range(80, 102), maxTick, poolFull);
      }
    } else if (progRhythm == 1 || progRhythm == 2) {
      // Quarter-note beat pulse or offbeat skank
      uint32_t step = MIDI_PPQN;
      uint32_t offset = (progRhythm == 2) ? (MIDI_PPQN / 2u) : 0u;
      if (progRhythm == 2 && progBass) {
        genEmitNote(bc.bassNote, s0, min(s1, s0 + MIDI_PPQN - 10u), 102, maxTick, poolFull);
      }
      for (uint32_t t = s0 + offset; t + 20u < s1; t += step) {
        uint32_t dur = (progRhythm == 2) ? (MIDI_PPQN / 3u) : (MIDI_PPQN * 2u / 3u);
        uint32_t tEnd = min(s1, t + dur);
        uint8_t v = (uint8_t)rng.range(78, 105);
        if (progRhythm == 1 && progBass && t == s0) {
          genEmitNote(bc.bassNote, t, tEnd, (uint8_t)min(127, (int)v + 8), maxTick, poolFull);
        }
        for (int i = 0; i < (int)bc.count; i++) {
          genEmitNote(bc.notes[i], t, tEnd, v, maxTick, poolFull);
        }
      }
    } else if (progRhythm == 3) {
      // Tresillo 3-3-2 eighth-note groove (ticks: 0, +720, +1440 per bar, clipped cleanly to barTicks)
      for (uint32_t bBase = s0; bBase < s1; bBase += barTicks) {
        uint32_t bEnd = min(s1, bBase + barTicks);
        for (int h = 0; h < 3; h++) {
          uint32_t t0 = bBase + PROG_TRES_OFFS[h];
          if (t0 + 20u >= bEnd) break;
          uint32_t t1 = min(bEnd, t0 + PROG_TRES_DURS[h]);
          uint8_t v = (uint8_t)((h == 0) ? rng.range(96, 112) : rng.range(80, 98));
          if (h == 0 && progBass) genEmitNote(bc.bassNote, t0, t1, v, maxTick, poolFull);
          for (int i = 0; i < (int)bc.count; i++) {
            genEmitNote(bc.notes[i], t0, t1, v, maxTick, poolFull);
          }
        }
      }
    } else {
      // Synced arpeggio across chord tones (ARP 1/1 .. ARP 1/32)
      const uint8_t arpSlot = (uint8_t)constrain((int)progRhythm - 4, 0, 7);
      const uint32_t arpStep = PROG_ARP_TICKS[arpSlot];
      if (progBass) {
        genEmitNote(bc.bassNote, s0, max(s0 + 10u, s1 - 10u), 94, maxTick, poolFull);
      }
      for (uint32_t t = s0; t + 15u < s1; t += arpStep) {
        uint8_t n = bc.notes[arpIdx % max(1, (int)bc.count)];
        arpIdx = (rng.range(0, 99) < 75) ? (arpIdx + 1) : rng.range(0, max(0, (int)bc.count - 1));
        uint32_t dur = max(20u, (arpStep * 3u) / 4u);
        uint32_t t1 = min(s1, t + dur);
        if (t1 <= t) t1 = t + 1u;
        genEmitNote(n, t, t1, (uint8_t)rng.range(72, 108), maxTick, poolFull);
      }
    }
  }
}

FLASHMEM static void runEuclidMelodyGen(uint32_t startTick, uint32_t endTick, uint32_t maxTick, bool &poolFull) {
  DetRng rng{seedToState(genSeed, 0x22C3D4E5u)};
  const uint32_t step16 = MIDI_PPQN / 4u; // 120 ticks
  const int steps = constrain((int)eucSteps, 4, 32);
  const int pulses = constrain((int)eucPulses, 1, steps);
  const int rot = (int)eucRotate % steps;
  const uint8_t root = musicRoot();
  const uint8_t scl  = musicScale();
  const int sclLen = max(1, (int)musicScaleLength(scl));
  const int maxDeg = sclLen * constrain((int)eucSpanOct, 1, 3);

  // Build a deterministic 8-note motif for Arp / Call-Response contours
  int motif[8];
  int walkDeg = 0;
  for (int i = 0; i < 8; i++) {
    if (i == 0) motif[i] = 0;
    else motif[i] = constrain(motif[i - 1] + rng.range(-2, 3), 0, maxDeg - 1);
  }

  const int barSteps16 = max(4, (int)songTimeSigBarEighths() * 2);
  const int pulseSteps16 = max(2, (int)songTimeSigPulseEighths() * 2);
  int stepIdx = 0;
  int hitIdx  = 0;
  int pendDir = 1;
  for (uint32_t t = startTick; t + 10u < endTick; t += step16, stepIdx++) {
    int eIdx = (stepIdx + rot) % steps;
    bool hit = ((eIdx * pulses) % steps) < pulses;
    if (!hit) continue;

    int deg = 0;
    uint8_t note = 60;
    uint8_t cont = eucContour % 5;
    if (cont == 3) {
      // Octave Acid / Synth Bassline (root, octave, true 5th, true b7th snapped to scale)
      uint8_t baseRoot = musicScaleDegreeNote(0, genOctave, root, scl);
      int r = rng.range(0, 99);
      if ((stepIdx % barSteps16) == 0 || r < 45) note = baseRoot;
      else if (r < 72) note = (uint8_t)constrain((int)baseRoot + 12, 0, 127);
      else if (r < 88) note = musicSnapNoteToScale((int)baseRoot + 7, root, scl);
      else             note = musicSnapNoteToScale((int)baseRoot + 10, root, scl);
    } else {
      if (cont == 0) {
        // Random walk biased back toward tonic on downbeats
        if ((stepIdx % barSteps16) == 0 && rng.range(0, 99) < 70) walkDeg = 0;
        else walkDeg = constrain(walkDeg + rng.range(-2, 2), 0, maxDeg - 1);
        deg = walkDeg;
      } else if (cont == 1) {
        // Pendulum arch
        deg = walkDeg;
        walkDeg += pendDir * rng.range(1, 2);
        if (walkDeg >= maxDeg) { walkDeg = max(0, maxDeg - 2); pendDir = -1; }
        else if (walkDeg < 0)  { walkDeg = min(maxDeg - 1, 1); pendDir = 1; }
      } else if (cont == 2) {
        // Seeded Arp motif
        deg = motif[hitIdx & 7];
      } else {
        // Call & Response (odd bars repeat call motif, even bars answer)
        bool isCall = ((stepIdx / barSteps16) & 1) == 0;
        deg = isCall ? motif[hitIdx & 3] : constrain(motif[4 + (hitIdx & 3)], 0, maxDeg - 1);
      }
      note = musicScaleDegreeNote(deg, genOctave, root, scl);
    }
    hitIdx++;
    // Find distance to next active hit so Legato/Gate feels musical
    uint32_t spanToNext = step16;
    for (int look = 1; look <= 4; look++) {
      int nextE = (stepIdx + look + rot) % steps;
      if (((nextE * pulses) % steps) < pulses) {
        spanToNext = (uint32_t)look * step16;
        break;
      }
    }
    uint32_t baseGate = (eucGatePct > 90) ? (spanToNext - 6u) : ((step16 * (uint32_t)eucGatePct) / 100u);
    uint32_t tEnd = min(endTick, t + max(18u, baseGate));
    bool accent = ((stepIdx % pulseSteps16) == 0);
    uint8_t vel = (uint8_t)constrain(accent ? rng.range(100, 120) : rng.range(72, 98), 10, 127);
    genEmitNote(note, t, tEnd, vel, maxTick, poolFull);
  }
}

FLASHMEM static void runSamplerDrumGen(uint32_t startTick, uint32_t endTick, uint32_t maxTick, bool &poolFull) {
  DetRng rng{seedToState(genSeed, 0x33D4E5F6u)};
  uint8_t kitNotes[16];
  int kitCount = 0;

  // Auto-detect populated WAV keys if routed to a Sampler instrument!
  uint8_t outCh = midiTracks[genTrack].outChannel;
  if (outCh >= 17 && outCh <= MAX_MIDI_OUT_CHAN) {
    int instIdx = (int)outCh - 17;
    if ((InstType)fmSynthPatch(instIdx).type == InstType::Sampler) {
      for (int k = 0; k < SAMPLER_NUM_KEYS && kitCount < 16; k++) {
        if (samplerHasSample(instIdx, k)) {
          kitNotes[kitCount++] = (uint8_t)(SAMPLER_BASE_NOTE + k);
        }
      }
    }
  }
  if (kitCount == 0) {
    int base = constrain((int)genOctave, 1, 5) * 12; // OCT 3 -> 36 (C2, GM Kick & SAMPLER_BASE_NOTE)
    for (int i = 0; i < 6; i++) {
      kitNotes[kitCount++] = (uint8_t)constrain(base + DRUM_DEF_KIT[i], 0, 127);
    }
  }

  const uint8_t kickN  = kitNotes[0];
  const uint8_t snareN = kitNotes[(kitCount > 1) ? 1 : 0];
  const uint8_t hatN   = kitNotes[(kitCount > 2) ? 2 : (kitCount - 1)];
  const uint8_t percN  = kitNotes[(kitCount > 3) ? rng.range(3, kitCount - 1) : (kitCount - 1)];

  const uint32_t step16 = MIDI_PPQN / 4u; // 120 ticks
  const uint32_t swingTicks = (step16 * (uint32_t)constrain((int)drumSwing, 0, 45)) / 100u;
  const int dens = constrain((int)drumDensity, 10, 100);
  const uint8_t feel = drumFeel % 5;

  const int barSteps16 = max(4, (int)songTimeSigBarEighths() * 2);
  const int pulseSteps16 = max(2, (int)songTimeSigPulseEighths() * 2);
  int stepIdx = 0;
  for (uint32_t baseT = startTick; baseT + 20u < endTick; baseT += step16, stepIdx++) {
    int s16 = stepIdx % barSteps16;
    uint32_t t = baseT + ((s16 & 1) ? swingTicks : 0u);
    if (t + 15u >= endTick) break;
    uint32_t tEnd = min(endTick, t + step16 - 12u);

    if (feel == 4) {
      // Random slice/chop trigger (great for melodic sample chops!)
      if (rng.range(0, 99) < dens) {
        uint8_t chop = kitNotes[rng.range(0, kitCount - 1)];
        uint32_t chopEnd = min(endTick, t + step16 * (uint32_t)rng.range(1, 3) - 8u);
        genEmitNote(chop, t, chopEnd, (uint8_t)rng.range(84, 118), maxTick, poolFull);
      }
      continue;
    }

    // Kick lane
    bool kickHit = false;
    if (feel == 1) {
      kickHit = (s16 % pulseSteps16) == 0 || (s16 == barSteps16 - 2 && rng.range(0, 99) < dens / 2);
    } else if (feel == 0) {
      kickHit = (s16 == 0) || (s16 == (barSteps16 * 5) / 8 && rng.range(0, 99) < 80) ||
                ((s16 == barSteps16 - 1 || s16 == (barSteps16 / 2) - 1) && rng.range(0, 99) < dens / 2);
    } else if (feel == 2) {
      kickHit = (s16 == 0) || (s16 == (barSteps16 * 5) / 8) || (s16 == (barSteps16 * 3) / 8 && rng.range(0, 99) < dens / 2);
    } else {
      int kPulses = max(2, (dens * barSteps16) / 256);
      kickHit = (((s16 * kPulses) % barSteps16) < kPulses);
    }
    if (kickHit) {
      genEmitNote(kickN, t, tEnd, (uint8_t)((s16 == 0) ? 116 : rng.range(92, 110)), maxTick, poolFull);
    }

    // Snare / Backbeat lane
    if (kitCount > 1) {
      bool snHit = (barSteps16 == 16) ? (s16 == 4 || s16 == 12)
                 : (barSteps16 >= 12 && (barSteps16 % pulseSteps16) == 0 && (barSteps16 / pulseSteps16) >= 3)
                     ? ((s16 == pulseSteps16) || (s16 == 3 * pulseSteps16))
                     : (s16 == (barSteps16 / 2));
      bool ghost = !snHit && (s16 == barSteps16 - 1 || s16 == (barSteps16 / 2) + 1) && (rng.range(0, 99) < dens / 3);
      if (snHit || ghost) {
        genEmitNote(snareN, t, tEnd, (uint8_t)(ghost ? rng.range(48, 68) : rng.range(102, 118)), maxTick, poolFull);
      }
    }

    // Hi-Hat / Perc lanes
    if (kitCount > 2) {
      bool hatHit = (dens >= 55) ? ((s16 % 2) == 0 || rng.range(0, 99) < (dens - 40))
                                 : ((s16 % 4) == 2 || rng.range(0, 99) < dens / 2);
      if (hatHit) {
        genEmitNote(hatN, t, min(endTick, t + step16 / 2u),
                    (uint8_t)((s16 & 1) ? rng.range(58, 78) : rng.range(82, 102)), maxTick, poolFull);
      }
    }
    if (kitCount > 3 && !kickHit && rng.range(0, 99) < dens / 5) {
      genEmitNote(percN, t, tEnd, (uint8_t)rng.range(68, 96), maxTick, poolFull);
    }
  }
}

FLASHMEM static void runAmbientCloudGen(uint32_t startTick, uint32_t endTick, uint32_t maxTick, bool &poolFull) {
  DetRng rng{seedToState(genSeed, 0x44E5F607u)};
  const uint8_t root = musicRoot();
  const uint8_t scl  = musicScale();
  const int sclLen = max(1, (int)musicScaleLength(scl));
  const int spanOct = constrain((int)ambSpanOct, 1, 3);
  const int spanDeg = sclLen * spanOct;
  const uint32_t step8 = MIDI_PPQN / 2u; // 240 ticks
  const int maxPoly = constrain((int)ambVoices, 2, 5);
  const uint8_t lenMode  = ambLength % 3;
  const uint8_t harmMode = ambHarmony % 3;
  const int minBeats = (lenMode == 0) ? 1 : ((lenMode == 2) ? 4 : 2);
  const int maxBeats = (lenMode == 0) ? 3 : ((lenMode == 2) ? 10 : 6);

  // Track active end-ticks for polyphony cap & dissonance avoidance
  uint32_t voiceEnd[5] = {};
  uint8_t  voiceNote[5] = {};

  for (uint32_t t = startTick; t + step8 / 2u < endTick; t += step8) {
    if (rng.range(0, 99) >= (int)ambDensity) continue;

    int freeSlot = -1;
    for (int v = 0; v < maxPoly; v++) {
      if (t >= voiceEnd[v]) {
        freeSlot = v;
        break;
      }
    }
    if (freeSlot < 0) continue;

    uint8_t cand = 60;
    if (harmMode == 0) {
      // OPEN 5TH: spacious roots, fifths, and octaves across spanOct
      int octOff = rng.range(0, spanOct - 1);
      int fifthSemi = (rng.range(0, 99) < 45) ? 7 : 0;
      uint8_t baseRoot = musicScaleDegreeNote(0, genOctave + octOff, root, scl);
      cand = musicSnapNoteToScale((uint8_t)constrain((int)baseRoot + fifthSemi, 0, 127), root, scl);
    } else if (harmMode == 1) {
      // CONSON: favor root, 5th, 3rd, 9th and avoid minor-2nd clashes across any scale length
      if (rng.range(0, 99) < 45) {
        int octOff = rng.range(0, spanOct - 1);
        uint8_t baseRoot = musicScaleDegreeNote(0, genOctave + octOff, root, scl);
        cand = musicSnapNoteToScale((int)baseRoot + (int)AMB_CONS_SEMI[rng.range(0, 3)], root, scl);
      } else {
        int deg = rng.range(0, spanDeg - 1);
        cand = musicScaleDegreeNote(deg, genOctave, root, scl);
      }
      bool clash = false;
      for (int v = 0; v < maxPoly; v++) {
        if (t < voiceEnd[v]) {
          int diff = abs((int)cand - (int)voiceNote[v]) % 12;
          if (diff == 1 || diff == 11) { clash = true; break; }
        }
      }
      if (clash) cand = musicScaleDegreeNote(0, genOctave, root, scl);
    } else {
      // FULL SCL: uniform modal color across the full scale & octave span
      int deg = rng.range(0, spanDeg - 1);
      cand = musicScaleDegreeNote(deg, genOctave, root, scl);
    }

    uint32_t jitter = (uint32_t)rng.range(0, 45);
    uint32_t n0 = min(endTick - 10u, t + jitter);
    uint32_t durBeats = (uint32_t)rng.range(minBeats, maxBeats) * MIDI_PPQN;
    uint32_t scaledDur = (durBeats * (uint32_t)ambGatePct) / 100u;
    uint32_t n1 = min(endTick, n0 + max(MIDI_PPQN / 2u, scaledDur));

    voiceNote[freeSlot] = cand;
    voiceEnd[freeSlot] = n1;
    genEmitNote(cand, n0, n1, (uint8_t)rng.range(60, 96), maxTick, poolFull);
  }
}

// Rebuilds Mutate or Humanize output directly from the RAM1-staged /Capstan/_CLIPMID.TMP baseline
FLASHMEM static void runTransformFromBaseline(uint32_t startTick, uint32_t endTick, uint32_t maxTick, bool &poolFull) {
  DetRng rng{seedToState(genSeed, (genKind == MidiGenKind::Mutate) ? 0x55AA1234u : 0x77CC5678u)};
  const uint32_t regionTicks = endTick - startTick;
  midiSeqClearRegionNotesLive(genTrack, startTick, endTick, bpm);

  FsFile clipFile = SD.sdfs.open(MIDI_CLIP_FILE_PATH, O_RDONLY);
  if (!clipFile.isOpen()) return;

  // Stream _CLIPMID.TMP in RAM1 batches, pairing Note-On and Note-Off per pitch
  static constexpr uint32_t BATCH_N = 32;
  MidiEvent batch[BATCH_N];
  uint32_t totalEvents = (uint32_t)(clipFile.fileSize() / sizeof(MidiEvent));
  uint32_t offset = 0;

  bool     openFlag[128] = {};
  uint32_t openTick[128] = {};
  uint8_t  openVel[128]  = {};

  const uint8_t root = musicRoot();
  const uint8_t scl  = musicScale();

  auto emitTransformedNote = [&](uint8_t origNote, uint32_t relT0, uint32_t relT1, uint8_t origVel) FLASHMEM {
    uint32_t dur = max(1u, (relT1 > relT0) ? (relT1 - relT0) : 60u);
    int64_t newRel0 = (int64_t)relT0;
    int64_t newDur  = (int64_t)dur;
    int     newNote = (int)origNote;
    int     newVel  = (int)origVel;

    if (genKind == MidiGenKind::Mutate) {
      const bool doPitch = (mutTarget != 2);
      const bool doRhy   = (mutTarget != 1);
      if (doPitch && rng.range(0, 99) < (int)mutAmountPct) {
        int stepSemi = rng.range(-4, 4);
        if (stepSemi == 0) stepSemi = (rng.next() & 1) ? 2 : -2;
        newNote = (int)musicSnapNoteToScale(constrain(newNote + stepSemi, 12, 115), root, scl);
        newVel = constrain(newVel + rng.range(-10, 10), 15, 127);
      } else if (doPitch && scl != SCALE_CHROMATIC && rng.range(0, 99) < (int)mutAmountPct / 2) {
        newNote = (int)musicSnapNoteToScale(newNote, root, scl);
      }
      if (doRhy && rng.range(0, 99) < ((int)mutAmountPct * 2) / 3) {
        int subShift = rng.range(-1, 1) * (int)(MIDI_PPQN / 4u); // +/- 1/16th
        newRel0 = constrain(newRel0 + subShift, (int64_t)0, (int64_t)regionTicks - 10LL);
      }
    } else if (genKind == MidiGenKind::Quantize) {
      const uint32_t gridTicks = (uint32_t)QNT_GRID_TICKS[qntGridIdx % QNT_GRID_COUNT];
      const bool isTriplet = ((gridTicks % 3u) != 0u); // 160 (1/8T) and 80 (1/16T)
      const uint32_t firstGrid = ((startTick + gridTicks - 1u) / gridTicks) * gridTicks;
      const uint32_t lastGrid  = ((endTick - 1u) / gridTicks) * gridTicks;
      const bool hasRegionGrid = (firstGrid <= lastGrid);

      const uint32_t absT0 = startTick + relT0;
      uint64_t gridIdx = ((uint64_t)absT0 + (uint64_t)(gridTicks / 2u)) / (uint64_t)gridTicks;
      uint64_t targetTick = gridIdx * (uint64_t)gridTicks;
      if (hasRegionGrid) {
        if (targetTick < (uint64_t)firstGrid) {
          targetTick = firstGrid;
          gridIdx = targetTick / (uint64_t)gridTicks;
        } else if (targetTick > (uint64_t)lastGrid) {
          targetTick = lastGrid;
          gridIdx = targetTick / (uint64_t)gridTicks;
        }
      }
      if (!isTriplet && qntSwingPct > 50u && (gridIdx & 1ULL) != 0ULL) {
        uint64_t swingOff = ((uint64_t)(qntSwingPct - 50u) * 2ULL * (uint64_t)gridTicks + 50ULL) / 100ULL;
        targetTick += swingOff;
      }
      int64_t diff = (int64_t)targetTick - (int64_t)absT0;
      int64_t blended = (int64_t)absT0 + (diff * (int64_t)qntStrengthPct + ((diff >= 0) ? 50LL : -50LL)) / 100LL;
      int64_t maxAbsStart = (endTick > startTick + 2u) ? (int64_t)(endTick - 2u) : (int64_t)startTick;
      int64_t clampedAbs = constrain(blended, (int64_t)startTick, maxAbsStart);
      newRel0 = clampedAbs - (int64_t)startTick;
    } else {
      // MidiGenKind::Humanize
      if (humTimingTk > 0) {
        // Triangular distribution (sum of 2 uniform draws) for natural human groove
        int halfT = (int)humTimingTk;
        int dt = (rng.range(-halfT, halfT) + rng.range(-halfT, halfT)) / 2;
        newRel0 = constrain(newRel0 + dt, (int64_t)0, (int64_t)max(1u, regionTicks) - 2LL);
      }
      if (humVelSpan > 0) {
        int dv = (rng.range(-(int)humVelSpan, (int)humVelSpan) +
                  rng.range(-(int)humVelSpan, (int)humVelSpan)) / 2;
        newVel = constrain(newVel + dv, 10, 127);
      }
      if (humGatePct > 0) {
        int dgPct = rng.range(-(int)humGatePct, (int)humGatePct);
        newDur = max((int64_t)10, (newDur * (100LL + dgPct)) / 100LL);
      }
    }

    uint32_t abs0 = startTick + (uint32_t)newRel0;
    uint32_t abs1 = min(endTick, abs0 + (uint32_t)max((int64_t)1, newDur));
    if (abs1 <= abs0) abs1 = abs0 + 1u;
    genEmitNote((uint8_t)constrain(newNote, 0, 127),
                abs0, abs1, (uint8_t)constrain(newVel, 1, 127), maxTick, poolFull, true);
  };

  while (offset < totalEvents) {
    uint32_t chunkCount = min(BATCH_N, totalEvents - offset);
    int rd = clipFile.read(batch, chunkCount * sizeof(MidiEvent));
    if (rd <= 0) break;
    uint32_t got = (uint32_t)rd / sizeof(MidiEvent);
    for (uint32_t i = 0; i < got; i++) {
      const MidiEvent &e = batch[i];
      uint8_t hi = e.status & 0xF0;
      uint8_t n  = e.data1 & 0x7F;
      bool isOn  = (hi == 0x90 && e.data2 > 0);
      bool isOff = (hi == 0x80 || (hi == 0x90 && e.data2 == 0));
      if (isOn) {
        if (openFlag[n]) {
          emitTransformedNote(n, openTick[n], e.tick, openVel[n]);
        }
        openFlag[n] = true;
        openTick[n] = e.tick;
        openVel[n]  = e.data2 & 0x7F;
      } else if (isOff && openFlag[n]) {
        openFlag[n] = false;
        emitTransformedNote(n, openTick[n], e.tick, openVel[n]);
      }
    }
    offset += got;
    keepStreaming();
  }
  for (int n = 0; n < 128; n++) {
    if (openFlag[n]) {
      emitTransformedNote((uint8_t)n, openTick[n], regionTicks, openVel[n]);
    }
  }
  clipFile.close();
}

FLASHMEM static void regenerateCurrentModalRegion() {
  if (genKind == MidiGenKind::None || genEndFrame <= genStartFrame) return;
  uint32_t startTick = framesToMidiTicks(genStartFrame, bpm);
  uint32_t endTick   = max(startTick + 60u, framesToMidiTicks(genEndFrame, bpm));
  uint32_t maxTick   = framesToMidiTicks(MAX_REC_FRAMES, bpm);
  if (endTick > maxTick) endTick = maxTick;
  if (startTick >= endTick) return;

  bool poolFull = false;
  if (genKind == MidiGenKind::Generate) {
    midiSeqClearRegionNotesLive(genTrack, startTick, endTick, bpm);
    switch (genArch % GEN_ARCH_COUNT) {
      case GEN_ARCH_CHORDS:  runChordProgressionGen(startTick, endTick, maxTick, poolFull); break;
      case GEN_ARCH_EUCLID:  runEuclidMelodyGen(startTick, endTick, maxTick, poolFull); break;
      case GEN_ARCH_SAMPLER: runSamplerDrumGen(startTick, endTick, maxTick, poolFull); break;
      case GEN_ARCH_AMBIENT: runAmbientCloudGen(startTick, endTick, maxTick, poolFull); break;
    }
  } else {
    runTransformFromBaseline(startTick, endTick, maxTick, poolFull);
  }
  midiSeqFinalizeBatchEdit(genTrack, bpm);
  if (poolFull) {
    uiShowToast("MIDI POOL FULL");
  }
  invalidateMidiGenModalCache();
  uiForceRedraw();
}

FLASHMEM bool isMidiGenModalOpen() {
  return genKind != MidiGenKind::None;
}

FLASHMEM MidiGenKind midiGenModalKind() {
  return genKind;
}

FLASHMEM const char *midiGenHeaderTitle() {
  const char *tag = (genKind == MidiGenKind::Generate) ? "GEN"
                  : (genKind == MidiGenKind::Mutate)   ? "MUT"
                  : (genKind == MidiGenKind::Quantize) ? "QNT"
                                                       : "HUM";
  snprintf(genHdrBuf, sizeof(genHdrBuf), "M%d:%s", constrain(genTrack + 1, 1, 8), tag);
  return genHdrBuf;
}

FLASHMEM void invalidateMidiGenModalCache() {
  memset(prevGenBandKey, 0, sizeof(prevGenBandKey));
}

FLASHMEM static int rowColCountForCurrentModal(int row) {
  if (row == 4) {
    return (genKind == MidiGenKind::Quantize) ? 2 : 3; // Quantize: [RESET][APPLY]; others: [SEED][REROLL][APPLY]
  }
  if (genKind == MidiGenKind::Generate) {
    if (row == 0) return 1; // [ TYPE ]
    if (genArch == GEN_ARCH_CHORDS)  return (row == 1) ? 3 : ((row == 2) ? 3 : 2);
    if (genArch == GEN_ARCH_EUCLID)  return 3;
    if (genArch == GEN_ARCH_SAMPLER) return 3;
    return 3; // GEN_ARCH_AMBIENT
  }
  if (genKind == MidiGenKind::Mutate) {
    return (row <= 1) ? 2 : 1;
  }
  // Humanize & Quantize
  return (row == 0) ? 3 : 1;
}

FLASHMEM static int activeParamRowCount() {
  if (genKind == MidiGenKind::Generate) {
    return (genArch == GEN_ARCH_SAMPLER) ? 2 : 4;
  }
  if (genKind == MidiGenKind::Mutate) return 2;
  return 1; // Humanize & Quantize
}

FLASHMEM void openMidiGenModal(MidiGenKind kind, int track, uint32_t startFrame, uint32_t endFrame) {
  if (kind == MidiGenKind::None || startFrame >= endFrame) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }

  genKind = kind;
  genTrack = constrain(track, 0, NUM_MIDI_TRACKS - 1);
  genStartFrame = startFrame;
  genEndFrame = endFrame;

  const SongSettings &ps = songSettings();
  savedLoopOn = ps.loopEnabled;
  savedPunchOn = ps.punchEnabled;
  savedInfoPunchOpen = isInfoPunchWindowVisible();
  savedPunchIn = ps.punchInFrame;
  savedPunchOut = ps.punchOutFrame;
  auditionLoopApplied = false;
  savedSongDirty = songHasUnsavedChanges();

  hasUndoSnapshot = midiSeqSaveTrackUndoSnapshot(genTrack);
  hasBackupClip = (kind != MidiGenKind::Generate || !hasUndoSnapshot)
                      ? midiSeqCopyRegionToClip(genTrack, genStartFrame, genEndFrame, bpm)
                      : false;
  // Auto-select Sampler/Drum archetype if track points to a Sampler slot (and revert if not)
  if (kind == MidiGenKind::Generate) {
    uint8_t outCh = midiTracks[genTrack].outChannel;
    bool isSmp = (outCh >= 17 && outCh <= MAX_MIDI_OUT_CHAN &&
                  (InstType)fmSynthPatch((int)outCh - 17).type == InstType::Sampler);
    if (isSmp) {
      genArch = GEN_ARCH_SAMPLER;
    } else if (genArch == GEN_ARCH_SAMPLER) {
      genArch = GEN_ARCH_CHORDS;
    }
  }

  if (kind == MidiGenKind::Quantize) {
    genRow = 0; // Start on GRID so user can adjust GRID/STRENGTH/SWING or press PLAY to audition
    genCol = 0;
  } else {
    genRow = 4; // Start cursor on [ REROLL ] so pressing EDIT immediately auditions fresh seeds!
    genCol = 1;
    genSeed = (uint16_t)((genSeed * 25173u + 13849u + (uint16_t)millis()) & 0xFFFFu);
  }
  regenerateCurrentModalRegion();
}

FLASHMEM void midiGenToggleLoopAudition() {
  if (!isMidiGenModalOpen()) return;
  if (transport.mode == TransportMode::Stopped) {
    SongSettings &ps = songSettings();
    ps.punchInFrame = min(genStartFrame, (uint32_t)MAX_REC_FRAMES - 1u);
    ps.punchOutFrame = constrain(max(ps.punchInFrame + 1u, genEndFrame), 1u, (uint32_t)MAX_REC_FRAMES);
    ps.loopEnabled = true;
    storageSyncLoopState();
    auditionLoopApplied = true;
    appSeekTape(ps.punchInFrame);
    appStartTransport(false);
  } else {
    appStopTransport();
    restoreSavedLoopState();
    appSeekTape(genStartFrame);
  }
  invalidateMidiGenModalCache();
  uiForceRedraw();
}

FLASHMEM void cancelMidiGenModal() {
  if (!isMidiGenModalOpen()) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  restoreSavedLoopState();
  if (hasUndoSnapshot) {
    midiSeqRestoreTrackUndoSnapshot(genTrack, bpm);
  } else if (hasBackupClip && genEndFrame > genStartFrame) {
    midiSeqRestoreClipLive(genTrack, genStartFrame, genEndFrame - genStartFrame, bpm);
  }
  if (!savedSongDirty) {
    setSongDirtyState(false);
  }
  storageRemoveClipboardFiles();
  hasUndoSnapshot = false;
  hasBackupClip = false;
  savedSongDirty = false;
  genKind = MidiGenKind::None;
  appSeekTape(genStartFrame);
  trackEditOpenActionMenu();
}

FLASHMEM void applyMidiGenModal() {
  if (!isMidiGenModalOpen()) return;
  MidiGenKind committed = genKind;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  restoreSavedLoopState();
  storageRemoveClipboardFiles();
  hasUndoSnapshot = false;
  hasBackupClip = false;
  savedSongDirty = false;
  genKind = MidiGenKind::None;
  appSeekTape(genStartFrame);
  trackEditCancel();
  uiShowToast((committed == MidiGenKind::Generate) ? "GENERATED MIDI"
            : (committed == MidiGenKind::Mutate)   ? "MUTATED MIDI"
            : (committed == MidiGenKind::Quantize) ? "QUANTIZED MIDI"
                                                   : "HUMANIZED MIDI");
  uiForceRedraw();
}

FLASHMEM void resetMidiGenModal(bool restorePreview) {
  if (!isMidiGenModalOpen()) return;
  if (restorePreview) {
    if (transport.mode != TransportMode::Stopped) {
      appStopTransport();
    }
    restoreSavedLoopState();
    if (hasUndoSnapshot) {
      midiSeqRestoreTrackUndoSnapshot(genTrack, bpm);
    } else if (hasBackupClip && genEndFrame > genStartFrame) {
      midiSeqRestoreClipLive(genTrack, genStartFrame, genEndFrame - genStartFrame, bpm);
    }
    if (!savedSongDirty) {
      setSongDirtyState(false);
    }
  } else {
    auditionLoopApplied = false;
  }
  storageRemoveClipboardFiles();
  hasUndoSnapshot = false;
  hasBackupClip = false;
  savedSongDirty = false;
  genKind = MidiGenKind::None;
  invalidateMidiGenModalCache();
}

FLASHMEM void midiGenModalDir(uint8_t dir) {
  if (!isMidiGenModalOpen()) return;
  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  int dy = ((dir & BTN_DOWN) ? 1 : 0) - ((dir & BTN_UP) ? 1 : 0);

  const int pRows = activeParamRowCount();
  if (dy != 0) {
    int visIdx = (genRow == 4) ? pRows : constrain(genRow, 0, pRows - 1);
    int totalVis = pRows + 1;
    visIdx = constrain(visIdx + dy, 0, totalVis - 1);
    genRow = (visIdx == pRows) ? 4 : visIdx;
    int cols = rowColCountForCurrentModal(genRow);
    genCol = constrain(genCol, 0, cols - 1);
  }
  if (dx != 0) {
    int cols = rowColCountForCurrentModal(genRow);
    genCol = constrain(genCol + dx, 0, cols - 1);
  }
  uiForceRedraw();
}

FLASHMEM void midiGenModalAdjust(int dx, int dy, int delta) {
  if (!isMidiGenModalOpen() || delta == 0) return;
  int step = (dx != 0) ? dx : (dy * 5);

  if (genRow == 4) {
    if (genKind != MidiGenKind::Quantize && genCol == 0) {
      int seedStep = (dx != 0) ? dx : (dy * 16);
      genSeed = (uint16_t)((int)genSeed + seedStep);
      regenerateCurrentModalRegion();
    }
    return;
  }

  if (genKind == MidiGenKind::Generate) {
    if (genRow == 0) {
      genArch = (uint8_t)(((int)genArch + delta + GEN_ARCH_COUNT) % GEN_ARCH_COUNT);
      genCol = constrain(genCol, 0, rowColCountForCurrentModal(genRow) - 1);
    } else if (genArch == GEN_ARCH_CHORDS) {
      if (genRow == 1) {
        if (genCol == 0) progStyle = (uint8_t)(((int)progStyle + delta + 5) % 5);
        else if (genCol == 1) progRhythm = (uint8_t)(((int)progRhythm + delta + PROG_RHY_COUNT) % PROG_RHY_COUNT);
        else progFlavor = (uint8_t)(((int)progFlavor + delta + CHORD_FLAVOR_COUNT) % CHORD_FLAVOR_COUNT);
      } else if (genRow == 2) {
        if (genCol == 0) musicStepRoot(delta);
        else if (genCol == 1) musicStepScale(delta);
        else genOctave = (int8_t)constrain((int)genOctave + delta, 1, 6);
      } else {
        if (genCol == 0) progBass = !progBass;
        else progInvMode = (uint8_t)(((int)progInvMode + delta + PERF_INV_COUNT) % PERF_INV_COUNT);
      }
    } else if (genArch == GEN_ARCH_EUCLID) {
      if (genRow == 1) {
        if (genCol == 0) {
          eucSteps = (uint8_t)constrain((int)eucSteps + delta, 4, 32);
          if (eucPulses > eucSteps) eucPulses = eucSteps;
          if (eucRotate >= eucSteps) eucRotate = (uint8_t)(eucSteps - 1);
        } else if (genCol == 1) {
          eucPulses = (uint8_t)constrain((int)eucPulses + delta, 1, (int)eucSteps);
        } else {
          eucRotate = (uint8_t)(((int)eucRotate + delta + (int)eucSteps) % (int)eucSteps);
        }
      } else if (genRow == 2) {
        if (genCol == 0) eucContour = (uint8_t)(((int)eucContour + delta + 5) % 5);
        else if (genCol == 1) eucSpanOct = (uint8_t)constrain((int)eucSpanOct + delta, 1, 3);
        else eucGatePct = (uint8_t)constrain((int)eucGatePct + step * 5, 10, 100);
      } else {
        if (genCol == 0) musicStepRoot(delta);
        else if (genCol == 1) musicStepScale(delta);
        else genOctave = (int8_t)constrain((int)genOctave + delta, 1, 6);
      }
    } else if (genArch == GEN_ARCH_SAMPLER) {
      if (genCol == 0) {
        drumFeel = (uint8_t)(((int)drumFeel + delta + 5) % 5);
      } else if (genCol == 1) {
        int dStep = (dx != 0) ? (dx * 5) : (dy * 10);
        drumDensity = (uint8_t)constrain((int)drumDensity + dStep, 10, 100);
      } else {
        drumSwing = (uint8_t)constrain((int)drumSwing + step, 0, 45);
      }
    } else {
      // GEN_ARCH_AMBIENT
      if (genRow == 1) {
        if (genCol == 0) ambDensity = (uint8_t)constrain((int)ambDensity + step * 5, 10, 90);
        else if (genCol == 1) ambGatePct = (uint8_t)constrain((int)ambGatePct + step * 5, 50, 180);
        else ambVoices = (uint8_t)constrain((int)ambVoices + delta, 2, 5);
      } else if (genRow == 2) {
        if (genCol == 0) musicStepRoot(delta);
        else if (genCol == 1) musicStepScale(delta);
        else genOctave = (int8_t)constrain((int)genOctave + delta, 1, 6);
      } else {
        if (genCol == 0) ambSpanOct = (uint8_t)constrain((int)ambSpanOct + delta, 1, 3);
        else if (genCol == 1) ambLength = (uint8_t)constrain((int)ambLength + delta, 0, 2);
        else ambHarmony = (uint8_t)(((int)ambHarmony + delta + 3) % 3);
      }
    }
  } else if (genKind == MidiGenKind::Mutate) {
    if (genRow == 0) {
      if (genCol == 0) mutAmountPct = (uint8_t)constrain((int)mutAmountPct + step * 5, 5, 75);
      else mutTarget = (uint8_t)(((int)mutTarget + delta + 3) % 3);
    } else {
      if (genCol == 0) musicStepRoot(delta);
      else musicStepScale(delta);
    }
  } else if (genKind == MidiGenKind::Quantize) {
    if (genCol == 0) {
      qntGridIdx = (uint8_t)(((int)qntGridIdx + delta + QNT_GRID_COUNT) % QNT_GRID_COUNT);
    } else if (genCol == 1) {
      qntStrengthPct = (uint8_t)constrain((int)qntStrengthPct + step * 5, 10, 100);
    } else {
      const uint32_t gTk = (uint32_t)QNT_GRID_TICKS[qntGridIdx % QNT_GRID_COUNT];
      if ((gTk % 3u) == 0u) {
        qntSwingPct = (uint8_t)constrain((int)qntSwingPct + step, 50, 75);
      }
    }
  } else {
    // Humanize
    if (genCol == 0) humTimingTk = (uint8_t)constrain((int)humTimingTk + step, 0, 35);
    else if (genCol == 1) humVelSpan = (uint8_t)constrain((int)humVelSpan + step, 0, 40);
    else humGatePct = (uint8_t)constrain((int)humGatePct + step * 2, 0, 30);
  }

  regenerateCurrentModalRegion();
}

FLASHMEM void midiGenModalEditTap() {
  if (!isMidiGenModalOpen()) return;
  if (genRow == 4) {
    if (genKind == MidiGenKind::Quantize) {
      if (genCol == 0) {
        qntGridIdx = 3;
        qntStrengthPct = 100;
        qntSwingPct = 50;
        regenerateCurrentModalRegion();
      } else if (genCol == 1) {
        applyMidiGenModal();
      }
    } else {
      if (genCol == 1) {
        genSeed = (uint16_t)(genSeed * 25173u + 13849u + 1u);
        regenerateCurrentModalRegion();
      } else if (genCol == 2) {
        applyMidiGenModal();
      }
    }
  }
}

FLASHMEM void midiGenModalResetParam() {
  if (!isMidiGenModalOpen()) return;
  if (genRow == 4) {
    if (genKind == MidiGenKind::Quantize) {
      if (genCol == 0) {
        qntGridIdx = 3;
        qntStrengthPct = 100;
        qntSwingPct = 50;
        regenerateCurrentModalRegion();
      }
    } else if (genCol == 0) {
      genSeed = 0x4A9Fu;
      regenerateCurrentModalRegion();
    }
    return;
  }
  if (genKind == MidiGenKind::Quantize) {
    if (genCol == 0) qntGridIdx = 3;
    else if (genCol == 1) qntStrengthPct = 100;
    else qntSwingPct = 50;
  } else if (genKind == MidiGenKind::Mutate) {
    if (genRow == 0) {
      if (genCol == 0) mutAmountPct = 25;
      else mutTarget = 0;
    } else {
      if (genCol == 0) musicSetRoot(0);
      else musicSetScale(SCALE_MAJOR);
    }
  } else if (genKind == MidiGenKind::Humanize) {
    if (genCol == 0) humTimingTk = 12;
    else if (genCol == 1) humVelSpan = 14;
    else humGatePct = 10;
  } else {
    // MidiGenKind::Generate (per-cell reset)
    if (genRow == 0) {
      genArch = GEN_ARCH_CHORDS;
    } else if (genArch == GEN_ARCH_CHORDS) {
      if (genRow == 1) {
        if (genCol == 0) progStyle = 1;
        else if (genCol == 1) progRhythm = 0;
        else progFlavor = CHORD_FLAVOR_TRIAD;
      } else if (genRow == 2) {
        if (genCol == 0) musicSetRoot(0);
        else if (genCol == 1) musicSetScale(SCALE_MAJOR);
        else genOctave = GEN_DEFAULT_OCTAVE;
      } else {
        if (genCol == 0) progBass = true;
        else progInvMode = PERF_INV_VLEAD;
      }
    } else if (genArch == GEN_ARCH_EUCLID) {
      if (genRow == 1) {
        if (genCol == 0) {
          eucSteps = 16;
          if (eucPulses > eucSteps) eucPulses = eucSteps;
          if (eucRotate >= eucSteps) eucRotate = 0;
        } else if (genCol == 1) {
          eucPulses = min((uint8_t)8, eucSteps);
        } else {
          eucRotate = 0;
        }
      } else if (genRow == 2) {
        if (genCol == 0) eucContour = 0;
        else if (genCol == 1) eucSpanOct = 2;
        else eucGatePct = 50;
      } else {
        if (genCol == 0) musicSetRoot(0);
        else if (genCol == 1) musicSetScale(SCALE_MAJOR);
        else genOctave = GEN_DEFAULT_OCTAVE;
      }
    } else if (genArch == GEN_ARCH_SAMPLER) {
      if (genCol == 0) drumFeel = 1;
      else if (genCol == 1) drumDensity = 65;
      else drumSwing = 0;
    } else {
      // GEN_ARCH_AMBIENT
      if (genRow == 1) {
        if (genCol == 0) ambDensity = 45;
        else if (genCol == 1) ambGatePct = 100;
        else ambVoices = 3;
      } else if (genRow == 2) {
        if (genCol == 0) musicSetRoot(0);
        else if (genCol == 1) musicSetScale(SCALE_MAJOR);
        else genOctave = GEN_DEFAULT_OCTAVE;
      } else {
        if (genCol == 0) ambSpanOct = 2;
        else if (genCol == 1) ambLength = 1;
        else ambHarmony = 1;
      }
    }
  }
  regenerateCurrentModalRegion();
}

FLASHMEM static void formatGenCell(int row, int col, const char *&outLbl, char *outVal, size_t valSz) {
  outLbl = "";
  outVal[0] = '\0';

  if (genKind == MidiGenKind::Generate) {
    if (row == 0) {
      outLbl = "TYPE";
      snprintf(outVal, valSz, "%s", ARCH_NAMES[genArch % GEN_ARCH_COUNT]);
      return;
    }
    if (genArch == GEN_ARCH_CHORDS) {
      if (row == 1) {
        if (col == 0)      { outLbl = "STYLE";   snprintf(outVal, valSz, "%s", PROG_STYLE_NAMES[progStyle % 5]); }
        else if (col == 1) { outLbl = "RHYTHM";  snprintf(outVal, valSz, "%s", PROG_RHY_NAMES[progRhythm % PROG_RHY_COUNT]); }
        else               { outLbl = "VOICING"; snprintf(outVal, valSz, "%s", musicChordFlavorName(progFlavor)); }
      } else if (row == 2) {
        const uint8_t curR = musicRoot(), curS = musicScale();
        if (col == 0)      { outLbl = "ROOT";   snprintf(outVal, valSz, "%s", musicKeyNoteName(curR, curR, curS)); }
        else if (col == 1) { outLbl = "SCALE";  snprintf(outVal, valSz, "%s", musicScaleShortName(curS)); }
        else               { outLbl = "OCTAVE"; snprintf(outVal, valSz, "OCT %d", (int)genOctave); }
      } else {
        if (col == 0)      { outLbl = "BASS";   snprintf(outVal, valSz, "%s", progBass ? "ON" : "OFF"); }
        else               { outLbl = "INVERT"; snprintf(outVal, valSz, "%s", musicPerfInvName(progInvMode)); }
      }
      return;
    }
    if (genArch == GEN_ARCH_EUCLID) {
      if (row == 1) {
        if (col == 0)      { outLbl = "STEPS";  snprintf(outVal, valSz, "%u", (unsigned)eucSteps); }
        else if (col == 1) { outLbl = "PULSES"; snprintf(outVal, valSz, "%u", (unsigned)eucPulses); }
        else               { outLbl = "ROTATE"; snprintf(outVal, valSz, "%u", (unsigned)eucRotate); }
      } else if (row == 2) {
        if (col == 0)      { outLbl = "CONTOUR";snprintf(outVal, valSz, "%s", EUCLID_CONT_NAMES[eucContour % 5]); }
        else if (col == 1) { outLbl = "SPAN";   snprintf(outVal, valSz, "%u OCT", (unsigned)eucSpanOct); }
        else               { outLbl = "GATE";   snprintf(outVal, valSz, "%u%%", (unsigned)eucGatePct); }
      } else {
        const uint8_t curR = musicRoot(), curS = musicScale();
        if (col == 0)      { outLbl = "ROOT";   snprintf(outVal, valSz, "%s", musicKeyNoteName(curR, curR, curS)); }
        else if (col == 1) { outLbl = "SCALE";  snprintf(outVal, valSz, "%s", musicScaleShortName(curS)); }
        else               { outLbl = "OCTAVE"; snprintf(outVal, valSz, "OCT %d", (int)genOctave); }
      }
      return;
    }
    if (genArch == GEN_ARCH_SAMPLER) {
      if (col == 0)      { outLbl = "FEEL";    snprintf(outVal, valSz, "%s", DRUM_FEEL_NAMES[drumFeel % 5]); }
      else if (col == 1) { outLbl = "DENSITY"; snprintf(outVal, valSz, "%u%%", (unsigned)drumDensity); }
      else               { outLbl = "SWING";   snprintf(outVal, valSz, "%u%%", (unsigned)drumSwing); }
      return;
    }
    // GEN_ARCH_AMBIENT
    if (row == 1) {
      if (col == 0)      { outLbl = "DENSITY"; snprintf(outVal, valSz, "%u%%", (unsigned)ambDensity); }
      else if (col == 1) { outLbl = "GATE";    snprintf(outVal, valSz, "%u%%", (unsigned)ambGatePct); }
      else               { outLbl = "VOICES";  snprintf(outVal, valSz, "%u", (unsigned)ambVoices); }
    } else if (row == 2) {
      const uint8_t curR = musicRoot(), curS = musicScale();
      if (col == 0)      { outLbl = "ROOT";   snprintf(outVal, valSz, "%s", musicKeyNoteName(curR, curR, curS)); }
      else if (col == 1) { outLbl = "SCALE";  snprintf(outVal, valSz, "%s", musicScaleShortName(curS)); }
      else               { outLbl = "OCTAVE"; snprintf(outVal, valSz, "OCT %d", (int)genOctave); }
    } else {
      if (col == 0)      { outLbl = "SPAN";    snprintf(outVal, valSz, "%u OCT", (unsigned)ambSpanOct); }
      else if (col == 1) { outLbl = "LENGTH";  snprintf(outVal, valSz, "%s", AMB_LEN_NAMES[ambLength % 3]); }
      else               { outLbl = "HARMONY"; snprintf(outVal, valSz, "%s", AMB_HARM_NAMES[ambHarmony % 3]); }
    }
    return;
  }

  if (genKind == MidiGenKind::Mutate) {
    if (row == 0) {
      if (col == 0) { outLbl = "AMOUNT"; snprintf(outVal, valSz, "%u%%", (unsigned)mutAmountPct); }
      else          { outLbl = "TARGET"; snprintf(outVal, valSz, "%s", MUTATE_TARGET_NAMES[mutTarget % 3]); }
    } else {
      const uint8_t curR = musicRoot(), curS = musicScale();
      if (col == 0) { outLbl = "ROOT";  snprintf(outVal, valSz, "%s", musicKeyNoteName(curR, curR, curS)); }
      else          { outLbl = "SCALE"; snprintf(outVal, valSz, "%s", musicScaleShortName(curS)); }
    }
    return;
  }

  if (genKind == MidiGenKind::Quantize) {
    if (col == 0) {
      outLbl = "GRID";
      snprintf(outVal, valSz, "%s", QNT_GRID_NAMES[qntGridIdx % QNT_GRID_COUNT]);
    } else if (col == 1) {
      outLbl = "STRENGTH";
      snprintf(outVal, valSz, "%u%%", (unsigned)qntStrengthPct);
    } else {
      outLbl = "SWING";
      const uint32_t gTk = (uint32_t)QNT_GRID_TICKS[qntGridIdx % QNT_GRID_COUNT];
      uint8_t shownSwing = ((gTk % 3u) != 0u) ? 50u : qntSwingPct;
      snprintf(outVal, valSz, "%u%%", (unsigned)shownSwing);
    }
    return;
  }

  // Humanize
  if (col == 0)      { outLbl = "TIMING"; snprintf(outVal, valSz, "+/-%utk", (unsigned)humTimingTk); }
  else if (col == 1) { outLbl = "VELOC";  snprintf(outVal, valSz, "+/-%u", (unsigned)humVelSpan); }
  else               { outLbl = "GATE";   snprintf(outVal, valSz, "+/-%u%%", (unsigned)humGatePct); }
}

FLASHMEM void drawMidiGenModal(bool full) {
  if (!isMidiGenModalOpen()) return;

  const int ovX = SX(6), ovW = SX(308);
  const int pRows = activeParamRowCount();
  const bool running = (transport.mode == TransportMode::Running);

  // Band 0: Header Banner (y = SY(28), h = SY(22))
  {
    const int y0 = SY(28), h0 = SY(22);
    const char *kindStr = (genKind == MidiGenKind::Generate) ? "GENERATE"
                        : (genKind == MidiGenKind::Mutate)   ? "MUTATE"
                        : (genKind == MidiGenKind::Quantize) ? "QUANTIZE"
                                                             : "HUMANIZE";
    char leftTxt[28];
    snprintf(leftTxt, sizeof(leftTxt), "M%d %s", constrain(genTrack + 1, 1, 8), kindStr);
    const char *rightTxt = running ? "LOOPING" : "STOPPED";

    uint64_t hk = hashStr(hashInit(), leftTxt);
    hk = hashStr(hk, rightTxt);
    hk = hashMix(hk, running ? 1ULL : 0ULL);
    if (full || hk != prevGenBandKey[0]) {
      prevGenBandKey[0] = hk;
      Surface s(ovW, h0);
      s.drawBox(DARK, COLOR_MIDI);
      s.drawText(SX(6), TY(h0), leftTxt, COLOR_MIDI);
      int rw = textWidth(rightTxt);
      s.drawText(ovW - SX(6) - rw, TY(h0), rightTxt, running ? COLOR_PLAY : LIGHT);
      s.blit(ovX, y0);
    }
  }
  keepStreaming();

  // Bands 1..4: Parameter Rows (unused rows render clean empty panel filler so height stays stable)
  for (int r = 0; r < 4; r++) {
    const int ry = SY(53) + r * SY(25);
    const int rh = SY(23);
    const int bandIdx = 1 + r;

    if (r >= pRows) {
      uint64_t hk = hashMix(hashInit(), 0xDEAD0000ULL | (uint32_t)r);
      if (full || hk != prevGenBandKey[bandIdx]) {
        prevGenBandKey[bandIdx] = hk;
        Surface s(ovW, rh);
        s.fillRect(0, 0, ovW, rh, BG);
        s.blit(ovX, ry);
      }
      continue;
    }

    const int cols = rowColCountForCurrentModal(r);
    const bool halfLeftRow = (genKind == MidiGenKind::Generate && r == 0);
    const int gap = SX(4);
    const int cellW = halfLeftRow ? ((ovW - gap) / 2) : ((ovW - (cols - 1) * gap) / cols);
    const char *lbl[3] = {"", "", ""};
    char val[3][20] = {};
    for (int c = 0; c < cols; c++) {
      formatGenCell(r, c, lbl[c], val[c], sizeof(val[c]));
    }

    uint64_t hk = hashInit();
    hk = hashMix(hk, (uint64_t)r | ((uint64_t)cols << 4) | ((uint64_t)genRow << 8) |
                     ((uint64_t)genCol << 16) | ((uint64_t)inputEditHeld() << 24) |
                     ((uint64_t)halfLeftRow << 28));
    for (int c = 0; c < cols; c++) {
      hk = hashStr(hk, lbl[c]);
      hk = hashStr(hk, val[c]);
    }
    if (!full && hk == prevGenBandKey[bandIdx]) continue;
    prevGenBandKey[bandIdx] = hk;

    Surface s(ovW, rh);
    s.fillRect(0, 0, ovW, rh, BG);
    for (int c = 0; c < cols; c++) {
      const int cx = c * (cellW + gap);
      const int cw = halfLeftRow ? cellW : ((c == cols - 1) ? (ovW - cx) : cellW);
      const bool sel = (genRow == r && genCol == c);
      const bool ed  = sel && inputEditHeld();
      uint16_t bg = sel ? DARK : PANEL;
      uint16_t bd = sel ? (ed ? ACCENT : COLOR_MIDI) : MID;
      s.fillRect(cx, 0, cw, rh, bd);
      s.fillRect(cx + 1, 1, cw - 2, rh - 2, bg);
      s.drawText(cx + SX(4), SY(2), lbl[c], sel ? LIGHT : DIM);
      int vw = textWidth(val[c]);
      s.drawText(cx + max(SX(4), cw - SX(4) - vw), SY(12), val[c], sel ? INK : COLOR_MIDI);
    }
    s.blit(ovX, ry);
    keepStreaming();
  }

  // Band 5: Bottom Action Row (y = SY(155), h = SY(24))
  //   Quantize: [ RESET ]  [ APPLY ]
  //   Others:   [ SEED ]  [ REROLL ]  [ APPLY ]
  {
    const int y5 = SY(155), h5 = SY(24);
    const bool isQuant = (genKind == MidiGenKind::Quantize);
    char seedVal[12] = "";
    if (!isQuant) {
      snprintf(seedVal, sizeof(seedVal), "#%04X", (unsigned)genSeed);
    }

    const bool sel0 = (genRow == 4 && genCol == 0);
    const bool sel1 = (genRow == 4 && genCol == 1);
    const bool sel2 = (genRow == 4 && genCol == 2);
    const bool edSeed = !isQuant && sel0 && inputEditHeld();

    uint64_t hk = hashStr(hashInit(), seedVal);
    hk = hashMix(hk, (uint64_t)isQuant | ((uint64_t)sel0 << 1) | ((uint64_t)sel1 << 2) |
                     ((uint64_t)sel2 << 3) | ((uint64_t)edSeed << 4));
    if (full || hk != prevGenBandKey[5]) {
      prevGenBandKey[5] = hk;
      Surface s(ovW, h5);
      s.fillRect(0, 0, ovW, h5, BG);
      const int gap = SX(4);
      if (isQuant) {
        const int cellW = (ovW - gap) / 2;
        const int x0 = 0, w0 = cellW;
        const int x1 = cellW + gap, w1 = ovW - x1;
        s.drawPill(x0, SY(1), w0, h5 - SY(2), "RESET",
                   sel0 ? BG : INK, sel0 ? COLOR_WARN : PANEL, sel0 ? INK : COLOR_WARN);
        s.drawPill(x1, SY(1), w1, h5 - SY(2), "APPLY",
                   sel1 ? BG : INK, sel1 ? COLOR_PLAY : PANEL, sel1 ? INK : COLOR_PLAY);
      } else {
        const int cellW = (ovW - 2 * gap) / 3;
        const int x0 = 0, w0 = cellW;
        const int x1 = cellW + gap, w1 = cellW;
        const int x2 = 2 * (cellW + gap), w2 = ovW - x2;

        uint16_t sBg = sel0 ? DARK : PANEL;
        uint16_t sBd = sel0 ? (edSeed ? ACCENT : COLOR_MIDI) : MID;
        s.fillRect(x0, 0, w0, h5, sBd);
        s.fillRect(x0 + 1, 1, w0 - 2, h5 - 2, sBg);
        s.drawText(x0 + SX(4), SY(2), "SEED", sel0 ? LIGHT : DIM);
        int svw = textWidth(seedVal);
        s.drawText(x0 + max(SX(4), w0 - SX(4) - svw), SY(12), seedVal, sel0 ? INK : COLOR_MIDI);

        s.drawPill(x1, SY(1), w1, h5 - SY(2), "REROLL",
                   sel1 ? BG : INK, sel1 ? COLOR_WARN : PANEL, sel1 ? INK : COLOR_WARN);

        s.drawPill(x2, SY(1), w2, h5 - SY(2), "APPLY",
                   sel2 ? BG : INK, sel2 ? COLOR_PLAY : PANEL, sel2 ? INK : COLOR_PLAY);
      }
      s.blit(ovX, y5);
    }
  }

  // Band 6: Hint Strip (y = SY(184), h = SY(22))
  {
    const int y6 = SY(184), h6 = SY(22);
    const char *hint = "PLAY:LOOP AUDITION   OPT:UNDO/BACK";
    uint64_t hk = hashStr(hashInit(), hint);
    if (full || hk != prevGenBandKey[6]) {
      prevGenBandKey[6] = hk;
      Surface s(ovW, h6);
      s.drawBox(PANEL, DARK);
      int tw = textWidth(hint);
      s.drawText(max(SX(4), (ovW - tw) / 2), TY(h6), hint, DIM);
      s.blit(ovX, y6);
    }
  }

  // Band 7: Live Playing Notes Bar (y = SY(211), h = SY(22))
  {
    const int y7 = SY(211), h7 = SY(22);
    uint32_t mask[4];
    uint32_t irq = saveIrq();
    for (int w = 0; w < 4; w++) {
      mask[w] = midiTracks[genTrack].activeNoteMask[w];
    }
    restoreIrq(irq);

    const uint8_t curR = musicRoot(), curS = musicScale();
    uint64_t hk = hashInit();
    hk = hashMix(hk, (uint64_t)mask[0] | ((uint64_t)mask[1] << 32));
    hk = hashMix(hk, (uint64_t)mask[2] | ((uint64_t)mask[3] << 32));
    hk = hashMix(hk, (uint64_t)curR | ((uint64_t)curS << 8));
    if (full || hk != prevGenBandKey[7]) {
      prevGenBandKey[7] = hk;
      char notesStr[48] = "";
      size_t nPos = 0;
      int activeCnt = 0;
      int shownCnt  = 0;
      const int notesX = SX(56);
      const int maxNotesW = ovW - notesX - SX(6);
      for (int w = 0; w < 4; w++) {
        uint32_t bits = mask[w];
        while (bits) {
          int b = __builtin_ctz(bits);
          bits &= bits - 1u;
          uint8_t n = (uint8_t)((w << 5) + b);
          activeCnt++;
          char noteLbl[8];
          musicFormatNoteOctave(n, curR, curS, noteLbl, sizeof(noteLbl));
          char oneTok[10];
          snprintf(oneTok, sizeof(oneTok), "%s%s", (shownCnt > 0) ? " " : "", noteLbl);
          if (textWidth(notesStr) + textWidth(oneTok) <= maxNotesW) {
            int wr = snprintf(notesStr + nPos, sizeof(notesStr) - nPos, "%s", oneTok);
            if (wr > 0 && nPos + (size_t)wr < sizeof(notesStr)) {
              nPos += (size_t)wr;
              shownCnt++;
            }
          }
        }
      }

      Surface s(ovW, h7);
      s.drawBox(DARK, (activeCnt > 0) ? COLOR_MIDI : MID);
      s.drawText(SX(6), TY(h7), "NOTES:", (activeCnt > 0) ? COLOR_MIDI : DIM);
      s.drawText(notesX, TY(h7), (activeCnt > 0) ? notesStr : "---",
                 (activeCnt > 0) ? INK : DIM);
      s.blit(ovX, y7);
    }
  }
}
