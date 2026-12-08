// music_scale.h — Song-Persisted Scale, Chord Voicing, Voice-Leading & Stamp Engine
#pragma once
#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>
#include "config.h"

namespace looper {

constexpr uint8_t MUSIC_NUM_ROOTS  = 12;
constexpr uint8_t MUSIC_NUM_SCALES = 15;
constexpr int     MUSIC_MAX_CHORD_NOTES = 8;

enum ScaleId : uint8_t {
  SCALE_CHROMATIC   = 0,
  SCALE_MAJOR       = 1,
  SCALE_NAT_MINOR   = 2,
  SCALE_DORIAN      = 3,
  SCALE_PHRYGIAN    = 4,
  SCALE_LYDIAN      = 5,
  SCALE_MIXOLYDIAN  = 6,
  SCALE_LOCRIAN     = 7,
  SCALE_HARM_MINOR  = 8,
  SCALE_MEL_MINOR   = 9,
  SCALE_MAJ_PENT    = 10,
  SCALE_MIN_PENT    = 11,
  SCALE_BLUES       = 12,
  SCALE_HIRAJOSHI   = 13,
  SCALE_WHOLE_TONE  = 14
};

enum ChordFlavor : uint8_t {
  CHORD_FLAVOR_TRIAD     = 0,
  CHORD_FLAVOR_7TH       = 1,
  CHORD_FLAVOR_9TH       = 2,
  CHORD_FLAVOR_TRUE_9TH  = 3,
  CHORD_FLAVOR_SUS4      = 4,
  CHORD_FLAVOR_TRUE_SUS4 = 5,
  CHORD_FLAVOR_SUS2      = 6,
  CHORD_FLAVOR_TRUE_SUS2 = 7,
  CHORD_FLAVOR_POWER     = 8,
  CHORD_FLAVOR_PWR_OCT   = 9,
  CHORD_FLAVOR_OPEN      = 10,
  CHORD_FLAVOR_COUNT     = 11
};

enum PerfInversionMode : uint8_t {
  PERF_INV_NEG2  = 0,
  PERF_INV_NEG1  = 1,
  PERF_INV_DROP2 = 2,
  PERF_INV_ROOT  = 3,
  PERF_INV_LIFT2 = 4,
  PERF_INV_POS1  = 5,
  PERF_INV_POS2  = 6,
  PERF_INV_VLEAD = 7,
  PERF_INV_COUNT = 8
};

enum ChordStampShape : uint8_t {
  STAMP_SINGLE      = 0,
  STAMP_TRIAD       = 1,
  STAMP_7TH         = 2,
  STAMP_9TH         = 3,
  STAMP_TRUE_9TH    = 4,
  STAMP_SUS4        = 5,
  STAMP_TRUE_SUS4   = 6,
  STAMP_SUS2        = 7,
  STAMP_TRUE_SUS2   = 8,
  STAMP_POWER       = 9,
  STAMP_PWR_OCT     = 10,
  STAMP_OPEN        = 11,
  STAMP_SHAPE_COUNT = 12
};

struct BuiltChord {
  uint8_t notes[MUSIC_MAX_CHORD_NOTES];
  uint8_t count;
  uint8_t rootPc;      // 0..11 pitch class of chord root
  uint8_t bassNote;    // MIDI note for bass trigger (1 octave below chord root, clamped)
  char    roman[8];    // Scale-aware Roman numeral (e.g. "I", "i", "III+", "viio", "I^", "bVI")
  char    label[14];   // Formatted chord name (e.g. "Cm7", "EbMaj7#5", "Fsus#4", "G7b9")
};

struct VoiceLeadState {
  int16_t homeCenterX10;                   // <= 0 when uninitialized / reset
  uint8_t homeRootMidi;                    // Anchor root MIDI note for extended (>1 oct) voicings
  uint8_t prevRootPc;                      // 0..11 pitch class of previous chord root
  uint8_t prevCount;                       // Number of notes in prevNotes
  uint8_t prevNotes[MUSIC_MAX_CHORD_NOTES];
};

inline void musicResetVoiceLead(VoiceLeadState &st) {
  st.homeCenterX10 = 0;
  st.homeRootMidi = 0;
  st.prevRootPc = 0;
  st.prevCount = 0;
}

// Song-persisted Root + Scale accessors (defaults: C Major)
uint8_t musicRoot();
void musicSetRoot(int root, bool markDirty = true);
void musicStepRoot(int delta);

uint8_t musicScale();
void musicSetScale(int scaleId, bool markDirty = true);
void musicStepScale(int delta);

const char *musicKeyNoteName(uint8_t pitchClass, uint8_t root, uint8_t scaleId);
void musicFormatNoteOctave(uint8_t midiNote, uint8_t root, uint8_t scaleId,
                           char *out, size_t outSz);
const char *musicScaleShortName(uint8_t scaleId);
const char *musicChordFlavorName(uint8_t flavor);
const char *musicPerfInvName(uint8_t perfInv);
const char *musicPerfInvShortTag(uint8_t perfInv);
const char *musicStampShapeName(uint8_t shape);

// Scale membership, snapping & degree mapping
uint8_t musicScaleLength(uint8_t scaleId);
bool musicNoteInScale(uint8_t midiNote, uint8_t root, uint8_t scaleId);
uint8_t musicSnapNoteToScale(int midiNote, uint8_t root, uint8_t scaleId);
uint8_t musicScaleDegreeNote(int degreeIndex, int baseOctave, uint8_t root, uint8_t scaleId);
int musicStepScaleNote(int curNote, int stepDir, uint8_t root, uint8_t scaleId, bool chordDegrees);
void musicRomanForScaleNote(uint8_t midiNote, uint8_t root, uint8_t scaleId, char *outRoman, size_t outSz);

// Build live performance chord for degree 0..7 (diatonic or borrowed) with optional extension, inversion & voice-leading
void musicBuildDegreeChord(int degree0To7, int baseOctave, uint8_t root, uint8_t scaleId,
                           uint8_t flavor, bool borrowed, bool addUpperExt,
                           bool voiceLead, VoiceLeadState *ioVLead, BuiltChord &out,
                           uint8_t perfInv = PERF_INV_ROOT);

// Build Piano Roll chord stamp from an anchor root MIDI note, stamp shape, inversion, and optional EXT / BASS
int musicBuildStampChord(uint8_t anchorNote, uint8_t root, uint8_t scaleId,
                         uint8_t shape, uint8_t inversion,
                         uint8_t outNotes[MUSIC_MAX_CHORD_NOTES],
                         bool addExt = false, bool addBass = false);

}  // namespace looper
