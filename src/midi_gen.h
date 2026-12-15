// midi_gen.h — MIDI Region GENERATE (4 Archetypes), MUTATE, HUMANIZE & QUANTIZE Modals with Live Loop Audition
#pragma once
#include "pages.h"
#include "music_scale.h"

enum class MidiGenKind : uint8_t {
  None     = 0,
  Generate = 1,
  Mutate   = 2,
  Humanize = 3,
  Quantize = 4
};

enum MidiGenArchetype : uint8_t {
  GEN_ARCH_CHORDS  = 0,
  GEN_ARCH_EUCLID  = 1,
  GEN_ARCH_SAMPLER = 2,
  GEN_ARCH_AMBIENT = 3,
  GEN_ARCH_COUNT   = 4
};

bool isMidiGenModalOpen();
MidiGenKind midiGenModalKind();
const char *midiGenHeaderTitle();

void openMidiGenModal(MidiGenKind kind, int track, uint32_t startFrame, uint32_t endFrame);
void cancelMidiGenModal();
void applyMidiGenModal();
void resetMidiGenModal(bool restorePreview = true);
void invalidateMidiGenModalCache();

void midiGenToggleLoopAudition();
void midiGenModalDir(uint8_t dir);
void midiGenModalAdjust(int dx, int dy, int delta);
void midiGenModalEditTap();
void midiGenModalResetParam();

void drawMidiGenModal(bool full);
