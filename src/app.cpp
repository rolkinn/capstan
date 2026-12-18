// app.cpp — shared application state, 9-page navigation, settings, and transport controls
#include "app.h"
#include "pages.h"
#include "page_audio.h"
#include "page_midi.h"
#include "page_song_settings.h"
#include "page_system_settings.h"
#include "page_instrument_edit.h"
#include "inst_sampler.h"
#include "inst_sf2.h"
#include "track_edit.h"
#include "midi_perf.h"
#include "midi_usb.h"
#include "ui_help.h"
#include <Arduino.h>
#include <string.h>
#include <math.h>

m8::Board board;
float bpm = DEFAULT_BPM;

static Page activePage = Page::Audio;
static Page prevRow1Page = Page::SongSettings;
static Page prevRow2Page = Page::Audio;
int headerCell = 0;
int lastTopAreaRow = TRANSPORT_ROW;
int lastTopAreaCell = 0;
int audioRow = 0, audioCell = AUD_CELL_WAVE, audioScroll = 0;
int midiRow = 0, midiCell = MID_CELL_WAVE, midiScroll = 0;
uint8_t timelineZoom = ZOOM_16_BARS;
static uint8_t curAudioParamMode = AUD_PMODE_MIX;
static bool lastAudioParamRightCol = false;

FLASHMEM void syncAudioScroll() {
  if (audioRow >= 0 && audioRow < TRACK_ROWS) {
    if (audioRow < audioScroll) {
      audioScroll = audioRow;
    } else if (audioRow >= audioScroll + VISIBLE_TRACK_ROWS) {
      audioScroll = audioRow - VISIBLE_TRACK_ROWS + 1;
    }
  }
  audioScroll = constrain(audioScroll, 0, max(0, TRACK_ROWS - VISIBLE_TRACK_ROWS));
}

FLASHMEM void syncMidiScroll() {
  if (midiRow >= 0 && midiRow < TRACK_ROWS) {
    if (midiRow < midiScroll) {
      midiScroll = midiRow;
    } else if (midiRow >= midiScroll + VISIBLE_TRACK_ROWS) {
      midiScroll = midiRow - VISIBLE_TRACK_ROWS + 1;
    }
  }
  midiScroll = constrain(midiScroll, 0, max(0, TRACK_ROWS - VISIBLE_TRACK_ROWS));
}

FLASHMEM void cycleTimelineZoom() {
  timelineZoom = (uint8_t)((timelineZoom + 1) % TIMELINE_ZOOM_COUNT);
  PROGMEM static const char *const ZOOM_NAMES[TIMELINE_ZOOM_COUNT] = {
    "ZOOM: 1 BEAT",
    "ZOOM: 4 BARS",
    "ZOOM: 16 BARS",
    "ZOOM: 32 BARS",
    "ZOOM: FULL"
  };
  uiShowToast(ZOOM_NAMES[timelineZoom]);
  uiForceRedraw();
}

AudioParamMode audioParamMode() {
  return (AudioParamMode)curAudioParamMode;
}

FLASHMEM void setAudioParamMode(AudioParamMode mode) {
  uint8_t m = (uint8_t)constrain((int)mode, 0, (int)AUD_PMODE_COUNT - 1);
  curAudioParamMode = m;
  lastAudioParamRightCol = false;
  if (m == AUD_PMODE_COMP && audioRow >= 0 && audioRow < TRACK_ROWS && audioCell == AUD_CELL_PAN) {
    audioCell = AUD_CELL_VOL;
  }
}

FLASHMEM void noteAudioParamCursorCol(int cell) {
  if (curAudioParamMode != AUD_PMODE_COMP) {
    lastAudioParamRightCol = (cell == AUD_CELL_PAN);
  } else if (cell != AUD_CELL_VOL && cell != AUD_CELL_PAN) {
    lastAudioParamRightCol = false;
  }
}

FLASHMEM void cycleAudioParamMode() {
  if (curAudioParamMode != AUD_PMODE_COMP && audioRow >= 0 && audioRow < TRACK_ROWS) {
    lastAudioParamRightCol = (audioCell == AUD_CELL_PAN);
  }
  curAudioParamMode = (uint8_t)((curAudioParamMode + 1u) % AUD_PMODE_COUNT);
  if (audioRow >= 0 && audioRow < TRACK_ROWS) {
    if (curAudioParamMode == AUD_PMODE_COMP) {
      if (audioCell == AUD_CELL_PAN) {
        audioCell = AUD_CELL_VOL;
      }
    } else if (curAudioParamMode == AUD_PMODE_MIX) {
      audioCell = lastAudioParamRightCol ? AUD_CELL_PAN : AUD_CELL_VOL;
    }
    audioRememberTrackCursor();
  }
  PROGMEM static const char *const PMODE_NAMES[AUD_PMODE_COUNT] = {
    "VOL / PAN",
    "DRIVE / CHORUS",
    "DELAY / D.FB",
    "REVERB / TAPE",
    "COMP"
  };
  uiShowToast(PMODE_NAMES[curAudioParamMode]);
  uiForceRedraw();
}

FLASHMEM bool isHeaderRowSelected() {
  if (activePage == Page::Audio) return audioRow == HEADER_ROW;
  if (activePage == Page::Midi) return midiRow == HEADER_ROW;
  if (activePage == Page::Master) return masterRow == HEADER_ROW;
  return false;
}

FLASHMEM bool isPunchOrLoopWindowActive() {
  const SongSettings &ps = songSettings();
  return ps.punchEnabled || ps.loopEnabled;
}

static bool punchBarBeatMode = false;
static bool infoPunchWindowOpen = true;

FLASHMEM bool isInfoPunchWindowVisible() {
  return infoPunchWindowOpen;
}

FLASHMEM void setInfoPunchWindowVisible(bool visible) {
  infoPunchWindowOpen = visible;
  clampInfoCellSelection();
}

FLASHMEM void syncInfoPunchWindowFromSettings() {
  infoPunchWindowOpen = true;
  clampInfoCellSelection();
}

FLASHMEM void onInfoPunchOrLoopToggled(bool enabledNow) {
  if (enabledNow) {
    infoPunchWindowOpen = true;
  }
  clampInfoCellSelection();
}

FLASHMEM void toggleInfoPunchWindow() {
  const int perBox = punchBarBeatMode ? 5 : 3;
  const bool nextOpen = !infoPunchWindowOpen;
  auto remapCell = [&](int &cell) FLASHMEM {
    if (nextOpen) {
      cell = (cell >= 2) ? perBox : 0;
    } else {
      cell = (cell >= perBox) ? 2 : 0;
    }
  };
  if (audioRow == INFO_ROW) remapCell(audioCell);
  if (midiRow == INFO_ROW) remapCell(midiCell);
  if (masterRow == MASTER_ROW_INFO) remapCell(masterCell);
  if (lastTopAreaRow == INFO_ROW) remapCell(lastTopAreaCell);
  infoPunchWindowOpen = nextOpen;
  clampInfoCellSelection();
  uiForceRedraw();
}

FLASHMEM bool isPunchBarBeatMode() {
  return punchBarBeatMode;
}

FLASHMEM int activeInfoCellCount() {
  if (!infoPunchWindowOpen) return INFO_CELL_COUNT;
  return punchBarBeatMode ? PUNCH_INFO_BAR_CELL_COUNT : PUNCH_INFO_TIME_CELL_COUNT;
}

FLASHMEM void togglePunchBarBeatMode() {
  int oldPerBox = punchBarBeatMode ? 5 : 3;
  punchBarBeatMode = !punchBarBeatMode;
  int newPerBox = punchBarBeatMode ? 5 : 3;

  auto remapCell = [&](int &cell) FLASHMEM {
    int box = (cell >= oldPerBox) ? 1 : 0;
    cell = box * newPerBox;
  };
  if (audioRow == INFO_ROW) remapCell(audioCell);
  if (midiRow == INFO_ROW) remapCell(midiCell);
  if (masterRow == MASTER_ROW_INFO) remapCell(masterCell);
  if (lastTopAreaRow == INFO_ROW) remapCell(lastTopAreaCell);
  clampInfoCellSelection();
  uiForceRedraw();
}

FLASHMEM void clampInfoCellSelection() {
  int maxCell = activeInfoCellCount() - 1;
  if (audioRow == INFO_ROW) audioCell = constrain(audioCell, 0, maxCell);
  if (midiRow == INFO_ROW) midiCell = constrain(midiCell, 0, maxCell);
  if (masterRow == MASTER_ROW_INFO) masterCell = constrain(masterCell, 0, maxCell);
  if (lastTopAreaRow == INFO_ROW) lastTopAreaCell = constrain(lastTopAreaCell, 0, maxCell);
}
int masterRow = MASTER_ROW_TRK_PARAM1, masterCell = 0;
static bool masterMidiMode = false;
static bool masterBottomEqMode = false;
static int lastArmedAudioTrack = 0;
static int lastArmedMidiTrack = 0;
static bool lastArmedIsMidi = false;

bool isMasterMidiMode() {
  return masterMidiMode;
}

FLASHMEM void toggleMasterTrackMode() {
  masterMidiMode = !masterMidiMode;
  lastArmedIsMidi = masterMidiMode;
  uiForceRedraw();
}

bool isMasterBottomEqMode() {
  return masterBottomEqMode;
}

FLASHMEM void setMasterBottomEqMode(bool eqMode) {
  masterBottomEqMode = eqMode;
}

FLASHMEM void toggleMasterBottomEqMode() {
  masterBottomEqMode = !masterBottomEqMode;
  uiForceRedraw();
}
int songSetRow = 0;
int sysSetRow = 0;
int mainRow = MAIN_ROW_SESSION, mainCol = MAIN_SESS_SAVE;
int songListCursor = 0;
int songListScroll = 0;

int instCol = 0;
int instListCursor = 0;
int instTypeCursor = 0;
int fmEditRow = FM_ROW_OP1_MAIN, fmEditCol = 1, instEditScroll = 0; // default focus on Op1 Ratio

FLASHMEM int instGenBaseRow() {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const InstType iType = (InstType)fmSynthPatch(instIdx).type;
  if (iType == InstType::Sampler) {
    return SMP_ROW_AMP;
  }
  if (iType == InstType::SoundFont) {
    return 4 + sf2PresetModRowCount(instIdx) + sf2InstModRowCount(instIdx);
  }
  return INST_GEN_ROW_AMP;
}

FLASHMEM int instEditRowCount() {
  return instGenBaseRow() + INST_GEN_ROW_COUNT;
}

FLASHMEM int fmRowColCount(int row) {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const FmPatch &p = fmSynthPatch(instIdx);
  InstType iType = (InstType)p.type;
  if (row == FM_ROW_HEADER) {
    return INST_HDR_COL_COUNT;
  }
  const int genBase = instGenBaseRow();
  if (row == genBase + INST_GEN_OFF_LEVEL) {
    return 1;
  }
  if (row == genBase + INST_GEN_OFF_FX) {
    return INST_FX_COUNT;
  }
  if (row == genBase + INST_GEN_OFF_FILTER) {
    return INST_FLT_COL_COUNT;
  }
  if (row >= genBase) {
    return INST_ENV_COUNT;
  }
  if (iType == InstType::Sampler) {
    return (row == SMP_ROW_PRESS) ? 1 : SAMPLER_NUM_KEYS;
  }
  if (iType == InstType::PhaseDist) {
    return (row == 3) ? 3 : 6;
  }
  if (iType == InstType::NoiseDrone) {
    return (row == 3) ? 6 : 5;
  }
  if (iType == InstType::SoundFont) {
    if (row == 3) return 6;
    if (row >= 4) {
      const int pRows = sf2PresetModRowCount(instIdx);
      if (row < 4 + pRows) {
        int pCnt = sf2PresetModCount(instIdx);
        if (pCnt <= 0) return 1;
        return constrain(pCnt - (row - 4) * SF2_MOD_COLS_PER_ROW, 1, SF2_MOD_COLS_PER_ROW);
      }
      int iCnt = sf2InstModCount(instIdx);
      if (iCnt <= 0) return 1;
      return constrain(iCnt - (row - (4 + pRows)) * SF2_MOD_COLS_PER_ROW, 1, SF2_MOD_COLS_PER_ROW);
    }
    return 1;
  }
  if (row == FM_ROW_ALGO) return 1;
  return 4;
}

FLASHMEM bool instEditRowStartsSection(int rowIdx) {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const InstType iType = (InstType)fmSynthPatch(instIdx).type;
  if (iType != InstType::SoundFont) return true;
  const int pRows = sf2PresetModRowCount(instIdx);
  const int genBase = 4 + pRows + sf2InstModRowCount(instIdx);
  if (rowIdx < 4 || rowIdx >= genBase) return true;
  return (rowIdx == 4) || (rowIdx == 4 + pRows);
}

FLASHMEM int instEditVisibleBodyRowsFrom(int startBodyIdx) {
  const int totalRows = instEditRowCount();
  const int maxBodyIdx = totalRows - 2; // bodyIdx = rowIdx - 1 (0 .. totalRows - 2)
  if (startBodyIdx < 0 || startBodyIdx > maxBodyIdx) return 0;

  int curY = INST_EDIT_VIEWPORT_TOP_Y;
  int count = 0;
  for (int b = startBodyIdx; b <= maxBodyIdx && count < INST_EDIT_MAX_VIS_BODY_ROWS; b++) {
    const int rowIdx = 1 + b;
    const bool hasHdr = instEditRowStartsSection(rowIdx);
    const int gapY = (count == 0) ? 0 : (hasHdr ? SY(10) : SY(4));
    const int titleH = hasHdr ? SY(12) : 0;
    const int nextBottom = curY + gapY + titleH + SY(34);
    if (count > 0 && nextBottom > INST_EDIT_VIEWPORT_BOTTOM_Y) {
      break;
    }
    curY = nextBottom;
    count++;
  }
  return count;
}

FLASHMEM void syncInstEditScroll() {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const InstType iType = (InstType)fmSynthPatch(instIdx).type;
  const int rowCount = instEditRowCount();
  fmEditRow = constrain(fmEditRow, 0, rowCount - 1);
  if (iType == InstType::Sampler) {
    if (fmEditRow < SMP_ROW_AMP) {
      instEditScroll = 0;
      return;
    }
    int genIdx = fmEditRow - SMP_ROW_AMP; // 0..4 (AMP, FILTER, FLT, FX, LEVEL)
    int genScroll = max(0, instEditScroll - 1);
    if (genIdx < genScroll) {
      genScroll = genIdx;
    } else if (genIdx >= genScroll + 3) {
      genScroll = genIdx - 3 + 1;
    }
    instEditScroll = 1 + constrain(genScroll, 0, INST_GEN_ROW_COUNT - 3);
    return;
  }
  if (iType == InstType::Fm2Op) {
    if (fmEditRow == FM_ROW_HEADER) {
      instEditScroll = 0;
      return;
    }
    int bodyIdx = fmEditRow - 1;
    if (bodyIdx < instEditScroll) {
      instEditScroll = bodyIdx;
    } else if (bodyIdx >= instEditScroll + 3) {
      instEditScroll = bodyIdx - 3 + 1;
    }
    instEditScroll = constrain(instEditScroll, 0, max(0, (rowCount - 1) - 3));
    return;
  }
  if (fmEditRow == FM_ROW_HEADER) {
    instEditScroll = 0;
    return;
  }
  const int maxBodyIdx = max(0, rowCount - 2);
  int maxScroll = maxBodyIdx;
  while (maxScroll > 0 && (maxScroll - 1) + instEditVisibleBodyRowsFrom(maxScroll - 1) > maxBodyIdx) {
    maxScroll--;
  }
  instEditScroll = constrain(instEditScroll, 0, maxScroll);

  const int bodyIdx = fmEditRow - 1;
  if (bodyIdx < instEditScroll) {
    instEditScroll = bodyIdx;
  } else {
    while (instEditScroll < maxScroll &&
           bodyIdx >= instEditScroll + instEditVisibleBodyRowsFrom(instEditScroll)) {
      instEditScroll++;
    }
  }
  instEditScroll = constrain(instEditScroll, 0, maxScroll);
}

char saveKeyboardBuf[MAX_SAMPLE_REC_NAME_LEN + 1] = "SONG_001";
int saveKeyboardRow = KB_BTN_ROW;
int saveKeyboardCol = 0;
static bool saveKeyboardActive = false;
static KeyboardTarget kbTarget = KeyboardTarget::Song;

static bool clearTrackModalActive = false;
static bool clearTrackModalReveal = false;
static uint32_t clearTrackModalRevealUntilMs = 0;
static int clearTrackModalRowIdx = 0;    // 0 = CLEAR, 1 = RTZ/SEEK IN/SEEK OUT, 2 = PUNCH/LOOP/SET IN/SET OUT
static int clearTrackModalCursorIdx = 0; // Row 0: Audio 0=YES; MIDI 0=ALL, 1=NOTES, 2=CC/PB
static int8_t clearTrackConfirmCol = -1; // -1 = none, 0..2 = armed Row 0 "SURE?" column
static uint32_t clearTrackConfirmUntilMs = 0;
static Page clearTrackModalPageVal = Page::Audio;
static int clearTrackModalTrackIdx = 0;
static constexpr uint32_t CLEAR_MODAL_REVEAL_MS = 420;

static bool instSaveToModalActive = false;
static int instSaveToModalCursorIdx = 0; // 0 = SONG, 1 = PRESET
static Page presetEditSavedRow2Page = Page::Audio;

static bool overwriteConfirmActive = false;
static uint8_t overwriteConfirmCursorIdx = 1; // 0 = YES, 1 = NO (defaults to safe NO)
static OverwriteSource overwriteConfirmSrc = OverwriteSource::SaveKeyboard;
static char overwriteConfirmLbl[28] = "";

static bool deleteConfirmPending = false;
static uint8_t deleteConfirmAct = MAIN_ROW_ACT_DELETE;
static int deleteConfirmIdx = -1;
static uint32_t deleteConfirmUntilMs = 0;

static SongSettings songCfg;
static SystemSettings sysCfg;

Page currentPage() { return activePage; }
FLASHMEM Page lastRow1Page() { return prevRow1Page; }
FLASHMEM Page lastRow2Page() { return prevRow2Page; }

FLASHMEM void syncInstListCursor() {
  instListCursor = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
}

FLASHMEM void setPage(Page p) {
  if (activePage == p) return;
  const Page prevPage = activePage;
  const bool inPresetEdit = isPresetEditSessionActive();
  const bool keepPresetEdit = inPresetEdit && (p == Page::InstrumentType || p == Page::InstrumentEdit);
  if (prevPage == Page::Audio) {
    audioRememberTrackCursor();
  } else if (prevPage == Page::Midi) {
    midiRememberTrackCursor();
  }
  saveKeyboardActive = false;
  storageDiscardPendingSamplerKeyRecord();
  clearTrackModalActive = false;
  clearTrackModalReveal = false;
  clearTrackConfirmCol = -1;
  instSaveToModalActive = false;
  overwriteConfirmActive = false;
  deleteConfirmPending = false;
  closeSamplerBrowser();
  closeSf2Browser();
  closeSamplerKeyModal();
  closeInstBrowser();
  closeSysPresetsModal();
  closeSysPlaylistsModal();
  closeSysMidiMapModal();
  closeUsbSavePromptModal();
  closeTypePresetModal();
  closeMidiNoteEditor();
  closeMidiPerfOverlay(false);
  closeHelpOverlay();
  closeSongTuner();
  closeSongInputFx();
  closeSongExportSpeedModal();
  closeSongMidiMsgSender();
  trackEditReset();
  wavPreviewStop();
  instPreviewCancelAndRestore();
  if (inPresetEdit && !keepPresetEdit) {
    endPresetEditSession();
    prevRow2Page = presetEditSavedRow2Page;
  }
  if (p == Page::SystemSettings || p == Page::SongSettings || p == Page::Main) {
    prevRow1Page = p;
  } else if (!keepPresetEdit &&
             (p == Page::Audio || p == Page::Midi || p == Page::Instruments ||
              p == Page::InstrumentType || p == Page::InstrumentEdit)) {
    prevRow2Page = p;
  }
  if (p == Page::Audio && prevPage != Page::Midi) {
    audioRestoreLastTrackCursor();
  } else if (p == Page::Midi && prevPage != Page::Audio) {
    midiRestoreLastTrackCursor();
  }
  activePage = p;
  const PageOps &ops = pageOpsFor(p);
  if (ops.onEnter) {
    ops.onEnter();
  }
  uiGeneration++;
}

FLASHMEM bool isSaveKeyboardOpen() {
  return saveKeyboardActive;
}

FLASHMEM KeyboardTarget saveKeyboardTarget() {
  return kbTarget;
}

FLASHMEM int saveKeyboardMaxLen() {
  return (kbTarget == KeyboardTarget::SamplerRecord) ? MAX_SAMPLE_REC_NAME_LEN : MAX_SONG_NAME_LEN;
}

FLASHMEM static void openKeyboardModal(KeyboardTarget target, const char *initialText, bool startInGrid) {
  if (target != KeyboardTarget::SamplerRecord) {
    storageDiscardPendingSamplerKeyRecord();
  }
  deleteConfirmPending = false;
  instSaveToModalActive = false;
  overwriteConfirmActive = false;
  closeSamplerBrowser();
  closeSf2Browser();
  closeSamplerKeyModal();
  closeInstBrowser();
  closeSysPresetsModal();
  closeSysPlaylistsModal();
  closeSysMidiMapModal();
  closeUsbSavePromptModal();
  closeTypePresetModal();
  kbTarget = target;
  snprintf(saveKeyboardBuf, sizeof(saveKeyboardBuf), "%s", initialText ? initialText : "");
  saveKeyboardBuf[saveKeyboardMaxLen()] = '\0';
  saveKeyboardRow = startInGrid ? 0 : KB_BTN_ROW;
  saveKeyboardCol = 0;
  saveKeyboardActive = true;
  uiForceRedraw();
}

FLASHMEM void openSaveKeyboard(bool startInGrid) {
  openKeyboardModal(KeyboardTarget::Song, currentSongName(), startInGrid);
}

FLASHMEM void openInstrumentKeyboard(int instIdx, bool startInGrid) {
  instListCursor = constrain(instIdx, 0, NUM_INSTRUMENTS - 1);
  openKeyboardModal(KeyboardTarget::Instrument, fmSynthPatch(instListCursor).name, startInGrid);
}

FLASHMEM void openPlaylistKeyboard(bool isRename, const char *initialText, bool startInGrid) {
  storageDiscardPendingSamplerKeyRecord();
  deleteConfirmPending = false;
  instSaveToModalActive = false;
  overwriteConfirmActive = false;
  closeSamplerBrowser();
  closeSf2Browser();
  closeSamplerKeyModal();
  closeInstBrowser();
  closeSysPresetsModal();
  closeUsbSavePromptModal();
  closeTypePresetModal();
  kbTarget = isRename ? KeyboardTarget::PlaylistRename : KeyboardTarget::PlaylistNew;
  snprintf(saveKeyboardBuf, sizeof(saveKeyboardBuf), "%s", initialText ? initialText : "");
  saveKeyboardBuf[saveKeyboardMaxLen()] = '\0';
  saveKeyboardRow = startInGrid ? 0 : KB_BTN_ROW;
  saveKeyboardCol = 0;
  saveKeyboardActive = true;
  uiForceRedraw();
}

FLASHMEM void openSamplerRecKeyboard(const char *initialText, bool startInGrid) {
  openKeyboardModal(KeyboardTarget::SamplerRecord, initialText, startInGrid);
  inputSwallowModalKeys();
}

FLASHMEM void openMidiMapPresetKeyboard(const char *initialText, bool startInGrid) {
  storageDiscardPendingSamplerKeyRecord();
  deleteConfirmPending = false;
  instSaveToModalActive = false;
  overwriteConfirmActive = false;
  closeSamplerBrowser();
  closeSf2Browser();
  closeSamplerKeyModal();
  closeInstBrowser();
  closeSysPresetsModal();
  closeSysPlaylistsModal();
  closeUsbSavePromptModal();
  closeTypePresetModal();
  kbTarget = KeyboardTarget::MidiMapPreset;
  snprintf(saveKeyboardBuf, sizeof(saveKeyboardBuf), "%s", initialText ? initialText : "");
  saveKeyboardBuf[saveKeyboardMaxLen()] = '\0';
  saveKeyboardRow = startInGrid ? 0 : KB_BTN_ROW;
  saveKeyboardCol = 0;
  saveKeyboardActive = true;
  uiForceRedraw();
}

FLASHMEM void openMidiMsgPresetKeyboard(const char *initialText, bool startInGrid) {
  openKeyboardModal(KeyboardTarget::MidiMsgPreset, initialText, startInGrid);
}

FLASHMEM void closeSaveKeyboard() {
  overwriteConfirmActive = false;
  if (!saveKeyboardActive) return;
  saveKeyboardActive = false;
  storageDiscardPendingSamplerKeyRecord();
  uiForceRedraw();
}

FLASHMEM static void startTransportConfirmed(bool useCountInAndThresh) {
  flushMidiPendingWaveEdit();
  if (anyTrackArmed()) {
    appEnsureValidRecordingSpeed();
  }
  bool waitAudio = false;
  bool waitMidi = false;
  if (useCountInAndThresh) {
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      const AudioRecSrc src = tracks[t].recSrc;
      const bool isAudioTrackStem = (src >= AudioRecSrc::Audio1 && src <= AudioRecSrc::Audio8);
      if (tracks[t].armMode != ArmMode::Off &&
          src != AudioRecSrc::Off &&
          !isAudioTrackStem &&
          tracks[t].trigMode == TrigMode::Threshold) {
        waitAudio = true;
        break;
      }
    }
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      if (midiTracks[t].armMode != ArmMode::Off &&
          midiTracks[t].trigMode == TrigMode::Threshold &&
          midiTracks[t].inChannel != MIDI_IN_OFF) {
        waitMidi = true;
        break;
      }
    }
  }
  bool useCountIn = useCountInAndThresh && anyTrackArmed() && !waitAudio && !waitMidi && (songCfg.countInBeats > 0);
  storageStartTransport(useCountIn, waitAudio, waitMidi);
}

FLASHMEM bool isClearTrackModalOpen() {
  return clearTrackModalActive;
}

FLASHMEM bool isInstSaveToModalOpen() {
  return instSaveToModalActive;
}

FLASHMEM int instSaveToModalCursor() {
  return instSaveToModalCursorIdx;
}

FLASHMEM void openInstSaveToModal() {
  saveKeyboardActive = false;
  overwriteConfirmActive = false;
  closeSamplerBrowser();
  closeSf2Browser();
  closeSamplerKeyModal();
  closeInstBrowser();
  instSaveToModalCursorIdx = (isPresetEditSessionActive() && !isPresetEditSongMode()) ? 1 : 0;
  instSaveToModalActive = true;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void closeInstSaveToModal() {
  overwriteConfirmActive = false;
  if (!instSaveToModalActive) return;
  instSaveToModalActive = false;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void instSaveToModalMove(int delta) {
  if (!instSaveToModalActive || delta == 0) return;
  instSaveToModalCursorIdx = (instSaveToModalCursorIdx + delta + 2) % 2;
  uiForceRedraw();
}

FLASHMEM bool instSaveToModalExecuteSave() {
  if (!instSaveToModalActive) return false;
  int choice = instSaveToModalCursorIdx;
  instSaveToModalActive = false;
  overwriteConfirmActive = false;
  inputSwallowModalKeys();
  int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  bool ok = false;
  if (choice == 0) {
    ok = fmSynthSaveInstrumentToSong(instIdx);
    if (ok) {
      if (isPresetEditSessionActive()) {
        setPresetEditFocusName(fmSynthPatch(instIdx).name);
      } else {
        saveSessionWhenIdle();
      }
      uiShowToast("SAVED TO SONG");
    } else {
      uiShowToast("SAVE FAILED");
    }
  } else {
    ok = fmSynthSaveInstrumentPreset(instIdx);
    if (ok) {
      if (isPresetEditSessionActive()) {
        setPresetEditFocusName(fmSynthPatch(instIdx).name);
      } else if ((InstType)fmSynthPatch(instIdx).type == InstType::Sampler) {
        saveSessionWhenIdle();
      }
      uiShowToast("SAVED TO PRESETS");
    } else {
      uiShowToast("SAVE PRST FAILED");
    }
  }
  uiForceRedraw();
  return ok;
}

FLASHMEM bool instSaveToModalConfirm() {
  if (!instSaveToModalActive) return false;
  int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  bool toSong = (instSaveToModalCursorIdx == 0);
  char existLbl[28] = {};
  if (fmSynthInstrumentSaveTargetExists(instIdx, toSong, existLbl, sizeof(existLbl))) {
    openOverwriteConfirmModal(OverwriteSource::InstSaveTo, existLbl);
    inputSwallowModalKeys();
    return false;
  }
  return instSaveToModalExecuteSave();
}

FLASHMEM bool isOverwriteConfirmModalOpen() {
  return overwriteConfirmActive;
}

FLASHMEM int overwriteConfirmModalCursor() {
  return (int)overwriteConfirmCursorIdx;
}

FLASHMEM OverwriteSource overwriteConfirmModalSource() {
  return overwriteConfirmSrc;
}

FLASHMEM const char *overwriteConfirmModalLabel() {
  return overwriteConfirmLbl;
}

FLASHMEM void openOverwriteConfirmModal(OverwriteSource src, const char *label) {
  overwriteConfirmSrc = src;
  overwriteConfirmCursorIdx = 1; // Default to safe "NO"
  snprintf(overwriteConfirmLbl, sizeof(overwriteConfirmLbl), "%s", label ? label : "");
  overwriteConfirmActive = true;
  uiForceRedraw();
}

FLASHMEM void closeOverwriteConfirmModal() {
  if (!overwriteConfirmActive) return;
  overwriteConfirmActive = false;
  uiForceRedraw();
}

FLASHMEM void overwriteConfirmModalMove(int delta) {
  if (!overwriteConfirmActive || delta == 0) return;
  overwriteConfirmCursorIdx = (uint8_t)(((int)overwriteConfirmCursorIdx + delta + 2) % 2);
  uiForceRedraw();
}

FLASHMEM bool appStartSysPresetEdit() {
  Page savedRow2 = prevRow2Page;
  int slot = 0;
  if (!beginSysPresetEditSession(slot)) return false;
  presetEditSavedRow2Page = savedRow2;
  instListCursor = slot;
  InstType loadedType = (InstType)fmSynthPatch(slot).type;
  fmEditRow = (loadedType == InstType::Sampler) ? SMP_ROW_KEYS
            : (loadedType == InstType::Fm2Op)   ? FM_ROW_OP1_MAIN
                                                : 1;
  fmEditCol = 0;
  instEditScroll = 0;
  syncInstEditScroll();
  setPage(Page::InstrumentEdit);
  inputSwallowModalKeys();
  return true;
}

FLASHMEM bool appStartSysPresetNew() {
  Page savedRow2 = prevRow2Page;
  int slot = 0;
  if (!beginSysPresetNewSession(slot)) return false;
  presetEditSavedRow2Page = savedRow2;
  instListCursor = slot;
  instTypeCursor = INST_TYPE_ROW_FIRST_ENG;
  setPage(Page::InstrumentType);
  inputSwallowModalKeys();
  return true;
}

FLASHMEM void appReturnFromPresetEditSession() {
  if (!isPresetEditSessionActive()) {
    setPage(Page::Instruments);
    return;
  }
  const bool songMode = isPresetEditSongMode();
  char focusName[MAX_SONG_NAME_LEN + 1];
  snprintf(focusName, sizeof(focusName), "%s", presetEditFocusName());
  endPresetEditSession();
  prevRow2Page = presetEditSavedRow2Page;
  const Page targetPage = songMode ? Page::SongSettings : Page::SystemSettings;
  if (songMode) {
    songSetRow = PSET_SAVED_INST;
  } else {
    sysSetRow = SSET_INST_PRESETS;
  }
  if (activePage != targetPage) {
    setPage(targetPage);
  }
  invalidateSysPresetsModalCache();
  openSysPresetsModal(songMode, focusName[0] ? focusName : nullptr);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM bool isClearTrackModalRevealing() {
  return clearTrackModalReveal;
}

FLASHMEM int clearTrackModalRow() {
  return clearTrackModalRowIdx;
}

FLASHMEM int clearTrackModalCursor() {
  return clearTrackModalCursorIdx;
}

FLASHMEM int clearTrackModalConfirmCol() {
  if (!clearTrackModalActive || clearTrackConfirmCol < 0) return -1;
  if ((int32_t)(clearTrackConfirmUntilMs - millis()) <= 0) {
    clearTrackConfirmCol = -1;
    return -1;
  }
  return (int)clearTrackConfirmCol;
}

FLASHMEM void cancelClearTrackModalConfirm() {
  clearTrackConfirmCol = -1;
}

FLASHMEM Page clearTrackModalPage() {
  return clearTrackModalPageVal;
}

FLASHMEM int clearTrackModalTrack() {
  return clearTrackModalTrackIdx;
}

FLASHMEM static int clearTrackModalRowCols(int row, Page pg) {
  if (row == 0) return (pg == Page::Midi) ? 3 : 2;
  if (row == 1) return 3;
  return 4;
}

FLASHMEM void openClearTrackModal(Page page, int track) {
  deleteConfirmPending = false;
  saveKeyboardActive = false;
  clearTrackModalPageVal = page;
  clearTrackModalTrackIdx = constrain(track, 0, TRACK_ROWS - 1);
  clearTrackModalRowIdx = 0;
  clearTrackModalCursorIdx = (page == Page::Audio)
                                 ? (looper::storageCanUndoTapePass(clearTrackModalTrackIdx) ? 0 : 1)
                                 : 0; // Audio: 0 = UNDO/REDO PASS, 1 = CLEAR; MIDI: 0 = ALL, 1 = NOTES, 2 = CC/PB
  clearTrackConfirmCol = -1;
  clearTrackModalReveal = false;
  clearTrackModalActive = true;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void closeClearTrackModal() {
  if (!clearTrackModalActive && !clearTrackModalReveal) return;
  clearTrackConfirmCol = -1;
  clearTrackModalActive = false;
  clearTrackModalReveal = false;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void clearTrackModalMove(int dx, int dy) {
  if (clearTrackModalReveal) {
    clearTrackModalReveal = false;
    clearTrackModalActive = true;
    uiForceRedraw();
  }
  if (!clearTrackModalActive || (dx == 0 && dy == 0)) return;
  clearTrackConfirmCol = -1;
  if (dy != 0) {
    clearTrackModalRowIdx = (clearTrackModalRowIdx + dy + 3) % 3;
    int cols = clearTrackModalRowCols(clearTrackModalRowIdx, clearTrackModalPageVal);
    clearTrackModalCursorIdx = constrain(clearTrackModalCursorIdx, 0, cols - 1);
  }
  if (dx != 0) {
    int cols = clearTrackModalRowCols(clearTrackModalRowIdx, clearTrackModalPageVal);
    clearTrackModalCursorIdx = (clearTrackModalCursorIdx + dx + cols) % cols;
  }
  uiForceRedraw();
}

FLASHMEM void clearTrackModalTick() {
  if (clearTrackModalReveal) {
    if ((int32_t)(millis() - clearTrackModalRevealUntilMs) >= 0) {
      clearTrackModalReveal = false;
      clearTrackModalActive = true;
      uiForceRedraw();
    }
  }
  if (clearTrackConfirmCol >= 0 && (int32_t)(clearTrackConfirmUntilMs - millis()) <= 0) {
    clearTrackConfirmCol = -1;
    uiForceRedraw();
  }
}

FLASHMEM void clearTrackModalConfirm() {
  if (clearTrackModalReveal) {
    clearTrackModalReveal = false;
    clearTrackModalActive = true;
    inputSwallowModalKeys();
    uiForceRedraw();
    return;
  }
  if (!clearTrackModalActive) return;
  int row = constrain(clearTrackModalRowIdx, 0, 2);
  Page pg = clearTrackModalPageVal;
  int cols = clearTrackModalRowCols(row, pg);
  int choice = constrain(clearTrackModalCursorIdx, 0, cols - 1);
  int trk = clearTrackModalTrackIdx;

  if (row == 0) {
    if (pg == Page::Audio && choice == 0) {
      if (!looper::storageCanUndoTapePass(trk)) {
        uiShowToast("NO PASS TO UNDO");
        uiForceRedraw();
        return;
      }
      if (looper::recording.mode != looper::Recording::Idle) {
        uiShowToast("FINISH REC FIRST");
        uiForceRedraw();
        return;
      }
      clearTrackConfirmCol = -1;
      clearTrackModalActive = false;
      clearTrackModalReveal = false;
      inputSwallowModalKeys();
      bool ok = looper::storageToggleUndoLastTapePass(trk);
      if (!ok) {
        uiShowToast("UNDO FAILED");
      } else {
        uiShowToast(looper::storageIsTapePassRedo(trk) ? "PASS UNDONE" : "PASS REDONE");
      }
      uiForceRedraw();
      return;
    }
    if (looper::transport.mode != looper::TransportMode::Stopped) {
      clearTrackConfirmCol = -1;
      clearTrackModalActive = false;
      clearTrackModalReveal = false;
      inputSwallowModalKeys();
      uiShowToast("STOP TRANSPORT TO CLEAR");
      uiForceRedraw();
      return;
    }
    if (clearTrackModalConfirmCol() != choice) {
      clearTrackConfirmCol = (int8_t)choice;
      clearTrackConfirmUntilMs = millis() + 3000u;
      char msg[36];
      if (pg == Page::Midi) {
        const char *tag = (choice == 0) ? "ALL" : (choice == 1 ? "NOTES" : "CC/PB");
        snprintf(msg, sizeof(msg), "CLR M%d %s? EDIT AGAIN", trk + 1, tag);
      } else {
        snprintf(msg, sizeof(msg), "CLR A%d? EDIT AGAIN", trk + 1);
      }
      uiShowToast(msg, 3000);
      uiForceRedraw();
      return;
    }
    clearTrackConfirmCol = -1;
    clearTrackModalActive = false;
    clearTrackModalReveal = false;
    inputSwallowModalKeys();
    if (pg == Page::Midi) {
      if (choice == 0) {
        midiSeqClearTrackMode(trk, MidiClearMode::All);
        saveSessionWhenIdle();
        uiShowToast("MIDI TRACK CLEARED");
      } else if (choice == 1) {
        midiSeqClearTrackMode(trk, MidiClearMode::Notes);
        saveSessionWhenIdle();
        uiShowToast("MIDI NOTES CLEARED");
      } else {
        midiSeqClearTrackMode(trk, MidiClearMode::CcPb);
        saveSessionWhenIdle();
        uiShowToast("MIDI CC/PB CLEARED");
      }
    } else {
      clearAudioTrack(trk);
      uiShowToast("AUDIO TRACK CLEARED");
    }
    uiForceRedraw();
    return;
  }

  clearTrackConfirmCol = -1;

  if (row == 1) {
    clearTrackModalActive = false;
    clearTrackModalReveal = false;
    inputSwallowModalKeys();
    const SongSettings &ps = songSettings();
    if (choice == 0) {
      appSeekTape(0);
    } else if (choice == 1) {
      appSeekTape(ps.punchInFrame);
    } else {
      appSeekTape(ps.punchOutFrame);
    }
    uiForceRedraw();
    return;
  }

  // Row 2: [PUNCH ON/OFF]  [LOOP ON/OFF]  [SET IN]  [SET OUT]
  // Perform action, briefly close the overlay, then open the overlay back up
  SongSettings &ps = songSettings();
  if (choice == 0) {
    ps.punchEnabled = !ps.punchEnabled;
    storageSyncLoopState();
    onInfoPunchOrLoopToggled(ps.punchEnabled);
    saveSessionWhenIdle();
  } else if (choice == 1) {
    ps.loopEnabled = !ps.loopEnabled;
    storageSyncLoopState();
    onInfoPunchOrLoopToggled(ps.loopEnabled);
    saveSessionWhenIdle();
  } else if (choice == 2) {
    applyPunchInWithAutoOut(ps, transport.tapeFrame, isPunchBarBeatMode());
    storageSyncLoopState();
    saveSessionWhenIdle();
  } else {
    if (transport.tapeFrame > 0) {
      applyPunchOutWithAutoIn(ps, transport.tapeFrame, isPunchBarBeatMode());
      storageSyncLoopState();
      saveSessionWhenIdle();
    } else {
      uiShowToast("MUST BE AFTER ZERO");
    }
  }
  clearTrackModalActive = false;
  clearTrackModalReveal = true;
  clearTrackModalRevealUntilMs = millis() + CLEAR_MODAL_REVEAL_MS;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static bool isMainRowConfirmActive(uint8_t act) {
  if (!deleteConfirmPending || deleteConfirmAct != act) return false;
  if ((int32_t)(deleteConfirmUntilMs - millis()) <= 0) {
    deleteConfirmPending = false;
    return false;
  }
  return true;
}

FLASHMEM bool isLoadConfirmActive() {
  return isMainRowConfirmActive(MAIN_ROW_ACT_LOAD);
}

FLASHMEM bool isDeleteConfirmActive() {
  return isMainRowConfirmActive(MAIN_ROW_ACT_DELETE);
}

FLASHMEM int deleteConfirmTargetIndex() {
  return deleteConfirmIdx;
}

FLASHMEM static void armMainRowConfirm(int songIdx, uint8_t act) {
  deleteConfirmPending = true;
  deleteConfirmAct = act;
  deleteConfirmIdx = songIdx;
  deleteConfirmUntilMs = millis() + 3000;
}

FLASHMEM void armLoadConfirm(int songIdx) {
  armMainRowConfirm(songIdx, MAIN_ROW_ACT_LOAD);
}

FLASHMEM void armDeleteConfirm(int songIdx) {
  armMainRowConfirm(songIdx, MAIN_ROW_ACT_DELETE);
}

FLASHMEM void cancelDeleteConfirm() {
  deleteConfirmPending = false;
}

FLASHMEM void syncSongListCursor(bool snapToActive) {
  int total = songCount();
  int listRows = total + 1;
  if (snapToActive) {
    int idx = findSongIndex(currentSongName());
    if (idx >= 0) {
      songListCursor = idx;
    }
  }
  songListCursor = constrain(songListCursor, 0, listRows - 1);
  if (songListCursor < songListScroll) {
    songListScroll = songListCursor;
  } else if (songListCursor >= songListScroll + MAIN_LIST_VISIBLE_ROWS) {
    songListScroll = songListCursor - MAIN_LIST_VISIBLE_ROWS + 1;
  }
  int maxScroll = max(0, listRows - MAIN_LIST_VISIBLE_ROWS);
  songListScroll = constrain(songListScroll, 0, maxScroll);
}

SongSettings &songSettings() { return songCfg; }
SystemSettings &systemSettings() { return sysCfg; }

// File-scope SGTL5000 & USB power-descriptor sync state (written from loop() only; never inside FLASHMEM static locals)
static bool codecHwEnabled = false;
static bool phonesStateInitialized = false;
static bool lastKnownPhonesIn = false;
static int8_t appliedCodecMicMode = -1;
static int8_t appliedCodecLineIn = -1;
static int16_t appliedCodecHpStep = -1;
static uint32_t lastCodecHpSlewMs = 0;
static int8_t activeUsbPowerDesc = 1; // 1 = Bus-Powered 500 mA enumerated at usb_init(), 0 = Self-Powered 0 mA

FLASHMEM static void ensureSongDualMasterVolInit(SongSettings &ps) {
  uint8_t cur = (uint8_t)constrain((int)ps.masterVolume, 0, MASTER_VOLUME_MAX);
  ps.masterVolume = cur;
  if (ps.masterVolHpEnc == 0 || ps.masterVolHpEnc > (uint8_t)(MASTER_VOLUME_MAX + 1)) {
    ps.masterVolHpEnc = (uint8_t)(cur + 1);
  }
  if (ps.masterVolSpkEnc == 0 || ps.masterVolSpkEnc > (uint8_t)(MASTER_VOLUME_MAX + 1)) {
    ps.masterVolSpkEnc = (uint8_t)(cur + 1);
  }
}

FLASHMEM bool appAreHeadphonesConnected() {
  return lastKnownPhonesIn;
}

FLASHMEM uint8_t appDefaultMasterVolume() {
  return lastKnownPhonesIn ? (uint8_t)MASTER_VOLUME_HP_DEFAULT : (uint8_t)MASTER_VOLUME_SPK_DEFAULT;
}

FLASHMEM void appInitHeadphoneState(bool phonesConnected) {
  lastKnownPhonesIn = phonesConnected;
  phonesStateInitialized = true;
  setHeadphonesConnectedState(phonesConnected);
}

FLASHMEM void appSetMasterVolume(uint8_t vol) {
  ensureSongDualMasterVolInit(songCfg);
  vol = (uint8_t)constrain((int)vol, 0, MASTER_VOLUME_MAX);
  songCfg.masterVolume = vol;
  if (lastKnownPhonesIn) {
    songCfg.masterVolHpEnc = (uint8_t)(vol + 1);
  } else {
    songCfg.masterVolSpkEnc = (uint8_t)(vol + 1);
  }
  setMasterVolume(vol);
  appServiceCodecHardware();
}

FLASHMEM void appEnableCodecHardware() {
  codecHwEnabled = true;
}

FLASHMEM void appServiceCodecHardware() {
  setHeadphonesConnectedState(lastKnownPhonesIn);

  const int8_t wantMic = (songCfg.audioInputSource == AudioInputSource::MicAndSynth ||
                          songCfg.audioInputSource == AudioInputSource::MicOnly) ? 1 : 0;
  const int tenths = constrain((int)songCfg.lineInGainTenths,
                               (int)MIN_LINE_IN_GAIN_TENTHS,
                               (int)MAX_LINE_IN_GAIN_TENTHS);
  const int hwStep = constrain((tenths + 120) / 15, 0, (int)SGTL_MAX_LINE_IN_LEVEL);
  const int remTenths = tenths - (hwStep - (int)SGTL_UNITY_LINE_IN_LEVEL) * 15;
  const float digTrim = (wantMic || remTenths == 0) ? 1.0f : expf((float)remTenths * 0.0115129255f);
  setLineInDigitalTrim(digTrim);

  if (!codecHwEnabled) return;

  const int8_t wantLineIn = (int8_t)hwStep;
  if (wantMic != appliedCodecMicMode || (!wantMic && wantLineIn != appliedCodecLineIn)) {
    if (wantMic) {
      codec.inputSelect(AUDIO_INPUT_MIC);
      codec.micGain(30);
      appliedCodecMicMode = 1;
    } else {
      if (appliedCodecMicMode != 0) {
        codec.inputSelect(AUDIO_INPUT_LINEIN);
        codec.micGain(0);
        appliedCodecMicMode = 0;
        appliedCodecLineIn = -1;
      }
      if (appliedCodecLineIn != wantLineIn) {
        codec.lineInLevel((uint8_t)wantLineIn);
        appliedCodecLineIn = wantLineIn;
      }
    }
  }

  const int wantHpStep = targetHeadphoneVolumeStep();
  if (wantHpStep != appliedCodecHpStep) {
    const uint32_t nowMs = millis();
    int nextStep = appliedCodecHpStep;
    if (appliedCodecHpStep < 0 || wantHpStep <= 0) {
      nextStep = wantHpStep;
      lastCodecHpSlewMs = nowMs;
    } else {
      const uint32_t elapsed = nowMs - lastCodecHpSlewMs;
      if (elapsed > 0) {
        const int maxDelta = (int)min(elapsed, (uint32_t)20u) * 6;
        const int diff = wantHpStep - (int)appliedCodecHpStep;
        if (diff > maxDelta) nextStep = (int)appliedCodecHpStep + maxDelta;
        else if (diff < -maxDelta) nextStep = (int)appliedCodecHpStep - maxDelta;
        else nextStep = wantHpStep;
        lastCodecHpSlewMs = nowMs;
      }
    }
    if (nextStep != appliedCodecHpStep) {
      appliedCodecHpStep = (int16_t)nextStep;
      codec.volume((nextStep <= 0) ? 0.0f : ((float)nextStep / 129.0f));
    }
  }
}

FLASHMEM void appServiceCodecHardware(bool phonesConnected) {
  const bool wasInit = phonesStateInitialized;
  const bool switched = !wasInit || (phonesConnected != lastKnownPhonesIn);
  phonesStateInitialized = true;
  lastKnownPhonesIn = phonesConnected;
  if (switched) {
    ensureSongDualMasterVolInit(songCfg);
    uint8_t targetVol = (uint8_t)((phonesConnected ? songCfg.masterVolHpEnc : songCfg.masterVolSpkEnc) - 1);
    songCfg.masterVolume = targetVol;
    setHeadphonesConnectedState(phonesConnected);
    setMasterVolume(targetVol);
    sysPlaylistPlayOnOutputSwitched(phonesConnected);
    if (wasInit) {
      uiForceRedraw();
    }
  }
  appServiceCodecHardware();
}

FLASHMEM void applySystemSettings() {
  sysCfg.brightness = (uint8_t)constrain((int)sysCfg.brightness, (int)MIN_BRIGHTNESS, (int)MAX_BRIGHTNESS);
  sysCfg.metroVolume = (uint8_t)constrain((int)sysCfg.metroVolume, 0, (int)VOLUME_MAX);
  if (!board.supportsUsbChargeControl()) {
    sysCfg.usbChargeWhileOn = true;
  }
  if (!isScreenBlanked()) {
    board.setBacklight(brightnessToPwm(sysCfg.brightness));
  }
  board.setUsbChargeWhileOn(sysCfg.usbChargeWhileOn);
  usbSetChargeDescriptorFlag(sysCfg.usbChargeWhileOn);
  setMetronomeVolume(sysCfg.metroVolume);
  appServiceCodecHardware();
}

FLASHMEM void appSyncUsbChargeEnumeration(void (*tickFn)()) {
  const bool wantCharge = board.supportsUsbChargeControl() ? sysCfg.usbChargeWhileOn : true;
  const int8_t wantDesc = wantCharge ? 1 : 0;
  usbSetChargeDescriptorFlag(wantCharge);
  if (wantDesc == activeUsbPowerDesc) return;
  activeUsbPowerDesc = wantDesc;
  if (board.usbVbusPresent() || usbIsHostConnected()) {
    usbReenumerateChargeDescriptor(wantCharge, tickFn);
  }
}

FLASHMEM void applyMasterFxSettings() {
  ensureSongDualMasterVolInit(songCfg);
  songCfg.masterVolume = (uint8_t)((lastKnownPhonesIn ? songCfg.masterVolHpEnc : songCfg.masterVolSpkEnc) - 1);
  setMasterChorus(songCfg.masterChorus);
  setMasterDelay(songCfg.masterDelay);
  setMasterDelayFeedback(songCfg.masterDelayFeedback);
  setMasterReverb(songCfg.masterReverb);
  setMasterTape(songCfg.masterTape);
  setMasterComp(songCfg.masterComp);
  setMasterVolume(songCfg.masterVolume);
  appServiceCodecHardware();
}

FLASHMEM void applySongSettings() {
  midiPerfStopAll();
  songCfg.lineInGainTenths = (int16_t)constrain((int)songCfg.lineInGainTenths,
                                                (int)MIN_LINE_IN_GAIN_TENTHS,
                                                (int)MAX_LINE_IN_GAIN_TENTHS);
  songCfg.inputMonitor = (songCfg.lineMonitor != MonitorMode::Off);
  songCfg.usbInputMonitor = (songCfg.usbMonitor != MonitorMode::Off);
  lineMonitorMode = songCfg.lineMonitor;
  usbMonitorMode = songCfg.usbMonitor;
  recLineInEnabled = songCfg.recLineIn;
  recUsbInEnabled = songCfg.recUsbIn;
  recInstrEnabled = songCfg.recInternalInstr;
  if (songCfg.audioInputSource != AudioInputSource::MicAndSynth &&
      songCfg.audioInputSource != AudioInputSource::MicOnly) {
    if (songCfg.recLineIn && songCfg.recUsbIn) {
      songCfg.audioInputSource = AudioInputSource::All;
    } else if (songCfg.recLineIn && songCfg.recInternalInstr) {
      songCfg.audioInputSource = AudioInputSource::LineAndSynth;
    } else if (songCfg.recUsbIn && songCfg.recInternalInstr) {
      songCfg.audioInputSource = AudioInputSource::UsbAndSynth;
    } else if (songCfg.recLineIn) {
      songCfg.audioInputSource = AudioInputSource::LineOnly;
    } else if (songCfg.recUsbIn) {
      songCfg.audioInputSource = AudioInputSource::UsbOnly;
    } else {
      songCfg.audioInputSource = AudioInputSource::SynthOnly;
    }
  }
  audioInputSource = songCfg.audioInputSource;

  applyMasterFxSettings();
}

FLASHMEM bool setTempo(float b) {
  b = roundf(constrain(b, MIN_BPM, MAX_BPM) * 10.0f) / 10.0f;
  if (b == bpm && songCfg.bpm == b) return false;
  const float prevBpm = bpm;
  bpm = b;
  songCfg.bpm = b;
  transport.pendingSpb = spbForBpm(b);
  if (isPunchBarBeatMode()) {
    uint32_t inTicks = framesToMidiTicks(songCfg.punchInFrame, prevBpm);
    uint32_t outTicks = max(inTicks + 1u, framesToMidiTicks(songCfg.punchOutFrame, prevBpm));
    songCfg.punchInFrame = min(midiTicksToFrames(inTicks, bpm), (uint32_t)MAX_REC_FRAMES - 1u);
    songCfg.punchOutFrame = constrain(max(songCfg.punchInFrame + 1u, midiTicksToFrames(outTicks, bpm)),
                                      1u, (uint32_t)MAX_REC_FRAMES);
    storageSyncLoopState();
  }
  syncDelayTempoBpm(bpm);
  midiSeqRebuildAllOverviews(bpm, songMaxFrames());
  markSongDirty();
  return true;
}

FLASHMEM void followTempo(uint32_t spb, float shownBpm) {
  bpm = shownBpm;
  if (spb != transport.spb) {
    transport.pendingSpb = spb;
  }
  syncDelayTempoBpm(shownBpm);
}

FLASHMEM bool anyAudioTrackArmed() {
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].armMode != ArmMode::Off && tracks[t].recSrc != AudioRecSrc::Off) return true;
  }
  return false;
}

FLASHMEM bool anyMidiTrackArmed() {
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    if (midiTracks[t].armMode != ArmMode::Off) return true;
  }
  return false;
}

FLASHMEM bool anyTrackArmed() {
  return anyAudioTrackArmed() || anyMidiTrackArmed();
}

FLASHMEM void armAudioTrack(int t, ArmMode mode) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  if (mode != ArmMode::Off) {
    // Only one audio track records at a time
    for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
      if (i != t) tracks[i].armMode = ArmMode::Off;
    }
    lastArmedAudioTrack = t;
    lastArmedIsMidi = false;
  }
  tracks[t].armMode = mode;
  if (mode != ArmMode::Off && tracks[t].recSrc != AudioRecSrc::Off) {
    appEnsureValidRecordingSpeed();
  }
  storageSyncArmedAudioTrack();
  updateMetronomeState();
  saveSessionWhenIdle();
}

PROGMEM static const char *const AUDIO_REC_SRC_LABELS[(int)AudioRecSrc::Count] = {
  "SRC", "LIN", "USB",
  "M01", "M02", "M03", "M04", "M05", "M06", "M07", "M08",
  "A01", "A02", "A03", "A04", "A05", "A06", "A07", "A08",
  "PRE", "PST"
};

FLASHMEM const char *audioRecSrcLabel(AudioRecSrc s) {
  int idx = constrain((int)s, 0, (int)AudioRecSrc::Count - 1);
  return AUDIO_REC_SRC_LABELS[idx];
}

FLASHMEM AudioRecSrc stepAudioRecSrc(int trackIdx, AudioRecSrc cur, int dy, int delta, bool wrap) {
  const int selfAudio = (trackIdx >= 0 && trackIdx < NUM_AUDIO_TRACKS)
                            ? ((int)AudioRecSrc::Audio1 + trackIdx)
                            : -1;
  const int defMidi = (int)AudioRecSrc::Midi1 + constrain(trackIdx, 0, NUM_MIDI_TRACKS - 1);
  const int defAudio = (trackIdx == 0) ? (int)AudioRecSrc::Audio2 : (int)AudioRecSrc::Audio1;
  const int maxIdx = (int)AudioRecSrc::Count - 1;
  int c = constrain((int)cur, 0, maxIdx);

  if (dy != 0) {
    int next = c;
    if (dy > 0) {
      if (c == (int)AudioRecSrc::Off) next = (int)AudioRecSrc::Line;
      else if (c == (int)AudioRecSrc::Line) next = (int)AudioRecSrc::Usb;
      else if (c == (int)AudioRecSrc::Usb) next = defMidi;
      else if (c <= (int)AudioRecSrc::Midi8) next = defAudio;
      else if (c <= (int)AudioRecSrc::Audio8) next = (int)AudioRecSrc::ResamplePre;
      else next = (int)AudioRecSrc::ResamplePost;
    } else {
      if (c == (int)AudioRecSrc::ResamplePost) next = (int)AudioRecSrc::ResamplePre;
      else if (c == (int)AudioRecSrc::ResamplePre) next = defAudio;
      else if (c >= (int)AudioRecSrc::Audio1) next = defMidi;
      else if (c >= (int)AudioRecSrc::Midi1) next = (int)AudioRecSrc::Usb;
      else if (c == (int)AudioRecSrc::Usb) next = (int)AudioRecSrc::Line;
      else next = (int)AudioRecSrc::Off;
    }
    return (AudioRecSrc)constrain(next, 0, maxIdx);
  }

  if (delta == 0) return (AudioRecSrc)c;
  int step = (delta > 0) ? 1 : -1;
  int count = abs(delta);
  for (int i = 0; i < count; i++) {
    int next = c + step;
    if (wrap) {
      if (next > maxIdx) next = 0;
      else if (next < 0) next = maxIdx;
      if (next == selfAudio) {
        next += step;
        if (next > maxIdx) next = 0;
        else if (next < 0) next = maxIdx;
      }
      c = next;
    } else {
      if (next == selfAudio) next += step;
      if (next >= 0 && next <= maxIdx) {
        c = next;
      }
    }
  }
  return (AudioRecSrc)c;
}

FLASHMEM const char *audioTrackArmTag(int t) {
  if (!isAudioTrackMono(t)) return nullptr;
  if (tracks[t].armMode == ArmMode::Off) return nullptr;
  switch (tracks[t].monoInput) {
    case MonoInput::Left:  return "L";
    case MonoInput::Right: return "R";
    case MonoInput::SumLR:
    default:               return "LR";
  }
}

FLASHMEM void stepAudioTrackArm(int t, int delta) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS || delta == 0) return;
  if (!isAudioTrackMono(t)) {
    int m = ((int)tracks[t].armMode + delta) % 3;
    if (m < 0) m += 3;
    armAudioTrack(t, (ArmMode)m);
    return;
  }

  // Mono tracks (05..08) cycle through 7 states:
  // 0: Off, 1: Rec L, 2: Rec R, 3: Rec LR, 4: Dub L, 5: Dub R, 6: Dub LR
  int curState = 0;
  int mIn = constrain((int)tracks[t].monoInput, 0, 2);
  if (tracks[t].armMode == ArmMode::Record) {
    curState = 1 + mIn;
  } else if (tracks[t].armMode == ArmMode::Overdub) {
    curState = 4 + mIn;
  }

  int nextState = (curState + delta) % 7;
  if (nextState < 0) nextState += 7;

  if (nextState == 0) {
    armAudioTrack(t, ArmMode::Off);
  } else if (nextState <= 3) {
    tracks[t].monoInput = (MonoInput)(nextState - 1);
    armAudioTrack(t, ArmMode::Record);
    saveSessionWhenIdle();
  } else {
    tracks[t].monoInput = (MonoInput)(nextState - 4);
    armAudioTrack(t, ArmMode::Overdub);
    saveSessionWhenIdle();
  }
}

FLASHMEM void armMidiTrack(int t, ArmMode mode) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  ArmMode prevMode = midiTracks[t].armMode;
  if (mode != ArmMode::Off) {
    lastArmedMidiTrack = t;
    lastArmedIsMidi = true;
  }
  midiTracks[t].armMode = mode;
  if (mode != ArmMode::Off) {
    appEnsureValidRecordingSpeed();
    if (prevMode == ArmMode::Off && !midiTracks[t].recWindowActive) {
      midiTracks[t].recEraseCursorTick = framesToMidiTicks(transport.tapeFrame, bpm);
    }
  }
  updateMetronomeState();
  saveSessionWhenIdle();
}

FLASHMEM void appToggleAudioTrackSolo(int t) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  Track &tr = tracks[t];
  const bool lockedAutoMute =
      (recording.mode != Recording::Idle && recording.track == t && recording.autoMute);
  const bool wasMuted = (tr.state == TrackState::Muted);

  bool onlyThisSolo = tr.solo;
  if (onlyThisSolo) {
    for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
      if (i != t && tracks[i].solo) {
        onlyThisSolo = false;
        break;
      }
    }
    if (onlyThisSolo) {
      for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
        if (midiTracks[i].solo) {
          onlyThisSolo = false;
          break;
        }
      }
    }
  }

  if (onlyThisSolo && (!wasMuted || lockedAutoMute)) {
    tr.solo = false;
  } else {
    for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
      tracks[i].solo = (i == t);
    }
    for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
      midiTracks[i].solo = false;
    }
    if (wasMuted && !lockedAutoMute) {
      tr.state = (tr.recordedFrames > 0) ? TrackState::Playing : TrackState::Empty;
    }
  }
  midiSeqSilenceMutedTracks();
  saveSessionWhenIdle();
}

FLASHMEM void appToggleAudioTrackMute(int t) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  Track &tr = tracks[t];
  if (recording.mode != Recording::Idle && recording.track == t && recording.autoMute) {
    tr.state = TrackState::Muted;
    if (tr.solo) {
      tr.solo = false;
      midiSeqSilenceMutedTracks();
      saveSessionWhenIdle();
    }
    return;
  }
  if (tr.state == TrackState::Muted) {
    tr.state = (tr.recordedFrames > 0) ? TrackState::Playing : TrackState::Empty;
  } else {
    tr.state = TrackState::Muted;
    if (tr.solo) {
      tr.solo = false;
      midiSeqSilenceMutedTracks();
    }
  }
  saveSessionWhenIdle();
}

FLASHMEM void appToggleMidiTrackSolo(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  MidiTrack &mt = midiTracks[t];
  const bool wasMuted = mt.muted;

  bool onlyThisSolo = mt.solo;
  if (onlyThisSolo) {
    for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
      if (i != t && midiTracks[i].solo) {
        onlyThisSolo = false;
        break;
      }
    }
    if (onlyThisSolo) {
      for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
        if (tracks[i].solo) {
          onlyThisSolo = false;
          break;
        }
      }
    }
  }

  if (onlyThisSolo && !wasMuted) {
    mt.solo = false;
  } else {
    for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
      tracks[i].solo = false;
    }
    for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
      midiTracks[i].solo = (i == t);
    }
    mt.muted = false;
  }
  midiSeqSilenceMutedTracks();
  saveSessionWhenIdle();
}

FLASHMEM void appToggleMidiTrackMute(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  MidiTrack &mt = midiTracks[t];
  if (mt.muted) {
    mt.muted = false;
  } else {
    mt.muted = true;
    mt.solo = false;
    midiSeqSilenceMutedTracks();
  }
  saveSessionWhenIdle();
}

FLASHMEM void toggleLastArmedTrack() {
  bool armedRec = false;
  bool armedDub = false;
  for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
    if (tracks[i].armMode == ArmMode::Record) {
      armedRec = true;
      lastArmedAudioTrack = i;
    } else if (tracks[i].armMode == ArmMode::Overdub) {
      armedDub = true;
      lastArmedAudioTrack = i;
    }
  }
  for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
    if (midiTracks[i].armMode == ArmMode::Record) {
      armedRec = true;
      lastArmedMidiTrack = i;
    } else if (midiTracks[i].armMode == ArmMode::Overdub) {
      armedDub = true;
      lastArmedMidiTrack = i;
    }
  }

  // If any Audio or MIDI track is currently armed, step all armed track(s)
  // through Record -> Overdub -> Off regardless of which page is active.
  if (armedRec || armedDub) {
    ArmMode next = armedRec ? ArmMode::Overdub : ArmMode::Off;
    for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
      if (tracks[i].armMode != ArmMode::Off) {
        armAudioTrack(i, next);
      }
    }
    for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
      if (midiTracks[i].armMode != ArmMode::Off) {
        armMidiTrack(i, next);
      }
    }
    return;
  }

  Page pg = currentPage();
  bool isMidi = (pg == Page::Midi)  ? true
              : (pg == Page::Audio) ? false
                                    : lastArmedIsMidi;
  if (isMidi) {
    int target = constrain(lastArmedMidiTrack, 0, NUM_MIDI_TRACKS - 1);
    armMidiTrack(target, ArmMode::Record);
  } else {
    int target = constrain(lastArmedAudioTrack, 0, NUM_AUDIO_TRACKS - 1);
    armAudioTrack(target, ArmMode::Record);
  }
}

FLASHMEM void toggleCursorOrLastArmedTrack() {
  Page pg = currentPage();
  int curAudTrk = -1;
  int curMidTrk = -1;

  if (pg == Page::Audio) {
    if (audioRow >= 0 && audioRow < NUM_AUDIO_TRACKS) {
      curAudTrk = audioRow;
    }
  } else if (pg == Page::Midi) {
    if (midiRow >= 0 && midiRow < NUM_MIDI_TRACKS) {
      curMidTrk = midiRow;
    }
  } else if (pg == Page::Master) {
    int trk = -1;
    if (masterRow == MASTER_ROW_TRK_PARAM1 || masterRow == MASTER_ROW_TRK_PARAM2) {
      trk = constrain(masterCell, 0, TRACK_ROWS - 1);
    } else if (masterRow == MASTER_ROW_TRK_MS) {
      trk = constrain(masterCell / 2, 0, TRACK_ROWS - 1);
    }
    if (trk >= 0) {
      if (isMasterMidiMode()) {
        curMidTrk = trk;
      } else {
        curAudTrk = trk;
      }
    }
  }

  if (curAudTrk >= 0) {
    ArmMode cur = tracks[curAudTrk].armMode;
    ArmMode next = (cur == ArmMode::Off)    ? ArmMode::Record
                 : (cur == ArmMode::Record) ? ArmMode::Overdub
                                            : ArmMode::Off;
    armAudioTrack(curAudTrk, next);
    return;
  }

  if (curMidTrk >= 0) {
    ArmMode cur = midiTracks[curMidTrk].armMode;
    ArmMode next = (cur == ArmMode::Off)    ? ArmMode::Record
                 : (cur == ArmMode::Record) ? ArmMode::Overdub
                                            : ArmMode::Off;
    armMidiTrack(curMidTrk, next);
    return;
  }

  // Cursor is not on an audio or MIDI track: arm/cycle the last armed track
  for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
    if (tracks[i].armMode != ArmMode::Off) {
      lastArmedAudioTrack = i;
      lastArmedIsMidi = false;
    }
  }
  for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
    if (midiTracks[i].armMode != ArmMode::Off) {
      lastArmedMidiTrack = i;
      lastArmedIsMidi = true;
    }
  }
  if (lastArmedIsMidi) {
    int t = constrain(lastArmedMidiTrack, 0, NUM_MIDI_TRACKS - 1);
    ArmMode cur = midiTracks[t].armMode;
    ArmMode next = (cur == ArmMode::Off)    ? ArmMode::Record
                 : (cur == ArmMode::Record) ? ArmMode::Overdub
                                            : ArmMode::Off;
    armMidiTrack(t, next);
  } else {
    int t = constrain(lastArmedAudioTrack, 0, NUM_AUDIO_TRACKS - 1);
    ArmMode cur = tracks[t].armMode;
    ArmMode next = (cur == ArmMode::Off)    ? ArmMode::Record
                 : (cur == ArmMode::Record) ? ArmMode::Overdub
                                            : ArmMode::Off;
    armAudioTrack(t, next);
  }
}

static VarispeedUiMode gVarispeedUiMode = VarispeedUiMode::Ratio;
static int8_t gVarispeedSemi = 0;   // -12 .. +12 st
static int8_t gVarispeedCents = 0;  // -50 .. +50 c
static bool gVarispeedRev = false;

FLASHMEM VarispeedUiMode appVarispeedUiMode() {
  return gVarispeedUiMode;
}

FLASHMEM void appResetVarispeedUiState() {
  gVarispeedUiMode = VarispeedUiMode::Ratio;
  gVarispeedSemi = 0;
  gVarispeedCents = 0;
  gVarispeedRev = false;
}

FLASHMEM const char *appTapeMotorModeLabel(TapeMotorMode mode) {
  switch (mode) {
    case TapeMotorMode::Cassette65ms: return "CASSETTE 65MS";
    case TapeMotorMode::Reel220ms:    return "REEL 220MS";
    case TapeMotorMode::Brake450ms:   return "BRAKE 450MS";
    case TapeMotorMode::Instant:
    default:                          return "INSTANT";
  }
}

FLASHMEM static void syncChromaticCacheFromFp(int32_t fp) {
  gVarispeedRev = (fp < 0);
  int32_t absFp = gVarispeedRev ? -fp : fp;
  if (absFp <= 0) {
    gVarispeedSemi = 0;
    gVarispeedCents = 0;
    return;
  }
  float ratio = constrain((float)absFp * (1.0f / 65536.0f), 0.5f, 2.0f);
  int totalCents = (int)lroundf(1200.0f * log2f(ratio));
  totalCents = constrain(totalCents, MIN_VARISPEED_SEMI * 100, MAX_VARISPEED_SEMI * 100);
  int semi = (totalCents >= 0) ? ((totalCents + 50) / 100) : ((totalCents - 50) / 100);
  semi = constrain(semi, MIN_VARISPEED_SEMI, MAX_VARISPEED_SEMI);
  int cents = constrain(totalCents - semi * 100, MIN_VARISPEED_CENTS, MAX_VARISPEED_CENTS);
  gVarispeedSemi = (int8_t)semi;
  gVarispeedCents = (int8_t)cents;
}

FLASHMEM void appStartTransport(bool useCountInAndThresh) {
  if (transport.mode == TransportMode::Running && transport.spinDownStopping) {
    transport.spinDownStopping = false;
    transport.spinDownDone = false;
    uiForceRedraw();
    return;
  }
  startTransportConfirmed(useCountInAndThresh);
}

FLASHMEM void appStopTransport() {
  if (transport.mode == TransportMode::Running &&
      !transport.spinDownStopping &&
      transport.motorMode != TapeMotorMode::Instant &&
      !anyTrackArmed() &&
      recording.mode == Recording::Idle &&
      !masterExportActive) {
    transport.spinDownStopping = true;
    transport.spinDownDone = false;
    uiForceRedraw();
    return;
  }
  storageStopTransport();
}

FLASHMEM void appToggleTransport() {
  if (transport.mode == TransportMode::Stopped) {
    appStartTransport(true);
  } else if (transport.mode == TransportMode::Running && transport.spinDownStopping) {
    // Re-pressing PLAY during spin-down catches the capstan and spins back up!
    transport.spinDownStopping = false;
    transport.spinDownDone = false;
    uiForceRedraw();
  } else {
    appStopTransport();
  }
}

FLASHMEM void appSetPlaybackSpeedFp(int32_t speedFp) {
  int32_t clamped = constrain(speedFp, -SPEED_FP_MAX, SPEED_FP_MAX);
  if (anyTrackArmed() && !isValidRecordingSpeedFp(clamped)) {
    clamped = (clamped < 0) ? -SPEED_FP_ONE : SPEED_FP_ONE;
  }
  storageSetPlaybackSpeedFp(clamped);
  syncChromaticCacheFromFp(transport.targetSpeedFp);
  updateMetronomeState();
}

FLASHMEM void appSetPlaybackSpeedQuarter(int speedQuarter) {
  int clamped = constrain(speedQuarter, (int)MIN_SPEED_QUARTER, (int)MAX_SPEED_QUARTER);
  appSetPlaybackSpeedFp(speedQuarterToFp(clamped));
}

FLASHMEM void appEnsureValidRecordingSpeed() {
  if (!isValidRecordingSpeedFp(transport.targetSpeedFp)) {
    int32_t snap = (transport.targetSpeedFp < 0) ? -SPEED_FP_ONE : SPEED_FP_ONE;
    appSetPlaybackSpeedFp(snap);
    uiShowToast((snap < 0) ? "SPEED: -1.00X" : "SPEED: 1.00X");
  }
}

FLASHMEM void appCycleVarispeedUiMode() {
  int next = ((int)gVarispeedUiMode + 1) % (int)VarispeedUiMode::Count;
  gVarispeedUiMode = (VarispeedUiMode)next;
  if (gVarispeedUiMode != VarispeedUiMode::Ratio) {
    syncChromaticCacheFromFp(transport.targetSpeedFp);
    if (gVarispeedUiMode == VarispeedUiMode::Semitone) {
      gVarispeedCents = 0;
    }
    int32_t nextFp = semitoneCentsToSpeedFp((int)gVarispeedSemi, (int)gVarispeedCents, gVarispeedRev);
    if (!anyTrackArmed() || isValidRecordingSpeedFp(nextFp)) {
      storageSetPlaybackSpeedFp(nextFp);
    }
    uiShowToast((gVarispeedUiMode == VarispeedUiMode::Semitone) ? "SPEED MODE: SEMI" : "SPEED MODE: FINE");
  } else {
    uiShowToast("SPEED MODE: RATIO");
  }
  uiForceRedraw();
}

FLASHMEM void appFlipPlaybackDirection(bool reverse) {
  if (gVarispeedUiMode == VarispeedUiMode::Ratio) {
    appSetPlaybackSpeedQuarter(reverse ? REVERSE_1X_SPEED_QUARTER : DEFAULT_SPEED_QUARTER);
    return;
  }
  gVarispeedRev = reverse;
  int32_t nextFp = semitoneCentsToSpeedFp((int)gVarispeedSemi, (int)gVarispeedCents, gVarispeedRev);
  appSetPlaybackSpeedFp(nextFp);
  char msg[28];
  snprintf(msg, sizeof(msg), "SPEED: %s%+dST %+dC", gVarispeedRev ? "REV " : "", (int)gVarispeedSemi, (int)gVarispeedCents);
  uiShowToast(msg);
}

FLASHMEM void appStepPlaybackSpeed(int deltaSteps) {
  if (deltaSteps == 0) return;
  if (anyTrackArmed()) {
    // Valid armed recording speeds: -2.00x, -1.00x, -0.50x, +0.50x, +1.00x, +2.00x
    PROGMEM static const int32_t REC_SPEEDS[6] = {
      -SPEED_FP_DOUBLE, -SPEED_FP_ONE, -SPEED_FP_HALF,
       SPEED_FP_HALF,    SPEED_FP_ONE,  SPEED_FP_DOUBLE
    };
    int curIdx = 4; // +1.00x default
    int32_t curFp = transport.targetSpeedFp;
    for (int i = 0; i < 6; i++) {
      if (REC_SPEEDS[i] == curFp) {
        curIdx = i;
        break;
      }
    }
    int nextIdx = constrain(curIdx + ((deltaSteps > 0) ? 1 : -1), 0, 5);
    appSetPlaybackSpeedFp(REC_SPEEDS[nextIdx]);
    int32_t fp = transport.targetSpeedFp;
    int pct = (int)((abs(fp) * 100LL + 32768LL) / 65536LL);
    char msg[28];
    snprintf(msg, sizeof(msg), "REC SPEED: %s%d.%02dX", (fp < 0) ? "-" : "", pct / 100, pct % 100);
    uiShowToast(msg);
    return;
  }

  if (gVarispeedUiMode == VarispeedUiMode::Ratio) {
    int curSq = (int)transport.speedQuarter;
    int nextSq = constrain(curSq + deltaSteps, (int)MIN_SPEED_QUARTER, (int)MAX_SPEED_QUARTER);
    appSetPlaybackSpeedQuarter(nextSq);
    return;
  }

  if (gVarispeedUiMode == VarispeedUiMode::Semitone) {
    int nextSemi = constrain((int)gVarispeedSemi + deltaSteps, MIN_VARISPEED_SEMI, MAX_VARISPEED_SEMI);
    gVarispeedSemi = (int8_t)nextSemi;
    int32_t nextFp = semitoneCentsToSpeedFp((int)gVarispeedSemi, (int)gVarispeedCents, gVarispeedRev);
    storageSetPlaybackSpeedFp(nextFp);
    updateMetronomeState();
    int pct = (int)((abs(nextFp) * 100LL + 32768LL) / 65536LL);
    char msg[32];
    if (gVarispeedCents != 0) {
      snprintf(msg, sizeof(msg), "SPD:%s%+dST%+dC %d.%02dX",
               gVarispeedRev ? "R" : "", (int)gVarispeedSemi, (int)gVarispeedCents, pct / 100, pct % 100);
    } else {
      snprintf(msg, sizeof(msg), "SPEED: %s%+d ST (%d.%02dX)",
               gVarispeedRev ? "REV " : "", (int)gVarispeedSemi, pct / 100, pct % 100);
    }
    uiShowToast(msg);
    return;
  }

  // VarispeedUiMode::FineCents
  int totalCents = (int)gVarispeedSemi * 100 + (int)gVarispeedCents + deltaSteps;
  totalCents = constrain(totalCents, MIN_VARISPEED_SEMI * 100, MAX_VARISPEED_SEMI * 100);
  int semi = (totalCents >= 0) ? ((totalCents + 50) / 100) : ((totalCents - 50) / 100);
  semi = constrain(semi, MIN_VARISPEED_SEMI, MAX_VARISPEED_SEMI);
  int cents = constrain(totalCents - semi * 100, MIN_VARISPEED_CENTS, MAX_VARISPEED_CENTS);
  gVarispeedSemi = (int8_t)semi;
  gVarispeedCents = (int8_t)cents;
  int32_t nextFp = semitoneCentsToSpeedFp(semi, cents, gVarispeedRev);
  storageSetPlaybackSpeedFp(nextFp);
  updateMetronomeState();
  char msg[32];
  snprintf(msg, sizeof(msg), "FINE: %s%+d ST %+dC", gVarispeedRev ? "REV " : "", semi, cents);
  uiShowToast(msg);
}

FLASHMEM void appFormatPlaybackSpeedLabel(char *out, size_t outSz, bool includeStoppedPrefix) {
  if (!out || outSz == 0) return;
  int32_t fp = transport.targetSpeedFp;
  bool rev = (fp < 0);
  if (transport.mode == TransportMode::Running && transport.spinDownStopping) {
    snprintf(out, outSz, "STOP..");
    return;
  }
  if (gVarispeedUiMode == VarispeedUiMode::Ratio ||
      (gVarispeedSemi == 0 && gVarispeedCents == 0)) {
    int absPct = (int)((abs(fp) * 100LL + 32768LL) / 65536LL);
    if (includeStoppedPrefix) {
      snprintf(out, outSz, "%c %s%d.%02dX", rev ? '<' : '>', rev ? "-" : "", absPct / 100, absPct % 100);
    } else {
      snprintf(out, outSz, "%s%d.%02dX", rev ? "-" : "", absPct / 100, absPct % 100);
    }
    return;
  }
  char core[12];
  if (gVarispeedUiMode == VarispeedUiMode::FineCents || gVarispeedCents != 0) {
    snprintf(core, sizeof(core), "%s%+d%+03d", rev ? "R" : "", (int)gVarispeedSemi, (int)gVarispeedCents);
  } else {
    snprintf(core, sizeof(core), "%s%+dST", rev ? "R" : "", (int)gVarispeedSemi);
  }
  if (includeStoppedPrefix) {
    snprintf(out, outSz, "%c %s", rev ? '<' : '>', core);
  } else {
    snprintf(out, outSz, "%s", core);
  }
}

static uint32_t lastShiftPlayFrame = 0;
static uint32_t lastShiftPlayMs = 0;

FLASHMEM void appResetShiftPlayCycle() {
  lastShiftPlayMs = 0;
}

FLASHMEM void appSeekTape(uint32_t frame) {
  storageSeekTape(frame);
}

FLASHMEM static uint32_t songContentEndFrame() {
  uint32_t maxFrame = 0;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].recordedFrames > maxFrame) {
      maxFrame = tracks[t].recordedFrames;
    }
  }
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    uint32_t cnt = 0;
    const MidiEvent *evs = midiSeqEvents(t, cnt);
    if (cnt > 0 && evs) {
      uint32_t endF = midiTicksToFrames(evs[cnt - 1].tick, bpm);
      if (endF > maxFrame) {
        maxFrame = endF;
      }
    }
  }
  return min(maxFrame, (uint32_t)MAX_REC_FRAMES);
}

FLASHMEM void appCycleShiftPlayPlayhead() {
  const SongSettings &ps = songSettings();
  uint32_t raw[4] = {
    0u,
    min(ps.punchInFrame, (uint32_t)MAX_REC_FRAMES),
    min(ps.punchOutFrame, (uint32_t)MAX_REC_FRAMES),
    songContentEndFrame()
  };
  for (int i = 1; i < 4; i++) {
    uint32_t v = raw[i];
    int j = i - 1;
    while (j >= 0 && raw[j] > v) {
      raw[j + 1] = raw[j];
      j--;
    }
    raw[j + 1] = v;
  }

  uint32_t targets[4];
  int count = 0;
  for (int i = 0; i < 4; i++) {
    if (count == 0 || raw[i] != targets[count - 1]) {
      targets[count++] = raw[i];
    }
  }

  const uint32_t cur = transport.tapeFrame;
  const uint32_t nowMs = millis();
  int nextIdx = 0;

  if (transport.mode == TransportMode::Running) {
    if (lastShiftPlayMs != 0 && (uint32_t)(nowMs - lastShiftPlayMs) <= 2500u) {
      nextIdx = 0;
      for (int i = 0; i < count; i++) {
        if (targets[i] > lastShiftPlayFrame) {
          nextIdx = i;
          break;
        }
      }
    } else {
      nextIdx = 0;
    }
  } else {
    int curIdx = -1;
    for (int i = 0; i < count; i++) {
      if (cur == targets[i]) {
        curIdx = i;
        break;
      }
    }
    if (curIdx < 0) {
      nextIdx = 0;
    } else {
      nextIdx = (curIdx + 1) % count;
    }
  }

  uint32_t chosen = targets[nextIdx];
  appSeekTape(chosen);
  lastShiftPlayFrame = chosen;
  lastShiftPlayMs = nowMs ? nowMs : 1u;
}

FLASHMEM void appStepTape(int32_t deltaFrames) {
  int64_t next = (int64_t)transport.tapeFrame + (int64_t)deltaFrames;
  if (next < 0) next = 0;
  if (next > (int64_t)MAX_REC_FRAMES) next = MAX_REC_FRAMES;
  storageSeekTape((uint32_t)next);
}

FLASHMEM void appStepTapeMs(int32_t deltaMs) {
  int64_t curMs = (int64_t)(((uint64_t)transport.tapeFrame * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
  int64_t nextMs = constrain(curMs + (int64_t)deltaMs, (int64_t)0, (int64_t)MAX_TAPE_SECONDS * 1000LL);
  uint32_t nextFrame = (uint32_t)(((uint64_t)nextMs * SAMPLE_RATE_HZ + 500) / 1000);
  if (nextFrame > MAX_REC_FRAMES) nextFrame = MAX_REC_FRAMES;
  storageSeekTape(nextFrame);
}

FLASHMEM static uint32_t frameForBar32nd(int64_t idx32, float curBpm) {
  if (idx32 <= 0) return 0;
  double beats = (double)idx32 / 8.0;
  double sec = beats * (60.0 / (double)max(1.0f, curBpm));
  uint64_t f = (uint64_t)ceil(sec * (double)SAMPLE_RATE_HZ - 1e-9);
  return (uint32_t)min(f, (uint64_t)MAX_REC_FRAMES);
}

FLASHMEM void appStepTapeBar32nd(int dir, int64_t fromFrame) {
  if (dir == 0) return;
  uint32_t curFrame = (fromFrame >= 0) ? (uint32_t)fromFrame : transport.tapeFrame;
  double totalBeats = framesToBeats(curFrame, bpm);
  int64_t curIdx32 = max((int64_t)0, (int64_t)(totalBeats * 8.0 + 1e-6));
  uint32_t gridFrame = frameForBar32nd(curIdx32, bpm);
  bool onGrid = (curFrame <= gridFrame + 1);

  int64_t nextIdx32 = (dir > 0) ? (curIdx32 + 1)
                                : (onGrid ? max((int64_t)0, curIdx32 - 1) : curIdx32);
  storageSeekTape(frameForBar32nd(nextIdx32, bpm));
}

FLASHMEM void appStepTapeBeat(int dir, uint32_t fromFrame) {
  if (dir == 0) return;
  const int64_t pulse32 = max((int64_t)1, (int64_t)songTimeSigSub32PerPulse());
  double totalBeats = framesToBeats(fromFrame, bpm);
  int64_t cur32 = max((int64_t)0, (int64_t)(totalBeats * 8.0 + 1e-6));
  int64_t curPulse = cur32 / pulse32;
  uint32_t gridFrame = frameForBar32nd(curPulse * pulse32, bpm);
  bool onGrid = (fromFrame <= gridFrame + 1);

  int64_t nextPulse = (dir > 0) ? (curPulse + 1)
                                : (onGrid ? max((int64_t)0, curPulse - 1) : curPulse);
  storageSeekTape(frameForBar32nd(nextPulse * pulse32, bpm));
}

FLASHMEM void appStepTapeBy32nds(int32_t delta32nds) {
  if (delta32nds == 0) return;
  uint32_t curFrame = transport.tapeFrame;
  double totalBeats = framesToBeats(curFrame, bpm);
  int64_t curIdx32 = max((int64_t)0, (int64_t)(totalBeats * 8.0 + 1e-6));
  int64_t nextIdx32 = max((int64_t)0, curIdx32 + (int64_t)delta32nds);
  storageSeekTape(frameForBar32nd(nextIdx32, bpm));
}

FLASHMEM void appSeekTapeTo32nd(int64_t idx32) {
  storageSeekTape(frameForBar32nd(max((int64_t)0, idx32), bpm));
}

FLASHMEM void appSeekTapeToMidiTick(uint32_t tick) {
  storageSeekTape(min((uint32_t)MAX_REC_FRAMES, midiTicksToFrames(tick, bpm)));
}

FLASHMEM uint32_t frameForBar32ndIndex(int64_t idx32) {
  return frameForBar32nd(max((int64_t)0, idx32), bpm);
}

FLASHMEM void updateMetronomeState() {
  TransportMode tm = transport.mode;
  if (tm == TransportMode::CountIn) {
    metronomeOn = true;
    return;
  }
  if (tm != TransportMode::Running) {
    metronomeOn = false;
    return;
  }
  switch (songCfg.metroMode) {
    case MetroMode::Off:
      metronomeOn = false;
      break;
    case MetroMode::RecOnly:
      metronomeOn = anyTrackArmed();
      break;
    case MetroMode::AlwaysOn:
      metronomeOn = true;
      break;
  }
}

FLASHMEM void beginSession() {
  applySystemSettings();
  applySongSettings();
  noteUserActivity();
  syncSongListCursor(true);
  mainRow = MAIN_ROW_SESSION;
  mainCol = MAIN_SESS_SAVE;
}
