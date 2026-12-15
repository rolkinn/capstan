// music_scale.cpp — Song-Persisted Scale, Chord Voicing, Voice-Leading & Stamp Engine
#include "music_scale.h"
#include "storage.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>

namespace looper {

static uint8_t gMusicRoot  = 0;            // C
static uint8_t gMusicScale = SCALE_MAJOR;  // Major

PROGMEM static const char *const ROOT_NAMES[MUSIC_NUM_ROOTS] = {
  "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};

PROGMEM static const char *const ROOT_NAMES_FLAT[MUSIC_NUM_ROOTS] = {
  "C", "Db", "D", "Eb", "E", "F", "Gb", "G", "Ab", "A", "Bb", "B"
};

// Diatonic letter natural semitones: C=0, D=2, E=4, F=5, G=7, A=9, B=11
PROGMEM static const uint8_t LETTER_NAT_SEMI[7] = {0, 2, 4, 5, 7, 9, 11};

// Conservatory enharmonic letter tables for white-key accidentals (Cb, Fb, E#, B#) & double accidentals (Fx, Bbb)
PROGMEM static const char *const LETTER_DBL_FLAT[7]  = {"Cbb", "Dbb", "Ebb", "Fbb", "Gbb", "Abb", "Bbb"};
PROGMEM static const char *const LETTER_FLAT[7]      = {"Cb",  "Db",  "Eb",  "Fb",  "Gb",  "Ab",  "Bb"};
PROGMEM static const char *const LETTER_NAT[7]       = {"C",   "D",   "E",   "F",   "G",   "A",   "B"};
PROGMEM static const char *const LETTER_SHARP[7]     = {"C#",  "D#",  "E#",  "F#",  "G#",  "A#",  "B#"};
PROGMEM static const char *const LETTER_DBL_SHARP[7] = {"Cx",  "Dx",  "Ex",  "Fx",  "Gx",  "Ax",  "Bx"};

// Sharp vs. flat tonic letter (0..6 = C..B) and Line-of-Fifths position per pitch class 0..11
PROGMEM static const uint8_t PC_SHARP_LETTER[12] = {0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6};
PROGMEM static const int8_t  PC_SHARP_FIFTHS[12] = {0, 7, 2, 9, 4, -1, 6, 1, 8, 3, 10, 5};
PROGMEM static const uint8_t PC_FLAT_LETTER[12]  = {0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6, 6};
PROGMEM static const int8_t  PC_FLAT_FIFTHS[12]  = {0, -5, 2, -3, 4, -1, -6, 1, -4, 3, -2, 5};

// Modal fifths offset relative to Ionian/Major (Lydian +1, Major 0, Mixo -1, Dorian -2, Minor -3, Phryg -4, Locrian -5)
PROGMEM static const int8_t MODE_FIFTHS_OFF[MUSIC_NUM_SCALES] = {
  0, 0, -3, -2, -4, 1, -1, -5, -3, -3, 0, -3, -3, -3, 0
};

PROGMEM static const char *const SCALE_SHORT_NAMES[MUSIC_NUM_SCALES] = {
  "CHROM", "MAJOR", "MINOR", "DORIAN", "PHRYG", "LYDIAN", "MIXOLY", "LOCRN",
  "HARM.M", "MEL.M", "MAJ.PN", "MIN.PN", "BLUES", "HIRAJ", "WHOLE"
};

PROGMEM static const char *const FLAVOR_NAMES[CHORD_FLAVOR_COUNT] = {
  "TRIAD", "7TH", "9TH", "TRUE 9", "SUS4", "TRUE S4", "SUS2", "TRUE S2", "POWER", "PWR+OCT", "OPEN"
};

PROGMEM static const char *const PERF_INV_NAMES[PERF_INV_COUNT] = {
  "INV -2", "INV -1", "DROP 2", "ROOT", "LIFT 2", "INV +1", "INV +2", "V.LEAD"
};

PROGMEM static const char *const PERF_INV_TAGS[PERF_INV_COUNT] = {
  "-2", "-1", "D2", "", "L2", "+1", "+2", "VL"
};

struct ScaleDef {
  uint16_t mask;        // bit s set if semitone offset s (0..11) is in scale
  uint8_t count;        // number of notes per octave
  uint8_t isMinorLike;  // 1 if minor family (used for borrowed chord table)
  uint8_t offsets[12];  // ascending semitone offsets from root
};

PROGMEM static const ScaleDef SCALE_DEFS[MUSIC_NUM_SCALES] = {
  // 0: Chromatic
  {0x0FFFu, 12, 0, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}},
  // 1: Major (0, 2, 4, 5, 7, 9, 11)
  {0b101010110101u, 7, 0, {0, 2, 4, 5, 7, 9, 11, 0, 0, 0, 0, 0}},
  // 2: Natural Minor (0, 2, 3, 5, 7, 8, 10)
  {0b010110101101u, 7, 1, {0, 2, 3, 5, 7, 8, 10, 0, 0, 0, 0, 0}},
  // 3: Dorian (0, 2, 3, 5, 7, 9, 10)
  {0b011010101101u, 7, 1, {0, 2, 3, 5, 7, 9, 10, 0, 0, 0, 0, 0}},
  // 4: Phrygian (0, 1, 3, 5, 7, 8, 10)
  {0b010110101011u, 7, 1, {0, 1, 3, 5, 7, 8, 10, 0, 0, 0, 0, 0}},
  // 5: Lydian (0, 2, 4, 6, 7, 9, 11)
  {0b101011010101u, 7, 0, {0, 2, 4, 6, 7, 9, 11, 0, 0, 0, 0, 0}},
  // 6: Mixolydian (0, 2, 4, 5, 7, 9, 10)
  {0b011010110101u, 7, 0, {0, 2, 4, 5, 7, 9, 10, 0, 0, 0, 0, 0}},
  // 7: Locrian (0, 1, 3, 5, 6, 8, 10)
  {0b010101101011u, 7, 1, {0, 1, 3, 5, 6, 8, 10, 0, 0, 0, 0, 0}},
  // 8: Harmonic Minor (0, 2, 3, 5, 7, 8, 11)
  {0b100110101101u, 7, 1, {0, 2, 3, 5, 7, 8, 11, 0, 0, 0, 0, 0}},
  // 9: Melodic Minor (0, 2, 3, 5, 7, 9, 11)
  {0b101010101101u, 7, 1, {0, 2, 3, 5, 7, 9, 11, 0, 0, 0, 0, 0}},
  // 10: Major Pentatonic (0, 2, 4, 7, 9)
  {0b001010010101u, 5, 0, {0, 2, 4, 7, 9, 0, 0, 0, 0, 0, 0, 0}},
  // 11: Minor Pentatonic (0, 3, 5, 7, 10)
  {0b010010101001u, 5, 1, {0, 3, 5, 7, 10, 0, 0, 0, 0, 0, 0, 0}},
  // 12: Blues (0, 3, 5, 6, 7, 10)
  {0b010011101001u, 6, 1, {0, 3, 5, 6, 7, 10, 0, 0, 0, 0, 0}},
  // 13: Hirajoshi (0, 2, 3, 7, 8)
  {0b000110001101u, 5, 1, {0, 2, 3, 7, 8, 0, 0, 0, 0, 0, 0, 0}},
  // 14: Whole Tone (0, 2, 4, 6, 8, 10)
  {0b010101010101u, 6, 0, {0, 2, 4, 6, 8, 10, 0, 0, 0, 0, 0}}
};

// Borrowed / Modal-Interchange chord specs: {semitoneOffsetFromKeyRoot, thirdSemi, fifthSemi, seventhSemi, degLetter, roman}
struct BorrowedSpec {
  uint8_t rootSemi;
  uint8_t i3;
  uint8_t i5;
  uint8_t i7;
  uint8_t degLetter; // 0..6 Roman degree letter offset from tonic (I..VII) for enharmonic spelling
  const char *roman;
};

PROGMEM static const char *const DIAT_ROMAN_UPPER_BASE[7] = {
  "I", "II", "III", "IV", "V", "VI", "VII"
};
PROGMEM static const char *const DIAT_ROMAN_LOWER_BASE[7] = {
  "i", "ii", "iii", "iv", "v", "vi", "vii"
};
PROGMEM static const char *const WHOLE_TONE_ROMAN[8] = {
  "I+", "II+", "III+", "#IV+", "#V+", "bVII+", "I+^", "II+^"
};

// Degree-matched Major-family borrowed chords across 8 slots (0..6 = 1st..7th, 7 = 1st+oct):
// 0 (U): i, 1 (LU / 6C-U): bIIMaj7, 2 (LD / 6C-R): bIIIMaj7, 3 (L / 6C-D): iv7,
// 4 (R / 6C-OPT): v7, 5 (D / 6C-EDT): bVIMaj7, 6 (RD): bVII7, 7 (UD): i^ (+1 oct)
PROGMEM static const BorrowedSpec BORROWED_MAJOR[8] = {
  {0,  3, 7, 10, 0, "i"},
  {1,  4, 7, 11, 1, "bII"},
  {3,  4, 7, 11, 2, "bIII"},
  {5,  3, 7, 10, 3, "iv"},
  {7,  3, 7, 10, 4, "v"},
  {8,  4, 7, 11, 5, "bVI"},
  {10, 4, 7, 10, 6, "bVII"},
  {12, 3, 7, 10, 0, "i^"}
};

// Degree-matched Minor-family borrowed chords across 8 slots (0..6 = 1st..7th, 7 = 1st+oct):
// 0 (U): IMaj7, 1 (LU / 6C-U): bIIMaj7, 2 (LD / 6C-R): III+Maj7, 3 (L / 6C-D): IV7,
// 4 (R / 6C-OPT): V7, 5 (D / 6C-EDT): viø7 (m7b5), 6 (RD): viio7, 7 (UD): I^ (+1 oct)
PROGMEM static const BorrowedSpec BORROWED_MINOR[8] = {
  {0,  4, 7, 11, 0, "I"},
  {1,  4, 7, 11, 1, "bII"},
  {3,  4, 8, 11, 2, "III+"},
  {5,  4, 7, 10, 3, "IV"},
  {7,  4, 7, 10, 4, "V"},
  {9,  3, 6, 10, 5, "vio"},
  {11, 3, 6, 9,  6, "viio"},
  {12, 4, 7, 11, 0, "I^"}
};

FLASHMEM static BorrowedSpec resolveBorrowedSpec(uint8_t scaleId, int degSlot) {
  uint8_t s = scaleId % MUSIC_NUM_SCALES;
  int slot = constrain(degSlot, 0, 7);
  const bool minorFam = (SCALE_DEFS[s].isMinorLike != 0);
  BorrowedSpec bs = minorFam ? BORROWED_MINOR[slot] : BORROWED_MAJOR[slot];

  // Replace any borrowed chord that would duplicate an already-diatonic chord on that degree
  if (s == SCALE_MIXOLYDIAN) {
    if (slot == 4) bs = {7, 4, 7, 10, 4, "V"};
    else if (slot == 6) bs = {11, 3, 6, 9, 6, "viio"};
  } else if (s == SCALE_DORIAN) {
    if (slot == 3) bs = {5, 3, 7, 10, 3, "iv"};
    else if (slot == 5) bs = {8, 4, 7, 11, 5, "bVI"};
  } else if ((s == SCALE_PHRYGIAN || s == SCALE_LOCRIAN) && slot == 1) {
    bs = {2, 3, 7, 10, 1, "ii"};
  } else if (s == SCALE_HARM_MINOR) {
    if (slot == 2) bs = {3, 4, 7, 11, 2, "bIII"};
    else if (slot == 4) bs = {7, 3, 7, 10, 4, "v"};
    else if (slot == 6) bs = {10, 4, 7, 10, 6, "bVII"};
  } else if (s == SCALE_MEL_MINOR) {
    if (slot == 2) bs = {3, 4, 7, 11, 2, "bIII"};
    else if (slot == 3) bs = {5, 3, 7, 10, 3, "iv"};
    else if (slot == 4) bs = {7, 3, 7, 10, 4, "v"};
    else if (slot == 5) bs = {8, 4, 7, 11, 5, "bVI"};
    else if (slot == 6) bs = {10, 4, 7, 10, 6, "bVII"};
  }
  return bs;
}

FLASHMEM uint8_t musicRoot() {
  return gMusicRoot;
}

FLASHMEM void musicSetRoot(int root, bool markDirty) {
  int r = root % (int)MUSIC_NUM_ROOTS;
  if (r < 0) r += MUSIC_NUM_ROOTS;
  if (gMusicRoot != (uint8_t)r) {
    gMusicRoot = (uint8_t)r;
    if (markDirty) markSongDirty();
  }
}

FLASHMEM void musicStepRoot(int delta) {
  musicSetRoot((int)gMusicRoot + delta, true);
}

FLASHMEM uint8_t musicScale() {
  return gMusicScale;
}

FLASHMEM void musicSetScale(int scaleId, bool markDirty) {
  int s = scaleId % (int)MUSIC_NUM_SCALES;
  if (s < 0) s += MUSIC_NUM_SCALES;
  if (gMusicScale != (uint8_t)s) {
    gMusicScale = (uint8_t)s;
    if (markDirty) markSongDirty();
  }
}

FLASHMEM void musicStepScale(int delta) {
  musicSetScale((int)gMusicScale + delta, true);
}

static uint8_t effectiveHarmonicScale(uint8_t scaleId);

FLASHMEM static void resolveKeySignature(uint8_t root, uint8_t scaleId,
                                         uint8_t &outTonicLetter, int8_t &outKeyFifths) {
  uint8_t r = root % MUSIC_NUM_ROOTS;
  uint8_t s = scaleId % MUSIC_NUM_SCALES;
  int modeOff = (int)MODE_FIFTHS_OFF[s];
  int sf = (int)PC_SHARP_FIFTHS[r] + modeOff;
  int ff = (int)PC_FLAT_FIFTHS[r] + modeOff;
  if (PC_SHARP_LETTER[r] != PC_FLAT_LETTER[r] &&
      (abs(ff) < abs(sf) || (abs(ff) == abs(sf) && r != 6))) {
    outTonicLetter = PC_FLAT_LETTER[r];
    outKeyFifths = (int8_t)ff;
  } else {
    outTonicLetter = PC_SHARP_LETTER[r];
    outKeyFifths = (int8_t)sf;
  }
}

FLASHMEM static const char *spellPitchForDegree(uint8_t pitchClass, int degreeLetterOffset,
                                                uint8_t tonicLetter, int8_t keyFifths) {
  uint8_t pc = pitchClass % MUSIC_NUM_ROOTS;
  if (degreeLetterOffset >= 0) {
    int targetLetter = ((int)tonicLetter + degreeLetterOffset) % 7;
    int nat = (int)LETTER_NAT_SEMI[targetLetter];
    int diff = ((int)pc - nat + 12) % 12;
    if (diff == 0)  return LETTER_NAT[targetLetter];
    if (diff == 11) return LETTER_FLAT[targetLetter];
    if (diff == 1)  return LETTER_SHARP[targetLetter];
    if (diff == 10) return LETTER_DBL_FLAT[targetLetter];
    if (diff == 2)  return LETTER_DBL_SHARP[targetLetter];
  }
  return (keyFifths < 0) ? ROOT_NAMES_FLAT[pc] : ROOT_NAMES[pc];
}

FLASHMEM const char *musicKeyNoteName(uint8_t pitchClass, uint8_t root, uint8_t scaleId) {
  uint8_t pc = pitchClass % MUSIC_NUM_ROOTS;
  uint8_t r  = root % MUSIC_NUM_ROOTS;
  uint8_t s  = scaleId % MUSIC_NUM_SCALES;
  uint8_t hScale = (s == SCALE_CHROMATIC) ? SCALE_CHROMATIC : effectiveHarmonicScale(s);
  uint8_t tonicLetter = 0;
  int8_t keyFifths = 0;
  resolveKeySignature(r, hScale, tonicLetter, keyFifths);
  if (pc == r) {
    return spellPitchForDegree(pc, 0, tonicLetter, keyFifths);
  }
  if (hScale != SCALE_CHROMATIC && hScale != SCALE_WHOLE_TONE) {
    const ScaleDef &sd = SCALE_DEFS[hScale];
    for (int d = 0; d < (int)sd.count && d < 7; d++) {
      if ((((int)r + (int)sd.offsets[d]) % 12) == (int)pc) {
        return spellPitchForDegree(pc, d, tonicLetter, keyFifths);
      }
    }
  }
  return spellPitchForDegree(pc, -1, tonicLetter, keyFifths);
}

FLASHMEM void musicFormatNoteOctave(uint8_t midiNote, uint8_t root, uint8_t scaleId,
                                    char *out, size_t outSz) {
  if (!out || outSz == 0) return;
  uint8_t n = midiNote & 0x7F;
  int oct = ((int)n / 12) - 1; // Scientific Pitch: C-1 = 0, C4 = 60, A4 = 69
  snprintf(out, outSz, "%s%d", musicKeyNoteName(n % 12, root, scaleId), oct);
}

FLASHMEM const char *musicScaleShortName(uint8_t scaleId) {
  return SCALE_SHORT_NAMES[scaleId % MUSIC_NUM_SCALES];
}

FLASHMEM const char *musicChordFlavorName(uint8_t flavor) {
  return FLAVOR_NAMES[flavor % CHORD_FLAVOR_COUNT];
}

FLASHMEM const char *musicPerfInvName(uint8_t perfInv) {
  return PERF_INV_NAMES[perfInv % PERF_INV_COUNT];
}

FLASHMEM const char *musicPerfInvShortTag(uint8_t perfInv) {
  return PERF_INV_TAGS[perfInv % PERF_INV_COUNT];
}

FLASHMEM const char *musicStampShapeName(uint8_t shape) {
  uint8_t sh = shape % STAMP_SHAPE_COUNT;
  if (sh == STAMP_SINGLE) return "1-NOTE";
  return FLAVOR_NAMES[(sh - 1) % CHORD_FLAVOR_COUNT];
}

FLASHMEM uint8_t musicScaleLength(uint8_t scaleId) {
  return SCALE_DEFS[scaleId % MUSIC_NUM_SCALES].count;
}

FLASHMEM bool musicNoteInScale(uint8_t midiNote, uint8_t root, uint8_t scaleId) {
  const ScaleDef &sd = SCALE_DEFS[scaleId % MUSIC_NUM_SCALES];
  int rel = ((int)(midiNote & 0x7F) - (int)(root % 12) + 120) % 12;
  return (sd.mask & (1u << rel)) != 0;
}

FLASHMEM uint8_t musicSnapNoteToScale(int midiNote, uint8_t root, uint8_t scaleId) {
  int clamped = constrain(midiNote, 0, 127);
  if (musicNoteInScale((uint8_t)clamped, root, scaleId)) {
    return (uint8_t)clamped;
  }
  for (int d = 1; d <= 6; d++) {
    if (clamped - d >= 0 && musicNoteInScale((uint8_t)(clamped - d), root, scaleId)) {
      return (uint8_t)(clamped - d);
    }
    if (clamped + d <= 127 && musicNoteInScale((uint8_t)(clamped + d), root, scaleId)) {
      return (uint8_t)(clamped + d);
    }
  }
  return (uint8_t)clamped;
}

FLASHMEM static int floorDivInt(int a, int b) {
  int q = a / b;
  int r = a % b;
  if (r != 0 && ((r < 0) != (b < 0))) q--;
  return q;
}

FLASHMEM uint8_t musicScaleDegreeNote(int degreeIndex, int baseOctave, uint8_t root, uint8_t scaleId) {
  const ScaleDef &sd = SCALE_DEFS[scaleId % MUSIC_NUM_SCALES];
  int cnt = max(1, (int)sd.count);
  int octShift = floorDivInt(degreeIndex, cnt);
  int deg = degreeIndex - octShift * cnt;
  int midi = (baseOctave + 1 + octShift) * 12 + (int)(root % 12) + (int)sd.offsets[deg];
  return (uint8_t)constrain(midi, 0, 127);
}

FLASHMEM int musicStepScaleNote(int curNote, int stepDir, uint8_t root, uint8_t scaleId, bool chordDegrees) {
  int clamped = constrain(curNote, 0, 127);
  if (stepDir == 0) return clamped;
  uint8_t s = scaleId % MUSIC_NUM_SCALES;
  uint8_t effScl = (chordDegrees && s != SCALE_CHROMATIC) ? effectiveHarmonicScale(s) : s;
  int dir = (stepDir > 0) ? 1 : -1;
  for (int cand = clamped + dir; cand >= 0 && cand <= 127; cand += dir) {
    if (musicNoteInScale((uint8_t)cand, root, effScl)) {
      return cand;
    }
  }
  return clamped;
}

FLASHMEM void musicRomanForScaleNote(uint8_t midiNote, uint8_t root, uint8_t scaleId, char *outRoman, size_t outSz) {
  if (!outRoman || outSz == 0) return;
  outRoman[0] = '\0';
  uint8_t s = scaleId % MUSIC_NUM_SCALES;
  if (s == SCALE_CHROMATIC) return;
  uint8_t hScale = effectiveHarmonicScale(s);
  uint8_t n = midiNote & 0x7F;
  if (!musicNoteInScale(n, root, hScale)) return;

  const ScaleDef &sd = SCALE_DEFS[hScale];
  int rel = ((int)n - (int)(root % 12) + 120) % 12;
  int deg = 0;
  for (int i = 0; i < (int)sd.count; i++) {
    if ((int)sd.offsets[i] == rel) {
      deg = i;
      break;
    }
  }
  if (hScale == SCALE_WHOLE_TONE) {
    snprintf(outRoman, outSz, "%s", WHOLE_TONE_ROMAN[deg % 6]);
    return;
  }
  int rMid  = (int)musicScaleDegreeNote(deg, 4, root, hScale);
  int n3Mid = (int)musicScaleDegreeNote(deg + 2, 4, root, hScale);
  int n5Mid = (int)musicScaleDegreeNote(deg + 4, 4, root, hScale);
  int thirdSemi = n3Mid - rMid;
  int fifthSemi = n5Mid - rMid;
  const char *baseRom = (thirdSemi == 4) ? DIAT_ROMAN_UPPER_BASE[deg % 7] : DIAT_ROMAN_LOWER_BASE[deg % 7];
  const char *qualSuf = (fifthSemi == 6 && thirdSemi == 3) ? "o"
                      : (fifthSemi == 8 && thirdSemi == 4) ? "+"
                                                           : "";
  snprintf(outRoman, outSz, "%s%s", baseRom, qualSuf);
}

FLASHMEM static void sortAndDedupNotes(uint8_t *notes, int &count) {
  for (int i = 1; i < count; i++) {
    uint8_t v = notes[i];
    int j = i - 1;
    while (j >= 0 && notes[j] > v) {
      notes[j + 1] = notes[j];
      j--;
    }
    notes[j + 1] = v;
  }
  int w = 0;
  for (int i = 0; i < count; i++) {
    if (w == 0 || notes[i] != notes[w - 1]) {
      notes[w++] = notes[i];
    }
  }
  count = w;
}

FLASHMEM static bool chordHasPitchExcept(const uint8_t *notes, int count, int skipIdx, int pitch) {
  for (int i = 0; i < count; i++) {
    if (i != skipIdx && (int)notes[i] == pitch) return true;
  }
  return false;
}

FLASHMEM static void applyPerfInversionToNotes(uint8_t *notes, int &count, uint8_t perfInv) {
  if (count <= 1) return;
  uint8_t mode = perfInv % PERF_INV_COUNT;
  if (mode == PERF_INV_ROOT || mode == PERF_INV_VLEAD) return;

  if (mode == PERF_INV_DROP2) {
    int dropIdx = count - 2;
    int cand = (int)notes[dropIdx] - 12;
    while (cand >= 12 && chordHasPitchExcept(notes, count, dropIdx, cand)) {
      cand -= 12;
    }
    if (cand >= 12) {
      notes[dropIdx] = (uint8_t)cand;
      sortAndDedupNotes(notes, count);
    }
    return;
  }

  if (mode == PERF_INV_LIFT2) {
    int liftIdx = 1;
    int cand = (int)notes[liftIdx] + 12;
    while (cand <= 127 && chordHasPitchExcept(notes, count, liftIdx, cand)) {
      cand += 12;
    }
    if (cand <= 127) {
      notes[liftIdx] = (uint8_t)cand;
      sortAndDedupNotes(notes, count);
    }
    return;
  }

  if (mode == PERF_INV_POS1 || mode == PERF_INV_POS2) {
    int folds = (mode == PERF_INV_POS1) ? 1 : 2;
    for (int f = 0; f < folds; f++) {
      int cand = (int)notes[0] + 12;
      while (cand <= 127 && chordHasPitchExcept(notes, count, 0, cand)) {
        cand += 12;
      }
      if (cand <= 127) {
        notes[0] = (uint8_t)cand;
        sortAndDedupNotes(notes, count);
      }
    }
    return;
  }

  // PERF_INV_NEG1 or PERF_INV_NEG2: fold highest voice(s) down an octave
  int folds = (mode == PERF_INV_NEG1) ? 1 : 2;
  for (int f = 0; f < folds; f++) {
    int hiIdx = count - 1;
    int cand = (int)notes[hiIdx] - 12;
    while (cand >= 12 && chordHasPitchExcept(notes, count, hiIdx, cand)) {
      cand -= 12;
    }
    if (cand >= 12) {
      notes[hiIdx] = (uint8_t)cand;
      sortAndDedupNotes(notes, count);
    }
  }
}

FLASHMEM static void formatChordLabelWithRoot(const char *rName, uint8_t rootPc,
                                              const uint8_t *notes, int count,
                                              char *out, size_t outSz) {
  if (!out || outSz == 0) return;
  if (!notes || count <= 1) {
    snprintf(out, outSz, "%s", rName);
    return;
  }

  uint16_t ivMask = 0;
  for (int i = 0; i < count; i++) {
    int semi = ((int)(notes[i] & 0x7F) - (int)(rootPc % 12) + 120) % 12;
    ivMask |= (uint16_t)(1u << semi);
  }

  const bool hasFlat2 = (ivMask & (1u << 1)) != 0;
  const bool has2     = (ivMask & (1u << 2)) != 0;
  const bool hasMin3  = (ivMask & (1u << 3)) != 0;
  const bool hasMaj3  = (ivMask & (1u << 4)) != 0;
  const bool has4     = (ivMask & (1u << 5)) != 0;
  const bool hasDim5  = (ivMask & (1u << 6)) != 0;
  const bool hasPer5  = (ivMask & (1u << 7)) != 0;
  const bool hasAug5  = (ivMask & (1u << 8)) != 0;
  const bool hasDim7  = (ivMask & (1u << 9)) != 0;
  const bool hasMin7  = (ivMask & (1u << 10)) != 0;
  const bool hasMaj7  = (ivMask & (1u << 11)) != 0;

  const char *qual = "";
  if (!hasMin3 && !hasMaj3) {
    if (has4 && hasDim5 && !hasPer5) qual = "sus4b5";
    else if (has4 && hasMin7)        qual = "7sus4";
    else if (has4 && hasMaj7)        qual = "M7sus4";
    else if (has4 && hasAug5 && !hasPer5) qual = "sus4#5";
    else if (has4)                   qual = "sus4";
    else if (hasDim5 && (hasPer5 || hasAug5)) qual = hasAug5 ? "sus#4+" : "sus#4";
    else if (has2 && hasDim5 && !hasPer5)     qual = "sus2b5";
    else if (has2 && hasAug5 && !hasPer5)     qual = "sus2#5";
    else if (has2 && hasMin7)        qual = "7sus2";
    else if (has2)                   qual = "sus2";
    else if (hasFlat2)               qual = "susb2";
    else if (hasPer5)                qual = "5";
    else if (hasDim5)                qual = "(b5)";
    else if (hasAug5)                qual = "(#5)";
    else                             qual = "";
  } else if (hasMin3 && !hasMaj3) {
    if (hasDim5 && !hasPer5) {
      if (hasMin7 && has2)          qual = "m9b5";
      else if (hasMin7 && hasFlat2) qual = "m7b5b9";
      else if (hasMin7)             qual = "m7b5";
      else if (hasDim7)             qual = "dim7";
      else                          qual = "dim";
    } else if (hasMaj7) {
      qual = has2 ? "mMaj9" : "mMaj7";
    } else if (hasMin7 && has2) {
      qual = "m9";
    } else if (hasMin7 && hasFlat2) {
      qual = "m7b9";
    } else if (hasMin7) {
      qual = "m7";
    } else if (has2) {
      qual = "madd9";
    } else if (hasFlat2) {
      qual = "m(b9)";
    } else {
      qual = "m";
    }
  } else {
    if (hasAug5 && !hasPer5) {
      if (hasMaj7 && has2)          qual = "M9#5";
      else if (hasMaj7)             qual = "Maj7#5";
      else if (hasMin7 && has2)     qual = "9#5";
      else if (hasMin7 && hasFlat2) qual = "7#5b9";
      else if (hasMin7)             qual = "7#5";
      else if (has2)                qual = "aug9";
      else                          qual = "aug";
    } else if (hasMaj7 && has2) {
      qual = "Maj9";
    } else if (hasMaj7 && hasFlat2) {
      qual = "Maj7b9";
    } else if (hasMaj7) {
      qual = "Maj7";
    } else if (hasMin7 && has2) {
      qual = "9";
    } else if (hasMin7 && hasFlat2) {
      qual = "7b9";
    } else if (hasMin7) {
      qual = "7";
    } else if (has2) {
      qual = "add9";
    } else {
      qual = "";
    }
  }
  snprintf(out, outSz, "%s%s", rName, qual);
}

// Maps pentatonic/blues/chromatic scales to heptatonic parents while keeping SCALE_WHOLE_TONE authentic
FLASHMEM static uint8_t effectiveHarmonicScale(uint8_t scaleId) {
  uint8_t s = scaleId % MUSIC_NUM_SCALES;
  if (s == SCALE_CHROMATIC || s == SCALE_MAJ_PENT) return SCALE_MAJOR;
  if (s == SCALE_MIN_PENT || s == SCALE_BLUES || s == SCALE_HIRAJOSHI) return SCALE_NAT_MINOR;
  return s;
}

FLASHMEM static int computeCentroidX10(const uint8_t *notes, int count) {
  if (count <= 0) return 600;
  int sum = 0;
  for (int i = 0; i < count; i++) sum += (int)notes[i] * 10;
  return sum / count;
}

FLASHMEM static inline bool isPerfectFifthMod12(int posDiff) {
  return posDiff == 7 || posDiff == 19 || posDiff == 31;
}

FLASHMEM static inline bool isOctaveMod12(int posDiff) {
  return posDiff == 12 || posDiff == 24 || posDiff == 36;
}

FLASHMEM static int countParallelFifthsOctaves(const uint8_t *prevNotes, int prevCnt, uint8_t prevRootPc,
                                               const uint8_t *candNotes, int candCnt, uint8_t candRootPc) {
  int pen = 0;
  const int n = min(prevCnt, candCnt);
  for (int i = 0; i < n; i++) {
    const int di = (int)candNotes[i] - (int)prevNotes[i];
    if (di == 0) continue;
    for (int j = i + 1; j < n; j++) {
      const int dj = (int)candNotes[j] - (int)prevNotes[j];
      if (dj == 0 || ((di > 0) != (dj > 0))) continue;
      const int ivP = (int)prevNotes[j] - (int)prevNotes[i];
      const int ivC = (int)candNotes[j] - (int)candNotes[i];
      if ((isPerfectFifthMod12(ivP) && isPerfectFifthMod12(ivC)) ||
          (isOctaveMod12(ivP) && isOctaveMod12(ivC))) {
        pen++;
      }
    }
  }
  if (prevRootPc != candRootPc && n > 0) {
    if ((prevNotes[0] % 12) == prevRootPc && (candNotes[0] % 12) == candRootPc &&
        candNotes[0] != prevNotes[0]) {
      pen++;
    }
  }
  return pen;
}

FLASHMEM static void voiceLeadGroup(uint8_t *notes, int &count, uint8_t chordRootMidi, uint8_t rootPc,
                                    VoiceLeadState &st, bool allowInversions,
                                    bool spreadOpenTriad, int targetBiasX10) {
  if (count <= 1) return;

  uint8_t base[MUSIC_MAX_CHORD_NOTES];
  int baseCnt = count;
  memcpy(base, notes, (size_t)count);
  if (spreadOpenTriad && count == 3) {
    // Recover close triad [R, 3, 5] from open [R, 5, 3+12] so every inversion stays open-voiced
    base[2] = (uint8_t)max(0, (int)notes[2] - 12);
    sortAndDedupNotes(base, baseCnt);
  } else if (spreadOpenTriad && count == 4) {
    // Recover close 7th [R, 3, 5, 7] from open spread-7th [R, 5, 3+12, 7+12]
    base[2] = (uint8_t)max(0, (int)notes[2] - 12);
    base[3] = (uint8_t)max(0, (int)notes[3] - 12);
    sortAndDedupNotes(base, baseCnt);
  }

  if (st.homeCenterX10 <= 0 || st.prevCount == 0) {
    int cX10 = computeCentroidX10(notes, count);
    st.homeCenterX10 = (int16_t)max(120, cX10 - targetBiasX10);
    st.homeRootMidi = (uint8_t)constrain((int)chordRootMidi - (targetBiasX10 / 10), 12, 108);
    st.prevRootPc = rootPc;
    st.prevCount = (uint8_t)min(count, MUSIC_MAX_CHORD_NOTES);
    for (int i = 0; i < (int)st.prevCount; i++) {
      st.prevNotes[i] = (uint8_t)constrain((int)notes[i] - (targetBiasX10 / 10), 12, 108);
    }
    return;
  }

  const int prevCnt = (int)st.prevCount;
  const int prevCx10 = computeCentroidX10(st.prevNotes, prevCnt);
  const int effHomeCx10 = (int)st.homeCenterX10 + targetBiasX10;
  const int effPrevCx10 = prevCx10 + targetBiasX10;

  uint8_t bestNotes[MUSIC_MAX_CHORD_NOTES];
  int bestCnt = count;
  memcpy(bestNotes, notes, (size_t)count);
  int bestCost = 0x3FFFFFFF;
  const int maxInv = allowInversions ? baseCnt : 1;

  for (int oct = -2; oct <= 2; oct++) {
    for (int inv = 0; inv < maxInv; inv++) {
      uint8_t cand[MUSIC_MAX_CHORD_NOTES];
      int cCnt = baseCnt;
      bool valid = true;
      for (int i = 0; i < baseCnt; i++) {
        int shifted = (int)base[i] + oct * 12 + ((i < inv) ? 12 : 0);
        if (shifted < 0 || shifted > 127) {
          valid = false;
          break;
        }
        cand[i] = (uint8_t)shifted;
      }
      if (!valid) continue;
      sortAndDedupNotes(cand, cCnt);
      if (spreadOpenTriad && cCnt == 3) {
        int liftedMid = (int)cand[1] + 12;
        if (liftedMid > 108) continue;
        uint8_t top2 = cand[2];
        cand[1] = top2;
        cand[2] = (uint8_t)liftedMid;
      } else if (spreadOpenTriad && cCnt == 4) {
        int lift1 = (int)cand[1] + 12;
        int lift3 = (int)cand[3] + 12;
        if (lift1 > 108 || lift3 > 108) continue;
        uint8_t c0 = cand[0];
        uint8_t c2 = cand[2];
        cand[0] = c0;
        cand[1] = c2;
        cand[2] = (uint8_t)lift1;
        cand[3] = (uint8_t)lift3;
        sortAndDedupNotes(cand, cCnt);
      }
      if (cCnt <= 0 || cand[0] < 12 || cand[cCnt - 1] > 108) continue;

      const int cX10 = computeCentroidX10(cand, cCnt);
      int motionX10 = 0;
      if (cCnt == prevCnt && targetBiasX10 == 0) {
        int sumDiff = 0;
        for (int i = 0; i < cCnt; i++) {
          sumDiff += abs((int)cand[i] - (int)st.prevNotes[i]);
        }
        motionX10 = (sumDiff * 10) / cCnt;
      } else {
        motionX10 = abs(cX10 - effPrevCx10);
      }

      const int homeDistX10 = abs(cX10 - effHomeCx10);
      int parPenX10 = 0;
      if (allowInversions && targetBiasX10 == 0) {
        parPenX10 = countParallelFifthsOctaves(st.prevNotes, prevCnt, st.prevRootPc,
                                               cand, cCnt, rootPc) * 12;
      }

      const int cost = motionX10 + (homeDistX10 * 35) / 100 + parPenX10;
      if (cost < bestCost) {
        bestCost = cost;
        bestCnt = cCnt;
        memcpy(bestNotes, cand, (size_t)cCnt);
      }
    }
  }

  count = bestCnt;
  memcpy(notes, bestNotes, (size_t)bestCnt);
  if (targetBiasX10 == 0) {
    st.prevRootPc = rootPc;
    st.prevCount = (uint8_t)min(bestCnt, MUSIC_MAX_CHORD_NOTES);
    memcpy(st.prevNotes, bestNotes, (size_t)st.prevCount);
  }
}

FLASHMEM static void voiceLeadDegreeChord(uint8_t *notes, int &count, uint8_t chordRootMidi,
                                          uint8_t rootPc, uint8_t effFlavor, int degSlot,
                                          VoiceLeadState &st) {
  if (count <= 1) return;
  const int biasX10 = (degSlot >= 7) ? 120 : 0;
  const bool allowInv = (effFlavor != CHORD_FLAVOR_POWER && effFlavor != CHORD_FLAVOR_PWR_OCT);
  const bool isSpreadOpen = (effFlavor == CHORD_FLAVOR_OPEN && (count == 3 || count == 4));

  if (!isSpreadOpen && allowInv && count >= 4 && ((int)notes[count - 1] - (int)notes[0]) > 12) {
    // Extended multi-octave chord (9TH / TRUE 9 / 11TH): keep root anchored below while
    // voice-leading the close 4-note upper structure [3, 5, 7, 9] without cluster folding
    const int lowCnt = (count >= 6) ? 2 : 1;
    uint8_t upper[MUSIC_MAX_CHORD_NOTES];
    int upperCnt = count - lowCnt;
    for (int i = 0; i < upperCnt; i++) {
      upper[i] = notes[lowCnt + i];
    }

    if (st.homeCenterX10 <= 0 || st.prevCount == 0) {
      int uCx10 = computeCentroidX10(upper, upperCnt);
      st.homeCenterX10 = (int16_t)max(120, uCx10 - biasX10);
      st.homeRootMidi = (uint8_t)constrain((int)notes[0] - (biasX10 / 10), 12, 108);
      st.prevRootPc = rootPc;
      st.prevCount = (uint8_t)min(upperCnt, MUSIC_MAX_CHORD_NOTES);
      for (int i = 0; i < (int)st.prevCount; i++) {
        st.prevNotes[i] = (uint8_t)constrain((int)upper[i] - (biasX10 / 10), 12, 108);
      }
      return;
    }

    voiceLeadGroup(upper, upperCnt, chordRootMidi, rootPc, st, true, false, biasX10);

    const int rootAnchor = ((st.homeRootMidi >= 12) ? (int)st.homeRootMidi : (int)notes[0]) + (biasX10 / 10);
    const int thirdSemi = (lowCnt >= 2) ? ((int)notes[1] - (int)notes[0]) : 0;
    const int maxLowTop = (int)upper[0] - ((lowCnt >= 2) ? 2 : 3);
    int bestRoot = (int)notes[0];
    int bestRootDist = 0x3FFFFFFF;
    for (int rOct = -2; rOct <= 1; rOct++) {
      int candR = (int)notes[0] + rOct * 12;
      if (candR < 12 || (candR + thirdSemi) > maxLowTop) continue;
      int d = abs(candR - rootAnchor);
      if (d < bestRootDist) {
        bestRootDist = d;
        bestRoot = candR;
      }
    }
    if (bestRootDist == 0x3FFFFFFF) {
      bestRoot = (int)notes[0];
      while ((bestRoot + thirdSemi) > maxLowTop && (bestRoot - 12) >= 12) {
        bestRoot -= 12;
      }
    }

    int outCnt = 0;
    notes[outCnt++] = (uint8_t)constrain(bestRoot, 12, 108);
    if (lowCnt >= 2 && outCnt < MUSIC_MAX_CHORD_NOTES) {
      notes[outCnt++] = (uint8_t)constrain(bestRoot + thirdSemi, 12, 108);
    }
    for (int i = 0; i < upperCnt && outCnt < MUSIC_MAX_CHORD_NOTES; i++) {
      notes[outCnt++] = upper[i];
    }
    sortAndDedupNotes(notes, outCnt);
    count = outCnt;
    return;
  }

  voiceLeadGroup(notes, count, chordRootMidi, rootPc, st, allowInv, isSpreadOpen, biasX10);
}

FLASHMEM static int buildDiatonicVoicedNotes(int deg, int oct, uint8_t root, uint8_t hScale,
                                             uint8_t effFlavor, bool addUpperExt, uint8_t *tmp) {
  int cnt = 0;
  const bool isWhole = (hScale == SCALE_WHOLE_TONE);
  uint8_t chordRootMidi = musicScaleDegreeNote(deg, oct, root, hScale);
  uint8_t n2  = musicScaleDegreeNote(deg + 1, oct, root, hScale);
  uint8_t n3  = musicScaleDegreeNote(deg + 2, oct, root, hScale);
  uint8_t n4  = musicScaleDegreeNote(deg + 3, oct, root, hScale);
  uint8_t n5  = musicScaleDegreeNote(deg + 4, oct, root, hScale);
  uint8_t n7  = musicScaleDegreeNote(deg + (isWhole ? 5 : 6), oct, root, hScale);
  uint8_t n9  = musicScaleDegreeNote(deg + (isWhole ? 7 : 8), oct, root, hScale);
  uint8_t n11 = musicScaleDegreeNote(deg + (isWhole ? 9 : 10), oct, root, hScale);

  switch (effFlavor % CHORD_FLAVOR_COUNT) {
    case CHORD_FLAVOR_POWER:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n5;
      if (addUpperExt) tmp[cnt++] = n9;
      break;
    case CHORD_FLAVOR_PWR_OCT:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n5;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 12);
      if (addUpperExt) tmp[cnt++] = n9;
      break;
    case CHORD_FLAVOR_SUS2:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n2;
      tmp[cnt++] = n5;
      if (addUpperExt) tmp[cnt++] = n7;
      break;
    case CHORD_FLAVOR_TRUE_SUS2:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 2);
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 7);
      if (addUpperExt) tmp[cnt++] = n7;
      break;
    case CHORD_FLAVOR_SUS4:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n4;
      tmp[cnt++] = n5;
      if (addUpperExt) tmp[cnt++] = n7;
      break;
    case CHORD_FLAVOR_TRUE_SUS4:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 5);
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 7);
      if (addUpperExt) tmp[cnt++] = n7;
      break;
    case CHORD_FLAVOR_OPEN:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n5;
      tmp[cnt++] = (uint8_t)min(127, (int)n3 + 12);
      if (addUpperExt) {
        int hi7 = (int)n7 + 12;
        tmp[cnt++] = (uint8_t)((hi7 <= 127) ? hi7 : (int)n7);
      }
      break;
    case CHORD_FLAVOR_7TH:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n3;
      tmp[cnt++] = n5;
      tmp[cnt++] = n7;
      if (addUpperExt) tmp[cnt++] = n9;
      break;
    case CHORD_FLAVOR_9TH:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n3;
      tmp[cnt++] = n5;
      tmp[cnt++] = n7;
      tmp[cnt++] = n9;
      if (addUpperExt) tmp[cnt++] = n11;
      break;
    case CHORD_FLAVOR_TRUE_9TH:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n3;
      tmp[cnt++] = n5;
      tmp[cnt++] = n7;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 14);
      if (addUpperExt) {
        int ext11 = (((int)n3 - (int)chordRootMidi) >= 4) ? 18 : 17;
        tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + ext11);
      }
      break;
    case CHORD_FLAVOR_TRIAD:
    default:
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = n3;
      tmp[cnt++] = n5;
      if (addUpperExt) tmp[cnt++] = n7;
      break;
  }
  return cnt;
}

FLASHMEM static int buildChromaticRootNotes(uint8_t baseNote, uint8_t flavor, bool addUpperExt, uint8_t *outNotes) {
  int cnt = 0;
  auto pushSemi = [&](int semi) FLASHMEM {
    int p = (int)baseNote + semi;
    if (p >= 0 && p <= 127 && cnt < MUSIC_MAX_CHORD_NOTES) {
      outNotes[cnt++] = (uint8_t)p;
    }
  };
  switch (flavor % CHORD_FLAVOR_COUNT) {
    case CHORD_FLAVOR_POWER:
      pushSemi(0); pushSemi(7);
      if (addUpperExt) pushSemi(14);
      break;
    case CHORD_FLAVOR_PWR_OCT:
      pushSemi(0); pushSemi(7); pushSemi(12);
      if (addUpperExt) pushSemi(14);
      break;
    case CHORD_FLAVOR_SUS2:
    case CHORD_FLAVOR_TRUE_SUS2:
      pushSemi(0); pushSemi(2); pushSemi(7);
      if (addUpperExt) pushSemi(10);
      break;
    case CHORD_FLAVOR_SUS4:
    case CHORD_FLAVOR_TRUE_SUS4:
      pushSemi(0); pushSemi(5); pushSemi(7);
      if (addUpperExt) pushSemi(10);
      break;
    case CHORD_FLAVOR_OPEN:
      pushSemi(0); pushSemi(7); pushSemi(16);
      if (addUpperExt) pushSemi(((int)baseNote + 23 <= 127) ? 23 : 11);
      break;
    case CHORD_FLAVOR_7TH:
      pushSemi(0); pushSemi(4); pushSemi(7); pushSemi(11);
      if (addUpperExt) pushSemi(14);
      break;
    case CHORD_FLAVOR_9TH:
    case CHORD_FLAVOR_TRUE_9TH:
      pushSemi(0); pushSemi(4); pushSemi(7); pushSemi(11); pushSemi(14);
      if (addUpperExt) pushSemi(18);
      break;
    case CHORD_FLAVOR_TRIAD:
    default:
      pushSemi(0); pushSemi(4); pushSemi(7);
      if (addUpperExt) pushSemi(11);
      break;
  }
  return cnt;
}

FLASHMEM static uint8_t resolveBorrowed9thNote(uint8_t chordRootMidi, const BorrowedSpec &bs,
                                               uint8_t keyRoot, uint8_t hScale) {
  int nat9 = min(127, (int)chordRootMidi + 14);
  // Borrowed Maj7 chords (bIIMaj7, bVIMaj7, bIIIMaj7, IMaj7): keep clean Maj9 (+14), never snap onto b9 (+13)
  if (bs.i7 == 11) {
    return (uint8_t)nat9;
  }
  if (musicNoteInScale((uint8_t)nat9, keyRoot, hScale)) {
    return (uint8_t)nat9;
  }
  // Dominant borrowed chords (e.g. V7 in minor) may use scale-in b9 (+13) when present in hScale
  if (bs.i3 == 4 && bs.i7 == 10) {
    int flat9 = min(127, (int)chordRootMidi + 13);
    if (musicNoteInScale((uint8_t)flat9, keyRoot, hScale)) {
      return (uint8_t)flat9;
    }
  }
  return (uint8_t)nat9;
}

FLASHMEM void musicBuildDegreeChord(int degree0To7, int baseOctave, uint8_t root, uint8_t scaleId,
                                    uint8_t flavor, bool borrowed, bool addUpperExt,
                                    bool voiceLead, VoiceLeadState *ioVLead, BuiltChord &out,
                                    uint8_t perfInv) {
  memset(&out, 0, sizeof(out));
  int degSlot = constrain(degree0To7, 0, 7);
  int oct = constrain(baseOctave, -1, 8);
  uint8_t effFlavor = flavor % CHORD_FLAVOR_COUNT;
  bool extraUpperExt = addUpperExt;
  if (addUpperExt) {
    if (effFlavor == CHORD_FLAVOR_TRIAD) {
      effFlavor = CHORD_FLAVOR_7TH;
      extraUpperExt = false;
    } else if (effFlavor == CHORD_FLAVOR_7TH) {
      effFlavor = CHORD_FLAVOR_9TH;
      extraUpperExt = false;
    }
  }

  uint8_t tmp[MUSIC_MAX_CHORD_NOTES];
  int cnt = 0;
  uint8_t chordRootMidi = 60;
  uint8_t hScale = effectiveHarmonicScale(scaleId);
  int degLetterOffset = (hScale == SCALE_WHOLE_TONE) ? -1 : (degSlot % 7);

  if (borrowed) {
    const BorrowedSpec bs = resolveBorrowedSpec(scaleId, degSlot);
    degLetterOffset = (int)bs.degLetter;
    snprintf(out.roman, sizeof(out.roman), "%s", bs.roman);
    int rMidi = (oct + 1) * 12 + (int)(root % 12) + (int)bs.rootSemi;
    chordRootMidi = (uint8_t)constrain(rMidi, 12, 108);

    if (effFlavor == CHORD_FLAVOR_POWER || effFlavor == CHORD_FLAVOR_PWR_OCT) {
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i5);
      if (effFlavor == CHORD_FLAVOR_PWR_OCT) {
        tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 12);
      }
      if (extraUpperExt) {
        tmp[cnt++] = resolveBorrowed9thNote(chordRootMidi, bs, root, hScale);
      }
    } else if (effFlavor == CHORD_FLAVOR_SUS4 || effFlavor == CHORD_FLAVOR_TRUE_SUS4) {
      int fifthSemi = (effFlavor == CHORD_FLAVOR_TRUE_SUS4) ? 7 : (int)bs.i5;
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 5);
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + fifthSemi);
      if (extraUpperExt) tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i7);
    } else if (effFlavor == CHORD_FLAVOR_SUS2 || effFlavor == CHORD_FLAVOR_TRUE_SUS2) {
      int fifthSemi = (effFlavor == CHORD_FLAVOR_TRUE_SUS2) ? 7 : (int)bs.i5;
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 2);
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + fifthSemi);
      if (extraUpperExt) tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i7);
    } else if (effFlavor == CHORD_FLAVOR_OPEN) {
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i5);
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i3 + 12);
      if (extraUpperExt) {
        int hi7 = (int)chordRootMidi + (int)bs.i7 + 12;
        tmp[cnt++] = (uint8_t)((hi7 <= 127) ? hi7 : min(127, (int)chordRootMidi + (int)bs.i7));
      }
    } else {
      tmp[cnt++] = chordRootMidi;
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i3);
      tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i5);
      if (effFlavor == CHORD_FLAVOR_7TH || effFlavor == CHORD_FLAVOR_9TH || effFlavor == CHORD_FLAVOR_TRUE_9TH) {
        tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + (int)bs.i7);
      }
      if (effFlavor == CHORD_FLAVOR_TRUE_9TH) {
        tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + 14);
      } else if (effFlavor == CHORD_FLAVOR_9TH) {
        tmp[cnt++] = resolveBorrowed9thNote(chordRootMidi, bs, root, hScale);
      }
      if (extraUpperExt && (effFlavor == CHORD_FLAVOR_9TH || effFlavor == CHORD_FLAVOR_TRUE_9TH)) {
        int ext11 = (bs.i3 >= 4) ? 18 : 17;
        tmp[cnt++] = (uint8_t)min(127, (int)chordRootMidi + ext11);
      }
    }
  } else if (hScale == SCALE_WHOLE_TONE) {
    snprintf(out.roman, sizeof(out.roman), "%s", WHOLE_TONE_ROMAN[degSlot]);
    chordRootMidi = musicScaleDegreeNote(degSlot, oct, root, hScale);
    if (degSlot == 0 || degSlot == 6) degLetterOffset = 0;
    cnt = buildDiatonicVoicedNotes(degSlot, oct, root, hScale, effFlavor, extraUpperExt, tmp);
  } else {
    int d = degSlot;
    int rMid  = (int)musicScaleDegreeNote(d, 4, root, hScale);
    int n3Mid = (int)musicScaleDegreeNote(d + 2, 4, root, hScale);
    int n5Mid = (int)musicScaleDegreeNote(d + 4, 4, root, hScale);
    int thirdSemi = n3Mid - rMid;
    int fifthSemi = n5Mid - rMid;
    const char *baseRom = (thirdSemi == 4) ? DIAT_ROMAN_UPPER_BASE[d % 7] : DIAT_ROMAN_LOWER_BASE[d % 7];
    const char *qualSuf = (fifthSemi == 6 && thirdSemi == 3) ? "o"
                        : (fifthSemi == 8 && thirdSemi == 4) ? "+"
                                                             : "";
    const char *octSuf  = (d >= 7) ? "^" : "";
    snprintf(out.roman, sizeof(out.roman), "%s%s%s", baseRom, qualSuf, octSuf);
    chordRootMidi = musicScaleDegreeNote(d, oct, root, hScale);
    cnt = buildDiatonicVoicedNotes(d, oct, root, hScale, effFlavor, extraUpperExt, tmp);
  }

  sortAndDedupNotes(tmp, cnt);

  out.rootPc = (uint8_t)(chordRootMidi % 12);

  // Format key-relative enharmonic chord symbol before voice-leading inversions reorder pitch classes
  uint8_t tonicLetter = 0;
  int8_t keyFifths = 0;
  resolveKeySignature(root, hScale, tonicLetter, keyFifths);
  const char *spelledRoot = spellPitchForDegree(out.rootPc, degLetterOffset, tonicLetter, keyFifths);
  formatChordLabelWithRoot(spelledRoot, out.rootPc, tmp, cnt, out.label, sizeof(out.label));

  if (voiceLead && ioVLead && cnt > 1) {
    voiceLeadDegreeChord(tmp, cnt, chordRootMidi, out.rootPc, effFlavor, degSlot, *ioVLead);
  } else {
    applyPerfInversionToNotes(tmp, cnt, perfInv);
    if (ioVLead && cnt > 0) {
      const int biasX10 = (degSlot >= 7) ? 120 : 0;
      ioVLead->homeCenterX10 = (int16_t)max(120, computeCentroidX10(tmp, cnt) - biasX10);
      ioVLead->homeRootMidi = (uint8_t)constrain((int)chordRootMidi - (biasX10 / 10), 12, 108);
      ioVLead->prevRootPc = out.rootPc;
      ioVLead->prevCount = (uint8_t)min(cnt, MUSIC_MAX_CHORD_NOTES);
      for (int i = 0; i < (int)ioVLead->prevCount; i++) {
        ioVLead->prevNotes[i] = (uint8_t)constrain((int)tmp[i] - (biasX10 / 10), 12, 108);
      }
    }
  }

  int bass = (int)chordRootMidi - 12;
  while (cnt > 0 && bass >= (int)tmp[0] && bass - 12 >= 12) {
    bass -= 12;
  }
  if (bass < 12) bass = (int)chordRootMidi;
  out.bassNote = (uint8_t)constrain(bass, 0, 127);

  out.count = (uint8_t)min(cnt, MUSIC_MAX_CHORD_NOTES);
  for (int i = 0; i < (int)out.count; i++) {
    out.notes[i] = tmp[i];
  }
}

FLASHMEM int musicBuildStampChord(uint8_t anchorNote, uint8_t root, uint8_t scaleId,
                                  uint8_t shape, uint8_t inversion,
                                  uint8_t outNotes[MUSIC_MAX_CHORD_NOTES],
                                  bool addExt, bool addBass) {
  uint8_t base = anchorNote & 0x7F;
  uint8_t sh = shape % STAMP_SHAPE_COUNT;
  if (sh == STAMP_SINGLE) {
    outNotes[0] = base;
    return 1;
  }

  uint8_t flavor = (uint8_t)((sh - 1) % CHORD_FLAVOR_COUNT);
  int cnt = 0;
  if ((scaleId % MUSIC_NUM_SCALES) == SCALE_CHROMATIC) {
    cnt = buildChromaticRootNotes(base, flavor, addExt, outNotes);
    if (cnt <= 0) {
      outNotes[0] = base;
      cnt = 1;
    } else {
      sortAndDedupNotes(outNotes, cnt);
      applyPerfInversionToNotes(outNotes, cnt, inversion);
    }
  } else {
    uint8_t hScale = effectiveHarmonicScale(scaleId);
    const ScaleDef &sd = SCALE_DEFS[hScale];
    uint8_t snapped = musicSnapNoteToScale(base, root, hScale);
    int rel = ((int)snapped - (int)(root % 12) + 120) % 12;
    int deg = 0;
    for (int i = 0; i < (int)sd.count; i++) {
      if ((int)sd.offsets[i] == rel) {
        deg = i;
        break;
      }
    }
    int num = (int)snapped - (int)(root % 12) - (int)sd.offsets[deg];
    int oct = floorDivInt(num, 12) - 1;
    int offSemi = (int)base - (int)snapped;

    uint8_t raw[MUSIC_MAX_CHORD_NOTES];
    int rawCnt = buildDiatonicVoicedNotes(deg, oct, root, hScale, flavor, addExt, raw);
    for (int i = 0; i < rawCnt && cnt < MUSIC_MAX_CHORD_NOTES; i++) {
      int shifted = (int)raw[i] + offSemi;
      if (shifted >= 0 && shifted <= 127) {
        outNotes[cnt++] = (uint8_t)shifted;
      }
    }
    if (cnt <= 0) {
      outNotes[0] = base;
      cnt = 1;
    } else {
      sortAndDedupNotes(outNotes, cnt);
      applyPerfInversionToNotes(outNotes, cnt, inversion);
    }
  }

  if (addBass && cnt < MUSIC_MAX_CHORD_NOTES) {
    int bass = (int)base - 12;
    while (cnt > 0 && bass >= (int)outNotes[0]) {
      bass -= 12;
    }
    if (bass >= 0) {
      outNotes[cnt++] = (uint8_t)bass;
      sortAndDedupNotes(outNotes, cnt);
    }
  }
  return cnt;
}

}  // namespace looper
