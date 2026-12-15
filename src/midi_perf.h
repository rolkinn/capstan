// midi_perf.h — Dual-Mode Live Performance & Chord Overlay (Harmonic Compass + 6-Pad + Strum/Arp/Latch)
#pragma once
#include "pages.h"
#include "music_scale.h"

enum PerfOverlayMode : uint8_t {
  PERF_MODE_COMPASS    = 0,
  PERF_MODE_6PAD_CHORD = 1,
  PERF_MODE_6PAD_NOTE  = 2,
  PERF_MODE_6PAD_SMP   = 3,
  PERF_MODE_TAPE_DUB   = 4,
  PERF_MODE_COUNT      = 5
};

enum PerfArticMode : uint8_t {
  PERF_ARTIC_DIRECT   = 0,
  PERF_ARTIC_STRUM    = 1,
  PERF_ARTIC_ARP_REP  = 2,
  PERF_ARTIC_ARP_ONCE = 3,
  PERF_ARTIC_COUNT    = 4
};

bool isMidiPerfOverlayOpen();
bool isMidiPerfSetupMode();
bool isMidiPerfCompassMode();
bool isMidiPerfBackgroundLatchActive();
const char *midiPerfHeaderTitle();

void openMidiPerfOverlay(Page fromPage);
void closeMidiPerfOverlay(bool silenceLatched = false);
void midiPerfStopAll();
void invalidateMidiPerfOverlayCache();

// Real-time loop() service for Strum cascades and 480-PPQN Synced Arpeggiator
void midiPerfService();

// Input handlers called from input.cpp when isMidiPerfOverlayOpen() == true
void midiPerfHandleKeys(uint8_t pressed, uint8_t released, uint8_t now, uint32_t ms);
void midiPerfPlayLiveAdjust(int dx, int dy);
void midiPerfPlayResetVoiceLead();
void midiPerfOnTransportRewind();
void midiPerfToggleSetupMode();
void midiPerfSetupDir(uint8_t dir);
void midiPerfSetupAdjust(int dx, int dy, int delta);
void midiPerfSetupReset();

// Flicker-free full-body overlay renderer (y = SY(24)..SY(238))
void drawMidiPerfOverlay(bool full);
