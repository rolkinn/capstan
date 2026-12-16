// midi_perf.cpp — Dual-Mode Live Performance & Chord Overlay (Harmonic Compass + 6-Pad + Strum/Arp/Latch)
#include "midi_perf.h"
#include "page_midi.h"
#include "inst_sampler.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>

using namespace m8;
using namespace looper;

static constexpr int PERF_BAND_COUNT = 7;
static constexpr int PERF_SETUP_ROWS = 3;
static constexpr int PERF_SETUP_COLS = 4;
static constexpr int MAX_PERF_HELD   = 8;
static constexpr int PAD_COUNT       = 6; // 0=LEFT, 1=UP, 2=RIGHT, 3=DOWN, 4=OPT, 5=EDIT

static constexpr uint8_t ARP_RATE_COUNT = 9;
PROGMEM static const char *const ARP_RATE_NAMES[ARP_RATE_COUNT] = {
  "1/1", "1/2", "1/4", "1/4T", "1/8", "1/8T", "1/16", "1/16T", "1/32"
};
PROGMEM static const uint16_t ARP_RATE_TICKS[ARP_RATE_COUNT] = {
  1920, 960, 480, 320, 240, 160, 120, 80, 60
};

PROGMEM static const char *const PERF_MODE_SHORT[PERF_MODE_COUNT] = {
  "COMPASS", "6-CHORD", "6-NOTE", "6-SMPLR", "6-DUB"
};
PROGMEM static const char *const PERF_ARTIC_NAMES[PERF_ARTIC_COUNT] = {
  "DIRECT", "STRUM", "ARP REP", "ARP ONCE"
};
static constexpr uint8_t STRUM_SHAPE_COUNT = 4;
PROGMEM static const char *const STRUM_SHAPE_NAMES[STRUM_SHAPE_COUNT] = {
  "UP", "DOWN", "ALT", "HUMAN"
};

enum ArpShapeMode : uint8_t {
  ARP_SHAPE_UP       = 0,
  ARP_SHAPE_DOWN     = 1,
  ARP_SHAPE_UP_DN    = 2,
  ARP_SHAPE_CONVERGE = 3,
  ARP_SHAPE_DIVERGE  = 4,
  ARP_SHAPE_RAND     = 5,
  ARP_SHAPE_CHORD    = 6,
  ARP_SHAPE_COUNT    = 7
};

PROGMEM static const char *const ARP_SHAPE_NAMES[ARP_SHAPE_COUNT] = {
  "UP", "DOWN", "UP-DN", "CONVERGE", "DIVERGE", "RAND", "CHORD"
};

// Compass degree mapping:
// 0=N(UP): 1st, 1=CTR(U+D): 1st+oct, 2=E(RIGHT): 5th, 3=SE(D+R): 7th,
// 4=S(DOWN): 6th, 5=SW(D+L): 3rd, 6=W(LEFT): 4th, 7=NW(U+L): 2nd
PROGMEM static const uint8_t COMPASS_DIR_DEGREE[8] = {
  0, 7, 4, 6, 5, 2, 3, 1
};
PROGMEM static const int8_t COMPASS_GRID_SLOTS[3][3] = {
  {7, 0, -1},
  {6, 1,  2},
  {5, 4,  3}
};
PROGMEM static const char *const COMPASS_DIR_TAGS[8] = {
  "U", "UD", "R", "RD", "D", "LD", "L", "LU"
};

PROGMEM static const uint8_t PAD_BITS[PAD_COUNT] = {
  BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN, BTN_OPT, BTN_EDIT
};
PROGMEM static const char *const PAD_TAGS[PAD_COUNT] = {
  "L", "U", "R", "D", "OPT", "EDT"
};

PROGMEM static const uint8_t MINI_KB_WHITE_OFFS[7] = {0, 2, 4, 5, 7, 9, 11};
PROGMEM static const int8_t  MINI_KB_BLACK_AFTER_WHITE[7] = {1, 3, -1, 6, 8, 10, -1};

static bool perfOpen       = false;
static bool perfSetupMode  = false;
static uint8_t perfMode    = PERF_MODE_COMPASS;
static uint8_t perfTarget  = 0;   // 0..7 = M01..M08, 8..15 = I01..I08
static constexpr int8_t PERF_DEFAULT_OCTAVE = 3; // Scientific Pitch: OCT 3 -> MIDI C3 = 48
static int8_t  perfOctave  = PERF_DEFAULT_OCTAVE; // 1..6 (Scientific Pitch: OCT 3 -> MIDI C3 = 48)
static uint8_t perfVel     = 100; // 10..127
static uint8_t perfFlavor  = CHORD_FLAVOR_TRIAD;
static uint8_t perfInvMode = PERF_INV_ROOT;
static uint8_t perfArtic   = PERF_ARTIC_DIRECT;
static uint8_t  perfShape   = 0;
static uint16_t perfStrumMs = 100; // 5..500 ms (default 100 ms)
static uint8_t  perfArpRate = 6;   // 1/16 default
static uint8_t  perfGatePct = 65;  // 20..95%
static bool     perfArpChangeWait = false; // false = INTRUPT (default), true = WAIT
static bool     perfLatch   = false;

static int setupRow = 0;
static int setupCol = 0;
static VoiceLeadState perfVLeadState = {};
static bool strumAltFlip  = false;
static uint32_t perfRng   = 0x6D2B79F5u;

// Currently sounding MIDI notes (128-bit mask) on soundingTarget so zero notes ever hang
static uint32_t soundingMask[4] = {};
static uint8_t  soundingTarget  = 0;

// Currently held/latched input chord/note group feeding Direct / Strum / Arp
static uint8_t activeGroupNotes[MAX_PERF_HELD] = {};
static uint8_t activeGroupCount = 0;
static bool    groupPhysicallyHeld = false;
static bool    groupLatched        = false;

// Compass selection & two-way diagonal onset/release filter state
static constexpr uint32_t COMPASS_ENTRY_SETTLE_MS = 20u;
static constexpr uint32_t COMPASS_EXIT_HOLD_MS    = 50u;
static int8_t   compassSelectedSlot = 0; // 0..7
static uint8_t  prevCompassDirMask  = 0;
static uint8_t  pendingEntryDirMask = 0;
static uint32_t entrySettleUntilMs  = 0;
static uint32_t diagSettleUntilMs   = 0;
static uint8_t  prevCompassTrigMask = 0; // bit 0: OPT, bit 1: EDIT
static bool     prevCompassBorrowed = false;
static int8_t   compassBassNote     = -1;
static uint8_t  compassChordNotes[MUSIC_MAX_CHORD_NOTES] = {};
static uint8_t  compassChordCount   = 0;
static int8_t   activeCompassHarmonySlot = -1;
static bool     activeCompassHarmonyBorr = false;

// Last triggered 6-CHORD pad state for live re-voicing while held/latched
static int8_t   lastSixChordPad   = -1;
static bool     lastSixChordShift = false;

FLASHMEM static inline bool isPerfAutoVLead() {
  return perfInvMode == PERF_INV_VLEAD;
}

FLASHMEM static void resetVoiceLeadRepeatState(bool clearCenter) {
  lastSixChordPad   = -1;
  lastSixChordShift = false;
  if (clearCenter) {
    musicResetVoiceLead(perfVLeadState);
  }
}

// 6-Pad Direct per-pad note tracking so polyphonic multi-pad finger-drumming / melodies work
static int8_t padHeldNote[PAD_COUNT] = {-1, -1, -1, -1, -1, -1};
static int8_t lastActivePadIdx = -1;
static bool   lastShiftHeldInPlay = false;
static uint8_t playConsumedDirMask = 0;
static bool    playConsumedOpt     = false;

// 6-DUB Tape Dub Perform state (P4.6 — restores cleanly without marking song dirty)
struct DubPerformSnapshot {
  bool active = false;
  uint8_t baseTapePct = 0;
  TapeOxideMode baseOxide = TAPE_OXIDE_CHROME;
  MasterEqParams baseEq = {};
};
static DubPerformSnapshot dubSnap;
static uint8_t dubHeldMask = 0;    // bit 0..5 = L, U, R, D, OPT, EDIT
static uint8_t dubIntenseMask = 0; // bit 0..5 = SHIFT intense variant active

PROGMEM static const char *const DUB_PAD_NAMES[PAD_COUNT] = {
  "STUTTER", "DELAY", "WASH", "DISTORT", "RADIO", "BRAKE"
};
PROGMEM static const char *const DUB_PAD_SHIFT_NAMES[PAD_COUNT] = {
  "STUT/4", "INF DLY", "CAVERN", "WORN100", "PHONE", "FAST BRK"
};

FLASHMEM static void captureDubBaselineIfNeeded() {
  if (dubSnap.active) return;
  dubSnap.active = true;
  dubSnap.baseTapePct = songSettings().masterTape;
  dubSnap.baseOxide = getTapeOxideMode();
  dubSnap.baseEq = masterEqParams();
}

FLASHMEM static bool applyDubPadState(int padIdx, bool engage, bool intense) {
  if (engage) {
    if (padIdx == 0) {
      uint32_t spb = spbForBpm(bpm);
      uint32_t len = intense ? max(256u, spb / 4u) : spb;
      if (!storageEngageLiveStutter(len)) return false;
      captureDubBaselineIfNeeded();
      return true;
    }
    if (padIdx == 5) {
      if (anyTrackArmed()) return false;
      captureDubBaselineIfNeeded();
      transport.tapeBrakeFastOverride = intense;
      transport.tapeBrakeHeld = true;
      return true;
    }
    captureDubBaselineIfNeeded();
  }
  switch (padIdx) {
    case 0: // LEFT: Beat Stutter (1-Beat / 1/4-Beat)
      storageReleaseLiveStutter();
      break;
    case 1: // UP: Dub Delay Send Throw (with post-release ringing tail)
      if (engage) {
        setMasterDubDelayThrow(true, intense ? 88u : 65u, intense ? 91u : 72u);
      } else {
        setMasterDubDelayThrow(false, 0u, 0u);
      }
      break;
    case 2: // RIGHT: Reverb Wash Throw (with post-release decaying tail)
      if (engage) {
        setMasterDubReverbThrow(true, intense ? 95u : 70u);
      } else {
        setMasterDubReverbThrow(false, 0u);
      }
      break;
    case 3: // DOWN: Tape Distort / Flutter (WORN 4-TRK)
      if (engage) {
        setTapeOxideMode(TAPE_OXIDE_WORN);
        uint8_t tgt = intense ? 100u : max(dubSnap.baseTapePct, (uint8_t)85u);
        setMasterTape(tgt);
      } else if (dubSnap.active) {
        setTapeOxideMode((uint8_t)dubSnap.baseOxide);
        setMasterTape(dubSnap.baseTapePct);
      }
      break;
    case 4: // OPT: Radio / Telephone EQ Isolate
      if (engage) {
        MasterEqParams req;
        req.lowHalfDb   = -36;
        req.lowFreqIdx  = 230; // 250 Hz
        req.midHalfDb   = intense ? 18 : 12;
        req.midFreqIdx  = 78;  // ~1.15 kHz
        req.highHalfDb  = -32;
        req.highFreqIdx = 10;  // ~4.50 kHz
        setMasterEqParams(req, false);
      } else if (dubSnap.active) {
        setMasterEqParams(dubSnap.baseEq, false);
      }
      break;
    case 5: // EDIT: Tape Brake (450 ms / 65 ms fast brake)
      transport.tapeBrakeHeld = false;
      transport.tapeBrakeFastOverride = false;
      break;
    default:
      break;
  }
  return true;
}

FLASHMEM static void releaseAllDubMacros() {
  if (dubHeldMask == 0 && !dubSnap.active) return;
  for (int p = 0; p < PAD_COUNT; p++) {
    if (dubHeldMask & (1u << p)) {
      applyDubPadState(p, false, false);
    }
  }
  dubHeldMask = 0;
  dubIntenseMask = 0;
  dubSnap.active = false;
}

FLASHMEM static void handleDubPerformPlayInput(uint8_t pressed, uint8_t now) {
  const bool shiftHeld = (now & BTN_SHIFT) != 0;
  const bool playHeld = (now & BTN_PLAY) != 0;
  bool anyChange = (shiftHeld != lastShiftHeldInPlay);
  lastShiftHeldInPlay = shiftHeld;

  if (perfLatch) {
    for (int p = 0; p < PAD_COUNT; p++) {
      const uint8_t bit = PAD_BITS[p];
      const bool consumed = (bit == BTN_OPT) ? playConsumedOpt : ((playConsumedDirMask & bit) != 0);
      if (playHeld || consumed || !(pressed & bit)) continue;

      const uint8_t maskBit = (uint8_t)(1u << p);
      const bool wasActive = (dubHeldMask & maskBit) != 0;
      const bool wasIntense = (dubIntenseMask & maskBit) != 0;

      if (!wasActive) {
        if (applyDubPadState(p, true, shiftHeld)) {
          dubHeldMask |= maskBit;
          if (shiftHeld) dubIntenseMask |= maskBit;
          else dubIntenseMask &= (uint8_t)~maskBit;
          anyChange = true;
        }
      } else if (shiftHeld && !wasIntense) {
        if (applyDubPadState(p, true, true)) {
          dubIntenseMask |= maskBit;
          anyChange = true;
        }
      } else {
        dubHeldMask &= (uint8_t)~maskBit;
        dubIntenseMask &= (uint8_t)~maskBit;
        applyDubPadState(p, false, false);
        anyChange = true;
      }
    }
  } else {
    for (int p = 0; p < PAD_COUNT; p++) {
      uint8_t bit = PAD_BITS[p];
      bool consumed = (bit == BTN_OPT) ? playConsumedOpt : ((playConsumedDirMask & bit) != 0);
      bool down = !playHeld && !consumed && ((now & bit) != 0);
      const uint8_t maskBit = (uint8_t)(1u << p);
      const bool wasDown = (dubHeldMask & maskBit) != 0;
      const bool wasIntense = (dubIntenseMask & maskBit) != 0;

      if (down && !wasDown) {
        if (applyDubPadState(p, true, shiftHeld)) {
          dubHeldMask |= maskBit;
          if (shiftHeld) dubIntenseMask |= maskBit;
          else dubIntenseMask &= (uint8_t)~maskBit;
          anyChange = true;
        }
      } else if (down && wasDown && shiftHeld != wasIntense) {
        if (applyDubPadState(p, true, shiftHeld)) {
          if (shiftHeld) dubIntenseMask |= maskBit;
          else dubIntenseMask &= (uint8_t)~maskBit;
          anyChange = true;
        }
      } else if (!down && wasDown) {
        dubHeldMask &= (uint8_t)~maskBit;
        dubIntenseMask &= (uint8_t)~maskBit;
        applyDubPadState(p, false, false);
        anyChange = true;
      }
    }
  }
  if (dubHeldMask == 0 && dubSnap.active) {
    dubSnap.active = false;
  }
  if (anyChange) {
    uiForceRedraw();
  }
}

// Strum queue
struct StrumEntry {
  uint8_t  note;
  uint8_t  vel;
  bool     pending;
  uint32_t dueMs;
};
static StrumEntry strumQueue[MAX_PERF_HELD] = {};

// Synced Arpeggiator state
static uint8_t  arpStepIdx         = 0;
static int8_t   arpPingDir         = 1;
static uint8_t  arpCycleStep       = 0;
static bool     arpInFinalStep     = false;
static bool     arpOnceDone        = false;
static bool     pendingArpSwitch   = false;
static uint8_t  pendingArpCount    = 0;
static uint8_t  pendingArpNotes[MAX_PERF_HELD] = {};
static uint8_t  arpOnceRandOrder[MAX_PERF_HELD] = {};
static uint8_t  arpOnceRandLen     = 0;
static bool     arpStepGateOn      = false;
static uint32_t arpGateOffTick     = 0;
static uint32_t arpNextStepTick    = 0;
static uint32_t arpLastSeenTick    = 0;
static uint32_t arpFreeOriginUs    = 0;
static bool     arpWasTransportRun = false;

FLASHMEM static inline bool isPerfArticArp(uint8_t artic) {
  return artic == PERF_ARTIC_ARP_REP || artic == PERF_ARTIC_ARP_ONCE;
}

FLASHMEM static int arpPatternCycleLen(uint8_t artic, uint8_t shape, int nCnt) {
  if (nCnt <= 1) return 1;
  uint8_t sh = shape % ARP_SHAPE_COUNT;
  if (sh == ARP_SHAPE_CHORD) return 1; // CHORD pulse
  if (sh == ARP_SHAPE_UP_DN) {         // UP-DN
    return (artic == PERF_ARTIC_ARP_ONCE) ? (2 * nCnt - 1) : (2 * nCnt - 2);
  }
  return nCnt;                         // UP, DOWN, CONVERGE, DIVERGE, RAND
}

FLASHMEM static int arpConvergePickIdx(int step0ToN, int nCnt) {
  if (nCnt <= 1) return 0;
  int s = step0ToN % nCnt;
  return ((s & 1) == 0) ? (s / 2) : (nCnt - 1 - (s / 2));
}

FLASHMEM static void clearArpPendingState() {
  pendingArpSwitch = false;
  pendingArpCount = 0;
  arpCycleStep = 0;
  arpOnceRandLen = 0;
  arpInFinalStep = false;
  arpOnceDone = false;
}

static char perfHdrTitleBuf[12] = "PERF";
static uint64_t prevPerfBandKey[PERF_BAND_COUNT] = {};
static TransportMode lastSeenTransportMode = TransportMode::Stopped;

FLASHMEM static uint32_t nextPerfRand() {
  uint32_t x = perfRng ? perfRng : 0xA341316Cu;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  perfRng = x;
  return x;
}

FLASHMEM static int resolveArpOnceRandPick(int nCnt, int stepInCycle) {
  if (nCnt <= 1) return 0;
  if (stepInCycle <= 0 || arpOnceRandLen == 0) {
    for (int i = 0; i < nCnt; i++) {
      arpOnceRandOrder[i] = (uint8_t)i;
    }
    for (int i = nCnt - 1; i > 0; i--) {
      int j = (int)(nextPerfRand() % (uint32_t)(i + 1));
      uint8_t tmp = arpOnceRandOrder[i];
      arpOnceRandOrder[i] = arpOnceRandOrder[j];
      arpOnceRandOrder[j] = tmp;
    }
    arpOnceRandLen = (uint8_t)nCnt;
  } else if ((int)arpOnceRandLen < nCnt) {
    for (int i = (int)arpOnceRandLen; i < nCnt; i++) {
      arpOnceRandOrder[i] = (uint8_t)i;
    }
    int start = constrain(stepInCycle, 0, nCnt - 1);
    for (int i = nCnt - 1; i > start; i--) {
      int span = i - start + 1;
      int j = start + (int)(nextPerfRand() % (uint32_t)span);
      uint8_t tmp = arpOnceRandOrder[i];
      arpOnceRandOrder[i] = arpOnceRandOrder[j];
      arpOnceRandOrder[j] = tmp;
    }
    arpOnceRandLen = (uint8_t)nCnt;
  } else if ((int)arpOnceRandLen > nCnt) {
    uint8_t compact[MAX_PERF_HELD];
    int out = 0;
    for (int i = 0; i < (int)arpOnceRandLen && out < nCnt; i++) {
      if ((int)arpOnceRandOrder[i] < nCnt) {
        compact[out++] = arpOnceRandOrder[i];
      }
    }
    while (out < nCnt) {
      compact[out] = (uint8_t)out;
      out++;
    }
    for (int i = 0; i < nCnt; i++) {
      arpOnceRandOrder[i] = compact[i];
    }
    arpOnceRandLen = (uint8_t)nCnt;
  }
  int idx = constrain(stepInCycle, 0, nCnt - 1);
  return constrain((int)arpOnceRandOrder[idx], 0, nCnt - 1);
}

FLASHMEM static void targetToTrackOrInst(uint8_t tgt, int &outMidiTrack, int &outInstIdx) {
  if (tgt < NUM_MIDI_TRACKS) {
    outMidiTrack = (int)tgt;
    outInstIdx = -1;
  } else {
    outMidiTrack = -1;
    outInstIdx = constrain((int)tgt - NUM_MIDI_TRACKS, 0, NUM_INSTRUMENTS - 1);
  }
}

FLASHMEM static uint8_t defaultPerfTargetForPage(Page pg) {
  if (pg == Page::Midi) {
    return (uint8_t)constrain(midiPreferredTrack(), 0, NUM_MIDI_TRACKS - 1);
  }
  if (pg == Page::Audio) {
    int recM = midiSeqAudioRecTargetTrack();
    if (recM >= 0 && recM < NUM_MIDI_TRACKS) {
      return (uint8_t)recM;
    }
    if (audioRow >= 0 && audioRow < NUM_AUDIO_TRACKS &&
        tracks[audioRow].recSrc >= AudioRecSrc::Midi1 &&
        tracks[audioRow].recSrc <= AudioRecSrc::Midi8) {
      return (uint8_t)((int)tracks[audioRow].recSrc - (int)AudioRecSrc::Midi1);
    }
    return (uint8_t)constrain(midiPreferredTrack(), 0, NUM_MIDI_TRACKS - 1);
  }
  if (pg == Page::Instruments || pg == Page::InstrumentEdit) {
    return (uint8_t)(NUM_MIDI_TRACKS + constrain(instListCursor, 0, NUM_INSTRUMENTS - 1));
  }
  return 0;
}

FLASHMEM static int resolvedSamplerInstForTarget(uint8_t tgt) {
  if (tgt >= NUM_MIDI_TRACKS) {
    int idx = constrain((int)tgt - NUM_MIDI_TRACKS, 0, NUM_INSTRUMENTS - 1);
    if ((InstType)fmSynthPatch(idx).type == InstType::Sampler) return idx;
    return -1;
  }
  uint8_t outCh = midiTracks[tgt].outChannel;
  if (outCh >= 17 && outCh <= MAX_MIDI_OUT_CHAN) {
    int idx = (int)outCh - 17;
    if ((InstType)fmSynthPatch(idx).type == InstType::Sampler) return idx;
  }
  return -1;
}

FLASHMEM static bool isSounding(uint8_t note) {
  return (soundingMask[(note & 0x7F) >> 5] & (1u << (note & 31))) != 0;
}

FLASHMEM static void perfSoundNoteOn(uint8_t note, uint8_t vel) {
  note &= 0x7F;
  int mTrk = -1, iIdx = -1;
  targetToTrackOrInst(perfTarget, mTrk, iIdx);

  if (soundingTarget != perfTarget &&
      (soundingMask[0] | soundingMask[1] | soundingMask[2] | soundingMask[3]) != 0) {
    int oldTrk = -1, oldInst = -1;
    targetToTrackOrInst(soundingTarget, oldTrk, oldInst);
    for (uint8_t n = 0; n < 128; n++) {
      if (soundingMask[n >> 5] & (1u << (n & 31))) {
        midiSeqInjectLocalNote(oldTrk, oldInst, false, n, 0);
      }
    }
    memset(soundingMask, 0, sizeof(soundingMask));
  }
  soundingTarget = perfTarget;

  if (isSounding(note)) {
    midiSeqInjectLocalNote(mTrk, iIdx, false, note, 0);
  }
  soundingMask[note >> 5] |= (1u << (note & 31));
  midiSeqInjectLocalNote(mTrk, iIdx, true, note, vel);
}

FLASHMEM static void perfSoundNoteOff(uint8_t note) {
  note &= 0x7F;
  uint32_t bit = 1u << (note & 31);
  if (!(soundingMask[note >> 5] & bit)) return;
  soundingMask[note >> 5] &= ~bit;
  int mTrk = -1, iIdx = -1;
  targetToTrackOrInst(soundingTarget, mTrk, iIdx);
  midiSeqInjectLocalNote(mTrk, iIdx, false, note, 0);
}

FLASHMEM static void clearStrumQueue() {
  for (int i = 0; i < MAX_PERF_HELD; i++) {
    strumQueue[i].pending = false;
  }
}

FLASHMEM static void perfReleaseAllSounding() {
  clearStrumQueue();
  arpStepGateOn = false;
  if ((soundingMask[0] | soundingMask[1] | soundingMask[2] | soundingMask[3]) != 0) {
    int mTrk = -1, iIdx = -1;
    targetToTrackOrInst(soundingTarget, mTrk, iIdx);
    for (uint8_t n = 0; n < 128; n++) {
      if (soundingMask[n >> 5] & (1u << (n & 31))) {
        midiSeqInjectLocalNote(mTrk, iIdx, false, n, 0);
      }
    }
    memset(soundingMask, 0, sizeof(soundingMask));
  }
}

FLASHMEM static void syncActiveGroupFromSoundingMask() {
  int cnt = 0;
  for (uint8_t n = 0; n < 128 && cnt < MAX_PERF_HELD; n++) {
    if (soundingMask[n >> 5] & (1u << (n & 31))) {
      activeGroupNotes[cnt++] = n;
    }
  }
  activeGroupCount = (uint8_t)cnt;
}

FLASHMEM static uint32_t currentArpTick() {
  if (transport.mode == TransportMode::Running) {
    if (!arpWasTransportRun) {
      arpWasTransportRun = true;
      uint32_t tk = framesToMidiTicks(transport.tapeFrame, bpm);
      uint32_t stepTk = ARP_RATE_TICKS[perfArpRate % ARP_RATE_COUNT];
      arpNextStepTick = (tk / stepTk) * stepTk;
      arpLastSeenTick = tk;
    }
    return framesToMidiTicks(transport.tapeFrame, bpm);
  }
  if (arpWasTransportRun || arpFreeOriginUs == 0) {
    arpWasTransportRun = false;
    arpFreeOriginUs = micros();
    arpNextStepTick = 0;
    arpLastSeenTick = 0;
    return 0;
  }
  uint32_t elapsedUs = micros() - arpFreeOriginUs;
  uint32_t bpmTenths = (uint32_t)constrain((int)(bpm * 10.0f + 0.5f), 400, 2400);
  // ticks = elapsedUs * (bpm * 480 / 60,000,000) = elapsedUs * bpmTenths * 48 / 60,000,000
  return (uint32_t)(((uint64_t)elapsedUs * (uint64_t)bpmTenths * 48ULL) / 60000000ULL);
}

FLASHMEM static void scheduleStrumNotes(const uint8_t *notes, int count) {
  int clamped = constrain(count, 0, MAX_PERF_HELD);
  if (clamped <= 0) return;
  uint8_t sh = perfShape % 4;
  bool down = (sh == 1) || (sh == 2 && strumAltFlip);
  if (sh == 2) strumAltFlip = !strumAltFlip;

  uint32_t nowMs = millis();
  uint32_t accMs = 0;
  for (int i = 0; i < clamped; i++) {
    int srcIdx = down ? (clamped - 1 - i) : i;
    uint8_t v = perfVel;
    if (sh == 3 && i > 0) {
      int jitterMs = (int)(nextPerfRand() % max(4, (int)perfStrumMs / 2));
      accMs += (uint32_t)max(2, (int)perfStrumMs - jitterMs / 2);
      int vj = (int)(nextPerfRand() % 17) - 8;
      v = (uint8_t)constrain((int)perfVel + vj, 10, 127);
    } else if (i > 0) {
      accMs += perfStrumMs;
    }
    if (i == 0) {
      perfSoundNoteOn(notes[srcIdx], v);
    } else {
      strumQueue[i] = {notes[srcIdx], v, true, nowMs + accMs};
    }
  }
}

FLASHMEM static bool queueAfterActiveArpNoteIfNeeded() {
  if (!isPerfArticArp(perfArtic)) return false;
  if (activeGroupCount == 0 || (!groupPhysicallyHeld && !groupLatched)) return false;
  if (perfArtic == PERF_ARTIC_ARP_ONCE && arpOnceDone) return false;

  uint32_t curTick = currentArpTick();
  if (curTick >= arpNextStepTick) return false;

  if (perfArpChangeWait) {
    return true;
  }

  const bool gatePlayingNow = arpStepGateOn && (curTick < arpGateOffTick);
  if (gatePlayingNow) {
    // Allow the currently playing note to finish its full gate cleanly before switching.
    // On slow free-running rates (e.g. 1/2 or 1/1) when interrupting before the final note,
    // advance the switch point to shortly after gate-off to avoid a long silent wait.
    if (transport.mode != TransportMode::Running && !arpInFinalStep &&
        arpNextStepTick > arpGateOffTick + 120u) {
      arpNextStepTick = arpGateOffTick + 40u;
    }
    return true;
  }

  if (arpInFinalStep || transport.mode == TransportMode::Running ||
      (arpNextStepTick - curTick) <= 120u) {
    return true;
  }
  return false;
}

FLASHMEM static void armArpImmediate() {
  clearArpPendingState();
  arpStepIdx = 0;
  arpPingDir = 1;
  arpStepGateOn = false;
  arpFreeOriginUs = micros();
  arpWasTransportRun = (transport.mode == TransportMode::Running);
  uint32_t tk = currentArpTick();
  uint32_t stepTk = ARP_RATE_TICKS[perfArpRate % ARP_RATE_COUNT];
  arpNextStepTick = (transport.mode == TransportMode::Running) ? ((tk / stepTk) * stepTk) : 0u;
  arpLastSeenTick = tk;
  midiPerfService();
}

FLASHMEM static void requestArpStartOrQueue(const uint8_t *notes, int count) {
  int clamped = constrain(count, 0, MAX_PERF_HELD);
  if (clamped <= 0) {
    clearArpPendingState();
    activeGroupCount = 0;
    perfReleaseAllSounding();
    return;
  }
  if (queueAfterActiveArpNoteIfNeeded()) {
    pendingArpCount = (uint8_t)clamped;
    for (int i = 0; i < clamped; i++) {
      pendingArpNotes[i] = notes[i] & 0x7F;
    }
    pendingArpSwitch = true;
    return;
  }
  clearArpPendingState();
  perfReleaseAllSounding();
  activeGroupCount = (uint8_t)clamped;
  for (int i = 0; i < clamped; i++) {
    activeGroupNotes[i] = notes[i] & 0x7F;
  }
  armArpImmediate();
}

FLASHMEM static void triggerArticulatedGroup(const uint8_t *notes, int count) {
  int clamped = constrain(count, 0, MAX_PERF_HELD);
  const bool isNoteOrSmp = (perfMode == PERF_MODE_6PAD_NOTE || perfMode == PERF_MODE_6PAD_SMP);
  if (isPerfArticArp(perfArtic)) {
    requestArpStartOrQueue(notes, clamped);
    return;
  }

  clearArpPendingState();
  perfReleaseAllSounding();
  activeGroupCount = (uint8_t)clamped;
  for (int i = 0; i < (int)activeGroupCount; i++) {
    activeGroupNotes[i] = notes[i] & 0x7F;
  }
  if (activeGroupCount == 0) return;

  if (perfArtic == PERF_ARTIC_DIRECT || (isNoteOrSmp && perfArtic == PERF_ARTIC_STRUM)) {
    for (int i = 0; i < (int)activeGroupCount; i++) {
      perfSoundNoteOn(activeGroupNotes[i], perfVel);
    }
    return;
  }

  if (perfArtic == PERF_ARTIC_STRUM) {
    scheduleStrumNotes(activeGroupNotes, (int)activeGroupCount);
  }
}

FLASHMEM static bool compassChordHasNote(uint8_t n) {
  for (uint8_t i = 0; i < compassChordCount; i++) {
    if (compassChordNotes[i] == n) return true;
  }
  return false;
}

FLASHMEM static void releaseCompassBassOnly() {
  if (compassBassNote >= 0) {
    if (!compassChordHasNote((uint8_t)compassBassNote)) {
      perfSoundNoteOff((uint8_t)compassBassNote);
    }
    compassBassNote = -1;
  }
}

FLASHMEM static void releaseCompassChordOnly() {
  clearStrumQueue();
  for (uint8_t i = 0; i < compassChordCount; i++) {
    if ((int)compassChordNotes[i] != (int)compassBassNote) {
      perfSoundNoteOff(compassChordNotes[i]);
    }
  }
  compassChordCount = 0;
}

FLASHMEM static void triggerCompassChordStrumOrDirect() {
  if (compassChordCount == 0) return;
  if (perfArtic == PERF_ARTIC_DIRECT || compassChordCount == 1) {
    for (uint8_t i = 0; i < compassChordCount; i++) {
      perfSoundNoteOn(compassChordNotes[i], perfVel);
    }
    return;
  }
  if (perfArtic == PERF_ARTIC_STRUM) {
    scheduleStrumNotes(compassChordNotes, (int)compassChordCount);
  }
}

FLASHMEM static void syncCompassActiveGroup(bool forceRestartArp) {
  uint8_t newNotes[MAX_PERF_HELD];
  int cnt = 0;
  if (compassBassNote >= 0 && cnt < MAX_PERF_HELD) {
    newNotes[cnt++] = (uint8_t)compassBassNote;
  }
  for (uint8_t i = 0; i < compassChordCount && cnt < MAX_PERF_HELD; i++) {
    if ((int)compassChordNotes[i] != (int)compassBassNote) {
      newNotes[cnt++] = compassChordNotes[i];
    }
  }

  if (!isPerfArticArp(perfArtic)) {
    clearArpPendingState();
    activeGroupCount = (uint8_t)cnt;
    for (int i = 0; i < cnt; i++) {
      activeGroupNotes[i] = newNotes[i];
    }
    return;
  }

  if (cnt == 0) {
    clearArpPendingState();
    activeGroupCount = 0;
    perfReleaseAllSounding();
    return;
  }

  const bool hadNotesBefore = (activeGroupCount > 0);
  const bool wakeDoneOnce = (perfArtic == PERF_ARTIC_ARP_ONCE && arpOnceDone);
  if (!hadNotesBefore || forceRestartArp || wakeDoneOnce) {
    requestArpStartOrQueue(newNotes, cnt);
  } else if (pendingArpSwitch) {
    pendingArpCount = (uint8_t)cnt;
    for (int i = 0; i < cnt; i++) {
      pendingArpNotes[i] = newNotes[i];
    }
  } else {
    activeGroupCount = (uint8_t)cnt;
    for (int i = 0; i < cnt; i++) {
      activeGroupNotes[i] = newNotes[i];
    }
    if (arpStepIdx >= activeGroupCount) {
      arpStepIdx = 0;
    }
    int cycLen = arpPatternCycleLen(perfArtic, perfShape, cnt);
    if ((int)arpCycleStep >= cycLen) {
      arpCycleStep = 0;
    }
    arpInFinalStep = false;
  }
}

FLASHMEM static void revoiceActiveGroup(const uint8_t *notes, int count) {
  int clamped = constrain(count, 0, MAX_PERF_HELD);
  if (clamped <= 0) return;
  if (isPerfArticArp(perfArtic)) {
    if (perfArtic == PERF_ARTIC_ARP_ONCE && arpOnceDone && !pendingArpSwitch) {
      requestArpStartOrQueue(notes, clamped);
      return;
    }
    if (pendingArpSwitch) {
      for (int i = 0; i < clamped; i++) {
        pendingArpNotes[i] = notes[i] & 0x7F;
      }
      pendingArpCount = (uint8_t)clamped;
      return;
    }
    for (int i = 0; i < clamped; i++) {
      activeGroupNotes[i] = notes[i] & 0x7F;
    }
    activeGroupCount = (uint8_t)clamped;
    if (arpStepIdx >= activeGroupCount) arpStepIdx = 0;
    int cycLen = arpPatternCycleLen(perfArtic, perfShape, clamped);
    if ((int)arpCycleStep >= cycLen) arpCycleStep = 0;
    return;
  }
  triggerArticulatedGroup(notes, clamped);
}

FLASHMEM static void resolveSixChordPad(int padIdx, bool shiftHeld, int &outDeg, bool &outBorrowed) {
  if (shiftHeld && padIdx == 5) {
    outDeg = 6; // SHIFT+EDIT reaches 7th diatonic degree (viio / VII)
    outBorrowed = false;
    return;
  }
  outDeg = padIdx;
  outBorrowed = shiftHeld;
}

FLASHMEM static int resolveSamplerPadNote(int padIdx0To10, char *outLbl, size_t lblSz) {
  int smpInst = resolvedSamplerInstForTarget(perfTarget);
  if (smpInst >= 0) {
    if (padIdx0To10 < 0 || padIdx0To10 >= SAMPLER_NUM_6PAD_BTNS) {
      if (outLbl && lblSz > 0) outLbl[0] = '\0';
      return -1;
    }
    int assignedKey = samplerGet6PadKey(smpInst, padIdx0To10);
    if (assignedKey < 0 || assignedKey >= SAMPLER_NUM_KEYS) {
      if (outLbl && lblSz > 0) outLbl[0] = '\0';
      return -1;
    }
    int octShift = ((int)perfOctave - (int)PERF_DEFAULT_OCTAVE) * 12;
    int kIdx = constrain(assignedKey + octShift, 0, SAMPLER_NUM_KEYS - 1);
    if (outLbl && lblSz > 0) {
      if (samplerHasSample(smpInst, kIdx)) {
        const char *sName = samplerSampleDisplayName(smpInst, kIdx);
        const char *ext = sName ? strrchr(sName, '.') : nullptr;
        if (sName && ext && ext > sName) {
          snprintf(outLbl, lblSz, "%.*s", (int)(ext - sName), sName);
        } else {
          snprintf(outLbl, lblSz, "%s", sName ? sName : samplerKeyNoteName(kIdx));
        }
      } else {
        snprintf(outLbl, lblSz, "%s", samplerKeyNoteName(kIdx));
      }
    }
    return (int)SAMPLER_BASE_NOTE + kIdx;
  }

  if (padIdx0To10 < 0) {
    if (outLbl && lblSz > 0) outLbl[0] = '\0';
    return -1;
  }
  uint8_t note = (uint8_t)constrain(((int)perfOctave + 1) * 12 + padIdx0To10, 0, 127);
  if (outLbl && lblSz > 0) {
    musicFormatNoteOctave(note, musicRoot(), musicScale(), outLbl, lblSz);
  }
  return (int)note;
}

FLASHMEM static int resolveSixNoteOrSmpPad(int padIdx, bool shiftHeld, char *outLbl, size_t lblSz) {
  if (perfMode == PERF_MODE_6PAD_NOTE) {
    int degIdx = !shiftHeld ? padIdx : ((padIdx == 5) ? 6 : (7 + padIdx));
    uint8_t n = musicScaleDegreeNote(degIdx, perfOctave, musicRoot(), musicScale());
    if (outLbl && lblSz > 0) {
      musicFormatNoteOctave(n, musicRoot(), musicScale(), outLbl, lblSz);
    }
    return (int)n;
  }
  int logicalIdx = shiftHeld ? (6 + padIdx) : padIdx;
  return resolveSamplerPadNote(logicalIdx, outLbl, lblSz);
}

FLASHMEM static void refreshActivePerfChordIfAny() {
  if ((!groupPhysicallyHeld && !groupLatched) || activeGroupCount == 0) return;

  if (perfMode == PERF_MODE_COMPASS) {
    const bool hasBass  = (compassBassNote >= 0);
    const bool hasChord = (compassChordCount > 0);
    if (!hasBass && !hasChord) return;

    int slot = (activeCompassHarmonySlot >= 0) ? (int)activeCompassHarmonySlot : (int)compassSelectedSlot;
    bool borr = activeCompassHarmonyBorr;
    VoiceLeadState *vlPtr = hasChord ? &perfVLeadState : nullptr;

    BuiltChord bc;
    musicBuildDegreeChord(COMPASS_DIR_DEGREE[slot & 7], perfOctave, musicRoot(), musicScale(),
                          perfFlavor, borr, false, hasChord && isPerfAutoVLead(), vlPtr, bc, perfInvMode);

    if (isPerfArticArp(perfArtic)) {
      if (hasBass) compassBassNote = (int8_t)bc.bassNote;
      if (hasChord) {
        compassChordCount = bc.count;
        for (uint8_t i = 0; i < bc.count; i++) compassChordNotes[i] = bc.notes[i];
      }
      syncCompassActiveGroup(false);
    } else {
      if (hasChord) {
        bool chordDiff = (bc.count != compassChordCount) ||
                         (memcmp(bc.notes, compassChordNotes, bc.count) != 0);
        if (chordDiff) {
          releaseCompassChordOnly();
          compassChordCount = bc.count;
          for (uint8_t i = 0; i < bc.count; i++) compassChordNotes[i] = bc.notes[i];
          triggerCompassChordStrumOrDirect();
        }
      }
      if (hasBass && (int)bc.bassNote != (int)compassBassNote) {
        releaseCompassBassOnly();
        compassBassNote = (int8_t)bc.bassNote;
        perfSoundNoteOn((uint8_t)compassBassNote, perfVel);
      }
      syncCompassActiveGroup(false);
    }
  } else if (perfMode == PERF_MODE_6PAD_CHORD) {
    int p = (lastSixChordPad >= 0) ? (int)lastSixChordPad : (int)max((int8_t)0, lastActivePadIdx);
    int deg = 0;
    bool borr = false;
    resolveSixChordPad(p, lastSixChordShift, deg, borr);
    BuiltChord bc;
    musicBuildDegreeChord(deg, perfOctave, musicRoot(), musicScale(),
                          perfFlavor, borr, false, isPerfAutoVLead(), &perfVLeadState, bc, perfInvMode);
    revoiceActiveGroup(bc.notes, bc.count);
  }
}

FLASHMEM static void shiftActiveNoteOrSmpOctave(int octDiff) {
  if (octDiff == 0) return;
  if (perfMode != PERF_MODE_6PAD_NOTE && perfMode != PERF_MODE_6PAD_SMP) return;
  if ((!groupPhysicallyHeld && !groupLatched) || activeGroupCount == 0) return;

  int smpInst = (perfMode == PERF_MODE_6PAD_SMP) ? resolvedSamplerInstForTarget(perfTarget) : -1;
  int minNote = (smpInst >= 0) ? (int)SAMPLER_BASE_NOTE : 0;
  int maxNote = (smpInst >= 0) ? ((int)SAMPLER_BASE_NOTE + SAMPLER_NUM_KEYS - 1) : 127;

  if (groupPhysicallyHeld && !isPerfArticArp(perfArtic)) {
    uint8_t newNotes[MAX_PERF_HELD];
    int nCnt = 0;
    for (int p = 0; p < PAD_COUNT; p++) {
      if (padHeldNote[p] >= 0) {
        int resolved = resolveSixNoteOrSmpPad(p, lastShiftHeldInPlay, nullptr, 0);
        int nextN = (resolved >= 0) ? resolved : constrain((int)padHeldNote[p] + octDiff * 12, minNote, maxNote);
        padHeldNote[p] = (int8_t)nextN;
        if (nCnt < MAX_PERF_HELD) newNotes[nCnt++] = (uint8_t)nextN;
      }
    }
    if (nCnt > 0) {
      revoiceActiveGroup(newNotes, nCnt);
      return;
    }
  }

  for (int p = 0; p < PAD_COUNT; p++) {
    if (padHeldNote[p] >= 0) {
      padHeldNote[p] = (int8_t)constrain((int)padHeldNote[p] + octDiff * 12, minNote, maxNote);
    }
  }
  uint8_t shifted[MAX_PERF_HELD];
  for (int i = 0; i < (int)activeGroupCount; i++) {
    shifted[i] = (uint8_t)constrain((int)activeGroupNotes[i] + octDiff * 12, minNote, maxNote);
  }
  revoiceActiveGroup(shifted, activeGroupCount);
}

FLASHMEM static void releaseUnlatchedGroup() {
  groupPhysicallyHeld = false;
  const bool oneShotFinished =
      (perfArtic == PERF_ARTIC_ARP_ONCE) && arpOnceDone && !pendingArpSwitch;
  if (perfLatch && !oneShotFinished && (activeGroupCount > 0 || pendingArpSwitch)) {
    groupLatched = true;
    return;
  }
  groupLatched = false;
  activeGroupCount = 0;
  clearArpPendingState();
  compassBassNote = -1;
  compassChordCount = 0;
  activeCompassHarmonySlot = -1;
  activeCompassHarmonyBorr = false;
  lastActivePadIdx = -1;
  perfReleaseAllSounding();
}

FLASHMEM bool isMidiPerfOverlayOpen() {
  return perfOpen;
}

FLASHMEM bool isMidiPerfSetupMode() {
  return perfOpen && perfSetupMode;
}

FLASHMEM bool isMidiPerfCompassMode() {
  return perfMode == PERF_MODE_COMPASS;
}

FLASHMEM bool isMidiPerfBackgroundLatchActive() {
  return !perfOpen && groupLatched && activeGroupCount > 0;
}

FLASHMEM const char *midiPerfHeaderTitle() {
  if (perfMode == PERF_MODE_TAPE_DUB) {
    return "DUB:PERF";
  }
  if (perfTarget < NUM_MIDI_TRACKS) {
    snprintf(perfHdrTitleBuf, sizeof(perfHdrTitleBuf), "M%u:PLAY", (unsigned)(perfTarget + 1));
  } else {
    snprintf(perfHdrTitleBuf, sizeof(perfHdrTitleBuf), "I%u:PLAY", (unsigned)(perfTarget - NUM_MIDI_TRACKS + 1));
  }
  return perfHdrTitleBuf;
}

FLASHMEM void invalidateMidiPerfOverlayCache() {
  memset(prevPerfBandKey, 0, sizeof(prevPerfBandKey));
}

FLASHMEM void midiPerfStopAll() {
  releaseAllDubMacros();
  groupPhysicallyHeld = false;
  groupLatched = false;
  activeGroupCount = 0;
  clearArpPendingState();
  prevCompassTrigMask = 0;
  prevCompassDirMask = 0;
  pendingEntryDirMask = 0;
  entrySettleUntilMs = 0;
  diagSettleUntilMs = 0;
  compassBassNote = -1;
  compassChordCount = 0;
  activeCompassHarmonySlot = -1;
  activeCompassHarmonyBorr = false;
  playConsumedDirMask = 0;
  playConsumedOpt = false;
  resetVoiceLeadRepeatState(true);
  for (int i = 0; i < PAD_COUNT; i++) padHeldNote[i] = -1;
  perfReleaseAllSounding();
}

FLASHMEM void openMidiPerfOverlay(Page fromPage) {
  releaseAllDubMacros();
  const bool keepBgLatch = groupLatched && activeGroupCount > 0;
  if (!keepBgLatch) {
    perfTarget = defaultPerfTargetForPage(fromPage);
    resetVoiceLeadRepeatState(true);
    if (fromPage == Page::Audio || fromPage == Page::Master) {
      perfMode = PERF_MODE_TAPE_DUB;
    } else if (perfMode == PERF_MODE_TAPE_DUB) {
      perfMode = PERF_MODE_COMPASS;
    }
  }

  perfOpen = true;
  perfSetupMode = false;
  prevCompassDirMask = 0;
  prevCompassTrigMask = 0;
  prevCompassBorrowed = false;
  pendingEntryDirMask = 0;
  entrySettleUntilMs = 0;
  diagSettleUntilMs = 0;
  lastShiftHeldInPlay = false;
  playConsumedDirMask = 0;
  playConsumedOpt = false;
  for (int i = 0; i < PAD_COUNT; i++) padHeldNote[i] = -1;

  lastSeenTransportMode = transport.mode;
  invalidateMidiPerfOverlayCache();
  uiShowToast("", 0);
  uiForceRedraw();
}

FLASHMEM void closeMidiPerfOverlay(bool silenceLatched) {
  releaseAllDubMacros();
  if (!perfOpen && !silenceLatched) return;
  perfOpen = false;
  perfSetupMode = false;
  groupPhysicallyHeld = false;
  prevCompassTrigMask = 0;
  pendingEntryDirMask = 0;
  entrySettleUntilMs = 0;
  diagSettleUntilMs = 0;
  for (int i = 0; i < PAD_COUNT; i++) {
    if (padHeldNote[i] >= 0) {
      if (!perfLatch) perfSoundNoteOff((uint8_t)padHeldNote[i]);
      padHeldNote[i] = -1;
    }
  }
  if (silenceLatched || !perfLatch ||
      (perfArtic == PERF_ARTIC_ARP_ONCE && arpOnceDone && !pendingArpSwitch)) {
    midiPerfStopAll();
  }
  invalidateMidiPerfOverlayCache();
  uiForceRedraw();
}

FLASHMEM void midiPerfService() {
  serviceMasterDubFxTails();
  // Automatically stop background latch if transport transitions from Running/CountIn/Wait to Stopped
  TransportMode tm = transport.mode;
  if (lastSeenTransportMode != TransportMode::Stopped && tm == TransportMode::Stopped) {
    if (dubHeldMask & (1u << 0)) {
      dubHeldMask &= (uint8_t)~(1u << 0);
      dubIntenseMask &= (uint8_t)~(1u << 0);
      if (dubHeldMask == 0) dubSnap.active = false;
      if (perfOpen) uiForceRedraw();
    }
    if (!perfOpen && groupLatched) {
      midiPerfStopAll();
    } else if (!groupLatched && !groupPhysicallyHeld) {
      musicResetVoiceLead(perfVLeadState);
    }
  }
  lastSeenTransportMode = tm;

  if ((dubHeldMask & ((1u << 0) | (1u << 5))) && anyTrackArmed()) {
    if (dubHeldMask & (1u << 0)) {
      applyDubPadState(0, false, false);
      dubHeldMask &= (uint8_t)~(1u << 0);
      dubIntenseMask &= (uint8_t)~(1u << 0);
    }
    if (dubHeldMask & (1u << 5)) {
      applyDubPadState(5, false, false);
      dubHeldMask &= (uint8_t)~(1u << 5);
      dubIntenseMask &= (uint8_t)~(1u << 5);
    }
    if (dubHeldMask == 0) dubSnap.active = false;
    if (perfOpen) uiForceRedraw();
  }

  const uint32_t nowMs = millis();

  // 1. Drain pending Strum cascade notes
  bool anyStrumFired = false;
  for (int i = 0; i < MAX_PERF_HELD; i++) {
    if (strumQueue[i].pending && (int32_t)(nowMs - strumQueue[i].dueMs) >= 0) {
      strumQueue[i].pending = false;
      perfSoundNoteOn(strumQueue[i].note, strumQueue[i].vel);
      anyStrumFired = true;
    }
  }
  if (anyStrumFired && perfOpen) {
    uiForceRedraw();
  }

  // 2. Advance 480-PPQN Synced Arpeggiator when active
  if (!isPerfArticArp(perfArtic) ||
      (activeGroupCount == 0 && !pendingArpSwitch) ||
      (!groupPhysicallyHeld && !groupLatched) ||
      (perfArtic == PERF_ARTIC_ARP_ONCE && arpOnceDone)) {
    return;
  }

  uint32_t curTick = currentArpTick();
  uint32_t stepTicks = ARP_RATE_TICKS[perfArpRate % ARP_RATE_COUNT];

  // Handle loop wrap or backward seek smoothly
  if (curTick + stepTicks < arpLastSeenTick) {
    if (arpStepGateOn) {
      perfReleaseAllSounding();
      arpStepGateOn = false;
    }
    arpNextStepTick = (curTick / stepTicks) * stepTicks;
  }
  arpLastSeenTick = curTick;

  if (arpStepGateOn && curTick >= arpGateOffTick) {
    perfReleaseAllSounding();
    arpStepGateOn = false;
    if (perfOpen) uiForceRedraw();
  }

  if (curTick >= arpNextStepTick) {
    if (arpStepGateOn) {
      perfReleaseAllSounding();
      arpStepGateOn = false;
    }

    const int curCycLen = arpPatternCycleLen(perfArtic, perfShape, (int)activeGroupCount);
    const bool patternCompletedNow =
        (activeGroupCount == 0) || (curCycLen <= 1) || arpInFinalStep || ((int)arpCycleStep >= curCycLen);

    if (pendingArpSwitch && pendingArpCount > 0 && (!perfArpChangeWait || patternCompletedNow)) {
      activeGroupCount = pendingArpCount;
      for (uint8_t i = 0; i < pendingArpCount; i++) {
        activeGroupNotes[i] = pendingArpNotes[i];
      }
      pendingArpSwitch = false;
      pendingArpCount = 0;
      arpStepIdx = 0;
      arpPingDir = 1;
      arpCycleStep = 0;
      arpOnceRandLen = 0;
      arpInFinalStep = false;
      arpOnceDone = false;
    } else if (perfArtic == PERF_ARTIC_ARP_ONCE) {
      if ((int)arpCycleStep >= curCycLen) {
        arpOnceDone = true;
        arpInFinalStep = false;
        if (!groupPhysicallyHeld) {
          groupLatched = false;
          activeGroupCount = 0;
          compassBassNote = -1;
          compassChordCount = 0;
          activeCompassHarmonySlot = -1;
          activeCompassHarmonyBorr = false;
          lastActivePadIdx = -1;
        }
        if (perfOpen) uiForceRedraw();
        return;
      }
    }

    if (activeGroupCount == 0) return;

    // Catch up without burst if clock jumped ahead
    if (curTick > arpNextStepTick + stepTicks * 2u) {
      arpNextStepTick = (curTick / stepTicks) * stepTicks;
    }

    uint8_t sh = perfShape % ARP_SHAPE_COUNT;
    int nCnt = (int)activeGroupCount;
    int cycLen = arpPatternCycleLen(perfArtic, sh, nCnt);
    if (perfArtic == PERF_ARTIC_ARP_REP && (int)arpCycleStep >= cycLen) {
      arpCycleStep = 0;
    }
    const int firedStepInCycle = (int)arpCycleStep;

    if (sh == ARP_SHAPE_CHORD) {
      // Rhythmic Chord-Gate pulse
      for (int i = 0; i < nCnt; i++) {
        perfSoundNoteOn(activeGroupNotes[i], perfVel);
      }
    } else {
      int pickIdx = 0;
      if (sh == ARP_SHAPE_UP) {
        pickIdx = (int)(arpStepIdx % (uint8_t)nCnt);
        arpStepIdx = (uint8_t)((arpStepIdx + 1) % (uint8_t)nCnt);
      } else if (sh == ARP_SHAPE_DOWN) {
        pickIdx = nCnt - 1 - (int)(arpStepIdx % (uint8_t)nCnt);
        arpStepIdx = (uint8_t)((arpStepIdx + 1) % (uint8_t)nCnt);
      } else if (sh == ARP_SHAPE_UP_DN) {
        if (nCnt <= 1) {
          pickIdx = 0;
        } else {
          pickIdx = constrain((int)arpStepIdx, 0, nCnt - 1);
          int next = pickIdx + (int)arpPingDir;
          if (next >= nCnt) {
            arpPingDir = -1;
            next = max(0, nCnt - 2);
          } else if (next < 0) {
            arpPingDir = 1;
            next = min(nCnt - 1, 1);
          }
          arpStepIdx = (uint8_t)next;
        }
      } else if (sh == ARP_SHAPE_CONVERGE) {
        int s = (int)(arpStepIdx % (uint8_t)nCnt);
        pickIdx = arpConvergePickIdx(s, nCnt);
        arpStepIdx = (uint8_t)((arpStepIdx + 1) % (uint8_t)nCnt);
      } else if (sh == ARP_SHAPE_DIVERGE) {
        int s = (int)(arpStepIdx % (uint8_t)nCnt);
        pickIdx = arpConvergePickIdx(nCnt - 1 - s, nCnt);
        arpStepIdx = (uint8_t)((arpStepIdx + 1) % (uint8_t)nCnt);
      } else if (perfArtic == PERF_ARTIC_ARP_ONCE) {
        pickIdx = resolveArpOnceRandPick(nCnt, firedStepInCycle);
      } else {
        pickIdx = (int)(nextPerfRand() % (uint32_t)nCnt);
      }
      perfSoundNoteOn(activeGroupNotes[pickIdx], perfVel);
    }

    arpCycleStep = (uint8_t)(firedStepInCycle + 1);
    arpInFinalStep = (cycLen >= 2) && (firedStepInCycle == cycLen - 1);
    if (perfArtic == PERF_ARTIC_ARP_REP && (int)arpCycleStep >= cycLen) {
      arpCycleStep = 0;
    }

    uint32_t nextStepTick = arpNextStepTick + stepTicks;
    uint32_t fullGate = max(10u, (stepTicks * (uint32_t)perfGatePct) / 100u);
    if (fullGate >= stepTicks) fullGate = (stepTicks > 2u) ? (stepTicks - 2u) : 1u;
    if (curTick > arpNextStepTick + 4u && nextStepTick > curTick &&
        (nextStepTick - curTick) < fullGate + 4u) {
      nextStepTick += stepTicks;
    }
    uint32_t remTicks = (nextStepTick > curTick) ? (nextStepTick - curTick) : stepTicks;
    uint32_t effGate = min(fullGate, (remTicks > 2u) ? (remTicks - 2u) : 1u);
    arpStepGateOn = true;
    arpGateOffTick = curTick + effGate;
    arpNextStepTick = nextStepTick;
    if (perfOpen) uiForceRedraw();
  }
}

FLASHMEM static int dirMaskToCompassSlot(uint8_t dirMask) {
  const bool u = (dirMask & BTN_UP) != 0;
  const bool d = (dirMask & BTN_DOWN) != 0;
  const bool l = (dirMask & BTN_LEFT) != 0;
  const bool r = (dirMask & BTN_RIGHT) != 0;
  if (l && r) return -1;
  if (u && d) return (l || r) ? -1 : 1; // U+D (center) -> I^/i^
  if (u && r) return -1;                // Top-right is info box
  if (d && r) return 3;                 // SE -> viio/VII
  if (d && l) return 5;                 // SW -> iii/III
  if (u && l) return 7;                 // NW -> ii/II
  if (u)      return 0;                 // N  -> I/i
  if (r)      return 2;                 // E  -> V/v
  if (d)      return 4;                 // S  -> vi/VI
  if (l)      return 6;                 // W  -> IV/iv
  return -1;
}

FLASHMEM static void handleCompassPlayInput(uint8_t now, uint32_t ms) {
  constexpr uint8_t DIR_MASK = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;
  const bool playModHeld = (now & BTN_PLAY) != 0;
  bool slotChanged = false;
  bool dirRetrigger = false;

  if (!playModHeld) {
    const uint8_t prevSettledDir = prevCompassDirMask;
    uint8_t rawDir = (now & DIR_MASK) & ~playConsumedDirMask;
    const bool rawIsDiag = (__builtin_popcount(rawDir) == 2) && (dirMaskToCompassSlot(rawDir) >= 0);
    const bool rawIsCard = (__builtin_popcount(rawDir) == 1);
    const bool prevWasDiag = (__builtin_popcount(prevCompassDirMask) >= 2);
    bool flushedEarlyTap = false;
    uint8_t flushedMask = 0;

    if (rawIsDiag) {
      // Valid 2-key diagonal: lock immediately with zero remaining wait
      entrySettleUntilMs = 0;
      pendingEntryDirMask = 0;
      diagSettleUntilMs = 0;
      prevCompassDirMask = rawDir;
    } else if (rawDir == 0) {
      // All directional keys released: flush any sub-20ms single-key tap so fast taps never drop
      if (entrySettleUntilMs != 0 && pendingEntryDirMask != 0) {
        flushedEarlyTap = true;
        flushedMask = pendingEntryDirMask;
      }
      entrySettleUntilMs = 0;
      pendingEntryDirMask = 0;
      diagSettleUntilMs = 0;
      prevCompassDirMask = 0;
    } else if (rawIsCard) {
      if (prevCompassDirMask == 0) {
        // 0 -> 1 cardinal press: pad 20 ms so slightly skewed 2-key diagonal presses don't misfire
        if (entrySettleUntilMs == 0) {
          pendingEntryDirMask = rawDir;
          entrySettleUntilMs = ms + COMPASS_ENTRY_SETTLE_MS;
        } else {
          pendingEntryDirMask = rawDir;
          if ((int32_t)(ms - entrySettleUntilMs) >= 0) {
            entrySettleUntilMs = 0;
            pendingEntryDirMask = 0;
            prevCompassDirMask = rawDir;
          }
        }
      } else if (prevWasDiag && (rawDir & prevCompassDirMask) != 0) {
        // 2 -> 1 diagonal release guard (50 ms) so lifting off U+L doesn't glitch onto L
        entrySettleUntilMs = 0;
        pendingEntryDirMask = 0;
        if (diagSettleUntilMs == 0) {
          diagSettleUntilMs = ms + COMPASS_EXIT_HOLD_MS;
        } else if ((int32_t)(ms - diagSettleUntilMs) >= 0) {
          diagSettleUntilMs = 0;
          prevCompassDirMask = rawDir;
        }
      } else {
        entrySettleUntilMs = 0;
        pendingEntryDirMask = 0;
        diagSettleUntilMs = 0;
        prevCompassDirMask = rawDir;
      }
    }

    uint8_t settledMask = flushedEarlyTap ? flushedMask : prevCompassDirMask;
    int slot = dirMaskToCompassSlot(settledMask);
    if (slot >= 0) {
      if (slot != compassSelectedSlot) {
        compassSelectedSlot = (int8_t)slot;
        slotChanged = true;
      } else if (prevSettledDir == 0 && settledMask != 0) {
        dirRetrigger = true;
      }
    }
  }

  const bool shiftBorrowed = (now & BTN_SHIFT) != 0;
  const bool optTrig  = !playConsumedOpt && ((now & BTN_OPT) != 0);
  const bool editTrig = (now & BTN_EDIT) != 0;
  const uint8_t trigMask = (optTrig ? 1u : 0u) | (editTrig ? 2u : 0u);

  if (trigMask == 0) {
    if (prevCompassTrigMask != 0) {
      releaseUnlatchedGroup();
      prevCompassTrigMask = 0;
      uiForceRedraw();
    } else if (slotChanged || shiftBorrowed != prevCompassBorrowed) {
      uiForceRedraw();
    }
    prevCompassBorrowed = shiftBorrowed;
    return;
  }

  // Hold new triggers while a fresh 0->1 D-pad press is within its 20 ms diagonal-onset window
  if (entrySettleUntilMs != 0 && !playModHeld) {
    if (shiftBorrowed != prevCompassBorrowed) {
      prevCompassBorrowed = shiftBorrowed;
      uiForceRedraw();
    }
    if (!perfLatch) {
      const bool pOpt  = (prevCompassTrigMask & 1u) != 0;
      const bool pEdit = (prevCompassTrigMask & 2u) != 0;
      if (!optTrig && pOpt) {
        if (!isPerfArticArp(perfArtic)) releaseCompassBassOnly();
        else compassBassNote = -1;
        syncCompassActiveGroup(false);
        prevCompassTrigMask &= ~1u;
        uiForceRedraw();
      }
      if (!editTrig && pEdit) {
        if (!isPerfArticArp(perfArtic)) releaseCompassChordOnly();
        else compassChordCount = 0;
        syncCompassActiveGroup(false);
        prevCompassTrigMask &= ~2u;
        uiForceRedraw();
      }
    }
    return;
  }

  const bool prevOpt  = (prevCompassTrigMask & 1u) != 0;
  const bool prevEdit = (prevCompassTrigMask & 2u) != 0;
  const bool optPressed   =  optTrig && !prevOpt;
  const bool optReleased  = !optTrig &&  prevOpt;
  const bool editPressed  =  editTrig && !prevEdit;
  const bool editReleased = !editTrig &&  prevEdit;
  const bool dirTriggered = slotChanged || dirRetrigger;
  const bool harmonyMismatchOnPress =
      (optPressed || editPressed) && (prevCompassTrigMask != 0) &&
      (activeCompassHarmonySlot != compassSelectedSlot || activeCompassHarmonyBorr != shiftBorrowed);
  const bool harmonyChanged = dirTriggered || harmonyMismatchOnPress;

  if (!optPressed && !optReleased && !editPressed && !editReleased && !harmonyChanged) {
    if (shiftBorrowed != prevCompassBorrowed) {
      prevCompassBorrowed = shiftBorrowed;
      uiForceRedraw();
    }
    return;
  }

  // Release only the notes owned by the released key (when Latch is OFF)
  if (!perfLatch) {
    if (optReleased) {
      if (!isPerfArticArp(perfArtic)) releaseCompassBassOnly();
      else compassBassNote = -1;
    }
    if (editReleased) {
      if (!isPerfArticArp(perfArtic)) releaseCompassChordOnly();
      else compassChordCount = 0;
    }
  }

  const bool trigOptNow  = optTrig  && (optPressed  || harmonyChanged);
  const bool trigEditNow = editTrig && (editPressed || harmonyChanged);
  const bool restartCompassArp = (prevCompassTrigMask == 0) || harmonyChanged;
  groupPhysicallyHeld = true;
  groupLatched = perfLatch;

  if (trigOptNow || trigEditNow) {
    const bool sameHarmonyAsActive = (activeCompassHarmonySlot == compassSelectedSlot) &&
                                     (activeCompassHarmonyBorr == shiftBorrowed);
    if (!sameHarmonyAsActive) {
      if (!optTrig && compassBassNote >= 0) {
        if (!isPerfArticArp(perfArtic)) releaseCompassBassOnly();
        else compassBassNote = -1;
      }
      if (!editTrig && compassChordCount > 0) {
        if (!isPerfArticArp(perfArtic)) releaseCompassChordOnly();
        else compassChordCount = 0;
      }
    }

    const bool useVLead = isPerfAutoVLead() && trigEditNow;
    VoiceLeadState *vlPtr = trigEditNow ? &perfVLeadState : nullptr;

    int deg = COMPASS_DIR_DEGREE[compassSelectedSlot & 7];
    BuiltChord bc;
    musicBuildDegreeChord(deg, perfOctave, musicRoot(), musicScale(),
                          perfFlavor, shiftBorrowed, false,
                          useVLead, vlPtr, bc, perfInvMode);

    int bassVal = (int)bc.bassNote;
    if (!trigEditNow && compassChordCount > 0 && sameHarmonyAsActive) {
      while (bassVal >= (int)compassChordNotes[0] && bassVal - 12 >= 12) {
        bassVal -= 12;
      }
    }
    uint8_t resolvedBass = (uint8_t)constrain(bassVal, 0, 127);

    if (isPerfArticArp(perfArtic)) {
      if (trigOptNow) compassBassNote = (int8_t)resolvedBass;
      if (trigEditNow) {
        compassChordCount = bc.count;
        for (uint8_t i = 0; i < bc.count; i++) compassChordNotes[i] = bc.notes[i];
      }
    } else {
      if (trigEditNow) {
        releaseCompassChordOnly();
        compassChordCount = bc.count;
        for (uint8_t i = 0; i < bc.count; i++) compassChordNotes[i] = bc.notes[i];
        if (!trigOptNow && compassBassNote >= 0 && compassChordCount > 0 &&
            (int)compassBassNote >= (int)compassChordNotes[0] && (int)bc.bassNote < (int)compassBassNote) {
          releaseCompassBassOnly();
          compassBassNote = (int8_t)bc.bassNote;
          perfSoundNoteOn((uint8_t)compassBassNote, perfVel);
        }
        triggerCompassChordStrumOrDirect();
      }
      if (trigOptNow) {
        releaseCompassBassOnly();
        compassBassNote = (int8_t)resolvedBass;
        perfSoundNoteOn((uint8_t)compassBassNote, perfVel);
      }
    }

    activeCompassHarmonySlot = compassSelectedSlot;
    activeCompassHarmonyBorr = shiftBorrowed;
    syncCompassActiveGroup(restartCompassArp);
  } else {
    syncCompassActiveGroup(false);
  }

  prevCompassTrigMask = trigMask;
  prevCompassBorrowed = shiftBorrowed;
  uiForceRedraw();
}

FLASHMEM static void handleSixPadPlayInput(uint8_t pressed, uint8_t released, uint8_t now) {
  const bool shiftHeld = (now & BTN_SHIFT) != 0;
  const bool playModHeld = (now & BTN_PLAY) != 0;
  if (shiftHeld != lastShiftHeldInPlay) {
    lastShiftHeldInPlay = shiftHeld;
    uiForceRedraw();
  }

  if (perfMode == PERF_MODE_6PAD_CHORD) {
    // 1-finger chord pads: pressing any pad triggers its full chord
    for (int p = 0; p < PAD_COUNT; p++) {
      if (p == 4 && (playModHeld || playConsumedOpt)) continue; // PLAY+OPT resets V.LEAD anchor
      if (playModHeld && p < 4) continue;       // PLAY+Dir adjusts live inversion/voicing
      if (p < 4 && (playConsumedDirMask & PAD_BITS[p])) continue;
      if (pressed & PAD_BITS[p]) {
        int deg = 0;
        bool borr = false;
        resolveSixChordPad(p, shiftHeld, deg, borr);
        BuiltChord bc;
        musicBuildDegreeChord(deg, perfOctave, musicRoot(), musicScale(),
                              perfFlavor, borr, false,
                              isPerfAutoVLead(), &perfVLeadState, bc, perfInvMode);
        lastSixChordPad = (int8_t)p;
        lastSixChordShift = shiftHeld;
        lastActivePadIdx = (int8_t)p;
        groupPhysicallyHeld = true;
        groupLatched = perfLatch;
        triggerArticulatedGroup(bc.notes, bc.count);
        uiForceRedraw();
      }
    }
    uint8_t activePadMask = 0;
    for (int p = 0; p < PAD_COUNT; p++) {
      if (p == 4 && (playModHeld || playConsumedOpt) && lastActivePadIdx != p) continue;
      if (playModHeld && p < 4 && lastActivePadIdx != p) continue;
      if (p < 4 && (playConsumedDirMask & PAD_BITS[p]) && lastActivePadIdx != p) continue;
      if (now & PAD_BITS[p]) activePadMask |= PAD_BITS[p];
    }
    if (activePadMask == 0 && groupPhysicallyHeld) {
      lastActivePadIdx = -1;
      releaseUnlatchedGroup();
      uiForceRedraw();
    }
    return;
  }

  // PERF_MODE_6PAD_NOTE or PERF_MODE_6PAD_SMP
  if (isPerfArticArp(perfArtic)) {
    // Collect all held pads into the arpeggiator chord pool
    bool changed = false;
    for (int p = 0; p < PAD_COUNT; p++) {
      if (p == 4 && (playModHeld || playConsumedOpt)) continue;
      if (playModHeld && p < 4) continue;
      if ((pressed & PAD_BITS[p]) || (released & PAD_BITS[p])) changed = true;
    }
    if (!changed) return;

    uint8_t heldList[MAX_PERF_HELD];
    int hCnt = 0;
    for (int p = 0; p < PAD_COUNT; p++) {
      if (p == 4 && (playModHeld || playConsumedOpt) && lastActivePadIdx != p) continue;
      if (playModHeld && p < 4 && lastActivePadIdx != p) continue;
      if (now & PAD_BITS[p]) {
        int n = resolveSixNoteOrSmpPad(p, shiftHeld, nullptr, 0);
        if (n >= 0) {
          if (hCnt < MAX_PERF_HELD) heldList[hCnt++] = (uint8_t)n;
          lastActivePadIdx = (int8_t)p;
        }
      }
    }
    if (hCnt > 0) {
      groupPhysicallyHeld = true;
      groupLatched = perfLatch;
      triggerArticulatedGroup(heldList, hCnt);
    } else {
      lastActivePadIdx = -1;
      releaseUnlatchedGroup();
    }
    uiForceRedraw();
    return;
  }

  // Polyphonic Direct Note / Sampler Finger-Drumming (each pad gates independently)
  bool anyChange = false;
  for (int p = 0; p < PAD_COUNT; p++) {
    if (released & PAD_BITS[p]) {
      if (padHeldNote[p] >= 0) {
        if (!perfLatch) {
          perfSoundNoteOff((uint8_t)padHeldNote[p]);
        }
        padHeldNote[p] = -1;
        anyChange = true;
      }
    }
    if (p == 4 && (playModHeld || playConsumedOpt)) continue;
    if (playModHeld && p < 4) continue;
    if (pressed & PAD_BITS[p]) {
      int n = resolveSixNoteOrSmpPad(p, shiftHeld, nullptr, 0);
      if (n >= 0) {
        if (perfLatch && !groupPhysicallyHeld) {
          perfReleaseAllSounding();
        }
        padHeldNote[p] = (int8_t)n;
        lastActivePadIdx = (int8_t)p;
        groupLatched = perfLatch;
        perfSoundNoteOn((uint8_t)n, perfVel);
        anyChange = true;
      }
    }
  }
  bool anyPadStillDown = false;
  for (int p = 0; p < PAD_COUNT; p++) {
    if (padHeldNote[p] >= 0) anyPadStillDown = true;
  }
  groupPhysicallyHeld = anyPadStillDown;
  if (anyChange) {
    syncActiveGroupFromSoundingMask();
    if (!anyPadStillDown && !perfLatch) {
      lastActivePadIdx = -1;
    }
    uiForceRedraw();
  }
}

FLASHMEM void midiPerfToggleSetupMode() {
  if (!perfOpen) return;
  perfSetupMode = !perfSetupMode;
  if (perfSetupMode) {
    if (!perfLatch) {
      releaseAllDubMacros();
    }
    // Release unlatched physical holds cleanly when entering setup
    prevCompassTrigMask = 0;
    prevCompassDirMask = 0;
    pendingEntryDirMask = 0;
    entrySettleUntilMs = 0;
    diagSettleUntilMs = 0;
    for (int i = 0; i < PAD_COUNT; i++) {
      if (padHeldNote[i] >= 0) {
        if (!perfLatch) perfSoundNoteOff((uint8_t)padHeldNote[i]);
        padHeldNote[i] = -1;
      }
    }
    if (!perfLatch) {
      releaseUnlatchedGroup();
    }
  }
  invalidateMidiPerfOverlayCache();
  uiForceRedraw();
}

FLASHMEM void midiPerfSetupDir(uint8_t dir) {
  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  int dy = ((dir & BTN_DOWN) ? 1 : 0) - ((dir & BTN_UP) ? 1 : 0);
  int nextRow = constrain(setupRow + dy, 0, PERF_SETUP_ROWS - 1);
  int nextCol = constrain(setupCol + dx, 0, PERF_SETUP_COLS - 1);
  if (nextRow != setupRow || nextCol != setupCol) {
    setupRow = nextRow;
    setupCol = nextCol;
    uiForceRedraw();
  }
}

FLASHMEM void midiPerfSetupAdjust(int dx, int dy, int delta) {
  int step = (dx != 0) ? dx : (dy * 4);
  if (setupRow == 0) {
    if (setupCol == 0) {
      midiPerfStopAll();
      perfMode = (uint8_t)(((int)perfMode + delta + PERF_MODE_COUNT) % PERF_MODE_COUNT);
      resetVoiceLeadRepeatState(true);
    } else if (setupCol == 1) {
      midiPerfStopAll();
      int totalTargets = NUM_MIDI_TRACKS + NUM_INSTRUMENTS;
      perfTarget = (uint8_t)(((int)perfTarget + delta + totalTargets) % totalTargets);
    } else if (setupCol == 2) {
      int8_t prevOct = perfOctave;
      perfOctave = (int8_t)constrain((int)perfOctave + delta, 1, 6);
      musicResetVoiceLead(perfVLeadState);
      if (perfOctave != prevOct) {
        shiftActiveNoteOrSmpOctave((int)perfOctave - (int)prevOct);
      }
      refreshActivePerfChordIfAny();
    } else if (setupCol == 3) {
      perfVel = (uint8_t)constrain((int)perfVel + step, 10, 127);
    }
  } else if (setupRow == 1) {
    if (setupCol == 0) {
      musicStepRoot(delta);
      musicResetVoiceLead(perfVLeadState);
      refreshActivePerfChordIfAny();
    } else if (setupCol == 1) {
      musicStepScale(delta);
      musicResetVoiceLead(perfVLeadState);
      refreshActivePerfChordIfAny();
    } else if (setupCol == 2) {
      perfFlavor = (uint8_t)(((int)perfFlavor + delta + CHORD_FLAVOR_COUNT) % CHORD_FLAVOR_COUNT);
      musicResetVoiceLead(perfVLeadState);
      refreshActivePerfChordIfAny();
    } else if (setupCol == 3) {
      perfInvMode = (uint8_t)(((int)perfInvMode + delta + PERF_INV_COUNT) % PERF_INV_COUNT);
      musicResetVoiceLead(perfVLeadState);
      refreshActivePerfChordIfAny();
    }
  } else if (setupRow == 2) {
    if (setupCol == 0) {
      clearArpPendingState();
      perfReleaseAllSounding();
      perfArtic = (uint8_t)(((int)perfArtic + delta + PERF_ARTIC_COUNT) % PERF_ARTIC_COUNT);
      if (groupLatched && activeGroupCount > 0) {
        triggerArticulatedGroup(activeGroupNotes, activeGroupCount);
      }
    } else if (setupCol == 1) {
      if (perfArtic == PERF_ARTIC_DIRECT) {
        perfArpChangeWait = !perfArpChangeWait;
      } else {
        int mod = isPerfArticArp(perfArtic) ? (int)ARP_SHAPE_COUNT : (int)STRUM_SHAPE_COUNT;
        perfShape = (uint8_t)(((int)perfShape + delta + mod) % mod);
      }
    } else if (setupCol == 2) {
      if (isPerfArticArp(perfArtic)) {
        perfArpRate = (uint8_t)constrain((int)perfArpRate + delta, 0, (int)ARP_RATE_COUNT - 1);
        if ((groupPhysicallyHeld || groupLatched) && activeGroupCount > 0) {
          uint32_t tk = currentArpTick();
          uint32_t newStep = ARP_RATE_TICKS[perfArpRate % ARP_RATE_COUNT];
          uint32_t nextGrid = ((tk / newStep) + 1u) * newStep;
          if (arpNextStepTick > nextGrid) arpNextStepTick = nextGrid;
          if (arpStepGateOn && arpGateOffTick >= arpNextStepTick) {
            arpGateOffTick = (arpNextStepTick > 2u) ? (arpNextStepTick - 2u) : tk;
          }
        }
      } else if (perfArtic == PERF_ARTIC_STRUM) {
        int strumStep = (dx != 0) ? (dx * 5) : (dy * 25);
        perfStrumMs = (uint16_t)constrain((int)perfStrumMs + strumStep, 5, 500);
      } else {
        perfGatePct = (uint8_t)constrain((int)perfGatePct + delta * 5, 20, 95);
      }
    } else if (setupCol == 3) {
      perfLatch = !perfLatch;
      if (!perfLatch && !groupPhysicallyHeld) {
        midiPerfStopAll();
      }
    }
  }
  invalidateMidiPerfOverlayCache();
  uiForceRedraw();
}

FLASHMEM void midiPerfSetupReset() {
  if (setupRow == 0) {
    if (setupCol == 0) {
      midiPerfStopAll();
      perfMode = PERF_MODE_COMPASS;
      resetVoiceLeadRepeatState(true);
    } else if (setupCol == 1) {
      midiPerfStopAll();
      perfTarget = defaultPerfTargetForPage(currentPage());
    } else if (setupCol == 2) {
      int8_t prevOct = perfOctave;
      perfOctave = PERF_DEFAULT_OCTAVE;
      musicResetVoiceLead(perfVLeadState);
      if (perfOctave != prevOct) {
        shiftActiveNoteOrSmpOctave((int)perfOctave - (int)prevOct);
      }
      refreshActivePerfChordIfAny();
    } else if (setupCol == 3) {
      perfVel = 100;
    }
  } else if (setupRow == 1) {
    if (setupCol == 0) { musicSetRoot(0); musicResetVoiceLead(perfVLeadState); refreshActivePerfChordIfAny(); }
    else if (setupCol == 1) { musicSetScale(SCALE_MAJOR); musicResetVoiceLead(perfVLeadState); refreshActivePerfChordIfAny(); }
    else if (setupCol == 2) { perfFlavor = CHORD_FLAVOR_TRIAD; musicResetVoiceLead(perfVLeadState); refreshActivePerfChordIfAny(); }
    else if (setupCol == 3) { perfInvMode = PERF_INV_ROOT; musicResetVoiceLead(perfVLeadState); refreshActivePerfChordIfAny(); }
  } else if (setupRow == 2) {
    if (setupCol == 0) {
      clearArpPendingState();
      perfReleaseAllSounding();
      perfArtic = PERF_ARTIC_DIRECT;
      if (groupLatched && activeGroupCount > 0) {
        triggerArticulatedGroup(activeGroupNotes, activeGroupCount);
      }
    }
    else if (setupCol == 1) {
      if (perfArtic == PERF_ARTIC_DIRECT) perfArpChangeWait = false;
      else perfShape = 0;
    }
    else if (setupCol == 2) {
      if (isPerfArticArp(perfArtic)) perfArpRate = 6;
      else if (perfArtic == PERF_ARTIC_STRUM) perfStrumMs = 100;
      else perfGatePct = 65;
    } else if (setupCol == 3) {
      perfLatch = false;
      midiPerfStopAll();
    }
  }
  invalidateMidiPerfOverlayCache();
  uiForceRedraw();
}

FLASHMEM void midiPerfPlayLiveAdjust(int dx, int dy) {
  if (!perfOpen || perfSetupMode || perfMode == PERF_MODE_TAPE_DUB) return;
  bool changed = false;

  if (dx != 0 && (perfMode == PERF_MODE_COMPASS || perfMode == PERF_MODE_6PAD_CHORD)) {
    uint8_t nextInv = perfInvMode;
    if (perfInvMode <= PERF_INV_POS2) {
      nextInv = (uint8_t)constrain((int)perfInvMode + dx, (int)PERF_INV_NEG2, (int)PERF_INV_POS2);
    } else {
      nextInv = (dx < 0) ? PERF_INV_DROP2 : PERF_INV_LIFT2;
    }
    if (nextInv != perfInvMode) {
      perfInvMode = nextInv;
      musicResetVoiceLead(perfVLeadState);
      changed = true;
    }
  }

  if (dy != 0) {
    if (perfMode == PERF_MODE_COMPASS || perfMode == PERF_MODE_6PAD_CHORD) {
      int step = (dy > 0) ? 1 : -1;
      perfFlavor = (uint8_t)(((int)perfFlavor + step + CHORD_FLAVOR_COUNT) % CHORD_FLAVOR_COUNT);
      musicResetVoiceLead(perfVLeadState);
      changed = true;
    } else {
      int8_t nextOct = (int8_t)constrain((int)perfOctave + dy, 1, 6);
      if (nextOct != perfOctave) {
        int octDiff = (int)nextOct - (int)perfOctave;
        perfOctave = nextOct;
        musicResetVoiceLead(perfVLeadState);
        shiftActiveNoteOrSmpOctave(octDiff);
        changed = true;
      }
    }
  }

  if (changed) {
    if (perfMode == PERF_MODE_COMPASS || perfMode == PERF_MODE_6PAD_CHORD) {
      refreshActivePerfChordIfAny();
    }
    invalidateMidiPerfOverlayCache();
    uiForceRedraw();
  }
}

FLASHMEM void midiPerfPlayResetVoiceLead() {
  if (!perfOpen || perfSetupMode) return;
  playConsumedOpt = true;
  if (perfMode == PERF_MODE_COMPASS || perfMode == PERF_MODE_6PAD_CHORD) {
    perfInvMode = PERF_INV_VLEAD;
    musicResetVoiceLead(perfVLeadState);
    refreshActivePerfChordIfAny();
    invalidateMidiPerfOverlayCache();
    uiShowToast("V.LEAD HOME", 900);
    uiForceRedraw();
  }
}

FLASHMEM void midiPerfOnTransportRewind() {
  if (dubHeldMask & (1u << 0)) {
    applyDubPadState(0, false, false);
    dubHeldMask &= (uint8_t)~(1u << 0);
    dubIntenseMask &= (uint8_t)~(1u << 0);
    if (dubHeldMask == 0) dubSnap.active = false;
  }
  if (!groupPhysicallyHeld && !groupLatched) {
    musicResetVoiceLead(perfVLeadState);
  }
}

FLASHMEM void midiPerfHandleKeys(uint8_t pressed, uint8_t released, uint8_t now, uint32_t ms) {
  (void)released;
  if (!perfOpen || perfSetupMode) return;
  constexpr uint8_t DIR_MASK = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;
  playConsumedDirMask &= (now & DIR_MASK);
  if (!(now & BTN_OPT)) {
    playConsumedOpt = false;
  }
  if (now & BTN_PLAY) {
    playConsumedDirMask |= (now & DIR_MASK);
  }
  if (perfMode == PERF_MODE_COMPASS) {
    handleCompassPlayInput(now, ms);
  } else if (perfMode == PERF_MODE_TAPE_DUB) {
    handleDubPerformPlayInput(pressed, now);
  } else {
    handleSixPadPlayInput(pressed, released, now);
  }
}

FLASHMEM static void drawSetupGridRow(int rowIdx, int y, bool full) {
  const int ovX = SX(6), ovW = SX(308), rowH = SY(24);
  const int gap = SX(4);
  const int cellW = (ovW - 3 * gap) / 4;

  const char *lbl[4] = {"", "", "", ""};
  char val[4][14] = {};

  if (rowIdx == 0) {
    lbl[0] = "MODE";   snprintf(val[0], sizeof(val[0]), "%s", PERF_MODE_SHORT[perfMode % PERF_MODE_COUNT]);
    lbl[1] = "TARGET";
    if (perfTarget < NUM_MIDI_TRACKS) snprintf(val[1], sizeof(val[1]), "M%02u", (unsigned)(perfTarget + 1));
    else                              snprintf(val[1], sizeof(val[1]), "I%02u", (unsigned)(perfTarget - NUM_MIDI_TRACKS + 1));
    lbl[2] = "OCTAVE"; snprintf(val[2], sizeof(val[2]), "OCT %d", (int)perfOctave);
    lbl[3] = "VELOC";  snprintf(val[3], sizeof(val[3]), "%u", (unsigned)perfVel);
  } else if (rowIdx == 1) {
    const uint8_t curR = musicRoot(), curS = musicScale();
    lbl[0] = "ROOT";   snprintf(val[0], sizeof(val[0]), "%s", musicKeyNoteName(curR, curR, curS));
    lbl[1] = "SCALE";  snprintf(val[1], sizeof(val[1]), "%s", musicScaleShortName(curS));
    lbl[2] = "VOICING";snprintf(val[2], sizeof(val[2]), "%s", musicChordFlavorName(perfFlavor));
    lbl[3] = "INVERT"; snprintf(val[3], sizeof(val[3]), "%s", musicPerfInvName(perfInvMode));
  } else {
    lbl[0] = "ARTIC";  snprintf(val[0], sizeof(val[0]), "%s", PERF_ARTIC_NAMES[perfArtic % PERF_ARTIC_COUNT]);
    if (isPerfArticArp(perfArtic)) {
      lbl[1] = "SHAPE";
      snprintf(val[1], sizeof(val[1]), "%s", ARP_SHAPE_NAMES[perfShape % ARP_SHAPE_COUNT]);
    } else if (perfArtic == PERF_ARTIC_STRUM) {
      lbl[1] = "SHAPE";
      snprintf(val[1], sizeof(val[1]), "%s", STRUM_SHAPE_NAMES[perfShape % STRUM_SHAPE_COUNT]);
    } else {
      lbl[1] = "ARP CHNG";
      snprintf(val[1], sizeof(val[1]), "%s", perfArpChangeWait ? "WAIT" : "INTRUPT");
    }

    if (isPerfArticArp(perfArtic)) {
      lbl[2] = "RATE";     snprintf(val[2], sizeof(val[2]), "%s", ARP_RATE_NAMES[perfArpRate % ARP_RATE_COUNT]);
    } else if (perfArtic == PERF_ARTIC_STRUM) {
      lbl[2] = "SPREAD";   snprintf(val[2], sizeof(val[2]), "%ums", (unsigned)perfStrumMs);
    } else {
      lbl[2] = "ARP GATE"; snprintf(val[2], sizeof(val[2]), "%u%%", (unsigned)perfGatePct);
    }
    lbl[3] = "LATCH";  snprintf(val[3], sizeof(val[3]), "%s", perfLatch ? "ON" : "OFF");
  }

  uint64_t hk = hashInit();
  hk = hashMix(hk, (uint64_t)rowIdx | ((uint64_t)setupRow << 8) | ((uint64_t)setupCol << 16) | ((uint64_t)inputEditHeld() << 24));
  for (int c = 0; c < 4; c++) {
    hk = hashStr(hk, lbl[c]);
    hk = hashStr(hk, val[c]);
  }
  const int bandIdx = rowIdx;
  if (!full && hk == prevPerfBandKey[bandIdx]) return;
  prevPerfBandKey[bandIdx] = hk;

  Surface s(ovW, rowH);
  s.fillRect(0, 0, ovW, rowH, BG);
  for (int c = 0; c < 4; c++) {
    const int cx = c * (cellW + gap);
    const int cw = (c == 3) ? (ovW - cx) : cellW;
    const bool sel = (setupRow == rowIdx && setupCol == c);
    const bool ed  = sel && inputEditHeld();
    uint16_t bg = sel ? DARK : PANEL;
    uint16_t bd = sel ? (ed ? ACCENT : COLOR_MIDI) : MID;
    s.fillRect(cx, 0, cw, rowH, bd);
    s.fillRect(cx + 1, 1, cw - 2, rowH - 2, bg);
    s.drawText(cx + SX(3), SY(2), lbl[c], sel ? LIGHT : DIM);
    int vw = textWidth(val[c]);
    s.drawText(cx + max(SX(3), cw - SX(3) - vw), SY(12), val[c], sel ? INK : COLOR_MIDI);
  }
  s.blit(ovX, y);
}

FLASHMEM static void drawPerfPadCell(Surface &s, int x, int w, int rowH,
                                     const char *tag, const char *rom, const char *rawVal,
                                     bool sel, bool hot, bool shiftHeld, bool isExit,
                                     bool shiftBorder = true) {
  char val[16];
  snprintf(val, sizeof(val), "%s", rawVal ? rawVal : "");
  bool hasRom = (!isExit && rom && rom[0] != '\0');
  int tw = textWidth(tag);
  int rw = hasRom ? textWidth(rom) : 0;
  int maxValW = hasRom ? (w - tw - rw - SX(12)) : (w - tw - SX(9));
  if (textWidth(val) > maxValW) {
    char *maj = nullptr;
    for (int i = 0; val[i] != '\0'; i++) {
      if (val[i] == 'M' && val[i + 1] == 'a' && val[i + 2] == 'j') {
        maj = &val[i];
        break;
      }
    }
    if (maj) memmove(maj + 1, maj + 3, strlen(maj + 3) + 1); // "EbMaj7" -> "EbM7"
  }
  while (textWidth(val) > maxValW && strlen(val) > 2) {
    val[strlen(val) - 1] = '\0';
  }

  uint16_t bg  = isExit ? COLOR_REC_DIM : (hot ? (shiftHeld ? COLOR_WARN : COLOR_MIDI) : (sel ? DARK : PANEL));
  uint16_t bd  = isExit ? COLOR_REC     : (hot ? INK : (sel ? COLOR_MIDI : ((shiftBorder && shiftHeld) ? COLOR_WARN : MID)));
  uint16_t tFg = hot ? BG : (sel ? LIGHT : DIM);
  uint16_t rFg = hot ? BG : (shiftHeld ? COLOR_WARN : COLOR_MIDI);
  uint16_t vFg = isExit ? COLOR_REC : (hot ? BG : (hasRom ? (sel ? INK : ACCENT) : INK));

  s.fillRect(x, 0, w, rowH, bd);
  s.fillRect(x + 1, 1, w - 2, rowH - 2, bg);
  int tx = x + SX(3);
  int ty = TY(rowH);
  s.drawText(tx, ty, tag, tFg);
  int vw = textWidth(val);
  int vx = x + max(SX(18), w - SX(3) - vw);
  if (hasRom) {
    int leftEnd = tx + tw;
    int rx = max(leftEnd + SX(3), (leftEnd + vx - rw) / 2);
    s.drawText(rx, ty, rom, rFg);
  }
  s.drawText(vx, ty, val, vFg);
}

FLASHMEM static void drawCompassRow(int rowIdx, int y, bool shiftHeld, bool full) {
  // 3x3 Compass rows:
  // Row 0: [7: LU] [0: U ] [-1: INFO]
  // Row 1: [6: L ] [1: UD] [ 2: R   ]
  // Row 2: [5: LD] [4: D ] [ 3: RD  ]
  const int ovX = SX(6), ovW = SX(308), rowH = SY(24);
  const int gap = SX(4);
  const int colW = (ovW - 2 * gap) / 3;
  const bool gated = (prevCompassTrigMask != 0) || groupLatched;

  uint64_t hk = hashInit();
  hk = hashMix(hk, (uint64_t)(10 + rowIdx) | ((uint64_t)compassSelectedSlot << 8) |
                   ((uint64_t)shiftHeld << 16) | ((uint64_t)gated << 17) |
                   ((uint64_t)musicRoot() << 20) | ((uint64_t)musicScale() << 25) |
                   ((uint64_t)perfFlavor << 32) | ((uint64_t)perfOctave << 40));
  hk = hashMix(hk, (uint64_t)perfInvMode |
                   ((uint64_t)(uint8_t)(activeCompassHarmonySlot + 2) << 8) |
                   ((uint64_t)activeCompassHarmonyBorr << 16));
  if (rowIdx == 0) {
    hk = hashStr(hk, PERF_ARTIC_NAMES[perfArtic % PERF_ARTIC_COUNT]);
  }
  const int bandIdx = rowIdx;
  if (!full && hk == prevPerfBandKey[bandIdx]) return;
  prevPerfBandKey[bandIdx] = hk;

  Surface s(ovW, rowH);
  s.fillRect(0, 0, ovW, rowH, BG);

  for (int c = 0; c < 3; c++) {
    const int cx = c * (colW + gap);
    const int cw = (c == 2) ? (ovW - cx) : colW;
    const int slot = COMPASS_GRID_SLOTS[rowIdx][c];

    if (slot < 0) {
      // Top-right info box showing active Flavor + Inversion (top) and Articulator (bottom)
      s.fillRect(cx, 0, cw, rowH, DARK);
      const char *flvStr = musicChordFlavorName(perfFlavor);
      const char *invTag = musicPerfInvShortTag(perfInvMode);
      char topHub[16];
      if (invTag[0] != '\0') snprintf(topHub, sizeof(topHub), "%s %s", flvStr, invTag);
      else                   snprintf(topHub, sizeof(topHub), "%s", flvStr);
      const char *artStr = PERF_ARTIC_NAMES[perfArtic % PERF_ARTIC_COUNT];
      uint16_t topCol = shiftHeld ? COLOR_WARN : ((invTag[0] != '\0') ? COLOR_MIDI : LIGHT);
      s.drawText(cx + max(2, (cw - textWidth(topHub)) / 2), SY(2), topHub, topCol);
      s.drawText(cx + max(2, (cw - textWidth(artStr)) / 2), SY(13), artStr, shiftHeld ? COLOR_WARN : DIM);
      continue;
    }

    int deg = COMPASS_DIR_DEGREE[slot];
    BuiltChord bc;
    musicBuildDegreeChord(deg, perfOctave, musicRoot(), musicScale(),
                          perfFlavor, shiftHeld, false, false, nullptr, bc);

    const bool sel = (compassSelectedSlot == slot);
    const bool hot = gated && (activeCompassHarmonySlot == slot) && (activeCompassHarmonyBorr == shiftHeld);
    drawPerfPadCell(s, cx, cw, rowH, COMPASS_DIR_TAGS[slot & 7], bc.roman, bc.label,
                    sel, hot, shiftHeld, false, false);
  }
  s.blit(ovX, y);
}

FLASHMEM static void formatSixPadCell(int padIdx, bool shiftHeld,
                                      char *outTag, size_t tagSz,
                                      char *outRom, size_t romSz,
                                      char *outVal, size_t valSz) {
  snprintf(outTag, tagSz, "%s", PAD_TAGS[padIdx]);
  outRom[0] = '\0';

  if (perfMode == PERF_MODE_TAPE_DUB) {
    snprintf(outVal, valSz, "%s", shiftHeld ? DUB_PAD_SHIFT_NAMES[padIdx] : DUB_PAD_NAMES[padIdx]);
    return;
  }

  if (perfMode == PERF_MODE_6PAD_CHORD) {
    int deg = 0;
    bool borr = false;
    resolveSixChordPad(padIdx, shiftHeld, deg, borr);
    BuiltChord bc;
    musicBuildDegreeChord(deg, perfOctave, musicRoot(), musicScale(),
                          perfFlavor, borr, false, false, nullptr, bc);
    snprintf(outRom, romSz, "%s", bc.roman);
    snprintf(outVal, valSz, "%s", bc.label);
    return;
  }

  resolveSixNoteOrSmpPad(padIdx, shiftHeld, outVal, valSz);
}

FLASHMEM static void drawSixPadRow(int rowIdx, int y, bool shiftHeld, bool full) {
  // Spatial M8 D-Pad + Action button layout across 3 rows:
  // Row 0:      [ 1: UP ]          [ 4: OPT ] [ 5: EDIT ]
  // Row 1: [ 0: LEFT ] [ 2: RIGHT ]   [ BANK / MODE INFO ]
  // Row 2:     [ 3: DOWN ]            [ VOICING / ARTIC  ]
  const int ovX = SX(6), ovW = SX(308), rowH = SY(24);
  const int dpadW = SX(86);
  const bool isDubMode = (perfMode == PERF_MODE_TAPE_DUB);
  const int optX  = SX(136), optW = isDubMode ? SX(75) : SX(84);
  const int edtX  = optX + optW + SX(4), edtW = ovW - edtX;
  const int infoX = SX(180), infoW = ovW - infoX;

  uint64_t hk = hashInit();
  hk = hashMix(hk, (uint64_t)(20 + rowIdx) | ((uint64_t)perfMode << 8) |
                   ((uint64_t)shiftHeld << 12) |
                   ((uint64_t)(lastActivePadIdx + 2) << 16) |
                   ((uint64_t)musicRoot() << 24) | ((uint64_t)musicScale() << 29) |
                   ((uint64_t)perfFlavor << 35) | ((uint64_t)perfOctave << 40) |
                   ((uint64_t)perfTarget << 46));
  hk = hashMix(hk, (uint64_t)perfInvMode | ((uint64_t)perfArtic << 8) |
                   ((uint64_t)dubHeldMask << 16) | ((uint64_t)dubIntenseMask << 24) |
                   ((uint64_t)anyTrackArmed() << 32) | ((uint64_t)perfLatch << 33));
  for (int p = 0; p < PAD_COUNT; p++) {
    hk = hashMix(hk, (uint64_t)(uint8_t)(padHeldNote[p] + 2));
  }
  int smpInstForHash = (perfMode == PERF_MODE_6PAD_SMP) ? resolvedSamplerInstForTarget(perfTarget) : -1;
  if (smpInstForHash >= 0) {
    hk = hashMix(hk, samplerKeyMask(smpInstForHash));
    for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
      hk = hashMix(hk, (uint64_t)(uint8_t)(samplerGet6PadKey(smpInstForHash, b) + 2));
    }
  }
  const int bandIdx = rowIdx;
  if (!full && hk == prevPerfBandKey[bandIdx]) return;
  prevPerfBandKey[bandIdx] = hk;

  Surface s(ovW, rowH);
  s.fillRect(0, 0, ovW, rowH, BG);

  auto drawPadBox = [&](int padIdx, int x, int w) FLASHMEM {
    const bool dubHot = isDubMode && ((dubHeldMask & (1u << padIdx)) != 0);
    const bool dubIntense = isDubMode && ((dubIntenseMask & (1u << padIdx)) != 0);
    const bool labelShift = (dubHot && !shiftHeld) ? dubIntense : shiftHeld;
    char tag[8], rom[10], val[16];
    formatSixPadCell(padIdx, labelShift, tag, sizeof(tag), rom, sizeof(rom), val, sizeof(val));
    bool assigned = (val[0] != '\0');
    bool hot = isDubMode
                   ? dubHot
                   : (assigned && ((padHeldNote[padIdx] >= 0) ||
                                   (lastActivePadIdx == padIdx && (groupPhysicallyHeld || groupLatched))));
    bool padShift = dubHot ? dubIntense : shiftHeld;
    drawPerfPadCell(s, x, w, rowH, tag, rom, val, false, hot, padShift, false);
  };

  if (rowIdx == 0) {
    drawPadBox(1, SX(45), dpadW);              // UP centered above L/R
    drawPadBox(4, optX, optW);                 // OPT (wider)
    drawPadBox(5, edtX, edtW);                 // EDIT (wider)
  } else if (rowIdx == 1) {
    drawPadBox(0, 0, dpadW);                   // LEFT
    drawPadBox(2, dpadW + SX(4), dpadW);       // RIGHT
    s.fillRect(infoX, 0, infoW, rowH, DARK);
    const char *bankStr = shiftHeld
                              ? ((perfMode == PERF_MODE_TAPE_DUB)   ? "SHIFT:INTENSE"
                                 : (perfMode == PERF_MODE_6PAD_CHORD) ? "SHIFT:BORROWED"
                                                                      : "SHIFT:BANK2")
                              : PERF_MODE_SHORT[perfMode % PERF_MODE_COUNT];
    s.drawText(infoX + SX(5), TY(rowH), bankStr, shiftHeld ? COLOR_WARN : ACCENT);
  } else {
    drawPadBox(3, SX(45), dpadW);              // DOWN centered below L/R
    s.fillRect(infoX, 0, infoW, rowH, DARK);
    if (perfMode == PERF_MODE_TAPE_DUB) {
      const char *subTxt = anyTrackArmed() ? "REC: BRK/STUT OFF"
                                           : (perfLatch ? "LATCH" : "MOMENTARY");
      s.drawText(infoX + SX(5), TY(rowH), subTxt, anyTrackArmed() ? COLOR_WARN : LIGHT);
    } else if (perfMode == PERF_MODE_6PAD_CHORD) {
      const char *flvStr = musicChordFlavorName(perfFlavor);
      const char *invStr = musicPerfInvName(perfInvMode);
      const char *artStr = PERF_ARTIC_NAMES[perfArtic % PERF_ARTIC_COUNT];
      char octStr[10];
      snprintf(octStr, sizeof(octStr), "OCT %d", (int)perfOctave);
      int flvW = textWidth(flvStr);
      int iw = textWidth(invStr);
      if (SX(5) + flvW + SX(4) + iw > infoW - SX(5)) {
        invStr = (perfInvMode == PERF_INV_ROOT) ? "ROOT" : musicPerfInvShortTag(perfInvMode);
        iw = textWidth(invStr);
      }
      s.drawText(infoX + SX(5), SY(2), flvStr, LIGHT);
      s.drawText(infoX + max(SX(5) + flvW + SX(4), infoW - SX(5) - iw), SY(2), invStr,
                 (perfInvMode == PERF_INV_ROOT) ? DIM : COLOR_MIDI);
      s.drawText(infoX + SX(5), SY(12), octStr, DIM);
      int aw = textWidth(artStr);
      s.drawText(infoX + max(SX(50), infoW - SX(5) - aw), SY(12), artStr, LIGHT);
    } else {
      uint8_t dispArtic = (perfArtic == PERF_ARTIC_STRUM) ? (uint8_t)PERF_ARTIC_DIRECT : perfArtic;
      char artTxt[24];
      snprintf(artTxt, sizeof(artTxt), "OCT %d | %s",
               (int)perfOctave, PERF_ARTIC_NAMES[dispArtic % PERF_ARTIC_COUNT]);
      if (SX(5) + textWidth(artTxt) > infoW - SX(4)) {
        snprintf(artTxt, sizeof(artTxt), "OCT%d | %s",
                 (int)perfOctave, PERF_ARTIC_NAMES[dispArtic % PERF_ARTIC_COUNT]);
      }
      s.drawText(infoX + SX(5), TY(rowH), artTxt, LIGHT);
    }
  }
  s.blit(ovX, y);
}

FLASHMEM void drawMidiPerfOverlay(bool full) {
  if (!perfOpen) return;

  const int ovX = SX(6), ovW = SX(308);
  const bool shiftHeld = inputShiftHeld() && !perfSetupMode;

  // Bands 0..2: 3-Row Interactive Deck (Setup Grid, Harmonic Compass, or 6-Pad Matrix)
  for (int r = 0; r < 3; r++) {
    const int ry = SY(30) + r * SY(29);
    if (perfSetupMode) {
      drawSetupGridRow(r, ry, full);
    } else if (perfMode == PERF_MODE_COMPASS) {
      drawCompassRow(r, ry, shiftHeld, full);
    } else {
      drawSixPadRow(r, ry, shiftHeld, full);
    }
    keepStreaming();
  }

  // Band 3: Musical Context & Trigger Legend Strip (y = SY(120), h = SY(22))
  {
    const int y3 = SY(120), h3 = SY(22);
    char ctxStr[56];
    const uint8_t curR = musicRoot(), curS = musicScale();
    const char *keyRName = musicKeyNoteName(curR, curR, curS);
    const bool isNoteOrSmp = (perfMode == PERF_MODE_6PAD_NOTE || perfMode == PERF_MODE_6PAD_SMP);
    const uint8_t effArtic = (!perfSetupMode && isNoteOrSmp && perfArtic == PERF_ARTIC_STRUM)
                                 ? (uint8_t)PERF_ARTIC_DIRECT
                                 : perfArtic;
    const bool isDubPlay = (perfMode == PERF_MODE_TAPE_DUB && !perfSetupMode);
    if (isDubPlay) {
      char spdLbl[16];
      appFormatPlaybackSpeedLabel(spdLbl, sizeof(spdLbl), true);
      snprintf(ctxStr, sizeof(ctxStr), "SPD:%s | MTR:%s | OX:%s",
               spdLbl, appTapeMotorModeLabel(transport.motorMode), tapeBoxLabel(false));
    } else if (perfMode == PERF_MODE_COMPASS && !perfSetupMode) {
      snprintf(ctxStr, sizeof(ctxStr), "%s %s OCT%d | OPT:BASS  EDT:CHORD",
               keyRName, musicScaleShortName(curS), (int)perfOctave);
    } else {
      if (isPerfArticArp(effArtic)) {
        const char *artName = PERF_ARTIC_NAMES[effArtic % PERF_ARTIC_COUNT];
        const uint8_t sh = perfShape % ARP_SHAPE_COUNT;
        const char *shName = ARP_SHAPE_NAMES[sh];
        snprintf(ctxStr, sizeof(ctxStr), "%s %s | OCT%d | %s %s %s",
                 keyRName, musicScaleShortName(curS),
                 (int)perfOctave, artName, shName,
                 ARP_RATE_NAMES[perfArpRate % ARP_RATE_COUNT]);
        if (textWidth(ctxStr) > ovW - SX(8)) {
          snprintf(ctxStr, sizeof(ctxStr), "%s %s OCT%d | %s %s %s",
                   keyRName, musicScaleShortName(curS),
                   (int)perfOctave, artName, shName,
                   ARP_RATE_NAMES[perfArpRate % ARP_RATE_COUNT]);
        }
        if (textWidth(ctxStr) > ovW - SX(8)) {
          const char *shortSh = (sh == ARP_SHAPE_CONVERGE) ? "CONV"
                              : (sh == ARP_SHAPE_DIVERGE)  ? "DIVG"
                                                           : shName;
          snprintf(ctxStr, sizeof(ctxStr), "%s %s OCT%d | %s %s %s",
                   keyRName, musicScaleShortName(curS),
                   (int)perfOctave, artName, shortSh,
                   ARP_RATE_NAMES[perfArpRate % ARP_RATE_COUNT]);
        }
      } else if (effArtic == PERF_ARTIC_STRUM) {
        snprintf(ctxStr, sizeof(ctxStr), "%s %s | OCT%d | STRUM %s %ums",
                 keyRName, musicScaleShortName(curS),
                 (int)perfOctave, STRUM_SHAPE_NAMES[perfShape % STRUM_SHAPE_COUNT], (unsigned)perfStrumMs);
      } else if (!perfSetupMode && isNoteOrSmp) {
        snprintf(ctxStr, sizeof(ctxStr), "%s %s | OCT%d | VEL %u | DIRECT",
                 keyRName, musicScaleShortName(curS),
                 (int)perfOctave, (unsigned)perfVel);
      } else {
        snprintf(ctxStr, sizeof(ctxStr), "%s %s | OCT%d | VEL %u | %s",
                 keyRName, musicScaleShortName(curS),
                 (int)perfOctave, (unsigned)perfVel, musicPerfInvName(perfInvMode));
      }
    }

    const bool dubBrake = isDubPlay && transport.tapeBrakeHeld;
    uint64_t hk = hashStr(hashInit(), ctxStr);
    hk = hashMix(hk, (uint64_t)isDubPlay | ((uint64_t)dubBrake << 1));
    if (full || hk != prevPerfBandKey[3]) {
      prevPerfBandKey[3] = hk;
      Surface s(ovW, h3);
      s.drawBox(DARK, MID);
      int tw = textWidth(ctxStr);
      s.drawText(max(SX(4), (ovW - tw) / 2), TY(h3), ctxStr, dubBrake ? COLOR_WARN : LIGHT);
      s.blit(ovX, y3);
    }
  }

  // Bands 4 & 5: Empty on 6-DUB Play, or 3-Octave Mini-Keyboard Visualizer
  if (perfMode == PERF_MODE_TAPE_DUB && !perfSetupMode) {
    constexpr uint64_t DUB_EMPTY_BAND_KEY = 0x6D0B4500ULL;
    for (int b = 4; b <= 5; b++) {
      if (full || prevPerfBandKey[b] != DUB_EMPTY_BAND_KEY) {
        prevPerfBandKey[b] = DUB_EMPTY_BAND_KEY;
        Surface s(ovW, SY(24));
        s.fillRect(0, 0, ovW, SY(24), BG);
        s.blit(ovX, SY(150) + (b - 4) * SY(24));
      }
    }
  } else {
    int centerOct = (int)perfOctave;
    if (perfMode == PERF_MODE_6PAD_SMP) {
      int smpInst = resolvedSamplerInstForTarget(perfTarget);
      if (smpInst >= 0) {
        int minK = SAMPLER_NUM_KEYS, maxK = -1;
        int octShift = ((int)perfOctave - (int)PERF_DEFAULT_OCTAVE) * 12;
        for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
          int ak = samplerGet6PadKey(smpInst, b);
          if (ak >= 0 && ak < SAMPLER_NUM_KEYS) {
            int sk = constrain(ak + octShift, 0, SAMPLER_NUM_KEYS - 1);
            if (sk < minK) minK = sk;
            if (sk > maxK) maxK = sk;
          }
        }
        if (maxK >= minK) {
          int midMidi = (int)SAMPLER_BASE_NOTE + (minK + maxK) / 2;
          centerOct = (midMidi / 12) - 1;
        }
      }
    }
    int startOct = constrain(centerOct - 1, 0, 5);
    int baseMidi = (startOct + 1) * 12; // 36 semitones: [centerOct-1 .. centerOct+1]
    // If actively sounding notes spill outside [baseMidi, baseMidi + 35] (e.g. high roots/inversions),
    // shift by 12-semitone octaves so active notes stay centered and visible.
    if ((soundingMask[0] | soundingMask[1] | soundingMask[2] | soundingMask[3]) != 0) {
      int minSnd = 128, maxSnd = -1;
      for (int n = 0; n < 128; n++) {
        if (soundingMask[n >> 5] & (1u << (n & 31))) {
          if (n < minSnd) minSnd = n;
          if (n > maxSnd) maxSnd = n;
        }
      }
      if (maxSnd >= minSnd && (minSnd < baseMidi || maxSnd > baseMidi + 35)) {
        int sndCenterOct = (((minSnd + maxSnd) / 2) / 12) - 1;
        startOct = constrain(sndCenterOct - 1, 0, 5);
        baseMidi = (startOct + 1) * 12;
      }
    }
    const uint8_t root = musicRoot();
    const uint8_t scl  = musicScale();

    for (int half = 0; half < 2; half++) {
      const int bandIdx = 4 + half;
      const int ky = SY(150) + half * SY(24);
      const int kh = SY(24);

      uint64_t hk = hashInit();
      hk = hashMix(hk, (uint64_t)half | ((uint64_t)baseMidi << 4) |
                       ((uint64_t)root << 12) | ((uint64_t)scl << 18));
      hk = hashMix(hk, (uint64_t)soundingMask[0] | ((uint64_t)soundingMask[1] << 32));
      hk = hashMix(hk, (uint64_t)soundingMask[2] | ((uint64_t)soundingMask[3] << 32));
      if (!full && hk == prevPerfBandKey[bandIdx]) continue;
      prevPerfBandKey[bandIdx] = hk;

      Surface s(ovW, kh);
      s.fillRect(0, 0, ovW, kh, MID);
      const int numWhite = 21;
      const int innerW = ovW - 2;

      // White keys
      for (int w = 0; w < numWhite; w++) {
        int x0 = 1 + (w * innerW) / numWhite;
        int x1 = 1 + ((w + 1) * innerW) / numWhite;
        int kw = max(1, x1 - x0 - 1);
        uint8_t midiN = (uint8_t)constrain(baseMidi + (w / 7) * 12 + MINI_KB_WHITE_OFFS[w % 7], 0, 127);
        bool onNow = isSounding(midiN);
        bool inScl = musicNoteInScale(midiN, root, scl);
        uint16_t kCol = onNow ? ACCENT
                      : inScl ? blend565(LIGHT, PANEL, 195)
                              : DARK;
        int yTop = (half == 0) ? 1 : 0;
        int yH   = (half == 1) ? (kh - 1) : kh;
        s.fillRect(x0, yTop, kw, yH, kCol);
      }

      // Black keys (drawn in top half)
      if (half == 0) {
        const int bkW = max(SX(6), innerW / 32);
        for (int w = 0; w < numWhite; w++) {
          int bSemi = MINI_KB_BLACK_AFTER_WHITE[w % 7];
          if (bSemi < 0) continue;
          uint8_t midiN = (uint8_t)constrain(baseMidi + (w / 7) * 12 + bSemi, 0, 127);
          bool onNow = isSounding(midiN);
          bool inScl = musicNoteInScale(midiN, root, scl);
          int seamX = 1 + ((w + 1) * innerW) / numWhite;
          int bx = seamX - bkW / 2;
          s.fillRect(bx - 1, 1, bkW + 2, kh - 1, BG);
          uint16_t bCol = onNow ? COLOR_MIDI : (inScl ? GREY_12 : BG);
          s.fillRect(bx, 1, bkW, kh - 2, bCol);
        }
      }
      s.blit(ovX, ky);
    }
  }
  keepStreaming();

  // Band 6: Bottom Shortcut Hint Bar (y = SY(206), h = SY(22))
  {
    const int y6 = SY(206), h6 = SY(22);
    const char *hint = perfSetupMode
                           ? "2xSHIFT:PLAY   SHIFT+OPT:EXIT"
                           : (perfMode == PERF_MODE_COMPASS)
                                 ? "SHIFT:ALT  2xSHIFT:SETUP  SHIFT+OPT:EXIT"
                                 : "SHIFT:ALT  2xSHIFT:SETUP  (EXIT IN SETUP)";
    if (textWidth(hint) > ovW - SX(8)) {
      hint = "SHIFT:ALT 2xSHIFT:SETUP (EXIT IN SETUP)";
    }
    uint64_t hk = hashStr(hashInit(), hint);
    if (full || hk != prevPerfBandKey[6]) {
      prevPerfBandKey[6] = hk;
      Surface s(ovW, h6);
      s.drawBox(PANEL, DARK);
      int tw = textWidth(hint);
      s.drawText(max(SX(3), (ovW - tw) / 2), TY(h6), hint, DIM);
      s.blit(ovX, y6);
    }
  }
}
