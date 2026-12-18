// midi_seq.cpp — 8-Track Linear MIDI Recorder & Sequencer
#include "midi_seq.h"
#include "midi_in.h"
#include "midi_map.h"
#include "instruments.h"
#include "inst_sampler.h"
#include "inst_sf2.h"
#include "storage.h"
#include "paged_dir_scanner.h"
#include "tuner.h"
#include "ui.h"
#include "page_midi.h"
#include <Arduino.h>
#include <string.h>

namespace looper {

// Shared 19,456-event (152 KB) contiguous pool in RAM2 (DMAMEM), dynamically partitioned across 8 tracks
DMAMEM static MidiEvent eventPool[MAX_MIDI_EVENTS_TOTAL];
static uint32_t trackPoolOffset[NUM_MIDI_TRACKS] = {
  0u * MIDI_POOL_GROW_STEP, 1u * MIDI_POOL_GROW_STEP,
  2u * MIDI_POOL_GROW_STEP, 3u * MIDI_POOL_GROW_STEP,
  4u * MIDI_POOL_GROW_STEP, 5u * MIDI_POOL_GROW_STEP,
  6u * MIDI_POOL_GROW_STEP, 7u * MIDI_POOL_GROW_STEP
};
static uint32_t trackPoolCap[NUM_MIDI_TRACKS] = {
  MIDI_POOL_GROW_STEP, MIDI_POOL_GROW_STEP,
  MIDI_POOL_GROW_STEP, MIDI_POOL_GROW_STEP,
  MIDI_POOL_GROW_STEP, MIDI_POOL_GROW_STEP,
  MIDI_POOL_GROW_STEP, MIDI_POOL_GROW_STEP
};
MidiTrack midiTracks[NUM_MIDI_TRACKS];

static inline MidiEvent *trackEvents(int t) {
  return &eventPool[trackPoolOffset[t]];
}

// Lock-free ring buffer from MIDI input (ISR / poll) to loop()
struct RawMidiMsg {
  uint8_t status;
  uint8_t d1;
  uint8_t d2;
  uint8_t source;       // 0 = MIDI_SERIAL (TRS), 1 = MIDI_USB
  uint8_t sampleOffset; // 0..127 sub-block sample offset at arrival
  TransportMode tMode;
  uint32_t thruSentMask;// bitmask of output destinations already dispatched in ISR
  uint32_t tapeFrame;
};
static constexpr uint32_t IN_RING_SIZE = 64;
static volatile RawMidiMsg inRing[IN_RING_SIZE];
static volatile uint32_t inHead = 0, inTail = 0;
static volatile bool midiActivityPending = false;
static volatile uint32_t seqEditDepth = 0;

struct SeqEditGuard {
  SeqEditGuard() {
    uint32_t irq = saveIrq();
    seqEditDepth++;
    restoreIrq(irq);
  }
  ~SeqEditGuard() {
    uint32_t irq = saveIrq();
    seqEditDepth--;
    restoreIrq(irq);
  }
};

FLASHMEM static void resetEventPoolLayout() {
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    trackPoolOffset[t] = (uint32_t)t * MIDI_POOL_GROW_STEP;
    trackPoolCap[t] = MIDI_POOL_GROW_STEP;
  }
}

FLASHMEM uint32_t midiSeqRemainingPoolEvents() {
  uint32_t used = 0;
  for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
    used += midiTracks[k].eventCount;
  }
  return (used < MAX_MIDI_EVENTS_TOTAL) ? (MAX_MIDI_EVENTS_TOTAL - used) : 0u;
}

// Grow track `t`'s contiguous slice to at least `minCap` events using a 2-pass collision-free repack
FLASHMEM static bool ensureTrackPoolCap(int t, uint32_t minCap) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return false;
  if (minCap <= trackPoolCap[t]) return true;

  SeqEditGuard guard;
  uint32_t otherUsed = 0;
  for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
    if (k != t) otherUsed += midiTracks[k].eventCount;
  }
  if (otherUsed >= MAX_MIDI_EVENTS_TOTAL) return false;
  uint32_t maxForTrack = MAX_MIDI_EVENTS_TOTAL - otherUsed;
  if (minCap > maxForTrack) return false;

  uint32_t rounded = ((minCap + MIDI_POOL_GROW_STEP - 1u) / MIDI_POOL_GROW_STEP) * MIDI_POOL_GROW_STEP;
  uint32_t wantCap = min(maxForTrack, max(minCap, rounded));

  uint32_t newCap[NUM_MIDI_TRACKS];
  uint32_t sumCap = 0;
  for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
    newCap[k] = (k == t) ? wantCap : max(trackPoolCap[k], midiTracks[k].eventCount);
    sumCap += newCap[k];
  }
  if (sumCap > MAX_MIDI_EVENTS_TOTAL) {
    sumCap = 0;
    for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
      if (k != t) {
        uint32_t tight = (midiTracks[k].eventCount + 63u) & ~63u;
        newCap[k] = max(midiTracks[k].eventCount, min(newCap[k], tight));
      }
      sumCap += newCap[k];
    }
  }
  if (sumCap > MAX_MIDI_EVENTS_TOTAL) {
    sumCap = 0;
    for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
      if (k != t) {
        newCap[k] = midiTracks[k].eventCount;
      }
      sumCap += newCap[k];
    }
  }
  if (sumCap > MAX_MIDI_EVENTS_TOTAL) return false;

  uint32_t newOff[NUM_MIDI_TRACKS];
  uint32_t cursor = 0;
  for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
    newOff[k] = cursor;
    cursor += newCap[k];
  }

  // Pass 1 (forward): shift tracks moving left first
  for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
    if (newOff[k] < trackPoolOffset[k]) {
      uint32_t cnt = midiTracks[k].eventCount;
      if (cnt > 0) {
        memmove(&eventPool[newOff[k]], &eventPool[trackPoolOffset[k]], cnt * sizeof(MidiEvent));
      }
      trackPoolOffset[k] = newOff[k];
      trackPoolCap[k] = newCap[k];
    }
  }
  // Pass 2 (backward): shift tracks moving right and finalize capacities
  for (int k = NUM_MIDI_TRACKS - 1; k >= 0; k--) {
    if (newOff[k] > trackPoolOffset[k]) {
      uint32_t cnt = midiTracks[k].eventCount;
      if (cnt > 0) {
        memmove(&eventPool[newOff[k]], &eventPool[trackPoolOffset[k]], cnt * sizeof(MidiEvent));
      }
    }
    trackPoolOffset[k] = newOff[k];
    trackPoolCap[k] = newCap[k];
  }
  return true;
}

// Track active playing notes per output channel (0..15) so we can send clean Note Offs
static uint8_t activeNotes[16][16] = {};   // 16 channels x 128 notes (1 bit per note)

static inline void markNoteActive(uint8_t ch0, uint8_t note, bool on) {
  if (ch0 >= 16 || note >= 128) return;
  uint32_t irq = saveIrq();
  if (on) activeNotes[ch0][note >> 3] |= (1 << (note & 7));
  else    activeNotes[ch0][note >> 3] &= ~(1 << (note & 7));
  restoreIrq(irq);
}

static inline bool isNoteActive(uint8_t ch0, uint8_t note) {
  if (ch0 >= 16 || note >= 128) return false;
  return (activeNotes[ch0][note >> 3] & (1 << (note & 7))) != 0;
}

static inline bool isTrackNoteActive(int t, uint8_t note) {
  if (t < 0 || t >= NUM_MIDI_TRACKS || note >= 128) return false;
  return (midiTracks[t].activeNoteMask[note >> 5] & (1u << (note & 31))) != 0u;
}

// Lock-free deferred uncached Sampler/SF2 Note-On queue so ISR playback never stalls same-tick Note-Offs/CCs
struct DeferredSeqNote {
  uint8_t outDest;
  uint8_t note;
  uint8_t vel;
  uint8_t sampleOff;
  uint8_t midiTrack;
  uint8_t cancelled;
};
static constexpr uint32_t DEFERRED_NOTE_CAP = 16;
static volatile DeferredSeqNote deferredNotes[DEFERRED_NOTE_CAP];
static volatile uint32_t deferredHead = 0, deferredTail = 0;

static bool enqueueDeferredNote(uint8_t outDest, uint8_t note, uint8_t vel, uint8_t sampleOff, uint8_t midiTrack) {
  uint32_t irq = saveIrq();
  if (deferredHead - deferredTail >= DEFERRED_NOTE_CAP) {
    restoreIrq(irq);
    return false;
  }
  uint32_t idx = deferredHead % DEFERRED_NOTE_CAP;
  deferredNotes[idx].outDest   = outDest;
  deferredNotes[idx].note      = note;
  deferredNotes[idx].vel       = vel;
  deferredNotes[idx].sampleOff = sampleOff;
  deferredNotes[idx].midiTrack = midiTrack;
  deferredNotes[idx].cancelled = 0u;
  deferredHead = deferredHead + 1u;
  restoreIrq(irq);
  return true;
}

static void cancelDeferredNote(uint8_t midiTrack, uint8_t note) {
  if (deferredTail == deferredHead) return;
  uint32_t irq = saveIrq();
  for (uint32_t i = deferredTail; i != deferredHead; i++) {
    uint32_t idx = i % DEFERRED_NOTE_CAP;
    if (deferredNotes[idx].midiTrack == midiTrack && deferredNotes[idx].note == note) {
      deferredNotes[idx].cancelled = 1u;
    }
  }
  restoreIrq(irq);
}

static void cancelDeferredNotesForTrack(uint8_t midiTrack) {
  if (deferredTail == deferredHead) return;
  uint32_t irq = saveIrq();
  for (uint32_t i = deferredTail; i != deferredHead; i++) {
    uint32_t idx = i % DEFERRED_NOTE_CAP;
    if (deferredNotes[idx].midiTrack == midiTrack) {
      deferredNotes[idx].cancelled = 1u;
    }
  }
  restoreIrq(irq);
}

static inline void clearAllDeferredNotes() {
  uint32_t irq = saveIrq();
  deferredTail = deferredHead;
  restoreIrq(irq);
}

static inline void setTrackNoteActive(int t, uint8_t note, bool on) {
  if (t < 0 || t >= NUM_MIDI_TRACKS || note >= 128) return;
  uint32_t bit = 1u << (note & 31);
  uint32_t irq = saveIrq();
  if (on) midiTracks[t].activeNoteMask[note >> 5] |= bit;
  else    midiTracks[t].activeNoteMask[note >> 5] &= ~bit;
  restoreIrq(irq);
}

static inline void clearTrackActiveNotes(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  uint32_t irq = saveIrq();
  memset(midiTracks[t].activeNoteMask, 0, sizeof(midiTracks[t].activeNoteMask));
  restoreIrq(irq);
}

static inline void clearAllTrackActiveNotes() {
  uint32_t irq = saveIrq();
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    memset(midiTracks[t].activeNoteMask, 0, sizeof(midiTracks[t].activeNoteMask));
  }
  restoreIrq(irq);
}

// Track notes currently opened in eventPool[t] by the active live recording pass
static constexpr uint8_t REC_OPEN_TAG = 0xA5u;
static uint32_t recNoteOpenMask[NUM_MIDI_TRACKS][4] = {};

static inline bool isRecNoteOpen(int t, uint8_t note) {
  if (t < 0 || t >= NUM_MIDI_TRACKS || note >= 128) return false;
  return (recNoteOpenMask[t][note >> 5] & (1u << (note & 31))) != 0;
}

static inline void setRecNoteOpen(int t, uint8_t note, bool open) {
  if (t < 0 || t >= NUM_MIDI_TRACKS || note >= 128) return;
  uint32_t bit = 1u << (note & 31);
  if (open) recNoteOpenMask[t][note >> 5] |= bit;
  else      recNoteOpenMask[t][note >> 5] &= ~bit;
}

static inline bool hasAnyRecNoteOpen(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return false;
  return (recNoteOpenMask[t][0] | recNoteOpenMask[t][1] |
          recNoteOpenMask[t][2] | recNoteOpenMask[t][3]) != 0;
}

static inline uint32_t countRecOpenNotes(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return 0;
  return (uint32_t)(__builtin_popcount(recNoteOpenMask[t][0]) +
                    __builtin_popcount(recNoteOpenMask[t][1]) +
                    __builtin_popcount(recNoteOpenMask[t][2]) +
                    __builtin_popcount(recNoteOpenMask[t][3]));
}

FLASHMEM static void clearRecNoteOpenMask(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  if (hasAnyRecNoteOpen(t)) {
    MidiEvent *ev = trackEvents(t);
    const uint32_t n = midiTracks[t].eventCount;
    for (uint32_t i = 0; i < n; i++) {
      if (ev[i].reserved == REC_OPEN_TAG) {
        ev[i].reserved = 0;
      }
    }
  }
  memset(recNoteOpenMask[t], 0, sizeof(recNoteOpenMask[t]));
}

static inline int liveAuditionInstIdx(Page pg) {
  if (pg == Page::Instruments || pg == Page::InstrumentEdit || pg == Page::InstrumentType) {
    return constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  }
  const TunerSource tSrc = tunerActiveSource;
  if (tSrc >= TunerSource::Inst1 && tSrc <= TunerSource::Inst8) {
    return (int)tSrc - (int)TunerSource::Inst1;
  }
  return -1;
}

int midiSeqFocusedTrack() {
  Page pg = currentPage();
  if (pg == Page::Midi) {
    return constrain(midiRow, 0, TRACK_ROWS - 1);
  }
  if (pg == Page::Master && isMasterMidiMode() &&
      masterRow >= MASTER_ROW_TRK_PARAM1 && masterRow <= MASTER_ROW_TRK_MS) {
    return (masterRow == MASTER_ROW_TRK_MS)
               ? constrain(masterCell / 2, 0, TRACK_ROWS - 1)
               : constrain(masterCell, 0, TRACK_ROWS - 1);
  }
  return -1;
}

int midiSeqAudioRecTargetTrack() {
  int recTrk = recording.track;
  if (recTrk >= 0 && recTrk < NUM_AUDIO_TRACKS) {
    AudioRecSrc rs = recording.src;
    if (rs >= AudioRecSrc::Midi1 && rs <= AudioRecSrc::Midi8) {
      return (int)rs - (int)AudioRecSrc::Midi1;
    }
  }
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].armMode != ArmMode::Off) {
      AudioRecSrc rs = tracks[t].recSrc;
      if (rs >= AudioRecSrc::Midi1 && rs <= AudioRecSrc::Midi8) {
        return (int)rs - (int)AudioRecSrc::Midi1;
      }
    }
  }
  return -1;
}

// Send a channel voice message to either External MIDI (1..16) or Internal Synth (17..24 = I01..I08)
// Returns false only when allowSdIo == false (ISR context) and an uncached Sampler key requires SD I/O.
static bool sendMidiOut(uint8_t typeHi, uint8_t outDest, uint8_t d1, uint8_t d2,
                        uint8_t portMask = MIDI_PORT_BOTH, uint8_t sampleOffset = 0,
                        bool allowSdIo = true, uint8_t midiTrack = 0xFF) {
  if (outDest == 0) return true;
  uint8_t hi = typeHi & 0xF0;
  d1 &= 0x7F;
  d2 &= 0x7F;

  if (outDest >= 17 && outDest <= MAX_MIDI_OUT_CHAN) {
    int instIdx = (int)outDest - 17;
    if (hi == 0x90) {
      if (d2 > 0) return fmSynthNoteOn(instIdx, d1, d2, sampleOffset, allowSdIo, midiTrack);
      fmSynthNoteOff(instIdx, d1, sampleOffset, midiTrack);
    } else if (hi == 0x80) {
      fmSynthNoteOff(instIdx, d1, sampleOffset, midiTrack);
    } else if (hi == 0xB0) {
      fmSynthCC(instIdx, d1, d2, midiTrack);
    } else if (hi == 0xE0) {
      fmSynthPitchBend(instIdx, d1, d2, midiTrack);
    }
    return true;
  }

  if (!portMask) return true;
  uint8_t ch0 = (uint8_t)constrain((int)outDest - 1, 0, 15);
  uint8_t status = hi | ch0;
  uint32_t dueUs = 0u;
  if (sampleOffset > 0u) {
    uint32_t baseUs = transport.lastBlockMicros;
    dueUs = baseUs + ((uint32_t)sampleOffset * 10000u) / 441u;
    if (dueUs == 0u) dueUs = 1u;
  }
  midiSendMsg(status, d1, d2, 3, portMask, dueUs);

  if (hi == 0x90 && d2 > 0) {
    markNoteActive(ch0, d1, true);
  } else if (hi == 0x80 || (hi == 0x90 && d2 == 0)) {
    markNoteActive(ch0, d1, false);
  }
  return true;
}

FLASHMEM void midiSeqAllNotesOff() {
  clearAllDeferredNotes();
  clearAllTrackActiveNotes();
  fmSynthAllNotesOff();
  for (uint8_t ch = 0; ch < 16; ch++) {
    uint8_t rowSnap[16];
    uint32_t irq = saveIrq();
    memcpy(rowSnap, activeNotes[ch], sizeof(rowSnap));
    memset(activeNotes[ch], 0, sizeof(activeNotes[ch]));
    restoreIrq(irq);

    bool anyOn = false;
    for (uint8_t n = 0; n < 128; n++) {
      if ((rowSnap[n >> 3] & (1 << (n & 7))) != 0) {
        midiSendMsg(0x80 | ch, n, 0, 3);
        anyOn = true;
      }
    }
    if (anyOn) {
      // Also send CC 123 (All Notes Off) and Reset Pitch Bend to center (8192 = 0x00, 0x40)
      midiSendMsg(0xB0 | ch, 123, 0, 3);
      midiSendMsg(0xE0 | ch, 0x00, 0x40, 3);
    }
  }
}

FLASHMEM static void midiSeqSilenceDest(uint8_t outDest) {
  if (outDest >= 17 && outDest <= MAX_MIDI_OUT_CHAN) {
    fmSynthSilenceInst((int)outDest - 17);
    return;
  }
  if (outDest >= 1 && outDest <= 16) {
    uint8_t ch = outDest - 1;
    uint8_t rowSnap[16];
    uint32_t irq = saveIrq();
    memcpy(rowSnap, activeNotes[ch], sizeof(rowSnap));
    memset(activeNotes[ch], 0, sizeof(activeNotes[ch]));
    restoreIrq(irq);

    bool anyOn = false;
    for (uint8_t n = 0; n < 128; n++) {
      if ((rowSnap[n >> 3] & (1 << (n & 7))) != 0) {
        midiSendMsg(0x80 | ch, n, 0, 3);
        anyOn = true;
      }
    }
    if (anyOn) {
      midiSendMsg(0xB0 | ch, 123, 0, 3);
      midiSendMsg(0xE0 | ch, 0x00, 0x40, 3);
    }
  }
}

FLASHMEM static void midiSeqSilenceDestIfUnused(uint8_t dest) {
  if (dest == 0) return;
  const bool anySolo = anyTrackSolo();
  for (int j = 0; j < NUM_MIDI_TRACKS; j++) {
    if (midiTracks[j].outChannel == dest &&
        !midiTracks[j].muted && (!anySolo || midiTracks[j].solo)) {
      return;
    }
  }
  midiSeqSilenceDest(dest);
}

FLASHMEM void midiSeqSilenceMutedTracks() {
  const bool anySolo = anyTrackSolo();
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    bool audible = !midiTracks[t].muted && (!anySolo || midiTracks[t].solo);
    if (!audible) {
      cancelDeferredNotesForTrack((uint8_t)t);
      clearTrackActiveNotes(t);
      fmSynthSilenceMidiTrack(t);
      midiSeqSilenceDestIfUnused(midiTracks[t].outChannel);
    }
  }
}

// UI order for MIDI IN: 0 = OFF (MIDI_IN_OFF), 1 = ALL (0), 2..17 = 01..16 (1..16)
FLASHMEM void midiSeqStepInChannel(int t, int delta) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  MidiTrack &mt = midiTracks[t];
  int idx = (mt.inChannel == MIDI_IN_OFF) ? 0 : ((int)mt.inChannel + 1);
  idx = constrain(idx + delta, 0, 17);
  uint8_t nextCh = (idx == 0) ? MIDI_IN_OFF : (uint8_t)(idx - 1);
  uint32_t irq = saveIrq();
  mt.inChannel = nextCh;
  restoreIrq(irq);
}

// UI order for MIDI OUT: 0 = OFF, 1..16 = C01..C16, 17..24 = I01..I08
FLASHMEM void midiSeqSetOutChannel(int t, uint8_t dest) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  MidiTrack &mt = midiTracks[t];
  uint8_t prevOut = mt.outChannel;
  uint8_t nextOut = constrain(dest, (uint8_t)0, (uint8_t)MAX_MIDI_OUT_CHAN);
  uint32_t irq = saveIrq();
  mt.outChannel = nextOut;
  restoreIrq(irq);
  if (prevOut != nextOut) {
    if (nextOut == 0) {
      clearTrackActiveNotes(t);
    }
    midiSeqSilenceDestIfUnused(prevOut);
  }
}

FLASHMEM void midiSeqStepOutChannel(int t, int dy, int delta) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  uint8_t cur = midiTracks[t].outChannel;
  uint8_t next = cur;
  if (dy > 0 && cur == 0) {
    next = (uint8_t)(t + 1);
  } else if (dy > 0 && cur <= 16) {
    next = 17;
  } else if (dy < 0 && cur >= 17) {
    next = (uint8_t)(t + 1);
  } else if (dy < 0 && cur >= 1 && cur <= 16) {
    next = 0;
  } else {
    next = (uint8_t)constrain((int)cur + delta, 0, MAX_MIDI_OUT_CHAN);
  }
  midiSeqSetOutChannel(t, next);
}

FLASHMEM void midiSeqCycleOutChannel(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  uint8_t next = (uint8_t)((midiTracks[t].outChannel + 1) % (MAX_MIDI_OUT_CHAN + 1));
  midiSeqSetOutChannel(t, next);
}

FLASHMEM void midiSeqInit() {
  SeqEditGuard guard;
  resetEventPoolLayout();
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    MidiTrack &mt = midiTracks[t];
    mt.armMode = ArmMode::Off;
    mt.trigMode = TrigMode::Manual;
    mt.muted = false;
    mt.solo = false;
    mt.inChannel = 0;                   // OMNI by default
    mt.outChannel = (uint8_t)(17 + t);  // Internal Inst I01..I08 by default
    mt.eventCount = 0;
    mt.playIndex = 0;
    mt.recWindowActive = false;
    mt.recEraseCursorTick = 0;
    mt.overviewVersion++;
    mt.lastStatus = 0;
    mt.lastData1 = 0;
    mt.lastData2 = 0;
    mt.lastActivityMs = 0;
    clearTrackActiveNotes(t);
    clearRecNoteOpenMask(t);
  }
  memset(activeNotes, 0, sizeof(activeNotes));
}

FLASHMEM void midiSeqClearTrack(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[t];
  mt.muted = false;
  mt.solo = false;
  mt.eventCount = 0;
  mt.playIndex = 0;
  mt.recWindowActive = false;
  mt.recEraseCursorTick = 0;
  mt.overviewVersion++;
  clearTrackActiveNotes(t);
  clearRecNoteOpenMask(t);
}

FLASHMEM void midiSeqClearTrackMode(int t, MidiClearMode mode) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  if (mode == MidiClearMode::All) {
    midiSeqClearTrack(t);
    midiSeqAllNotesOff();
    return;
  }

  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[t];
  MidiEvent *ev = trackEvents(t);
  uint32_t n = mt.eventCount;
  uint32_t writeIdx = 0;
  for (uint32_t i = 0; i < n; i++) {
    uint8_t hi = ev[i].status & 0xF0;
    bool isNote = (hi == 0x80 || hi == 0x90);
    bool drop = (mode == MidiClearMode::Notes) ? isNote : !isNote;
    if (!drop) {
      if (writeIdx != i) ev[writeIdx] = ev[i];
      writeIdx++;
    }
  }
  mt.eventCount = writeIdx;
  if (mt.eventCount == 0) {
    mt.muted = false;
    mt.solo = false;
  }
  mt.playIndex = 0;
  mt.recWindowActive = false;
  mt.recEraseCursorTick = 0;
  mt.overviewVersion++;
  if (mode == MidiClearMode::Notes) {
    clearRecNoteOpenMask(t);
  }
  midiSeqAllNotesOff();
}

FLASHMEM void midiSeqClearAll() {
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    midiSeqClearTrack(t);
    midiTracks[t].armMode = ArmMode::Off;
    midiTracks[t].trigMode = TrigMode::Manual;
    midiTracks[t].muted = false;
    midiTracks[t].solo = false;
    midiTracks[t].inChannel = 0;
    midiTracks[t].outChannel = (uint8_t)(17 + t);
  }
  {
    SeqEditGuard guard;
    resetEventPoolLayout();
  }
  midiSeqAllNotesOff();
}

FLASHMEM __attribute__((noinline)) static bool tryTriggerMidiWaitThresholdIsr(
    uint8_t type, uint8_t d2, bool ccIntercepted, uint8_t inCh1To16, uint32_t tf, TransportMode &tm) {
  bool isTriggerMsg = (type == 0x90 && d2 > 0) ||
                      (type == 0xB0 && !ccIntercepted) ||
                      (type == 0xE0);
  if (!isTriggerMsg) return false;
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    const MidiTrack &mt = midiTracks[t];
    if (mt.armMode != ArmMode::Off && mt.trigMode == TrigMode::Threshold) {
      if (mt.inChannel != MIDI_IN_OFF && (mt.inChannel == 0 || mt.inChannel == inCh1To16)) {
        uint32_t safeSpb = max(1u, (uint32_t)transport.spb);
        transport.mode = TransportMode::Running;
        transport.running = true;
        transport.beat = (int32_t)(tf / safeSpb);
        transport.sampleInBeat = tf % safeSpb;
        transport.clockGridDirty = true;
        tm = TransportMode::Running;
        return true;
      }
    }
  }
  return false;
}

FLASHMEM __attribute__((noinline)) static bool midiSeqPreviewInputIsr(
    uint8_t prevMode, uint8_t type, uint8_t d1, uint8_t d2, uint8_t sampleOffset, uint32_t &thruSentMask) {
  if (prevMode == 2u) {
    return (type == 0x90 || type == 0x80) && samplerBrowserMatchesMidiNote(d1);
  }
  if (prevMode != 1u) return false;
  int slot = -1;
  InstType iType = InstType::None;
  if (!instPreviewGetReadySlot(slot, iType)) {
    return true;
  }
  uint8_t instDest = (uint8_t)(17 + slot);
  uint32_t bit = 1u << (instDest - 1);
  bool needMainNoteOn = (type == 0x90 && d2 > 0) &&
                        (iType == InstType::Sampler || iType == InstType::SoundFont);
  if (!needMainNoteOn &&
      (type == 0x90 || type == 0x80 || type == 0xB0 || type == 0xE0) &&
      !(thruSentMask & bit)) {
    if (sendMidiOut(type, instDest, d1, d2, MIDI_PORT_BOTH, sampleOffset, false)) {
      thruSentMask |= bit;
    }
  }
  return true;
}

void midiSeqInputEvent(uint8_t status, uint8_t d1, uint8_t d2, uint8_t fromSource) {
  if (midiInIsSuspended()) return;
  uint8_t type = status & 0xF0;
  if (type >= 0x80 && type <= 0xE0) {
    midiActivityPending = true;
  }
  // Only accept Note Off (0x80), Note On (0x90), Control Change (0xB0), and Pitch Bend (0xE0)
  if (type != 0x80 && type != 0x90 && type != 0xB0 && type != 0xE0) return;
  d1 &= 0x7F;
  d2 &= 0x7F;
  if (type == 0x90 && d2 == 0) {
    status = (uint8_t)(0x80 | (status & 0x0F));
    type = 0x80;
  }

  uint8_t inCh1To16 = (status & 0x0F) + 1;
  uint32_t irq = saveIrq();
  TransportMode tm = transport.mode;
  uint32_t tf = transport.tapeFrame;
  uint32_t blkUs = transport.lastBlockMicros;
  uint32_t sub = 0;
  if (blkUs != 0u) {
    uint32_t elapsedUs = micros() - blkUs;
    sub = (elapsedUs * 441u) / 10000u;
    if (sub >= AUDIO_BLOCK_SAMPLES) sub = AUDIO_BLOCK_SAMPLES - 1u;
  }
  uint8_t sampleOffset = (uint8_t)sub;

  // Check if transport is waiting for MIDI Input Threshold trigger
  bool triggeredStart = false;
  bool ccIntercepted = (type == 0xB0) && midiMapIsCcIntercepted(inCh1To16, d1);
  const uint8_t prevMode = instPreviewModalMode();
  if (__builtin_expect(tm == TransportMode::WaitThreshold && transport.waitMidiThresh && prevMode == 0u, 0)) {
    triggeredStart = tryTriggerMidiWaitThresholdIsr(type, d2, ccIntercepted, inCh1To16, tf, tm);
  }
  if (tm == TransportMode::Running && !triggeredStart) {
    int8_t sq = transport.speedQuarter;
    bool rev = (sq < 0);
    uint32_t absQ = (uint32_t)(rev ? -sq : sq);
    uint32_t stepSub = (sub * absQ) >> 2;
    if (stepSub > 0u) {
      bool loopOn = transport.loopEnabled && (transport.punchOutFrame > transport.punchInFrame);
      if (!rev) {
        uint32_t maxF = (loopOn && tf < transport.punchOutFrame)
                            ? (transport.punchOutFrame - 1u)
                            : (uint32_t)MAX_REC_FRAMES;
        uint32_t nextTf = tf + stepSub;
        tf = (nextTf <= maxF) ? nextTf : maxF;
      } else {
        uint32_t minF = (loopOn && tf >= transport.punchInFrame)
                            ? transport.punchInFrame
                            : 0u;
        tf = (tf > minF + stepSub) ? (tf - stepSub) : minF;
      }
    }
  }
  restoreIrq(irq);

  if (triggeredStart) {
    midiSendClockNow((tf == 0) ? 0xFA : 0xFB);
  }

  // Immediate 250 us ISR Live MIDI Thru & Internal Synth dispatch for non-intercepted messages
  uint32_t thruSentMask = 0;
  if (!ccIntercepted) {
    if (prevMode != 0u && midiSeqPreviewInputIsr(prevMode, type, d1, d2, sampleOffset, thruSentMask)) {
      // Consumed by preset or sampler-key preview
    } else {
      const bool running = (tm == TransportMode::Running);
      const int selectedMidiTrack = midiSeqFocusedTrack();
      const int audioRecMidiTrack = midiSeqAudioRecTargetTrack();
      const bool anySoloNow = anyTrackSolo();
      const Page pg = currentPage();
      const int auditionInst = liveAuditionInstIdx(pg);
      const uint8_t thruPortMask = (fromSource == 1) ? MIDI_PORT_TRS : MIDI_PORT_BOTH;

      for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
        const MidiTrack &mt = midiTracks[t];
        bool chMatch = (mt.inChannel != MIDI_IN_OFF) && (mt.inChannel == 0 || mt.inChannel == inCh1To16);
        if (!chMatch) continue;

        bool isArmed = (mt.armMode != ArmMode::Off);
        bool isSelected = (t == selectedMidiTrack);
        bool isAudioRecTarget = (t == audioRecMidiTrack) && !mt.muted && (!anySoloNow || mt.solo);
        if (auditionInst >= 0 && !running) {
          isArmed = false;
          isSelected = false;
          isAudioRecTarget = false;
        }

        if ((isArmed || isSelected || isAudioRecTarget) && mt.outChannel > 0) {
          uint8_t outCh = min(mt.outChannel, (uint8_t)MAX_MIDI_OUT_CHAN);
          uint32_t bit = 1u << (outCh - 1);
          bool allowLiveOut = (outCh >= 17) || songSettings().midiThru;
          if (allowLiveOut && !(thruSentMask & bit)) {
            uint8_t tagTrk = (uint8_t)t;
            if (audioRecMidiTrack >= 0 && audioRecMidiTrack < NUM_MIDI_TRACKS && audioRecMidiTrack != t) {
              const MidiTrack &rmt = midiTracks[audioRecMidiTrack];
              bool rChMatch = (rmt.inChannel != MIDI_IN_OFF) && (rmt.inChannel == 0 || rmt.inChannel == inCh1To16);
              if (rChMatch && !rmt.muted && (!anySoloNow || rmt.solo) &&
                  min(rmt.outChannel, (uint8_t)MAX_MIDI_OUT_CHAN) == outCh) {
                tagTrk = (uint8_t)audioRecMidiTrack;
              }
            }
            if (sendMidiOut(type, outCh, d1, d2, thruPortMask, sampleOffset, false, tagTrk)) {
              thruSentMask |= bit;
            }
          }
        }
      }

      if (auditionInst >= 0) {
        uint8_t instDest = (uint8_t)(17 + auditionInst);
        uint32_t bit = 1u << (instDest - 1);
        if (!(thruSentMask & bit)) {
          if (sendMidiOut(type, instDest, d1, d2, MIDI_PORT_BOTH, sampleOffset, false)) {
            thruSentMask |= bit;
          }
        }
      }
    }
  }

  irq = saveIrq();
  uint32_t nextH = inHead + 1;
  if (nextH - inTail <= IN_RING_SIZE) {
    volatile RawMidiMsg &m = inRing[inHead % IN_RING_SIZE];
    m.status = status;
    m.d1 = d1;
    m.d2 = d2;
    m.source = fromSource;
    m.sampleOffset = sampleOffset;
    m.thruSentMask = thruSentMask;
    m.tapeFrame = tf;
    m.tMode = tm;
    inHead = nextH;
  }
  restoreIrq(irq);
}

FLASHMEM void midiSeqInjectLocalNote(int targetMidiTrack, int targetInstIdx, bool noteOn, uint8_t note, uint8_t velocity) {
  if (midiInIsSuspended()) return;
  note &= 0x7F;
  uint8_t vel = noteOn ? (uint8_t)constrain((int)velocity, 1, 127) : 0;
  uint8_t status = noteOn ? 0x90 : 0x80;
  noteUserActivity();

  int recCheckTrk = -1;
  uint8_t outDest = 0;
  uint8_t tagTrk = 0xFF;
  uint8_t ringSrc = 0;
  const int audioRecTrk = midiSeqAudioRecTargetTrack();

  if (targetMidiTrack >= 0 && targetMidiTrack < NUM_MIDI_TRACKS) {
    recCheckTrk = targetMidiTrack;
    outDest = min(midiTracks[targetMidiTrack].outChannel, (uint8_t)MAX_MIDI_OUT_CHAN);
    tagTrk = (uint8_t)targetMidiTrack;
    ringSrc = (uint8_t)(2 + targetMidiTrack);
    setTrackNoteActive(targetMidiTrack, note, noteOn);
  } else if (targetInstIdx >= 0 && targetInstIdx < NUM_INSTRUMENTS) {
    outDest = (uint8_t)(17 + targetInstIdx);
    ringSrc = (uint8_t)(10 + targetInstIdx);
    if (audioRecTrk >= 0 && audioRecTrk < NUM_MIDI_TRACKS &&
        min(midiTracks[audioRecTrk].outChannel, (uint8_t)MAX_MIDI_OUT_CHAN) == outDest) {
      tagTrk = (uint8_t)audioRecTrk;
    }
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      if (midiTracks[t].armMode != ArmMode::Off &&
          min(midiTracks[t].outChannel, (uint8_t)MAX_MIDI_OUT_CHAN) == outDest) {
        recCheckTrk = t;
        if (tagTrk == 0xFF) tagTrk = (uint8_t)t;
        break;
      }
    }
  } else {
    return;
  }

  bool triggeredStart = false;
  uint32_t irq = saveIrq();
  TransportMode tm = transport.mode;
  uint32_t tf = transport.tapeFrame;
  if (noteOn && tm == TransportMode::WaitThreshold && transport.waitMidiThresh &&
      recCheckTrk >= 0 && midiTracks[recCheckTrk].armMode != ArmMode::Off &&
      midiTracks[recCheckTrk].trigMode == TrigMode::Threshold) {
    uint32_t safeSpb = max(1u, (uint32_t)transport.spb);
    transport.mode = TransportMode::Running;
    transport.running = true;
    transport.beat = (int32_t)(tf / safeSpb);
    transport.sampleInBeat = tf % safeSpb;
    transport.clockGridDirty = true;
    tm = TransportMode::Running;
    triggeredStart = true;
  }
  restoreIrq(irq);

  if (triggeredStart) {
    midiSendClockNow((tf == 0) ? 0xFA : 0xFB);
  }

  if (outDest > 0) {
    sendMidiOut(status, outDest, note, vel, MIDI_PORT_BOTH, 0, true, tagTrk);
  }

  if (ringSrc >= 2) {
    irq = saveIrq();
    uint32_t nextH = inHead + 1;
    if (nextH - inTail <= IN_RING_SIZE) {
      volatile RawMidiMsg &m = inRing[inHead % IN_RING_SIZE];
      m.status = status;
      m.d1 = note;
      m.d2 = vel;
      m.source = ringSrc;
      m.sampleOffset = 0;
      m.thruSentMask = 0xFFFFFFFFu;
      m.tapeFrame = tf;
      m.tMode = tm;
      inHead = nextH;
    }
    restoreIrq(irq);
  }
}

FLASHMEM void midiSeqSilenceTarget(int targetMidiTrack, int targetInstIdx) {
  if (targetMidiTrack >= 0 && targetMidiTrack < NUM_MIDI_TRACKS) {
    clearTrackActiveNotes(targetMidiTrack);
    fmSynthSilenceMidiTrack(targetMidiTrack);
    midiSeqSilenceDest(midiTracks[targetMidiTrack].outChannel);
  } else if (targetInstIdx >= 0 && targetInstIdx < NUM_INSTRUMENTS) {
    fmSynthSilenceInst(targetInstIdx);
  }
}

static inline bool isNoteOnEv(const MidiEvent &e) {
  return (e.status & 0xF0) == 0x90 && e.data2 > 0;
}

static inline bool isNoteOffEv(const MidiEvent &e) {
  uint8_t hi = e.status & 0xF0;
  return hi == 0x80 || (hi == 0x90 && e.data2 == 0);
}

// Erase events on track t in the tick interval [fromTick, toTick], preserving live open tags
// and truncating/cleaning any notes straddling the erased interval. Returns true if modified.
FLASHMEM static bool eraseEventsInRange(int t, uint32_t fromTick, uint32_t toTick) {
  if (fromTick > toTick) return false;
  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[t];
  MidiEvent *ev = trackEvents(t);
  uint32_t n = mt.eventCount;
  if (n == 0) return false;

  uint32_t writeIdx = 0;
  uint32_t openBefore[4] = {};
  uint32_t openInside[4] = {};
  bool needSort = false;
  bool modified = false;

  auto silenceIfPlaying = [&](uint8_t note) __attribute__((always_inline)) {
    uint32_t bit = 1u << (note & 31);
    if (!isRecNoteOpen(t, note) && (mt.activeNoteMask[note >> 5] & bit)) {
      sendMidiOut(0x80, mt.outChannel, note, 0, MIDI_PORT_BOTH, 0, true, (uint8_t)t);
      setTrackNoteActive(t, note, false);
    }
  };

  for (uint32_t i = 0; i < n; i++) {
    MidiEvent e = ev[i];
    if (e.reserved == REC_OPEN_TAG) {
      if (writeIdx != i) ev[writeIdx] = e;
      writeIdx++;
      continue;
    }

    uint8_t note = e.data1 & 0x7F;
    uint32_t bit = 1u << (note & 31);
    bool isOn = isNoteOnEv(e);
    bool isOff = isNoteOffEv(e);

    if (e.tick < fromTick) {
      if (isOn) openBefore[note >> 5] |= bit;
      else if (isOff) openBefore[note >> 5] &= ~bit;
      if (writeIdx != i) ev[writeIdx] = e;
      writeIdx++;
    } else if (e.tick <= toTick) {
      modified = true;
      if (isOn) {
        if (openBefore[note >> 5] & bit) {
          openBefore[note >> 5] &= ~bit;
          silenceIfPlaying(note);
          MidiEvent offEv = {fromTick, 0x80, note, 0, 0};
          ev[writeIdx++] = offEv;
          needSort = true;
        }
        openInside[note >> 5] |= bit;
      } else if (isOff) {
        silenceIfPlaying(note);
        if (openBefore[note >> 5] & bit) {
          openBefore[note >> 5] &= ~bit;
          MidiEvent offEv = {fromTick, 0x80, note, 0, 0};
          ev[writeIdx++] = offEv;
          needSort = true;
        } else {
          openInside[note >> 5] &= ~bit;
        }
      }
    } else {
      if (isOff) {
        if (openBefore[note >> 5] & bit) {
          openBefore[note >> 5] &= ~bit;
          silenceIfPlaying(note);
          e.tick = fromTick;
          e.status = 0x80;
          e.data2 = 0;
          e.reserved = 0;
          ev[writeIdx++] = e;
          needSort = true;
          modified = true;
          continue;
        }
        if (openInside[note >> 5] & bit) {
          openInside[note >> 5] &= ~bit;
          modified = true;
          continue; // drop orphaned Note-Off belonging to an erased Note-On
        }
      } else if (isOn) {
        if (openBefore[note >> 5] & bit) {
          openBefore[note >> 5] &= ~bit;
          silenceIfPlaying(note);
        }
        openInside[note >> 5] &= ~bit;
      }
      if (writeIdx != i) ev[writeIdx] = e;
      writeIdx++;
    }
  }

  mt.eventCount = writeIdx;
  if (needSort && writeIdx > 1) {
    for (uint32_t i = 1; i < writeIdx; i++) {
      MidiEvent key = ev[i];
      bool keyIsOff = isNoteOffEv(key);
      uint32_t j = i;
      while (j > 0 && (ev[j - 1].tick > key.tick ||
                       (ev[j - 1].tick == key.tick && keyIsOff && !isNoteOffEv(ev[j - 1])))) {
        ev[j] = ev[j - 1];
        j--;
      }
      ev[j] = key;
    }
  }

  if (modified || writeIdx != n) {
    uint32_t p = 0;
    if (transport.speedQuarter < 0) {
      while (p < mt.eventCount && ev[p].tick < fromTick) p++;
    } else {
      // Update playIndex so it points to the first event > toTick
      while (p < mt.eventCount && ev[p].tick <= toTick) p++;
    }
    mt.playIndex = p;
    mt.overviewVersion++;
    return true;
  }
  return false;
}

static inline uint8_t midiMsgOrderRank(uint8_t st) {
  if (st == MIDI_MSG_ST_SONG_SEL) return 1u;
  if (st == MIDI_MSG_ST_SET_SPP) return 2u;
  if (st == MIDI_MSG_ST_ALL_SOUNDS_OFF) return 3u;
  if (st == MIDI_MSG_ST_ALL_NOTES_OFF) return 4u;
  if (st >= MIDI_MSG_ST_BANK_PC_BASE && st <= (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + MIDI_MSG_DEST_MAX)) return 5u;
  if (st >= MIDI_MSG_ST_CC_BASE && st <= (uint8_t)(MIDI_MSG_ST_CC_BASE + MIDI_MSG_DEST_MAX)) return 6u;
  if (st == MIDI_MSG_ST_TRANSPORT) return 7u;
  return 8u;
}

// Insert an event in sorted tick order into track t (at identical ticks: Note-Offs, then MIDI MSG in wire order, then Note-Ons)
FLASHMEM static bool insertEventSorted(int t, const MidiEvent &e, bool fromRecording = false) {
  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[t];
  if (!ensureTrackPoolCap(t, mt.eventCount + 1u)) return false;
  MidiEvent *ev = trackEvents(t);
  const bool eIsOff = isNoteOffEv(e);
  const bool eIsMsg = isMidiMsgEvent(e);
  const uint8_t eMsgRank = eIsMsg ? midiMsgOrderRank(e.status) : 0u;

  // Fast path: append at end if tick >= last event's tick
  uint32_t pos = mt.eventCount;
  while (pos > 0) {
    const MidiEvent &prev = ev[pos - 1];
    if (prev.tick > e.tick) {
      ev[pos] = prev;
      pos--;
      continue;
    }
    if (prev.tick == e.tick) {
      if (eIsOff && !isNoteOffEv(prev)) {
        if (!(fromRecording && (prev.status & 0xF0) == 0x90 && prev.data1 == e.data1)) {
          ev[pos] = prev;
          pos--;
          continue;
        }
      } else if (eIsMsg && !isNoteOffEv(prev)) {
        if (!isMidiMsgEvent(prev) || midiMsgOrderRank(prev.status) > eMsgRank) {
          ev[pos] = prev;
          pos--;
          continue;
        }
      }
    }
    break;
  }
  ev[pos] = e;
  mt.eventCount++;
  if (transport.speedQuarter < 0) {
    if (pos < mt.playIndex) mt.playIndex++;
    if (fromRecording && mt.playIndex > pos) mt.playIndex = pos;
  } else {
    if (pos <= mt.playIndex) mt.playIndex++;
    if (fromRecording && mt.playIndex <= pos) mt.playIndex = pos + 1;
  }
  mt.overviewVersion++;
  return true;
}

FLASHMEM static bool evictLatestContinuousEvent(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return false;
  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[t];
  MidiEvent *ev = trackEvents(t);
  for (uint32_t k = mt.eventCount; k > 0; k--) {
    uint32_t idx = k - 1u;
    uint8_t hi = ev[idx].status & 0xF0;
    if ((hi == 0xB0 || hi == 0xE0) && ev[idx].reserved != REC_OPEN_TAG) {
      for (uint32_t j = idx + 1u; j < mt.eventCount; j++) {
        ev[j - 1u] = ev[j];
      }
      mt.eventCount--;
      if (mt.playIndex > idx) {
        mt.playIndex--;
      }
      mt.overviewVersion++;
      return true;
    }
  }
  return false;
}

FLASHMEM static bool ensureNotePairCapacity(int t) {
  uint32_t need = countRecOpenNotes(t) + 2u;
  while (midiSeqRemainingPoolEvents() < need) {
    if (!evictLatestContinuousEvent(t)) return false;
  }
  return ensureTrackPoolCap(t, midiTracks[t].eventCount + need);
}

FLASHMEM static bool ensureCloseNoteCapacity(int t) {
  if (midiSeqRemainingPoolEvents() > 0u &&
      ensureTrackPoolCap(t, midiTracks[t].eventCount + 1u)) {
    return true;
  }
  if (!evictLatestContinuousEvent(t)) return false;
  return ensureTrackPoolCap(t, midiTracks[t].eventCount + 1u);
}

// In Record (Replace) mode, erase existing events up to targetTick and advance recEraseCursorTick past targetTick
FLASHMEM static void advanceRecordReplaceErase(int t, uint32_t targetTick, bool rev) {
  MidiTrack &mt = midiTracks[t];
  if (!mt.recWindowActive || mt.armMode != ArmMode::Record) return;
  if (rev) {
    if (targetTick <= mt.recEraseCursorTick) {
      if (eraseEventsInRange(t, targetTick, mt.recEraseCursorTick)) {
        markSongDirty();
      }
      mt.recEraseCursorTick = (targetTick > 0) ? (targetTick - 1u) : 0u;
    }
  } else {
    if (targetTick >= mt.recEraseCursorTick) {
      if (eraseEventsInRange(t, mt.recEraseCursorTick, targetTick)) {
        markSongDirty();
      }
      mt.recEraseCursorTick = targetTick + 1u;
    }
  }
}

// Synthesize closing Note-Off (or Note-On in reverse) for a single open live-recorded pitch
FLASHMEM static bool closeSingleOpenRecordedNote(int t, uint8_t n, uint32_t endTick, bool rev, float curBpm) {
  if (t < 0 || t >= NUM_MIDI_TRACKS || !isRecNoteOpen(t, n)) return false;
  setRecNoteOpen(t, n, false);
  MidiTrack &mt = midiTracks[t];
  MidiEvent *ev = trackEvents(t);
  const uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, curBpm);

  if (rev) {
    int32_t foundIdx = -1;
    for (uint32_t k = mt.eventCount; k > 0; k--) {
      if (ev[k - 1u].data1 == n && (ev[k - 1u].status & 0xF0) == 0x80 &&
          ev[k - 1u].reserved == REC_OPEN_TAG) {
        foundIdx = (int32_t)(k - 1u);
        break;
      }
    }
    if (foundIdx < 0) return false;
    uint32_t offTick = ev[foundIdx].tick;
    uint8_t vel = (ev[foundIdx].data2 > 0) ? ev[foundIdx].data2 : 100u;
    uint32_t onTick = endTick;
    if (offTick == 0u) {
      ev[foundIdx].tick = 1u;
      onTick = 0u;
    } else if (onTick >= offTick) {
      onTick = offTick - 1u;
    }
    advanceRecordReplaceErase(t, onTick, true);
    for (uint32_t k = mt.eventCount; k > 0; k--) {
      if (ev[k - 1u].data1 == n && (ev[k - 1u].status & 0xF0) == 0x80 &&
          ev[k - 1u].reserved == REC_OPEN_TAG) {
        ev[k - 1u].reserved = 0;
        break;
      }
    }
    if (!ensureCloseNoteCapacity(t)) return false;
    MidiEvent onEv = {onTick, 0x90, n, vel, 0};
    if (insertEventSorted(t, onEv, true)) {
      markSongDirty();
      return true;
    }
    return false;
  } else {
    int32_t foundIdx = -1;
    for (uint32_t k = mt.eventCount; k > 0; k--) {
      const MidiEvent &prev = ev[k - 1u];
      if (prev.data1 == n && (prev.status & 0xF0) == 0x90 && prev.reserved == REC_OPEN_TAG) {
        foundIdx = (int32_t)(k - 1u);
        break;
      }
    }
    if (foundIdx < 0) {
      for (uint32_t k = mt.eventCount; k > 0; k--) {
        const MidiEvent &prev = ev[k - 1u];
        if (prev.data1 == n && (prev.status & 0xF0) == 0x90) {
          foundIdx = (int32_t)(k - 1u);
          break;
        }
      }
    }
    if (foundIdx < 0) return false;
    uint32_t onTick = ev[foundIdx].tick;
    uint32_t offTick = max(endTick, onTick + 1u);
    if (offTick > maxAllowedTick) offTick = maxAllowedTick;
    advanceRecordReplaceErase(t, offTick, false);
    for (uint32_t k = mt.eventCount; k > 0; k--) {
      if (ev[k - 1u].data1 == n && (ev[k - 1u].status & 0xF0) == 0x90 &&
          ev[k - 1u].reserved == REC_OPEN_TAG) {
        ev[k - 1u].reserved = 0;
        break;
      }
    }
    if (!ensureCloseNoteCapacity(t)) return false;
    MidiEvent offEv = {offTick, 0x80, n, 0, 0};
    if (insertEventSorted(t, offEv, true)) {
      markSongDirty();
      return true;
    }
    return false;
  }
}

// Synthesize closing Note-Off (or Note-On in reverse) events for any notes still held when recording ends
FLASHMEM static void closeOpenRecordedNotes(int t, uint32_t endTick, bool rev, float curBpm) {
  if (t < 0 || t >= NUM_MIDI_TRACKS || !hasAnyRecNoteOpen(t)) return;
  for (uint8_t n = 0; n < 128; n++) {
    if (isRecNoteOpen(t, n)) {
      closeSingleOpenRecordedNote(t, n, endTick, rev, curBpm);
    }
  }
}

FLASHMEM void midiSeqRebuildAllOverviews(float bpm, uint32_t displayMaxFrames) {
  (void)bpm;
  (void)displayMaxFrames;
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    midiTracks[t].overviewVersion++;
  }
}

static void syncPlayIndexToTickRaw(int t, uint32_t tick) {
  MidiTrack &mt = midiTracks[t];
  const MidiEvent *ev = trackEvents(t);
  uint32_t idx = 0;
  if (transport.speedQuarter < 0) {
    while (idx < mt.eventCount && ev[idx].tick <= tick) idx++;
  } else {
    while (idx < mt.eventCount && ev[idx].tick < tick) idx++;
  }
  mt.playIndex = idx;
}

static void syncPlayIndexToTick(int t, uint32_t tick) {
  SeqEditGuard guard;
  syncPlayIndexToTickRaw(t, tick);
}

static uint32_t lastSeenLoopWrapCount = 0;
static bool wasRunning = false;

static void drainMidiInputRing(float curBpm, int selectedMidiTrack, bool midiThruEnabled);

FLASHMEM void midiSeqOnTransportStart(uint32_t tapeFrame, float bpm) {
  clearAllDeferredNotes();
  lastSeenLoopWrapCount = transport.loopWrapCount;
  uint32_t startTick = framesToMidiTicks(tapeFrame, bpm);
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    syncPlayIndexToTick(t, startTick);
    midiTracks[t].recWindowActive = false;
    midiTracks[t].recEraseCursorTick = startTick;
    clearRecNoteOpenMask(t);
  }
}

FLASHMEM void midiSeqOnTransportStop() {
  // Drain any MIDI input messages that arrived before transport stopped
  drainMidiInputRing(bpm, midiSeqFocusedTrack(), songSettings().midiThru);

  const bool rev = (transport.speedQuarter < 0);
  const uint32_t stopTick = framesToMidiTicks(transport.tapeFrame, bpm);
  bool anyStoppedRec = false;

  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    MidiTrack &mt = midiTracks[t];
    if (mt.recWindowActive || hasAnyRecNoteOpen(t)) {
      advanceRecordReplaceErase(t, stopTick, rev);
      closeOpenRecordedNotes(t, stopTick, rev, bpm);
      mt.recWindowActive = false;
      mt.armMode = ArmMode::Off;
      syncPlayIndexToTick(t, stopTick);
      mt.overviewVersion++;
      anyStoppedRec = true;
    }
  }
  wasRunning = false;
  midiSeqAllNotesOff();
  if (anyStoppedRec) {
    uiForceRedraw();
  }
}

FLASHMEM void midiSeqOnSeek(uint32_t tapeFrame, float bpm) {
  clearAllDeferredNotes();
  lastSeenLoopWrapCount = transport.loopWrapCount;
  const bool rev = (transport.speedQuarter < 0);
  uint32_t tick = framesToMidiTicks(tapeFrame, bpm);
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    if (hasAnyRecNoteOpen(t)) {
      closeOpenRecordedNotes(t, midiTracks[t].recEraseCursorTick, rev, bpm);
    }
    syncPlayIndexToTick(t, tick);
    midiTracks[t].recEraseCursorTick = tick;
  }
  midiSeqAllNotesOff();
}

FLASHMEM static uint8_t midiMsgPortMaskFromCode(uint8_t code) {
  if (code == MIDI_MSG_PORT_TRS) return MIDI_PORT_TRS;
  if (code == MIDI_MSG_PORT_USB) return MIDI_PORT_USB;
  return MIDI_PORT_BOTH;
}

FLASHMEM __attribute__((noinline)) static void dispatchMidiMsgEventSlow(
    int t, uint8_t trackOutCh, const MidiEvent &e) {
  const uint8_t st = e.status;
  if (st == MIDI_MSG_ST_SONG_SEL) {
    if (e.data2 <= 127u) {
      midiSendMsgLowPrio(0xF3u, e.data2, 0u, 2, midiMsgPortMaskFromCode(e.data1));
    }
    return;
  }
  if (st == MIDI_MSG_ST_SET_SPP) {
    uint32_t spp = e.tick / 120u;
    if (spp > 16383u) spp = 16383u;
    midiSendMsgLowPrio(0xF2u, (uint8_t)(spp & 0x7Fu), (uint8_t)((spp >> 7) & 0x7Fu), 3,
                       midiMsgPortMaskFromCode(e.data1));
    return;
  }
  if (st == MIDI_MSG_ST_TRANSPORT) {
    uint8_t rt = (e.data2 == MIDI_MSG_TR_START) ? 0xFAu
               : (e.data2 == MIDI_MSG_TR_CONT)  ? 0xFBu
               : (e.data2 == MIDI_MSG_TR_STOP)  ? 0xFCu : 0u;
    if (rt != 0u) {
      midiSendMsgLowPrio(rt, 0u, 0u, 1, midiMsgPortMaskFromCode(e.data1));
    }
    return;
  }
  if (st == MIDI_MSG_ST_ALL_SOUNDS_OFF || st == MIDI_MSG_ST_ALL_NOTES_OFF) {
    uint8_t rawDest = e.data1;
    uint8_t effDest = (rawDest == MIDI_MSG_DEST_TRK) ? trackOutCh : rawDest;
    uint8_t ccNum = (st == MIDI_MSG_ST_ALL_SOUNDS_OFF) ? 120u : 123u;
    if (effDest >= 1u && effDest <= 16u) {
      midiSendMsgLowPrio((uint8_t)(0xB0u | (effDest - 1u)), ccNum, 0u, 3, MIDI_PORT_BOTH);
    } else if (effDest >= 17u && effDest <= MAX_MIDI_OUT_CHAN) {
      fmSynthCC((int)effDest - 17, ccNum, 0u, (uint8_t)(t >= 0 ? t : 0xFFu));
    }
    return;
  }
  if (st >= MIDI_MSG_ST_BANK_PC_BASE && st <= (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + MIDI_MSG_DEST_MAX)) {
    uint8_t rawDest = (uint8_t)(st - MIDI_MSG_ST_BANK_PC_BASE);
    uint8_t effDest = (rawDest == MIDI_MSG_DEST_TRK) ? trackOutCh : rawDest;
    if (effDest >= 1u && effDest <= 16u) {
      uint8_t ch0 = (uint8_t)(effDest - 1u);
      if (e.data1 <= 127u) {
        midiSendMsgLowPrio((uint8_t)(0xB0u | ch0), 0u, e.data1, 3, MIDI_PORT_BOTH);
      }
      if (e.data2 <= 127u) {
        midiSendMsgLowPrio((uint8_t)(0xC0u | ch0), e.data2, 0u, 2, MIDI_PORT_BOTH);
      }
    } else if (effDest >= 17u && effDest <= MAX_MIDI_OUT_CHAN) {
      int16_t b = (e.data1 <= 127u) ? (int16_t)e.data1 : (int16_t)-1;
      int16_t p = (e.data2 <= 127u) ? (int16_t)e.data2 : (int16_t)-1;
      sf2RequestBankPreset((int)effDest - 17, b, p);
    }
    return;
  }
  if (st >= MIDI_MSG_ST_CC_BASE && st <= (uint8_t)(MIDI_MSG_ST_CC_BASE + MIDI_MSG_DEST_MAX)) {
    if (e.data1 > 127u || e.data2 > 127u) return;
    uint8_t rawDest = (uint8_t)(st - MIDI_MSG_ST_CC_BASE);
    uint8_t effDest = (rawDest == MIDI_MSG_DEST_TRK) ? trackOutCh : rawDest;
    if (effDest >= 1u && effDest <= 16u) {
      midiSendMsgLowPrio((uint8_t)(0xB0u | (effDest - 1u)), e.data1, e.data2, 3, MIDI_PORT_BOTH);
    } else if (effDest >= 17u && effDest <= MAX_MIDI_OUT_CHAN) {
      fmSynthCC((int)effDest - 17, e.data1, e.data2, (uint8_t)(t >= 0 ? t : 0xFFu));
    }
  }
}

// Dispatch due playback events across all unmuted MIDI tracks up to curTick (with forward 128-sample lookahead).
// Safe to call from both 1 kHz usbTimer ISR (fromIsr == true) and loop() / keepStreaming() (fromIsr == false).
static void midiSeqDispatchPlayback(float curBpm, bool fromIsr) {
  if (fromIsr && seqEditDepth != 0) return;

  uint32_t irq = saveIrq();
  if (!fromIsr) {
    seqEditDepth++;
  }
  uint32_t tf = transport.tapeFrame;
  TransportMode tm = transport.mode;
  int32_t speedFp = transport.curSpeedFp;
  uint32_t subFp = transport.subFrameFp;
  bool loopOn = transport.loopEnabled && (transport.punchOutFrame > transport.punchInFrame);
  uint32_t punchInF = transport.punchInFrame;
  uint32_t punchOutF = transport.punchOutFrame;
  uint32_t wrapNow = transport.loopWrapCount;
  restoreIrq(irq);

  if (tm != TransportMode::Running || speedFp == 0) {
    if (!fromIsr) {
      uint32_t irqOut = saveIrq();
      seqEditDepth--;
      restoreIrq(irqOut);
    }
    return;
  }

  if (fromIsr && wrapNow != lastSeenLoopWrapCount) {
    bool anyRecBusy = false;
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      const MidiTrack &mt = midiTracks[t];
      if (mt.recWindowActive || hasAnyRecNoteOpen(t) || mt.armMode != ArmMode::Off) {
        anyRecBusy = true;
        break;
      }
    }
    if (anyRecBusy) {
      return;
    }
    // Pure playback loop wrap: release active sequenced track notes and re-index immediately in ISR
    const uint32_t wrapTick = framesToMidiTicks((speedFp < 0) ? punchOutF : punchInF, curBpm);
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      MidiTrack &mt = midiTracks[t];
      uint32_t snapMask[4];
      uint32_t irqMask = saveIrq();
      memcpy(snapMask, mt.activeNoteMask, sizeof(snapMask));
      memset(mt.activeNoteMask, 0, sizeof(mt.activeNoteMask));
      restoreIrq(irqMask);
      if (mt.outChannel != 0) {
        for (int w = 0; w < 4; w++) {
          uint32_t bits = snapMask[w];
          while (bits != 0u) {
            int b = __builtin_ctz(bits);
            uint8_t note = (uint8_t)((w << 5) + b);
            sendMidiOut(0x80, mt.outChannel, note, 0, MIDI_PORT_BOTH, 0, false, (uint8_t)t);
            bits &= (bits - 1u);
          }
        }
      }
      syncPlayIndexToTickRaw(t, wrapTick);
      mt.recEraseCursorTick = wrapTick;
    }
    lastSeenLoopWrapCount = wrapNow;
  }

  const bool rev = (speedFp < 0);
  const uint32_t absFp = (uint32_t)(rev ? -speedFp : speedFp);
  const uint32_t curTick = framesToMidiTicks(tf, curBpm);
  uint32_t lookaheadTick = curTick;
  if (!rev && speedFp > 0) {
    uint32_t spanFrames = (uint32_t)(((uint64_t)AUDIO_BLOCK_SAMPLES * (uint64_t)absFp + (uint64_t)subFp) >> 16);
    uint32_t lookaheadEndFrame = (spanFrames > 0u)
                                     ? min((uint32_t)MAX_REC_FRAMES, tf + spanFrames - 1u)
                                     : tf;
    if (loopOn && tf < punchOutF && lookaheadEndFrame >= punchOutF) {
      lookaheadEndFrame = (punchOutF > 0u) ? (punchOutF - 1u) : 0u;
    }
    lookaheadTick = framesToMidiTicks(lookaheadEndFrame, curBpm);
  }
  const bool anyMidiSolo = anyTrackSolo();
  const uint32_t nowMs = millis();
  const bool allowSdIo = !fromIsr;

  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    MidiTrack &mt = midiTracks[t];
    if (fromIsr && mt.recWindowActive && mt.armMode == ArmMode::Record) {
      // Wait for loop() to erase replaced events first
      continue;
    }
    const MidiEvent *ev = trackEvents(t);
    const bool trackActive = !mt.muted && (!anyMidiSolo || mt.solo);
    const bool audible = trackActive && (mt.outChannel != 0);
    if (!audible) {
      cancelDeferredNotesForTrack((uint8_t)t);
      clearTrackActiveNotes(t);
    }
    if (rev) {
      while (mt.playIndex > 0 && ev[mt.playIndex - 1].tick >= curTick) {
        const MidiEvent &e = ev[mt.playIndex - 1];
        if (__builtin_expect((e.status & 0x80u) == 0u, 0)) {
          mt.playIndex--;
          continue;
        }
        if (audible) {
          uint8_t hi = e.status & 0xF0;
          uint8_t outStatus = e.status;
          uint8_t outD2 = e.data2;
          if (isNoteOffEv(e)) {
            outStatus = 0x90;
            outD2 = (hi == 0x80 && e.data2 > 0) ? e.data2 : 100;
            bool matchedVelZero = false;
            for (uint32_t k = mt.playIndex - 1; k > 0; k--) {
              const MidiEvent &prev = ev[k - 1];
              if (prev.data1 == e.data1 && (prev.status & 0xF0) == 0x90) {
                outD2 = prev.data2;
                matchedVelZero = (prev.data2 == 0);
                break;
              }
            }
            if (matchedVelZero) {
              mt.playIndex--;
              continue;
            }
          } else if (hi == 0x90) {
            outStatus = 0x80;
            outD2 = 0;
          }
          uint8_t outHi = outStatus & 0xF0;
          if (outHi == 0x80 || (outHi == 0x90 && outD2 == 0)) {
            cancelDeferredNote((uint8_t)t, e.data1);
          }
          if (!sendMidiOut(outStatus, mt.outChannel, e.data1, outD2, MIDI_PORT_BOTH, 0, allowSdIo, (uint8_t)t)) {
            if (!fromIsr || outHi != 0x90 || outD2 == 0 ||
                !enqueueDeferredNote(mt.outChannel, e.data1, outD2, 0, (uint8_t)t)) {
              // Deferred queue full: leave playIndex intact for keepStreaming() / loop()
              break;
            }
          }
          mt.playIndex--;
          if (outHi == 0x90 && outD2 > 0) {
            setTrackNoteActive(t, e.data1, true);
          } else if (outHi == 0x80 || (outHi == 0x90 && outD2 == 0)) {
            setTrackNoteActive(t, e.data1, false);
          }
          mt.lastStatus = outStatus;
          mt.lastData1 = e.data1;
          mt.lastData2 = outD2;
          mt.lastActivityMs = nowMs;
        } else {
          mt.playIndex--;
        }
      }
    } else {
      const uint32_t limitTick = (mt.recWindowActive && mt.armMode == ArmMode::Record) ? curTick : lookaheadTick;
      while (mt.playIndex < mt.eventCount && ev[mt.playIndex].tick <= limitTick) {
        const MidiEvent &e = ev[mt.playIndex];
        if (__builtin_expect((e.status & 0x80u) == 0u, 0)) {
          if (trackActive && isMidiMsgEvent(e)) {
            dispatchMidiMsgEventSlow(t, mt.outChannel, e);
            mt.lastActivityMs = nowMs;
          }
          mt.playIndex++;
          continue;
        }
        if (audible) {
          uint8_t hi = e.status & 0xF0;
          if (hi == 0x90 && e.data2 == 0) {
            mt.playIndex++;
            continue;
          }
          uint8_t sampleOff = 0;
          if (limitTick != curTick) {
            uint32_t evFrame = midiTicksToFrames(e.tick, curBpm);
            if (evFrame > tf) {
              uint32_t off = (uint32_t)(((uint64_t)(evFrame - tf) << 16) / max(1u, absFp));
              sampleOff = (off < AUDIO_BLOCK_SAMPLES) ? (uint8_t)off : (uint8_t)(AUDIO_BLOCK_SAMPLES - 1u);
            }
          }
          if (hi == 0x80) {
            cancelDeferredNote((uint8_t)t, e.data1);
          }
          if (!sendMidiOut(e.status, mt.outChannel, e.data1, e.data2, MIDI_PORT_BOTH, sampleOff, allowSdIo, (uint8_t)t)) {
            if (!fromIsr || hi != 0x90 || e.data2 == 0 ||
                !enqueueDeferredNote(mt.outChannel, e.data1, e.data2, sampleOff, (uint8_t)t)) {
              // Deferred queue full: leave playIndex intact for keepStreaming() / loop()
              break;
            }
          }
          mt.playIndex++;
          if (hi == 0x90 && e.data2 > 0) {
            setTrackNoteActive(t, e.data1, true);
          } else if (hi == 0x80) {
            setTrackNoteActive(t, e.data1, false);
          }
          mt.lastStatus = e.status;
          mt.lastData1 = e.data1;
          mt.lastData2 = e.data2;
          mt.lastActivityMs = nowMs;
        } else {
          mt.playIndex++;
        }
      }
    }
  }
  if (!fromIsr) {
    uint32_t irqOut = saveIrq();
    seqEditDepth--;
    restoreIrq(irqOut);
  }
}

FLASHMEM static void drainMidiInputRing(float curBpm, int selectedMidiTrack, bool midiThruEnabled) {
  if (midiActivityPending || inTail != inHead) {
    midiActivityPending = false;
    noteUserActivity();
  }
  const bool running = (transport.mode == TransportMode::Running);
  const int32_t speedFp = transport.targetSpeedFp;
  const bool rev = (speedFp < 0);
  const bool canRecordSpeed = isValidRecordingSpeedFp(speedFp);
  const uint32_t punchInTick = framesToMidiTicks(transport.punchInFrame, curBpm);
  const uint32_t punchOutTick = framesToMidiTicks(transport.punchOutFrame, curBpm);
  const uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, curBpm);
  const bool loopOn = transport.loopEnabled && (punchOutTick > punchInTick);

  while (inTail != inHead) {
    RawMidiMsg m;
    uint32_t irq = saveIrq();
    const volatile RawMidiMsg &slot = inRing[inTail % IN_RING_SIZE];
    m.status = slot.status;
    m.d1 = slot.d1;
    m.d2 = slot.d2;
    m.source = slot.source;
    m.sampleOffset = slot.sampleOffset;
    m.thruSentMask = slot.thruSentMask;
    m.tapeFrame = slot.tapeFrame;
    m.tMode = slot.tMode;
    uint8_t typeHi = m.status & 0xF0;
    uint8_t inCh1To16 = (m.status & 0x0F) + 1;
    inTail++;
    restoreIrq(irq);

    if (typeHi == 0xB0 && midiMapHandleCc(inCh1To16, m.d1, m.d2)) {
      continue;
    }

    const uint8_t prevMode = instPreviewModalMode();
    if (prevMode == 1u) {
      int pSlot = -1;
      InstType pType = InstType::None;
      bool ready = instPreviewGetReadySlot(pSlot, pType);
      if (typeHi == 0x90 && m.d2 > 0 && !ready) {
        instPreviewEnsureLoaded();
        ready = instPreviewGetReadySlot(pSlot, pType);
      }
      if (ready) {
        uint8_t instDest = (uint8_t)(17 + pSlot);
        uint32_t bit = 1u << (instDest - 1);
        if (!(m.thruSentMask & bit) &&
            (typeHi == 0x90 || typeHi == 0x80 || typeHi == 0xB0 || typeHi == 0xE0)) {
          sendMidiOut(typeHi, instDest, m.d1, m.d2, MIDI_PORT_BOTH, m.sampleOffset, true);
        }
      }
      continue;
    } else if (prevMode == 2u) {
      if ((typeHi == 0x90 || typeHi == 0x80) && samplerBrowserMatchesMidiNote(m.d1)) {
        if (typeHi == 0x90 && m.d2 > 0) {
          samplerBrowserStartPreview();
        }
        continue;
      }
    }

    uint32_t msgTick = framesToMidiTicks(m.tapeFrame, curBpm);
    if (msgTick > maxAllowedTick) msgTick = maxAllowedTick;
    uint32_t nowMs = millis();
    uint8_t thruPortMask = (m.source == 1) ? MIDI_PORT_TRS : MIDI_PORT_BOTH;

    const Page pg = currentPage();
    const int auditionInst = liveAuditionInstIdx(pg);
    const bool msgRunning = running || (m.tMode == TransportMode::Running);
    const int audioRecMidiTrack = midiSeqAudioRecTargetTrack();
    const bool anySoloNow = anyTrackSolo();
    uint32_t thruSentMask = m.thruSentMask; // destinations already dispatched in 250 us ISR
    const bool isLocalTrack = (m.source >= 2 && m.source < 2 + NUM_MIDI_TRACKS);
    const bool isLocalInst  = (m.source >= 10 && m.source < 10 + NUM_INSTRUMENTS);

    if (!msgRunning && !isLocalTrack && !isLocalInst && isMidiNoteEditorOpen() &&
        !isMidiMsgModalOpen() && (typeHi == 0x90 || typeHi == 0x80)) {
      midiNoteEditorExternalMidi(typeHi == 0x90 && m.d2 > 0, m.d1, m.d2);
    }

    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      MidiTrack &mt = midiTracks[t];
      bool chMatch = false;
      if (isLocalTrack) {
        chMatch = (t == ((int)m.source - 2));
      } else if (isLocalInst) {
        chMatch = (mt.armMode != ArmMode::Off) &&
                  (min(mt.outChannel, (uint8_t)MAX_MIDI_OUT_CHAN) == (uint8_t)(17 + ((int)m.source - 10)));
      } else {
        chMatch = (mt.inChannel != MIDI_IN_OFF) && (mt.inChannel == 0 || mt.inChannel == inCh1To16);
      }
      if (!chMatch) continue;

      bool isArmed = (mt.armMode != ArmMode::Off);
      bool isSelected = isLocalTrack ? true : (t == selectedMidiTrack);
      bool isAudioRecTarget = (t == audioRecMidiTrack) && !mt.muted && (!anySoloNow || mt.solo);
      if (!isLocalTrack && !isLocalInst && auditionInst >= 0 && !msgRunning) {
        isArmed = false;
        isSelected = false;
        isAudioRecTarget = false;
      }

      if (isArmed || isSelected || isAudioRecTarget) {
        mt.lastStatus = typeHi;
        mt.lastData1 = m.d1;
        mt.lastData2 = m.d2;
        mt.lastActivityMs = nowMs;
        if (typeHi == 0x90 && m.d2 > 0) {
          setTrackNoteActive(t, m.d1, true);
        } else if (typeHi == 0x80 || (typeHi == 0x90 && m.d2 == 0)) {
          setTrackNoteActive(t, m.d1, false);
        }

        // Fallback trigger if not already dispatched in 250 us ISR (e.g. uncached 5th+ Sampler key)
        if (mt.outChannel > 0) {
          uint8_t outCh = min(mt.outChannel, (uint8_t)MAX_MIDI_OUT_CHAN);
          uint32_t bit = 1u << (outCh - 1);
          bool allowLiveOut = (outCh >= 17) || midiThruEnabled;
          if (allowLiveOut && !(thruSentMask & bit)) {
            uint8_t tagTrk = (uint8_t)t;
            if (audioRecMidiTrack >= 0 && audioRecMidiTrack < NUM_MIDI_TRACKS && audioRecMidiTrack != t) {
              const MidiTrack &rmt = midiTracks[audioRecMidiTrack];
              bool rChMatch = (rmt.inChannel != MIDI_IN_OFF) && (rmt.inChannel == 0 || rmt.inChannel == inCh1To16);
              if (rChMatch && !rmt.muted && (!anySoloNow || rmt.solo) &&
                  min(rmt.outChannel, (uint8_t)MAX_MIDI_OUT_CHAN) == outCh) {
                tagTrk = (uint8_t)audioRecMidiTrack;
              }
            }
            sendMidiOut(typeHi, outCh, m.d1, m.d2, thruPortMask, m.sampleOffset, true, tagTrk);
            thruSentMask |= bit;
          }
        }

        // Record into track if currently inside active recording window
        if (isArmed && canRecordSpeed && (mt.recWindowActive || m.tMode == TransportMode::Running)) {
          bool insidePunch = !transport.punchEnabled ||
                             (rev ? (msgTick > punchInTick && msgTick <= punchOutTick)
                                  : (msgTick >= punchInTick && msgTick < punchOutTick));
          if (loopOn && (rev ? (msgTick < punchInTick || msgTick > punchOutTick) : (msgTick >= punchOutTick))) {
            insidePunch = false;
          }
          if (insidePunch) {
            if (!mt.recWindowActive) {
              mt.recWindowActive = true;
              if (transport.punchEnabled) {
                if (rev && mt.recEraseCursorTick > punchOutTick) mt.recEraseCursorTick = punchOutTick;
                else if (!rev && mt.recEraseCursorTick < punchInTick) mt.recEraseCursorTick = punchInTick;
              }
              if (rev && mt.recEraseCursorTick < msgTick) mt.recEraseCursorTick = msgTick;
              else if (!rev && mt.recEraseCursorTick > msgTick) mt.recEraseCursorTick = msgTick;
              clearRecNoteOpenMask(t);
            }

            if (rev) {
              if (typeHi == 0x90 && m.d2 > 0) {
                // Reverse Note-On: marks the higher-tick end (0x80) of the note in tape coordinates
                advanceRecordReplaceErase(t, msgTick, true);
                if (isRecNoteOpen(t, m.d1)) {
                  closeSingleOpenRecordedNote(t, m.d1, msgTick, true, curBpm);
                }
                if (ensureNotePairCapacity(t)) {
                  MidiEvent ev = {msgTick, 0x80, m.d1, m.d2, REC_OPEN_TAG};
                  if (insertEventSorted(t, ev, true)) {
                    setRecNoteOpen(t, m.d1, true);
                    markSongDirty();
                  }
                }
              } else if (typeHi == 0x80 || (typeHi == 0x90 && m.d2 == 0)) {
                // Reverse Note-Off: marks the lower-tick start (0x90) of the note in tape coordinates
                if (isRecNoteOpen(t, m.d1)) {
                  closeSingleOpenRecordedNote(t, m.d1, msgTick, true, curBpm);
                } else {
                  advanceRecordReplaceErase(t, msgTick, true);
                }
              } else {
                advanceRecordReplaceErase(t, msgTick, true);
                if (midiSeqRemainingPoolEvents() >= countRecOpenNotes(t) + 16u) {
                  MidiEvent ev = {msgTick, typeHi, m.d1, m.d2, 0};
                  if (insertEventSorted(t, ev, true)) {
                    markSongDirty();
                  }
                }
              }
            } else {
              // Forward recording
              if (typeHi == 0x90 && m.d2 > 0) {
                advanceRecordReplaceErase(t, msgTick, false);
                if (isRecNoteOpen(t, m.d1)) {
                  closeSingleOpenRecordedNote(t, m.d1, msgTick, false, curBpm);
                }
                if (ensureNotePairCapacity(t)) {
                  MidiEvent ev = {msgTick, 0x90, m.d1, m.d2, REC_OPEN_TAG};
                  if (insertEventSorted(t, ev, true)) {
                    setRecNoteOpen(t, m.d1, true);
                    markSongDirty();
                  }
                }
              } else if (typeHi == 0x80 || (typeHi == 0x90 && m.d2 == 0)) {
                if (isRecNoteOpen(t, m.d1)) {
                  closeSingleOpenRecordedNote(t, m.d1, msgTick, false, curBpm);
                } else if (mt.armMode == ArmMode::Overdub) {
                  bool hasOpenOnTrack = false;
                  uint32_t onTick = msgTick;
                  MidiEvent *evPool = trackEvents(t);
                  for (uint32_t k = mt.eventCount; k > 0; k--) {
                    const MidiEvent &prev = evPool[k - 1];
                    if (prev.tick > msgTick) continue;
                    if (prev.data1 == m.d1) {
                      if (isNoteOnEv(prev)) {
                        hasOpenOnTrack = true;
                        onTick = prev.tick;
                        break;
                      } else if (isNoteOffEv(prev)) {
                        break;
                      }
                    }
                  }
                  if (hasOpenOnTrack && ensureCloseNoteCapacity(t)) {
                    uint32_t offTick = min(maxAllowedTick, max(msgTick, onTick + 1u));
                    MidiEvent ev = {offTick, 0x80, m.d1, 0, 0};
                    if (insertEventSorted(t, ev, true)) {
                      markSongDirty();
                    }
                  }
                } else {
                  advanceRecordReplaceErase(t, msgTick, false);
                }
              } else {
                advanceRecordReplaceErase(t, msgTick, false);
                if (midiSeqRemainingPoolEvents() >= countRecOpenNotes(t) + 16u) {
                  MidiEvent ev = {msgTick, typeHi, m.d1, m.d2, 0};
                  if (insertEventSorted(t, ev, true)) {
                    markSongDirty();
                  }
                }
              }
            }
          }
        }
      } else if (typeHi == 0x80 || (typeHi == 0x90 && m.d2 == 0)) {
        setTrackNoteActive(t, m.d1, false);
      }
    }

    if (auditionInst >= 0) {
      uint8_t instDest = (uint8_t)(17 + auditionInst);
      uint32_t bit = 1u << (instDest - 1);
      if (!(thruSentMask & bit)) {
        sendMidiOut(typeHi, instDest, m.d1, m.d2, MIDI_PORT_BOTH, m.sampleOffset, true);
        thruSentMask |= bit;
      }
    }
  }
}

FLASHMEM static void drainDeferredNotes() {
  if (deferredTail == deferredHead) return;
  const bool anySolo = anyTrackSolo();
  while (deferredTail != deferredHead) {
    DeferredSeqNote d{};
    uint32_t irq = saveIrq();
    if (deferredTail == deferredHead) {
      restoreIrq(irq);
      break;
    }
    uint32_t idx = deferredTail % DEFERRED_NOTE_CAP;
    d.outDest   = deferredNotes[idx].outDest;
    d.note      = deferredNotes[idx].note;
    d.vel       = deferredNotes[idx].vel;
    d.sampleOff = deferredNotes[idx].sampleOff;
    d.midiTrack = deferredNotes[idx].midiTrack;
    d.cancelled = deferredNotes[idx].cancelled;
    deferredTail = deferredTail + 1u;
    restoreIrq(irq);

    if (d.cancelled != 0u || d.midiTrack >= NUM_MIDI_TRACKS) continue;
    const MidiTrack &mt = midiTracks[d.midiTrack];
    if (mt.muted || (anySolo && !mt.solo) || mt.outChannel != d.outDest) continue;
    if (!isTrackNoteActive(d.midiTrack, d.note)) continue;
    sendMidiOut(0x90, d.outDest, d.note, d.vel, MIDI_PORT_BOTH, 0, true, d.midiTrack);
  }
}

FLASHMEM void midiSeqFastService() {
  if (seqEditDepth != 0) return;
  drainDeferredNotes();
  if (transport.loopWrapCount == lastSeenLoopWrapCount) {
    midiSeqDispatchPlayback(bpm, false);
  }
}

void midiSeqIsrTick() {
  if (transport.mode != TransportMode::Running || seqEditDepth != 0) return;
  midiSeqDispatchPlayback(bpm, true);
}

FLASHMEM void midiSeqService(float curBpm, int selectedMidiTrack, bool midiThruEnabled) {
  fmSynthService();
  drainDeferredNotes();
  uint32_t tf = transport.tapeFrame;
  bool running = (transport.mode == TransportMode::Running);
  if (wasRunning && !running) {
    midiSeqOnTransportStop();
  }
  wasRunning = running;

  const int8_t speedQ = transport.speedQuarter;
  const bool rev = (speedQ < 0);
  const bool canRecordSpeed = (speedQ == DEFAULT_SPEED_QUARTER || speedQ == REVERSE_1X_SPEED_QUARTER);
  uint32_t curTick = framesToMidiTicks(tf, curBpm);
  uint32_t punchInTick = framesToMidiTicks(transport.punchInFrame, curBpm);
  uint32_t punchOutTick = framesToMidiTicks(transport.punchOutFrame, curBpm);
  const bool loopOn = transport.loopEnabled && (punchOutTick > punchInTick);
  uint32_t wrapNow = transport.loopWrapCount;
  const bool loopWrapped = running && (wrapNow != lastSeenLoopWrapCount);

  bool wantRecTrack[NUM_MIDI_TRACKS] = {};

  // 1. Update recording window entry & Record-Replace erasure up to curTick
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    MidiTrack &mt = midiTracks[t];
    if (loopWrapped) {
      if (mt.recWindowActive && mt.armMode == ArmMode::Record) {
        if (rev) {
          advanceRecordReplaceErase(t, punchInTick, true);
        } else if (punchOutTick > 0) {
          advanceRecordReplaceErase(t, punchOutTick - 1u, false);
        }
      }
      continue;
    }

    bool wantRec = false;
    if (running && canRecordSpeed && mt.armMode != ArmMode::Off) {
      if (transport.punchEnabled) {
        wantRec = rev ? (curTick > punchInTick && curTick <= punchOutTick)
                      : (curTick >= punchInTick && curTick < punchOutTick);
      } else if (loopOn) {
        wantRec = rev ? (curTick >= punchInTick && curTick <= punchOutTick)
                      : (curTick < punchOutTick);
      } else {
        wantRec = true;
      }
    }
    wantRecTrack[t] = wantRec;

    if (wantRec && !mt.recWindowActive) {
      mt.recWindowActive = true;
      if (transport.punchEnabled) {
        if (rev && mt.recEraseCursorTick > punchOutTick) mt.recEraseCursorTick = punchOutTick;
        else if (!rev && mt.recEraseCursorTick < punchInTick) mt.recEraseCursorTick = punchInTick;
      }
      if (rev && mt.recEraseCursorTick < curTick) mt.recEraseCursorTick = curTick;
      else if (!rev && mt.recEraseCursorTick > curTick) mt.recEraseCursorTick = curTick;
      clearRecNoteOpenMask(t);
    }

    if (wantRec && mt.recWindowActive && mt.armMode == ArmMode::Record) {
      advanceRecordReplaceErase(t, curTick, rev);
    }
  }

  // 2. Process incoming MIDI events from the input ring (Fallback Thru + Recording + Mapped CCs)
  drainMidiInputRing(curBpm, selectedMidiTrack, midiThruEnabled);
  midiMapService();

  // 2b. Finalize any tracks exiting their recording window (Punch-Out, Manual Disarm, or Loop Wrap)
  if (loopWrapped) {
    uint32_t endTick = rev ? punchInTick : punchOutTick;
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      MidiTrack &mt = midiTracks[t];
      if (mt.recWindowActive || hasAnyRecNoteOpen(t) || mt.armMode != ArmMode::Off) {
        if (mt.recWindowActive && mt.armMode == ArmMode::Record) {
          if (rev) advanceRecordReplaceErase(t, punchInTick, true);
          else if (punchOutTick > 0) advanceRecordReplaceErase(t, punchOutTick - 1u, false);
        }
        closeOpenRecordedNotes(t, endTick, rev, curBpm);
        mt.recWindowActive = false;
        mt.armMode = ArmMode::Off;
        mt.overviewVersion++;
        uiForceRedraw();
      }
    }
    midiSeqAllNotesOff();
    uint32_t wrapTick = rev ? punchOutTick : punchInTick;
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      syncPlayIndexToTick(t, wrapTick);
      midiTracks[t].recEraseCursorTick = wrapTick;
    }
    lastSeenLoopWrapCount = wrapNow;
  } else {
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      MidiTrack &mt = midiTracks[t];
      if (!wantRecTrack[t] && (mt.recWindowActive || hasAnyRecNoteOpen(t))) {
        uint32_t endTick = curTick;
        if (transport.punchEnabled || loopOn) {
          if (rev && curTick <= punchInTick) endTick = punchInTick;
          else if (!rev && curTick >= punchOutTick) endTick = punchOutTick;
        }
        if (mt.recWindowActive && mt.armMode == ArmMode::Record) {
          if (rev) advanceRecordReplaceErase(t, endTick, true);
          else if (endTick > 0) advanceRecordReplaceErase(t, (!rev && endTick == punchOutTick) ? (endTick - 1u) : endTick, false);
        }
        closeOpenRecordedNotes(t, endTick, rev, curBpm);
        mt.recWindowActive = false;
        mt.armMode = ArmMode::Off;
        syncPlayIndexToTick(t, curTick);
        mt.overviewVersion++;
        uiForceRedraw();
      }
    }
  }

  // 3. Play back recorded MIDI events on all unmuted tracks up to curTick
  midiSeqDispatchPlayback(curBpm, false);
}

FLASHMEM const MidiEvent *midiSeqEvents(int t, uint32_t &count) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) { count = 0; return nullptr; }
  count = midiTracks[t].eventCount;
  return trackEvents(t);
}

// ---- SD Card Persistence (`MIDI.DAT`)
struct MidiFileHeader {
  char magic[4];       // "M8MD"
  uint16_t version;    // 2
  uint16_t numTracks;  // 8 (NUM_MIDI_TRACKS)
  struct TrackMeta {
    uint8_t inChannel;
    uint8_t outChannel;
    uint8_t muted;
    uint8_t trigMode;
    uint8_t armMode;
    uint8_t solo;
    uint8_t reserved[2];
    uint32_t eventCount;
  } tracks[NUM_MIDI_TRACKS];
};

static_assert(sizeof(MidiEvent) == 8, "MidiEvent must be 8 bytes");
static_assert(sizeof(MidiFileHeader) <= 512, "MidiFileHeader must fit in one 512-byte sector");

// Stage DMAMEM eventPool reads/writes through RAM1 stack batches so SdFat's
// DMA_SDIO never DMAs directly to/from cached RAM2 (DMAMEM) without cache maintenance.
static constexpr uint32_t MIDI_IO_BATCH = 32;

FLASHMEM bool midiSeqSave(FsFile &f) {
  MidiFileHeader hdr{};
  memcpy(hdr.magic, "M8MD", 4);
  hdr.version = 2;
  hdr.numTracks = NUM_MIDI_TRACKS;
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    hdr.tracks[t].inChannel = midiTracks[t].inChannel;
    hdr.tracks[t].outChannel = midiTracks[t].outChannel;
    hdr.tracks[t].muted = midiTracks[t].muted ? 1 : 0;
    hdr.tracks[t].trigMode = (uint8_t)midiTracks[t].trigMode;
    hdr.tracks[t].armMode = (uint8_t)midiTracks[t].armMode;
    hdr.tracks[t].solo = midiTracks[t].solo ? 1 : 0;
    hdr.tracks[t].eventCount = min(midiTracks[t].eventCount, MAX_MIDI_EVENTS_PER_TRACK);
  }
  if (!f.seekSet(0)) return false;
  if (f.write(&hdr, sizeof(hdr)) != (int)sizeof(hdr)) return false;

  MidiEvent batch[MIDI_IO_BATCH];
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    const MidiEvent *ev = trackEvents(t);
    uint32_t n = hdr.tracks[t].eventCount;
    uint32_t offset = 0;
    while (offset < n) {
      uint32_t chunkCount = min(MIDI_IO_BATCH, n - offset);
      memcpy(batch, &ev[offset], chunkCount * sizeof(MidiEvent));
      for (uint32_t i = 0; i < chunkCount; i++) {
        batch[i].reserved = 0;
      }
      size_t bytes = chunkCount * sizeof(MidiEvent);
      if (f.write(batch, bytes) != bytes) return false;
      offset += chunkCount;
    }
  }
  f.truncate();
  f.sync();
  return true;
}

FLASHMEM bool midiSeqLoad(FsFile &f, float bpm, uint32_t displayMaxFrames) {
  SeqEditGuard guard;
  midiSeqClearAll();
  if (!f.seekSet(0)) return false;

  char magic[4];
  uint16_t version = 0;
  uint16_t numTracks = 0;
  if (f.read(magic, 4) != 4 || memcmp(magic, "M8MD", 4) != 0) return false;
  if (f.read(&version, 2) != 2 || f.read(&numTracks, 2) != 2) return false;
  if (version != 2 || numTracks == 0 || numTracks > 16) return false;

  uint32_t fileTrackCounts[16] = {};
  uint32_t trackCounts[NUM_MIDI_TRACKS] = {};
  uint32_t budgetLeft = MAX_MIDI_EVENTS_TOTAL;
  int count = min((int)numTracks, NUM_MIDI_TRACKS);

  for (int t = 0; t < (int)numTracks; t++) {
    MidiFileHeader::TrackMeta meta{};
    if (f.read(&meta, sizeof(meta)) != (int)sizeof(meta)) return false;
    fileTrackCounts[t] = meta.eventCount;
    if (t < count) {
      MidiTrack &mt = midiTracks[t];
      mt.inChannel = constrain(meta.inChannel, (uint8_t)0, (uint8_t)MIDI_IN_OFF);
      mt.outChannel = constrain(meta.outChannel, (uint8_t)0, (uint8_t)MAX_MIDI_OUT_CHAN);
      mt.muted = meta.muted != 0;
      mt.solo = meta.solo != 0;
      mt.trigMode = (meta.trigMode == 1) ? TrigMode::Threshold : TrigMode::Manual;
      uint8_t arm = meta.armMode;
      mt.armMode = (arm == (uint8_t)ArmMode::Record)  ? ArmMode::Record :
                   (arm == (uint8_t)ArmMode::Overdub) ? ArmMode::Overdub : ArmMode::Off;
      uint32_t take = min(meta.eventCount, budgetLeft);
      trackCounts[t] = take;
      budgetLeft -= take;
    }
  }

  MidiEvent batch[MIDI_IO_BATCH];
  for (int t = 0; t < count; t++) {
    MidiTrack &mt = midiTracks[t];
    uint32_t n = trackCounts[t];
    if (n > 0 && !ensureTrackPoolCap(t, n)) {
      mt.eventCount = 0;
      return false;
    }
    MidiEvent *ev = trackEvents(t);
    uint32_t offset = 0;
    while (offset < n) {
      uint32_t chunkCount = min(MIDI_IO_BATCH, n - offset);
      size_t bytes = chunkCount * sizeof(MidiEvent);
      if (f.read(batch, bytes) != (int)bytes) {
        mt.eventCount = 0;
        return false;
      }
      memcpy(&ev[offset], batch, bytes);
      offset += chunkCount;
    }
    if (fileTrackCounts[t] > n) {
      uint64_t skipBytes = (uint64_t)(fileTrackCounts[t] - n) * sizeof(MidiEvent);
      uint64_t nextPos = f.curPosition() + skipBytes;
      if (nextPos > f.fileSize() || !f.seekSet(nextPos)) {
        mt.eventCount = 0;
        return false;
      }
    }
    mt.eventCount = n;
    for (uint32_t i = 0; i < n; i++) {
      MidiEvent &e = ev[i];
      e.reserved = 0;
      if ((e.status & 0xF0) == 0x90 && e.data2 == 0) {
        e.status = 0x80;
      }
    }
  }
  midiSeqRebuildAllOverviews(bpm, displayMaxFrames);
  return true;
}

FLASHMEM bool midiSeqCopyRegionToClip(int srcTrack, uint32_t startFrame, uint32_t endFrame, float bpm) {
  if (srcTrack < 0 || srcTrack >= NUM_MIDI_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  uint32_t startTick = framesToMidiTicks(startFrame, bpm);
  uint32_t endTick = max(startTick + 1u, framesToMidiTicks(endFrame, bpm));
  uint32_t regionTicks = endTick - startTick;

  FsFile clipFile = SD.sdfs.open(MIDI_CLIP_FILE_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (!clipFile.isOpen()) return false;

  const MidiTrack &mt = midiTracks[srcTrack];
  const MidiEvent *ev = trackEvents(srcTrack);
  MidiEvent batch[MIDI_IO_BATCH];
  uint32_t batchCount = 0;
  uint32_t openNotes[4] = {}; // 128-bit mask of notes turned on within [startTick, endTick)
  bool ok = true;

  auto flushBatch = [&]() -> bool {
    if (batchCount == 0) return true;
    size_t bytes = batchCount * sizeof(MidiEvent);
    bool wrote = (clipFile.write(batch, bytes) == bytes);
    batchCount = 0;
    return wrote;
  };

  for (uint32_t i = 0; i < mt.eventCount; i++) {
    const MidiEvent &e = ev[i];
    if (e.tick < startTick) continue;
    if (e.tick > endTick) break;

    uint8_t note = e.data1 & 0x7F;
    bool isNoteOn = isNoteOnEv(e);
    bool isNoteOff = isNoteOffEv(e);

    if (e.tick == endTick) {
      // At exact endTick boundary, only include NoteOffs for notes opened inside the region
      if (!isNoteOff || !(openNotes[note >> 5] & (1u << (note & 31)))) {
        continue;
      }
    }

    if (isNoteOn) {
      openNotes[note >> 5] |= (1u << (note & 31));
    } else if (isNoteOff) {
      openNotes[note >> 5] &= ~(1u << (note & 31));
    }

    MidiEvent rel = e;
    if (isNoteOff) rel.status = 0x80;
    rel.reserved = 0;
    rel.tick = min(e.tick - startTick, regionTicks - 1u);
    batch[batchCount++] = rel;
    if (batchCount == MIDI_IO_BATCH && !flushBatch()) {
      ok = false;
      break;
    }
  }

  // Synthesize NoteOffs at end of region for any notes still open so pasted clips never stick
  if (ok) {
    uint32_t endRelTick = (regionTicks > 0) ? (regionTicks - 1u) : 0u;
    for (uint8_t n = 0; n < 128; n++) {
      if (openNotes[n >> 5] & (1u << (n & 31))) {
        MidiEvent offEv = {endRelTick, 0x80, n, 0, 0};
        batch[batchCount++] = offEv;
        if (batchCount == MIDI_IO_BATCH && !flushBatch()) {
          ok = false;
          break;
        }
      }
    }
  }

  if (ok && !flushBatch()) {
    ok = false;
  }

  clipFile.truncate();
  clipFile.sync();
  clipFile.close();
  return ok;
}

FLASHMEM static bool pasteClipImpl(int dstTrack, uint32_t destStartFrame, uint32_t regionFrames,
                                   float bpm, bool liveMode) {
  if (dstTrack < 0 || dstTrack >= NUM_MIDI_TRACKS || regionFrames == 0 || destStartFrame >= MAX_REC_FRAMES) {
    return false;
  }
  if (liveMode) {
    midiSeqSilenceTarget(dstTrack, -1);
  } else if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  uint32_t destStartTick = framesToMidiTicks(destStartFrame, bpm);
  uint32_t destEndFrame = min((uint32_t)MAX_REC_FRAMES, destStartFrame + regionFrames);
  uint32_t destEndTick = max(destStartTick + 1u, framesToMidiTicks(destEndFrame, bpm));
  uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, bpm);

  FsFile clipFile = SD.sdfs.open(MIDI_CLIP_FILE_PATH, O_RDONLY);
  if (!clipFile.isOpen()) {
    if (!liveMode) return false;
    eraseEventsInRange(dstTrack, destStartTick, destEndTick - 1u);
    syncPlayIndexToTick(dstTrack, framesToMidiTicks(transport.tapeFrame, bpm));
    midiSeqRebuildAllOverviews(bpm, songMaxFrames());
    return true;
  }

  // Replace existing events in destination region [destStartTick, destEndTick - 1]
  eraseEventsInRange(dstTrack, destStartTick, destEndTick - 1u);

  MidiEvent batch[MIDI_IO_BATCH];
  uint32_t totalEvents = (uint32_t)(clipFile.fileSize() / sizeof(MidiEvent));
  uint32_t offset = 0;
  uint32_t pasteOpen[4] = {};
  bool poolFull = false;

  while (offset < totalEvents) {
    uint32_t chunkCount = min(MIDI_IO_BATCH, totalEvents - offset);
    size_t bytes = chunkCount * sizeof(MidiEvent);
    int rd = clipFile.read(batch, bytes);
    if (rd <= 0) break;
    uint32_t got = (uint32_t)rd / sizeof(MidiEvent);
    for (uint32_t i = 0; i < got; i++) {
      MidiEvent ev = batch[i];
      ev.reserved = 0;
      uint8_t hi = ev.status & 0xF0;
      if (hi == 0x90 && ev.data2 == 0) {
        ev.status = 0x80;
        hi = 0x80;
      }
      uint64_t absTick = (uint64_t)destStartTick + (uint64_t)ev.tick;
      if (absTick > maxAllowedTick) absTick = maxAllowedTick;
      ev.tick = (uint32_t)absTick;

      uint8_t note = ev.data1 & 0x7F;
      uint32_t bit = 1u << (note & 31);
      uint32_t openCnt = (uint32_t)(__builtin_popcount(pasteOpen[0]) +
                                    __builtin_popcount(pasteOpen[1]) +
                                    __builtin_popcount(pasteOpen[2]) +
                                    __builtin_popcount(pasteOpen[3]));
      if (hi == 0x90) {
        if (midiSeqRemainingPoolEvents() >= openCnt + 2u) {
          if (insertEventSorted(dstTrack, ev)) {
            pasteOpen[note >> 5] |= bit;
          } else {
            poolFull = true;
          }
        } else {
          poolFull = true;
        }
      } else if (hi == 0x80) {
        if (insertEventSorted(dstTrack, ev)) {
          pasteOpen[note >> 5] &= ~bit;
        } else if (pasteOpen[note >> 5] & bit) {
          poolFull = true;
        }
      } else {
        if (midiSeqRemainingPoolEvents() >= openCnt + 16u) {
          if (!insertEventSorted(dstTrack, ev)) {
            poolFull = true;
          }
        } else {
          poolFull = true;
        }
      }
    }
    offset += got;
    if (liveMode) keepStreaming();
  }

  for (uint8_t n = 0; n < 128; n++) {
    if (pasteOpen[n >> 5] & (1u << (n & 31))) {
      MidiEvent offEv = {min(maxAllowedTick, destEndTick - 1u), 0x80, n, 0, 0};
      insertEventSorted(dstTrack, offEv);
    }
  }

  clipFile.close();
  syncPlayIndexToTick(dstTrack, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  if (poolFull && !liveMode) {
    uiShowToast("MIDI POOL FULL");
  }
  return true;
}

FLASHMEM bool midiSeqPasteClipToTrack(int dstTrack, uint32_t destStartFrame, uint32_t regionFrames, float bpm) {
  return pasteClipImpl(dstTrack, destStartFrame, regionFrames, bpm, false);
}

FLASHMEM bool midiSeqClearRegionNotesLive(int track, uint32_t startTick, uint32_t endTick, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || startTick >= endTick) return false;
  midiSeqSilenceTarget(track, -1);

  {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    MidiEvent *ev = trackEvents(track);
    uint32_t n = mt.eventCount;
    uint32_t writeIdx = 0;
    uint32_t openBefore[4] = {};
    uint32_t openInside[4] = {};
    bool needSort = false;

    for (uint32_t i = 0; i < n; i++) {
      MidiEvent e = ev[i];
      uint8_t hi = e.status & 0xF0;
      bool isNote = (hi == 0x80 || hi == 0x90);
      bool isNoteOn = (hi == 0x90 && e.data2 > 0);
      bool isNoteOff = (hi == 0x80 || (hi == 0x90 && e.data2 == 0));
      uint8_t note = e.data1 & 0x7F;
      uint32_t bit = 1u << (note & 31);

      if (e.tick < startTick) {
        if (isNoteOn) openBefore[note >> 5] |= bit;
        else if (isNoteOff) openBefore[note >> 5] &= ~bit;
        if (writeIdx != i) ev[writeIdx] = e;
        writeIdx++;
      } else if (e.tick < endTick) {
        if (!isNote) {
          if (writeIdx != i) ev[writeIdx] = e;
          writeIdx++;
        } else if (isNoteOn) {
          if (openBefore[note >> 5] & bit) {
            openBefore[note >> 5] &= ~bit;
            MidiEvent offEv = {startTick, 0x80, note, 0, 0};
            ev[writeIdx++] = offEv;
            needSort = true;
          }
          openInside[note >> 5] |= bit;
        } else if (isNoteOff) {
          if (openBefore[note >> 5] & bit) {
            openBefore[note >> 5] &= ~bit;
            e.tick = startTick;
            e.status = 0x80;
            e.data2 = 0;
            ev[writeIdx++] = e;
            needSort = true;
          } else {
            openInside[note >> 5] &= ~bit;
          }
        }
      } else {
        if (isNote) {
          if (isNoteOff) {
            if (openBefore[note >> 5] & bit) {
              openBefore[note >> 5] &= ~bit;
              e.tick = startTick;
              e.status = 0x80;
              e.data2 = 0;
              ev[writeIdx++] = e;
              needSort = true;
              continue;
            }
            if (openInside[note >> 5] & bit) {
              openInside[note >> 5] &= ~bit;
              continue;
            }
          } else if (isNoteOn) {
            openBefore[note >> 5] &= ~bit;
            openInside[note >> 5] &= ~bit;
          }
        }
        if (writeIdx != i) ev[writeIdx] = e;
        writeIdx++;
      }
    }

    mt.eventCount = writeIdx;
    if (needSort && writeIdx > 1) {
      for (uint32_t i = 1; i < writeIdx; i++) {
        MidiEvent key = ev[i];
        bool keyIsOff = isNoteOffEv(key);
        uint32_t j = i;
        while (j > 0 && (ev[j - 1].tick > key.tick ||
                         (ev[j - 1].tick == key.tick && keyIsOff && !isNoteOffEv(ev[j - 1])))) {
          ev[j] = ev[j - 1];
          j--;
        }
        ev[j] = key;
      }
    }
    mt.overviewVersion++;
  }

  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  markSongDirty();
  return true;
}

FLASHMEM bool midiSeqRestoreClipLive(int dstTrack, uint32_t destStartFrame, uint32_t regionFrames, float bpm) {
  return pasteClipImpl(dstTrack, destStartFrame, regionFrames, bpm, true);
}

struct MidiTrackUndoHeader {
  char magic[4];      // "M8MU"
  uint16_t version;   // 1
  uint8_t track;
  uint8_t muted;
  uint32_t eventCount;
};
static_assert(sizeof(MidiTrackUndoHeader) == 12, "MidiTrackUndoHeader must be 12 bytes");

FLASHMEM bool midiSeqSaveTrackUndoSnapshot(int track) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  FsFile f = SD.sdfs.open(MIDI_GEN_UNDO_FILE_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;

  MidiTrackUndoHeader hdr{};
  uint32_t n = 0;
  {
    SeqEditGuard guard;
    const MidiTrack &mt = midiTracks[track];
    n = min(mt.eventCount, MAX_MIDI_EVENTS_TOTAL);
    memcpy(hdr.magic, "M8MU", 4);
    hdr.version = 1;
    hdr.track = (uint8_t)track;
    hdr.muted = mt.muted ? 1u : 0u;
    hdr.eventCount = n;
  }

  bool ok = (f.write(&hdr, sizeof(hdr)) == (int)sizeof(hdr));
  MidiEvent batch[MIDI_IO_BATCH];
  uint32_t offset = 0;
  uint32_t batchIter = 0;

  while (ok && offset < n) {
    uint32_t chunkCount = min(MIDI_IO_BATCH, n - offset);
    size_t bytes = chunkCount * sizeof(MidiEvent);
    {
      SeqEditGuard guard;
      uint32_t curCnt = midiTracks[track].eventCount;
      if (offset >= curCnt) break;
      if (offset + chunkCount > curCnt) {
        chunkCount = curCnt - offset;
        bytes = chunkCount * sizeof(MidiEvent);
      }
      memcpy(batch, &trackEvents(track)[offset], bytes);
    }
    for (uint32_t i = 0; i < chunkCount; i++) {
      batch[i].reserved = 0;
    }
    if (f.write(batch, bytes) != bytes) {
      ok = false;
      break;
    }
    offset += chunkCount;
    if ((++batchIter & 7u) == 0u) {
      keepStreaming();
    }
  }

  f.truncate();
  f.sync();
  f.close();
  if (!ok && SD.sdfs.exists(MIDI_GEN_UNDO_FILE_PATH)) {
    SD.sdfs.remove(MIDI_GEN_UNDO_FILE_PATH);
  }
  return ok;
}

FLASHMEM bool midiSeqRestoreTrackUndoSnapshot(int track, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  midiSeqSilenceTarget(track, -1);

  FsFile f = SD.sdfs.open(MIDI_GEN_UNDO_FILE_PATH, O_RDONLY);
  if (!f.isOpen()) return false;

  MidiTrackUndoHeader hdr{};
  if (f.read(&hdr, sizeof(hdr)) != (int)sizeof(hdr) ||
      memcmp(hdr.magic, "M8MU", 4) != 0 || hdr.version != 1) {
    f.close();
    return false;
  }

  uint32_t n = 0;
  {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    mt.eventCount = 0;
    mt.playIndex = 0;
    mt.recWindowActive = false;
    clearRecNoteOpenMask(track);

    uint32_t otherUsed = 0;
    for (int k = 0; k < NUM_MIDI_TRACKS; k++) {
      if (k != track) otherUsed += midiTracks[k].eventCount;
    }
    uint32_t maxFit = (otherUsed < MAX_MIDI_EVENTS_TOTAL) ? (MAX_MIDI_EVENTS_TOTAL - otherUsed) : 0u;
    n = min(hdr.eventCount, maxFit);
    if (n > 0 && !ensureTrackPoolCap(track, n)) {
      f.close();
      return false;
    }
  }

  MidiEvent batch[MIDI_IO_BATCH];
  uint32_t offset = 0;
  uint32_t batchIter = 0;
  while (offset < n) {
    uint32_t chunkCount = min(MIDI_IO_BATCH, n - offset);
    size_t bytes = chunkCount * sizeof(MidiEvent);
    int rd = f.read(batch, bytes);
    if (rd != (int)bytes) {
      n = offset;
      break;
    }
    for (uint32_t i = 0; i < chunkCount; i++) {
      batch[i].reserved = 0;
      if ((batch[i].status & 0xF0) == 0x90 && batch[i].data2 == 0) {
        batch[i].status = 0x80;
      }
    }
    {
      SeqEditGuard guard;
      memcpy(&trackEvents(track)[offset], batch, bytes);
    }
    offset += chunkCount;
    if ((++batchIter & 7u) == 0u) {
      keepStreaming();
    }
  }
  f.close();

  {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    mt.eventCount = n;
    mt.muted = (hdr.muted != 0);
    mt.overviewVersion++;
  }
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  return true;
}

FLASHMEM bool midiSeqDeleteRegion(int track, uint32_t startFrame, uint32_t endFrame, float bpm,
                                  MidiClearMode mode) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  uint32_t startTick = framesToMidiTicks(startFrame, bpm);
  uint32_t endTick = max(startTick + 1u, framesToMidiTicks(endFrame, bpm));
  if (mode == MidiClearMode::All) {
    eraseEventsInRange(track, startTick, endTick - 1u);
  } else {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    MidiEvent *ev = trackEvents(track);
    uint32_t n = mt.eventCount;
    uint32_t writeIdx = 0;
    uint32_t openBefore[4] = {};
    uint32_t openInside[4] = {};
    bool needSort = false;

    for (uint32_t i = 0; i < n; i++) {
      MidiEvent e = ev[i];
      uint8_t hi = e.status & 0xF0;
      bool isNote = (hi == 0x80 || hi == 0x90);
      bool isNoteOn = isNoteOnEv(e);
      bool isNoteOff = isNoteOffEv(e);
      uint8_t note = e.data1 & 0x7F;
      uint32_t bit = 1u << (note & 31);

      if (e.tick < startTick) {
        if (isNoteOn) openBefore[note >> 5] |= bit;
        else if (isNoteOff) openBefore[note >> 5] &= ~bit;
        if (writeIdx != i) ev[writeIdx] = e;
        writeIdx++;
      } else if (e.tick < endTick) {
        if (mode == MidiClearMode::CcPb) {
          if (isNote) {
            if (writeIdx != i) ev[writeIdx] = e;
            writeIdx++;
          }
        } else {
          // MidiClearMode::Notes
          if (!isNote) {
            if (writeIdx != i) ev[writeIdx] = e;
            writeIdx++;
          } else if (isNoteOn) {
            if (openBefore[note >> 5] & bit) {
              openBefore[note >> 5] &= ~bit;
              MidiEvent offEv = {startTick, 0x80, note, 0, 0};
              ev[writeIdx++] = offEv;
              needSort = true;
            }
            openInside[note >> 5] |= bit;
          } else if (isNoteOff) {
            if (openBefore[note >> 5] & bit) {
              openBefore[note >> 5] &= ~bit;
              e.tick = startTick;
              e.status = 0x80;
              e.data2 = 0;
              ev[writeIdx++] = e;
              needSort = true;
            } else {
              openInside[note >> 5] &= ~bit;
            }
          }
        }
      } else {
        if (mode == MidiClearMode::Notes && isNote) {
          if (isNoteOff) {
            if (openBefore[note >> 5] & bit) {
              openBefore[note >> 5] &= ~bit;
              e.tick = startTick;
              e.status = 0x80;
              e.data2 = 0;
              ev[writeIdx++] = e;
              needSort = true;
              continue;
            }
            if (openInside[note >> 5] & bit) {
              openInside[note >> 5] &= ~bit;
              continue;
            }
          } else if (isNoteOn) {
            openBefore[note >> 5] &= ~bit;
            openInside[note >> 5] &= ~bit;
          }
        }
        if (writeIdx != i) ev[writeIdx] = e;
        writeIdx++;
      }
    }
    mt.eventCount = writeIdx;
    if (needSort && writeIdx > 1) {
      for (uint32_t i = 1; i < writeIdx; i++) {
        MidiEvent key = ev[i];
        bool keyIsOff = isNoteOffEv(key);
        uint32_t j = i;
        while (j > 0 && (ev[j - 1].tick > key.tick ||
                         (ev[j - 1].tick == key.tick && keyIsOff && !isNoteOffEv(ev[j - 1])))) {
          ev[j] = ev[j - 1];
          j--;
        }
        ev[j] = key;
      }
    }
    mt.overviewVersion++;
  }
  if (midiTracks[track].eventCount == 0) {
    midiTracks[track].muted = false;
  }
  midiSeqAllNotesOff();
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

FLASHMEM bool midiSeqCropRegion(int track, uint32_t startFrame, uint32_t endFrame, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  uint32_t startTick = framesToMidiTicks(startFrame, bpm);
  uint32_t endTick = max(startTick + 1u, framesToMidiTicks(endFrame, bpm));
  uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, bpm);
  if (endTick > maxAllowedTick && maxAllowedTick > startTick) {
    endTick = maxAllowedTick;
  }

  if (startTick > 0) {
    eraseEventsInRange(track, 0, startTick - 1u);
  }
  eraseEventsInRange(track, endTick, 0xFFFFFFFFu);

  if (midiTracks[track].eventCount == 0) {
    midiTracks[track].muted = false;
  }
  midiSeqAllNotesOff();
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

FLASHMEM bool midiSeqTrimRegion(int track, uint32_t startFrame, uint32_t endFrame, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  uint32_t startTick = framesToMidiTicks(startFrame, bpm);
  uint32_t endTick = max(startTick + 1u, framesToMidiTicks(endFrame, bpm));
  uint32_t gapTicks = endTick - startTick;

  eraseEventsInRange(track, startTick, endTick - 1u);
  {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    MidiEvent *ev = trackEvents(track);
    uint32_t n = mt.eventCount;
    bool shifted = false;
    for (uint32_t i = 0; i < n; i++) {
      if (ev[i].reserved == REC_OPEN_TAG) continue;
      if (ev[i].tick >= endTick) {
        ev[i].tick -= gapTicks;
        shifted = true;
      }
    }
    if (shifted) {
      mt.overviewVersion++;
    }
  }

  if (midiTracks[track].eventCount == 0) {
    midiTracks[track].muted = false;
  }
  midiSeqAllNotesOff();
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

FLASHMEM bool midiSeqQuantizeRegion(int track, uint32_t startFrame, uint32_t endFrame, uint32_t gridTicks, float bpm,
                                    uint8_t strengthPct, uint8_t swingPct) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || startFrame >= endFrame || gridTicks == 0) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  MidiTrack &mt = midiTracks[track];
  uint32_t n = mt.eventCount;
  if (n == 0) return false;
  SeqEditGuard guard;

  MidiEvent *ev = trackEvents(track);
  uint32_t startTick = framesToMidiTicks(startFrame, bpm);
  uint32_t endTick = max(startTick + 1u, framesToMidiTicks(endFrame, bpm));
  uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, bpm);

  uint32_t firstGrid = ((startTick + gridTicks - 1u) / gridTicks) * gridTicks;
  uint32_t lastGrid = ((endTick - 1u) / gridTicks) * gridTicks;
  bool hasRegionGrid = (firstGrid <= lastGrid);
  const uint8_t effStrength = (uint8_t)constrain((int)strengthPct, 10, 100);
  const uint8_t effSwing = ((gridTicks % 3u) != 0u) ? 50u : (uint8_t)constrain((int)swingPct, 50, 75);

  auto quantizeTick = [&](uint32_t t) FLASHMEM -> uint32_t {
    uint64_t idx = ((uint64_t)t + (uint64_t)(gridTicks / 2u)) / (uint64_t)gridTicks;
    uint64_t q = idx * (uint64_t)gridTicks;
    if (hasRegionGrid) {
      if (q < (uint64_t)firstGrid) {
        q = firstGrid;
        idx = q / (uint64_t)gridTicks;
      } else if (q > (uint64_t)lastGrid) {
        q = lastGrid;
        idx = q / (uint64_t)gridTicks;
      }
    }
    if (effSwing > 50u && (idx & 1ULL) != 0ULL) {
      q += ((uint64_t)(effSwing - 50u) * 2ULL * (uint64_t)gridTicks + 50ULL) / 100ULL;
    }
    int64_t diff = (int64_t)q - (int64_t)t;
    int64_t blended = (int64_t)t + (diff * (int64_t)effStrength + ((diff >= 0) ? 50LL : -50LL)) / 100LL;
    int64_t hiLim = (int64_t)min(maxAllowedTick, (endTick > startTick + 1u) ? (endTick - 1u) : endTick);
    int64_t clamped = constrain(blended, (int64_t)startTick, max((int64_t)startTick, hiLim));
    return (uint32_t)clamped;
  };

  int32_t openIdx[128];
  uint32_t origOnTick[128];
  for (int i = 0; i < 128; i++) {
    openIdx[i] = -1;
    origOnTick[i] = 0;
  }

  bool changed = false;
  for (uint32_t i = 0; i < n; i++) {
    ev[i].reserved = 0;
    uint8_t hi = ev[i].status & 0xF0;
    if (hi == 0x90 || hi == 0x80) {
      uint8_t note = ev[i].data1 & 0x7F;
      bool isOn = (hi == 0x90);
      if (isOn) {
        if (ev[i].tick >= startTick && ev[i].tick < endTick) {
          openIdx[note] = (int32_t)i;
          origOnTick[note] = ev[i].tick;
          uint32_t qOn = quantizeTick(ev[i].tick);
          if (qOn != ev[i].tick) {
            ev[i].tick = qOn;
            changed = true;
          }
        } else {
          openIdx[note] = -1;
        }
      } else {
        if (openIdx[note] >= 0) {
          int32_t onI = openIdx[note];
          uint32_t origOn = origOnTick[note];
          uint32_t origDur = (ev[i].tick > origOn) ? (ev[i].tick - origOn) : 1u;
          uint32_t newOn = ev[onI].tick;
          uint64_t newOff = (uint64_t)newOn + (uint64_t)origDur;
          if (newOff > (uint64_t)maxAllowedTick) newOff = maxAllowedTick;
          if (newOff <= (uint64_t)newOn && newOn < maxAllowedTick) newOff = newOn + 1u;
          if ((uint32_t)newOff != ev[i].tick) {
            ev[i].tick = (uint32_t)newOff;
            changed = true;
          }
          openIdx[note] = -1;
        }
      }
    } else if (!isMidiMsgEvent(ev[i])) {
      if (ev[i].tick >= startTick && ev[i].tick < endTick) {
        uint32_t qTick = quantizeTick(ev[i].tick);
        if (qTick != ev[i].tick) {
          ev[i].tick = qTick;
          changed = true;
        }
      }
    }
  }

  if (!changed) return true;

  // Re-sort events by tick (at identical ticks, Note-Offs precede Note-Ons)
  for (uint32_t i = 1; i < n; i++) {
    MidiEvent key = ev[i];
    bool keyIsOff = isNoteOffEv(key);
    uint32_t j = i;
    while (j > 0 && (ev[j - 1].tick > key.tick ||
                     (ev[j - 1].tick == key.tick && keyIsOff && !isNoteOffEv(ev[j - 1])))) {
      ev[j] = ev[j - 1];
      j--;
    }
    ev[j] = key;
  }

  // Resolve any same-pitch notes that snapped to the same tick or now overlap
  int32_t lastOnIdx[128];
  int32_t lastOffIdx[128];
  for (int i = 0; i < 128; i++) {
    openIdx[i] = -1;
    lastOnIdx[i] = -1;
    lastOffIdx[i] = -1;
  }
  bool removedAny = false;
  bool offTickAdjusted = false;
  for (uint32_t i = 0; i < n; i++) {
    uint8_t hi = ev[i].status & 0xF0;
    if (hi != 0x90 && hi != 0x80) continue;
    uint8_t note = ev[i].data1 & 0x7F;
    bool isOn = (hi == 0x90);
    if (isOn) {
      openIdx[note] = (int32_t)i;
    } else if (openIdx[note] >= 0) {
      int32_t curOn = openIdx[note];
      int32_t curOff = (int32_t)i;
      openIdx[note] = -1;

      int32_t prevOn = lastOnIdx[note];
      int32_t prevOff = lastOffIdx[note];
      if (prevOn >= 0 && prevOff >= 0) {
        if (ev[curOn].tick == ev[prevOn].tick) {
          if (ev[curOn].data2 > ev[prevOn].data2) {
            ev[prevOn].data2 = ev[curOn].data2;
          }
          if (ev[curOff].tick > ev[prevOff].tick) {
            ev[prevOff].tick = ev[curOff].tick;
            offTickAdjusted = true;
          }
          ev[curOn].reserved = 1;
          ev[curOff].reserved = 1;
          removedAny = true;
          continue;
        } else if (ev[prevOff].tick > ev[curOn].tick) {
          ev[prevOff].tick = ev[curOn].tick;
          offTickAdjusted = true;
        }
      }
      lastOnIdx[note] = curOn;
      lastOffIdx[note] = curOff;
    }
  }

  if (removedAny) {
    uint32_t writeIdx = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (ev[i].reserved == 0) {
        if (writeIdx != i) ev[writeIdx] = ev[i];
        writeIdx++;
      }
    }
    mt.eventCount = writeIdx;
    n = writeIdx;
  }

  if (offTickAdjusted) {
    for (uint32_t i = 1; i < n; i++) {
      MidiEvent key = ev[i];
      bool keyIsOff = isNoteOffEv(key);
      uint32_t j = i;
      while (j > 0 && (ev[j - 1].tick > key.tick ||
                       (ev[j - 1].tick == key.tick && keyIsOff && !isNoteOffEv(ev[j - 1])))) {
        ev[j] = ev[j - 1];
        j--;
      }
      ev[j] = key;
    }
  }

  midiSeqAllNotesOff();
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

// Remove any existing note on `track` with pitch `note` whose interval [t0, max(t0+1, t1))
// overlaps [startTick, endTick). Returns true if any note was removed.
FLASHMEM static bool removeOverlappingPitchNotes(int track, uint8_t note,
                                                 uint32_t startTick, uint32_t endTick,
                                                 bool stopAfterFirst) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || endTick <= startTick) return false;
  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[track];
  MidiEvent *ev = trackEvents(track);
  uint32_t n = mt.eventCount;
  if (n == 0) return false;

  note &= 0x7F;
  // Fast suffix pre-check: any note overlapping [startTick, endTick) must have at least one
  // event on `note` with tick >= startTick (avoids O(N) full-track scans during batch appends).
  bool hasCandidateInSuffix = false;
  for (uint32_t k = n; k > 0; k--) {
    const MidiEvent &e = ev[k - 1u];
    if (e.tick < startTick) break;
    uint8_t hi = e.status & 0xF0;
    if ((hi == 0x80 || hi == 0x90) && (e.data1 & 0x7F) == note) {
      hasCandidateInSuffix = true;
      break;
    }
  }
  if (!hasCandidateInSuffix) return false;

  for (uint32_t i = 0; i < n; i++) {
    ev[i].reserved = 0;
  }

  bool open = false;
  uint32_t openIdx = 0;
  uint32_t openTick = 0;
  bool removedAny = false;

  for (uint32_t i = 0; i < n; i++) {
    uint8_t hi = ev[i].status & 0xF0;
    if (hi != 0x80 && hi != 0x90) continue;
    if ((ev[i].data1 & 0x7F) != note) continue;

    bool isOn = (hi == 0x90);
    if (isOn) {
      if (open) {
        uint32_t t1 = max(openTick + 1u, ev[i].tick);
        if (openTick < endTick && t1 > startTick) {
          ev[openIdx].reserved = 1;
          removedAny = true;
          if (stopAfterFirst) {
            open = false;
            break;
          }
        }
      }
      open = true;
      openIdx = i;
      openTick = ev[i].tick;
    } else {
      if (open) {
        uint32_t t1 = max(openTick + 1u, ev[i].tick);
        open = false;
        if (openTick < endTick && t1 > startTick) {
          ev[openIdx].reserved = 1;
          ev[i].reserved = 1;
          removedAny = true;
          if (stopAfterFirst) break;
        }
      }
    }
  }

  if (open && !(stopAfterFirst && removedAny)) {
    if (openTick < endTick && (openTick + 1u) > startTick) {
      ev[openIdx].reserved = 1;
      removedAny = true;
    }
  }

  if (!removedAny) return false;

  uint32_t writeIdx = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (ev[i].reserved == 0) {
      if (writeIdx != i) ev[writeIdx] = ev[i];
      writeIdx++;
    }
  }
  mt.eventCount = writeIdx;
  mt.overviewVersion++;
  return true;
}

// Non-destructive overlap resolution for note insertion:
// - Shortens any earlier overlapping same-pitch note (openTick < startTick < t1) to end at startTick
// - When preserveLegato == true (Humanize/Mutate): clamps endTick to any later Note-On in (startTick, endTick)
//   and merges same-tick collisions (openTick == startTick) by max velocity & max endTick without deleting notes
// - When preserveLegato == false (Piano Roll / Generate): removes covered notes (openTick in [startTick, endTick))
FLASHMEM static void resolveOverlappingPitchNotesForInsert(int track, uint8_t note,
                                                           uint32_t startTick, uint32_t &ioEndTick,
                                                           uint8_t velocity, bool preserveLegato,
                                                           bool &outMergedExisting) {
  outMergedExisting = false;
  if (track < 0 || track >= NUM_MIDI_TRACKS || ioEndTick <= startTick) return;
  SeqEditGuard guard;
  MidiTrack &mt = midiTracks[track];
  MidiEvent *ev = trackEvents(track);
  uint32_t n = mt.eventCount;
  if (n == 0) return;

  note &= 0x7F;
  // Fast suffix pre-check: any note overlapping [startTick, ioEndTick) must have at least one
  // event on `note` with tick >= startTick (avoids O(N) full-track scans during batch appends).
  bool hasCandidateInSuffix = false;
  for (uint32_t k = n; k > 0; k--) {
    const MidiEvent &e = ev[k - 1u];
    if (e.tick < startTick) break;
    uint8_t hi = e.status & 0xF0;
    if ((hi == 0x80 || hi == 0x90) && (e.data1 & 0x7F) == note) {
      hasCandidateInSuffix = true;
      break;
    }
  }
  if (!hasCandidateInSuffix) return;

  if (preserveLegato) {
    uint32_t nextOnAfterStart = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
      if ((ev[i].data1 & 0x7F) == note && isNoteOnEv(ev[i]) && ev[i].tick > startTick) {
        nextOnAfterStart = ev[i].tick;
        break;
      }
    }
    if (nextOnAfterStart < ioEndTick) {
      ioEndTick = max(startTick + 1u, nextOnAfterStart);
    }
  }

  for (uint32_t i = 0; i < n; i++) {
    ev[i].reserved = 0;
  }

  bool open = false;
  uint32_t openIdx = 0;
  uint32_t openTick = 0;
  bool removedAny = false;
  bool offTickAdjusted = false;

  for (uint32_t i = 0; i < n; i++) {
    uint8_t hi = ev[i].status & 0xF0;
    if (hi != 0x80 && hi != 0x90) continue;
    if ((ev[i].data1 & 0x7F) != note) continue;

    if (isNoteOnEv(ev[i])) {
      if (open) {
        if (!preserveLegato && openTick >= startTick && openTick < ioEndTick) {
          ev[openIdx].reserved = 1;
          removedAny = true;
        } else if (preserveLegato && openTick == startTick) {
          if (velocity > ev[openIdx].data2) {
            ev[openIdx].data2 = velocity;
          }
          outMergedExisting = true;
        }
      }
      open = true;
      openIdx = i;
      openTick = ev[i].tick;
    } else if (open) {
      uint32_t t1 = max(openTick + 1u, ev[i].tick);
      open = false;
      if (openTick < startTick && t1 > startTick) {
        ev[i].tick = startTick;
        ev[i].status = 0x80;
        ev[i].data2 = 0;
        offTickAdjusted = true;
      } else if (preserveLegato && openTick == startTick) {
        if (velocity > ev[openIdx].data2) {
          ev[openIdx].data2 = velocity;
        }
        if (ioEndTick > ev[i].tick) {
          ev[i].tick = ioEndTick;
          ev[i].status = 0x80;
          ev[i].data2 = 0;
          offTickAdjusted = true;
        }
        outMergedExisting = true;
      } else if (!preserveLegato && openTick >= startTick && openTick < ioEndTick) {
        ev[openIdx].reserved = 1;
        ev[i].reserved = 1;
        removedAny = true;
      }
    }
  }

  if (open) {
    if (preserveLegato && openTick == startTick) {
      if (velocity > ev[openIdx].data2) {
        ev[openIdx].data2 = velocity;
      }
      outMergedExisting = true;
    } else if (!preserveLegato && openTick >= startTick && openTick < ioEndTick) {
      ev[openIdx].reserved = 1;
      removedAny = true;
    }
  }

  if (removedAny) {
    uint32_t writeIdx = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (ev[i].reserved == 0) {
        if (writeIdx != i) ev[writeIdx] = ev[i];
        writeIdx++;
      }
    }
    mt.eventCount = writeIdx;
    n = writeIdx;
  }

  if (offTickAdjusted) {
    for (uint32_t i = 1; i < n; i++) {
      MidiEvent key = ev[i];
      bool keyIsOff = isNoteOffEv(key);
      uint32_t j = i;
      while (j > 0 && (ev[j - 1].tick > key.tick ||
                       (ev[j - 1].tick == key.tick && keyIsOff && !isNoteOffEv(ev[j - 1])))) {
        ev[j] = ev[j - 1];
        j--;
      }
      ev[j] = key;
    }
  }

  if (removedAny || offTickAdjusted || outMergedExisting) {
    mt.overviewVersion++;
  }
}

FLASHMEM bool midiSeqFindNoteAt(int track, uint8_t note, uint32_t tick,
                                uint32_t &outStartTick, uint32_t &outEndTick, uint8_t &outVelocity) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  const MidiTrack &mt = midiTracks[track];
  const MidiEvent *ev = trackEvents(track);
  uint32_t n = mt.eventCount;
  if (n == 0) return false;

  const uint32_t stepTicks = MIDI_PPQN / 8; // 1/32nd note = 60 ticks
  const uint32_t startTick = tick;
  const uint32_t endTick = tick + stepTicks;
  note &= 0x7F;

  bool open = false;
  uint32_t openTick = 0;
  uint8_t openVel = 100;

  for (uint32_t i = 0; i < n; i++) {
    uint8_t hi = ev[i].status & 0xF0;
    if (hi != 0x80 && hi != 0x90) continue;
    if ((ev[i].data1 & 0x7F) != note) continue;

    if (hi == 0x90) {
      if (open) {
        uint32_t t1 = max(openTick + 1u, ev[i].tick);
        if (openTick < endTick && t1 > startTick) {
          outStartTick = openTick;
          outEndTick = t1;
          outVelocity = openVel;
          return true;
        }
      }
      open = true;
      openTick = ev[i].tick;
      openVel = ev[i].data2 & 0x7F;
    } else if (open) {
      uint32_t t1 = max(openTick + 1u, ev[i].tick);
      open = false;
      if (openTick < endTick && t1 > startTick) {
        outStartTick = openTick;
        outEndTick = t1;
        outVelocity = openVel;
        return true;
      }
    }
  }

  if (open) {
    uint32_t t1 = openTick + stepTicks;
    if (openTick < endTick && t1 > startTick) {
      outStartTick = openTick;
      outEndTick = t1;
      outVelocity = openVel;
      return true;
    }
  }
  return false;
}

FLASHMEM bool midiSeqInsertNoteFast(int track, uint8_t note, uint32_t startTick, uint32_t endTick,
                                    uint8_t velocity, uint32_t maxAllowedTick,
                                    bool *outPoolFull, bool preserveLegato) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  if (endTick <= startTick) endTick = startTick + 1u;
  if (startTick >= maxAllowedTick) return false;
  if (endTick > maxAllowedTick) endTick = maxAllowedTick;

  note &= 0x7F;
  uint8_t vel = (uint8_t)constrain((int)velocity, 1, 127);

  bool mergedExisting = false;
  resolveOverlappingPitchNotesForInsert(track, note, startTick, endTick, vel, preserveLegato, mergedExisting);
  if (mergedExisting) {
    return true;
  }

  MidiTrack &mt = midiTracks[track];
  if (midiSeqRemainingPoolEvents() < 2u || !ensureTrackPoolCap(track, mt.eventCount + 2u)) {
    if (outPoolFull) *outPoolFull = true;
    return false;
  }

  MidiEvent onEv = {startTick, 0x90, note, vel, 0};
  MidiEvent offEv = {endTick, 0x80, note, 0, 0};
  if (!insertEventSorted(track, onEv) || !insertEventSorted(track, offEv)) {
    if (outPoolFull) *outPoolFull = true;
    return false;
  }
  return true;
}

FLASHMEM void midiSeqFinalizeBatchEdit(int track, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return;
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
}

FLASHMEM bool midiSeqInsertNote(int track, uint8_t note, uint32_t startTick, uint32_t endTick, uint8_t velocity, float bpm) {
  uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, bpm);
  if (!midiSeqInsertNoteFast(track, note, startTick, endTick, velocity, maxAllowedTick, nullptr)) {
    return false;
  }
  midiSeqFinalizeBatchEdit(track, bpm);
  return true;
}

FLASHMEM bool midiSeqDeleteNoteAt(int track, uint8_t note, uint32_t tick, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  uint32_t stepTicks = MIDI_PPQN / 8; // 1/32nd note = 60 ticks
  if (!removeOverlappingPitchNotes(track, note, tick, tick + stepTicks, true)) {
    return false;
  }
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

FLASHMEM bool midiSeqDeleteExactNote(int track, uint8_t note, uint32_t startTick, uint32_t endTick, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  MidiTrack &mt = midiTracks[track];
  MidiEvent *ev = trackEvents(track);
  uint32_t n = mt.eventCount;
  if (n == 0) return false;

  {
    SeqEditGuard guard;
    note &= 0x7F;
    for (uint32_t i = 0; i < n; i++) {
      ev[i].reserved = 0;
    }

    bool open = false;
    uint32_t openIdx = 0;
    uint32_t openTick = 0;
    bool removed = false;

    for (uint32_t i = 0; i < n; i++) {
      uint8_t hi = ev[i].status & 0xF0;
      if (hi != 0x80 && hi != 0x90) continue;
      if ((ev[i].data1 & 0x7F) != note) continue;

      if (hi == 0x90 && ev[i].data2 > 0) {
        if (open) {
          uint32_t t1 = max(openTick + 1u, ev[i].tick);
          if (openTick == startTick && t1 == endTick) {
            ev[openIdx].reserved = 1;
            removed = true;
            open = false;
            break;
          }
        }
        open = true;
        openIdx = i;
        openTick = ev[i].tick;
      } else if (open) {
        uint32_t t1 = max(openTick + 1u, ev[i].tick);
        open = false;
        if (openTick == startTick && t1 == endTick) {
          ev[openIdx].reserved = 1;
          ev[i].reserved = 1;
          removed = true;
          break;
        }
      }
    }

    if (open && !removed && openTick == startTick) {
      ev[openIdx].reserved = 1;
      removed = true;
    }

    if (removed) {
      uint32_t writeIdx = 0;
      for (uint32_t i = 0; i < n; i++) {
        if (ev[i].reserved == 0) {
          if (writeIdx != i) ev[writeIdx] = ev[i];
          writeIdx++;
        }
      }
      mt.eventCount = writeIdx;
      mt.overviewVersion++;
    } else if (!removeOverlappingPitchNotes(track, note, startTick, max(startTick + 1u, endTick), true)) {
      return false;
    }
  }

  if (mt.eventCount == 0) {
    mt.muted = false;
  }
  syncPlayIndexToTick(track, framesToMidiTicks(transport.tapeFrame, bpm));
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

// ============================================================================
// Piano Roll MIDI MSG Transmitter Cell Load / Save / Clear (1/32nd Grid Cells)
// ============================================================================
FLASHMEM void midiMsgPackageInitDefault(MidiMsgPackage &pkg, bool allowTrk) {
  memset(&pkg, 0, sizeof(pkg));
  const uint8_t defDest = allowTrk ? MIDI_MSG_DEST_TRK : 1u;
  pkg.songSelPort   = MIDI_MSG_PORT_BOTH;
  pkg.songSelVal    = MIDI_MSG_VAL_NONE;
  pkg.transportPort = MIDI_MSG_PORT_BOTH;
  pkg.transportCmd  = MIDI_MSG_TR_NONE;
  pkg.sppPort       = MIDI_MSG_PORT_BOTH;
  pkg.sppOn         = 0u;
  pkg.bankPcDest    = defDest;
  pkg.bankVal       = MIDI_MSG_VAL_NONE;
  pkg.pcVal         = MIDI_MSG_VAL_NONE;
  pkg.allNotesDest  = defDest;
  pkg.allNotesOn    = 0u;
  pkg.allSoundsDest = defDest;
  pkg.allSoundsOn   = 0u;
  pkg.ccCount       = 1u;
  for (int i = 0; i < MAX_MIDI_MSG_CC_ROWS; i++) {
    pkg.ccs[i] = {defDest, MIDI_MSG_VAL_NONE, MIDI_MSG_VAL_NONE};
  }
}

FLASHMEM int midiSeqCountMidiMsgAtCell(int track, uint32_t cellTick) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return 0;
  const uint32_t stepTicks = MIDI_PPQN / 8u;
  const uint32_t cStart = (cellTick / stepTicks) * stepTicks;
  const uint32_t cEnd = cStart + stepTicks;
  const MidiTrack &mt = midiTracks[track];
  const MidiEvent *ev = trackEvents(track);
  int count = 0;
  for (uint32_t i = 0; i < mt.eventCount; i++) {
    if (ev[i].tick < cStart) continue;
    if (ev[i].tick >= cEnd) break;
    if (isMidiMsgEvent(ev[i])) count++;
  }
  return count;
}

FLASHMEM void midiSeqLoadMidiMsgCell(int track, uint32_t cellTick, MidiMsgPackage &outPkg) {
  midiMsgPackageInitDefault(outPkg);
  if (track < 0 || track >= NUM_MIDI_TRACKS) return;
  const uint32_t stepTicks = MIDI_PPQN / 8u;
  const uint32_t cStart = (cellTick / stepTicks) * stepTicks;
  const uint32_t cEnd = cStart + stepTicks;
  const MidiTrack &mt = midiTracks[track];
  const MidiEvent *ev = trackEvents(track);
  uint8_t loadedCcs = 0u;

  for (uint32_t i = 0; i < mt.eventCount; i++) {
    const MidiEvent &e = ev[i];
    if (e.tick < cStart) continue;
    if (e.tick >= cEnd) break;
    if (!isMidiMsgEvent(e)) continue;
    const uint8_t st = e.status;
    if (st == MIDI_MSG_ST_SONG_SEL) {
      outPkg.songSelPort = min(e.data1, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u));
      outPkg.songSelVal  = (e.data2 <= 127u) ? e.data2 : MIDI_MSG_VAL_NONE;
    } else if (st == MIDI_MSG_ST_SET_SPP) {
      outPkg.sppPort = min(e.data1, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u));
      outPkg.sppOn   = (e.data2 != 0u) ? 1u : 0u;
    } else if (st == MIDI_MSG_ST_TRANSPORT) {
      outPkg.transportPort = min(e.data1, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u));
      outPkg.transportCmd  = min(e.data2, (uint8_t)(MIDI_MSG_TR_COUNT - 1u));
    } else if (st == MIDI_MSG_ST_ALL_NOTES_OFF) {
      outPkg.allNotesDest = min(e.data1, MIDI_MSG_DEST_MAX);
      outPkg.allNotesOn   = (e.data2 != 0u) ? 1u : 0u;
    } else if (st == MIDI_MSG_ST_ALL_SOUNDS_OFF) {
      outPkg.allSoundsDest = min(e.data1, MIDI_MSG_DEST_MAX);
      outPkg.allSoundsOn   = (e.data2 != 0u) ? 1u : 0u;
    } else if (st >= MIDI_MSG_ST_BANK_PC_BASE && st <= (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + MIDI_MSG_DEST_MAX)) {
      outPkg.bankPcDest = (uint8_t)(st - MIDI_MSG_ST_BANK_PC_BASE);
      outPkg.bankVal    = (e.data1 <= 127u) ? e.data1 : MIDI_MSG_VAL_NONE;
      outPkg.pcVal      = (e.data2 <= 127u) ? e.data2 : MIDI_MSG_VAL_NONE;
    } else if (st >= MIDI_MSG_ST_CC_BASE && st <= (uint8_t)(MIDI_MSG_ST_CC_BASE + MIDI_MSG_DEST_MAX)) {
      if (loadedCcs < MAX_MIDI_MSG_CC_ROWS && e.data1 <= 127u && e.data2 <= 127u) {
        outPkg.ccs[loadedCcs++] = {(uint8_t)(st - MIDI_MSG_ST_CC_BASE), e.data1, e.data2};
      }
    }
  }
  outPkg.ccCount = (loadedCcs > 0u) ? loadedCcs : 1u;
}

FLASHMEM bool midiSeqSaveMidiMsgCell(int track, uint32_t cellTick, const MidiMsgPackage &pkg,
                                     float bpm, bool *outPoolFull) {
  if (outPoolFull) *outPoolFull = false;
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;

  const uint32_t stepTicks = MIDI_PPQN / 8u;
  const uint32_t maxAllowedTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));
  const uint32_t cStart = min((cellTick / stepTicks) * stepTicks, maxAllowedTick - 1u);
  const uint32_t cEnd = cStart + stepTicks;

  // Build ordered active MIDI MSG events (MIDI 1.0 safe wire order)
  MidiEvent want[6 + MAX_MIDI_MSG_CC_ROWS];
  uint32_t wantCnt = 0u;

  if (pkg.songSelVal <= 127u) {
    want[wantCnt++] = {cStart, MIDI_MSG_ST_SONG_SEL,
                       min(pkg.songSelPort, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u)), pkg.songSelVal, 0u};
  }
  if (pkg.sppOn != 0u) {
    want[wantCnt++] = {cStart, MIDI_MSG_ST_SET_SPP,
                       min(pkg.sppPort, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u)), 1u, 0u};
  }
  if (pkg.allSoundsOn != 0u) {
    want[wantCnt++] = {cStart, MIDI_MSG_ST_ALL_SOUNDS_OFF,
                       min(pkg.allSoundsDest, MIDI_MSG_DEST_MAX), 1u, 0u};
  }
  if (pkg.allNotesOn != 0u) {
    want[wantCnt++] = {cStart, MIDI_MSG_ST_ALL_NOTES_OFF,
                       min(pkg.allNotesDest, MIDI_MSG_DEST_MAX), 1u, 0u};
  }
  if (pkg.bankVal <= 127u || pkg.pcVal <= 127u) {
    uint8_t d = min(pkg.bankPcDest, MIDI_MSG_DEST_MAX);
    want[wantCnt++] = {cStart, (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + d),
                       (pkg.bankVal <= 127u) ? pkg.bankVal : MIDI_MSG_VAL_NONE,
                       (pkg.pcVal <= 127u) ? pkg.pcVal : MIDI_MSG_VAL_NONE, 0u};
  }
  uint8_t ccLim = min(pkg.ccCount, (uint8_t)MAX_MIDI_MSG_CC_ROWS);
  for (uint8_t i = 0; i < ccLim; i++) {
    if (pkg.ccs[i].cc <= 127u && pkg.ccs[i].val <= 127u) {
      uint8_t d = min(pkg.ccs[i].dest, MIDI_MSG_DEST_MAX);
      want[wantCnt++] = {cStart, (uint8_t)(MIDI_MSG_ST_CC_BASE + d), pkg.ccs[i].cc, pkg.ccs[i].val, 0u};
    }
  }
  if (pkg.transportCmd >= MIDI_MSG_TR_START && pkg.transportCmd < MIDI_MSG_TR_COUNT) {
    want[wantCnt++] = {cStart, MIDI_MSG_ST_TRANSPORT,
                       min(pkg.transportPort, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u)), pkg.transportCmd, 0u};
  }

  // Compare against existing MIDI MSG events in [cStart, cEnd) so no-op opens never dirty the song
  {
    const MidiTrack &mt = midiTracks[track];
    const MidiEvent *ev = trackEvents(track);
    uint32_t existCnt = 0u;
    bool identical = true;
    for (uint32_t i = 0; i < mt.eventCount; i++) {
      if (ev[i].tick < cStart) continue;
      if (ev[i].tick >= cEnd) break;
      if (!isMidiMsgEvent(ev[i])) continue;
      if (existCnt >= wantCnt ||
          ev[i].tick != want[existCnt].tick ||
          ev[i].status != want[existCnt].status ||
          ev[i].data1 != want[existCnt].data1 ||
          ev[i].data2 != want[existCnt].data2) {
        identical = false;
      }
      existCnt++;
    }
    if (identical && existCnt == wantCnt) {
      return true;
    }
    if (wantCnt > existCnt && (wantCnt - existCnt) > midiSeqRemainingPoolEvents()) {
      if (outPoolFull) *outPoolFull = true;
      return false;
    }
  }

  // Remove existing MIDI MSG events in [cStart, cEnd), then insert the updated package
  {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    MidiEvent *ev = trackEvents(track);
    uint32_t writeIdx = 0u;
    for (uint32_t i = 0; i < mt.eventCount; i++) {
      if (ev[i].tick >= cStart && ev[i].tick < cEnd && isMidiMsgEvent(ev[i])) {
        continue;
      }
      if (writeIdx != i) ev[writeIdx] = ev[i];
      writeIdx++;
    }
    mt.eventCount = writeIdx;
    mt.overviewVersion++;
  }

  bool ok = true;
  for (uint32_t i = 0; i < wantCnt; i++) {
    if (!insertEventSorted(track, want[i])) {
      ok = false;
      if (outPoolFull) *outPoolFull = true;
      break;
    }
  }
  midiSeqFinalizeBatchEdit(track, bpm);
  return ok;
}

FLASHMEM bool midiSeqClearMidiMsgCell(int track, uint32_t cellTick, float bpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS) return false;
  const uint32_t stepTicks = MIDI_PPQN / 8u;
  const uint32_t cStart = (cellTick / stepTicks) * stepTicks;
  const uint32_t cEnd = cStart + stepTicks;
  bool removed = false;
  {
    SeqEditGuard guard;
    MidiTrack &mt = midiTracks[track];
    MidiEvent *ev = trackEvents(track);
    uint32_t writeIdx = 0u;
    for (uint32_t i = 0; i < mt.eventCount; i++) {
      if (ev[i].tick >= cStart && ev[i].tick < cEnd && isMidiMsgEvent(ev[i])) {
        removed = true;
        continue;
      }
      if (writeIdx != i) ev[writeIdx] = ev[i];
      writeIdx++;
    }
    if (removed) {
      mt.eventCount = writeIdx;
      mt.overviewVersion++;
    }
  }
  if (!removed) return false;
  midiSeqFinalizeBatchEdit(track, bpm);
  return true;
}

FLASHMEM bool midiSeqTriggerMidiMsgRow(int track, uint32_t cellTick, const MidiMsgPackage &pkg,
                                       int row, bool *outTrackOutOff) {
  if (outTrackOutOff) *outTrackOutOff = false;
  if (track < -1 || track >= NUM_MIDI_TRACKS) return false;

  const uint8_t trackOutCh = (track >= 0) ? min(midiTracks[track].outChannel, (uint8_t)MAX_MIDI_OUT_CHAN) : 0u;
  MidiEvent ev{};
  ev.tick = cellTick;

  if (row == 0) {
    if (pkg.songSelVal > 127u) return false;
    ev.status = MIDI_MSG_ST_SONG_SEL;
    ev.data1 = (uint8_t)(pkg.songSelPort % MIDI_MSG_PORT_COUNT);
    ev.data2 = pkg.songSelVal;
  } else if (row == 1) {
    if (pkg.transportCmd == MIDI_MSG_TR_NONE || pkg.transportCmd >= MIDI_MSG_TR_COUNT) return false;
    ev.status = MIDI_MSG_ST_TRANSPORT;
    ev.data1 = (uint8_t)(pkg.transportPort % MIDI_MSG_PORT_COUNT);
    ev.data2 = pkg.transportCmd;
  } else if (row == 2) {
    if (pkg.sppOn == 0u) return false;
    ev.status = MIDI_MSG_ST_SET_SPP;
    ev.data1 = (uint8_t)(pkg.sppPort % MIDI_MSG_PORT_COUNT);
    ev.data2 = 1u;
  } else if (row == 3) {
    if (pkg.bankVal > 127u && pkg.pcVal > 127u) return false;
    uint8_t dest = min(pkg.bankPcDest, MIDI_MSG_DEST_MAX);
    if (dest == MIDI_MSG_DEST_TRK && trackOutCh == 0u) {
      if (outTrackOutOff) *outTrackOutOff = true;
      return false;
    }
    ev.status = (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + dest);
    ev.data1 = pkg.bankVal;
    ev.data2 = pkg.pcVal;
  } else if (row == 4) {
    if (pkg.allNotesOn == 0u) return false;
    uint8_t dest = min(pkg.allNotesDest, MIDI_MSG_DEST_MAX);
    if (dest == MIDI_MSG_DEST_TRK && trackOutCh == 0u) {
      if (outTrackOutOff) *outTrackOutOff = true;
      return false;
    }
    ev.status = MIDI_MSG_ST_ALL_NOTES_OFF;
    ev.data1 = dest;
    ev.data2 = 0u;
  } else if (row == 5) {
    if (pkg.allSoundsOn == 0u) return false;
    uint8_t dest = min(pkg.allSoundsDest, MIDI_MSG_DEST_MAX);
    if (dest == MIDI_MSG_DEST_TRK && trackOutCh == 0u) {
      if (outTrackOutOff) *outTrackOutOff = true;
      return false;
    }
    ev.status = MIDI_MSG_ST_ALL_SOUNDS_OFF;
    ev.data1 = dest;
    ev.data2 = 0u;
  } else if (row >= 6) {
    int ccIdx = row - 6;
    if (ccIdx < 0 || ccIdx >= (int)pkg.ccCount) return false;
    const MidiMsgCcEntry &ce = pkg.ccs[ccIdx];
    if (ce.cc > 127u || ce.val > 127u) return false;
    uint8_t dest = min(ce.dest, MIDI_MSG_DEST_MAX);
    if (dest == MIDI_MSG_DEST_TRK && trackOutCh == 0u) {
      if (outTrackOutOff) *outTrackOutOff = true;
      return false;
    }
    ev.status = (uint8_t)(MIDI_MSG_ST_CC_BASE + dest);
    ev.data1 = ce.cc;
    ev.data2 = ce.val;
  } else {
    return false;
  }

  dispatchMidiMsgEventSlow(track, trackOutCh, ev);
  return true;
}

FLASHMEM int midiSeqTriggerMidiMsgPackage(int track, uint32_t cellTick, const MidiMsgPackage &pkg) {
  int sent = 0;
  // Deterministic MIDI 1.0 safe wire order:
  // Song Select -> Set SPP -> All Sounds Off -> All Notes Off -> Bank / PC -> CC#: VALUE -> Playback
  if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 0)) sent++;
  if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 2)) sent++;
  if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 5)) sent++;
  if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 4)) sent++;
  if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 3)) sent++;
  const int ccCnt = constrain((int)pkg.ccCount, 1, MAX_MIDI_MSG_CC_ROWS);
  for (int c = 0; c < ccCnt; c++) {
    if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 6 + c)) sent++;
  }
  if (midiSeqTriggerMidiMsgRow(track, cellTick, pkg, 1)) sent++;
  return sent;
}

// ============================================================================
// Standard MIDI File (.mid, SMF Format 0) Export to /Capstan/SONGS/<Song>/MIDI/
// ============================================================================
FLASHMEM static void formatGridPointForMid(uint32_t frames, float curBpm, char *out, size_t sz) {
  double totalBeats = framesToBeats(frames, curBpm);
  int64_t total32nds = max((int64_t)0, (int64_t)(totalBeats * 8.0 + 1e-6));
  const int32_t sub32PerBar = max((int32_t)1, songTimeSigSub32PerBar());
  const int32_t sub32PerPulse = max((int32_t)1, songTimeSigSub32PerPulse());
  int32_t bar = (int32_t)(total32nds / sub32PerBar) + 1;
  int32_t sub32InBar = (int32_t)(total32nds % sub32PerBar);
  int32_t beatInBar = (sub32InBar / sub32PerPulse) + 1;
  int32_t eighthInBar = (sub32InBar / 4) + 1;
  int32_t sixteenthInBar = (sub32InBar / 2) + 1;
  int32_t thirtySecondInBar = sub32InBar + 1;
  snprintf(out, sz, "%03ld.%ld.%ld.%ld.%ld",
           (long)bar, (long)beatInBar, (long)eighthInBar, (long)sixteenthInBar, (long)thirtySecondInBar);
}

FLASHMEM static bool ensureSongMidiDir(char *outDir, size_t outDirSz) {
  const char *song = currentSongName();
  if (!song || !song[0]) return false;

  if (!SD.sdfs.exists(ROOT_DIR)) {
    if (!SD.sdfs.mkdir(ROOT_DIR)) return false;
  }
  if (!SD.sdfs.exists(SONGS_DIR)) {
    if (!SD.sdfs.mkdir(SONGS_DIR)) return false;
  }
  char songDir[64];
  snprintf(songDir, sizeof(songDir), "%s/%s", SONGS_DIR, song);
  if (!SD.sdfs.exists(songDir)) {
    if (!SD.sdfs.mkdir(songDir)) return false;
  }
  snprintf(outDir, outDirSz, "%s/MIDI", songDir);
  if (!SD.sdfs.exists(outDir)) {
    if (!SD.sdfs.mkdir(outDir)) return false;
  }
  return true;
}

FLASHMEM static bool writeStandardMidiFile(const char *filePath, int track,
                                           uint32_t startTick, uint32_t endTick,
                                           bool isClip, float curBpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || !filePath || !filePath[0]) return false;

  uint8_t *buf = reinterpret_cast<uint8_t *>(storageSharedChunkBuf());
  constexpr size_t bufCap = CHUNK_FRAMES * sizeof(uint32_t);
  if (!buf) return false;

  FsFile f = SD.sdfs.open(filePath, O_RDWR | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;

  // Reserve 22 bytes at the start of the file for MThd (14 bytes) + MTrk header (8 bytes)
  constexpr size_t SMF_HDR_SIZE = 22;
  memset(buf, 0, SMF_HDR_SIZE);
  size_t bufPos = SMF_HDR_SIZE;
  uint32_t trackBytes = 0;
  bool ok = true;

  auto flushBuf = [&]() __attribute__((always_inline)) -> bool {
    if (bufPos == 0) return true;
    bool wrote = (f.write(buf, bufPos) == bufPos);
    bufPos = 0;
    return wrote;
  };

  auto emitByte = [&](uint8_t b) __attribute__((always_inline)) -> bool {
    if (bufPos >= bufCap && !flushBuf()) return false;
    buf[bufPos++] = b;
    trackBytes++;
    return true;
  };

  auto emitVlq = [&](uint32_t val) __attribute__((always_inline)) -> bool {
    uint8_t vlq[4];
    int len = 1;
    vlq[3] = (uint8_t)(val & 0x7F);
    while ((val >>= 7) > 0 && len < 4) {
      vlq[3 - len] = (uint8_t)((val & 0x7F) | 0x80);
      len++;
    }
    for (int i = 4 - len; i < 4; i++) {
      if (!emitByte(vlq[i])) return false;
    }
    return true;
  };

  // 1. Track Name Meta Event (0xFF 0x03 len "M1".."M8") at delta 0
  char trkName[4];
  snprintf(trkName, sizeof(trkName), "M%d", track + 1);
  uint8_t nameLen = (uint8_t)strlen(trkName);
  if (!emitByte(0x00) || !emitByte(0xFF) || !emitByte(0x03) || !emitByte(nameLen)) ok = false;
  for (uint8_t i = 0; i < nameLen && ok; i++) {
    if (!emitByte((uint8_t)trkName[i])) ok = false;
  }

  // 2. Tempo Meta Event (0xFF 0x51 0x03 tt tt tt) at delta 0
  float safeBpm = constrain(curBpm, MIN_BPM, MAX_BPM);
  uint32_t usPerQn = (uint32_t)constrain((int)lroundf(60000000.0f / safeBpm), 1, 0xFFFFFF);
  if (ok) {
    if (!emitByte(0x00) || !emitByte(0xFF) || !emitByte(0x51) || !emitByte(0x03) ||
        !emitByte((uint8_t)((usPerQn >> 16) & 0xFF)) ||
        !emitByte((uint8_t)((usPerQn >> 8) & 0xFF)) ||
        !emitByte((uint8_t)(usPerQn & 0xFF))) {
      ok = false;
    }
  }

  // 2b. Time Signature Meta Event (0xFF 0x58 0x04 nn dd cc bb) at delta 0
  if (ok) {
    const uint8_t tsNum = songTimeSigNum();
    const uint8_t tsDenPow2 = (songTimeSigDen() == 8u) ? 3u : 2u;
    const uint8_t tsClocksPerClick = (uint8_t)(12u * songTimeSigPulseEighths());
    if (!emitByte(0x00) || !emitByte(0xFF) || !emitByte(0x58) || !emitByte(0x04) ||
        !emitByte(tsNum) || !emitByte(tsDenPow2) || !emitByte(tsClocksPerClick) || !emitByte(0x08)) {
      ok = false;
    }
  }

  // 3. MIDI Channel Voice Events
  const MidiTrack &mt = midiTracks[track];
  const MidiEvent *ev = trackEvents(track);
  const uint8_t ch = (mt.outChannel >= 1 && mt.outChannel <= 16)
                         ? (uint8_t)((mt.outChannel - 1) & 0x0F)
                         : (uint8_t)(track & 0x0F);

  uint32_t prevTick = 0;
  uint32_t openNotes[4] = {};
  const uint32_t clipSpanTicks = (isClip && endTick > startTick) ? (endTick - startTick) : 0u;

  for (uint32_t i = 0; i < mt.eventCount && ok; i++) {
    const MidiEvent &e = ev[i];
    if (isClip) {
      if (e.tick < startTick) continue;
      if (e.tick > endTick) break;
    }

    if (isMidiMsgEvent(e)) {
      if (isClip && e.tick == endTick) continue;
      uint32_t relTick = isClip ? min(e.tick - startTick, clipSpanTicks) : e.tick;
      uint8_t st = e.status;
      auto resolveSmfCh = [&](uint8_t rawDest, uint8_t &outCh0) FLASHMEM -> bool {
        if (rawDest == MIDI_MSG_DEST_TRK) {
          outCh0 = ch;
          return true;
        }
        if (rawDest >= 1u && rawDest <= 16u) {
          outCh0 = (uint8_t)((rawDest - 1u) & 0x0Fu);
          return true;
        }
        return false;
      };
      auto emitSmf3 = [&](uint8_t sByte, uint8_t b1, uint8_t b2) FLASHMEM -> bool {
        uint32_t delta = (relTick >= prevTick) ? (relTick - prevTick) : 0u;
        prevTick = relTick;
        return emitVlq(delta) && emitByte(sByte) && emitByte(b1 & 0x7Fu) && emitByte(b2 & 0x7Fu);
      };
      auto emitSmf2 = [&](uint8_t sByte, uint8_t b1) FLASHMEM -> bool {
        uint32_t delta = (relTick >= prevTick) ? (relTick - prevTick) : 0u;
        prevTick = relTick;
        return emitVlq(delta) && emitByte(sByte) && emitByte(b1 & 0x7Fu);
      };
      uint8_t outCh0 = ch;
      if (st == MIDI_MSG_ST_ALL_SOUNDS_OFF && resolveSmfCh(e.data1, outCh0)) {
        if (!emitSmf3((uint8_t)(0xB0u | outCh0), 120u, 0u)) { ok = false; break; }
      } else if (st == MIDI_MSG_ST_ALL_NOTES_OFF && resolveSmfCh(e.data1, outCh0)) {
        if (!emitSmf3((uint8_t)(0xB0u | outCh0), 123u, 0u)) { ok = false; break; }
      } else if (st >= MIDI_MSG_ST_BANK_PC_BASE && st <= (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + MIDI_MSG_DEST_MAX)) {
        if (resolveSmfCh((uint8_t)(st - MIDI_MSG_ST_BANK_PC_BASE), outCh0)) {
          if (e.data1 <= 127u && !emitSmf3((uint8_t)(0xB0u | outCh0), 0u, e.data1)) { ok = false; break; }
          if (e.data2 <= 127u && !emitSmf2((uint8_t)(0xC0u | outCh0), e.data2)) { ok = false; break; }
        }
      } else if (st >= MIDI_MSG_ST_CC_BASE && st <= (uint8_t)(MIDI_MSG_ST_CC_BASE + MIDI_MSG_DEST_MAX)) {
        if (e.data1 <= 127u && e.data2 <= 127u &&
            resolveSmfCh((uint8_t)(st - MIDI_MSG_ST_CC_BASE), outCh0)) {
          if (!emitSmf3((uint8_t)(0xB0u | outCh0), e.data1, e.data2)) { ok = false; break; }
        }
      }
      continue;
    }

    uint8_t hi = e.status & 0xF0;
    if (hi != 0x80 && hi != 0x90 && hi != 0xB0 && hi != 0xE0) continue;

    uint8_t d1 = e.data1 & 0x7F;
    uint8_t d2 = e.data2 & 0x7F;
    bool isNoteOn = (hi == 0x90 && d2 > 0);
    bool isNoteOff = (hi == 0x80 || (hi == 0x90 && d2 == 0));

    if (isClip && e.tick == endTick) {
      if (!isNoteOff || !(openNotes[d1 >> 5] & (1u << (d1 & 31)))) {
        continue;
      }
    }

    if (isNoteOn) {
      openNotes[d1 >> 5] |= (1u << (d1 & 31));
    } else if (isNoteOff) {
      openNotes[d1 >> 5] &= ~(1u << (d1 & 31));
    }

    uint32_t relTick = isClip ? min(e.tick - startTick, clipSpanTicks) : e.tick;
    uint32_t delta = (relTick >= prevTick) ? (relTick - prevTick) : 0u;
    prevTick = relTick;

    if (!emitVlq(delta) ||
        !emitByte((uint8_t)(hi | ch)) ||
        !emitByte(d1) ||
        !emitByte(d2)) {
      ok = false;
      break;
    }
  }

  // 4. Close any notes still open at the end of the track/clip
  if (ok) {
    uint32_t closeTick = isClip ? max(prevTick, clipSpanTicks) : prevTick;
    for (uint8_t n = 0; n < 128 && ok; n++) {
      if (openNotes[n >> 5] & (1u << (n & 31))) {
        uint32_t delta = (closeTick >= prevTick) ? (closeTick - prevTick) : 0u;
        prevTick = closeTick;
        if (!emitVlq(delta) ||
            !emitByte((uint8_t)(0x80 | ch)) ||
            !emitByte(n) ||
            !emitByte(0)) {
          ok = false;
          break;
        }
      }
    }
  }

  // 5. End of Track Meta Event (0xFF 0x2F 0x00)
  if (ok) {
    uint32_t eotDelta = (isClip && clipSpanTicks > prevTick) ? (clipSpanTicks - prevTick) : 0u;
    if (!emitVlq(eotDelta) || !emitByte(0xFF) || !emitByte(0x2F) || !emitByte(0x00)) {
      ok = false;
    }
  }

  if (ok && !flushBuf()) {
    ok = false;
  }

  // 6. Write Standard MIDI File MThd + MTrk header at offset 0
  if (ok) {
    // MThd chunk (14 bytes): Format 0, 1 track, MIDI_PPQN (480) ticks/quarter
    buf[0]  = 'M'; buf[1]  = 'T'; buf[2]  = 'h'; buf[3]  = 'd';
    buf[4]  = 0x00; buf[5]  = 0x00; buf[6]  = 0x00; buf[7]  = 0x06;
    buf[8]  = 0x00; buf[9]  = 0x00; // Format 0
    buf[10] = 0x00; buf[11] = 0x01; // 1 track
    buf[12] = (uint8_t)((MIDI_PPQN >> 8) & 0xFF);
    buf[13] = (uint8_t)(MIDI_PPQN & 0xFF);
    // MTrk chunk header (8 bytes)
    buf[14] = 'M'; buf[15] = 'T'; buf[16] = 'r'; buf[17] = 'k';
    buf[18] = (uint8_t)((trackBytes >> 24) & 0xFF);
    buf[19] = (uint8_t)((trackBytes >> 16) & 0xFF);
    buf[20] = (uint8_t)((trackBytes >> 8) & 0xFF);
    buf[21] = (uint8_t)(trackBytes & 0xFF);

    if (!f.seekSet(0) || f.write(buf, SMF_HDR_SIZE) != SMF_HDR_SIZE) {
      ok = false;
    }
  }

  f.sync();
  f.close();
  return ok;
}

FLASHMEM bool midiSeqExportAllTracksMid(float curBpm) {
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  char midiDir[80];
  if (!ensureSongMidiDir(midiDir, sizeof(midiDir))) return false;

  bool allOk = true;
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    char filePath[128];
    snprintf(filePath, sizeof(filePath), "%s/%s - M%d.mid",
             midiDir, currentSongName(), t + 1);
    if (!writeStandardMidiFile(filePath, t, 0, 0, false, curBpm)) {
      allOk = false;
    }
  }
  if (SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }
  return allOk;
}

FLASHMEM bool midiSeqExportClipMid(int track, uint32_t startFrame, uint32_t endFrame, float curBpm) {
  if (track < 0 || track >= NUM_MIDI_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  char midiDir[80];
  if (!ensureSongMidiDir(midiDir, sizeof(midiDir))) return false;

  char startGrid[32], endGrid[32];
  formatGridPointForMid(startFrame, curBpm, startGrid, sizeof(startGrid));
  formatGridPointForMid(endFrame, curBpm, endGrid, sizeof(endGrid));

  char filePath[160];
  snprintf(filePath, sizeof(filePath), "%s/%s - M%d - %s_%s.mid",
           midiDir, currentSongName(), track + 1, startGrid, endGrid);

  uint32_t startTick = framesToMidiTicks(startFrame, curBpm);
  uint32_t endTick = max(startTick + 1u, framesToMidiTicks(endFrame, curBpm));
  bool ok = writeStandardMidiFile(filePath, track, startTick, endTick, true, curBpm);
  if (SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }
  return ok;
}

// ============================================================================
// Standard MIDI File (.mid) Parser & Loader + SD Card MIDI Clip Browser
// ============================================================================
struct SmfBufferedReader {
  FsFile *file;
  uint8_t *buf;
  uint32_t fileLen;
  uint32_t bufStart;
  uint32_t bufEnd;
};

FLASHMEM static bool smfReadByteAt(SmfBufferedReader &r, uint32_t pos, uint8_t &out) {
  if (pos >= r.fileLen) return false;
  if (pos < r.bufStart || pos >= r.bufEnd) {
    if (r.file->curPosition() != pos) {
      if (!r.file->seekSet(pos)) return false;
    }
    constexpr uint32_t bufCap = (uint32_t)(CHUNK_FRAMES * sizeof(uint32_t));
    size_t toRead = (size_t)min(bufCap, r.fileLen - pos);
    int rd = r.file->read(r.buf, toRead);
    if (rd <= 0) return false;
    r.bufStart = pos;
    r.bufEnd = pos + (uint32_t)rd;
  }
  out = r.buf[pos - r.bufStart];
  return true;
}

FLASHMEM static bool smfReadU16BE(SmfBufferedReader &r, uint32_t pos, uint16_t &out) {
  uint8_t b0 = 0, b1 = 0;
  if (!smfReadByteAt(r, pos, b0) || !smfReadByteAt(r, pos + 1, b1)) return false;
  out = (uint16_t)(((uint16_t)b0 << 8) | (uint16_t)b1);
  return true;
}

FLASHMEM static bool smfReadU32BE(SmfBufferedReader &r, uint32_t pos, uint32_t &out) {
  uint8_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
  if (!smfReadByteAt(r, pos, b0) || !smfReadByteAt(r, pos + 1, b1) ||
      !smfReadByteAt(r, pos + 2, b2) || !smfReadByteAt(r, pos + 3, b3)) {
    return false;
  }
  out = ((uint32_t)b0 << 24) | ((uint32_t)b1 << 16) | ((uint32_t)b2 << 8) | (uint32_t)b3;
  return true;
}

FLASHMEM static bool smfReadVlq(SmfBufferedReader &r, uint32_t &pos, uint32_t endPos, uint32_t &outVal) {
  outVal = 0;
  for (int i = 0; i < 4; i++) {
    if (pos >= endPos) return false;
    uint8_t b = 0;
    if (!smfReadByteAt(r, pos++, b)) return false;
    outVal = (outVal << 7) | (uint32_t)(b & 0x7Fu);
    if ((b & 0x80u) == 0) return true;
  }
  return true;
}

FLASHMEM bool midiSeqLoadMidFileToTrack(int dstTrack, uint32_t destStartFrame,
                                        const char *filePath, float curBpm) {
  if (dstTrack < 0 || dstTrack >= NUM_MIDI_TRACKS || !filePath || !filePath[0]) return false;
  if (destStartFrame >= MAX_REC_FRAMES) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  FsFile f = SD.sdfs.open(filePath, O_RDONLY);
  if (!f.isOpen()) return false;

  uint8_t *buf = reinterpret_cast<uint8_t *>(storageSharedChunkBuf());
  const uint32_t fileLen = (uint32_t)min((uint64_t)0xFFFFFFFFu, f.fileSize());
  if (!buf || fileLen < 14) {
    f.close();
    return false;
  }

  SmfBufferedReader rdr{&f, buf, fileLen, 0, 0};

  // Verify MThd header
  uint8_t m0 = 0, m1 = 0, m2 = 0, m3 = 0;
  uint32_t hdrLen = 0;
  uint16_t fmt = 0, numTrks = 0, division = 0;
  if (!smfReadByteAt(rdr, 0, m0) || !smfReadByteAt(rdr, 1, m1) ||
      !smfReadByteAt(rdr, 2, m2) || !smfReadByteAt(rdr, 3, m3) ||
      m0 != 'M' || m1 != 'T' || m2 != 'h' || m3 != 'd' ||
      !smfReadU32BE(rdr, 4, hdrLen) || hdrLen < 6 ||
      !smfReadU16BE(rdr, 8, fmt) || !smfReadU16BE(rdr, 10, numTrks) || !smfReadU16BE(rdr, 12, division)) {
    f.close();
    return false;
  }

  uint32_t srcPpqn = MIDI_PPQN;
  if ((division & 0x8000u) == 0 && (division & 0x7FFFu) > 0) {
    srcPpqn = (uint32_t)(division & 0x7FFFu);
  }

  const uint32_t destStartTick = framesToMidiTicks(destStartFrame, curBpm);
  const uint32_t maxAllowedTick = framesToMidiTicks(MAX_REC_FRAMES, curBpm);
  const uint32_t firstChunkPos = 8u + hdrLen;

  auto scaleTick = [&](uint64_t srcTick) __attribute__((always_inline)) -> uint32_t {
    uint64_t scaled = (srcTick * (uint64_t)MIDI_PPQN + (uint64_t)(srcPpqn / 2u)) / (uint64_t)srcPpqn;
    if (scaled > (uint64_t)maxAllowedTick) scaled = maxAllowedTick;
    return (uint32_t)scaled;
  };

  // Pass 0 = scan clip tick span, Pass 1 = insert Note / CC / PitchBend events
  uint32_t maxRelTick = 0;
  bool foundAnyTrack = false;
  bool poolFull = false;

  for (int pass = 0; pass < 2; pass++) {
    if (pass == 1) {
      if (!foundAnyTrack) {
        f.close();
        return false;
      }
      if (maxRelTick > 0) {
        uint64_t endT = min((uint64_t)maxAllowedTick, (uint64_t)destStartTick + (uint64_t)maxRelTick);
        if (endT > (uint64_t)destStartTick) {
          eraseEventsInRange(dstTrack, destStartTick, (uint32_t)(endT - 1u));
        }
      }
    }

    uint32_t chunkPos = firstChunkPos;
    uint16_t trksSeen = 0;
    while (chunkPos + 8u <= fileLen && (numTrks == 0 || trksSeen < numTrks)) {
      uint8_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
      uint32_t chunkLen = 0;
      if (!smfReadByteAt(rdr, chunkPos, c0) || !smfReadByteAt(rdr, chunkPos + 1, c1) ||
          !smfReadByteAt(rdr, chunkPos + 2, c2) || !smfReadByteAt(rdr, chunkPos + 3, c3) ||
          !smfReadU32BE(rdr, chunkPos + 4, chunkLen)) {
        break;
      }
      uint32_t dataPos = chunkPos + 8u;
      uint32_t dataEnd = (chunkLen <= fileLen - dataPos) ? (dataPos + chunkLen) : fileLen;
      chunkPos = dataEnd;

      if (c0 != 'M' || c1 != 'T' || c2 != 'r' || c3 != 'k') {
        continue;
      }
      trksSeen++;
      foundAnyTrack = true;

      uint32_t pos = dataPos;
      uint64_t absSrcTick = 0;
      uint8_t runningStatus = 0;
      uint32_t openNotes[4] = {};

      while (pos < dataEnd) {
        uint32_t delta = 0;
        if (!smfReadVlq(rdr, pos, dataEnd, delta)) break;
        absSrcTick += (uint64_t)delta;
        uint32_t relTick = scaleTick(absSrcTick);
        if (pass == 0 && relTick > maxRelTick) {
          maxRelTick = relTick;
        }

        if (pos >= dataEnd) break;
        uint8_t b = 0;
        if (!smfReadByteAt(rdr, pos++, b)) break;

        if (b == 0xFFu) {
          // Meta Event: 0xFF <type> <vlq len> <data>
          runningStatus = 0;
          if (pos >= dataEnd) break;
          uint8_t metaType = 0;
          if (!smfReadByteAt(rdr, pos++, metaType)) break;
          uint32_t metaLen = 0;
          if (!smfReadVlq(rdr, pos, dataEnd, metaLen)) break;
          if (metaLen > dataEnd - pos) break;
          pos += metaLen;
          if (metaType == 0x2Fu) {
            break; // End of Track
          }
          continue;
        }

        if (b == 0xF0u || b == 0xF7u) {
          // SysEx Event: 0xF0/0xF7 <vlq len> <data>
          runningStatus = 0;
          uint32_t sysexLen = 0;
          if (!smfReadVlq(rdr, pos, dataEnd, sysexLen)) break;
          if (sysexLen > dataEnd - pos) break;
          pos += sysexLen;
          continue;
        }

        if (b >= 0xF8u) {
          // Real-time system byte inside stream (rare): 0 data bytes
          continue;
        }
        if (b > 0xF0u) {
          // System Common message
          runningStatus = 0;
          if (b == 0xF2u) pos = min(dataEnd, pos + 2u);
          else if (b == 0xF1u || b == 0xF3u) pos = min(dataEnd, pos + 1u);
          continue;
        }

        uint8_t st = 0;
        uint8_t d1 = 0;
        if ((b & 0x80u) != 0) {
          st = b;
          runningStatus = st;
          if (pos >= dataEnd || !smfReadByteAt(rdr, pos++, d1)) break;
          d1 &= 0x7Fu;
        } else {
          if (runningStatus == 0) break;
          st = runningStatus;
          d1 = b & 0x7Fu;
        }

        uint8_t hi = st & 0xF0u;
        if (hi == 0xC0u || hi == 0xD0u) {
          // 1-data-byte channel messages (Program Change, Channel Aftertouch): ignore
          continue;
        }

        // 2-data-byte channel messages
        if (pos >= dataEnd) break;
        uint8_t d2 = 0;
        if (!smfReadByteAt(rdr, pos++, d2)) break;
        d2 &= 0x7Fu;

        // Keep only Note On/Off (0x90/0x80), CC (0xB0), and Pitch Bend (0xE0)
        if (hi != 0x80u && hi != 0x90u && hi != 0xB0u && hi != 0xE0u) {
          continue;
        }

        if (pass == 1) {
          uint8_t evStatus = hi;
          uint8_t evD1 = d1;
          uint8_t evD2 = d2;
          if (hi == 0x90u && d2 == 0) {
            evStatus = 0x80u;
          }
          uint64_t absTick = min((uint64_t)maxAllowedTick, (uint64_t)destStartTick + (uint64_t)relTick);
          MidiEvent ev = {(uint32_t)absTick, evStatus, evD1, evD2, 0};
          uint32_t bit = 1u << (evD1 & 31);
          uint32_t openCnt = (uint32_t)(__builtin_popcount(openNotes[0]) +
                                        __builtin_popcount(openNotes[1]) +
                                        __builtin_popcount(openNotes[2]) +
                                        __builtin_popcount(openNotes[3]));
          if (evStatus == 0x90u) {
            if (midiSeqRemainingPoolEvents() >= openCnt + 2u) {
              if (insertEventSorted(dstTrack, ev)) {
                openNotes[evD1 >> 5] |= bit;
              } else {
                poolFull = true;
              }
            } else {
              poolFull = true;
            }
          } else if (evStatus == 0x80u) {
            if (insertEventSorted(dstTrack, ev)) {
              openNotes[evD1 >> 5] &= ~bit;
            } else if (openNotes[evD1 >> 5] & bit) {
              poolFull = true;
            }
          } else {
            if (midiSeqRemainingPoolEvents() >= openCnt + 16u) {
              if (!insertEventSorted(dstTrack, ev)) {
                poolFull = true;
              }
            } else {
              poolFull = true;
            }
          }
        }
      }

      // Close any notes left open at the end of this MTrk
      if (pass == 1) {
        uint64_t closeTick = min((uint64_t)maxAllowedTick,
                                 (uint64_t)destStartTick + (uint64_t)max(scaleTick(absSrcTick), maxRelTick));
        for (uint8_t n = 0; n < 128; n++) {
          if (openNotes[n >> 5] & (1u << (n & 31))) {
            MidiEvent offEv = {(uint32_t)closeTick, 0x80u, n, 0, 0};
            insertEventSorted(dstTrack, offEv);
          }
        }
      }
    }
  }

  f.close();
  syncPlayIndexToTick(dstTrack, framesToMidiTicks(transport.tapeFrame, curBpm));
  midiSeqRebuildAllOverviews(curBpm, songMaxFrames());
  markSongDirty();
  if (poolFull) {
    uiShowToast("MIDI POOL FULL");
  }
  return true;
}

static constexpr int MAX_MIDI_BROWSER_ENTRIES = 32;
static constexpr int MIDI_BROWSER_DIR_MAX = 96;
static MidiBrowserEntry *const midiBrowserEntries = reinterpret_cast<MidiBrowserEntry *>(sharedBrowserPool);
static int midiBrowserCount = 0;
static int midiBrowserWinStart = 0;
static int midiBrowserWinCount = 0;
static int midiBrowserCur = 0;
static int midiBrowserScr = 0;
static int midiBrowserTrack = 0;
static uint32_t midiBrowserStart = 0;
static bool midiBrowserOpen = false;
static bool midiBrowserAudioMode = false;
static char midiBrowserDir[MIDI_BROWSER_DIR_MAX] = "";

FLASHMEM static bool hasMidExtension(const char *name) {
  if (!name) return false;
  size_t len = strlen(name);
  if (len >= 5 && strcasecmp(name + len - 4, ".mid") == 0) return true;
  if (len >= 6 && strcasecmp(name + len - 5, ".midi") == 0) return true;
  return false;
}

FLASHMEM static bool hasWavClipExtension(const char *name) {
  if (!name) return false;
  size_t len = strlen(name);
  return (len >= 5 && strcasecmp(name + len - 4, ".wav") == 0);
}

FLASHMEM static bool acceptMidiOrWavBrowserFile(const char *name, uint64_t) {
  return midiBrowserAudioMode ? hasWavClipExtension(name) : hasMidExtension(name);
}

FLASHMEM static void scanMidiBrowserDirectoryWindow(const MidiBrowserEntry *pivot, int pivotIdx, int wantStart) {
  pagedScanDirWindow<MidiBrowserEntry>(
      midiBrowserDir, midiBrowserEntries, MAX_MIDI_BROWSER_ENTRIES,
      midiBrowserCount, midiBrowserWinStart, midiBrowserWinCount,
      acceptMidiOrWavBrowserFile, pivot, pivotIdx, wantStart);
}

FLASHMEM static void scanMidiBrowserDirectory() {
  midiBrowserCur = 0;
  midiBrowserScr = 0;
  scanMidiBrowserDirectoryWindow(nullptr, 0, 0);
}

FLASHMEM static void syncMidiBrowserScroll() {
  pagedSyncWindowScroll(midiBrowserCount, MIDI_BROWSER_VISIBLE_ROWS, MAX_MIDI_BROWSER_ENTRIES,
                        midiBrowserCur, midiBrowserScr, midiBrowserWinStart, midiBrowserWinCount,
                        midiBrowserEntries, scanMidiBrowserDirectoryWindow);
}

FLASHMEM bool isMidiClipBrowserOpen() {
  return midiBrowserOpen;
}

FLASHMEM bool isAudioClipBrowserMode() {
  return midiBrowserAudioMode;
}

FLASHMEM int midiClipBrowserTargetTrack() {
  return midiBrowserTrack;
}

FLASHMEM const char *midiClipBrowserCurrentDir() {
  return midiBrowserDir;
}

FLASHMEM int midiClipBrowserEntryCount() {
  return midiBrowserCount;
}

FLASHMEM int midiClipBrowserCursor() {
  return midiBrowserCur;
}

FLASHMEM int midiClipBrowserScroll() {
  return midiBrowserScr;
}

FLASHMEM const MidiBrowserEntry *midiClipBrowserEntryAt(int idx) {
  if (idx < midiBrowserWinStart || idx >= midiBrowserWinStart + midiBrowserWinCount) return nullptr;
  return &midiBrowserEntries[idx - midiBrowserWinStart];
}

FLASHMEM void openMidiClipBrowser(int track, uint32_t startFrame) {
  midiBrowserAudioMode = false;
  midiBrowserTrack = constrain(track, 0, NUM_MIDI_TRACKS - 1);
  midiBrowserStart = min(startFrame, (uint32_t)MAX_REC_FRAMES - 1u);

  const char *song = currentSongName();
  char songDir[64] = {};
  if (song && song[0]) {
    snprintf(songDir, sizeof(songDir), "%s/%s", SONGS_DIR, song);
  }
  char songMidiDir[80];
  if (songDir[0] && SD.sdfs.exists(songDir) && ensureSongMidiDir(songMidiDir, sizeof(songMidiDir))) {
    snprintf(midiBrowserDir, MIDI_BROWSER_DIR_MAX, "%s", songMidiDir);
  } else {
    if (!SD.sdfs.exists(ROOT_DIR)) {
      SD.sdfs.mkdir(ROOT_DIR);
    }
    snprintf(midiBrowserDir, MIDI_BROWSER_DIR_MAX, "%s", ROOT_DIR);
  }

  scanMidiBrowserDirectory();
  if (midiBrowserCount > 1 && midiBrowserWinCount > 0 && strcmp(midiBrowserEntries[0].name, "..") == 0) {
    midiBrowserCur = 1;
  }
  syncMidiBrowserScroll();
  midiBrowserOpen = true;
}

FLASHMEM void openAudioClipBrowser(int track, uint32_t startFrame) {
  midiBrowserAudioMode = true;
  midiBrowserTrack = constrain(track, 0, NUM_AUDIO_TRACKS - 1);
  midiBrowserStart = min(startFrame, (uint32_t)MAX_REC_FRAMES - 1u);

  if (!SD.sdfs.exists(ROOT_DIR)) {
    SD.sdfs.mkdir(ROOT_DIR);
  }
  snprintf(midiBrowserDir, MIDI_BROWSER_DIR_MAX, "%s", ROOT_DIR);
  scanMidiBrowserDirectory();

  if (midiBrowserCount > 1 && midiBrowserWinCount > 0 && strcmp(midiBrowserEntries[0].name, "..") == 0) {
    midiBrowserCur = 1;
  }
  syncMidiBrowserScroll();
  midiBrowserOpen = true;
}

FLASHMEM void closeMidiClipBrowser() {
  wavPreviewStop();
  if (midiBrowserOpen) {
    midiBrowserDir[0] = '\0';
  }
  midiBrowserOpen = false;
  midiBrowserAudioMode = false;
}

FLASHMEM void midiClipBrowserMove(int dy, int pageDelta) {
  if (!midiBrowserOpen || midiBrowserCount <= 0) return;
  int step = dy + pageDelta * MIDI_BROWSER_VISIBLE_ROWS;
  if (step == 0) return;
  wavPreviewStop();
  midiBrowserCur = constrain(midiBrowserCur + step, 0, midiBrowserCount - 1);
  syncMidiBrowserScroll();
}

FLASHMEM void midiClipBrowserTogglePreview() {
  if (!midiBrowserOpen || !midiBrowserAudioMode || midiBrowserCount <= 0) {
    wavPreviewStop();
    return;
  }
  const int idx = constrain(midiBrowserCur, 0, midiBrowserCount - 1);
  const MidiBrowserEntry *ent = midiClipBrowserEntryAt(idx);
  if (!ent || ent->isDir != 0) {
    wavPreviewStop();
    return;
  }
  char fullPath[168];
  if (strcmp(midiBrowserDir, "/") == 0) {
    snprintf(fullPath, sizeof(fullPath), "/%.62s", ent->name);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%.95s/%.62s", midiBrowserDir, ent->name);
  }
  wavPreviewToggle(fullPath);
}

FLASHMEM bool midiClipBrowserConfirm(float curBpm) {
  if (!midiBrowserOpen || midiBrowserCount <= 0) return false;
  wavPreviewStop();
  const int idx = constrain(midiBrowserCur, 0, midiBrowserCount - 1);
  const MidiBrowserEntry *ent = midiClipBrowserEntryAt(idx);
  if (!ent) return false;
  char entName[sizeof(midiBrowserEntries[0].name)];
  const bool isDir = (ent->isDir != 0);
  memcpy(entName, ent->name, sizeof(entName));
  entName[sizeof(entName) - 1] = '\0';

  if (isDir) {
    if (!pagedStepBrowserDir(midiBrowserDir, MIDI_BROWSER_DIR_MAX, entName)) return false;
    scanMidiBrowserDirectory();
    if (midiBrowserCount > 1 && midiBrowserWinCount > 0 && strcmp(midiBrowserEntries[0].name, "..") == 0) {
      midiBrowserCur = 1;
    }
    syncMidiBrowserScroll();
    return false;
  }

  char fullPath[168];
  if (strcmp(midiBrowserDir, "/") == 0) {
    snprintf(fullPath, sizeof(fullPath), "/%.62s", entName);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%.95s/%.62s", midiBrowserDir, entName);
  }
  bool ok = midiBrowserAudioMode
                ? storageLoadWavFileToTrack(midiBrowserTrack, midiBrowserStart, fullPath)
                : midiSeqLoadMidFileToTrack(midiBrowserTrack, midiBrowserStart, fullPath, curBpm);
  if (!ok) {
    return false;
  }
  midiBrowserDir[0] = '\0';
  midiBrowserOpen = false;
  midiBrowserAudioMode = false;
  return true;
}

}  // namespace looper
