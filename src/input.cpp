// input.cpp — Core key scanner, modal keyboard, and PageOps input dispatcher
#include "pages.h"
#include "page_audio.h"
#include "page_midi.h"
#include "page_song_settings.h"
#include "page_system_settings.h"
#include "page_instruments.h"
#include "page_instrument_edit.h"
#include "track_edit.h"
#include "midi_gen.h"
#include "midi_perf.h"
#include "ui_help.h"
#include "inst_sampler.h"
#include "inst_sf2.h"
#include <stdio.h>
#include <string.h>

using namespace m8;
using namespace looper;

static uint8_t prevKeys = 0;
static uint8_t repeatDir = 0;
static uint32_t repeatAt = 0;
static uint32_t lastOptTapMs = 0;
static uint32_t optPressMs = 0;
static bool optSecondTapCandidate = false;
static bool pendingInfoBarBeatToggle = false;
static uint32_t lastShiftTapMs = 0;
static uint32_t lastEditDownUs = 0;
static uint32_t bpmTapUs[4] = {};
static uint8_t bpmTapCount = 0;

static inline void resetBpmTapTempo() {
  bpmTapCount = 0;
}
static bool optUsedAsModifier = false;
static bool editUsedAsModifier = false;
static bool editSawShift = false;
static bool shiftUsedAsModifier = false;
static bool playUsedAsModifier = false;
static bool swallowWakeKeys = false;
static bool swallowModalKeys = false;
static bool midiEditHeld = false;
static bool midiEditUsedAsModifier = false;
static uint8_t midiModifierMask = 0;
static uint8_t midiNavDirHeldMask = 0;
static uint8_t midiNavOptToggleLatch = 0;

static inline uint8_t effectiveKeys() {
  return board.keys() | midiModifierMask;
}

FLASHMEM bool inputOptHeld() {
  return (effectiveKeys() & BTN_OPT) != 0;
}

FLASHMEM bool inputShiftHeld() {
  return (effectiveKeys() & BTN_SHIFT) != 0;
}

FLASHMEM bool inputEditHeld() {
  return ((effectiveKeys() & BTN_EDIT) != 0) || midiEditHeld;
}

FLASHMEM bool inputIsModalKeySwallowed() {
  return swallowModalKeys || swallowWakeKeys;
}

FLASHMEM void inputSwallowModalKeys() {
  swallowModalKeys = true;
}

FLASHMEM void inputClearRepeat() {
  repeatDir = 0;
}

// ============================================================================
// On-Screen Keyboard Helpers (Song & Instrument Naming Modal)
// ============================================================================
PROGMEM static const char KB_CHARS[KB_GRID_ROWS][KB_GRID_COLS] = {
  {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'},
  {'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T'},
  {'U', 'V', 'W', 'X', 'Y', 'Z', '_', '-', '0', '1'},
  {'2', '3', '4', '5', '6', '7', '8', '9', '\b', '\0'}
};

FLASHMEM static void keyboardBackspace() {
  size_t len = strlen(saveKeyboardBuf);
  if (len > 0) {
    saveKeyboardBuf[len - 1] = '\0';
    uiForceRedraw();
  }
}

FLASHMEM static void executeConfirmedSaveKeyboard() {
  const KeyboardTarget tgt = saveKeyboardTarget();
  if (tgt == KeyboardTarget::PlaylistNew || tgt == KeyboardTarget::PlaylistRename) {
    commitPlaylistKeyboard(saveKeyboardBuf, tgt == KeyboardTarget::PlaylistRename);
    swallowModalKeys = true;
    return;
  }
  if (tgt == KeyboardTarget::MidiMapPreset) {
    commitMidiMapPresetKeyboard(saveKeyboardBuf);
    swallowModalKeys = true;
    return;
  }
  if (tgt == KeyboardTarget::MidiMsgPreset) {
    commitMidiMsgPresetNameKeyboard(saveKeyboardBuf);
    closeSaveKeyboard();
    swallowModalKeys = true;
    uiForceRedraw();
    return;
  }
  if (tgt == KeyboardTarget::SamplerRecord) {
    storageCommitPendingSamplerKeyRecord(saveKeyboardBuf);
    closeSaveKeyboard();
    swallowModalKeys = true;
    uiForceRedraw();
    return;
  }
  if (tgt == KeyboardTarget::Instrument) {
    FmPatch &p = fmSynthPatch(instListCursor);
    if (saveKeyboardBuf[0] != '\0') {
      snprintf(p.name, sizeof(p.name), "%s", saveKeyboardBuf);
    }
    saveSessionWhenIdle();
    closeSaveKeyboard();
    swallowModalKeys = true;
    uiForceRedraw();
    return;
  }

  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  bool ok = saveSongAs(saveKeyboardBuf);
  closeSaveKeyboard();
  swallowModalKeys = true;
  syncSongListCursor(true);
  if (ok) {
    char msg[32];
    snprintf(msg, sizeof(msg), "SAVED: %s", currentSongName());
    uiShowToast(msg);
  } else {
    uiShowToast("SAVE FAILED");
  }
  uiForceRedraw();
}

FLASHMEM static void commitSaveKeyboard() {
  const KeyboardTarget tgt = saveKeyboardTarget();
  char existLbl[28] = {};
  bool exists = false;
  if (tgt == KeyboardTarget::PlaylistNew) {
    exists = storagePlaylistNewTargetExists(saveKeyboardBuf, existLbl, sizeof(existLbl));
  } else if (tgt == KeyboardTarget::PlaylistRename) {
    exists = storagePlaylistRenameTargetExists(sysPlaylistSelectedName(), saveKeyboardBuf, existLbl, sizeof(existLbl));
  } else if (tgt == KeyboardTarget::MidiMapPreset) {
    exists = storageMidiMapPresetTargetExists(saveKeyboardBuf, existLbl, sizeof(existLbl));
  } else if (tgt == KeyboardTarget::SamplerRecord) {
    exists = storagePendingSamplerRecTargetExists(saveKeyboardBuf, existLbl, sizeof(existLbl));
  } else if (tgt == KeyboardTarget::Song) {
    exists = storageSongSaveTargetExists(saveKeyboardBuf, existLbl, sizeof(existLbl));
  }
  if (exists) {
    openOverwriteConfirmModal(OverwriteSource::SaveKeyboard, existLbl);
    swallowModalKeys = true;
    return;
  }
  executeConfirmedSaveKeyboard();
}

FLASHMEM static void handleOverwriteConfirmAccept() {
  if (!isOverwriteConfirmModalOpen()) return;
  if (overwriteConfirmModalCursor() != 0) {
    closeOverwriteConfirmModal();
    swallowModalKeys = true;
    return;
  }
  const OverwriteSource src = overwriteConfirmModalSource();
  closeOverwriteConfirmModal();
  if (src == OverwriteSource::SaveKeyboard) {
    executeConfirmedSaveKeyboard();
  } else if (src == OverwriteSource::MidiMsgPreset) {
    midiMsgPresetExecuteSave();
  } else {
    instSaveToModalExecuteSave();
  }
  swallowModalKeys = true;
}

FLASHMEM static void handleKeyboardDir(uint8_t dir) {
  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  int dy = ((dir & BTN_DOWN) ? 1 : 0) - ((dir & BTN_UP) ? 1 : 0);

  if (dy != 0) {
    if (saveKeyboardRow == KB_BTN_ROW && dy < 0) {
      saveKeyboardRow = KB_GRID_ROWS - 1;
      saveKeyboardCol = (saveKeyboardCol == 0) ? 2 : 7;
    } else if (saveKeyboardRow == KB_GRID_ROWS - 1 && dy > 0) {
      saveKeyboardRow = KB_BTN_ROW;
      saveKeyboardCol = (saveKeyboardCol < 5) ? 0 : 1;
    } else {
      saveKeyboardRow = constrain(saveKeyboardRow + dy, 0, KB_BTN_ROW);
    }
  }
  if (dx != 0) {
    if (saveKeyboardRow == KB_BTN_ROW) {
      saveKeyboardCol = constrain(saveKeyboardCol + dx, 0, 1);
    } else {
      saveKeyboardCol = (saveKeyboardCol + dx + KB_GRID_COLS) % KB_GRID_COLS;
    }
  }
  uiForceRedraw();
}

FLASHMEM static void handleKeyboardEditPress() {
  if (saveKeyboardRow == KB_BTN_ROW) {
    if (saveKeyboardCol == 0) {
      commitSaveKeyboard();
    } else {
      bool isSong = (saveKeyboardTarget() == KeyboardTarget::Song);
      closeSaveKeyboard();
      swallowModalKeys = true;
      if (isSong) {
        uiShowToast("SAVE CANCELLED");
      }
    }
    return;
  }

  if (saveKeyboardRow == 3 && saveKeyboardCol == 8) {
    keyboardBackspace();
    return;
  }
  if (saveKeyboardRow == 3 && saveKeyboardCol == 9) {
    saveKeyboardBuf[0] = '\0';
    uiForceRedraw();
    return;
  }

  char ch = KB_CHARS[saveKeyboardRow][saveKeyboardCol];
  size_t len = strlen(saveKeyboardBuf);
  if (ch != '\0' && len < (size_t)saveKeyboardMaxLen()) {
    saveKeyboardBuf[len] = ch;
    saveKeyboardBuf[len + 1] = '\0';
    uiForceRedraw();
  }
}

// ============================================================================
// Shared Information Bar & Transport Row Actions (Audio, MIDI & Master Pages)
// ============================================================================
FLASHMEM static int64_t timeGranularityDeltaMs(int fld, int dx, int dy) {
  if (dx != 0) {
    if (fld == 0) return (int64_t)dx * 60000LL; // +/- 1 minute
    if (fld == 1) return (int64_t)dx * 1000LL;  // +/- 1 second
    return (int64_t)dx * 1LL;                   // +/- 1 millisecond
  }
  if (dy != 0) {
    if (fld == 0) return (int64_t)dy * 2LL * 60000LL; // +/- 2 minutes
    if (fld == 1) return (int64_t)dy * 5LL * 1000LL;  // +/- 5 seconds
    return (int64_t)dy * 100LL;                       // +/- 0.100 seconds (100 ms)
  }
  return 0;
}

FLASHMEM void handleHeaderCellOptAdjust(int cell, int dx, int dy) {
  int c = constrain(cell, 0, HEADER_CELL_COUNT - 1);
  if (c <= HDR_CELL_MS) {
    int64_t deltaMs = timeGranularityDeltaMs(c, dx, dy);
    if (deltaMs != 0) {
      appStepTapeMs((int32_t)deltaMs);
    }
  } else {
    int step = (dx != 0) ? dx : dy;
    if (step != 0) {
      const int32_t sub32Mult[5] = {
        songTimeSigSub32PerBar(),
        songTimeSigSub32PerPulse(),
        4, 2, 1
      }; // Bar, Beat(Pulse), 8th, 16th, 32nd
      appStepTapeBy32nds((int32_t)step * sub32Mult[c - HDR_CELL_BAR]);
    }
  }
  trackEditOnPlayheadAdjusted();
  uiForceRedraw();
}

static bool headerSnapNextOut = false;

FLASHMEM void handleHeaderCellEditPress(bool shiftHeld) {
  if (trackEditPhase() == TrackEditPhase::PickPastePos) {
    if (!shiftHeld) {
      trackEditOpenPasteMenu();
    }
    return;
  }
  if (trackEditPhase() == TrackEditPhase::SelectRegion) {
    if (shiftHeld) {
      trackEditMatchPunchWindow();
    }
    return;
  }
  if (!shiftHeld) return;
  const SongSettings &ps = songSettings();
  bool goOut = headerSnapNextOut;
  if (transport.mode == TransportMode::Stopped) {
    goOut = (transport.tapeFrame == ps.punchInFrame);
  }
  if (goOut) {
    appSeekTape(ps.punchOutFrame);
    headerSnapNextOut = false;
    uiShowToast("SEEK TO PUNCH-OUT");
  } else {
    appSeekTape(ps.punchInFrame);
    headerSnapNextOut = true;
    uiShowToast("SEEK TO PUNCH-IN");
  }
  uiForceRedraw();
}

FLASHMEM void handleHeaderCellReset(int cell) {
  int c = constrain(cell, 0, HEADER_CELL_COUNT - 1);
  if (c <= HDR_CELL_MS) {
    uint32_t tf = transport.tapeFrame;
    uint32_t totalMs = (uint32_t)(((uint64_t)tf * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
    uint32_t totalSec = totalMs / 1000;
    uint32_t ms = totalMs % 1000;
    uint32_t mm = totalSec / 60;
    uint32_t ss = totalSec % 60;

    if (c == HDR_CELL_MIN) mm = 0;
    else if (c == HDR_CELL_SEC) ss = 0;
    else ms = 0;

    uint64_t nextMs = ((uint64_t)mm * 60ULL + (uint64_t)ss) * 1000ULL + (uint64_t)ms;
    uint64_t maxMs = (uint64_t)MAX_TAPE_SECONDS * 1000ULL;
    if (nextMs > maxMs) nextMs = maxMs;
    uint32_t nextFrame = (uint32_t)((nextMs * SAMPLE_RATE_HZ + 500ULL) / 1000ULL);
    if (nextFrame > MAX_REC_FRAMES) nextFrame = MAX_REC_FRAMES;
    appSeekTape(nextFrame);
  } else {
    double totalBeats = framesToBeats(transport.tapeFrame, bpm);
    int64_t curIdx32 = max((int64_t)0, (int64_t)(totalBeats * 8.0 + 1e-6));
    const int64_t sub32Bar = max((int64_t)1, (int64_t)songTimeSigSub32PerBar());
    const int64_t sub32Pulse = max((int64_t)1, (int64_t)songTimeSigSub32PerPulse());
    int64_t nextIdx32 = 0;
    switch (c) {
      case HDR_CELL_BAR:  nextIdx32 = 0; break;
      case HDR_CELL_BEAT: nextIdx32 = (curIdx32 / sub32Bar) * sub32Bar; break;
      case HDR_CELL_8TH:  nextIdx32 = (curIdx32 / sub32Pulse) * sub32Pulse; break;
      case HDR_CELL_16TH: nextIdx32 = (curIdx32 / 4) * 4; break;
      case HDR_CELL_32ND: nextIdx32 = (curIdx32 / 2) * 2; break;
    }
    appSeekTapeTo32nd(nextIdx32);
  }
  trackEditOnPlayheadAdjusted();
  uiForceRedraw();
}

FLASHMEM void applyPunchInWithAutoOut(SongSettings &ps, uint32_t nextInFrame, bool barBeatMode) {
  uint32_t clampedIn = min(nextInFrame, (uint32_t)MAX_REC_FRAMES - 1u);
  ps.punchInFrame = clampedIn;
  if (ps.punchOutFrame <= ps.punchInFrame) {
    if (barBeatMode) {
      int64_t inIdx32 = max((int64_t)0, (int64_t)(framesToBeats(ps.punchInFrame, bpm) * 8.0 + 1e-6));
      ps.punchOutFrame = max(ps.punchInFrame + 1u, frameForBar32ndIndex(inIdx32 + songTimeSigSub32PerBar()));
    } else {
      uint32_t oneBarFrames = songOneBarFrames(bpm);
      ps.punchOutFrame = max(ps.punchInFrame + 1u,
                             min((uint32_t)MAX_REC_FRAMES, ps.punchInFrame + oneBarFrames));
    }
  }
}

FLASHMEM void applyPunchOutWithAutoIn(SongSettings &ps, uint32_t nextOutFrame, bool barBeatMode) {
  uint32_t clampedOut = constrain(nextOutFrame, 1u, (uint32_t)MAX_REC_FRAMES);
  ps.punchOutFrame = clampedOut;
  if (ps.punchOutFrame <= ps.punchInFrame) {
    if (barBeatMode) {
      int64_t outIdx32 = max((int64_t)1, (int64_t)(framesToBeats(ps.punchOutFrame, bpm) * 8.0 + 1e-6));
      int64_t nextIn32 = max((int64_t)0, outIdx32 - (int64_t)songTimeSigSub32PerBar());
      ps.punchInFrame = min(ps.punchOutFrame - 1u, frameForBar32ndIndex(nextIn32));
    } else {
      uint32_t oneBarFrames = songOneBarFrames(bpm);
      uint32_t sub = (ps.punchOutFrame > oneBarFrames) ? (ps.punchOutFrame - oneBarFrames) : 0u;
      ps.punchInFrame = min(ps.punchOutFrame - 1u, sub);
    }
  }
}

FLASHMEM void handleInfoCellOptAdjust(int cell, int dx, int dy, int delta) {
  resetBpmTapTempo();
  SongSettings &ps = songSettings();
  if (isInfoPunchWindowVisible()) {
    if (isPunchBarBeatMode()) {
      int c = constrain(cell, 0, PUNCH_INFO_BAR_CELL_COUNT - 1);
      int b = c / 5;
      int fld = c % 5;
      int step = (dx != 0) ? dx : dy;
      if (step != 0) {
        const int32_t sub32Mult[5] = {
          songTimeSigSub32PerBar(),
          songTimeSigSub32PerPulse(),
          4, 2, 1
        }; // Bar, Beat(Pulse), 8th, 16th, 32nd
        int64_t delta32 = (int64_t)step * sub32Mult[fld];
        int64_t maxIdx32 = max((int64_t)1, (int64_t)(framesToBeats(MAX_REC_FRAMES, bpm) * 8.0 + 1e-6));
        if (b == 0) {
          int64_t inIdx32 = max((int64_t)0, (int64_t)(framesToBeats(ps.punchInFrame, bpm) * 8.0 + 1e-6));
          int64_t nextIn32 = constrain(inIdx32 + delta32, 0LL, max(0LL, maxIdx32 - 1LL));
          applyPunchInWithAutoOut(ps, frameForBar32ndIndex(nextIn32), true);
        } else {
          int64_t outIdx32 = max((int64_t)1, (int64_t)(framesToBeats(ps.punchOutFrame, bpm) * 8.0 + 1e-6));
          int64_t nextOut32 = constrain(outIdx32 + delta32, 1LL, maxIdx32);
          applyPunchOutWithAutoIn(ps, frameForBar32ndIndex(nextOut32), true);
        }
        storageSyncLoopState();
        saveSessionWhenIdle();
      }
      uiForceRedraw();
      return;
    }

    int c = constrain(cell, 0, PUNCH_INFO_TIME_CELL_COUNT - 1);
    int fld = c % 3;
    int64_t deltaMs = timeGranularityDeltaMs(fld, dx, dy);
    if (deltaMs != 0) {
      int64_t maxMs = (int64_t)MAX_TAPE_SECONDS * 1000LL;
      if (c < 3) {
        int64_t inMs = (int64_t)(((uint64_t)ps.punchInFrame * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
        int64_t nextInMs = constrain(inMs + deltaMs, 0LL, maxMs - 1LL);
        uint32_t f = (uint32_t)min((uint64_t)MAX_REC_FRAMES - 1ULL, ((uint64_t)nextInMs * SAMPLE_RATE_HZ + 500) / 1000);
        applyPunchInWithAutoOut(ps, f, false);
      } else {
        int64_t outMs = (int64_t)(((uint64_t)ps.punchOutFrame * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
        int64_t nextOutMs = constrain(outMs + deltaMs, 1LL, maxMs);
        uint32_t f = (uint32_t)min((uint64_t)MAX_REC_FRAMES, ((uint64_t)nextOutMs * SAMPLE_RATE_HZ + 500) / 1000);
        applyPunchOutWithAutoIn(ps, max(1u, f), false);
      }
      storageSyncLoopState();
      saveSessionWhenIdle();
    }
    uiForceRedraw();
    return;
  }

  switch (cell) {
    case INFO_CELL_BPM: {
      float step = (dx != 0) ? (dx * 0.1f) : (dy * 1.0f);
      setTempo(ps.bpm + step);
      break;
    }
    case INFO_CELL_SLOT1: {
      int m = ((int)ps.metroMode + delta + 3) % 3;
      ps.metroMode = (MetroMode)m;
      updateMetronomeState();
      saveSessionWhenIdle();
      break;
    }
    case INFO_CELL_SLOT2: {
      int next = (int)ps.countInBeats + delta * 4;
      ps.countInBeats = (uint8_t)constrain(next, 0, 16);
      saveSessionWhenIdle();
      break;
    }
  }
  uiForceRedraw();
}

FLASHMEM static void handleBpmCellTapTempo() {
  constexpr uint32_t TAP_MIN_INTERVAL_US = 100000u;  // 100 ms switch-bounce floor
  constexpr uint32_t TAP_RESET_GAP_US    = 2000000u; // 2.0 s timeout (< 30 BPM) starts a fresh tap sequence
  uint32_t tapUs = (lastEditDownUs != 0) ? lastEditDownUs : micros();
  lastEditDownUs = 0;

  if (bpmTapCount == 0) {
    bpmTapUs[0] = tapUs;
    bpmTapCount = 1;
    return;
  }

  uint32_t dtUs = tapUs - bpmTapUs[bpmTapCount - 1];
  if (dtUs < TAP_MIN_INTERVAL_US) {
    return;
  }
  if (dtUs > TAP_RESET_GAP_US) {
    bpmTapUs[0] = tapUs;
    bpmTapCount = 1;
    return;
  }

  if (bpmTapCount < 4) {
    bpmTapUs[bpmTapCount++] = tapUs;
  } else {
    bpmTapUs[0] = bpmTapUs[1];
    bpmTapUs[1] = bpmTapUs[2];
    bpmTapUs[2] = bpmTapUs[3];
    bpmTapUs[3] = tapUs;
  }

  if (bpmTapCount >= 4) {
    uint32_t spanUs = bpmTapUs[3] - bpmTapUs[0];
    if (spanUs > 0) {
      setTempo(180000000.0f / (float)spanUs);
      uiForceRedraw();
    }
  }
}

FLASHMEM void handleInfoCellEditPress(int cell, bool shiftHeld) {
  if (!isInfoPunchWindowVisible()) {
    if (!shiftHeld && cell == INFO_CELL_BPM) {
      handleBpmCellTapTempo();
    } else {
      resetBpmTapTempo();
    }
    return;
  }
  resetBpmTapTempo();
  if (!shiftHeld) {
    return;
  }

  SongSettings &ps = songSettings();
  bool barBeatMode = isPunchBarBeatMode();
  int cellsPerBox = barBeatMode ? 5 : 3;
  if (cell < cellsPerBox) {
    applyPunchInWithAutoOut(ps, transport.tapeFrame, barBeatMode);
    storageSyncLoopState();
    saveSessionWhenIdle();
    uiShowToast("PUNCH-IN SET TO PLAYHEAD");
  } else {
    if (transport.tapeFrame > 0) {
      applyPunchOutWithAutoIn(ps, transport.tapeFrame, barBeatMode);
      storageSyncLoopState();
      saveSessionWhenIdle();
      uiShowToast("PUNCH-OUT SET TO PLAYHEAD");
    } else {
      uiShowToast("MUST BE AFTER ZERO");
    }
  }
  uiForceRedraw();
}

FLASHMEM void handleInfoCellReset(int cell) {
  resetBpmTapTempo();
  SongSettings &ps = songSettings();
  if (isInfoPunchWindowVisible()) {
    uint32_t oneBarFrames = songOneBarFrames(bpm);
    uint32_t defaultOutFrame = max(ps.punchInFrame + 1u,
                                   min((uint32_t)MAX_REC_FRAMES, ps.punchInFrame + oneBarFrames));

    if (isPunchBarBeatMode()) {
      int c = constrain(cell, 0, PUNCH_INFO_BAR_CELL_COUNT - 1);
      int b = c / 5;
      int fld = c % 5;
      uint32_t targetFrame = (b == 0) ? ps.punchInFrame : ps.punchOutFrame;
      int64_t curIdx32 = max((int64_t)0, (int64_t)(framesToBeats(targetFrame, bpm) * 8.0 + 1e-6));
      const int64_t sub32Bar = max((int64_t)1, (int64_t)songTimeSigSub32PerBar());
      const int64_t sub32Pulse = max((int64_t)1, (int64_t)songTimeSigSub32PerPulse());
      int64_t nextIdx32 = 0;
      switch (fld) {
        case 0: nextIdx32 = 0; break;
        case 1: nextIdx32 = (curIdx32 / sub32Bar) * sub32Bar; break;
        case 2: nextIdx32 = (curIdx32 / sub32Pulse) * sub32Pulse; break;
        case 3: nextIdx32 = (curIdx32 / 4) * 4; break;
        case 4: nextIdx32 = (curIdx32 / 2) * 2; break;
      }
      uint32_t nextFrame = frameForBar32ndIndex(nextIdx32);
      if (b == 0) {
        applyPunchInWithAutoOut(ps, nextFrame, true);
      } else {
        if (fld == 0 || nextFrame == 0) {
          ps.punchOutFrame = defaultOutFrame;
        } else {
          applyPunchOutWithAutoIn(ps, nextFrame, true);
        }
      }
    } else {
      int c = constrain(cell, 0, PUNCH_INFO_TIME_CELL_COUNT - 1);
      int b = c / 3;
      int fld = c % 3;
      uint32_t targetFrame = (b == 0) ? ps.punchInFrame : ps.punchOutFrame;
      uint32_t totalMs = (uint32_t)(((uint64_t)targetFrame * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
      uint32_t totalSec = totalMs / 1000;
      uint32_t ms = totalMs % 1000;
      uint32_t mm = totalSec / 60;
      uint32_t ss = totalSec % 60;

      if (fld == 0) mm = 0;
      else if (fld == 1) ss = 0;
      else ms = 0;

      uint64_t nextMs = ((uint64_t)mm * 60ULL + (uint64_t)ss) * 1000ULL + (uint64_t)ms;
      uint64_t maxMs = (uint64_t)MAX_TAPE_SECONDS * 1000ULL;
      if (nextMs > maxMs) nextMs = maxMs;
      uint32_t nextFrame = (uint32_t)((nextMs * SAMPLE_RATE_HZ + 500ULL) / 1000ULL);
      if (nextFrame > MAX_REC_FRAMES) nextFrame = MAX_REC_FRAMES;

      if (b == 0) {
        applyPunchInWithAutoOut(ps, nextFrame, false);
      } else {
        if (nextFrame == 0) {
          ps.punchOutFrame = defaultOutFrame;
        } else {
          applyPunchOutWithAutoIn(ps, nextFrame, false);
        }
      }
    }

    storageSyncLoopState();
    saveSessionWhenIdle();
    uiForceRedraw();
    return;
  }

  switch (cell) {
    case INFO_CELL_BPM:
      setTempo(DEFAULT_BPM);
      break;
    case INFO_CELL_SLOT1:
      ps.metroMode = MetroMode::RecOnly;
      updateMetronomeState();
      break;
    case INFO_CELL_SLOT2:
      ps.countInBeats = 4;
      break;
  }
  saveSessionWhenIdle();
  uiForceRedraw();
}

FLASHMEM static bool isActiveInfoRowSelected() {
  Page pg = currentPage();
  if (pg == Page::Audio) return audioRow == INFO_ROW;
  if (pg == Page::Midi) return midiRow == INFO_ROW;
  if (pg == Page::Master) return masterRow == MASTER_ROW_INFO;
  return false;
}

FLASHMEM static bool isActivePunchInfoCell() {
  return isInfoPunchWindowVisible() && isActiveInfoRowSelected();
}

FLASHMEM static int activeTransportScrubDir() {
  Page pg = currentPage();
  int row = -1, cell = -1;
  if (pg == Page::Audio) {
    row = audioRow;
    cell = audioCell;
  } else if (pg == Page::Midi) {
    row = midiRow;
    cell = midiCell;
  } else if (pg == Page::Master) {
    if (masterRow == MASTER_ROW_TRANSPORT) {
      row = TRANSPORT_ROW;
      cell = masterCell;
    }
  }
  if (row != TRANSPORT_ROW) return 0;
  if (cell == TR_CELL_REW) return -1;
  if (cell == TR_CELL_FF) return 1;
  return 0;
}

static int scrubHoldDir = 0;
static int waveOptScrubDir = 0;
static int optHeaderHighlightCell = -1;
static uint32_t scrubHoldStartMs = 0;
static uint32_t scrubLastTickMs = 0;
static float scrubFracFrames = 0.0f;

FLASHMEM static float timelineScrubHoldSpeed(float holdSec) {
  if (timelineZoom == ZOOM_1_BEAT) {
    return constrain(0.04f + holdSec * 0.16f, 0.04f, 0.5f);
  }
  return constrain(0.5f + holdSec * 1.75f, 0.5f, 4.0f);
}

FLASHMEM static bool canOptScrubTimeline() {
  if (isSysPlaylistPlayLocked() ||
      isHelpOverlayOpen() ||
      isOverwriteConfirmModalOpen() ||
      isSaveKeyboardOpen() ||
      isSamplerKeyModalOpen() ||
      isSamplerBrowserOpen() ||
      isSf2BrowserOpen() ||
      isInstBrowserOpen() ||
      isInstSaveToModalOpen() ||
      isSysPresetsModalOpen() ||
      isSysPlaylistsModalOpen() ||
      isSysMidiMapModalOpen() ||
      isUsbSavePromptModalOpen() ||
      isTypePresetModalOpen() ||
      isClearTrackModalOpen() ||
      isClearTrackModalRevealing() ||
      isMidiClipBrowserOpen() ||
      isMidiGenModalOpen() ||
      isBounceSamplerModalOpen() ||
      isSongTunerOpen() ||
      isSongInputFxOpen() ||
      isSongExportSpeedModalOpen() ||
      isSongMidiMsgSenderListOpen() ||
      trackEditIsModalOpen() ||
      trackEditPhase() == TrackEditPhase::DuplReveal ||
      isMidiMsgModalOpen() ||
      isMidiNoteEditorOpen() ||
      isMidiPerfOverlayOpen()) {
    return false;
  }
  return true;
}

FLASHMEM int inputOptHeaderHighlightCell() {
  if (!inputOptHeld() || !canOptScrubTimeline()) return -1;
  return optHeaderHighlightCell;
}

static int samplerHeldInst = -1;
static int samplerHeldNote = -1;
static uint32_t samplerHeldMinUntilMs = 0;

FLASHMEM static void releaseSamplerEditHold() {
  if (samplerHeldInst >= 0 && samplerHeldNote >= 0) {
    fmSynthNoteOff(samplerHeldInst, (uint8_t)samplerHeldNote);
    samplerHeldInst = -1;
    samplerHeldNote = -1;
    samplerHeldMinUntilMs = 0;
    uiForceRedraw();
  }
}

FLASHMEM void handleTogglePunchWindow() {
  SongSettings &ps = songSettings();
  ps.punchEnabled = !ps.punchEnabled;
  storageSyncLoopState();
  onInfoPunchOrLoopToggled(ps.punchEnabled);
  saveSessionWhenIdle();
  uiShowToast(ps.punchEnabled ? "PUNCH WINDOW ON" : "PUNCH WINDOW OFF");
  uiForceRedraw();
}

FLASHMEM void handleTransportCellAction(int cell, bool shiftHeld) {
  switch (cell) {
    case TR_CELL_REC:
      if (shiftHeld) {
        handleTogglePunchWindow();
      } else {
        toggleLastArmedTrack();
        uiForceRedraw();
      }
      break;
    case TR_CELL_LOOP: {
      if (shiftHeld) break;
      SongSettings &ps = songSettings();
      ps.loopEnabled = !ps.loopEnabled;
      storageSyncLoopState();
      onInfoPunchOrLoopToggled(ps.loopEnabled);
      saveSessionWhenIdle();
      uiShowToast(ps.loopEnabled ? "LOOP ON" : "LOOP OFF");
      uiForceRedraw();
      break;
    }
    case TR_CELL_ZOOM:
      if (!shiftHeld) {
        cycleTimelineZoom();
      }
      break;
    case TR_CELL_RTZ:
      appSeekTape(0);
      trackEditOnPlayheadAdjusted();
      uiForceRedraw();
      break;
    case TR_CELL_REW:
      if (shiftHeld) {
        appSeekTape(songSettings().punchInFrame);
        trackEditOnPlayheadAdjusted();
        uiShowToast("SEEK TO PUNCH-IN");
        uiForceRedraw();
      } else {
        appStepTapeMs(-1);
        trackEditOnPlayheadAdjusted();
      }
      break;
    case TR_CELL_PLAY:
      if (shiftHeld) {
        appCycleVarispeedUiMode();
      } else {
        appToggleTransport();
      }
      break;
    case TR_CELL_FF:
      if (shiftHeld) {
        appSeekTape(songSettings().punchOutFrame);
        trackEditOnPlayheadAdjusted();
        uiShowToast("SEEK TO PUNCH-OUT");
        uiForceRedraw();
      } else {
        appStepTapeMs(1);
        trackEditOnPlayheadAdjusted();
      }
      break;
  }
}

FLASHMEM void handleTransportCellOptAdjust(int cell, int dx, int dy, int delta) {
  if (cell == TR_CELL_REC && delta != 0) {
    toggleLastArmedTrack();
    uiForceRedraw();
  } else if (cell == TR_CELL_ZOOM && delta != 0) {
    int nextZoom = constrain((int)timelineZoom + delta, 0, (int)TIMELINE_ZOOM_COUNT - 1);
    if (nextZoom != (int)timelineZoom) {
      timelineZoom = (uint8_t)nextZoom;
      uiForceRedraw();
    }
  } else if (cell == TR_CELL_PLAY) {
    if (dx != 0) {
      appStepPlaybackSpeed(dx);
      uiForceRedraw();
    } else if (dy > 0) {
      appFlipPlaybackDirection(false);
      uiForceRedraw();
    } else if (dy < 0) {
      appFlipPlaybackDirection(true);
      uiForceRedraw();
    }
  }
}

FLASHMEM void handleTransportCellReset(int cell) {
  if (cell == TR_CELL_REC) {
    for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
      if (tracks[i].armMode != ArmMode::Off) armAudioTrack(i, ArmMode::Off);
    }
    for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
      if (midiTracks[i].armMode != ArmMode::Off) armMidiTrack(i, ArmMode::Off);
    }
    uiForceRedraw();
  } else if (cell == TR_CELL_LOOP) {
    SongSettings &ps = songSettings();
    if (ps.loopEnabled) {
      ps.loopEnabled = false;
      storageSyncLoopState();
      onInfoPunchOrLoopToggled(false);
      saveSessionWhenIdle();
    }
    uiShowToast("LOOP OFF");
    uiForceRedraw();
  } else if (cell == TR_CELL_ZOOM) {
    if (timelineZoom != ZOOM_16_BARS) {
      timelineZoom = ZOOM_16_BARS;
      uiForceRedraw();
    }
  } else if (cell == TR_CELL_PLAY) {
    appResetVarispeedUiState();
    appSetPlaybackSpeedQuarter(DEFAULT_SPEED_QUARTER);
    uiShowToast("SPEED: 1.00X");
    uiForceRedraw();
  }
}

FLASHMEM static uint8_t pollDirectionalRepeat(uint8_t pressed, uint8_t now, uint32_t ms,
                                     uint32_t repeatIntervalMs) {
  constexpr uint8_t DIR_MASK = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;
  uint8_t dirPressed = pressed & DIR_MASK;
  uint8_t dirHeld = now & DIR_MASK;
  uint8_t activeDir = 0;
  if (dirPressed) {
    activeDir = dirPressed;
    repeatDir = dirPressed;
    repeatAt = ms + 220;
  } else if (dirHeld && (dirHeld == repeatDir) && (int32_t)(ms - repeatAt) >= 0) {
    activeDir = repeatDir;
    repeatAt = ms + repeatIntervalMs;
  } else if (!dirHeld) {
    repeatDir = 0;
  }
  return activeDir;
}

FLASHMEM static void confirmSamplerKeyModalOrRecord() {
  if (storageIsSamplerKeyRecordingOpen()) {
    const SamplerRecMode recMode = storageSamplerKeyRecMode();
    if (!storageIsSamplerKeyRecordTriggered()) {
      if (recMode == SamplerRecMode::ManualStartStop) {
        storageTriggerSamplerKeyRecordNow();
        swallowModalKeys = true;
      }
    } else if (recMode == SamplerRecMode::ThreshAutoManualStop ||
               recMode == SamplerRecMode::ManualStartStop) {
      storageFinishSamplerKeyRecordNow();
      swallowModalKeys = true;
    }
  } else {
    samplerKeyModalConfirm();
  }
}

FLASHMEM static void confirmSamplerBrowserSelection() {
  int targetKey = samplerBrowserTargetKey();
  if (samplerBrowserConfirm()) {
    swallowModalKeys = true;
    saveSessionWhenIdle();
    fmSynthAudition(instListCursor, (uint8_t)(SAMPLER_BASE_NOTE + targetKey), 127, 600);
    if (!samplerIsKeyPlaying(instListCursor, targetKey)) {
      uiShowToast("WAV FORMAT ERR");
    }
  }
}

FLASHMEM static void confirmSf2BrowserSelection() {
  Sf2BrowserRowInfo rowInfo{};
  bool hadRow = sf2BrowserRowAt(sf2BrowserCursor(), rowInfo);
  Sf2BrowserMode modeBefore = sf2BrowserMode();
  bool wasFileOrPreset = hadRow && (modeBefore == Sf2BrowserMode::PresetList || !rowInfo.isDir);
  int slot = constrain(sf2BrowserTargetSlot(), 0, NUM_INSTRUMENTS - 1);
  if (sf2BrowserConfirm()) {
    swallowModalKeys = true;
    saveSessionWhenIdle();
    fmEditRow = constrain(fmEditRow, 0, instEditRowCount() - 1);
    syncInstEditScroll();
    fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
    char msg[32];
    if (modeBefore == Sf2BrowserMode::PresetList) {
      snprintf(msg, sizeof(msg), "%03u:%03u %.18s",
               (unsigned)min(sf2CurrentBank(slot), (uint16_t)999u),
               (unsigned)min(sf2CurrentPresetNum(slot), (uint16_t)999u),
               sf2CurrentPresetName(slot));
    } else {
      snprintf(msg, sizeof(msg), "LOADED %.18s", sf2FileDisplayName(slot));
    }
    uiShowToast(msg);
  } else if (wasFileOrPreset) {
    uiShowToast((modeBefore == Sf2BrowserMode::PresetList) ? "PRESET LOAD ERR" : "INVALID .SF2 FILE");
  }
  uiForceRedraw();
}

FLASHMEM static void confirmInstBrowserSelection() {
  int targetSlot = instBrowserTargetSlot();
  const InstBrowserEntry *ent = instBrowserEntryAt(instBrowserCursor());
  bool wasFile = (ent != nullptr && !ent->isDir);
  if (instBrowserConfirm()) {
    swallowModalKeys = true;
    saveSessionWhenIdle();
    instListCursor = constrain(targetSlot, 0, NUM_INSTRUMENTS - 1);
    fmEditRow = constrain(fmEditRow, 0, instEditRowCount() - 1);
    syncInstEditScroll();
    fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
    const FmPatch &p = fmSynthPatch(instListCursor);
    char msg[32];
    snprintf(msg, sizeof(msg), "LOADED %.16s", p.name);
    uiShowToast(msg);
  } else if (wasFile) {
    uiShowToast("INVALID .FMI FILE");
  }
  uiForceRedraw();
}

FLASHMEM static void triggerSysPresetSamplerDelEdit() {
  if (!isSysPresetSamplerDelOpen()) return;
  int row = sysPresetSamplerDelRow();
  if (row == 0 || row == 1) {
    sysPresetSamplerDelToggleCurrentBox();
    return;
  }
  if (sysPresetSamplerDelCol() != 0) {
    closeSysPresetSamplerDelModal();
    swallowModalKeys = (effectiveKeys() != 0);
    return;
  }
  char stemCopy[20];
  snprintf(stemCopy, sizeof(stemCopy), "%s", sysPresetSamplerDelStem());
  int res = sysPresetSamplerDelExecute();
  swallowModalKeys = (effectiveKeys() != 0);
  if (res < 0) {
    uiShowToast("DELETE FAILED");
  } else if (res == 3) {
    uiShowToast("DELETED FMI + SAMPLES");
  } else if (res == 1) {
    char msg[32];
    snprintf(msg, sizeof(msg), "DELETED: %s.fmi", stemCopy);
    uiShowToast(msg);
  } else if (res == 2) {
    uiShowToast("DELETED SAMPLE FOLDER");
  } else {
    uiShowToast("NOTHING SELECTED");
  }
}

FLASHMEM static void triggerSysPresetDelete() {
  int total = instBrowserEntryCount();
  if (total <= 0) {
    cancelSysPresetDeleteConfirm();
    return;
  }
  int idx = constrain(instBrowserCursor(), 0, total - 1);
  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (ent && (InstType)ent->instType == InstType::Sampler) {
    cancelSysPresetDeleteConfirm();
    if (openSysPresetSamplerDelModal(idx)) {
      uiShowToast("", 0);
      swallowModalKeys = (effectiveKeys() != 0);
    }
    return;
  }
  const char *name = (ent && ent->instName[0]) ? ent->instName : "PRESET";
  if (isSysPresetDeleteConfirmActive(idx)) {
    char delName[MAX_SONG_NAME_LEN + 1];
    snprintf(delName, sizeof(delName), "%s", name);
    if (sysPresetDeleteConfirmed()) {
      char msg[32];
      snprintf(msg, sizeof(msg), "DELETED: %s", delName);
      uiShowToast(msg);
    } else {
      uiShowToast("DELETE FAILED");
    }
  } else {
    armSysPresetDeleteConfirm(idx);
    char msg[36];
    snprintf(msg, sizeof(msg), "DEL %s? EDIT AGAIN", name);
    uiShowToast(msg, 3000);
  }
}

FLASHMEM static void triggerSysPresetAction() {
  if (isSysPresetsHeaderSelected()) {
    if (!appStartSysPresetNew()) {
      uiShowToast("CREATE FAILED");
    }
    uiForceRedraw();
    return;
  }
  if (instBrowserEntryCount() <= 0) {
    cancelSysPresetDeleteConfirm();
    return;
  }
  if (sysPresetsActionCol() == SYS_PRESET_ACT_EDIT) {
    cancelSysPresetDeleteConfirm();
    if (!appStartSysPresetEdit()) {
      uiShowToast("LOAD FAILED");
    }
    uiForceRedraw();
    return;
  }
  triggerSysPresetDelete();
}

FLASHMEM static void confirmTypePresetSelection() {
  int slot = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  if (instBrowserEntryCount() > 0) {
    if (typePresetModalConfirm(slot)) {
      if (isPresetEditSessionActive()) {
        setPresetEditFocusName(fmSynthPatch(slot).name);
      } else {
        saveSessionWhenIdle();
      }
      InstType loadedType = (InstType)fmSynthPatch(slot).type;
      fmEditRow = (loadedType == InstType::Sampler) ? SMP_ROW_KEYS
                : (loadedType == InstType::Fm2Op)   ? FM_ROW_OP1_MAIN
                                                    : 1;
      fmEditCol = 0;
      instEditScroll = 0;
      syncInstEditScroll();
      char msg[32];
      snprintf(msg, sizeof(msg), "LOADED: %s", fmSynthPatch(slot).name);
      uiShowToast(msg);
      setPage(Page::InstrumentEdit);
    } else {
      uiShowToast("LOAD FAILED");
    }
  }
  swallowModalKeys = true;
  uiForceRedraw();
}

FLASHMEM static void confirmMidiClipBrowserSelection() {
  const MidiBrowserEntry *ent = midiClipBrowserEntryAt(midiClipBrowserCursor());
  bool wasFile = (ent != nullptr && !ent->isDir);
  bool isAudio = isAudioClipBrowserMode();
  if (midiClipBrowserConfirm(bpm)) {
    trackEditCancel();
    uiShowToast(isAudio ? "LOADED AUDIO CLIP" : "LOADED MIDI CLIP");
  } else if (wasFile) {
    uiShowToast(isAudio ? "INVALID .WAV FILE" : "INVALID .MID FILE");
  }
  swallowModalKeys = true;
  uiForceRedraw();
}

FLASHMEM static void triggerSamplerKeyAuditionHold(uint32_t ms) {
  releaseSamplerEditHold();
  int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  int keyIdx = constrain(fmEditCol, 0, SAMPLER_NUM_KEYS - 1);
  uint8_t note = (uint8_t)(SAMPLER_BASE_NOTE + keyIdx);
  if (samplerHasSample(instIdx, keyIdx)) {
    fmSynthNoteOn(instIdx, note, 127);
    if (samplerIsKeyPlaying(instIdx, keyIdx)) {
      samplerHeldInst = instIdx;
      samplerHeldNote = (int)note;
      samplerHeldMinUntilMs = ms + 160;
    } else {
      uiShowToast("WAV FILE ERR");
    }
  } else {
    uiShowToast("NO SAMPLE (SHIFT+EDIT)");
  }
  uiForceRedraw();
}

// ============================================================================
// Main Key Polling Entry Point
// ============================================================================
struct HelpPreChordSnapshot {
  bool valid;
  uint32_t startMs;
  Page page;
  int headerCell;
  int lastTopAreaRow, lastTopAreaCell;
  int audioRow, audioCell, audioScroll;
  int midiRow, midiCell, midiScroll;
  int masterRow, masterCell;
  int songSetRow, sysSetRow;
  int mainRow, mainCol, songListCursor, songListScroll;
  int instCol, instListCursor, instTypeCursor;
  int fmEditRow, fmEditCol, instEditScroll;
  int saveKeyboardRow, saveKeyboardCol;
};

static HelpPreChordSnapshot helpPreChordSnap = {};
static bool helpWaitChordRelease = false;

FLASHMEM static void saveHelpPreChordSnapshot(uint32_t ms) {
  helpPreChordSnap.valid = true;
  helpPreChordSnap.startMs = ms;
  helpPreChordSnap.page = currentPage();
  helpPreChordSnap.headerCell = headerCell;
  helpPreChordSnap.lastTopAreaRow = lastTopAreaRow;
  helpPreChordSnap.lastTopAreaCell = lastTopAreaCell;
  helpPreChordSnap.audioRow = audioRow;
  helpPreChordSnap.audioCell = audioCell;
  helpPreChordSnap.audioScroll = audioScroll;
  helpPreChordSnap.midiRow = midiRow;
  helpPreChordSnap.midiCell = midiCell;
  helpPreChordSnap.midiScroll = midiScroll;
  helpPreChordSnap.masterRow = masterRow;
  helpPreChordSnap.masterCell = masterCell;
  helpPreChordSnap.songSetRow = songSetRow;
  helpPreChordSnap.sysSetRow = sysSetRow;
  helpPreChordSnap.mainRow = mainRow;
  helpPreChordSnap.mainCol = mainCol;
  helpPreChordSnap.songListCursor = songListCursor;
  helpPreChordSnap.songListScroll = songListScroll;
  helpPreChordSnap.instCol = instCol;
  helpPreChordSnap.instListCursor = instListCursor;
  helpPreChordSnap.instTypeCursor = instTypeCursor;
  helpPreChordSnap.fmEditRow = fmEditRow;
  helpPreChordSnap.fmEditCol = fmEditCol;
  helpPreChordSnap.instEditScroll = instEditScroll;
  helpPreChordSnap.saveKeyboardRow = saveKeyboardRow;
  helpPreChordSnap.saveKeyboardCol = saveKeyboardCol;
}

FLASHMEM static void restoreHelpPreChordSnapshot(uint32_t ms) {
  if (!helpPreChordSnap.valid) return;
  helpPreChordSnap.valid = false;
  if ((uint32_t)(ms - helpPreChordSnap.startMs) > 220u) return;
  if (currentPage() != helpPreChordSnap.page) return;

  headerCell = helpPreChordSnap.headerCell;
  lastTopAreaRow = helpPreChordSnap.lastTopAreaRow;
  lastTopAreaCell = helpPreChordSnap.lastTopAreaCell;
  audioRow = helpPreChordSnap.audioRow;
  audioCell = helpPreChordSnap.audioCell;
  audioScroll = helpPreChordSnap.audioScroll;
  midiRow = helpPreChordSnap.midiRow;
  midiCell = helpPreChordSnap.midiCell;
  midiScroll = helpPreChordSnap.midiScroll;
  masterRow = helpPreChordSnap.masterRow;
  masterCell = helpPreChordSnap.masterCell;
  songSetRow = helpPreChordSnap.songSetRow;
  sysSetRow = helpPreChordSnap.sysSetRow;
  mainRow = helpPreChordSnap.mainRow;
  mainCol = helpPreChordSnap.mainCol;
  songListCursor = helpPreChordSnap.songListCursor;
  songListScroll = helpPreChordSnap.songListScroll;
  instCol = helpPreChordSnap.instCol;
  instListCursor = helpPreChordSnap.instListCursor;
  instTypeCursor = helpPreChordSnap.instTypeCursor;
  fmEditRow = helpPreChordSnap.fmEditRow;
  fmEditCol = helpPreChordSnap.fmEditCol;
  instEditScroll = helpPreChordSnap.instEditScroll;
  saveKeyboardRow = helpPreChordSnap.saveKeyboardRow;
  saveKeyboardCol = helpPreChordSnap.saveKeyboardCol;
  audioRememberTrackCursor();
  midiRememberTrackCursor();
}

FLASHMEM void pollKeys() {
  uint8_t now = effectiveKeys();
  uint8_t pressed = now & ~prevKeys;
  uint8_t released = prevKeys & ~now;
  uint32_t ms = millis();

  // When the screen is blank due to inactivity, any key press wakes the screen
  // and consumes the wake gesture until all keys are released.
  if (isScreenBlanked()) {
    if (now != 0 || pressed != 0) {
      noteUserActivity();
      swallowWakeKeys = true;
      repeatDir = 0;
    }
    pendingInfoBarBeatToggle = false;
    optSecondTapCandidate = false;
    resetBpmTapTempo();
    prevKeys = now;
    return;
  }

  if (swallowWakeKeys) {
    if (now != 0) {
      noteUserActivity();
    } else {
      swallowWakeKeys = false;
    }
    repeatDir = 0;
    pendingInfoBarBeatToggle = false;
    optSecondTapCandidate = false;
    resetBpmTapTempo();
    prevKeys = now;
    return;
  }

  if (now != 0 || pressed != 0 || released != 0) {
    noteUserActivity();
  }

  // When Playlist Play button lock is active, ignore all 8 front-panel buttons
  // (UP/DOWN/LEFT/RIGHT/SHIFT/PLAY/OPT/EDIT); only a quick press of the power button unlocks.
  if (isSysPlaylistPlayLocked()) {
    releaseSamplerEditHold();
    repeatDir = 0;
    scrubHoldDir = 0;
    waveOptScrubDir = 0;
    optHeaderHighlightCell = -1;
    optUsedAsModifier = false;
    editUsedAsModifier = false;
    shiftUsedAsModifier = false;
    playUsedAsModifier = false;
    lastOptTapMs = 0;
    pendingInfoBarBeatToggle = false;
    optSecondTapCandidate = false;
    resetBpmTapTempo();
    prevKeys = now;
    return;
  }

  if (swallowModalKeys) {
    if (now == 0) {
      swallowModalKeys = false;
      uiForceRedraw();
    }
    repeatDir = 0;
    waveOptScrubDir = 0;
    optHeaderHighlightCell = -1;
    pendingInfoBarBeatToggle = false;
    optSecondTapCandidate = false;
    resetBpmTapTempo();
    prevKeys = now;
    return;
  }

  constexpr uint8_t DIR_MASK = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;

  // Modal Context-Specific Help Guide Overlay (invoked anywhere via UP+DOWN+LEFT+RIGHT)
  if (isHelpOverlayOpen()) {
    releaseSamplerEditHold();
    if (helpWaitChordRelease) {
      if ((now & DIR_MASK) == 0) {
        helpWaitChordRelease = false;
        repeatDir = 0;
      }
    } else {
      if (((now & DIR_MASK) == DIR_MASK && (pressed & DIR_MASK) != 0) ||
          (pressed & BTN_OPT)) {
        closeHelpOverlay();
        swallowModalKeys = true;
        repeatDir = 0;
        if (pressed & BTN_OPT) {
          optUsedAsModifier = true;
          lastOptTapMs = 0;
        }
        prevKeys = now;
        return;
      }

      uint32_t repMs = ((now & (BTN_LEFT | BTN_RIGHT)) != 0) ? 110u : 55u;
      uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, repMs);
      if (activeDir) {
        int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
        int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
        if (dx != 0 && dy == 0) {
          helpOverlaySwitchPage(dx);
        } else if (dy != 0 && dx == 0) {
          helpOverlayScroll(dy);
        }
      }
    }

    if (pressed & BTN_PLAY) {
      playUsedAsModifier = false;
      if (now & BTN_SHIFT) {
        shiftUsedAsModifier = true;
        playUsedAsModifier = true;
        if (isMidiNoteEditorOpen()) {
          midiNoteEditorCommitIfPlacing();
          midiNoteEditorFlushSelectionForPlay();
        }
        appCycleShiftPlayPlayhead();
        if (isMidiNoteEditorOpen()) {
          midiNoteEditorSyncToPlayhead();
        }
        if (transport.mode == TransportMode::Stopped) {
          midiPerfStopAll();
        } else if (isMidiPerfOverlayOpen()) {
          midiPerfOnTransportRewind();
        }
        trackEditOnPlayheadAdjusted();
        uiForceRedraw();
      }
    }
    if ((released & BTN_PLAY) && !playUsedAsModifier) {
      if (isMidiNoteEditorOpen()) {
        midiNoteEditorCommitIfPlacing();
        midiNoteEditorFlushSelectionForPlay();
      }
      appToggleTransport();
    }
    prevKeys = now;
    return;
  }

  if ((now & DIR_MASK) == 0) {
    helpPreChordSnap.valid = false;
  } else if ((prevKeys & DIR_MASK) == 0) {
    saveHelpPreChordSnapshot(ms);
  }

  if ((now & DIR_MASK) == DIR_MASK && (pressed & DIR_MASK) != 0) {
    restoreHelpPreChordSnapshot(ms);
    releaseSamplerEditHold();
    if (isMidiPerfOverlayOpen() && !isMidiPerfSetupMode()) {
      midiPerfHandleKeys(0, DIR_MASK, (uint8_t)(now & ~DIR_MASK), ms);
    }
    repeatDir = 0;
    scrubHoldDir = 0;
    waveOptScrubDir = 0;
    optHeaderHighlightCell = -1;
    pendingInfoBarBeatToggle = false;
    optSecondTapCandidate = false;
    lastOptTapMs = 0;
    lastShiftTapMs = 0;
    resetBpmTapTempo();
    helpWaitChordRelease = true;
    openHelpOverlayForCurrentContext();
    prevKeys = now;
    return;
  }

  if (!canOptScrubTimeline()) {
    pendingInfoBarBeatToggle = false;
    optSecondTapCandidate = false;
    if (optHeaderHighlightCell >= 0 || waveOptScrubDir != 0) {
      optHeaderHighlightCell = -1;
      waveOptScrubDir = 0;
      uiForceRedraw();
    }
  }

  // Modal File Overwrite Confirmation ("EXISTS: <NAME>" / "Overwrite?  [YES]  [NO]")
  if (isOverwriteConfirmModalOpen()) {
    releaseSamplerEditHold();
    if ((pressed & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT)) && !midiEditHeld) {
      closeOverwriteConfirmModal();
      repeatDir = 0;
      shiftUsedAsModifier = true;
      prevKeys = now;
      return;
    }
    uint8_t activeDir = (now & BTN_SHIFT) ? 0 : pollDirectionalRepeat(pressed, now, ms, 85);
    if (activeDir) {
      int step = ((activeDir & (BTN_DOWN | BTN_RIGHT)) ? 1 : 0) -
                 ((activeDir & (BTN_UP | BTN_LEFT)) ? 1 : 0);
      if (step != 0) {
        overwriteConfirmModalMove(step);
      }
    }
    if ((pressed & BTN_EDIT) && !(now & (BTN_SHIFT | BTN_OPT))) {
      editUsedAsModifier = true;
      handleOverwriteConfirmAccept();
    } else if (pressed & BTN_OPT) {
      closeOverwriteConfirmModal();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal On-Screen Keyboard input handling when saving a song or naming an instrument
  if (isSaveKeyboardOpen()) {
    releaseSamplerEditHold();
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      handleKeyboardDir(activeDir);
    }
    if (pressed & BTN_OPT) {
      if (now & BTN_SHIFT) {
        bool isSong = (saveKeyboardTarget() == KeyboardTarget::Song);
        closeSaveKeyboard();
        swallowModalKeys = true;
        if (isSong) {
          uiShowToast("SAVE CANCELLED");
        }
      } else {
        keyboardBackspace();
      }
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    if (pressed & BTN_EDIT) {
      handleKeyboardEditPress();
      editUsedAsModifier = true;
    }
    if (released & BTN_PLAY) {
      commitSaveKeyboard();
      playUsedAsModifier = true;
    }
    prevKeys = now;
    return;
  }

  // Modal Sampler Piano Key Action ("[Load from file]" / "[Record from audio in]") & Threshold Recording Overlay
  if (isSamplerKeyModalOpen()) {
    releaseSamplerEditHold();
    if (storageIsSamplerKeyRecordingOpen()) {
      if (pressed & BTN_OPT) {
        closeSamplerKeyModal();
        optUsedAsModifier = true;
        lastOptTapMs = 0;
      } else if (pressed & BTN_EDIT) {
        confirmSamplerKeyModalOrRecord();
        editUsedAsModifier = true;
      }
      prevKeys = now;
      return;
    }

    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 85);
    if (activeDir) {
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      if (dx != 0 || dy != 0) {
        samplerKeyModalMove(dx, dy);
      }
    }
    if ((pressed & BTN_EDIT) && !(now & BTN_OPT)) {
      samplerKeyModalConfirm();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      if (!cancelSamplerKeyModalConfirm()) {
        closeSamplerKeyModal();
      }
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal SD Card Sample Browser input handling (Sampler instrument page)
  if (isSamplerBrowserOpen()) {
    releaseSamplerEditHold();
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      samplerBrowserMove(dy, dx);
    }
    if (pressed & BTN_PLAY) {
      samplerBrowserTogglePreview();
      playUsedAsModifier = true;
    }
    if (pressed & BTN_EDIT) {
      confirmSamplerBrowserSelection();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      closeSamplerBrowser();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal SD Card SoundFont (.sf2) File & Preset Browser input handling
  if (isSf2BrowserOpen()) {
    releaseSamplerEditHold();
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      sf2BrowserMove(dy, dx);
      uiForceRedraw();
    }
    if (pressed & BTN_PLAY) {
      if (sf2BrowserMode() == Sf2BrowserMode::PresetList) {
        instPreviewPlayPress();
      }
      playUsedAsModifier = true;
    } else if (!(now & BTN_PLAY) && sf2BrowserMode() == Sf2BrowserMode::PresetList) {
      instPreviewPlayRelease();
    }
    if (pressed & BTN_EDIT) {
      confirmSf2BrowserSelection();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      closeSf2Browser();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
      uiForceRedraw();
    }
    prevKeys = now;
    return;
  }

  // Modal SD Card Instrument File Browser input handling (Instruments & Instrument Edit pages)
  if (isInstBrowserOpen()) {
    releaseSamplerEditHold();
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      instBrowserMove(dy, dx);
      uiForceRedraw();
    }
    if (pressed & BTN_PLAY) {
      instPreviewPlayPress();
      playUsedAsModifier = true;
    } else if (!(now & BTN_PLAY)) {
      instPreviewPlayRelease();
    }
    if (pressed & BTN_EDIT) {
      confirmInstBrowserSelection();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      closeInstBrowser();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
      uiForceRedraw();
    }
    prevKeys = now;
    return;
  }

  // Modal Instrument "SAVE TO..." Overlay input handling (0 = SONG, 1 = PRESET)
  if (isInstSaveToModalOpen()) {
    releaseSamplerEditHold();
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 85);
    if (activeDir) {
      int step = ((activeDir & (BTN_DOWN | BTN_RIGHT)) ? 1 : 0) -
                 ((activeDir & (BTN_UP | BTN_LEFT)) ? 1 : 0);
      if (step != 0) {
        instSaveToModalMove(step);
      }
    }
    if (pressed & BTN_EDIT) {
      instSaveToModalConfirm();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      closeInstSaveToModal();
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal System Settings / Song Settings Instrument Presets Viewer, Editor & Delete Confirmation
  if (isSysPresetsModalOpen()) {
    if (isSysPresetSamplerDelOpen()) {
      if ((pressed & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT)) && !midiEditHeld) {
        closeSysPresetSamplerDelModal();
        repeatDir = 0;
        shiftUsedAsModifier = true;
        uiForceRedraw();
        prevKeys = now;
        return;
      }
      uint8_t activeDir = (now & BTN_SHIFT) ? 0 : pollDirectionalRepeat(pressed, now, ms, 75);
      if (activeDir) {
        int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
        int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
        sysPresetSamplerDelMove(dx, dy);
        uiForceRedraw();
      }
      if ((pressed & BTN_EDIT) && !(now & (BTN_SHIFT | BTN_OPT))) {
        editUsedAsModifier = true;
        triggerSysPresetSamplerDelEdit();
        uiForceRedraw();
      } else if ((pressed & BTN_OPT) && !(now & BTN_SHIFT)) {
        closeSysPresetSamplerDelModal();
        swallowModalKeys = true;
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        uiForceRedraw();
      }
      prevKeys = now;
      return;
    }

    if (pressed & BTN_OPT) optUsedAsModifier = false;
    if (pressed & BTN_EDIT) editUsedAsModifier = false;
    if (pressed & BTN_SHIFT) shiftUsedAsModifier = false;
    if (pressed & BTN_PLAY) playUsedAsModifier = false;

    if ((pressed & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT)) && !midiEditHeld) {
      if (isSysPresetDeleteConfirmActive()) {
        cancelSysPresetDeleteConfirm();
        uiShowToast("", 0);
      } else {
        closeSysPresetsModal();
      }
      repeatDir = 0;
      shiftUsedAsModifier = true;
      uiForceRedraw();
      prevKeys = now;
      return;
    }

    if ((pressed & BTN_RIGHT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT)) && !midiEditHeld) {
      repeatDir = 0;
      shiftUsedAsModifier = true;
      cancelSysPresetDeleteConfirm();
      if (isSysPresetsHeaderSelected()) {
        if (!appStartSysPresetNew()) uiShowToast("CREATE FAILED");
      } else if (instBrowserEntryCount() > 0) {
        if (!appStartSysPresetEdit()) uiShowToast("LOAD FAILED");
      }
      uiForceRedraw();
      prevKeys = now;
      return;
    }

    if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
         ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_SHIFT)) {
      optUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      lastOptTapMs = 0;
      if (!isSysPresetsHeaderSelected() && instBrowserEntryCount() > 0) {
        setSysPresetsActionCol(SYS_PRESET_ACT_DELETE);
        triggerSysPresetDelete();
        uiForceRedraw();
      }
      prevKeys = now;
      return;
    }

    if ((released & BTN_OPT) && !optUsedAsModifier &&
        !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK)) && !midiEditHeld) {
      lastOptTapMs = 0;
      if (isSysPresetDeleteConfirmActive()) {
        cancelSysPresetDeleteConfirm();
        uiShowToast("", 0);
        uiForceRedraw();
      } else {
        closeSysPresetsModal();
        uiForceRedraw();
      }
    }

    uint8_t activeDir = (now & BTN_SHIFT) ? 0 : pollDirectionalRepeat(pressed, now, ms, 65);
    if (now & BTN_SHIFT) repeatDir = 0;
    if (activeDir) {
      bool optHeld = (now & BTN_OPT) != 0;
      if (optHeld) {
        optUsedAsModifier = true;
        lastOptTapMs = 0;
      }
      if (now & BTN_EDIT) editUsedAsModifier = true;
      if (midiEditHeld) midiEditUsedAsModifier = true;
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      sysPresetsMoveCursor(dx, dy, optHeld);
      uiForceRedraw();
    }
    if ((pressed & BTN_PLAY) && !(now & BTN_SHIFT)) {
      if (now & BTN_OPT) {
        optUsedAsModifier = true;
        lastOptTapMs = 0;
      }
      if (now & BTN_EDIT) editUsedAsModifier = true;
      if (midiEditHeld) midiEditUsedAsModifier = true;
      cancelSysPresetDeleteConfirm();
      if (!isSysPresetsHeaderSelected()) {
        instPreviewPlayPress();
      }
      playUsedAsModifier = true;
      uiForceRedraw();
    } else if (!(now & BTN_PLAY)) {
      instPreviewPlayRelease();
    }
    if ((released & BTN_EDIT) && !editUsedAsModifier && !(now & (BTN_SHIFT | BTN_OPT))) {
      triggerSysPresetAction();
      uiForceRedraw();
    }
    prevKeys = now;
    return;
  }

  // Modal System Settings Playlists Management (/Capstan/PLAYLISTS/*.plst) input handling
  if (isSysPlaylistsModalOpen()) {
    uint8_t activeDir = (now & BTN_SHIFT) ? (pressed & DIR_MASK)
                                          : pollDirectionalRepeat(pressed, now, ms, 65);
    if (now & BTN_SHIFT) repeatDir = 0;
    uint8_t effPressed = (pressed & ~DIR_MASK) | activeDir;
    uint8_t effNow = now | (midiEditHeld ? BTN_EDIT : 0);
    if ((activeDir || (pressed & BTN_OPT)) && midiEditHeld) midiEditUsedAsModifier = true;
    handleSysPlaylistsModalInput(effPressed, effNow, ms);
    if (pressed & BTN_EDIT) editUsedAsModifier = true;
    if (pressed & BTN_OPT) {
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    if ((pressed & DIR_MASK) && (now & BTN_SHIFT)) shiftUsedAsModifier = true;
    prevKeys = now;
    return;
  }

  // Modal System Settings MIDI Mappings input handling
  if (isSysMidiMapModalOpen()) {
    uint8_t activeDir = (now & BTN_SHIFT) ? (pressed & DIR_MASK)
                                          : pollDirectionalRepeat(pressed, now, ms, 65);
    if (now & BTN_SHIFT) repeatDir = 0;
    uint8_t effPressed = (pressed & ~DIR_MASK) | activeDir;
    uint8_t effNow = now | (midiEditHeld ? BTN_EDIT : 0);
    if ((activeDir || (pressed & BTN_OPT)) && midiEditHeld) midiEditUsedAsModifier = true;
    handleSysMidiMapModalInput(effPressed, effNow, ms);
    if (pressed & BTN_EDIT) editUsedAsModifier = true;
    if (pressed & BTN_OPT) {
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    if ((pressed & DIR_MASK) && (now & BTN_SHIFT)) shiftUsedAsModifier = true;
    prevKeys = now;
    return;
  }

  // Modal USB Storage Drive Save Prompt ("Save song?  YES  NO") input handling
  if (isUsbSavePromptModalOpen()) {
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 85);
    if (activeDir) {
      int step = ((activeDir & (BTN_DOWN | BTN_RIGHT)) ? 1 : 0) -
                 ((activeDir & (BTN_UP | BTN_LEFT)) ? 1 : 0);
      if (step != 0) {
        usbSavePromptModalMove(step);
      }
    }
    if (pressed & BTN_EDIT) {
      editUsedAsModifier = true;
      usbSavePromptModalConfirm();
    } else if (pressed & BTN_OPT) {
      closeUsbSavePromptModal();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal Instrument Type Page Preset Selection (`Load song preset...` / `Load global preset...`)
  if (isTypePresetModalOpen()) {
    const bool shiftLeft = (pressed & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT)) && !midiEditHeld;
    const bool optCancel = (pressed & BTN_OPT) && !(now & (BTN_SHIFT | BTN_EDIT)) && !midiEditHeld;
    if (shiftLeft || optCancel) {
      closeTypePresetModal();
      repeatDir = 0;
      if (shiftLeft) shiftUsedAsModifier = true;
      if (optCancel) {
        swallowModalKeys = true;
        optUsedAsModifier = true;
        lastOptTapMs = 0;
      }
      uiForceRedraw();
      prevKeys = now;
      return;
    }

    uint8_t activeDir = (now & BTN_SHIFT) ? 0 : pollDirectionalRepeat(pressed, now, ms, 65);
    if (now & BTN_SHIFT) repeatDir = 0;
    if (activeDir) {
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      typePresetModalMove(dy, dx);
      uiForceRedraw();
    }
    if ((pressed & BTN_PLAY) && !(now & BTN_SHIFT)) {
      instPreviewPlayPress();
      playUsedAsModifier = true;
    } else if (!(now & BTN_PLAY)) {
      instPreviewPlayRelease();
    }
    if ((pressed & BTN_EDIT) && !(now & BTN_SHIFT)) {
      confirmTypePresetSelection();
      editUsedAsModifier = true;
    }
    prevKeys = now;
    return;
  }

  // Modal Clear Track Recording & Quick Transport/Punch/Loop Overlay input handling
  if (isClearTrackModalOpen() || isClearTrackModalRevealing()) {
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 85);
    if (activeDir) {
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      if (dx != 0 || dy != 0) {
        clearTrackModalMove(dx, dy);
      }
    }
    if (pressed & BTN_EDIT) {
      clearTrackModalConfirm();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      if (clearTrackModalConfirmCol() >= 0) {
        cancelClearTrackModalConfirm();
        uiShowToast("", 0);
        uiForceRedraw();
      } else {
        closeClearTrackModal();
      }
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal MIDI Region GENERATE / MUTATE / HUMANIZE input handling
  if (isMidiGenModalOpen()) {
    if (pressed & BTN_OPT) optUsedAsModifier = false;
    if (pressed & BTN_EDIT) editUsedAsModifier = false;
    if (pressed & BTN_PLAY) playUsedAsModifier = false;

    if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
         ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_SHIFT)) {
      optUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      midiGenModalResetParam();
      prevKeys = now;
      return;
    }

    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      if ((now & BTN_EDIT) || midiEditHeld) {
        editUsedAsModifier = true;
        midiEditUsedAsModifier = true;
        int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
        int dy = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
        int delta = (dx != 0) ? dx : dy;
        if (delta != 0) midiGenModalAdjust(dx, dy, delta);
      } else if (!(now & BTN_SHIFT)) {
        midiGenModalDir(activeDir);
      }
    }

    if ((released & BTN_PLAY) && !playUsedAsModifier) {
      midiGenToggleLoopAudition();
    }
    if ((pressed & BTN_EDIT) || (released & BTN_EDIT)) {
      uiForceRedraw();
    }
    if ((released & BTN_EDIT) && !editUsedAsModifier && !(now & (BTN_OPT | BTN_SHIFT))) {
      midiGenModalEditTap();
    } else if ((released & BTN_OPT) && !optUsedAsModifier && !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      cancelMidiGenModal();
      swallowModalKeys = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal Bounce-to-Sampler Chopper input handling
  if (isBounceSamplerModalOpen()) {
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 75);
    if (activeDir) {
      if ((now & BTN_EDIT) || midiEditHeld) {
        editUsedAsModifier = true;
        midiEditUsedAsModifier = true;
        int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
        int dy = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
        bounceSamplerModalAdjust(dx, dy);
      } else if (!(now & BTN_SHIFT)) {
        bounceSamplerModalDir(activeDir);
      }
    }
    if (pressed & BTN_EDIT) {
      editUsedAsModifier = false;
    }
    if ((released & BTN_EDIT) && !editUsedAsModifier && !(now & (BTN_OPT | BTN_SHIFT))) {
      bounceSamplerModalConfirm();
    } else if (pressed & BTN_OPT) {
      closeBounceSamplerModal();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal SD Card MIDI Clip Browser input handling ("LOAD MIDI CLIP" on MIDI Track Edit overlay)
  if (isMidiClipBrowserOpen()) {
    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      midiClipBrowserMove(dy, dx);
      uiForceRedraw();
    }
    if (pressed & BTN_PLAY) {
      if (isAudioClipBrowserMode()) {
        midiClipBrowserTogglePreview();
      }
      playUsedAsModifier = true;
    }
    if (pressed & BTN_EDIT) {
      confirmMidiClipBrowserSelection();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      closeMidiClipBrowser();
      invalidateTrackEditOverlayCache();
      swallowModalKeys = true;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
      uiForceRedraw();
    }
    prevKeys = now;
    return;
  }

  // Modal Track Edit Overlay (ActionMenu / PasteMenu / DuplReveal) input handling
  if (trackEditIsModalOpen() || trackEditPhase() == TrackEditPhase::DuplReveal) {
    if (trackEditIsModalOpen()) {
      uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
      if (activeDir) {
        trackEditModalDir(activeDir);
      }
    }
    if (pressed & BTN_EDIT) {
      trackEditModalEditPress();
      editUsedAsModifier = true;
    } else if (pressed & BTN_OPT) {
      trackEditCancel();
      optUsedAsModifier = true;
      lastOptTapMs = 0;
    }
    prevKeys = now;
    return;
  }

  // Modal Live Performance & Chord Overlay input handling
  if (isMidiPerfOverlayOpen()) {
    if (pressed & BTN_OPT) optUsedAsModifier = false;
    if (pressed & BTN_EDIT) editUsedAsModifier = false;
    if (pressed & BTN_SHIFT) shiftUsedAsModifier = false;
    if (pressed & BTN_PLAY) playUsedAsModifier = false;

    if ((now & BTN_SHIFT) && ((pressed & ~BTN_SHIFT) || ((pressed & BTN_SHIFT) && (now & ~BTN_SHIFT)))) {
      shiftUsedAsModifier = true;
    }
    if ((pressed & BTN_SHIFT) && (now & BTN_OPT)) {
      optUsedAsModifier = true;
    }

    // SHIFT+OPT: Close Live Performance Overlay in Setup view or COMPASS Play view
    const bool allowShiftOptExit = isMidiPerfSetupMode()
        ? (((pressed & BTN_OPT) && (now & BTN_SHIFT)) || ((pressed & BTN_SHIFT) && (now & BTN_OPT)))
        : (isMidiPerfCompassMode() && (pressed & BTN_OPT) && (now & BTN_SHIFT) && !(pressed & BTN_SHIFT));
    if (allowShiftOptExit && !(now & (BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      optUsedAsModifier = true;
      shiftUsedAsModifier = true;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      closeMidiPerfOverlay(false);
      swallowModalKeys = true;
      prevKeys = now;
      return;
    }

    // Double-tap unmodified SHIFT: Toggle [PLAY] <-> [SETUP]
    if (released & BTN_SHIFT) {
      if (!shiftUsedAsModifier && !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
        if (lastShiftTapMs != 0 && (uint32_t)(ms - lastShiftTapMs) <= 280u) {
          lastShiftTapMs = 0;
          midiPerfToggleSetupMode();
          prevKeys = now;
          return;
        } else {
          lastShiftTapMs = ms;
        }
      } else {
        lastShiftTapMs = 0;
      }
    }

    if ((pressed & BTN_PLAY) && (now & BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      playUsedAsModifier = true;
      lastShiftTapMs = 0;
      appCycleShiftPlayPlayhead();
      if (transport.mode == TransportMode::Stopped) {
        midiPerfStopAll();
      } else {
        midiPerfOnTransportRewind();
      }
      uiForceRedraw();
    } else if (!isMidiPerfSetupMode() && (now & BTN_PLAY) && !(now & BTN_SHIFT)) {
      if (pressed & BTN_OPT) {
        playUsedAsModifier = true;
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        midiPerfPlayResetVoiceLead();
        prevKeys = now;
        return;
      }
      if (pressed & DIR_MASK) {
        playUsedAsModifier = true;
      }
      if (playUsedAsModifier) {
        uint8_t liveDir = pollDirectionalRepeat(pressed, now, ms, 110);
        if (liveDir) {
          int dx = ((liveDir & BTN_RIGHT) ? 1 : 0) - ((liveDir & BTN_LEFT) ? 1 : 0);
          int dy = ((liveDir & BTN_UP) ? 1 : 0) - ((liveDir & BTN_DOWN) ? 1 : 0);
          midiPerfPlayLiveAdjust(dx, dy);
        }
      }
    } else if ((released & BTN_PLAY) && !playUsedAsModifier) {
      appToggleTransport();
    }

    if (isMidiPerfSetupMode()) {
      if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
           ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
          !(now & BTN_SHIFT)) {
        optUsedAsModifier = true;
        editUsedAsModifier = true;
        midiEditUsedAsModifier = true;
        midiPerfSetupReset();
        prevKeys = now;
        return;
      }
      if ((released & BTN_OPT) && !optUsedAsModifier &&
          !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
        midiPerfToggleSetupMode();
        prevKeys = now;
        return;
      }
      uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
      if (activeDir) {
        if ((now & BTN_EDIT) || midiEditHeld) {
          editUsedAsModifier = true;
          midiEditUsedAsModifier = true;
          int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
          int dy = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
          int delta = (dx != 0) ? dx : dy;
          if (delta != 0) midiPerfSetupAdjust(dx, dy, delta);
        } else if (!(now & BTN_SHIFT)) {
          midiPerfSetupDir(activeDir);
        }
      }
      if ((pressed & BTN_EDIT) || (released & BTN_EDIT)) {
        uiForceRedraw();
      }
    } else {
      midiPerfHandleKeys(pressed, released, now, ms);
    }

    prevKeys = now;
    return;
  }

  // Modal Piano Roll MIDI MSG Transmitter Table Overlay input handling
  if (isMidiMsgModalOpen()) {
    if (pressed & BTN_OPT) optUsedAsModifier = false;
    if (pressed & BTN_EDIT) editUsedAsModifier = false;
    if (pressed & BTN_SHIFT) shiftUsedAsModifier = false;
    if (pressed & BTN_PLAY) playUsedAsModifier = false;

    if ((now & BTN_SHIFT) && (pressed & ~BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      lastShiftTapMs = 0;
    }

    // SHIFT + OPT: Close MIDI MSG overlay (return to Piano Roll)
    if ((((pressed & BTN_OPT) && (now & BTN_SHIFT)) || ((pressed & BTN_SHIFT) && (now & BTN_OPT))) &&
        !(now & (BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      optUsedAsModifier = true;
      shiftUsedAsModifier = true;
      closeMidiMsgModal(true);
      swallowModalKeys = true;
      repeatDir = 0;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      prevKeys = now;
      return;
    }

    // SHIFT + LEFT: Close MIDI MSG overlay (return to Piano Roll)
    if ((pressed & BTN_LEFT) && (now & BTN_SHIFT) &&
        !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      shiftUsedAsModifier = true;
      closeMidiMsgModal(true);
      swallowModalKeys = true;
      repeatDir = 0;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      prevKeys = now;
      return;
    }

    // OPT + EDIT: Reset selected field (or clear row on CLR button)
    if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
         ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_SHIFT)) {
      optUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      lastOptTapMs = 0;
      midiMsgModalResetPress();
      prevKeys = now;
      return;
    }

    // SHIFT + EDIT (either press order): Send the active row under the cursor
    if ((((pressed & BTN_EDIT) && (now & BTN_SHIFT)) ||
         ((pressed & BTN_SHIFT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_OPT)) {
      shiftUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      lastShiftTapMs = 0;
      midiMsgModalSendCurrentRow();
      prevKeys = now;
      return;
    }

    // Single unmodified OPT tap release: Close MIDI MSG overlay (return to Piano Roll)
    if ((released & BTN_OPT) && !optUsedAsModifier &&
        !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      closeMidiMsgModal(true);
      swallowModalKeys = true;
      repeatDir = 0;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      prevKeys = now;
      return;
    }

    uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      if (((now & BTN_EDIT) || midiEditHeld) && !(now & (BTN_SHIFT | BTN_OPT))) {
        editUsedAsModifier = true;
        midiEditUsedAsModifier = true;
        int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
        int dy = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
        int delta = (dx != 0) ? dx : dy;
        if (dx != 0 || dy != 0) {
          midiMsgModalAdjust(dx, dy, delta);
        }
      } else if (!(now & (BTN_SHIFT | BTN_OPT | BTN_PLAY))) {
        midiMsgModalDir(activeDir);
      }
    }

    if ((pressed & (BTN_EDIT | BTN_SHIFT)) || (released & (BTN_EDIT | BTN_SHIFT))) {
      uiForceRedraw();
    }
    if ((released & BTN_EDIT) && !editUsedAsModifier && !(now & (BTN_OPT | BTN_SHIFT))) {
      midiMsgModalEditPress();
    }

    if ((pressed & BTN_PLAY) && (now & BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      playUsedAsModifier = true;
      appCycleShiftPlayPlayhead();
      if (isMidiNoteEditorOpen()) {
        midiNoteEditorSyncToPlayhead();
      }
      uiForceRedraw();
    } else if (released & BTN_PLAY) {
      if (playUsedAsModifier) {
        repeatDir = 0;
      } else {
        appToggleTransport();
      }
    }

    prevKeys = now;
    return;
  }

  // Modal Song Settings MIDI MSG SENDER Preset Manager list input handling
  if (isSongMidiMsgSenderListOpen()) {
    if (pressed & BTN_OPT) optUsedAsModifier = false;
    if (pressed & BTN_EDIT) editUsedAsModifier = false;
    if (pressed & BTN_SHIFT) shiftUsedAsModifier = false;
    if (pressed & BTN_PLAY) playUsedAsModifier = false;

    if ((now & BTN_SHIFT) && (pressed & ~BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      lastShiftTapMs = 0;
    }

    // SHIFT + OPT: Close MIDI MSG SENDER list
    if ((((pressed & BTN_OPT) && (now & BTN_SHIFT)) || ((pressed & BTN_SHIFT) && (now & BTN_OPT))) &&
        !(now & (BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      optUsedAsModifier = true;
      shiftUsedAsModifier = true;
      closeSongMidiMsgSender();
      swallowModalKeys = true;
      repeatDir = 0;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      prevKeys = now;
      return;
    }

    // SHIFT + LEFT/RIGHT/DOWN: Exit list (LEFT) or navigate Song Settings pages
    if ((pressed & (BTN_LEFT | BTN_RIGHT | BTN_DOWN)) && (now & BTN_SHIFT) &&
        !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      shiftUsedAsModifier = true;
      closeSongMidiMsgSender();
      repeatDir = 0;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      if (pressed & BTN_RIGHT) {
        setPage(Page::Main);
      } else if (pressed & BTN_DOWN) {
        setPage(lastRow2Page());
      } else {
        swallowModalKeys = true;
      }
      prevKeys = now;
      return;
    }

    // OPT + EDIT: Arm/confirm delete on focused preset row
    if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
         ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_SHIFT)) {
      optUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      lastOptTapMs = 0;
      songMidiMsgSenderOptEditPress();
      prevKeys = now;
      return;
    }

    // Unmodified OPT tap release: Cancel armed SURE? first, otherwise close list
    if ((released & BTN_OPT) && !optUsedAsModifier &&
        !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      if (!songMidiMsgSenderCancelConfirm()) {
        closeSongMidiMsgSender();
        swallowModalKeys = true;
      }
      repeatDir = 0;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      prevKeys = now;
      return;
    }

    uint8_t activeDir = (now & (BTN_SHIFT | BTN_OPT | BTN_EDIT | BTN_PLAY))
                            ? 0u
                            : pollDirectionalRepeat(pressed, now, ms, 65);
    if (activeDir) {
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      if (dx != 0 || dy != 0) {
        songMidiMsgSenderMove(dx, dy);
      }
    }

    if ((released & BTN_EDIT) && !editUsedAsModifier && !(now & (BTN_OPT | BTN_SHIFT))) {
      songMidiMsgSenderEditPress();
    }

    if ((pressed & BTN_PLAY) && (now & BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      playUsedAsModifier = true;
      appCycleShiftPlayPlayhead();
      uiForceRedraw();
    } else if (released & BTN_PLAY) {
      if (playUsedAsModifier) {
        repeatDir = 0;
      } else {
        appToggleTransport();
      }
    }

    prevKeys = now;
    return;
  }

  // Modal MIDI Note Sequence Editor (2.5-Octave Piano Roll + 1/32nd Timeline Grid) input handling
  if (isMidiNoteEditorOpen()) {
    if (pressed & BTN_OPT) optUsedAsModifier = false;
    if (pressed & BTN_EDIT) editUsedAsModifier = false;
    if (pressed & BTN_SHIFT) shiftUsedAsModifier = false;
    if (pressed & BTN_PLAY) playUsedAsModifier = false;

    if ((now & BTN_SHIFT) && (pressed & ~BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      lastShiftTapMs = 0;
    }

    // SHIFT + OPT: Close the MIDI Note Sequence Editor
    if ((((pressed & BTN_OPT) && (now & BTN_SHIFT)) || ((pressed & BTN_SHIFT) && (now & BTN_OPT))) &&
        !(now & (BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      optUsedAsModifier = true;
      shiftUsedAsModifier = true;
      lastOptTapMs = 0;
      lastShiftTapMs = 0;
      closeMidiNoteEditor();
      prevKeys = now;
      return;
    }

    // Double-tap unmodified SHIFT: Toggle M1:SEQ Quick Tool Bar (KEY / SCALE / STAMP / STEP)
    if (released & BTN_SHIFT) {
      if (!shiftUsedAsModifier && !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
        if (lastShiftTapMs != 0 && (uint32_t)(ms - lastShiftTapMs) <= 280u) {
          lastShiftTapMs = 0;
          midiNoteEditorToggleToolBar();
          prevKeys = now;
          return;
        } else {
          lastShiftTapMs = ms;
        }
      } else {
        lastShiftTapMs = 0;
      }
    }

    if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
         ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_SHIFT)) {
      optUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      lastOptTapMs = 0;
      midiNoteEditorResetPress();
      prevKeys = now;
      return;
    }

    // Single tap OPT clears multi-note selection; double-tap OPT cycles timeline zoom levels
    if (lastOptTapMs != 0 && midiNoteEditorHasSelection() && !(now & BTN_OPT) &&
        ((uint32_t)(ms - lastOptTapMs) > 260 || (pressed & ~BTN_OPT) != 0)) {
      lastOptTapMs = 0;
      midiNoteEditorClearSelection();
    }
    if (released & BTN_OPT) {
      if (!optUsedAsModifier && !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
        if (isMidiNoteEditorToolBarOpen()) {
          midiNoteEditorToggleToolBar();
          lastOptTapMs = 0;
        } else if (lastOptTapMs != 0 && ms - lastOptTapMs <= 260) {
          cycleTimelineZoom();
          lastOptTapMs = 0;
        } else {
          lastOptTapMs = ms;
        }
      } else {
        lastOptTapMs = 0;
        repeatDir = 0;
        uiForceRedraw();
      }
    }

    // SHIFT + EDIT (in either press order): toggle note in/out of multi-note selection
    if (!isMidiNoteEditorToolBarOpen() &&
        (((pressed & BTN_EDIT) && (now & BTN_SHIFT)) ||
         ((pressed & BTN_SHIFT) && ((now & BTN_EDIT) || midiEditHeld))) &&
        !(now & BTN_OPT)) {
      shiftUsedAsModifier = true;
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      midiNoteEditorEditPress(true);
    }

    if (!isMidiNoteEditorToolBarOpen() && (now & BTN_PLAY) &&
        !(now & (BTN_SHIFT | BTN_OPT | BTN_EDIT)) && !midiEditHeld) {
      if (pressed & DIR_MASK) {
        playUsedAsModifier = true;
      }
      if (playUsedAsModifier) {
        uint8_t liveDir = pollDirectionalRepeat(pressed, now, ms, 110);
        if (liveDir) {
          int dx = ((liveDir & BTN_RIGHT) ? 1 : 0) - ((liveDir & BTN_LEFT) ? 1 : 0);
          int dy = ((liveDir & BTN_UP) ? 1 : 0) - ((liveDir & BTN_DOWN) ? 1 : 0);
          midiNoteEditorPlayDir(dx, dy);
        }
      }
    } else if (!isMidiNoteEditorToolBarOpen() && (now & BTN_OPT) &&
               !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      // OPT+LEFT/RIGHT toggle BASS and EXT on fresh press only; OPT+UP/DOWN step chord degrees with repeat
      uint8_t freshHoriz = pressed & (BTN_LEFT | BTN_RIGHT);
      uint8_t repVert = pollDirectionalRepeat(pressed, now, ms, 110) & (BTN_UP | BTN_DOWN);
      uint8_t optDir = freshHoriz | repVert;
      if (pressed & DIR_MASK) {
        optUsedAsModifier = true;
        lastOptTapMs = 0;
      }
      if (optDir) {
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        midiNoteEditorOptDir(optDir);
      }
    } else {
      uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, isMidiNoteEditorToolBarOpen() ? 65 : 55);
      if (activeDir) {
        if (isMidiNoteEditorToolBarOpen()) {
          if ((now & BTN_EDIT) || midiEditHeld) {
            editUsedAsModifier = true;
            midiEditUsedAsModifier = true;
            int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
            int dy = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
            int delta = (dx != 0) ? dx : dy;
            if (delta != 0) midiNoteEditorToolBarAdjust(delta);
          } else if (!(now & BTN_SHIFT)) {
            midiNoteEditorToolBarDir(activeDir);
          }
        } else if (((now & BTN_EDIT) || midiEditHeld) && !(now & BTN_OPT) && midiNoteEditorHasSelection()) {
          editUsedAsModifier = true;
          midiEditUsedAsModifier = true;
          midiNoteEditorMoveSelected(activeDir);
        } else {
          bool shiftHeld = (now & BTN_SHIFT) != 0;
          if (shiftHeld) shiftUsedAsModifier = true;
          midiNoteEditorDir(activeDir, shiftHeld);
        }
      }
    }

    if (isMidiNoteEditorToolBarOpen()) {
      if ((pressed & BTN_EDIT) || (released & BTN_EDIT)) {
        uiForceRedraw();
      }
    } else if ((released & BTN_EDIT) && !editUsedAsModifier && !(now & (BTN_OPT | BTN_SHIFT))) {
      midiNoteEditorEditPress(false);
    }

    if ((pressed & BTN_PLAY) && (now & BTN_SHIFT)) {
      shiftUsedAsModifier = true;
      playUsedAsModifier = true;
      midiNoteEditorCommitIfPlacing();
      midiNoteEditorFlushSelectionForPlay();
      appCycleShiftPlayPlayhead();
      midiNoteEditorSyncToPlayhead();
      uiForceRedraw();
    } else if (released & BTN_PLAY) {
      if (playUsedAsModifier) {
        repeatDir = 0;
      } else {
        midiNoteEditorCommitIfPlacing();
        midiNoteEditorFlushSelectionForPlay();
        appToggleTransport();
      }
    }

    prevKeys = now;
    return;
  }

  if (pendingInfoBarBeatToggle) {
    if (!isActivePunchInfoCell() || optUsedAsModifier) {
      pendingInfoBarBeatToggle = false;
    } else if (!(now & BTN_OPT)) {
      if ((pressed & ~BTN_OPT) || (uint32_t)(ms - lastOptTapMs) > 260u) {
        pendingInfoBarBeatToggle = false;
        lastOptTapMs = 0;
        optSecondTapCandidate = false;
        togglePunchBarBeatMode();
      }
    }
  }

  // Track modifier state
  if (pressed & BTN_OPT) {
    optUsedAsModifier = false;
    optPressMs = ms;
    optSecondTapCandidate = (lastOptTapMs != 0 && (uint32_t)(ms - lastOptTapMs) <= 260u);
    uiForceRedraw();
    if (!(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      if (currentPage() == Page::Main && (isLoadConfirmActive() || isDeleteConfirmActive())) {
        cancelDeleteConfirm();
        uiShowToast("", 0);
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        prevKeys = now;
        return;
      }
      if (currentPage() == Page::Instruments && isAnyInstDelConfirmActive()) {
        cancelInstDelConfirm();
        uiShowToast("", 0);
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        prevKeys = now;
        return;
      }
      if (currentPage() == Page::InstrumentEdit && cancelInstMidiMapLearnOrConfirm()) {
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        prevKeys = now;
        return;
      }
      if (currentPage() == Page::InstrumentType && isPresetEditSessionActive()) {
        optUsedAsModifier = true;
        lastOptTapMs = 0;
        appReturnFromPresetEditSession();
        prevKeys = now;
        return;
      }
    }
  }
  if (released & BTN_OPT) {
    uiForceRedraw();
  }
  if (pressed & BTN_SHIFT) {
    shiftUsedAsModifier = false;
  }
  if ((now & BTN_SHIFT) && (pressed & ~BTN_SHIFT)) {
    shiftUsedAsModifier = true;
    lastShiftTapMs = 0;
  }
  if (released & BTN_SHIFT) {
    if (!shiftUsedAsModifier && !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      if (lastShiftTapMs != 0 && (uint32_t)(ms - lastShiftTapMs) <= 280u) {
        lastShiftTapMs = 0;
        Page pg = currentPage();
        if ((pg == Page::Audio || pg == Page::Midi || pg == Page::Master ||
             pg == Page::Instruments || pg == Page::InstrumentEdit) &&
            trackEditPhase() == TrackEditPhase::Off &&
            !(pg == Page::InstrumentEdit && isInstMidiMapOpen())) {
          serviceMidiPendingWaveMute(BTN_OPT, true);
          releaseSamplerEditHold();
          openMidiPerfOverlay(pg);
          prevKeys = now;
          return;
        }
      } else {
        lastShiftTapMs = ms;
      }
    } else {
      lastShiftTapMs = 0;
    }
  }
  if (pressed & ~BTN_EDIT) {
    resetBpmTapTempo();
  }
  if (pressed & BTN_EDIT) {
    lastEditDownUs = micros();
    editUsedAsModifier = false;
    editSawShift = (now & BTN_SHIFT) != 0 || ((released & BTN_SHIFT) && !shiftUsedAsModifier);
    uiForceRedraw();
  }
  if ((now & BTN_EDIT) && (now & BTN_SHIFT)) {
    editSawShift = true;
  }
  if (released & BTN_EDIT) {
    uiForceRedraw();
  }
  if ((pressed | released) & (BTN_OPT | BTN_SHIFT)) {
    uiForceRedraw();
  }
  if (pressed & BTN_PLAY) {
    playUsedAsModifier = false;
  }

  if ((pressed & ~BTN_OPT) && !(now & BTN_OPT)) {
    lastOptTapMs = 0;
    optSecondTapCandidate = false;
  }

  const PageOps &ops = pageOpsFor(currentPage());

  // SHIFT + OPT: Enter Track Edit Mode on a track timeline window, or open the Track Edit Overlay
  if ((((pressed & BTN_OPT) && (now & BTN_SHIFT)) || ((pressed & BTN_SHIFT) && (now & BTN_OPT))) &&
      !(now & (BTN_EDIT | BTN_PLAY | DIR_MASK))) {
    optUsedAsModifier = true;
    shiftUsedAsModifier = true;
    lastOptTapMs = 0;
    optSecondTapCandidate = false;
    pendingInfoBarBeatToggle = false;
    TrackEditPhase tep = trackEditPhase();
    if (tep == TrackEditPhase::SelectRegion) {
      trackEditOpenActionMenu();
      prevKeys = now;
      return;
    } else if (tep == TrackEditPhase::PickPastePos) {
      trackEditOpenPasteMenu();
      prevKeys = now;
      return;
    } else if (tep == TrackEditPhase::PickPasteTrack) {
      trackEditCancel();
      prevKeys = now;
      return;
    } else if (tep == TrackEditPhase::Off) {
      Page pg = currentPage();
      if (pg == Page::Audio && audioRow >= 0 && audioRow < TRACK_ROWS && audioCell == AUD_CELL_WAVE) {
        trackEditEnter(Page::Audio, audioRow);
        prevKeys = now;
        return;
      } else if (pg == Page::Midi && midiRow >= 0 && midiRow < TRACK_ROWS && midiCell == MID_CELL_WAVE) {
        trackEditEnter(Page::Midi, midiRow);
        prevKeys = now;
        return;
      }
    }
  }

  // Detect OPT tap on << / >> (step by 1/32nd bar), OPT tap on Punch Info cells (toggle Time / Bars.Beats),
  // OPT tap in Track Edit Mode (toggle Start / End highlight endpoint), or double-tap OPT timeline zoom
  if (released & BTN_OPT) {
    const bool isDoubleOptTap =
        (lastOptTapMs != 0 && (uint32_t)(ms - lastOptTapMs) <= 260u) ||
        (optSecondTapCandidate && (uint32_t)(ms - optPressMs) <= 220u);
    optSecondTapCandidate = false;
    if (!optUsedAsModifier && !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY | DIR_MASK))) {
      TrackEditPhase tep = trackEditPhase();
      if (currentPage() == Page::SongSettings && isSongTunerOpen()) {
        closeSongTuner();
        pendingInfoBarBeatToggle = false;
        lastOptTapMs = 0;
      } else if (currentPage() == Page::SongSettings && isSongInputFxOpen()) {
        closeSongInputFx();
        pendingInfoBarBeatToggle = false;
        lastOptTapMs = 0;
      } else if (currentPage() == Page::SongSettings && isSongExportSpeedModalOpen()) {
        closeSongExportSpeedModal();
        pendingInfoBarBeatToggle = false;
        lastOptTapMs = 0;
      } else if (tep == TrackEditPhase::SelectRegion) {
        trackEditToggleEndpoint();
        pendingInfoBarBeatToggle = false;
        lastOptTapMs = 0;
      } else if (tep == TrackEditPhase::PickPasteTrack || tep == TrackEditPhase::PickPastePos) {
        trackEditCancel();
        pendingInfoBarBeatToggle = false;
        lastOptTapMs = 0;
      } else {
        int optScrubDir = activeTransportScrubDir();
        if (optScrubDir != 0) {
          pendingInfoBarBeatToggle = false;
          appStepTapeBar32nd(optScrubDir);
          trackEditOnPlayheadAdjusted();
          lastOptTapMs = 0;
        } else if (isDoubleOptTap) {
          pendingInfoBarBeatToggle = false;
          Page pg = currentPage();
          if (isActiveInfoRowSelected()) {
            toggleInfoPunchWindow();
          } else if (pg == Page::Audio &&
                     audioRow >= 0 && audioRow < TRACK_ROWS &&
                     (audioCell == AUD_CELL_VOL || audioCell == AUD_CELL_PAN)) {
            cycleAudioParamMode();
          } else if (pg == Page::Audio || pg == Page::Midi) {
            cycleTimelineZoom();
          } else if (pg == Page::Master &&
                     masterRow >= MASTER_ROW_TRK_PARAM1 &&
                     masterRow <= MASTER_ROW_TRK_MS) {
            toggleMasterTrackMode();
          } else if (pg == Page::Master && masterRow == MASTER_ROW_FX) {
            toggleMasterBottomEqMode();
          } else if (pg == Page::Master) {
            cycleTimelineZoom();
          }
          lastOptTapMs = 0;
        } else {
          lastOptTapMs = ms;
          pendingInfoBarBeatToggle = isActivePunchInfoCell();
        }
      }
    } else {
      pendingInfoBarBeatToggle = false;
      lastOptTapMs = 0;
    }
  }

  // Handle directional presses & key repeat
  uint8_t dirPressed = pressed & DIR_MASK;
  uint8_t activeDir = pollDirectionalRepeat(pressed, now, ms, 55);

  if (activeDir) {
    if ((now & BTN_PLAY) && !((now & (BTN_SHIFT | BTN_OPT | BTN_EDIT)) || midiEditHeld)) {
      // PLAY + Left/Right: tape rewind / fast-forward while held
      playUsedAsModifier = true;
      if (activeDir & BTN_LEFT) appStepTape(-(int32_t)(SAMPLE_RATE_HZ * 2));
      if (activeDir & BTN_RIGHT) appStepTape((int32_t)(SAMPLE_RATE_HZ * 2));
      trackEditOnPlayheadAdjusted();
    } else if ((now & BTN_SHIFT) && !((now & (BTN_OPT | BTN_EDIT)) || midiEditHeld) && dirPressed) {
      // SHIFT + Direction: Spatial Page Navigation (only on fresh press)
      shiftUsedAsModifier = true;
      if (ops.onShiftNavigate) {
        ops.onShiftNavigate(dirPressed);
      }
    } else if (now & BTN_OPT) {
      optUsedAsModifier = true;
      lastOptTapMs = 0;
      if (canOptScrubTimeline() && !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
        if (activeDir & (BTN_UP | BTN_DOWN)) {
          waveOptScrubDir = 0;
          bool isBeat1Zoom = (timelineZoom == ZOOM_1_BEAT);
          optHeaderHighlightCell = isBeat1Zoom ? HDR_CELL_32ND : HDR_CELL_BEAT;
          int stepDir = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
          if (stepDir != 0) {
            if (isBeat1Zoom) {
              appStepTapeBar32nd(stepDir);
            } else {
              appStepTapeBeat(stepDir, transport.tapeFrame);
            }
            trackEditOnPlayheadAdjusted();
          }
          uiForceRedraw();
        }
      }
    } else if ((now & BTN_EDIT) || midiEditHeld) {
      // EDIT + Direction: Adjust parameter value
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      int dy = ((activeDir & BTN_UP) ? 1 : 0) - ((activeDir & BTN_DOWN) ? 1 : 0);
      int delta = (dx != 0) ? dx : dy;
      if (delta != 0 && ops.onOptAdjust) {
        ops.onOptAdjust(dx, dy, delta);
      }
    } else {
      // Plain directional navigation
      int dx = ((activeDir & BTN_RIGHT) ? 1 : 0) - ((activeDir & BTN_LEFT) ? 1 : 0);
      int dy = ((activeDir & BTN_DOWN) ? 1 : 0) - ((activeDir & BTN_UP) ? 1 : 0);
      if (ops.onCursorMove) {
        ops.onCursorMove(dx, dy, activeDir);
      }
    }
  }

  // Handle EDIT (A) press / hold / release
  const PageOps &curOps = pageOpsFor(currentPage());

  // Release any live Sampler key gate if EDIT is released, modifiers are pressed, or row/page changed
  if (samplerHeldNote >= 0) {
    bool onSmpKeys = (currentPage() == Page::InstrumentEdit &&
                      !isInstMidiMapOpen() &&
                      fmSynthPatch(instListCursor).type == (uint8_t)InstType::Sampler &&
                      fmEditRow == SMP_ROW_KEYS);
    bool forceImmediate = (now & (BTN_SHIFT | BTN_OPT | DIR_MASK)) != 0 || !onSmpKeys;
    bool minHoldElapsed = (int32_t)(ms - samplerHeldMinUntilMs) >= 0;
    if (forceImmediate || (!((now & BTN_EDIT) || midiEditHeld) && minHoldElapsed)) {
      releaseSamplerEditHold();
    }
  }

  // On Sampler 1.5-octave keyboard row, pressing EDIT immediately gates the selected key
  if ((pressed & BTN_EDIT) && !(now & (BTN_SHIFT | BTN_OPT)) &&
      currentPage() == Page::InstrumentEdit &&
      !isInstMidiMapOpen() &&
      fmSynthPatch(instListCursor).type == (uint8_t)InstType::Sampler &&
      fmEditRow == SMP_ROW_KEYS) {
    triggerSamplerKeyAuditionHold(ms);
    editUsedAsModifier = true;
  }

  int scrubDir = activeTransportScrubDir();
  if ((pressed & BTN_EDIT) && scrubDir != 0 && !(now & (BTN_SHIFT | BTN_OPT))) {
    // Initial EDIT press on << or >>: step 0.001s (1 ms) immediately and arm ramping hold
    appStepTapeMs(scrubDir);
    trackEditOnPlayheadAdjusted();
    scrubHoldDir = scrubDir;
    scrubHoldStartMs = ms;
    scrubLastTickMs = ms;
    scrubFracFrames = 0.0f;
    editUsedAsModifier = true;
  } else if (((now & BTN_EDIT) || midiEditHeld) && scrubHoldDir != 0) {
    if (scrubDir != scrubHoldDir || (now & (BTN_SHIFT | BTN_OPT | DIR_MASK))) {
      scrubHoldDir = 0;
    } else if ((int32_t)(ms - scrubHoldStartMs) >= 200) {
      uint32_t dtMs = ms - scrubLastTickMs;
      if (dtMs > 0) {
        scrubLastTickMs = ms;
        float holdSec = (float)(ms - scrubHoldStartMs - 200) / 1000.0f;
        float speed = timelineScrubHoldSpeed(holdSec);
        scrubFracFrames += ((float)dtMs / 1000.0f) * speed * (float)SAMPLE_RATE_HZ;
        int32_t stepFrames = (int32_t)scrubFracFrames;
        if (stepFrames > 0) {
          scrubFracFrames -= (float)stepFrames;
          appStepTape(scrubHoldDir * stepFrames);
          trackEditOnPlayheadAdjusted();
        }
      }
    } else {
      scrubLastTickMs = ms;
    }
  } else {
    scrubHoldDir = 0;
  }

  // OPT + LEFT/RIGHT on any page or cell: replicates << / >> behavior and highlights top bar ms cell
  if (!(now & BTN_OPT) || !canOptScrubTimeline() || (now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY)) || midiEditHeld) {
    if (optHeaderHighlightCell >= 0 || waveOptScrubDir != 0) {
      optHeaderHighlightCell = -1;
      waveOptScrubDir = 0;
      uiForceRedraw();
    }
  } else {
    if (pressed & (BTN_LEFT | BTN_RIGHT)) {
      int dir = (pressed & BTN_RIGHT) ? 1 : -1;
      optUsedAsModifier = true;
      lastOptTapMs = 0;
      optHeaderHighlightCell = HDR_CELL_MS;
      appStepTapeMs(dir);
      trackEditOnPlayheadAdjusted();
      waveOptScrubDir = dir;
      scrubHoldStartMs = ms;
      scrubLastTickMs = ms;
      scrubFracFrames = 0.0f;
      uiForceRedraw();
    } else if (waveOptScrubDir != 0) {
      uint8_t wantBit = (waveOptScrubDir > 0) ? BTN_RIGHT : BTN_LEFT;
      uint8_t heldDirs = now | midiNavDirHeldMask;
      if (!(heldDirs & wantBit) || (heldDirs & (BTN_UP | BTN_DOWN))) {
        waveOptScrubDir = 0;
      } else if ((int32_t)(ms - scrubHoldStartMs) >= 200) {
        uint32_t dtMs = ms - scrubLastTickMs;
        if (dtMs > 0) {
          scrubLastTickMs = ms;
          float holdSec = (float)(ms - scrubHoldStartMs - 200) / 1000.0f;
          float speed = timelineScrubHoldSpeed(holdSec);
          scrubFracFrames += ((float)dtMs / 1000.0f) * speed * (float)SAMPLE_RATE_HZ;
          int32_t stepFrames = (int32_t)scrubFracFrames;
          if (stepFrames > 0) {
            scrubFracFrames -= (float)stepFrames;
            appStepTape(waveOptScrubDir * stepFrames);
            trackEditOnPlayheadAdjusted();
            uiForceRedraw();
          }
        }
      } else {
        scrubLastTickMs = ms;
      }
    }
  }

  if ((((pressed & BTN_EDIT) && (now & BTN_OPT)) ||
       ((pressed & BTN_OPT) && ((now & BTN_EDIT) || midiEditHeld))) &&
      !(now & BTN_SHIFT)) {
    optUsedAsModifier = true;
    editUsedAsModifier = true;
    midiEditUsedAsModifier = true;
    lastOptTapMs = 0;
    if (curOps.onResetParam) {
      curOps.onResetParam();
    }
  } else if ((((pressed & BTN_EDIT) && ((now & BTN_SHIFT) || editSawShift)) ||
              ((pressed & BTN_SHIFT) && ((now & BTN_EDIT) || midiEditHeld))) &&
             !(now & BTN_OPT)) {
    releaseSamplerEditHold();
    shiftUsedAsModifier = true;
    editUsedAsModifier = true;
    midiEditUsedAsModifier = true;
    editSawShift = true;
    if (curOps.onEditPress) {
      curOps.onEditPress(true);
    }
  } else if ((released & BTN_EDIT) && !editUsedAsModifier) {
    bool shiftHeld = (now & BTN_SHIFT) != 0 || editSawShift;
    editSawShift = false;
    if (shiftHeld) shiftUsedAsModifier = true;
    if (curOps.onEditPress) {
      curOps.onEditPress(shiftHeld);
    }
  } else if (released & BTN_EDIT) {
    editSawShift = false;
  }

  // Handle PLAY button
  if (pressed & BTN_PLAY) {
    if (now & BTN_SHIFT) {
      // SHIFT + PLAY: Cycle playhead through zero, punch/loop start, punch/loop end, song end
      shiftUsedAsModifier = true;
      playUsedAsModifier = true;
      appCycleShiftPlayPlayhead();
      if (transport.mode == TransportMode::Stopped) {
        midiPerfStopAll();
      }
      trackEditOnPlayheadAdjusted();
      uiForceRedraw();
    }
  }
  if ((released & BTN_PLAY) && !playUsedAsModifier) {
    if (currentPage() == Page::SongSettings && isSongExportSpeedModalOpen()) {
      closeSongExportSpeedModal();
    } else {
      appToggleTransport();
    }
  }

  bool anyEditHeld = ((now & BTN_EDIT) != 0) || midiEditHeld;
  bool activeEditMod = (((now & BTN_EDIT) != 0) && editUsedAsModifier) ||
                       (midiEditHeld && midiEditUsedAsModifier);
  serviceMidiPendingWaveMute(now | (anyEditHeld ? BTN_EDIT : 0), activeEditMod);
  prevKeys = now;
}

// ============================================================================
// MIDI-Mapped Navigation Helpers (Tap, Double-Tap SHIFT+Dir, Hold Repeat)
// ============================================================================
struct NavCursorSnapshot {
  bool valid;
  bool inMidiNoteEd;
  Page page;
  int headerCell;
  int lastTopAreaRow, lastTopAreaCell;
  int audioRow, audioCell, audioScroll;
  int midiRow, midiCell, midiScroll;
  int masterRow, masterCell;
  int songSetRow, sysSetRow;
  int mainRow, mainCol, songListCursor, songListScroll;
  int instCol, instListCursor, instTypeCursor;
  int fmEditRow, fmEditCol, instEditScroll;
};

static NavCursorSnapshot navSnapshot = {};

FLASHMEM uint32_t inputCurrentRepeatIntervalMs() {
  if (isHelpOverlayOpen()) {
    return ((effectiveKeys() & (BTN_LEFT | BTN_RIGHT)) != 0) ? 110u : 55u;
  }
  if (isOverwriteConfirmModalOpen() || isSamplerKeyModalOpen() || isInstSaveToModalOpen() ||
      isUsbSavePromptModalOpen() || isClearTrackModalOpen()) {
    return 85u;
  }
  if (isSaveKeyboardOpen() || isSamplerBrowserOpen() || isSf2BrowserOpen() || isInstBrowserOpen() ||
      isSysPresetsModalOpen() || isSysPlaylistsModalOpen() || isSysMidiMapModalOpen() ||
      isTypePresetModalOpen() || isMidiClipBrowserOpen() || isMidiGenModalOpen() ||
      isMidiMsgModalOpen() || isSongMidiMsgSenderListOpen() || isBounceSamplerModalOpen() || trackEditIsModalOpen() ||
      (isMidiPerfOverlayOpen() && isMidiPerfSetupMode())) {
    return 65u;
  }
  return 55u;
}

FLASHMEM void inputSaveNavSnapshot() {
  if ((effectiveKeys() & (BTN_SHIFT | BTN_OPT | BTN_EDIT | BTN_PLAY)) != 0 || midiEditHeld) {
    navSnapshot.valid = false;
    return;
  }
  navSnapshot.valid = true;
  navSnapshot.inMidiNoteEd = isMidiNoteEditorOpen() && !isMidiMsgModalOpen();
  navSnapshot.page = currentPage();
  navSnapshot.headerCell = headerCell;
  navSnapshot.lastTopAreaRow = lastTopAreaRow;
  navSnapshot.lastTopAreaCell = lastTopAreaCell;
  navSnapshot.audioRow = audioRow;
  navSnapshot.audioCell = audioCell;
  navSnapshot.audioScroll = audioScroll;
  navSnapshot.midiRow = midiRow;
  navSnapshot.midiCell = midiCell;
  navSnapshot.midiScroll = midiScroll;
  navSnapshot.masterRow = masterRow;
  navSnapshot.masterCell = masterCell;
  navSnapshot.songSetRow = songSetRow;
  navSnapshot.sysSetRow = sysSetRow;
  navSnapshot.mainRow = mainRow;
  navSnapshot.mainCol = mainCol;
  navSnapshot.songListCursor = songListCursor;
  navSnapshot.songListScroll = songListScroll;
  navSnapshot.instCol = instCol;
  navSnapshot.instListCursor = instListCursor;
  navSnapshot.instTypeCursor = instTypeCursor;
  navSnapshot.fmEditRow = fmEditRow;
  navSnapshot.fmEditCol = fmEditCol;
  navSnapshot.instEditScroll = instEditScroll;
}

FLASHMEM void inputRestoreNavSnapshot(uint8_t dirBit) {
  if (!navSnapshot.valid) return;
  navSnapshot.valid = false;

  if (navSnapshot.inMidiNoteEd && isMidiNoteEditorOpen() && !isMidiMsgModalOpen()) {
    uint8_t oppDir = 0;
    if (dirBit & BTN_UP) oppDir |= BTN_DOWN;
    if (dirBit & BTN_DOWN) oppDir |= BTN_UP;
    if (dirBit & BTN_LEFT) oppDir |= BTN_RIGHT;
    if (dirBit & BTN_RIGHT) oppDir |= BTN_LEFT;
    if (oppDir != 0) {
      midiNoteEditorDir(oppDir, false);
    }
    return;
  }

  if (currentPage() == navSnapshot.page) {
    headerCell = navSnapshot.headerCell;
    lastTopAreaRow = navSnapshot.lastTopAreaRow;
    lastTopAreaCell = navSnapshot.lastTopAreaCell;
    audioRow = navSnapshot.audioRow;
    audioCell = navSnapshot.audioCell;
    audioScroll = navSnapshot.audioScroll;
    midiRow = navSnapshot.midiRow;
    midiCell = navSnapshot.midiCell;
    midiScroll = navSnapshot.midiScroll;
    masterRow = navSnapshot.masterRow;
    masterCell = navSnapshot.masterCell;
    songSetRow = navSnapshot.songSetRow;
    sysSetRow = navSnapshot.sysSetRow;
    mainRow = navSnapshot.mainRow;
    mainCol = navSnapshot.mainCol;
    songListCursor = navSnapshot.songListCursor;
    songListScroll = navSnapshot.songListScroll;
    instCol = navSnapshot.instCol;
    instListCursor = navSnapshot.instListCursor;
    instTypeCursor = navSnapshot.instTypeCursor;
    fmEditRow = navSnapshot.fmEditRow;
    fmEditCol = navSnapshot.fmEditCol;
    instEditScroll = navSnapshot.instEditScroll;
    audioRememberTrackCursor();
    midiRememberTrackCursor();
  }
}

FLASHMEM void inputTriggerNav(uint8_t dirBit, bool withShift) {
  constexpr uint8_t DIR_MASK = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;
  dirBit &= DIR_MASK;
  if (dirBit == 0) return;
  resetBpmTapTempo();

  uint32_t ms = millis();
  if (isScreenBlanked()) {
    noteUserActivity();
    return;
  }
  noteUserActivity();
  if (isSysPlaylistPlayLocked()) {
    return;
  }
  if (isHelpOverlayOpen()) {
    int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
    int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
    if (dx != 0 && dy == 0) {
      helpOverlaySwitchPage(dx);
    } else if (dy != 0 && dx == 0) {
      helpOverlayScroll(dy);
    }
    return;
  }

  uint8_t hwNow = effectiveKeys();
  bool effShift = withShift || ((hwNow & BTN_SHIFT) != 0);
  uint8_t now = (hwNow & ~DIR_MASK) | dirBit | (effShift ? BTN_SHIFT : 0) | (midiEditHeld ? BTN_EDIT : 0);
  uint8_t pressed = dirBit;
  if (midiEditHeld) {
    midiEditUsedAsModifier = true;
  }
  if (effShift) {
    shiftUsedAsModifier = true;
  }

  if (isOverwriteConfirmModalOpen()) {
    if ((dirBit & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT))) {
      closeOverwriteConfirmModal();
      repeatDir = 0;
      shiftUsedAsModifier = true;
      return;
    }
    if (!effShift) {
      int step = ((dirBit & (BTN_DOWN | BTN_RIGHT)) ? 1 : 0) -
                 ((dirBit & (BTN_UP | BTN_LEFT)) ? 1 : 0);
      if (step != 0) overwriteConfirmModalMove(step);
    }
    return;
  }

  if (isSaveKeyboardOpen()) {
    if (!effShift) {
      handleKeyboardDir(dirBit);
    }
    return;
  }

  if (isSamplerKeyModalOpen()) {
    if (!storageIsSamplerKeyRecordingOpen() && !effShift) {
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      if (dx != 0 || dy != 0) samplerKeyModalMove(dx, dy);
    }
    return;
  }

  if (isSamplerBrowserOpen()) {
    if (!effShift) {
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      samplerBrowserMove(dy, dx);
    }
    return;
  }

  if (isSf2BrowserOpen()) {
    if (!effShift) {
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      sf2BrowserMove(dy, dx);
      uiForceRedraw();
    }
    return;
  }

  if (isInstBrowserOpen()) {
    if (!effShift) {
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      instBrowserMove(dy, dx);
      uiForceRedraw();
    }
    return;
  }

  if (isInstSaveToModalOpen()) {
    if (!effShift) {
      int step = ((dirBit & (BTN_DOWN | BTN_RIGHT)) ? 1 : 0) -
                 ((dirBit & (BTN_UP | BTN_LEFT)) ? 1 : 0);
      if (step != 0) instSaveToModalMove(step);
    }
    return;
  }

  if (isSysPresetsModalOpen()) {
    if (isSysPresetSamplerDelOpen()) {
      if ((dirBit & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT))) {
        closeSysPresetSamplerDelModal();
        repeatDir = 0;
        shiftUsedAsModifier = true;
        uiForceRedraw();
        return;
      }
      if (!(now & BTN_SHIFT)) {
        int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
        int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
        sysPresetSamplerDelMove(dx, dy);
        uiForceRedraw();
      }
      return;
    }
    if ((dirBit & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT))) {
      if (isSysPresetDeleteConfirmActive()) {
        cancelSysPresetDeleteConfirm();
        uiShowToast("", 0);
      } else {
        closeSysPresetsModal();
      }
      repeatDir = 0;
      shiftUsedAsModifier = true;
      uiForceRedraw();
      return;
    }
    if ((dirBit & BTN_RIGHT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT))) {
      repeatDir = 0;
      shiftUsedAsModifier = true;
      cancelSysPresetDeleteConfirm();
      if (isSysPresetsHeaderSelected()) {
        if (!appStartSysPresetNew()) uiShowToast("CREATE FAILED");
      } else if (instBrowserEntryCount() > 0) {
        if (!appStartSysPresetEdit()) uiShowToast("LOAD FAILED");
      }
      uiForceRedraw();
      return;
    }
    if (!(now & BTN_SHIFT)) {
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      sysPresetsMoveCursor(dx, dy, (now & BTN_OPT) != 0);
      uiForceRedraw();
    }
    return;
  }

  if (isSysPlaylistsModalOpen()) {
    handleSysPlaylistsModalInput(pressed, now, ms);
    if ((pressed & BTN_LEFT) && (now & BTN_SHIFT)) shiftUsedAsModifier = true;
    return;
  }

  if (isSysMidiMapModalOpen()) {
    handleSysMidiMapModalInput(pressed, now, ms);
    if ((pressed & (BTN_LEFT | BTN_DOWN)) && (now & BTN_SHIFT)) shiftUsedAsModifier = true;
    return;
  }

  if (isUsbSavePromptModalOpen()) {
    if (!effShift) {
      int step = ((dirBit & (BTN_DOWN | BTN_RIGHT)) ? 1 : 0) -
                 ((dirBit & (BTN_UP | BTN_LEFT)) ? 1 : 0);
      if (step != 0) usbSavePromptModalMove(step);
    }
    return;
  }

  if (isTypePresetModalOpen()) {
    if ((dirBit & BTN_LEFT) && (now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT))) {
      closeTypePresetModal();
      repeatDir = 0;
      shiftUsedAsModifier = true;
      uiForceRedraw();
      return;
    }
    if (!(now & BTN_SHIFT)) {
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      typePresetModalMove(dy, dx);
      uiForceRedraw();
    }
    return;
  }

  if (isClearTrackModalOpen() || isClearTrackModalRevealing()) {
    if (!effShift) {
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      if (dx != 0 || dy != 0) clearTrackModalMove(dx, dy);
    }
    return;
  }

  if (isMidiGenModalOpen()) {
    if ((now & BTN_EDIT) || midiEditHeld) {
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
      int delta = (dx != 0) ? dx : dy;
      if (delta != 0) midiGenModalAdjust(dx, dy, delta);
    } else if (!effShift) {
      midiGenModalDir(dirBit);
    }
    return;
  }

  if (isBounceSamplerModalOpen()) {
    if ((now & BTN_EDIT) || midiEditHeld) {
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
      bounceSamplerModalAdjust(dx, dy);
    } else if (!effShift) {
      bounceSamplerModalDir(dirBit);
    }
    return;
  }

  if (isMidiClipBrowserOpen()) {
    if (!effShift) {
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      midiClipBrowserMove(dy, dx);
      uiForceRedraw();
    }
    return;
  }

  if (trackEditIsModalOpen() || trackEditPhase() == TrackEditPhase::DuplReveal) {
    if (trackEditIsModalOpen() && !effShift) {
      trackEditModalDir(dirBit);
    }
    return;
  }

  if (isMidiPerfOverlayOpen()) {
    if (isMidiPerfSetupMode()) {
      if ((now & BTN_EDIT) || midiEditHeld) {
        editUsedAsModifier = true;
        midiEditUsedAsModifier = true;
        int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
        int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
        int delta = (dx != 0) ? dx : dy;
        if (delta != 0) midiPerfSetupAdjust(dx, dy, delta);
      } else if (!effShift) {
        midiPerfSetupDir(dirBit);
      }
    } else if ((now & BTN_PLAY) && !effShift) {
      playUsedAsModifier = true;
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
      midiPerfPlayLiveAdjust(dx, dy);
    } else {
      midiPerfHandleKeys(dirBit, 0, now, ms);
    }
    return;
  }

  if (isMidiMsgModalOpen()) {
    if (effShift && (dirBit & BTN_LEFT) &&
        !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      shiftUsedAsModifier = true;
      repeatDir = 0;
      closeMidiMsgModal(true);
      return;
    }
    if (((now & BTN_EDIT) || midiEditHeld) && !effShift && !(now & BTN_OPT)) {
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
      int delta = (dx != 0) ? dx : dy;
      if (dx != 0 || dy != 0) {
        midiMsgModalAdjust(dx, dy, delta);
      }
    } else if (!effShift && !(now & (BTN_OPT | BTN_PLAY))) {
      midiMsgModalDir(dirBit);
    }
    return;
  }

  if (isSongMidiMsgSenderListOpen()) {
    if (effShift && (dirBit & (BTN_LEFT | BTN_RIGHT | BTN_DOWN)) &&
        !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      shiftUsedAsModifier = true;
      repeatDir = 0;
      closeSongMidiMsgSender();
      if (dirBit & BTN_RIGHT) setPage(Page::Main);
      else if (dirBit & BTN_DOWN) setPage(lastRow2Page());
      return;
    }
    if (!effShift && !(now & (BTN_OPT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
      if (dx != 0 || dy != 0) {
        songMidiMsgSenderMove(dx, dy);
      }
    }
    return;
  }

  if (isMidiNoteEditorOpen()) {
    if (isMidiNoteEditorToolBarOpen()) {
      if ((now & BTN_EDIT) || midiEditHeld) {
        editUsedAsModifier = true;
        midiEditUsedAsModifier = true;
        int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
        int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
        int delta = (dx != 0) ? dx : dy;
        if (delta != 0) midiNoteEditorToolBarAdjust(delta);
      } else if (!effShift) {
        midiNoteEditorToolBarDir(dirBit);
      }
      return;
    }
    if ((now & BTN_PLAY) && !effShift && !(now & (BTN_OPT | BTN_EDIT)) && !midiEditHeld) {
      playUsedAsModifier = true;
      int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
      int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
      midiNoteEditorPlayDir(dx, dy);
      return;
    }
    if ((now & BTN_OPT) && !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY)) && !midiEditHeld) {
      if (dirBit & (BTN_LEFT | BTN_RIGHT)) {
        if (midiNavOptToggleLatch & dirBit) {
          return; // Prevent held virtual MIDI nav repeat from oscillating BASS / EXT toggles
        }
        midiNavOptToggleLatch |= (dirBit & (BTN_LEFT | BTN_RIGHT));
      }
      optUsedAsModifier = true;
      lastOptTapMs = 0;
      midiNoteEditorOptDir(dirBit);
      return;
    }
    if (((now & BTN_EDIT) || midiEditHeld) && !(now & BTN_OPT) && midiNoteEditorHasSelection()) {
      editUsedAsModifier = true;
      midiEditUsedAsModifier = true;
      midiNoteEditorMoveSelected(dirBit);
      return;
    }
    bool shiftHeld = (now & BTN_SHIFT) != 0;
    if (shiftHeld) shiftUsedAsModifier = true;
    midiNoteEditorDir(dirBit, shiftHeld);
    return;
  }

  const PageOps &ops = pageOpsFor(currentPage());
  if ((now & BTN_PLAY) && !(now & (BTN_SHIFT | BTN_OPT | BTN_EDIT))) {
    playUsedAsModifier = true;
    if (dirBit & BTN_LEFT) appStepTape(-(int32_t)(SAMPLE_RATE_HZ * 2));
    if (dirBit & BTN_RIGHT) appStepTape((int32_t)(SAMPLE_RATE_HZ * 2));
    trackEditOnPlayheadAdjusted();
  } else if ((now & BTN_SHIFT) && !(now & (BTN_OPT | BTN_EDIT))) {
    shiftUsedAsModifier = true;
    if (ops.onShiftNavigate) {
      ops.onShiftNavigate(dirBit);
    }
  } else if (now & BTN_OPT) {
    optUsedAsModifier = true;
    lastOptTapMs = 0;
    if (canOptScrubTimeline() && !(now & (BTN_SHIFT | BTN_EDIT | BTN_PLAY))) {
      if (dirBit & (BTN_LEFT | BTN_RIGHT)) {
        optHeaderHighlightCell = HDR_CELL_MS;
        int dir = (dirBit & BTN_RIGHT) ? 1 : -1;
        appStepTapeMs(dir);
        trackEditOnPlayheadAdjusted();
        if (midiNavDirHeldMask & dirBit) {
          waveOptScrubDir = dir;
          scrubHoldStartMs = ms;
          scrubLastTickMs = ms;
          scrubFracFrames = 0.0f;
        }
        uiForceRedraw();
      } else if (dirBit & (BTN_UP | BTN_DOWN)) {
        waveOptScrubDir = 0;
        bool isBeat1Zoom = (timelineZoom == ZOOM_1_BEAT);
        optHeaderHighlightCell = isBeat1Zoom ? HDR_CELL_32ND : HDR_CELL_BEAT;
        int stepDir = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
        if (stepDir != 0) {
          if (isBeat1Zoom) {
            appStepTapeBar32nd(stepDir);
          } else {
            appStepTapeBeat(stepDir, transport.tapeFrame);
          }
          trackEditOnPlayheadAdjusted();
        }
        uiForceRedraw();
      }
    }
  } else if (now & BTN_EDIT) {
    editUsedAsModifier = true;
    int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
    int dy = ((dirBit & BTN_UP) ? 1 : 0) - ((dirBit & BTN_DOWN) ? 1 : 0);
    int delta = (dx != 0) ? dx : dy;
    if (delta != 0 && ops.onOptAdjust) {
      ops.onOptAdjust(dx, dy, delta);
    }
  } else {
    int dx = ((dirBit & BTN_RIGHT) ? 1 : 0) - ((dirBit & BTN_LEFT) ? 1 : 0);
    int dy = ((dirBit & BTN_DOWN) ? 1 : 0) - ((dirBit & BTN_UP) ? 1 : 0);
    if (ops.onCursorMove) {
      ops.onCursorMove(dx, dy, dirBit);
    }
  }
}

FLASHMEM void inputSetMidiModifierHeld(uint8_t keyBit, bool held) {
  keyBit &= (BTN_OPT | BTN_SHIFT);
  if (keyBit == 0) return;
  uint8_t nextMask = held ? (uint8_t)(midiModifierMask | keyBit)
                          : (uint8_t)(midiModifierMask & ~keyBit);
  if (nextMask == midiModifierMask) return;
  midiModifierMask = nextMask;
  pollKeys();
}

FLASHMEM void inputClearMidiModifierHeld(uint8_t keyBit) {
  keyBit &= (BTN_OPT | BTN_SHIFT);
  if (keyBit == 0 || (midiModifierMask & keyBit) == 0) return;
  midiModifierMask &= ~keyBit;
  prevKeys &= ~keyBit;
  if ((keyBit & BTN_OPT) && !(board.keys() & BTN_OPT)) {
    optHeaderHighlightCell = -1;
    waveOptScrubDir = 0;
  }
  uiForceRedraw();
}

FLASHMEM void inputSetMidiNavDirHeld(uint8_t dirBit) {
  midiNavDirHeldMask = dirBit & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT);
  midiNavOptToggleLatch &= midiNavDirHeldMask;
}

FLASHMEM bool inputIsOptWaveScrubbing() {
  return waveOptScrubDir != 0;
}

FLASHMEM void inputMarkOptUsedAsModifier() {
  optUsedAsModifier = true;
  lastOptTapMs = 0;
  optSecondTapCandidate = false;
  pendingInfoBarBeatToggle = false;
}

FLASHMEM bool inputConsumeShiftForPlay() {
  if ((effectiveKeys() & BTN_SHIFT) != 0) {
    shiftUsedAsModifier = true;
    playUsedAsModifier = true;
    return true;
  }
  return false;
}

FLASHMEM void inputSetMidiEditHeld(bool held, bool usedAsMod) {
  midiEditHeld = held;
  midiEditUsedAsModifier = usedAsMod;
  uiForceRedraw();
}

FLASHMEM bool inputIsMidiEditUsedAsModifier() {
  return midiEditUsedAsModifier;
}

FLASHMEM bool inputFinishMidiEditHold() {
  bool wasUsed = midiEditUsedAsModifier;
  midiEditHeld = false;
  midiEditUsedAsModifier = false;
  if (!(effectiveKeys() & BTN_EDIT)) {
    releaseSamplerEditHold();
    scrubHoldDir = 0;
  }
  uiForceRedraw();
  return wasUsed;
}

FLASHMEM bool inputStartMidiEditHoldAction() {
  if (isScreenBlanked() || isSysPlaylistPlayLocked() || isHelpOverlayOpen()) return false;
  uint32_t ms = millis();
  uint8_t hwNow = effectiveKeys();
  if (hwNow & (BTN_SHIFT | BTN_OPT)) return false;

  if (!isOverwriteConfirmModalOpen() && !isSaveKeyboardOpen() && !isSamplerKeyModalOpen() && !isSamplerBrowserOpen() &&
      !isSf2BrowserOpen() && !isInstBrowserOpen() && !isInstSaveToModalOpen() && !isSysPresetsModalOpen() &&
      !isSysPlaylistsModalOpen() && !isSysMidiMapModalOpen() && !isUsbSavePromptModalOpen() &&
      !isTypePresetModalOpen() && !isClearTrackModalOpen() &&
      !isMidiClipBrowserOpen() && !isMidiGenModalOpen() && !isBounceSamplerModalOpen() && !trackEditIsModalOpen() &&
      trackEditPhase() != TrackEditPhase::DuplReveal && !isMidiMsgModalOpen() &&
      !isSongMidiMsgSenderListOpen() && !isMidiNoteEditorOpen() &&
      !isMidiPerfOverlayOpen()) {
    if (currentPage() == Page::InstrumentEdit &&
        !isInstMidiMapOpen() &&
        fmSynthPatch(instListCursor).type == (uint8_t)InstType::Sampler &&
        fmEditRow == SMP_ROW_KEYS) {
      triggerSamplerKeyAuditionHold(ms);
      midiEditUsedAsModifier = true;
      return true;
    }

    int scrubDir = activeTransportScrubDir();
    if (scrubDir != 0) {
      appStepTapeMs(scrubDir);
      trackEditOnPlayheadAdjusted();
      scrubHoldDir = scrubDir;
      scrubHoldStartMs = ms - 200;
      scrubLastTickMs = ms;
      scrubFracFrames = 0.0f;
      midiEditUsedAsModifier = true;
      uiForceRedraw();
      return true;
    }
  }
  return false;
}

FLASHMEM void inputTriggerMidiOptEdit() {
  uint32_t ms = millis();
  if (isScreenBlanked()) {
    noteUserActivity();
    return;
  }
  noteUserActivity();
  if (isSysPlaylistPlayLocked() || isHelpOverlayOpen()) {
    return;
  }

  if (isOverwriteConfirmModalOpen() || isSaveKeyboardOpen() || isSamplerKeyModalOpen() || isSamplerBrowserOpen() ||
      isSf2BrowserOpen() || isInstBrowserOpen() || isInstSaveToModalOpen() ||
      isUsbSavePromptModalOpen() || isTypePresetModalOpen() ||
      isClearTrackModalOpen() || isMidiClipBrowserOpen() || isBounceSamplerModalOpen() || trackEditIsModalOpen() ||
      trackEditPhase() == TrackEditPhase::DuplReveal) {
    return;
  }

  if (isMidiGenModalOpen()) {
    midiGenModalResetParam();
    return;
  }

  if (isSysPresetsModalOpen()) {
    if (isSysPresetSamplerDelOpen()) {
      return;
    }
    if (!isSysPresetsHeaderSelected() && instBrowserEntryCount() > 0) {
      setSysPresetsActionCol(SYS_PRESET_ACT_DELETE);
      triggerSysPresetDelete();
      uiForceRedraw();
    }
    return;
  }

  if (isSysPlaylistsModalOpen()) {
    handleSysPlaylistsModalInput(BTN_EDIT | BTN_OPT, BTN_EDIT | BTN_OPT, ms);
    return;
  }

  if (isSysMidiMapModalOpen()) {
    handleSysMidiMapModalInput(BTN_EDIT | BTN_OPT, BTN_EDIT | BTN_OPT, ms);
    return;
  }

  if (isMidiPerfOverlayOpen()) {
    if (isMidiPerfSetupMode()) midiPerfSetupReset();
    return;
  }

  if (isMidiMsgModalOpen()) {
    midiMsgModalResetPress();
    return;
  }

  if (isSongMidiMsgSenderListOpen()) {
    songMidiMsgSenderOptEditPress();
    return;
  }

  if (isMidiNoteEditorOpen()) {
    midiNoteEditorResetPress();
    return;
  }

  const PageOps &curOps = pageOpsFor(currentPage());
  if (curOps.onResetParam) {
    resetBpmTapTempo();
    curOps.onResetParam();
  }
}

FLASHMEM void inputTriggerMidiEditTap() {
  uint32_t ms = millis();
  if (isScreenBlanked()) {
    noteUserActivity();
    return;
  }
  noteUserActivity();
  if (isSysPlaylistPlayLocked() || isHelpOverlayOpen()) {
    return;
  }
  lastEditDownUs = micros();

  uint8_t hwNow = effectiveKeys();
  if ((hwNow & BTN_OPT) && !(hwNow & BTN_SHIFT)) {
    optUsedAsModifier = true;
    lastOptTapMs = 0;
    inputTriggerMidiOptEdit();
    return;
  }

  bool shiftHeld = (hwNow & BTN_SHIFT) != 0;
  if (shiftHeld) shiftUsedAsModifier = true;

  if (isOverwriteConfirmModalOpen()) {
    if (!shiftHeld) {
      handleOverwriteConfirmAccept();
    }
    return;
  }

  if (isSaveKeyboardOpen()) {
    handleKeyboardEditPress();
    return;
  }

  if (isSamplerKeyModalOpen()) {
    confirmSamplerKeyModalOrRecord();
    return;
  }

  if (isSamplerBrowserOpen()) {
    confirmSamplerBrowserSelection();
    return;
  }

  if (isSf2BrowserOpen()) {
    confirmSf2BrowserSelection();
    return;
  }

  if (isInstBrowserOpen()) {
    confirmInstBrowserSelection();
    return;
  }

  if (isInstSaveToModalOpen()) {
    instSaveToModalConfirm();
    return;
  }

  if (isSysPresetsModalOpen()) {
    if (isSysPresetSamplerDelOpen()) {
      if (!shiftHeld) {
        triggerSysPresetSamplerDelEdit();
        uiForceRedraw();
      }
      return;
    }
    if (!shiftHeld) {
      triggerSysPresetAction();
      uiForceRedraw();
    }
    return;
  }

  if (isSysPlaylistsModalOpen()) {
    handleSysPlaylistsModalInput(BTN_EDIT, (hwNow & ~BTN_EDIT) | BTN_EDIT, ms);
    if (isSysPlaylistsModalOpen()) {
      handleSysPlaylistsModalInput(0, hwNow & ~BTN_EDIT, ms);
    }
    return;
  }

  if (isSysMidiMapModalOpen()) {
    handleSysMidiMapModalInput(BTN_EDIT, (hwNow & ~BTN_EDIT) | BTN_EDIT, ms);
    if (isSysMidiMapModalOpen() && !isSaveKeyboardOpen()) {
      handleSysMidiMapModalInput(0, hwNow & ~BTN_EDIT, ms);
    }
    return;
  }

  if (isUsbSavePromptModalOpen()) {
    usbSavePromptModalConfirm();
    return;
  }

  if (isTypePresetModalOpen()) {
    if (!shiftHeld) {
      confirmTypePresetSelection();
    }
    return;
  }

  if (isClearTrackModalOpen() || isClearTrackModalRevealing()) {
    clearTrackModalConfirm();
    return;
  }

  if (isMidiGenModalOpen()) {
    midiGenModalEditTap();
    return;
  }

  if (isBounceSamplerModalOpen()) {
    bounceSamplerModalConfirm();
    return;
  }

  if (isMidiClipBrowserOpen()) {
    confirmMidiClipBrowserSelection();
    return;
  }

  if (trackEditIsModalOpen() || trackEditPhase() == TrackEditPhase::DuplReveal) {
    trackEditModalEditPress();
    return;
  }

  if (isMidiPerfOverlayOpen()) {
    return;
  }

  if (isMidiMsgModalOpen()) {
    if (shiftHeld) {
      midiMsgModalSendCurrentRow();
    } else {
      midiMsgModalEditPress();
    }
    return;
  }

  if (isSongMidiMsgSenderListOpen()) {
    if (!shiftHeld) {
      songMidiMsgSenderEditPress();
    }
    return;
  }

  if (isMidiNoteEditorOpen()) {
    if (!isMidiNoteEditorToolBarOpen()) {
      midiNoteEditorEditPress(shiftHeld);
    }
    return;
  }

  const PageOps &curOps = pageOpsFor(currentPage());
  if (!shiftHeld && currentPage() == Page::InstrumentEdit &&
      !isInstMidiMapOpen() &&
      fmSynthPatch(instListCursor).type == (uint8_t)InstType::Sampler &&
      fmEditRow == SMP_ROW_KEYS) {
    triggerSamplerKeyAuditionHold(ms);
    return;
  }

  if (!shiftHeld && activeTransportScrubDir() != 0) {
    appStepTapeMs(activeTransportScrubDir());
    trackEditOnPlayheadAdjusted();
    return;
  }

  if (curOps.onEditPress) {
    curOps.onEditPress(shiftHeld);
  }
}
