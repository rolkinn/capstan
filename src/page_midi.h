// page_midi.h — MIDI Recording Page (8 MIDI Tracks + Transport + Piano Roll Note Editor) UI & Input
#pragma once
#include "pages.h"

const PageOps &pageMidiOps();
void midiSyncCursorFromAudio();
void midiRememberTrackCursor();
void midiRestoreLastTrackCursor();
int midiPreferredTrack();

// MIDI Note Sequence Editor (1.5-Octave Piano Roll + 1/32nd Timeline Grid Overlay)
bool isMidiNoteEditorOpen();
bool isMidiNoteEditorToolBarOpen();
void openMidiNoteEditor(int track);
void closeMidiNoteEditor();
void invalidateMidiNoteEditorCache();
void drawMidiNoteEditorOverlay(bool full);
void midiNoteEditorToggleToolBar();
void midiNoteEditorToolBarDir(uint8_t dir);
void midiNoteEditorToolBarAdjust(int delta);
void midiNoteEditorPlayDir(int dx, int dy);
void midiNoteEditorOptDir(uint8_t dir);
void midiNoteEditorExternalMidi(bool noteOn, uint8_t note, uint8_t vel);
void midiNoteEditorDir(uint8_t dir, bool shiftHeld);
void midiNoteEditorEditPress(bool shiftHeld);
void midiNoteEditorResetPress();
void midiNoteEditorCommitIfPlacing();
void midiNoteEditorSyncToPlayhead();
bool midiNoteEditorHasSelection();
void midiNoteEditorClearSelection();
void midiNoteEditorFlushSelectionForPlay();
void midiNoteEditorMoveSelected(uint8_t dir);
void flushMidiPendingWaveEdit();
void serviceMidiPendingWaveMute(uint8_t currentKeys, bool editUsedAsMod);

// Piano Roll MIDI MSG Transmitter Table Overlay (2xEDIT on top "MIDI MSG" row)
bool isMidiMsgModalOpen();
void openMidiMsgModal(int track, uint32_t cellTick);
void closeMidiMsgModal(bool commit = true);
void drawMidiMsgModal(bool full);
void midiMsgModalDir(uint8_t dir);
void midiMsgModalAdjust(int dx, int dy, int delta);
void midiMsgModalEditPress();
void midiMsgModalSendCurrentRow();
void midiMsgModalResetPress();

// Song Settings MIDI MSG SENDER Preset Manager & Standalone Preset Editor
bool isMidiMsgPresetMode();
bool isSongMidiMsgSenderListOpen();
void openSongMidiMsgSenderModal(const char *focusName = nullptr);
void closeSongMidiMsgSender();
void drawSongMidiMsgSenderModal(bool full);
void songMidiMsgSenderMove(int dx, int dy);
void songMidiMsgSenderEditPress();
void songMidiMsgSenderOptEditPress();
bool songMidiMsgSenderCancelConfirm();
void commitMidiMsgPresetNameKeyboard(const char *enteredName);
void midiMsgPresetExecuteSave();
