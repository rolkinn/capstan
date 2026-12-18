// page_midi.cpp — MIDI Recording Page (8 MIDI Tracks, 4-Row Viewport + Transport) UI & Input
#include "page_midi.h"
#include "page_audio.h"
#include "track_edit.h"
#include "music_scale.h"
#include <Arduino.h>
#include <stdio.h>

using namespace m8;
using namespace looper;

static uint64_t prevMidiTrackKey[VISIBLE_TRACK_ROWS][MID_CELL_COUNT] = {};
static uint16_t prevMidiWaveBorder[VISIBLE_TRACK_ROWS] = {};
static int lastMidiTrackRow = -1;
static int lastMidiTrackCell = -1;

// MIDI Note Sequence Editor (Multi-Octave Dynamic Magnifier Piano Roll + 1/32nd Timeline Grid Overlay) state
static constexpr int PIANO_ROW_MIDI_MSG = 128;    // Virtual top row right above G9 (127)
static constexpr int PIANO_MAX_STRIPS   = 58;     // Up to ~4.3 octaves + MIDI MSG row visible at 4px/6px
static constexpr int PIANO_DEFAULT_BASE_NOTE = 36; // Starts anchored at C2 (cursor at C4 = 60)
static bool noteEdActive = false;
static int noteEdTrack = 0;
static int noteEdCursorNote = 60; // C4 (Middle C in Scientific Pitch C4 = 60), 128 = MIDI MSG row
static int noteEdBaseNote = PIANO_DEFAULT_BASE_NOTE;
static uint32_t noteEdTick = 0;
static bool noteEdPlacing = false;
static uint32_t noteEdStartTick = 0;
static int noteEdVelocity = 100;
static bool noteEdHasPickup = false;
static uint8_t noteEdOrigNote = 60;
static uint8_t noteEdOrigVel = 100;
static uint32_t noteEdOrigStartTick = 0;
static uint32_t noteEdOrigEndTick = 60;
static uint32_t noteEdOrigCursorTick = 0;
static uint8_t noteEdStampShape = STAMP_SINGLE;
static uint8_t noteEdStampInv   = PERF_INV_ROOT;
static bool    noteEdAddExt     = false;
static bool    noteEdAddBass    = false;
static uint8_t noteEdStepAdv    = 0; // 0=OFF, 1=1/32, 2=1/16T, 3=1/16, 4=1/8T, 5=1/8, 6=1/4T, 7=1/4, 8=1/2, 9=1/1
static bool    noteEdToolBarOpen = false;
static bool    noteEdOptPreview  = false;
static int     noteEdToolCol     = 0;
static uint8_t extStepCaptured[MUSIC_MAX_CHORD_NOTES] = {};
static uint8_t extStepCount     = 0;
static uint8_t extStepHeldCount = 0;
static uint8_t extStepVel       = 100;
static char    midiSeqHdrBuf[12] = "M1:SEQ";
static uint64_t prevPianoStripKey[PIANO_MAX_STRIPS] = {};

// Piano Roll MIDI MSG Transmitter Table Overlay state (reuses prevPianoStripKey[0..7] for dirty keys)
static constexpr int MIDI_MSG_VISIBLE_ROWS = 7;
static constexpr uint8_t MIDI_MSG_ZONE_LIST = 0u;
static constexpr uint8_t MIDI_MSG_ZONE_CLR  = 1u;
static bool midiMsgModalOpen = false;
static uint8_t midiMsgZone = MIDI_MSG_ZONE_LIST;
static int8_t midiMsgRow = 0;
static int8_t midiMsgScroll = 0;
static int8_t midiMsgCol = 0;
static bool midiMsgClrConfirm = false;
static uint32_t midiMsgClrConfirmUntilMs = 0;
static uint8_t midiMsgTrack = 0;
static uint32_t midiMsgCellTick = 0;
static MidiMsgPackage midiMsgPkg{};

// Song Settings MIDI MSG SENDER Preset Manager & Standalone Preset Editor state
// (Reuses sharedBrowserPool via storage.cpp and prevPianoStripKey[0..7] for zero extra cache RAM)
static bool midiMsgPresetMode = false;
static uint8_t midiMsgTopCol = 0; // Preset mode top banner: 0 = Name, 1 = SAVE, 2 = CLR ALL
static char midiMsgPresetName[MAX_SONG_NAME_LEN + 1] = "";
static char midiMsgPresetOrigName[MAX_SONG_NAME_LEN + 1] = "";

static bool midiMsgSenderListOpen = false;
static bool midiMsgListInHdr = true;
static int8_t midiMsgListCursor = 0;
static int8_t midiMsgListScroll = 0;
static uint8_t midiMsgListCol = 0;        // 0 = EDIT, 1 = SEND, 2 = DEL
static uint8_t midiMsgListConfirmAct = 0; // 0 = none, 1 = SEND SURE?, 2 = DEL SURE?
static int8_t midiMsgListConfirmIdx = -1;
static uint32_t midiMsgListConfirmUntilMs = 0;

static constexpr uint8_t STEP_ADV_COUNT = 10;
PROGMEM static const char *const STEP_ADV_LABELS[STEP_ADV_COUNT] = {
  "OFF", "1/32", "1/16T", "1/16", "1/8T", "1/8", "1/4T", "1/4", "1/2", "1/1"
};
PROGMEM static const uint16_t STEP_ADV_TICKS[STEP_ADV_COUNT] = {
  0, 60, 80, 120, 160, 240, 320, 480, 960, 0
};

FLASHMEM static uint32_t activeNoteEdGridTicks() {
  uint8_t idx = noteEdStepAdv % STEP_ADV_COUNT;
  if (idx == 0) return MIDI_PPQN / 8u; // 1/32nd default grid when step-advance is OFF
  if (idx == STEP_ADV_COUNT - 1) return songTimeSigBarTicks();
  return (uint32_t)STEP_ADV_TICKS[idx];
}

FLASHMEM static bool isActiveNoteEdTriplet() {
  uint8_t idx = noteEdStepAdv % STEP_ADV_COUNT;
  return (idx == 2 || idx == 4 || idx == 6); // 1/16T (80), 1/8T (160), 1/4T (320)
}

FLASHMEM static uint32_t snapFrameToNoteEdTick(uint32_t frame) {
  const uint32_t maxTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));
  const uint32_t rawTick = framesToMidiTicks(frame, bpm);
  const uint32_t grid = activeNoteEdGridTicks();
  uint32_t snapped = (uint32_t)((((uint64_t)rawTick + (uint64_t)(grid / 2u)) / (uint64_t)grid) * (uint64_t)grid);
  return min(snapped, maxTick - 1u);
}

static constexpr int MAX_SELECTED_NOTES = 128;
struct SelectedNoteEntry {
  uint32_t startTick;
  uint32_t endTick;
  uint8_t note;
  uint8_t velocity;
};
DMAMEM static SelectedNoteEntry selNotes[MAX_SELECTED_NOTES];
static int selNoteCount = 0;
static bool selLifted = false;

static constexpr uint32_t WAVE_EDIT_MUTE_DELAY_MS = 280;
static constexpr uint32_t WAVE_EDIT_DOUBLE_TAP_MAX_MS = 450;
static uint32_t pendingWaveEditTapMs = 0;
static int pendingWaveEditTapTrack = -1;

FLASHMEM static void cancelMidiPendingWaveMute() {
  pendingWaveEditTapTrack = -1;
  pendingWaveEditTapMs = 0;
}

FLASHMEM static void stepMidiTrackArm(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  ArmMode cur = midiTracks[t].armMode;
  ArmMode next = (cur == ArmMode::Off)    ? ArmMode::Record
               : (cur == ArmMode::Record) ? ArmMode::Overdub
                                          : ArmMode::Off;
  armMidiTrack(t, next);
}

FLASHMEM static void stepMidiWavePunchAndArm(int t) {
  if (t < 0 || t >= NUM_MIDI_TRACKS) return;
  stepMidiTrackArm(t);
  SongSettings &ps = songSettings();
  const bool trackArmed = (midiTracks[t].armMode != ArmMode::Off);
  const bool wantPunch = trackArmed ? true : anyTrackArmed();
  if ((trackArmed && !ps.punchEnabled) || (!trackArmed && ps.punchEnabled && !wantPunch)) {
    ps.punchEnabled = trackArmed;
    storageSyncLoopState();
    onInfoPunchOrLoopToggled(ps.punchEnabled);
    saveSessionWhenIdle();
  }
}

FLASHMEM static void applyPendingMidiWaveMute() {
  if (pendingWaveEditTapTrack < 0 || pendingWaveEditTapTrack >= NUM_MIDI_TRACKS) {
    cancelMidiPendingWaveMute();
    return;
  }
  int t = pendingWaveEditTapTrack;
  cancelMidiPendingWaveMute();
  if (transport.mode == TransportMode::Running &&
      midiTracks[t].armMode != ArmMode::Off &&
      midiTracks[t].recWindowActive) {
    armMidiTrack(t, ArmMode::Off);
  } else {
    stepMidiTrackArm(t);
  }
  uiForceRedraw();
}

FLASHMEM void flushMidiPendingWaveEdit() {
  applyPendingMidiWaveMute();
}

FLASHMEM void serviceMidiPendingWaveMute(uint8_t currentKeys, bool editUsedAsMod) {
  if (pendingWaveEditTapTrack < 0) return;
  if (currentPage() != Page::Midi || noteEdActive || trackEditPhase() != TrackEditPhase::Off) {
    cancelMidiPendingWaveMute();
    return;
  }
  if (currentKeys & (BTN_OPT | BTN_SHIFT)) {
    cancelMidiPendingWaveMute();
    return;
  }
  uint32_t elapsed = (uint32_t)(millis() - pendingWaveEditTapMs);
  if (currentKeys & BTN_EDIT) {
    if (editUsedAsMod || elapsed > WAVE_EDIT_DOUBLE_TAP_MAX_MS) {
      cancelMidiPendingWaveMute();
    }
    return;
  }
  if (elapsed >= WAVE_EDIT_MUTE_DELAY_MS) {
    applyPendingMidiWaveMute();
  }
}

FLASHMEM static const char *midiHeaderTitle() {
  if (midiMsgModalOpen) {
    snprintf(midiSeqHdrBuf, sizeof(midiSeqHdrBuf), "M%d:MSG", constrain((int)midiMsgTrack + 1, 1, 8));
    return midiSeqHdrBuf;
  }
  if (noteEdActive) {
    snprintf(midiSeqHdrBuf, sizeof(midiSeqHdrBuf), "M%d:SEQ", constrain(noteEdTrack + 1, 1, 8));
    return midiSeqHdrBuf;
  }
  const char *teTitle = trackEditHeaderTitle(Page::Midi);
  return teTitle ? teTitle : "MIDI";
}

FLASHMEM void invalidateMidiNoteEditorCache() {
  memset(prevPianoStripKey, 0, sizeof(prevPianoStripKey));
}

FLASHMEM static void midiInvalidateCache() {
  memset(prevMidiTrackKey, 0, sizeof(prevMidiTrackKey));
  memset(prevMidiWaveBorder, 0, sizeof(prevMidiWaveBorder));
  invalidateMidiNoteEditorCache();
}

FLASHMEM static void drawMidiTrackRow(int visSlot, int t, const TimelineFrameCtx &ctx, bool full) {
  const MidiTrack &mt = midiTracks[t];
  const bool anySolo = anyTrackSolo();
  const bool silencedBySolo = anySolo && !mt.solo;
  const int y = SY(74) + visSlot * SY(41);
  const int h = SY(39);
  const bool rowSel = (midiRow == t);
  const int selC = rowSel ? midiCell : -1;
  const bool staticDue = full || uiTierDue(6);

  // Cell 0: Track Badge & Arm Mode ("01".."08" + record circle when armed)
  if (staticDue || prevMidiTrackKey[visSlot][MID_CELL_ARM] == 0) {
    drawTrackArmBadgeCell(SX(2), y, SX(28), h, t, mt.armMode,
                          mt.muted || silencedBySolo, selC == MID_CELL_ARM,
                          COLOR_MIDI, prevMidiTrackKey[visSlot][MID_CELL_ARM], full);
  }

  // Cell 1: Trigger Mode ("TRG", highlighted only when ON)
  if (staticDue || prevMidiTrackKey[visSlot][MID_CELL_TRIG] == 0) {
    drawTrackTrigBadgeCell(SX(32), y, SX(32), h, mt.trigMode, selC == MID_CELL_TRIG,
                           COLOR_MIDI, prevMidiTrackKey[visSlot][MID_CELL_TRIG], full);
  }

  // Cell 2: Scrolling MIDI Timeline (round-robin while running) + Playhead + Activity
#if defined(ARDUINO_TEENSY_MICROMOD)
  const bool rrDue = (visSlot == (int)uiTimelineRrSlot());
#else
  const bool rrDue = ((visSlot >> 1) == (int)uiTimelineRrSlot());
#endif
  const bool waveDue = full || (prevMidiTrackKey[visSlot][MID_CELL_WAVE] == 0) ||
                       uiIsImmediateFrame() || (transport.mode != TransportMode::Running) || rrDue;
  if (waveDue) {
    const int cx = SX(66), cw = SX(184);
    const int innerW = cw - 4;
    const int playCol = innerW / 2;
    const bool sel = (selC == MID_CELL_WAVE);
    uint32_t hlStart = 0, hlEnd = 0;
    bool hlEditEnd = false;
    const bool hlActive = trackEditGetHighlight(Page::Midi, t, hlStart, hlEnd, hlEditEnd);
    uint16_t border = sel ? COLOR_MIDI : (hlActive ? COLOR_WARN : MID);
    const int64_t curFrame = ctx.curFrame;
    const uint8_t zoom = ctx.zoom;
    const uint32_t winFrames = ctx.winFrames;
    const bool punchOn = ctx.punchOn;
    const int punchX0 = ctx.punchX0;
    const int punchX1 = ctx.punchX1;
    const int cp0 = constrain(punchX0, -1, innerW);
    const int cp1 = constrain(punchX1, -1, innerW);

    int hlX0 = -9999, hlX1 = -9999;
    if (hlActive) {
      hlX0 = timelineFrameToCol((int64_t)hlStart, curFrame, playCol, innerW, winFrames);
      hlX1 = timelineFrameToCol((int64_t)hlEnd, curFrame, playCol, innerW, winFrames);
    }

    uint16_t evColor = mt.muted ? DIM
                     : (mt.armMode == ArmMode::Record && mt.recWindowActive) ? COLOR_REC
                     : (mt.armMode == ArmMode::Overdub && mt.recWindowActive) ? COLOR_OVERDUB
                     : silencedBySolo ? DIM
                     : COLOR_MIDI;

    uint64_t k = hashInit();
    k = hashMix(k, (uint32_t)t);
    k = hashMix(k, border);
    k = hashMix(k, ctx.scrollStep);
    k = hashMix(k, zoom);
    k = hashMix(k, ctx.bpmKey);
    k = hashMix(k, (uint64_t)(uint32_t)(cp0 + 2) | ((uint64_t)(uint32_t)(cp1 + 2) << 16) |
                   ((uint64_t)(punchOn ? 1u : 0u) << 32) |
                   ((uint64_t)(ctx.playheadAtPunch ? 1u : 0u) << 33));
    k = hashMix(k, (uint32_t)evColor | ((uint32_t)mt.recWindowActive << 16) | ((uint32_t)transport.mode << 24));
    k = hashMix(k, mt.overviewVersion);
    k = hashMix(k, mt.eventCount);
    k = hashMix(k, (uint32_t)(mt.muted ? 1u : 0u) |
                   ((uint32_t)(mt.solo ? 1u : 0u) << 1) |
                   ((uint32_t)(silencedBySolo ? 1u : 0u) << 2) |
                   ((uint32_t)musicRoot() << 4) | ((uint32_t)musicScale() << 10));
    k = hashMix(k, (uint64_t)mt.activeNoteMask[0] | ((uint64_t)mt.activeNoteMask[1] << 32));
    k = hashMix(k, (uint64_t)mt.activeNoteMask[2] | ((uint64_t)mt.activeNoteMask[3] << 32));
    k = hashMix(k, hlActive ? ((uint64_t)(uint32_t)(hlX0 + 10000) |
                               ((uint64_t)(uint32_t)(hlX1 + 10000) << 32) |
                               ((uint64_t)hlEditEnd << 62) | (1ULL << 63))
                            : 0ULL);

    if (full || k != prevMidiTrackKey[visSlot][MID_CELL_WAVE]) {
      const bool needFullBox = full || (prevMidiTrackKey[visSlot][MID_CELL_WAVE] == 0) ||
                               (prevMidiWaveBorder[visSlot] != border);
      prevMidiTrackKey[visSlot][MID_CELL_WAVE] = k;
      prevMidiWaveBorder[visSlot] = border;
      const int innerX = 2;
      const int innerY = 2;
      const int innerH = h - 4;
      const int offX = needFullBox ? innerX : 0;
      const int offY = needFullBox ? innerY : 0;
      Surface s(needFullBox ? cw : innerW, needFullBox ? h : innerH);
      if (needFullBox) {
        s.drawBox(BG, border);
      } else {
        s.fillRect(0, 0, innerW, innerH, BG);
      }

      const int midY = offY + innerH / 2;
      const uint16_t hlFill = blend565(COLOR_MIDI, BG, 56);

      // 1. Background, punch/selection regions, timeline ticks, and center reference line
      if (punchOn) {
        int px0 = max(0, punchX0);
        int px1 = min(innerW - 1, punchX1);
        if (px0 <= px1) {
          s.fillRect(offX + px0, offY, px1 - px0 + 1, innerH, GREY_12);
        }
      }
      if (hlActive) {
        int hx0 = max(0, hlX0);
        int hx1 = min(innerW - 1, hlX1);
        if (hx0 <= hx1) {
          int hw = hx1 - hx0 + 1;
          s.fillRect(offX + hx0, offY, hw, innerH, hlFill);
          s.fillRect(offX + hx0, offY, hw, 1, COLOR_MIDI);
          s.fillRect(offX + hx0, offY + innerH - 1, hw, 1, COLOR_MIDI);
        }
      }

      drawTimelineTicksInWindow(s, offX, offY, innerW, innerH, curFrame, playCol, winFrames, bpm, zoom);

      int zeroCol = max(0, timelineFrameToCol(0, curFrame, playCol, innerW, winFrames));
      if (zeroCol < innerW) {
        s.fillRect(offX + zeroCol, midY, innerW - zeroCol, 1, DARK);
      }

      // 2. Recorded MIDI notes rendered as 2px horizontal lines from Note-On to Note-Off,
      //    placed vertically within the waveform view according to note number (0..127)
      uint32_t evCnt = 0;
      const MidiEvent *evs = midiSeqEvents(t, evCnt);
      if (evs && evCnt > 0) {
        const uint32_t startTick = ctx.startTick;
        const uint32_t endTick = ctx.endTick;
        const uint32_t curTick = ctx.curTick;
        const int64_t windowTicks = ctx.windowTicks;

        const int noteH = 2;
        const int topY = offY + 1;
        const int botY = offY + innerH - 1 - noteH;
        const int spanY = max(1, botY - topY);

        auto drawNoteSpan = [&](uint8_t note, uint32_t t0, uint32_t t1) FLASHMEM {
          if (t1 < t0) t1 = t0;
          if (t1 < startTick || t0 > endTick) return;
          int64_t rel0 = (int64_t)t0 - (int64_t)curTick;
          int64_t rel1 = (int64_t)t1 - (int64_t)curTick;
          int x0 = playCol + (int)((rel0 * innerW) / windowTicks);
          int x1 = playCol + (int)((rel1 * innerW) / windowTicks);
          if (x1 < 0 || x0 >= innerW) return;
          int cx0 = constrain(x0, 0, innerW - 1);
          int cx1 = constrain(x1, cx0, innerW - 1);
          int barW = max(1, cx1 - cx0 + 1);
          int ny = botY - ((int)(note & 0x7F) * spanY + 63) / 127;
          s.fillRect(offX + cx0, ny, barW, noteH, evColor);
        };

        uint32_t noteOnTick[128];
        uint32_t openMask[4] = {};
        int openCount = 0;

        auto isOpen = [&](uint8_t n) -> bool {
          return (openMask[n >> 5] & (1u << (n & 31))) != 0;
        };
        auto setOpen = [&](uint8_t n, uint32_t tk) {
          uint32_t bit = 1u << (n & 31);
          if (!(openMask[n >> 5] & bit)) {
            openMask[n >> 5] |= bit;
            openCount++;
          }
          noteOnTick[n] = tk;
        };
        auto clearOpen = [&](uint8_t n) {
          uint32_t bit = 1u << (n & 31);
          if (openMask[n >> 5] & bit) {
            openMask[n >> 5] &= ~bit;
            openCount--;
          }
        };

        uint32_t startIdx = 0;
        const uint32_t lookbehindTicks = MIDI_PPQN * 32u; // 8 bars lookbehind for sustained notes
        if (evCnt > 64 && startTick > lookbehindTicks) {
          uint32_t seekTick = startTick - lookbehindTicks;
          uint32_t lo = 0, hi = evCnt;
          while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            if (evs[mid].tick < seekTick) lo = mid + 1;
            else hi = mid;
          }
          startIdx = lo;
        }

        // 2a. Faint 1px line for recorded CC (0xB0) and Pitch Bend (0xE0) events while values are changing
        const uint16_t ccColor = blend565(evColor, BG, 115);
        const int ccTopY = offY + 1;
        const int ccBotY = offY + innerH - 2;
        const int ccSpanY = max(1, ccBotY - ccTopY);
        constexpr uint32_t CC_ACTIVE_GAP_TICKS = MIDI_PPQN; // 1 beat max gap while actively changing

        auto drawCcSegment = [&](uint32_t t0, int y0, uint32_t t1, int y1) FLASHMEM {
          if (t1 < t0) t1 = t0;
          if (t1 < startTick || t0 > endTick) return;
          int64_t rel0 = (int64_t)t0 - (int64_t)curTick;
          int64_t rel1 = (int64_t)t1 - (int64_t)curTick;
          int x0 = playCol + (int)((rel0 * innerW) / windowTicks);
          int x1 = playCol + (int)((rel1 * innerW) / windowTicks);
          if (x1 < 0 || x0 >= innerW) return;
          if (x0 == x1) {
            int ymin = min(y0, y1);
            int ymax = max(y0, y1);
            s.fillRect(offX + x0, ymin, 1, ymax - ymin + 1, ccColor);
            return;
          }
          int cx0 = max(0, x0);
          int cx1 = min(innerW - 1, x1);
          int dx = x1 - x0;
          int dy = y1 - y0;
          int prevY = y0 + (cx0 - x0) * dy / dx;
          for (int cx = cx0; cx <= cx1; cx++) {
            int curY = y0 + (cx - x0) * dy / dx;
            int ymin = min(prevY, curY);
            int ymax = max(prevY, curY);
            s.fillRect(offX + cx, ymin, 1, ymax - ymin + 1, ccColor);
            prevY = curY;
          }
        };

        struct CcLineSlot {
          uint8_t ccNum;
          uint8_t lastVal;
          uint32_t lastTick;
          bool active;
        };
        CcLineSlot ccSlots[4] = {};
        bool pbActive = false;
        uint16_t pbLastVal14 = 8192;
        uint32_t pbLastTick = 0;

        for (uint32_t i = startIdx; i < evCnt; i++) {
          const MidiEvent &e = evs[i];
          if (e.tick > endTick + CC_ACTIVE_GAP_TICKS) break;
          uint8_t hi = e.status & 0xF0;
          if (hi == 0xB0) {
            uint8_t ccNum = e.data1 & 0x7F;
            uint8_t val = e.data2 & 0x7F;
            int slot = -1;
            int oldestSlot = 0;
            for (int sIdx = 0; sIdx < 4; sIdx++) {
              if (ccSlots[sIdx].active && ccSlots[sIdx].ccNum == ccNum) {
                slot = sIdx;
                break;
              }
              if (!ccSlots[sIdx].active) {
                oldestSlot = sIdx;
              } else if (ccSlots[oldestSlot].active && ccSlots[sIdx].lastTick < ccSlots[oldestSlot].lastTick) {
                oldestSlot = sIdx;
              }
            }
            if (slot >= 0) {
              uint32_t dt = (e.tick >= ccSlots[slot].lastTick) ? (e.tick - ccSlots[slot].lastTick) : (CC_ACTIVE_GAP_TICKS + 1u);
              if (dt <= CC_ACTIVE_GAP_TICKS && val != ccSlots[slot].lastVal) {
                int y0 = ccBotY - ((int)ccSlots[slot].lastVal * ccSpanY + 63) / 127;
                int y1 = ccBotY - ((int)val * ccSpanY + 63) / 127;
                drawCcSegment(ccSlots[slot].lastTick, y0, e.tick, y1);
              }
              ccSlots[slot].lastVal = val;
              ccSlots[slot].lastTick = e.tick;
            } else {
              ccSlots[oldestSlot] = {ccNum, val, e.tick, true};
            }
          } else if (hi == 0xE0) {
            uint16_t val14 = (uint16_t)(((e.data2 & 0x7F) << 7) | (e.data1 & 0x7F));
            if (pbActive) {
              uint32_t dt = (e.tick >= pbLastTick) ? (e.tick - pbLastTick) : (CC_ACTIVE_GAP_TICKS + 1u);
              if (dt <= CC_ACTIVE_GAP_TICKS && val14 != pbLastVal14) {
                int y0 = ccBotY - ((int)pbLastVal14 * ccSpanY + 8191) / 16383;
                int y1 = ccBotY - ((int)val14 * ccSpanY + 8191) / 16383;
                drawCcSegment(pbLastTick, y0, e.tick, y1);
              }
            }
            pbActive = true;
            pbLastVal14 = val14;
            pbLastTick = e.tick;
          }
        }

        // 2b. Recorded MIDI notes rendered on top as 2px horizontal lines from Note-On to Note-Off
        for (uint32_t i = startIdx; i < evCnt; i++) {
          const MidiEvent &e = evs[i];
          if (e.tick > endTick && openCount <= 0) break;

          if (isMidiMsgEvent(e)) {
            if (e.tick >= startTick && e.tick <= endTick) {
              int64_t rel = (int64_t)e.tick - (int64_t)curTick;
              int mx = playCol + (int)((rel * innerW) / windowTicks);
              if (mx >= 0 && mx < innerW) {
                int mw = min(max(1, SX(2)), innerW - mx);
                s.fillRect(offX + mx, offY, mw, 2, (mt.muted || silencedBySolo) ? DIM : ACCENT);
              }
            }
            continue;
          }

          uint8_t hi = e.status & 0xF0;
          uint8_t note = e.data1 & 0x7F;
          bool isNoteOn = (hi == 0x90 && e.data2 > 0);
          bool isNoteOff = (hi == 0x80 || (hi == 0x90 && e.data2 == 0));

          if (isNoteOn) {
            if (isOpen(note)) {
              drawNoteSpan(note, noteOnTick[note], e.tick);
              if (e.tick > endTick) {
                clearOpen(note);
                continue;
              }
            }
            if (e.tick <= endTick) {
              setOpen(note, e.tick);
            }
          } else if (isNoteOff) {
            if (isOpen(note)) {
              drawNoteSpan(note, noteOnTick[note], e.tick);
              clearOpen(note);
            }
          }
        }

        if (openCount > 0) {
          for (uint8_t n = 0; n < 128; n++) {
            if (isOpen(n)) {
              uint32_t t0 = noteOnTick[n];
              uint32_t t1 = (transport.mode == TransportMode::Running && curTick > t0) ? curTick : t0;
              drawNoteSpan(n, t0, t1);
            }
          }
        }
      }

      // 3. Punch boundaries, region edit edges, and center playhead
      const uint16_t punchBarCol = punchOn ? COLOR_MIDI : COLOR_MIDI_PUNCH_DIM;
      if (punchX0 >= 0 && punchX0 < innerW) {
        s.drawDottedVLine(offX + punchX0, offY, innerH, punchBarCol);
      }
      if (punchX1 >= 0 && punchX1 < innerW) {
        s.drawDottedVLine(offX + punchX1, offY, innerH, punchBarCol);
      }
      if (hlActive) {
        if (hlX0 >= 0 && hlX0 < innerW) {
          bool isActiveEdge = (trackEditPhase() == TrackEditPhase::SelectRegion) ? !hlEditEnd : true;
          s.fillRect(offX + hlX0, offY, 1, innerH, isActiveEdge ? COLOR_WARN : COLOR_MIDI);
        }
        if (hlX1 >= 0 && hlX1 < innerW) {
          bool isActiveEdge = (trackEditPhase() == TrackEditPhase::SelectRegion) ? hlEditEnd : true;
          s.fillRect(offX + hlX1, offY, 1, innerH, isActiveEdge ? COLOR_WARN : COLOR_MIDI);
        }
      }
      const uint16_t phColor = mt.recWindowActive ? COLOR_REC : INK;
      if (ctx.playheadAtPunch) {
        s.drawDashedVLine(offX + playCol, offY, innerH, phColor, punchOn ? GREY_12 : BG);
      } else {
        s.fillRect(offX + playCol, offY, 1, innerH, phColor);
      }

      const bool hasLeftStatus = mt.muted || mt.solo || (mt.eventCount == 0);
      if (mt.muted) {
        s.drawText(SX(6) - (innerX - offX), SY(8) - (innerY - offY), "MUTED", DIM, BG);
      } else if (mt.solo) {
        s.drawText(SX(6) - (innerX - offX), SY(8) - (innerY - offY), "SOLO", COLOR_WARN, BG);
      } else if (mt.eventCount == 0) {
        s.drawText(SX(6) - (innerX - offX), SY(8) - (innerY - offY), "EMPTY", DIM, BG);
      }

      const bool anyNoteActive = (mt.activeNoteMask[0] | mt.activeNoteMask[1] |
                                  mt.activeNoteMask[2] | mt.activeNoteMask[3]) != 0;
      if (anyNoteActive) {
        char act[48];
        act[0] = '\0';
        size_t pos = 0;
        const int maxTextW = cw - (hasLeftStatus ? SX(48) : SX(10));
        for (uint8_t n = 0; n < 128; n++) {
          if (mt.activeNoteMask[n >> 5] & (1u << (n & 31))) {
            char noteName[8];
            musicFormatNoteOctave(n, musicRoot(), musicScale(), noteName, sizeof(noteName));
            char cand[10];
            int cLen = snprintf(cand, sizeof(cand), "%s%s", (pos > 0) ? " " : "", noteName);
            if (cLen <= 0 || pos + (size_t)cLen >= sizeof(act)) break;
            if (pos > 0 && textWidth(act) + textWidth(cand) > maxTextW) break;
            memcpy(act + pos, cand, (size_t)cLen + 1);
            pos += (size_t)cLen;
          }
        }
        if (act[0] != '\0') {
          s.drawText((cw - (innerX - offX)) - textWidth(act) - SX(4),
                     SY(8) - (innerY - offY), act, COLOR_MIDI, BG);
        }
      }
      s.blit(needFullBox ? cx : (cx + innerX), needFullBox ? y : (y + innerY));
    }
  }

  // Cell 3: MIDI Input Channel (2-line "IN" / "OFF", "ALL", "C01".."C16")
  if (staticDue || prevMidiTrackKey[visSlot][MID_CELL_INCH] == 0) {
    char chStr[8];
    if (mt.inChannel == MIDI_IN_OFF) snprintf(chStr, sizeof(chStr), "OFF");
    else if (mt.inChannel == 0) snprintf(chStr, sizeof(chStr), "ALL");
    else snprintf(chStr, sizeof(chStr), "C%02d", (int)mt.inChannel);
    drawTwoLineParamBox(SX(252), y, SX(32), h, "IN", chStr,
                        selC == MID_CELL_INCH, mt.inChannel != MIDI_IN_OFF, COLOR_MIDI,
                        SY(7), SY(21), prevMidiTrackKey[visSlot][MID_CELL_INCH], full);
  }

  // Cell 4: MIDI Output Destination (2-line "OUT" / "OFF", "C01".."C16", "I01".."I08")
  if (staticDue || prevMidiTrackKey[visSlot][MID_CELL_OUTCH] == 0) {
    char chStr[8];
    if (mt.outChannel == 0) {
      snprintf(chStr, sizeof(chStr), "OFF");
    } else if (mt.outChannel >= 17) {
      snprintf(chStr, sizeof(chStr), "I%02d", (int)mt.outChannel - 16);
    } else {
      snprintf(chStr, sizeof(chStr), "C%02d", (int)mt.outChannel);
    }
    drawTwoLineParamBox(SX(286), y, SX(32), h, "OUT", chStr,
                        selC == MID_CELL_OUTCH, mt.outChannel != 0, COLOR_MIDI,
                        SY(7), SY(21), prevMidiTrackKey[visSlot][MID_CELL_OUTCH], full);
  }
}

FLASHMEM static void midiDrawPage(bool full) {
  syncMidiScroll();
  drawTransportBar(midiRow == TRANSPORT_ROW, midiCell, full);
  const int cw = SX(184);
  const int innerW = cw - 4;
  TimelineFrameCtx ctx;
  computeTimelineFrameCtx(ctx, innerW, innerW / 2);
  for (int vis = 0; vis < VISIBLE_TRACK_ROWS; vis++) {
    drawMidiTrackRow(vis, midiScroll + vis, ctx, full);
    keepStreaming();
  }
}

FLASHMEM void midiRememberTrackCursor() {
  if (midiRow >= 0 && midiRow < TRACK_ROWS) {
    lastMidiTrackRow = midiRow;
    lastMidiTrackCell = (midiCell >= 0 && midiCell < MID_CELL_COUNT) ? midiCell : -1;
  }
}

FLASHMEM int midiPreferredTrack() {
  if (midiRow >= 0 && midiRow < TRACK_ROWS) return midiRow;
  if (lastMidiTrackRow >= 0 && lastMidiTrackRow < TRACK_ROWS) return lastMidiTrackRow;
  return 0;
}

FLASHMEM void midiRestoreLastTrackCursor() {
  int row = (lastMidiTrackRow >= 0 && lastMidiTrackRow < TRACK_ROWS) ? lastMidiTrackRow : 0;
  int cell = (lastMidiTrackRow >= 0 && lastMidiTrackRow < TRACK_ROWS &&
              lastMidiTrackCell >= 0 && lastMidiTrackCell < MID_CELL_COUNT)
                 ? lastMidiTrackCell
                 : MID_CELL_WAVE;
  midiRow = row;
  midiCell = cell;
  lastMidiTrackRow = row;
  lastMidiTrackCell = cell;
  syncMidiScroll();
}

FLASHMEM static void enterMidiTopArea() {
  int targetRow = isTopAreaRow(lastTopAreaRow) ? lastTopAreaRow : TRANSPORT_ROW;
  midiRow = targetRow;
  lastTopAreaRow = targetRow;
  if (targetRow == HEADER_ROW) {
    headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
  } else if (targetRow == INFO_ROW) {
    midiCell = constrain(lastTopAreaCell, 0, activeInfoCellCount() - 1);
    lastTopAreaCell = midiCell;
  } else {
    midiCell = constrain(lastTopAreaCell, 0, TR_CELL_COUNT - 1);
    lastTopAreaCell = midiCell;
  }
}

FLASHMEM void midiSyncCursorFromAudio() {
  if (audioRow == HEADER_ROW) {
    midiRow = HEADER_ROW;
    lastTopAreaRow = HEADER_ROW;
    headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
  } else if (audioRow == INFO_ROW) {
    midiRow = INFO_ROW;
    midiCell = constrain(audioCell, 0, activeInfoCellCount() - 1);
    lastTopAreaRow = INFO_ROW;
    lastTopAreaCell = midiCell;
  } else if (audioRow == TRANSPORT_ROW) {
    midiRow = TRANSPORT_ROW;
    midiCell = constrain(audioCell, 0, TR_CELL_COUNT - 1);
    lastTopAreaRow = TRANSPORT_ROW;
    lastTopAreaCell = midiCell;
  } else {
    midiRestoreLastTrackCursor();
  }
}

FLASHMEM static void midiOnShiftNavigate(uint8_t dir) {
  applyPendingMidiWaveMute();
  if (trackEditIsActive()) {
    if (dir & BTN_DOWN) {
      trackEditCancel();
    }
    return;
  }
  if (dir & BTN_LEFT) {
    midiRememberTrackCursor();
    audioSyncCursorFromMidi();
    setPage(Page::Audio);
  } else if (dir & BTN_RIGHT) {
    midiRememberTrackCursor();
    int refTrack = (midiRow >= 0 && midiRow < TRACK_ROWS)
                       ? midiRow
                       : constrain(lastMidiTrackRow, 0, TRACK_ROWS - 1);
    if (midiTracks[refTrack].outChannel >= 17) {
      instListCursor = constrain((int)midiTracks[refTrack].outChannel - 17, 0, NUM_INSTRUMENTS - 1);
    }
    setPage(Page::Instruments);
  } else if (dir & BTN_UP) {
    if (!isTopAreaRow(midiRow)) {
      midiRememberTrackCursor();
      enterMidiTopArea();
      uiForceRedraw();
    } else {
      setPage(lastRow1Page());
    }
  } else if (dir & BTN_DOWN) {
    if (isTopAreaRow(midiRow)) {
      midiRestoreLastTrackCursor();
      uiForceRedraw();
    } else {
      midiRememberTrackCursor();
      setPage(Page::Master);
    }
  }
}

FLASHMEM static void midiOnCursorMove(int dx, int dy, uint8_t dir) {
  (void)dir;
  applyPendingMidiWaveMute();
  const TrackEditPhase tep = trackEditPhase();
  if (tep == TrackEditPhase::PickPasteTrack) {
    if (dy != 0) {
      midiRow = constrain(midiRow + dy, 0, TRACK_ROWS - 1);
      syncMidiScroll();
    }
    midiCell = MID_CELL_WAVE;
    lastMidiTrackRow = midiRow;
    lastMidiTrackCell = midiCell;
    uiForceRedraw();
    return;
  }
  const bool lockHeaderForTe = (tep == TrackEditPhase::SelectRegion || tep == TrackEditPhase::PickPastePos);
  if (dy != 0) {
    if (lockHeaderForTe) {
      // Keep cursor in HEADER_ROW while positioning Track Edit region or paste start
    } else if (isTopAreaRow(midiRow)) {
      int topIdx = (midiRow == HEADER_ROW) ? 0 : (midiRow == INFO_ROW ? 1 : 2);
      topIdx = constrain(topIdx + dy, 0, 2);
      midiRow = (topIdx == 0) ? HEADER_ROW : (topIdx == 1 ? INFO_ROW : TRANSPORT_ROW);
      lastTopAreaRow = midiRow;
      if (midiRow != HEADER_ROW) {
        int maxC = (midiRow == TRANSPORT_ROW) ? (TR_CELL_COUNT - 1) : (activeInfoCellCount() - 1);
        midiCell = constrain(lastTopAreaCell, 0, maxC);
        lastTopAreaCell = midiCell;
      }
    } else {
      midiRow = constrain(midiRow + dy, 0, TRACK_ROWS - 1);
      syncMidiScroll();
    }
    if (midiRow == HEADER_ROW) {
      headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
    } else if (midiRow == TRANSPORT_ROW) {
      midiCell = constrain(midiCell, 0, TR_CELL_COUNT - 1);
    } else if (midiRow == INFO_ROW) {
      midiCell = constrain(midiCell, 0, activeInfoCellCount() - 1);
    } else {
      midiCell = constrain(midiCell, 0, MID_CELL_COUNT - 1);
    }
  }
  if (dx != 0) {
    if (midiRow == HEADER_ROW) {
      headerCell = constrain(headerCell + dx, 0, HEADER_CELL_COUNT - 1);
    } else {
      int maxCell = (midiRow == TRANSPORT_ROW) ? (TR_CELL_COUNT - 1)
                  : (midiRow == INFO_ROW)      ? (activeInfoCellCount() - 1)
                                               : (MID_CELL_COUNT - 1);
      midiCell = constrain(midiCell + dx, 0, maxCell);
      if (midiRow == TRANSPORT_ROW || midiRow == INFO_ROW) {
        lastTopAreaCell = midiCell;
      }
    }
  }
  if (midiRow >= 0 && midiRow < TRACK_ROWS) {
    lastMidiTrackRow = midiRow;
    lastMidiTrackCell = midiCell;
  }
  uiForceRedraw();
}

FLASHMEM static void midiOnOptAdjust(int dx, int dy, int delta) {
  cancelMidiPendingWaveMute();
  if (midiRow == HEADER_ROW) {
    handleHeaderCellOptAdjust(headerCell, dx, dy);
    return;
  }
  if (midiRow < TRACK_ROWS) {
    int t = midiRow;
    MidiTrack &tr = midiTracks[t];
    if (midiCell == MID_CELL_ARM) {
      int m = ((int)tr.armMode + delta + 3) % 3;
      armMidiTrack(t, (ArmMode)m);
    } else if (midiCell == MID_CELL_TRIG) {
      tr.trigMode = (tr.trigMode == TrigMode::Manual) ? TrigMode::Threshold : TrigMode::Manual;
      saveSessionWhenIdle();
    } else if (midiCell == MID_CELL_INCH) {
      midiSeqStepInChannel(t, delta);
      saveSessionWhenIdle();
    } else if (midiCell == MID_CELL_OUTCH) {
      midiSeqStepOutChannel(t, dy, delta);
      saveSessionWhenIdle();
    }
    uiForceRedraw();
  } else if (midiRow == INFO_ROW) {
    handleInfoCellOptAdjust(midiCell, dx, dy, delta);
  } else if (midiRow == TRANSPORT_ROW) {
    handleTransportCellOptAdjust(midiCell, dx, dy, delta);
  }
}

FLASHMEM static void midiOnEditPress(bool shiftHeld) {
  if (trackEditPhase() == TrackEditPhase::PickPasteTrack) {
    if (!shiftHeld && midiRow >= 0 && midiRow < TRACK_ROWS) {
      trackEditBeginPastePositioning(midiRow);
    }
    return;
  }
  if (midiRow == HEADER_ROW) {
    handleHeaderCellEditPress(shiftHeld);
    return;
  }
  if (midiRow == TRANSPORT_ROW) {
    handleTransportCellAction(midiCell, shiftHeld);
    return;
  }
  if (midiRow == INFO_ROW) {
    handleInfoCellEditPress(midiCell, shiftHeld);
    return;
  }
  int t = midiRow;
  MidiTrack &tr = midiTracks[t];
  if (midiCell == MID_CELL_WAVE) {
    const bool recNow = (transport.mode == TransportMode::Running) &&
                        (tr.armMode != ArmMode::Off) &&
                        tr.recWindowActive;
    if (recNow) {
      cancelMidiPendingWaveMute();
      armMidiTrack(t, ArmMode::Off);
      uiForceRedraw();
    } else if (shiftHeld) {
      cancelMidiPendingWaveMute();
      stepMidiWavePunchAndArm(t);
      uiForceRedraw();
    } else {
      uint32_t nowMs = millis();
      if (pendingWaveEditTapTrack == t &&
          (uint32_t)(nowMs - pendingWaveEditTapMs) <= WAVE_EDIT_DOUBLE_TAP_MAX_MS) {
        cancelMidiPendingWaveMute();
        openMidiNoteEditor(t);
        return;
      }
      if (pendingWaveEditTapTrack >= 0 && pendingWaveEditTapTrack != t) {
        applyPendingMidiWaveMute();
      }
      pendingWaveEditTapTrack = t;
      pendingWaveEditTapMs = nowMs;
    }
  } else if (midiCell == MID_CELL_ARM) {
    if (shiftHeld) {
      handleTogglePunchWindow();
    } else {
      stepMidiTrackArm(t);
      uiForceRedraw();
    }
  } else if (midiCell == MID_CELL_TRIG) {
    tr.trigMode = (tr.trigMode == TrigMode::Manual) ? TrigMode::Threshold : TrigMode::Manual;
    saveSessionWhenIdle();
    uiForceRedraw();
  } else if (midiCell == MID_CELL_INCH) {
    if (shiftHeld) {
      appToggleMidiTrackMute(t);
    } else {
      appToggleMidiTrackSolo(t);
    }
    uiForceRedraw();
  } else if (midiCell == MID_CELL_OUTCH) {
    if (shiftHeld && tr.outChannel >= 17) {
      instListCursor = constrain((int)tr.outChannel - 17, 0, NUM_INSTRUMENTS - 1);
      if (fmSynthIsSlotEmpty(instListCursor)) {
        instTypeCursor = 0;
        setPage(Page::InstrumentType);
      } else {
        setPage(Page::InstrumentEdit);
      }
      return;
    }
    midiSeqCycleOutChannel(t);
    saveSessionWhenIdle();
    uiForceRedraw();
  }
}

FLASHMEM static void midiOnResetParam() {
  cancelMidiPendingWaveMute();
  if (midiRow == HEADER_ROW) {
    handleHeaderCellReset(headerCell);
    return;
  }
  if (midiRow < TRACK_ROWS) {
    int t = midiRow;
    if (midiCell == MID_CELL_WAVE) {
      openClearTrackModal(Page::Midi, t);
    } else if (midiCell == MID_CELL_ARM) {
      armMidiTrack(t, ArmMode::Off);
    } else if (midiCell == MID_CELL_TRIG) {
      midiTracks[t].trigMode = TrigMode::Manual;
      saveSessionWhenIdle();
    } else if (midiCell == MID_CELL_INCH) {
      midiTracks[t].inChannel = 0;  // Omni
      saveSessionWhenIdle();
    } else if (midiCell == MID_CELL_OUTCH) {
      midiSeqSetOutChannel(t, (uint8_t)(17 + t));
      saveSessionWhenIdle();
    }
    uiForceRedraw();
  } else if (midiRow == INFO_ROW) {
    handleInfoCellReset(midiCell);
  } else if (midiRow == TRANSPORT_ROW) {
    handleTransportCellReset(midiCell);
  }
}

PROGMEM static const PageOps MIDI_PAGE_OPS = {
  Page::Midi,
  midiHeaderTitle,
  nullptr,
  midiInvalidateCache,
  midiDrawPage,
  midiOnShiftNavigate,
  midiOnCursorMove,
  midiOnOptAdjust,
  midiOnEditPress,
  midiOnResetParam
};

FLASHMEM const PageOps &pageMidiOps() {
  return MIDI_PAGE_OPS;
}

// ============================================================================
// MIDI Note Sequence Editor (1.5-Octave Piano Roll + 1/32nd Timeline Grid)
// ============================================================================
FLASHMEM bool isMidiNoteEditorOpen() {
  return noteEdActive;
}

FLASHMEM bool isMidiNoteEditorToolBarOpen() {
  return noteEdActive && noteEdToolBarOpen;
}

FLASHMEM static int buildActiveEditorStamp(uint8_t baseNote, uint8_t outNotes[MUSIC_MAX_CHORD_NOTES]) {
  return musicBuildStampChord(baseNote, musicRoot(), musicScale(),
                              noteEdStampShape, noteEdStampInv, outNotes,
                              noteEdAddExt, noteEdAddBass);
}

// Build 128-bit mask of keys that expand to 2x height (main cursor + active chord ghost tones)
FLASHMEM static void buildExpandedKeyMask(uint32_t outMask[4], int &outMinNote, int &outMaxNote, int &outCount) {
  memset(outMask, 0, sizeof(uint32_t) * 4);
  if (noteEdCursorNote >= PIANO_ROW_MIDI_MSG) {
    outMinNote = PIANO_ROW_MIDI_MSG;
    outMaxNote = PIANO_ROW_MIDI_MSG;
    outCount = 1;
    return;
  }
  const int cur = constrain(noteEdCursorNote, 0, 127);
  outMask[cur >> 5] |= (1u << (cur & 31));
  outMinNote = cur;
  outMaxNote = cur;
  outCount = 1;

  if (!noteEdHasPickup && noteEdStampShape != STAMP_SINGLE) {
    uint8_t chordNotes[MUSIC_MAX_CHORD_NOTES];
    int cnt = buildActiveEditorStamp((uint8_t)cur, chordNotes);
    for (int i = 0; i < cnt; i++) {
      int n = (int)(chordNotes[i] & 0x7F);
      uint32_t bit = 1u << (n & 31);
      if (!(outMask[n >> 5] & bit)) {
        outMask[n >> 5] |= bit;
        outCount++;
      }
      if (n < outMinNote) outMinNote = n;
      if (n > outMaxNote) outMaxNote = n;
    }
  }
}

// Exact pixel height for a given MIDI note row:
// - Highlighted cursor / chord keys: 12px (Model:01) / 16px (Model:02)
// - Un-highlighted C / MIDI MSG landmark rows: 6px (Model:01) / 8px (Model:02)
// - All other un-highlighted keys:    4px (Model:01) /  6px (Model:02)
static constexpr int PIANO_SMALL_KEY_H =
#if defined(ARDUINO_TEENSY_MICROMOD)
    6;
#else
    4;
#endif

FLASHMEM static inline int pianoRowHeightPx(int note, const uint32_t expMask[4]) {
  constexpr int cKeyH    = SY(6);  // 6px on Model:01, 8px on Model:02
  constexpr int tallKeyH = SY(12); // 12px on Model:01, 16px on Model:02
  if (note >= PIANO_ROW_MIDI_MSG) {
    return (noteEdCursorNote == PIANO_ROW_MIDI_MSG) ? tallKeyH : cKeyH;
  }
  int n = constrain(note, 0, 127);
  if ((expMask[n >> 5] & (1u << (n & 31))) != 0) {
    return tallKeyH;
  }
  return ((n % 12) == 0) ? cKeyH : PIANO_SMALL_KEY_H;
}

// Highest baseNote whose [baseNote..PIANO_ROW_MIDI_MSG] suffix fits MIDI MSG row at full height inside totalOverlayH
FLASHMEM static int computeMaxValidPianoBase(int totalOverlayH, const uint32_t expMask[4]) {
  int maxValidBase = 0;
  int suffixPx = 0;
  for (int n = PIANO_ROW_MIDI_MSG; n >= 0; n--) {
    int h = pianoRowHeightPx(n, expMask);
    if (suffixPx + h > totalOverlayH) {
      maxValidBase = min(PIANO_ROW_MIDI_MSG, n + 1);
      break;
    }
    suffixPx += h;
    maxValidBase = n;
  }
  return maxValidBase;
}

// Compute [outLoBase..outHiBase] keeping targetMin >= wantBotPx from bottom and targetMax >= wantTopPx from top
FLASHMEM static void computeFramedBaseRange(int targetMin, int targetMax,
                                            int wantBotPx, int wantTopPx,
                                            int totalOverlayH, int maxValidBase,
                                            const uint32_t expMask[4],
                                            int &outLoBase, int &outHiBase) {
  int hiBase = targetMin;
  int accBot = 0;
  while (hiBase > 0 && accBot < wantBotPx) {
    hiBase--;
    accBot += pianoRowHeightPx(hiBase, expMask);
  }
  hiBase = min(hiBase, maxValidBase);

  const int topH = pianoRowHeightPx(targetMax, expMask);
  const int maxAllowed = max(topH, totalOverlayH - wantTopPx);
  int loBase = targetMax;
  int accSpan = topH;
  while (loBase > 0) {
    int nextH = pianoRowHeightPx(loBase - 1, expMask);
    if (accSpan + nextH > maxAllowed) break;
    loBase--;
    accSpan += nextH;
  }
  loBase = min(loBase, maxValidBase);

  outLoBase = loBase;
  outHiBase = hiBase;
}

// Dead-zone vertical camera with Smart Chord Framing & 3-tier pixel height accounting
FLASHMEM static void syncNoteEditorViewport() {
  constexpr int totalOverlayH = SCREEN_H - SY(24); // 216px on Model:01, 288px on Model:02
  const int cur = constrain(noteEdCursorNote, 0, PIANO_ROW_MIDI_MSG);
  const bool onMsgRow = (cur == PIANO_ROW_MIDI_MSG);
  uint32_t expMask[4];
  int minReq = cur, maxReq = cur, expCount = 1;
  buildExpandedKeyMask(expMask, minReq, maxReq, expCount);

  const int maxValidBase = computeMaxValidPianoBase(totalOverlayH, expMask);

  const bool chordActive = !onMsgRow && !noteEdHasPickup && (noteEdStampShape != STAMP_SINGLE);
  const bool optPrevNow = !onMsgRow && noteEdOptPreview && inputOptHeld();
  const bool twoLineChordBox = !onMsgRow && !noteEdHasPickup &&
                               (chordActive || optPrevNow) &&
                               (noteEdPlacing || selNoteCount <= 0 || optPrevNow);
  const int wantTopPx = SY(24);
  const int wantBotPx = twoLineChordBox ? SY(35) : SY(24);
  const int minTopClearPx = noteEdToolBarOpen ? (SY(20) + SY(3) + 1) : SY(4);
  const int minBotClearPx = twoLineChordBox ? (SY(30) + SY(2) + 2) : SY(4);

  int reqSpanPx = 0;
  for (int n = minReq; n <= maxReq; n++) {
    reqSpanPx += pianoRowHeightPx(n, expMask);
  }

  int base = constrain(noteEdBaseNote, 0, maxValidBase);
  if (reqSpanPx <= totalOverlayH) {
    int effTopPx = wantTopPx;
    int effBotPx = wantBotPx;
    if (reqSpanPx + effTopPx + effBotPx > totalOverlayH) {
      int remPx = totalOverlayH - reqSpanPx;
      if (remPx >= minTopClearPx + minBotClearPx) {
        int extra = remPx - (minTopClearPx + minBotClearPx);
        effTopPx = minTopClearPx + extra / 2;
        effBotPx = minBotClearPx + (extra - extra / 2);
      } else if (twoLineChordBox && !noteEdToolBarOpen) {
        effTopPx = min(remPx, SY(4));
        effBotPx = remPx - effTopPx;
      } else if (noteEdToolBarOpen && !twoLineChordBox) {
        effBotPx = min(remPx, SY(4));
        effTopPx = remPx - effBotPx;
      } else {
        effTopPx = remPx / 2;
        effBotPx = remPx - effTopPx;
      }
    }

    int loBase = 0, hiBase = maxValidBase;
    computeFramedBaseRange(minReq, maxReq, effBotPx, effTopPx,
                           totalOverlayH, maxValidBase, expMask, loBase, hiBase);
    if (loBase > hiBase) {
      int loZero = 0, hiZero = maxValidBase;
      computeFramedBaseRange(minReq, maxReq, 0, 0,
                             totalOverlayH, maxValidBase, expMask, loZero, hiZero);
      int mid = constrain((loBase + hiBase) / 2, min(loZero, hiZero), max(loZero, hiZero));
      loBase = mid;
      hiBase = mid;
    }
    base = constrain(base, loBase, hiBase);
  } else {
    // Extreme chord exceeding screen height: center around chord midpoint while keeping main cursor inside dead-zone
    int loCur = 0, hiCur = maxValidBase;
    computeFramedBaseRange(cur, cur, minBotClearPx, minTopClearPx,
                           totalOverlayH, maxValidBase, expMask, loCur, hiCur);
    int targetHalf = reqSpanPx / 2 + totalOverlayH / 2;
    int midBase = maxReq;
    int acc = pianoRowHeightPx(maxReq, expMask);
    while (midBase > 0 && acc + pianoRowHeightPx(midBase - 1, expMask) <= targetHalf) {
      midBase--;
      acc += pianoRowHeightPx(midBase, expMask);
    }
    base = constrain(midBase, min(loCur, hiCur), max(loCur, hiCur));
  }

  noteEdBaseNote = constrain(base, 0, maxValidBase);
}

FLASHMEM static void auditionNoteEditorStamp(uint8_t baseNote, uint8_t vel, bool singleOnly) {
  uint8_t outCh = midiTracks[noteEdTrack].outChannel;
  if (outCh < 17 || outCh > MAX_MIDI_OUT_CHAN || vel == 0) return;
  int instIdx = (int)outCh - 17;
  if (singleOnly || noteEdStampShape == STAMP_SINGLE) {
    fmSynthAudition(instIdx, baseNote, vel, 220);
    return;
  }
  uint8_t chordNotes[MUSIC_MAX_CHORD_NOTES];
  int cnt = buildActiveEditorStamp(baseNote, chordNotes);
  fmSynthAuditionNotes(instIdx, chordNotes, cnt, vel, 240);
}

FLASHMEM static int findSelectedNoteAt(uint8_t note, uint32_t tick) {
  const uint32_t stepTicks = MIDI_PPQN / 8;
  const uint32_t endTick = tick + stepTicks;
  for (int i = 0; i < selNoteCount; i++) {
    if (selNotes[i].note == note &&
        selNotes[i].startTick < endTick &&
        selNotes[i].endTick > tick) {
      return i;
    }
  }
  return -1;
}

FLASHMEM static bool isExactNoteInSelection(uint8_t note, uint32_t startTick, uint32_t endTick) {
  for (int i = 0; i < selNoteCount; i++) {
    if (selNotes[i].note == note &&
        selNotes[i].startTick == startTick &&
        selNotes[i].endTick == endTick) {
      return true;
    }
  }
  return false;
}

FLASHMEM static void commitSelectedNotes(bool keepSelected) {
  if (selNoteCount <= 0) {
    selNoteCount = 0;
    selLifted = false;
    return;
  }
  if (selLifted) {
    const uint32_t maxTick = framesToMidiTicks(MAX_REC_FRAMES, bpm);
    bool poolFull = false;
    for (int i = 0; i < selNoteCount; i++) {
      midiSeqInsertNoteFast(noteEdTrack, selNotes[i].note,
                            selNotes[i].startTick, selNotes[i].endTick,
                            selNotes[i].velocity, maxTick, &poolFull);
    }
    midiSeqFinalizeBatchEdit(noteEdTrack, bpm);
    if (poolFull) {
      uiShowToast("MIDI POOL FULL");
    }
    selLifted = false;
  }
  if (!keepSelected) {
    selNoteCount = 0;
  }
}

FLASHMEM bool midiNoteEditorHasSelection() {
  return noteEdActive && selNoteCount > 0;
}

FLASHMEM void midiNoteEditorClearSelection() {
  if (!noteEdActive || selNoteCount <= 0) return;
  commitSelectedNotes(false);
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorFlushSelectionForPlay() {
  if (!noteEdActive || selNoteCount <= 0) return;
  commitSelectedNotes(true);
}

FLASHMEM void midiNoteEditorSyncToPlayhead() {
  if (!noteEdActive || noteEdPlacing) return;
  noteEdTick = snapFrameToNoteEdTick(transport.tapeFrame);
}

FLASHMEM void openMidiNoteEditor(int track) {
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  if (timelineZoom > ZOOM_4_BARS) {
    timelineZoom = ZOOM_4_BARS;
  }
  noteEdTrack = constrain(track, 0, NUM_MIDI_TRACKS - 1);
  noteEdTick = snapFrameToNoteEdTick(transport.tapeFrame);
  appSeekTapeToMidiTick(noteEdTick);

  noteEdCursorNote = 60; // Always start Piano Roll pitch cursor on C4 (Middle C = MIDI 60)
  noteEdBaseNote = PIANO_DEFAULT_BASE_NOTE; // Octave-aligned C2..E6 default window

  noteEdPlacing = false;
  noteEdHasPickup = false;
  noteEdToolBarOpen = false;
  noteEdOptPreview = false;
  midiMsgModalOpen = false;
  extStepCount = 0;
  extStepHeldCount = 0;
  selNoteCount = 0;
  selLifted = false;
  memset(selNotes, 0, sizeof(selNotes));
  noteEdVelocity = 100;
  noteEdStartTick = noteEdTick;
  noteEdActive = true;
  syncNoteEditorViewport();
  invalidateMidiNoteEditorCache();
  uiShowToast("", 0);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorCommitIfPlacing() {
  if (!noteEdActive || !noteEdPlacing) return;
  const uint32_t maxTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));
  const uint32_t curGrid = activeNoteEdGridTicks();
  const uint32_t startTick = min(noteEdStartTick, maxTick - 1u);
  uint32_t endTick = min(maxTick, (noteEdTick > startTick) ? noteEdTick : (startTick + curGrid));
  if (endTick <= startTick) endTick = min(maxTick, startTick + 1u);
  uint8_t vel = (uint8_t)constrain(noteEdVelocity, 1, 127);

  bool poolFull = false;
  if (noteEdHasPickup || noteEdStampShape == STAMP_SINGLE) {
    midiSeqInsertNoteFast(noteEdTrack, (uint8_t)noteEdCursorNote, startTick, endTick, vel, maxTick, &poolFull);
  } else {
    uint8_t chordNotes[MUSIC_MAX_CHORD_NOTES];
    int cnt = buildActiveEditorStamp((uint8_t)noteEdCursorNote, chordNotes);
    for (int i = 0; i < cnt; i++) {
      midiSeqInsertNoteFast(noteEdTrack, chordNotes[i], startTick, endTick, vel, maxTick, &poolFull);
    }
  }
  midiSeqFinalizeBatchEdit(noteEdTrack, bpm);
  if (poolFull) {
    uiShowToast("MIDI POOL FULL");
  }
  noteEdPlacing = false;
  noteEdHasPickup = false;
  noteEdTick = startTick;
  appSeekTapeToMidiTick(noteEdTick);
}

FLASHMEM void closeMidiNoteEditor() {
  if (midiMsgModalOpen) {
    closeMidiMsgModal(true);
  }
  if (!noteEdActive) return;
  midiNoteEditorCommitIfPlacing();
  commitSelectedNotes(false);
  noteEdActive = false;
  noteEdPlacing = false;
  noteEdHasPickup = false;
  noteEdToolBarOpen = false;
  noteEdOptPreview = false;
  extStepCount = 0;
  extStepHeldCount = 0;
  midiRow = constrain(noteEdTrack, 0, TRACK_ROWS - 1);
  midiCell = MID_CELL_WAVE;
  syncMidiScroll();
  invalidateMidiNoteEditorCache();
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorToggleToolBar() {
  if (!noteEdActive) return;
  noteEdToolBarOpen = !noteEdToolBarOpen;
  syncNoteEditorViewport();
  invalidateMidiNoteEditorCache();
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorToolBarDir(uint8_t dir) {
  if (!noteEdActive || !noteEdToolBarOpen) return;
  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  if (dx != 0) {
    noteEdToolCol = constrain(noteEdToolCol + dx, 0, 3);
    uiForceRedraw();
  }
}

FLASHMEM void midiNoteEditorToolBarAdjust(int delta) {
  if (!noteEdActive || delta == 0) return;
  if (noteEdToolCol == 0) {
    musicStepRoot(delta);
  } else if (noteEdToolCol == 1) {
    musicStepScale(delta);
  } else if (noteEdToolCol == 2) {
    noteEdStampShape = (uint8_t)(((int)noteEdStampShape + delta + STAMP_SHAPE_COUNT) % STAMP_SHAPE_COUNT);
    if (noteEdStampShape == STAMP_SINGLE) {
      noteEdAddExt = false;
      noteEdAddBass = false;
    }
    if (noteEdCursorNote < PIANO_ROW_MIDI_MSG) {
      auditionNoteEditorStamp((uint8_t)noteEdCursorNote, (uint8_t)constrain(noteEdVelocity, 1, 127), false);
    }
  } else {
    noteEdStepAdv = (uint8_t)constrain((int)noteEdStepAdv + delta, 0, (int)STEP_ADV_COUNT - 1);
  }
  syncNoteEditorViewport();
  invalidateMidiNoteEditorCache();
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorPlayDir(int dx, int dy) {
  if (!noteEdActive) return;
  bool changed = false;
  if (dy != 0) {
    int step = (dy > 0) ? 1 : -1;
    noteEdStampShape = (uint8_t)(((int)noteEdStampShape + step + STAMP_SHAPE_COUNT) % STAMP_SHAPE_COUNT);
    if (noteEdStampShape == STAMP_SINGLE) {
      noteEdAddExt = false;
      noteEdAddBass = false;
    }
    changed = true;
  }
  if (dx != 0 && noteEdStampShape != STAMP_SINGLE) {
    noteEdStampInv = (uint8_t)constrain((int)noteEdStampInv + dx, (int)PERF_INV_NEG2, (int)PERF_INV_POS2);
    changed = true;
  }
  if (changed) {
    syncNoteEditorViewport();
    if (noteEdCursorNote < PIANO_ROW_MIDI_MSG) {
      auditionNoteEditorStamp((uint8_t)noteEdCursorNote, (uint8_t)constrain(noteEdVelocity, 1, 127), noteEdHasPickup);
    }
    invalidateMidiNoteEditorCache();
    uiForceRedraw();
  }
}

FLASHMEM void midiNoteEditorOptDir(uint8_t dir) {
  if (!noteEdActive) return;
  int dy = ((dir & BTN_UP) ? 1 : 0) - ((dir & BTN_DOWN) ? 1 : 0);
  const bool left  = (dir & BTN_LEFT) != 0;
  const bool right = (dir & BTN_RIGHT) != 0;
  if (noteEdCursorNote >= PIANO_ROW_MIDI_MSG) {
    if (dy < 0) {
      noteEdCursorNote = musicStepScaleNote(127, 0, musicRoot(), musicScale(),
                                            noteEdStampShape != STAMP_SINGLE);
      syncNoteEditorViewport();
      invalidateMidiNoteEditorCache();
      uiForceRedraw();
    }
    return;
  }
  bool changed = false;

  if (right && !left) {
    if (noteEdStampShape == STAMP_SINGLE) {
      noteEdStampShape = STAMP_TRIAD;
      noteEdAddExt = true;
    } else {
      noteEdAddExt = !noteEdAddExt;
    }
    changed = true;
  } else if (left && !right) {
    if (noteEdStampShape == STAMP_SINGLE) {
      noteEdStampShape = STAMP_TRIAD;
      noteEdAddBass = true;
    } else {
      noteEdAddBass = !noteEdAddBass;
    }
    changed = true;
  }

  if (dy != 0) {
    noteEdCursorNote = musicStepScaleNote(noteEdCursorNote, dy, musicRoot(), musicScale(),
                                          noteEdStampShape != STAMP_SINGLE);
    changed = true;
  }

  if (changed) {
    noteEdOptPreview = true;
    syncNoteEditorViewport();
    auditionNoteEditorStamp((uint8_t)noteEdCursorNote, (uint8_t)constrain(noteEdVelocity, 1, 127), noteEdHasPickup);
    invalidateMidiNoteEditorCache();
    uiForceRedraw();
  }
}

FLASHMEM void midiNoteEditorExternalMidi(bool noteOn, uint8_t note, uint8_t vel) {
  if (!noteEdActive || transport.mode != TransportMode::Stopped) return;
  note &= 0x7F;
  if (noteOn && vel > 0) {
    noteEdCursorNote = (int)note;
    syncNoteEditorViewport();
    if (noteEdStepAdv == 0) {
      uiForceRedraw();
      return;
    }
    if (extStepHeldCount == 0) {
      extStepCount = 0;
      extStepVel = vel;
    }
    extStepHeldCount = (uint8_t)min(16, (int)extStepHeldCount + 1);
    bool dup = false;
    for (uint8_t i = 0; i < extStepCount; i++) {
      if (extStepCaptured[i] == note) { dup = true; break; }
    }
    if (!dup && extStepCount < MUSIC_MAX_CHORD_NOTES) {
      extStepCaptured[extStepCount++] = note;
    }
    uiForceRedraw();
    return;
  }

  // Note Off: when last held external key releases in Step-Advance mode, commit the chord/note and step!
  if (extStepHeldCount > 0) {
    extStepHeldCount--;
    if (extStepHeldCount == 0 && extStepCount > 0 && noteEdStepAdv > 0) {
      const uint32_t stepTk = activeNoteEdGridTicks();
      const uint32_t maxTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));
      const uint32_t t0 = min(noteEdTick, maxTick - 1u);
      const uint32_t t1 = min(maxTick, t0 + max(1u, stepTk));
      bool poolFull = false;
      for (uint8_t i = 0; i < extStepCount; i++) {
        midiSeqInsertNoteFast(noteEdTrack, extStepCaptured[i], t0, t1, extStepVel, maxTick, &poolFull);
      }
      midiSeqFinalizeBatchEdit(noteEdTrack, bpm);
      if (poolFull) {
        uiShowToast("MIDI POOL FULL");
      }
      noteEdCursorNote = (int)extStepCaptured[0];
      syncNoteEditorViewport();
      noteEdTick = min(t0 + stepTk, maxTick - 1u);
      appSeekTapeToMidiTick(noteEdTick);
      extStepCount = 0;
      uiForceRedraw();
    }
  }
}

FLASHMEM void midiNoteEditorDir(uint8_t dir, bool shiftHeld) {
  if (!noteEdActive) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
    noteEdTick = snapFrameToNoteEdTick(transport.tapeFrame);
  }

  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  int dy = ((dir & BTN_UP) ? 1 : 0) - ((dir & BTN_DOWN) ? 1 : 0);
  const uint32_t maxTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));
  const uint32_t curGrid = activeNoteEdGridTicks();

  if (noteEdPlacing) {
    bool changed = false;
    if (dx != 0) {
      uint32_t step = shiftHeld ? MIDI_PPQN : curGrid;
      int64_t nextTk = constrain((int64_t)noteEdTick + (int64_t)dx * (int64_t)step,
                                 (int64_t)noteEdStartTick, (int64_t)maxTick);
      noteEdTick = (uint32_t)nextTk;
      appSeekTapeToMidiTick(noteEdTick);
      changed = true;
    }
    if (dy != 0) {
      if (shiftHeld) {
        int nextVel = constrain(noteEdVelocity + dy, 1, 127);
        if (nextVel != noteEdVelocity) {
          noteEdVelocity = nextVel;
          changed = true;
        }
      } else {
        int nextNote = constrain(noteEdCursorNote + dy, 0, 127);
        if (nextNote != noteEdCursorNote) {
          noteEdCursorNote = nextNote;
          syncNoteEditorViewport();
          auditionNoteEditorStamp((uint8_t)noteEdCursorNote,
                                  (uint8_t)constrain(noteEdVelocity, 1, 127), noteEdHasPickup);
          changed = true;
        }
      }
    }
    if (changed) {
      uiForceRedraw();
    }
    return;
  }

  if (dx != 0) {
    uint32_t step = curGrid;
    if (shiftHeld) {
      if (noteEdStepAdv == 0) {
        step = MIDI_PPQN;
      } else {
        step = (curGrid >= MIDI_PPQN) ? songTimeSigBarTicks() : MIDI_PPQN;
      }
    }
    int64_t nextTk;
    if (dx > 0) {
      nextTk = (int64_t)((((uint64_t)noteEdTick / (uint64_t)step) + 1ULL) * (uint64_t)step);
    } else {
      uint32_t rem = noteEdTick % step;
      if (rem != 0u) {
        nextTk = (int64_t)(noteEdTick - rem);
      } else {
        nextTk = (noteEdTick >= step) ? (int64_t)(noteEdTick - step) : 0LL;
      }
    }
    noteEdTick = (uint32_t)constrain(nextTk, 0LL, (int64_t)maxTick - 1LL);
    appSeekTapeToMidiTick(noteEdTick);
  }
  if (dy != 0) {
    int pitchStep = dy * (shiftHeld ? 5 : 1);
    noteEdCursorNote = constrain(noteEdCursorNote + pitchStep, 0, PIANO_ROW_MIDI_MSG);
    syncNoteEditorViewport();
  }
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorMoveSelected(uint8_t dir) {
  if (!noteEdActive || noteEdPlacing || selNoteCount <= 0) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
    noteEdTick = snapFrameToNoteEdTick(transport.tapeFrame);
  }

  const uint32_t moveTicks = activeNoteEdGridTicks();
  const uint32_t maxAllowedTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));

  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  int dy = ((dir & BTN_UP) ? 1 : 0) - ((dir & BTN_DOWN) ? 1 : 0);
  if (dx == 0 && dy == 0) return;

  uint8_t minNote = 127, maxNote = 0;
  uint32_t minStartTick = 0xFFFFFFFFu, maxEndTick = 0;
  for (int i = 0; i < selNoteCount; i++) {
    if (selNotes[i].note < minNote) minNote = selNotes[i].note;
    if (selNotes[i].note > maxNote) maxNote = selNotes[i].note;
    if (selNotes[i].startTick < minStartTick) minStartTick = selNotes[i].startTick;
    if (selNotes[i].endTick > maxEndTick) maxEndTick = selNotes[i].endTick;
  }

  if (dy > 0) dy = min(dy, 127 - (int)maxNote);
  else if (dy < 0) dy = max(dy, -(int)minNote);

  int32_t dTick = dx * (int32_t)moveTicks;
  if (dTick < 0) {
    if ((uint32_t)(-dTick) > minStartTick) dTick = -(int32_t)minStartTick;
  } else if (dTick > 0) {
    uint32_t room = (maxAllowedTick > maxEndTick) ? (maxAllowedTick - maxEndTick) : 0u;
    if ((uint32_t)dTick > room) dTick = (int32_t)room;
  }

  if (dy == 0 && dTick == 0) return;

  if (!selLifted) {
    for (int i = 0; i < selNoteCount; i++) {
      midiSeqDeleteExactNote(noteEdTrack, selNotes[i].note,
                             selNotes[i].startTick, selNotes[i].endTick, bpm);
    }
    selLifted = true;
  }

  for (int i = 0; i < selNoteCount; i++) {
    selNotes[i].note = (uint8_t)((int)selNotes[i].note + dy);
    selNotes[i].startTick = (uint32_t)((int64_t)selNotes[i].startTick + (int64_t)dTick);
    selNotes[i].endTick = (uint32_t)((int64_t)selNotes[i].endTick + (int64_t)dTick);
  }

  if (dy != 0) {
    noteEdCursorNote = constrain(noteEdCursorNote + dy, 0, 127);
    syncNoteEditorViewport();
    uint8_t outCh = midiTracks[noteEdTrack].outChannel;
    if (outCh >= 17 && outCh <= MAX_MIDI_OUT_CHAN) {
      uint8_t audNotes[VOICES_PER_INSTRUMENT];
      int audCnt = 0;
      uint8_t audVel = 100;
      for (int i = 0; i < selNoteCount && audCnt < VOICES_PER_INSTRUMENT; i++) {
        if (selNotes[i].velocity > 0) {
          if (audCnt == 0) audVel = selNotes[i].velocity;
          audNotes[audCnt++] = selNotes[i].note;
        }
      }
      if (audCnt > 0) {
        fmSynthAuditionNotes((int)outCh - 17, audNotes, audCnt, audVel, 180);
      }
    }
  }

  if (dTick != 0) {
    int64_t nextTk = constrain((int64_t)noteEdTick + (int64_t)dTick, 0LL, (int64_t)maxAllowedTick - 1LL);
    noteEdTick = (uint32_t)nextTk;
    appSeekTapeToMidiTick(noteEdTick);
  }

  markSongDirty();
  uiForceRedraw();
}

FLASHMEM void midiNoteEditorEditPress(bool shiftHeld) {
  if (!noteEdActive) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
    noteEdTick = snapFrameToNoteEdTick(transport.tapeFrame);
  }

  const uint32_t stepTicks = MIDI_PPQN / 8; // 60 ticks per 1/32nd
  const uint32_t maxTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));

  if (noteEdCursorNote >= PIANO_ROW_MIDI_MSG) {
    if (shiftHeld || noteEdPlacing) return;
    if (selNoteCount > 0) {
      commitSelectedNotes(false);
    }
    const uint32_t cellTick = (noteEdTick / stepTicks) * stepTicks;
    openMidiMsgModal(noteEdTrack, cellTick);
    return;
  }

  if (shiftHeld && !noteEdPlacing) {
    uint32_t curTick = noteEdTick;
    uint8_t curNote = (uint8_t)constrain(noteEdCursorNote, 0, 127);
    int existingIdx = findSelectedNoteAt(curNote, curTick);
    if (existingIdx >= 0) {
      if (selLifted) {
        if (!midiSeqInsertNote(noteEdTrack, selNotes[existingIdx].note,
                               selNotes[existingIdx].startTick, selNotes[existingIdx].endTick,
                               selNotes[existingIdx].velocity, bpm)) {
          uiShowToast("MIDI POOL FULL");
        }
      }
      for (int i = existingIdx; i + 1 < selNoteCount; i++) {
        selNotes[i] = selNotes[i + 1];
      }
      selNoteCount--;
      if (selNoteCount <= 0) {
        selNoteCount = 0;
        selLifted = false;
      }
      uiForceRedraw();
      return;
    }

    uint32_t foundStartTick = 0, foundEndTick = 0;
    uint8_t foundVel = 100;
    if (midiSeqFindNoteAt(noteEdTrack, curNote, curTick,
                          foundStartTick, foundEndTick, foundVel)) {
      if (selNoteCount < MAX_SELECTED_NOTES) {
        if (selLifted) {
          midiSeqDeleteExactNote(noteEdTrack, curNote, foundStartTick, foundEndTick, bpm);
        }
        selNotes[selNoteCount++] = {
          foundStartTick,
          max(foundStartTick + 1u, foundEndTick),
          curNote,
          (uint8_t)constrain((int)foundVel, 1, 127)
        };
        uint8_t outCh = midiTracks[noteEdTrack].outChannel;
        if (outCh >= 17 && outCh <= MAX_MIDI_OUT_CHAN && foundVel > 0) {
          fmSynthAudition((int)outCh - 17, curNote, foundVel, 180);
        }
      }
      uiForceRedraw();
      return;
    }

    if (selNoteCount > 0) {
      // Empty space with active multi-selection: paste starting at curTick, shifted relative to lowest selected note
      if (selLifted) {
        commitSelectedNotes(true);
      }

      uint8_t minNote = 127, maxNote = 0;
      uint32_t minStartTick = 0xFFFFFFFFu;
      for (int i = 0; i < selNoteCount; i++) {
        if (selNotes[i].note < minNote) minNote = selNotes[i].note;
        if (selNotes[i].note > maxNote) maxNote = selNotes[i].note;
        if (selNotes[i].startTick < minStartTick) minStartTick = selNotes[i].startTick;
      }

      const int pitchDelta = constrain((int)curNote - (int)minNote, -(int)minNote, 127 - (int)maxNote);
      const uint32_t maxTick = framesToMidiTicks(MAX_REC_FRAMES, bpm);
      SelectedNoteEntry pasted[MAX_SELECTED_NOTES];
      int pastedCount = 0;
      bool poolFull = false;
      uint8_t audNotes[VOICES_PER_INSTRUMENT];
      int audCnt = 0;
      uint8_t audVel = 100;

      for (int i = 0; i < selNoteCount; i++) {
        uint64_t relStart = (uint64_t)(selNotes[i].startTick - minStartTick);
        uint64_t dur = (uint64_t)max(1u, selNotes[i].endTick - selNotes[i].startTick);
        uint64_t nStart64 = (uint64_t)curTick + relStart;
        if (nStart64 >= (uint64_t)maxTick) continue;
        uint32_t nStart = (uint32_t)nStart64;
        uint32_t nEnd = (uint32_t)min((uint64_t)maxTick, nStart64 + dur);
        if (nEnd <= nStart) nEnd = min(maxTick, nStart + 1u);
        if (nEnd <= nStart) continue;

        uint8_t nPitch = (uint8_t)((int)selNotes[i].note + pitchDelta);
        uint8_t nVel = (uint8_t)constrain((int)selNotes[i].velocity, 1, 127);
        if (midiSeqInsertNoteFast(noteEdTrack, nPitch, nStart, nEnd, nVel, maxTick, &poolFull)) {
          if (pastedCount < MAX_SELECTED_NOTES) {
            pasted[pastedCount++] = {nStart, nEnd, nPitch, nVel};
          }
          if (selNotes[i].startTick < minStartTick + stepTicks && audCnt < VOICES_PER_INSTRUMENT) {
            if (audCnt == 0) audVel = nVel;
            audNotes[audCnt++] = nPitch;
          }
        }
      }

      if (pastedCount > 0) {
        midiSeqFinalizeBatchEdit(noteEdTrack, bpm);
        memcpy(selNotes, pasted, (size_t)pastedCount * sizeof(SelectedNoteEntry));
        selNoteCount = pastedCount;
        selLifted = false;
        uint8_t outCh = midiTracks[noteEdTrack].outChannel;
        if (outCh >= 17 && outCh <= MAX_MIDI_OUT_CHAN && audCnt > 0) {
          fmSynthAuditionNotes((int)outCh - 17, audNotes, audCnt, audVel, 180);
        }
      }
      if (poolFull) {
        uiShowToast("MIDI POOL FULL");
      }
      invalidateMidiNoteEditorCache();
      uiForceRedraw();
    }
    return;
  }

  if (!noteEdPlacing && selNoteCount > 0) {
    commitSelectedNotes(false);
  }

  if (!noteEdPlacing) {
    uint32_t curTick = noteEdTick;
    uint32_t foundStartTick = 0, foundEndTick = 0;
    uint8_t foundVel = 100;
    if (midiSeqFindNoteAt(noteEdTrack, (uint8_t)noteEdCursorNote, curTick,
                          foundStartTick, foundEndTick, foundVel)) {
      // Cursor is on an already placed note: snapshot for cancel, pick it up, and jump cursor to note end
      noteEdOrigNote = (uint8_t)constrain(noteEdCursorNote, 0, 127);
      noteEdOrigVel = (uint8_t)constrain((int)foundVel, 1, 127);
      noteEdOrigStartTick = foundStartTick;
      noteEdOrigEndTick = foundEndTick;
      noteEdOrigCursorTick = noteEdTick;
      noteEdHasPickup = true;
      midiSeqDeleteNoteAt(noteEdTrack, (uint8_t)noteEdCursorNote, curTick, bpm);
      noteEdPlacing = true;
      noteEdVelocity = constrain((int)foundVel, 1, 127);
      noteEdStartTick = min(foundStartTick, maxTick - 1u);
      noteEdTick = constrain(max(noteEdStartTick + 1u, foundEndTick),
                             min(maxTick, noteEdStartTick + 1u), maxTick);
      appSeekTapeToMidiTick(noteEdTick);
    } else if (noteEdStepAdv > 0) {
      // Step-Advance Mode: stamp note/chord immediately with step duration and advance cursor
      const uint32_t stepTk = activeNoteEdGridTicks();
      const uint32_t startTick = min(noteEdTick, maxTick - 1u);
      const uint32_t endTick = min(maxTick, startTick + max(1u, stepTk));
      uint8_t vel = (uint8_t)constrain(noteEdVelocity, 1, 127);
      bool poolFull = false;
      if (noteEdStampShape == STAMP_SINGLE) {
        midiSeqInsertNoteFast(noteEdTrack, (uint8_t)noteEdCursorNote, startTick, endTick, vel, maxTick, &poolFull);
      } else {
        uint8_t chordNotes[MUSIC_MAX_CHORD_NOTES];
        int cnt = buildActiveEditorStamp((uint8_t)noteEdCursorNote, chordNotes);
        for (int i = 0; i < cnt; i++) {
          midiSeqInsertNoteFast(noteEdTrack, chordNotes[i], startTick, endTick, vel, maxTick, &poolFull);
        }
      }
      midiSeqFinalizeBatchEdit(noteEdTrack, bpm);
      if (poolFull) {
        uiShowToast("MIDI POOL FULL");
      }
      auditionNoteEditorStamp((uint8_t)noteEdCursorNote, vel, false);
      noteEdTick = min(startTick + stepTk, maxTick - 1u);
      appSeekTapeToMidiTick(noteEdTick);
      uiForceRedraw();
      return;
    } else {
      // First EDIT press on empty cell: anchor Note-On at current cursor cell without advancing cursor
      noteEdHasPickup = false;
      noteEdPlacing = true;
      noteEdVelocity = 100;
      noteEdStartTick = min(noteEdTick, maxTick - 1u);
      noteEdTick = noteEdStartTick;
    }
    auditionNoteEditorStamp((uint8_t)noteEdCursorNote,
                            (uint8_t)constrain(noteEdVelocity, 1, 127), noteEdHasPickup);
    uiForceRedraw();
  } else {
    // Second EDIT press: commit Note-Off at current cursor position and return cursor to note start
    midiNoteEditorCommitIfPlacing();
    uiForceRedraw();
  }
}

FLASHMEM void midiNoteEditorResetPress() {
  if (!noteEdActive) return;
  if (noteEdToolBarOpen) {
    if (noteEdToolCol == 0) musicSetRoot(0);
    else if (noteEdToolCol == 1) musicSetScale(SCALE_MAJOR);
    else if (noteEdToolCol == 2) {
      noteEdStampShape = STAMP_SINGLE;
      noteEdStampInv = PERF_INV_ROOT;
      noteEdAddExt = false;
      noteEdAddBass = false;
    } else noteEdStepAdv = 0;
    invalidateMidiNoteEditorCache();
    uiForceRedraw();
    return;
  }
  if (noteEdPlacing) {
    noteEdPlacing = false;
    if (noteEdHasPickup) {
      noteEdHasPickup = false;
      midiSeqInsertNote(noteEdTrack, noteEdOrigNote, noteEdOrigStartTick,
                        noteEdOrigEndTick, noteEdOrigVel, bpm);
      noteEdCursorNote = (int)noteEdOrigNote;
      syncNoteEditorViewport();
      noteEdTick = noteEdOrigCursorTick;
    } else {
      noteEdTick = noteEdStartTick;
    }
    appSeekTapeToMidiTick(noteEdTick);
    uiForceRedraw();
    return;
  }
  if (selNoteCount > 0) {
    if (!selLifted) {
      for (int i = 0; i < selNoteCount; i++) {
        midiSeqDeleteExactNote(noteEdTrack, selNotes[i].note,
                               selNotes[i].startTick, selNotes[i].endTick, bpm);
      }
    } else {
      midiSeqRebuildAllOverviews(bpm, songMaxFrames());
      markSongDirty();
    }
    selNoteCount = 0;
    selLifted = false;
    uiForceRedraw();
    return;
  }
  if (noteEdCursorNote >= PIANO_ROW_MIDI_MSG) {
    const uint32_t stepTicks = MIDI_PPQN / 8u;
    const uint32_t cellTick = (noteEdTick / stepTicks) * stepTicks;
    if (midiSeqClearMidiMsgCell(noteEdTrack, cellTick, bpm)) {
      uiShowToast("MSG CLEARED");
      invalidateMidiNoteEditorCache();
    }
    uiForceRedraw();
    return;
  }
  const uint32_t curTick = noteEdTick;
  const uint8_t curNote = (uint8_t)constrain(noteEdCursorNote, 0, 127);
  uint32_t fStart = 0, fEnd = 0;
  uint8_t fVel = 100;
  const bool mainOnNote = midiSeqFindNoteAt(noteEdTrack, curNote, curTick, fStart, fEnd, fVel);

  if (noteEdStampShape == STAMP_SINGLE) {
    if (mainOnNote) {
      midiSeqDeleteNoteAt(noteEdTrack, curNote, curTick, bpm);
    }
    uiForceRedraw();
    return;
  }

  uint8_t chordNotes[MUSIC_MAX_CHORD_NOTES];
  const int cnt = buildActiveEditorStamp(curNote, chordNotes);

  bool allChordCursorsOnNote = (cnt > 0);
  for (int i = 0; i < cnt; i++) {
    if (!midiSeqFindNoteAt(noteEdTrack, chordNotes[i], curTick, fStart, fEnd, fVel)) {
      allChordCursorsOnNote = false;
      break;
    }
  }

  if (!mainOnNote && !allChordCursorsOnNote) {
    noteEdStampShape = STAMP_SINGLE;
    noteEdStampInv = PERF_INV_ROOT;
    noteEdAddExt = false;
    noteEdAddBass = false;
    noteEdOptPreview = false;
    syncNoteEditorViewport();
    invalidateMidiNoteEditorCache();
    uiForceRedraw();
    return;
  }

  if (mainOnNote) {
    midiSeqDeleteNoteAt(noteEdTrack, curNote, curTick, bpm);
  }
  for (int i = 0; i < cnt; i++) {
    if (chordNotes[i] != curNote) {
      midiSeqDeleteNoteAt(noteEdTrack, chordNotes[i], curTick, bpm);
    }
  }
  invalidateMidiNoteEditorCache();
  uiForceRedraw();
}

// Dual-size Piano Roll key-label glyphs:
// - Compact rows (6px on Model:01, 8px on Model:02): 4x5 glyphs on Model:01, 5x7 glyphs on Model:02
// - Expanded 2x cursor/chord rows (12px on Model:01, 16px on Model:02): 5x7 glyphs on Model:01, 7x9 glyphs on Model:02
FLASHMEM static uint64_t miniKeyGlyphBits(char c) {
  switch (c) {
    case '0': return 0b01110100011000110001100011000101110ULL;
    case '1': return 0b00100011000010000100001000010001110ULL;
    case '2': return 0b01110100010000101110100001000011111ULL;
    case '3': return 0b01110100010000100110000011000101110ULL;
    case '4': return 0b10001100011000111111000010000100001ULL;
    case '5': return 0b11111100001000011110000011000101110ULL;
    case '6': return 0b01110100001000011110100011000101110ULL;
    case '7': return 0b11111000010001000100001000010000100ULL;
    case '8': return 0b01110100011000101110100011000101110ULL;
    case '9': return 0b01110100011000101111000010000101110ULL;
    case 'A': return 0b01110100011000111111100011000110001ULL;
    case 'B': return 0b11110100011000111110100011000111110ULL;
    case 'C': return 0b01110100011000010000100001000101110ULL;
    case 'D': return 0b11110100011000110001100011000111110ULL;
    case 'E': return 0b11111100001000011110100001000011111ULL;
    case 'F': return 0b11111100001000011110100001000010000ULL;
    case 'G': return 0b01110100011000010111100011000101110ULL;
    case 'M': return 0b10001110111010110101100011000110001ULL;
    case 'S': return 0b01111100001000001110000010000111110ULL;
    case 'b': return 0b10000100001111010001100011000111110ULL;
    case 'x': return 0b00000000001000101010001000101010001ULL;
    case '#': return 0b01010010101111101010111110101001010ULL;
    default:  return 0ULL;
  }
}

FLASHMEM static void drawKeyLabel5x7(Surface &s, int x, int y, const char *str, uint16_t color, int gap) {
  int curX = x;
  for (const char *p = str; *p; p++) {
    uint64_t bits = miniKeyGlyphBits(*p);
    for (int r = 0; r < 7; r++) {
      uint8_t rowBits = (uint8_t)((bits >> ((6 - r) * 5)) & 0x1Fu);
      for (int c = 0; c < 5; c++) {
        if (rowBits & (1u << (4 - c))) {
          s.drawPixel(curX + c, y + r, color);
        }
      }
    }
    curX += 5 + gap;
  }
}

#if defined(ARDUINO_TEENSY_MICROMOD)
static constexpr int COMPACT_KEY_FONT_H = 7;
static constexpr int TALL_KEY_FONT_H    = 9;

FLASHMEM static void drawCompactKeyLabel(Surface &s, int x, int y, const char *str, uint16_t color) {
  drawKeyLabel5x7(s, x, y, str, color, 2);
}

FLASHMEM static void drawTallKeyLabel(Surface &s, int x, int y, const char *str, uint16_t color) {
  int curX = x;
  for (const char *p = str; *p; p++) {
    uint64_t bits = miniKeyGlyphBits(*p);
    int py = y;
    for (int r = 0; r < 7; r++) {
      int rh = (r == 2 || r == 4) ? 2 : 1;
      uint8_t rowBits = (uint8_t)((bits >> ((6 - r) * 5)) & 0x1Fu);
      int px = curX;
      for (int c = 0; c < 5; c++) {
        int cw = (c == 1 || c == 3) ? 2 : 1;
        if (rowBits & (1u << (4 - c))) {
          s.fillRect(px, py, cw, rh, color);
        }
        px += cw;
      }
      py += rh;
    }
    curX += 7 + 2;
  }
}
#else
static constexpr int COMPACT_KEY_FONT_H = 5;
static constexpr int TALL_KEY_FONT_H    = 7;

FLASHMEM static uint32_t miniKeyGlyphBits5(char c, int &outW) {
  outW = 4;
  switch (c) {
    case '0': return 0b0110010010100101001001100u;
    case '1': return 0b0100011000010000100011100u;
    case '2': return 0b1110000010011001000011110u;
    case '3': return 0b1110000010011000001011100u;
    case '4': return 0b1001010010111100001000010u;
    case '5': return 0b1111010000111000001011100u;
    case '6': return 0b0111010000111001001001100u;
    case '7': return 0b1111000010001000100001000u;
    case '8': return 0b0110010010011001001001100u;
    case '9': return 0b0110010010011100001011100u;
    case 'A': return 0b0110010010111101001010010u;
    case 'B': return 0b1110010010111001001011100u;
    case 'C': return 0b0111010000100001000001110u;
    case 'D': return 0b1110010010100101001011100u;
    case 'E': return 0b1111010000111001000011110u;
    case 'F': return 0b1111010000111001000010000u;
    case 'G': return 0b0111010000101101001001110u;
    case 'M': outW = 5; return 0b1000111011101011000110001u;
    case 'S': return 0b0111010000011000001011100u;
    case 'b': return 0b1000010000111001001011100u;
    case 'x': return 0b0000010010011000110010010u;
    case '#': outW = 5; return 0b0101011111010101111101010u;
    default:  return 0u;
  }
}

FLASHMEM static void drawCompactKeyLabel(Surface &s, int x, int y, const char *str, uint16_t color) {
  int curX = x;
  for (const char *p = str; *p; p++) {
    int gw = 4;
    uint32_t bits = miniKeyGlyphBits5(*p, gw);
    for (int r = 0; r < 5; r++) {
      uint8_t rowBits = (uint8_t)((bits >> ((4 - r) * 5)) & 0x1Fu);
      for (int c = 0; c < gw; c++) {
        if (rowBits & (1u << (4 - c))) {
          s.drawPixel(curX + c, y + r, color);
        }
      }
    }
    curX += gw + 1;
  }
}

FLASHMEM static void drawTallKeyLabel(Surface &s, int x, int y, const char *str, uint16_t color) {
  drawKeyLabel5x7(s, x, y, str, color, 1);
}
#endif

FLASHMEM void drawMidiNoteEditorOverlay(bool full) {
  if (!noteEdActive) return;
  if (!full && transport.mode == TransportMode::Running && !uiTierDue(2)) return;

  const uint32_t stepTicks = MIDI_PPQN / 8; // 60 ticks per 1/32nd
  const uint32_t curGridTicks = activeNoteEdGridTicks();
  const bool tripletGrid = isActiveNoteEdTriplet();
  if (transport.mode == TransportMode::Running && !noteEdPlacing) {
    const uint32_t maxTick = max(1u, framesToMidiTicks(MAX_REC_FRAMES, bpm));
    noteEdTick = min(framesToMidiTicks(transport.tapeFrame, bpm), maxTick - 1u);
  }

  constexpr int tallKeyH = SY(12); // 12px on Model:01, 16px on Model:02
  constexpr int TOTAL_OVERLAY_H = SCREEN_H - SY(24); // 216px on Model:01, 288px on Model:02
  constexpr int PIANO_TOP_Y = SY(24);
  constexpr int PIANO_W = SX(34);
  constexpr int BLACK_CAP_W = SX(20); // ~66% of inner white key width (20px on Model:01, 30px on Model:02)
  constexpr int GRID_X = PIANO_W;
  constexpr int GRID_W = SCREEN_W - PIANO_W;
  constexpr int GRID_INNER_W = GRID_W - PX;
  constexpr int PLAY_COL = GRID_INNER_W / 2;

  // Precompute active Chord Stamp preview tones & expanded key mask
  uint8_t stampPreviewNotes[MUSIC_MAX_CHORD_NOTES] = {};
  int stampPreviewCount = 0;
  uint32_t stampNoteMask[4] = {};
  uint32_t expandedKeyMask[4] = {};
  const bool cursorOnMsgRow = (noteEdCursorNote >= PIANO_ROW_MIDI_MSG);
  if (!cursorOnMsgRow) {
    uint8_t cn = (uint8_t)constrain(noteEdCursorNote, 0, 127);
    expandedKeyMask[cn >> 5] |= (1u << (cn & 31));
    if (!noteEdHasPickup && noteEdStampShape != STAMP_SINGLE) {
      stampPreviewCount = buildActiveEditorStamp(cn, stampPreviewNotes);
      for (int i = 0; i < stampPreviewCount; i++) {
        uint8_t sn = stampPreviewNotes[i] & 0x7F;
        stampNoteMask[sn >> 5] |= (1u << (sn & 31));
        expandedKeyMask[sn >> 5] |= (1u << (sn & 31));
      }
    } else {
      stampPreviewNotes[0] = cn;
      stampPreviewCount = 1;
      stampNoteMask[cn >> 5] |= (1u << (cn & 31));
    }
  }

  // Pack rows upward from baseNote into TOTAL_OVERLAY_H (12/16px highlighted, 6/8px C/MIDI MSG, 4/6px other keys)
  uint8_t stripNote[PIANO_MAX_STRIPS];
  int16_t stripY[PIANO_MAX_STRIPS];
  uint8_t stripH[PIANO_MAX_STRIPS];
  int visCount = 0;
  {
    int maxValidBase = computeMaxValidPianoBase(TOTAL_OVERLAY_H, expandedKeyMask);
    int baseNote = constrain(noteEdBaseNote, 0, maxValidBase);
    noteEdBaseNote = baseNote;

    uint8_t upNote[PIANO_MAX_STRIPS];
    uint8_t upH[PIANO_MAX_STRIPS];
    int remPx = TOTAL_OVERLAY_H;
    for (int n = baseNote; n <= PIANO_ROW_MIDI_MSG && remPx > 0 && visCount < PIANO_MAX_STRIPS; n++) {
      int wantH = pianoRowHeightPx(n, expandedKeyMask);
      if (wantH > remPx) {
        // Only absorb tiny <4px/<6px slivers into the previous row; never drop a valid >=smallKeyH top row
        if (visCount > 0 && remPx < PIANO_SMALL_KEY_H) {
          upH[visCount - 1] = (uint8_t)((int)upH[visCount - 1] + remPx);
          remPx = 0;
          break;
        }
        wantH = remPx;
      }
      upNote[visCount] = (uint8_t)n;
      upH[visCount] = (uint8_t)wantH;
      visCount++;
      remPx -= wantH;
    }
    if (remPx > 0 && visCount > 0) {
      upH[visCount - 1] = (uint8_t)((int)upH[visCount - 1] + remPx);
    }
    int curY = 0;
    for (int st = 0; st < visCount; st++) {
      int src = visCount - 1 - st;
      stripNote[st] = upNote[src];
      stripY[st] = (int16_t)curY;
      stripH[st] = upH[src];
      curY += (int)upH[src];
    }
  }
  const int botVisNote = (visCount > 0) ? (int)stripNote[visCount - 1] : noteEdBaseNote;
  const int topVisNote = (visCount > 0) ? (int)stripNote[0] : noteEdBaseNote;

  const uint8_t zoom = timelineZoom;
  const uint32_t winFrames = timelineWindowFrames(zoom, bpm);
  const int64_t windowTicks = max((int64_t)1, (int64_t)framesToMidiTicks(winFrames, bpm));
  const uint32_t curTick = (transport.mode == TransportMode::Running && !noteEdPlacing)
                               ? framesToMidiTicks(transport.tapeFrame, bpm)
                               : noteEdTick;
  const int64_t halfWinTicks = windowTicks / 2;
  const uint32_t startTick = (curTick > (uint32_t)halfWinTicks) ? (curTick - (uint32_t)halfWinTicks) : 0u;
  const uint32_t endTick = curTick + (uint32_t)halfWinTicks + stepTicks;
  const int stepPxW = constrain((int)((stepTicks * (int64_t)GRID_INNER_W + windowTicks / 2) / windowTicks),
                                2, GRID_INNER_W / 2);
  const int cursorStepPxW = constrain((int)((curGridTicks * (int64_t)GRID_INNER_W + windowTicks / 2) / windowTicks),
                                      2, GRID_INNER_W / 2);
  const uint32_t bpmKey = (uint32_t)(bpm * 10.0f + 0.5f);
  const bool trackMuted = midiTracks[noteEdTrack].muted;

  struct VisNoteBox {
    uint8_t note;
    uint8_t flags; // bit 0: cursorHit, bit 1: multiSelected
    uint8_t vel;
    uint8_t pad;
    int16_t x0;
    int16_t x1;
  };
  struct OffscreenTick {
    int16_t x0;
    int16_t x1;
    uint8_t sel;
    uint8_t pad;
  };
  struct VisMsgCell {
    int16_t x0;
    int16_t x1;
    uint8_t count;
    uint8_t hit;
  };
  static constexpr int MAX_VIS_NOTES = 160;
  static constexpr int MAX_VIS_MSG_CELLS = 64;
  static constexpr int MAX_OFFSCREEN_TICKS = 64;
  VisNoteBox visNotes[MAX_VIS_NOTES];
  int visNoteCount = 0;
  VisMsgCell visMsgCells[MAX_VIS_MSG_CELLS];
  int visMsgCellCount = 0;
  uint32_t lastMsgCellIdx = 0xFFFFFFFFu;
  const int unselVisCap = MAX_VIS_NOTES - min(selNoteCount, 64);
  OffscreenTick topTicks[MAX_OFFSCREEN_TICKS];
  OffscreenTick botTicks[MAX_OFFSCREEN_TICKS];
  int topTickCount = 0;
  int botTickCount = 0;

  auto pushOffTick = [](OffscreenTick *arr, int &cnt, int16_t x0, int16_t x1, bool sel) FLASHMEM {
    uint8_t selFlag = sel ? 1u : 0u;
    for (int i = 0; i < cnt; i++) {
      if (arr[i].sel == selFlag && x0 <= arr[i].x1 && x1 >= arr[i].x0) {
        if (x0 < arr[i].x0) arr[i].x0 = x0;
        if (x1 > arr[i].x1) arr[i].x1 = x1;
        return;
      }
    }
    if (cnt < MAX_OFFSCREEN_TICKS) {
      arr[cnt++] = {x0, x1, selFlag, 0u};
    }
  };

  auto addVisSpan = [&](uint8_t note, uint32_t t0, uint32_t t1, uint8_t vel, bool isSelected) FLASHMEM {
    if (t1 < t0) t1 = t0;
    uint32_t spanEnd = max(t0 + 1u, t1);
    if (!isSelected && !selLifted && selNoteCount > 0 && isExactNoteInSelection(note, t0, spanEnd)) {
      return;
    }
    if (t1 < startTick || t0 > endTick) return;
    int64_t rel0 = (int64_t)t0 - (int64_t)curTick;
    int64_t rel1 = (int64_t)t1 - (int64_t)curTick;
    int px0 = PLAY_COL + (int)((rel0 * GRID_INNER_W) / windowTicks);
    int px1 = PLAY_COL + (int)((rel1 * GRID_INNER_W) / windowTicks);
    if (px1 <= px0) px1 = px0 + max(2, stepPxW);
    if (px1 <= 0 || px0 >= GRID_INNER_W) return;
    int16_t cx0 = (int16_t)constrain(px0, 0, GRID_INNER_W - 1);
    int16_t cx1 = (int16_t)constrain(px1, (int)cx0 + 1, GRID_INNER_W);

    if ((int)note < botVisNote) {
      pushOffTick(botTicks, botTickCount, cx0, cx1, isSelected);
      return;
    }
    if ((int)note > topVisNote) {
      pushOffTick(topTicks, topTickCount, cx0, cx1, isSelected);
      return;
    }

    int cap = isSelected ? MAX_VIS_NOTES : unselVisCap;
    if (visNoteCount >= cap) return;
    uint8_t hit = (!noteEdPlacing && note == (uint8_t)noteEdCursorNote &&
                   t0 < curTick + stepTicks && spanEnd > curTick) ? 1u : 0u;
    uint8_t flags = hit | (isSelected ? 2u : 0u);
    uint8_t clampedVel = (uint8_t)constrain((int)vel, 1, 127);
    visNotes[visNoteCount++] = {note, flags, clampedVel, 0u, cx0, cx1};
  };

  uint32_t evCnt = 0;
  const MidiEvent *evs = midiSeqEvents(noteEdTrack, evCnt);
  if (evs && evCnt > 0) {
    uint32_t noteOnTick[128];
    uint8_t noteOnVel[128];
    uint32_t openMask[4] = {};
    int openCount = 0;
    auto isOpen = [&](uint8_t n) FLASHMEM -> bool {
      return (openMask[n >> 5] & (1u << (n & 31))) != 0;
    };
    auto setOpen = [&](uint8_t n, uint32_t tk, uint8_t v) FLASHMEM {
      uint32_t bit = 1u << (n & 31);
      if (!(openMask[n >> 5] & bit)) {
        openMask[n >> 5] |= bit;
        openCount++;
      }
      noteOnTick[n] = tk;
      noteOnVel[n] = v;
    };
    auto clearOpen = [&](uint8_t n) FLASHMEM {
      uint32_t bit = 1u << (n & 31);
      if (openMask[n >> 5] & bit) {
        openMask[n >> 5] &= ~bit;
        openCount--;
      }
    };

    uint32_t startIdx = 0;
    const uint32_t lookbehindTicks = MIDI_PPQN * 32u; // 8 bars lookbehind for sustained notes
    if (evCnt > 64 && startTick > lookbehindTicks) {
      uint32_t seekTick = startTick - lookbehindTicks;
      uint32_t lo = 0, hi = evCnt;
      while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (evs[mid].tick < seekTick) lo = mid + 1;
        else hi = mid;
      }
      startIdx = lo;
    }

    for (uint32_t i = startIdx; i < evCnt; i++) {
      const MidiEvent &e = evs[i];
      if (e.tick > endTick && openCount <= 0) break;

      if (isMidiMsgEvent(e)) {
        if (e.tick >= startTick && e.tick <= endTick) {
          uint32_t cellIdx = e.tick / stepTicks;
          if (cellIdx == lastMsgCellIdx && visMsgCellCount > 0) {
            if (visMsgCells[visMsgCellCount - 1].count < 255u) {
              visMsgCells[visMsgCellCount - 1].count++;
            }
          } else {
            lastMsgCellIdx = cellIdx;
            uint32_t t0 = cellIdx * stepTicks;
            uint32_t t1 = t0 + stepTicks;
            int64_t rel0 = (int64_t)t0 - (int64_t)curTick;
            int64_t rel1 = (int64_t)t1 - (int64_t)curTick;
            int px0 = PLAY_COL + (int)((rel0 * GRID_INNER_W) / windowTicks);
            int px1 = PLAY_COL + (int)((rel1 * GRID_INNER_W) / windowTicks);
            if (px1 <= px0) px1 = px0 + max(2, stepPxW);
            if (px1 > 0 && px0 < GRID_INNER_W) {
              int16_t cx0 = (int16_t)constrain(px0, 0, GRID_INNER_W - 1);
              int16_t cx1 = (int16_t)constrain(px1, (int)cx0 + 1, GRID_INNER_W);
              if (PIANO_ROW_MIDI_MSG > topVisNote) {
                pushOffTick(topTicks, topTickCount, cx0, cx1, true);
              } else if (visMsgCellCount < MAX_VIS_MSG_CELLS) {
                uint8_t hit = (cursorOnMsgRow && (curTick / stepTicks) == cellIdx) ? 1u : 0u;
                visMsgCells[visMsgCellCount++] = {cx0, cx1, 1u, hit};
              }
            }
          }
        }
        continue;
      }

      uint8_t hi = e.status & 0xF0;
      uint8_t note = e.data1 & 0x7F;
      bool isNoteOn = (hi == 0x90 && e.data2 > 0);
      bool isNoteOff = (hi == 0x80 || (hi == 0x90 && e.data2 == 0));

      if (isNoteOn) {
        if (isOpen(note)) {
          addVisSpan(note, noteOnTick[note], e.tick, noteOnVel[note], false);
          if (e.tick > endTick) {
            clearOpen(note);
            continue;
          }
        }
        if (e.tick <= endTick) {
          setOpen(note, e.tick, e.data2 & 0x7F);
        }
      } else if (isNoteOff) {
        if (isOpen(note)) {
          addVisSpan(note, noteOnTick[note], e.tick, noteOnVel[note], false);
          clearOpen(note);
        }
      }
    }

    if (openCount > 0) {
      for (uint8_t n = 0; n < 128; n++) {
        if (isOpen(n)) {
          uint32_t t0 = noteOnTick[n];
          uint32_t t1 = (transport.mode == TransportMode::Running && curTick > t0) ? curTick : (t0 + stepTicks);
          addVisSpan(n, t0, t1, noteOnVel[n], false);
        }
      }
    }
  }

  for (int i = 0; i < selNoteCount; i++) {
    addVisSpan(selNotes[i].note, selNotes[i].startTick, selNotes[i].endTick, selNotes[i].velocity, true);
  }

  // Determine vertical grid subdivision tick step for the current zoom level & time signature
  const uint32_t barTicks = songTimeSigBarTicks();
  const uint32_t beatTicks = (uint32_t)songTimeSigPulseEighths() * (MIDI_PPQN / 2u);
  const uint32_t eighthTicks = MIDI_PPQN / 2u;
  // 80 ticks divides every triplet grid (80, 160, 320), every pulse (240, 480, 720), and every barTicks
  uint32_t gridStepTicks = tripletGrid ? 80u : stepTicks; // ZOOM_1_BEAT / ZOOM_4_BARS
  if (zoom == ZOOM_16_BARS) {
    gridStepTicks = beatTicks;               // ZOOM_16_BARS: bars & beats only
  } else if (zoom == ZOOM_32_BARS) {
    gridStepTicks = barTicks;                // ZOOM_32_BARS: bars only
  } else if (zoom == ZOOM_FULL) {
    gridStepTicks = 16u * barTicks;          // ZOOM_FULL: every 16 bars only
  }
  const uint32_t firstGridTick = (startTick / gridStepTicks) * gridStepTicks;
  const int zeroCol = PLAY_COL - (int)(((int64_t)curTick * GRID_INNER_W) / windowTicks);
  const uint32_t scrollStep = (uint32_t)(((uint64_t)curTick * GRID_INNER_W) / (uint64_t)windowTicks);

  // Bottom-right "[note name], VEL###" / 2-Line Chord Stamp box
  if (noteEdOptPreview && !inputOptHeld()) {
    noteEdOptPreview = false;
  }
  const bool optPreviewNow = noteEdOptPreview && inputOptHeld();
  constexpr int TOP_BAR_Y  = SY(3);
  constexpr int TOP_BAR_H  = SY(20);
  bool showNoteInfoBox = false;
  bool warnInfoBox = noteEdPlacing || (selNoteCount > 0) || (noteEdStampShape != STAMP_SINGLE) || (noteEdStepAdv > 0) || optPreviewNow;
  uint8_t infoNote = (uint8_t)constrain(noteEdCursorNote, 0, 127);
  uint8_t infoVel = (uint8_t)constrain(noteEdVelocity, 1, 127);
  bool cursorOnNote = false;
  const uint32_t curMsgCellTick = (curTick / stepTicks) * stepTicks;
  const int curMsgCellCount = cursorOnMsgRow ? midiSeqCountMidiMsgAtCell(noteEdTrack, curMsgCellTick) : 0;

  if (cursorOnMsgRow) {
    showNoteInfoBox = true;
    warnInfoBox = (curMsgCellCount > 0);
  } else if (noteEdPlacing) {
    showNoteInfoBox = true;
    cursorOnNote = true;
  } else {
    int selHit = findSelectedNoteAt(infoNote, curTick);
    if (selHit >= 0) {
      cursorOnNote = true;
      infoVel = selNotes[selHit].velocity;
    } else {
      uint32_t fStart = 0, fEnd = 0;
      uint8_t fVel = 100;
      if (midiSeqFindNoteAt(noteEdTrack, infoNote, curTick, fStart, fEnd, fVel)) {
        cursorOnNote = true;
        infoVel = fVel;
      }
    }
    showNoteInfoBox = cursorOnNote || (selNoteCount > 0) || (noteEdStampShape != STAMP_SINGLE) || (noteEdStepAdv > 0) || optPreviewNow;
  }
  const bool showStampNotes = !cursorOnMsgRow && !noteEdHasPickup && ((noteEdStampShape != STAMP_SINGLE) || optPreviewNow);
  const bool twoLineInfoBox = showNoteInfoBox && showStampNotes && (optPreviewNow || selNoteCount <= 0 || noteEdPlacing);
  const int curInfoBoxH = twoLineInfoBox ? SY(30) : SY(18);
  const int curInfoBoxY = TOTAL_OVERLAY_H - 1 - SY(2) - curInfoBoxH;

  const uint8_t curRoot = musicRoot();
  const uint8_t curScl  = musicScale();

  char infoBoxStr[40]   = "";
  char infoTopStr[40]   = "";
  char infoBotStr[48]   = "";
  char infoRightStr[10] = "";
  int infoBoxX = 0, infoBoxW = 0, infoRightW = 0;
  if (showNoteInfoBox) {
    char noteLbl[8];
    musicFormatNoteOctave(infoNote, curRoot, curScl, noteLbl, sizeof(noteLbl));
    if (cursorOnMsgRow) {
      if (curMsgCellCount > 0) {
        snprintf(infoBoxStr, sizeof(infoBoxStr), "MSG: %d ACTIVE", curMsgCellCount);
      } else {
        snprintf(infoBoxStr, sizeof(infoBoxStr), "MSG (EDIT)");
      }
      infoBoxW = min(GRID_INNER_W - SX(6), max(SX(86), textWidth(infoBoxStr) + SX(12)));
    } else if (twoLineInfoBox) {
      snprintf(infoRightStr, sizeof(infoRightStr), "VEL%03u", (unsigned)infoVel);
      infoRightW = textWidth(infoRightStr);
      const int maxBoxW = GRID_INNER_W - SX(6);
      const int maxLeftW = maxBoxW - (SX(5) + SX(5) + 1 + SX(5) + infoRightW + SX(5));

      size_t nPos = 0;
      for (int i = 0; i < stampPreviewCount; i++) {
        uint8_t sn = stampPreviewNotes[i] & 0x7F;
        char oneLbl[8];
        musicFormatNoteOctave(sn, curRoot, curScl, oneLbl, sizeof(oneLbl));
        char cand[10];
        int w = snprintf(cand, sizeof(cand), "%s%s", (i > 0) ? " " : "", oneLbl);
        if (w > 0 && nPos + (size_t)w < sizeof(infoBotStr) &&
            (i == 0 || textWidth(infoBotStr) + textWidth(cand) <= maxLeftW)) {
          memcpy(infoBotStr + nPos, cand, (size_t)w + 1);
          nPos += (size_t)w;
        }
      }

      char romStr[8] = "";
      musicRomanForScaleNote(infoNote, curRoot, curScl, romStr, sizeof(romStr));
      const char *shapeStr = musicStampShapeName(noteEdStampShape);
      const char *modSuf = (noteEdStampShape == STAMP_SINGLE)
                               ? ""
                               : ((noteEdAddExt && noteEdAddBass) ? "+EXT+BAS"
                                  : noteEdAddExt                  ? "+EXT"
                                  : noteEdAddBass                 ? "+BAS"
                                                                  : "");
      if (noteEdStampInv != PERF_INV_ROOT && noteEdStampShape != STAMP_SINGLE) {
        if (romStr[0] != '\0') {
          snprintf(infoTopStr, sizeof(infoTopStr), "%s: %s%s / %s",
                   romStr, shapeStr, modSuf, musicPerfInvName(noteEdStampInv));
        } else {
          snprintf(infoTopStr, sizeof(infoTopStr), "%s%s / %s",
                   shapeStr, modSuf, musicPerfInvName(noteEdStampInv));
        }
        if (textWidth(infoTopStr) > maxLeftW) {
          const char *invShort = musicPerfInvShortTag(noteEdStampInv);
          if (romStr[0] != '\0') {
            snprintf(infoTopStr, sizeof(infoTopStr), "%s: %s%s / %s",
                     romStr, shapeStr, modSuf, invShort);
          } else {
            snprintf(infoTopStr, sizeof(infoTopStr), "%s%s / %s",
                     shapeStr, modSuf, invShort);
          }
        }
      } else {
        if (romStr[0] != '\0') {
          snprintf(infoTopStr, sizeof(infoTopStr), "%s: %s%s", romStr, shapeStr, modSuf);
        } else {
          snprintf(infoTopStr, sizeof(infoTopStr), "%s%s", shapeStr, modSuf);
        }
      }

      int leftColW = min(maxLeftW, max(textWidth(infoTopStr), textWidth(infoBotStr)));
      int reqW = SX(5) + leftColW + SX(5) + 1 + SX(5) + infoRightW + SX(5);
      infoBoxW = min(maxBoxW, max(SX(96), reqW));
    } else if (selNoteCount > 0 && !noteEdPlacing) {
      if (cursorOnNote) {
        snprintf(infoBoxStr, sizeof(infoBoxStr), "%s V%03u [%d]", noteLbl, (unsigned)infoVel, selNoteCount);
      } else {
        snprintf(infoBoxStr, sizeof(infoBoxStr), "SEL: %d NOTE%s", selNoteCount, (selNoteCount == 1) ? "" : "S");
      }
      infoBoxW = min(GRID_INNER_W - SX(6), max(SX(86), textWidth(infoBoxStr) + SX(12)));
    } else if (!cursorOnNote && noteEdStepAdv > 0) {
      snprintf(infoBoxStr, sizeof(infoBoxStr), "%s STEP:%s",
               noteLbl, STEP_ADV_LABELS[noteEdStepAdv % STEP_ADV_COUNT]);
      infoBoxW = min(GRID_INNER_W - SX(6), max(SX(86), textWidth(infoBoxStr) + SX(12)));
    } else {
      snprintf(infoBoxStr, sizeof(infoBoxStr), "%s, VEL%03u", noteLbl, (unsigned)infoVel);
      infoBoxW = min(GRID_INNER_W - SX(6), max(SX(86), textWidth(infoBoxStr) + SX(12)));
    }
    infoBoxX = SCREEN_W - PX - SX(3) - infoBoxW;
  }

  auto whiteShoulderCol = [&](int n) FLASHMEM -> uint16_t {
    uint16_t whiteBg = blend565(LIGHT, PANEL, 175);
    if (n < 0 || n > 127) return whiteBg;
    if (n == noteEdCursorNote) return noteEdPlacing ? COLOR_WARN : COLOR_MIDI;
    if ((stampNoteMask[n >> 5] & (1u << (n & 31))) != 0) return noteEdPlacing ? COLOR_WARN : ACCENT;
    return whiteBg;
  };

  for (int st = 0; st < visCount; st++) {
    const int note = (int)stripNote[st];
    const bool isMsgRow = (note >= PIANO_ROW_MIDI_MSG);
    const int semi = isMsgRow ? 0 : (note % 12);
    const bool isBlack = !isMsgRow && (semi == 1 || semi == 3 || semi == 6 || semi == 8 || semi == 10);
    const int pKeyH = (int)stripH[st];
    const int stripY0 = (int)stripY[st];
    const int stripY1 = stripY0 + pKeyH;
    const bool isExpKey = isMsgRow
                              ? (noteEdCursorNote == PIANO_ROW_MIDI_MSG)
                              : ((expandedKeyMask[note >> 5] & (1u << (note & 31))) != 0);
    const bool isTallKey = isExpKey && (pKeyH >= tallKeyH - 2);
    const bool stripHasCursor = (note == noteEdCursorNote);
    const bool stripHasStampTone = !isMsgRow && ((stampNoteMask[note >> 5] & (1u << (note & 31))) != 0);
    const bool stripInInfoBoxZone = (stripY1 > curInfoBoxY && stripY0 < curInfoBoxY + curInfoBoxH);
    const bool stripInTopBarZone  = noteEdToolBarOpen && (stripY1 > TOP_BAR_Y && stripY0 < TOP_BAR_Y + TOP_BAR_H);

    uint64_t hk = hashInit();
    hk = hashMix(hk, (uint64_t)(uint32_t)st |
                     ((uint64_t)(uint32_t)note << 8) |
                     ((uint64_t)(uint16_t)stripY0 << 16) |
                     ((uint64_t)(uint8_t)pKeyH << 32) |
                     ((uint64_t)noteEdTrack << 40) |
                     ((uint64_t)zoom << 48));
    hk = hashMix(hk, scrollStep);
    hk = hashMix(hk, bpmKey | ((uint32_t)trackMuted << 16) | ((uint32_t)curRoot << 20) | ((uint32_t)curScl << 25));
    hk = hashMix(hk, (uint64_t)songTimeSigIndex() | ((uint64_t)noteEdStepAdv << 8));
    hk = hashMix(hk, midiTracks[noteEdTrack].overviewVersion);
    if (isBlack) {
      // Black key's exposed right tail reflects the adjacent upper (note+1) and lower (note-1) white keys
      uint32_t adjMask = ((note + 1 == noteEdCursorNote) ? 1u : 0u) |
                         ((note - 1 == noteEdCursorNote) ? 2u : 0u) |
                         ((note + 1 <= 127 && (stampNoteMask[(note + 1) >> 5] & (1u << ((note + 1) & 31)))) ? 4u : 0u) |
                         ((note - 1 >= 0   && (stampNoteMask[(note - 1) >> 5] & (1u << ((note - 1) & 31)))) ? 8u : 0u);
      if (adjMask != 0) {
        hk = hashMix(hk, (uint64_t)adjMask | ((uint64_t)noteEdPlacing << 8));
      }
    }
    if (stripHasCursor || stripHasStampTone) {
      hk = hashMix(hk, (uint64_t)(uint32_t)noteEdCursorNote | ((uint64_t)noteEdPlacing << 16) |
                       ((uint64_t)noteEdStampShape << 20) | ((uint64_t)noteEdStampInv << 26) |
                       ((uint64_t)noteEdAddExt << 30) | ((uint64_t)noteEdAddBass << 31) |
                       ((uint64_t)noteEdStartTick << 32));
      if (noteEdPlacing) {
        hk = hashMix(hk, (uint64_t)noteEdTick ^ ((uint64_t)(uint32_t)noteEdVelocity << 48));
      }
    }
    if (stripInTopBarZone) {
      hk = hashMix(hk, 1u);
      hk = hashMix(hk, (uint64_t)noteEdToolCol);
      hk = hashMix(hk, (uint64_t)noteEdStampShape);
      hk = hashMix(hk, (uint64_t)noteEdStepAdv);
      hk = hashMix(hk, (uint64_t)inputEditHeld());
    }
    if (stripInInfoBoxZone && showNoteInfoBox) {
      hk = hashMix(hk, 2u | ((uint64_t)twoLineInfoBox << 4) | ((uint64_t)warnInfoBox << 5));
      if (twoLineInfoBox) {
        hk = hashStr(hk, infoTopStr);
        hk = hashStr(hk, infoBotStr);
        hk = hashStr(hk, infoRightStr);
      } else {
        hk = hashStr(hk, infoBoxStr);
      }
    }
    if (isMsgRow) {
      hk = hashMix(hk, (uint64_t)visMsgCellCount | 0xA5000000ULL);
      for (int m = 0; m < visMsgCellCount; m++) {
        hk = hashMix(hk, (uint64_t)(uint16_t)visMsgCells[m].x0 |
                         ((uint64_t)(uint16_t)visMsgCells[m].x1 << 16) |
                         ((uint64_t)visMsgCells[m].count << 32) |
                         ((uint64_t)visMsgCells[m].hit << 40));
      }
    } else {
      for (int v = 0; v < visNoteCount; v++) {
        if (visNotes[v].note == (uint8_t)note) {
          hk = hashMix(hk, (uint64_t)visNotes[v].note |
                           ((uint64_t)visNotes[v].flags << 8) |
                           ((uint64_t)visNotes[v].vel << 16) |
                           ((uint64_t)(uint16_t)visNotes[v].x0 << 24) |
                           ((uint64_t)(uint16_t)visNotes[v].x1 << 40));
        }
      }
    }
    if (st == 0) {
      hk = hashMix(hk, (uint64_t)topTickCount);
      for (int t = 0; t < topTickCount; t++) {
        hk = hashMix(hk, (uint64_t)(uint16_t)topTicks[t].x0 |
                         ((uint64_t)(uint16_t)topTicks[t].x1 << 16) |
                         ((uint64_t)topTicks[t].sel << 32));
      }
    }
    if (st == visCount - 1) {
      hk = hashMix(hk, (uint64_t)botTickCount);
      for (int t = 0; t < botTickCount; t++) {
        hk = hashMix(hk, (uint64_t)(uint16_t)botTicks[t].x0 |
                         ((uint64_t)(uint16_t)botTicks[t].x1 << 16) |
                         ((uint64_t)botTicks[t].sel << 32));
      }
    }

    if (!full && hk == prevPianoStripKey[st]) continue;
    prevPianoStripKey[st] = hk;

    Surface s(SCREEN_W, pKeyH);

    // 1. Draw Realistic Piano Key (or top "MIDI MSG" header row) & Grid Row Background
    if (isMsgRow) {
      s.fillRect(0, 0, PX, pKeyH, COLOR_MIDI);
      s.fillRect(PIANO_W - PX, 0, PX, pKeyH, stripHasCursor ? INK : ACCENT);
      uint16_t capBg = stripHasCursor ? ACCENT : blend565(ACCENT, PANEL, 56);
      uint16_t capFg = stripHasCursor ? BG : ACCENT;
      s.fillRect(PX, 0, PIANO_W - 2 * PX, pKeyH - 1, capBg);
      s.fillRect(PX, pKeyH - 1, PIANO_W - 2 * PX, 1, DARK);
      int fontH = isTallKey ? TALL_KEY_FONT_H : COMPACT_KEY_FONT_H;
      int lblY = max(0, (pKeyH - 1 - fontH) / 2);
      if (isTallKey) {
        drawTallKeyLabel(s, PX + SX(2), lblY, "MSG", capFg);
      } else {
        drawCompactKeyLabel(s, PX + SX(2), lblY, "MSG", capFg);
      }
      uint16_t rowBg = stripHasCursor ? blend565(ACCENT, BG, 42) : blend565(ACCENT, BG, 16);
      s.fillRect(GRID_X, 0, GRID_INNER_W, pKeyH - 1, rowBg);
      s.fillRect(GRID_X, pKeyH - 1, GRID_INNER_W, 1, ACCENT_DARK);
      s.fillRect(SCREEN_W - PX, 0, PX, pKeyH, COLOR_MIDI);
    } else {
      bool isCurNote = stripHasCursor;
      bool isStampHarmony = !isCurNote && stripHasStampTone;
      bool inScale = (curScl != SCALE_CHROMATIC) && musicNoteInScale((uint8_t)note, curRoot, curScl);
      bool isKeyRoot = (curScl != SCALE_CHROMATIC) && (semi == (int)curRoot);

      s.fillRect(0, 0, PX, pKeyH, COLOR_MIDI);
      s.fillRect(PIANO_W - PX, 0, PX, pKeyH, (isCurNote || isStampHarmony) ? INK : MID);
      uint16_t keyFg = BG;

      if (isBlack) {
        const int capW = BLACK_CAP_W;
        const int tailX = PX + capW + 1;
        const int tailW = (PIANO_W - PX) - tailX;
        const int midY = pKeyH / 2;

        // Exposed right white-key shoulders from adjacent upper (note+1) and lower (note-1) white keys
        if (tailW > 0) {
          if (midY > 0) {
            s.fillRect(tailX, 0, tailW, midY, whiteShoulderCol(note + 1));
          }
          s.fillRect(tailX, midY, tailW, 1, DARK);
          if (pKeyH - 1 - midY > 0) {
            s.fillRect(tailX, midY + 1, tailW, pKeyH - 1 - midY, whiteShoulderCol(note - 1));
          }
        }

        // Shorter black key cap (stays shorter even when highlighted by cursor / chord cursor)
        if (isCurNote || isStampHarmony) {
          uint16_t curKeyBg = noteEdPlacing ? COLOR_WARN : (isCurNote ? COLOR_MIDI : ACCENT);
          s.fillRect(PX, 0, capW, pKeyH - 1, curKeyBg);
          s.fillRect(PX + capW, 0, 1, pKeyH - 1, INK);
          s.fillRect(PX, pKeyH - 1, capW + 1, 1, DARK);
          keyFg = BG;
        } else {
          s.fillRect(PX, 0, capW, pKeyH - 1, BG);
          if (capW > 2) {
            s.fillRect(PX + capW - 1, 0, 1, pKeyH - 1, DARK);
          }
          s.fillRect(PX + capW, 0, 1, pKeyH - 1, MID);
          s.fillRect(PX, pKeyH - 1, capW + 1, 1, DARK);
          keyFg = LIGHT;
        }
      } else {
        // White key: full inner width, wrapping seamlessly around any black key below (except C->B and F->E)
        uint16_t wFill = whiteShoulderCol(note);
        s.fillRect(PX, 0, PIANO_W - 2 * PX, pKeyH - 1, wFill);
        const bool fullWidthSeamBelow = (semi == 0) || (semi == 5) || (st == visCount - 1);
        if (fullWidthSeamBelow) {
          s.fillRect(PX, pKeyH - 1, PIANO_W - 2 * PX, 1, DARK);
        } else {
          s.fillRect(PX, pKeyH - 1, BLACK_CAP_W + 1, 1, DARK);
          const int tailX = PX + BLACK_CAP_W + 1;
          const int tailW = (PIANO_W - PX) - tailX;
          if (tailW > 0) {
            s.fillRect(tailX, pKeyH - 1, tailW, 1, wFill);
          }
        }
        keyFg = BG;
      }

      if ((semi == 0) || isCurNote || isStampHarmony) {
        char keyLbl[8];
        musicFormatNoteOctave((uint8_t)note, curRoot, curScl, keyLbl, sizeof(keyLbl));
        const bool useCompactOnBlack = isBlack && strlen(keyLbl) >= 4;
        const bool drawBig = isTallKey && !useCompactOnBlack;
        int fontH = drawBig ? TALL_KEY_FONT_H : COMPACT_KEY_FONT_H;
        int lblX = isBlack ? (PX + max(1, SX(1))) : (PX + SX(2));
        int lblY = min(max(0, pKeyH - 1 - fontH),
                       max(0, (pKeyH - 1 - fontH) / 2) + 1);
        if (drawBig) {
          drawTallKeyLabel(s, lblX, lblY, keyLbl, keyFg);
        } else {
          drawCompactKeyLabel(s, lblX, lblY, keyLbl, keyFg);
        }
      }

      // Right Timeline Grid Row Background (with subtle in-scale / root tint when scale active)
      uint16_t rowBg = isCurNote ? blend565(COLOR_MIDI, BG, 36)
                     : isKeyRoot ? blend565(ACCENT, BG, 24)
                     : inScale   ? blend565(COLOR_MIDI, BG, 16)
                                 : (isBlack ? GREY_12 : BG);
      s.fillRect(GRID_X, 0, GRID_INNER_W, pKeyH - 1, rowBg);
      uint16_t divCol = (semi == (int)curRoot) ? MID : DARK;
      s.fillRect(GRID_X, pKeyH - 1, GRID_INNER_W, 1, divCol);
      s.fillRect(SCREEN_W - PX, 0, PX, pKeyH, COLOR_MIDI);
    }

    // 2. Darken pre-zero region (left of 00:00.000) and draw vertical musical grid lines
    constexpr int barLineW = SX(3);
    constexpr int beatLineW = SX(2);
    if (zeroCol > 0) {
      int preW = min(GRID_INNER_W, zeroCol);
      for (int py = 0; py < pKeyH; py += 2) {
        int phase = (stripY0 + py) & 1;
        for (int cx = phase; cx < preW; cx += 2) {
          s.drawPixel(GRID_X + cx, py, BG);
        }
      }
      if (zeroCol < GRID_INNER_W) {
        s.fillRect(GRID_X + zeroCol, 0, min(barLineW, GRID_INNER_W - zeroCol), pKeyH, MID);
      }
    }

    int lastDrawnGridCol = -9999;
    int barLineEndCol = -9999;
    int majorLineEndCol = -9999;
    for (uint32_t tk = firstGridTick; tk <= endTick; tk += gridStepTicks) {
      int64_t rel = (int64_t)tk - (int64_t)curTick;
      int col = PLAY_COL + (int)((rel * GRID_INNER_W) / windowTicks);
      if (col < 0 || col >= GRID_INNER_W || col == lastDrawnGridCol) continue;
      lastDrawnGridCol = col;
      int px = GRID_X + col;

      if (zoom == ZOOM_FULL || (tk % barTicks) == 0) {
        int c1 = min(GRID_INNER_W, col + barLineW);
        s.fillRect(px, 0, c1 - col, pKeyH, MID);
        barLineEndCol = c1;
        majorLineEndCol = max(majorLineEndCol, c1);
      } else if ((tk % beatTicks) == 0) {
        int c0 = max(col, barLineEndCol);
        int c1 = min(GRID_INNER_W, col + beatLineW);
        if (c0 < c1) {
          s.fillRect(GRID_X + c0, 0, c1 - c0, pKeyH, DARK);
        }
        majorLineEndCol = max(majorLineEndCol, c1);
      } else if (col >= majorLineEndCol) {
        if (tripletGrid && zoom <= ZOOM_4_BARS) {
          if ((tk % curGridTicks) == 0) {
            if (curGridTicks >= 160u || zoom == ZOOM_1_BEAT) {
              for (int py = (stripY0 & 1); py < pKeyH; py += 2) {
                s.drawPixel(px, py, DARK);
              }
            } else if (stripHasCursor) {
              s.drawPixel(px, pKeyH / 2, DARK);
            }
          }
        } else if ((tk % eighthTicks) == 0) {
          for (int py = (stripY0 & 1); py < pKeyH; py += 2) {
            s.drawPixel(px, py, DARK);
          }
        } else if (zoom == ZOOM_1_BEAT) {
          int firstPy = (4 - (stripY0 & 3)) & 3;
          for (int py = firstPy; py < pKeyH; py += 4) {
            s.drawPixel(px, py, DARK);
          }
        } else if (stripHasCursor) {
          s.drawPixel(px, pKeyH / 2, DARK);
        }
      }
    }

    // 3. Draw Recorded Horizontal Rectangular Note Boxes (or MIDI MSG Cell Markers on top row)
    {
      int by = (pKeyH <= 4) ? 0 : 1;
      int bh = max(2, pKeyH - 1 - by);

      if (isMsgRow) {
        for (int m = 0; m < visMsgCellCount; m++) {
          int bx = GRID_X + visMsgCells[m].x0;
          int bw = max(2, (int)(visMsgCells[m].x1 - visMsgCells[m].x0));
          if (bx + bw > GRID_X + GRID_INNER_W) bw = GRID_X + GRID_INNER_W - bx;
          if (bw <= 0) continue;
          bool hit = (visMsgCells[m].hit != 0u);
          uint16_t boxBorder = hit ? INK : (trackMuted ? DIM : ACCENT);
          uint16_t boxFill = trackMuted ? blend565(MID, BG, 110)
                                        : (hit ? ACCENT : blend565(ACCENT, BG, 165));
          s.fillRect(bx, by, bw, bh, boxBorder);
          if (bw > 2 && bh > 2) {
            s.fillRect(bx + 1, by + 1, bw - 2, bh - 2, boxFill);
          }
        }
      } else {
        for (int v = 0; v < visNoteCount; v++) {
          if (visNotes[v].note != (uint8_t)note) continue;
          int bx = GRID_X + visNotes[v].x0;
          int bw = max(2, (int)(visNotes[v].x1 - visNotes[v].x0));
          if (bx + bw > GRID_X + GRID_INNER_W) bw = GRID_X + GRID_INNER_W - bx;
          if (bw <= 0) continue;

          bool cursorInside = (visNotes[v].flags & 1u) != 0;
          bool isSel = (visNotes[v].flags & 2u) != 0;
          int vel = constrain((int)visNotes[v].vel, 1, 127);
          uint16_t boxBorder;
          uint16_t boxFill;
          if (isSel) {
            boxBorder = cursorInside ? INK : COLOR_WARN;
            uint8_t selFillW = cursorInside ? 225u : (uint8_t)(105 + (vel * 115) / 127);
            boxFill = blend565(COLOR_WARN, BG, selFillW);
          } else if (trackMuted) {
            boxBorder = cursorInside ? INK : blend565(DIM, BG, (uint8_t)(110 + (vel * 145) / 127));
            boxFill = blend565(MID, BG, (uint8_t)(65 + (vel * 125) / 127));
          } else {
            uint16_t velBorder;
            if (vel <= 100) {
              uint8_t bdW = (uint8_t)(105 + ((vel - 1) * 150) / 99);
              uint8_t flW = (uint8_t)(68 + ((vel - 1) * 104) / 99);
              velBorder = blend565(COLOR_MIDI, BG, bdW);
              boxFill = blend565(COLOR_MIDI, BG, flW);
            } else {
              uint8_t hiBdW = (uint8_t)(((vel - 100) * 160) / 27);
              uint8_t baseFlW = (uint8_t)min(255, 172 + ((vel - 100) * 83) / 27);
              velBorder = blend565(INK, COLOR_MIDI, hiBdW);
              boxFill = blend565(COLOR_MIDI, BG, baseFlW);
              if (vel >= 112) {
                boxFill = blend565(INK, boxFill, (uint8_t)(((vel - 111) * 110) / 16));
              }
            }
            boxBorder = cursorInside ? INK : velBorder;
          }

          s.fillRect(bx, by, bw, bh, boxBorder);
          if (bw > 2 && bh > 2) {
            s.fillRect(bx + 1, by + 1, bw - 2, bh - 2, boxFill);
          }
          uint16_t atkCol = isSel ? INK
                                  : (cursorInside ? COLOR_WARN
                                                  : blend565(INK, BG, (uint8_t)(115 + (vel * 140) / 127)));
          s.fillRect(bx, by, 1, bh, atkCol);
        }

        // 4. Draw In-Progress Note/Chord Preview Boxes when defining note length (noteEdPlacing)
        if (noteEdPlacing && stripHasStampTone) {
          uint32_t t0 = noteEdStartTick;
          uint32_t t1 = (noteEdTick > noteEdStartTick) ? noteEdTick : (noteEdStartTick + curGridTicks);
          int64_t rel0 = (int64_t)t0 - (int64_t)curTick;
          int64_t rel1 = (int64_t)t1 - (int64_t)curTick;
          int px0 = PLAY_COL + (int)((rel0 * GRID_INNER_W) / windowTicks);
          int px1 = PLAY_COL + (int)((rel1 * GRID_INNER_W) / windowTicks);
          if (px1 <= px0) px1 = px0 + max(2, stepPxW);
          int cx0 = constrain(px0, 0, GRID_INNER_W - 1);
          int cx1 = constrain(px1, cx0 + 1, GRID_INNER_W);
          int bx = GRID_X + cx0;
          int bw = max(2, cx1 - cx0);
          s.fillRect(bx, by, bw, bh, INK);
          if (bw > 2 && bh > 2) {
            uint16_t basePrevCol = stripHasCursor ? COLOR_WARN : ACCENT;
            uint8_t pVelW = (uint8_t)(100 + (constrain(noteEdVelocity, 1, 127) * 155) / 127);
            s.fillRect(bx + 1, by + 1, bw - 2, bh - 2, blend565(basePrevCol, BG, pVelW));
          }
        }
      }
    }

    // 5. Center Playhead Line & Grid Cursor / Chord Ghost Cells
    s.fillRect(GRID_X + PLAY_COL, 0, 1, pKeyH, MID);
    if (stripHasCursor || (!noteEdPlacing && stripHasStampTone)) {
      int cx = GRID_X + PLAY_COL;
      int curW = constrain(cursorStepPxW, SX(3), GRID_INNER_W - PLAY_COL);
      uint16_t curCol = noteEdPlacing ? COLOR_WARN : (stripHasCursor ? INK : ACCENT);
      if (!noteEdPlacing) {
        s.fillRect(cx, 0, curW, 1, curCol);
        s.fillRect(cx, pKeyH - 1, curW, 1, curCol);
        s.fillRect(cx, 0, 1, pKeyH, curCol);
        s.fillRect(cx + curW - 1, 0, 1, pKeyH, curCol);
      } else if (stripHasCursor) {
        s.fillRect(cx, 0, PX, pKeyH, INK);
      }
    }

    // 5b. Top Quick Tool Bar (toggled with double-tap SHIFT: ROOT, SCALE, STAMP, STEP)
    if (stripInTopBarZone) {
      int relY = TOP_BAR_Y - stripY0;
      int barX = PIANO_W + SX(3);
      int barW = SCREEN_W - PX - SX(3) - barX;
      s.fillRect(barX, relY, barW, TOP_BAR_H, COLOR_WARN);
      s.fillRect(barX + 1, relY + 1, barW - 2, TOP_BAR_H - 2, PANEL);

      char tTok[4][16];
      snprintf(tTok[0], sizeof(tTok[0]), "KEY:%s", musicKeyNoteName(curRoot, curRoot, curScl));
      snprintf(tTok[1], sizeof(tTok[1]), "%s", musicScaleShortName(curScl));
      snprintf(tTok[2], sizeof(tTok[2]), "CHD:%s", musicStampShapeName(noteEdStampShape));
      snprintf(tTok[3], sizeof(tTok[3]), "STP:%s", STEP_ADV_LABELS[noteEdStepAdv % STEP_ADV_COUNT]);

      const int gap = SX(2);
      const int pillW0 = SX(50); // KEY:C#
      const int pillW1 = SX(58); // MIXOLY
      const int pillW2 = SX(90); // CHD:PWR+OCT
      const int py = relY + SY(2);
      const int ph = TOP_BAR_H - SY(4);
      int curPx = barX + SX(3);
      for (int c = 0; c < 4; c++) {
        int pw = (c == 0) ? pillW0
               : (c == 1) ? pillW1
               : (c == 2) ? pillW2
                          : (barX + barW - SX(3) - curPx);
        bool sel = (noteEdToolCol == c);
        uint16_t pBg = sel ? (inputEditHeld() ? ACCENT : COLOR_WARN) : DARK;
        uint16_t pFg = sel ? BG : INK;
        uint16_t pBd = sel ? INK : MID;
        s.drawPill(curPx, py, pw, ph, tTok[c], pFg, pBg, pBd);
        curPx += pw + gap;
      }
    }

    // 6. Bottom-Right Note & Velocity Info Box ("[note name], VEL###", 2-line Chord+Notes | VEL, or multi-select)
    if (stripInInfoBoxZone && showNoteInfoBox) {
      int relY = curInfoBoxY - stripY0;
      uint16_t boxBorder = warnInfoBox ? COLOR_WARN : COLOR_MIDI;
      uint16_t boxFg = warnInfoBox ? COLOR_WARN : INK;
      s.fillRect(infoBoxX, relY, infoBoxW, curInfoBoxH, boxBorder);
      s.fillRect(infoBoxX + 1, relY + 1, infoBoxW - 2, curInfoBoxH - 2, PANEL);
      if (twoLineInfoBox) {
        int lx = infoBoxX + SX(5);
        int rx = infoBoxX + infoBoxW - SX(5) - infoRightW;
        int sepX = rx - SX(5) - 1;
        s.fillRect(sepX, relY + SY(3), 1, curInfoBoxH - 2 * SY(3), MID);
        s.drawText(lx, relY + SY(3), infoTopStr, boxFg);
        s.drawText(lx, relY + curInfoBoxH - SY(3) - FONT_H, infoBotStr, INK);
        s.drawText(rx, relY + TY(curInfoBoxH), infoRightStr, boxFg);
      } else {
        int tx = infoBoxX + max(2, (infoBoxW - textWidth(infoBoxStr)) / 2);
        s.drawText(tx, relY + TY(curInfoBoxH), infoBoxStr, boxFg);
      }
    }

    // 7. Top & Bottom Outer Overlay Frame Borders + Off-Screen Note Span Ticks
    auto drawOffscreenTicks = [&](const OffscreenTick *ticks, int cnt, int ty) FLASHMEM {
      uint16_t unselCol = trackMuted ? DIM : ACCENT;
      for (int pass = 0; pass < 2; pass++) {
        for (int t = 0; t < cnt; t++) {
          if ((ticks[t].sel != 0) != (pass == 1)) continue;
          int tx = GRID_X + ticks[t].x0;
          int tw = max(SX(2), (int)(ticks[t].x1 - ticks[t].x0));
          if (tx + tw > GRID_X + GRID_INNER_W) tw = GRID_X + GRID_INNER_W - tx;
          if (tw > 0) {
            s.fillRect(tx, ty, tw, 2, (pass == 1) ? COLOR_WARN : unselCol);
          }
        }
      }
    };
    if (st == 0) {
      s.fillRect(0, 0, SCREEN_W, 1, COLOR_MIDI);
      if (topTickCount > 0) drawOffscreenTicks(topTicks, topTickCount, 1);
    }
    if (st == visCount - 1) {
      if (botTickCount > 0) drawOffscreenTicks(botTicks, botTickCount, pKeyH - 3);
      s.fillRect(0, pKeyH - 1, SCREEN_W, 1, COLOR_MIDI);
    }

    s.blit(0, PIANO_TOP_Y + stripY0);
    keepStreaming();
  }
  for (int st = visCount; st < PIANO_MAX_STRIPS; st++) {
    prevPianoStripKey[st] = 0;
  }
}

// ============================================================================
// Piano Roll MIDI MSG Transmitter Table Overlay (EDIT on top "MSG" row)
// ============================================================================
PROGMEM static const char *const MIDI_MSG_PORT_LABELS[MIDI_MSG_PORT_COUNT] = {
  "BOTH", "TRS", "USB"
};
PROGMEM static const char *const MIDI_MSG_TR_LABELS[MIDI_MSG_TR_COUNT] = {
  "---", "START", "CONT", "STOP"
};
PROGMEM static const char *const MIDI_MSG_FIXED_ROW_LABELS[6] = {
  "Song Select",
  "Playback",
  "Set SPP",
  "Bank / PC",
  "All Notes Off",
  "All Sounds Off"
};

FLASHMEM static int midiMsgTotalRows() {
  int ccCnt = constrain((int)midiMsgPkg.ccCount, 1, MAX_MIDI_MSG_CC_ROWS);
  return 6 + ccCnt + 1; // 6 fixed rows + 1..16 CC#: VALUE rows + 1 bottom ADD CC#: VALUE button row
}

FLASHMEM static int midiMsgRowColCount(int row) {
  int total = midiMsgTotalRows();
  if (row == total - 1) return 1; // ADD CC#: VALUE button row
  if (row == 3 || (row >= 6 && row < total - 1)) return 5; // Dest, Val1, Val2, SEND, CLR
  return 4; // Port/Dest, Val, SEND, CLR
}

FLASHMEM static bool activeMidiMsgClrConfirm() {
  if (!midiMsgClrConfirm) return false;
  if ((int32_t)(millis() - midiMsgClrConfirmUntilMs) >= 0) {
    midiMsgClrConfirm = false;
    return false;
  }
  return true;
}

FLASHMEM static void syncMidiMsgScroll() {
  int total = midiMsgTotalRows();
  midiMsgRow = (int8_t)constrain((int)midiMsgRow, 0, max(0, total - 1));
  int maxScroll = max(0, total - MIDI_MSG_VISIBLE_ROWS);
  if ((int)midiMsgRow < (int)midiMsgScroll) {
    midiMsgScroll = midiMsgRow;
  } else if ((int)midiMsgRow >= (int)midiMsgScroll + MIDI_MSG_VISIBLE_ROWS) {
    midiMsgScroll = (int8_t)((int)midiMsgRow - MIDI_MSG_VISIBLE_ROWS + 1);
  }
  midiMsgScroll = (int8_t)constrain((int)midiMsgScroll, 0, maxScroll);
  midiMsgCol = (int8_t)constrain((int)midiMsgCol, 0, midiMsgRowColCount((int)midiMsgRow) - 1);
}

FLASHMEM static void commitMidiMsgModalNow() {
  if (midiMsgPresetMode) return;
  bool poolFull = false;
  midiSeqSaveMidiMsgCell((int)midiMsgTrack, midiMsgCellTick, midiMsgPkg, bpm, &poolFull);
  if (poolFull) {
    uiShowToast("MIDI POOL FULL");
  }
}

FLASHMEM static void formatMidiMsgDestLabel(uint8_t dest, char *out, size_t sz) {
  if (dest == MIDI_MSG_DEST_TRK) {
    snprintf(out, sz, "TRK");
  } else if (dest <= 16u) {
    snprintf(out, sz, "C%02u", (unsigned)dest);
  } else {
    snprintf(out, sz, "I%02u", (unsigned)(dest - 16u));
  }
}

FLASHMEM static uint8_t stepMidiMsgDest(uint8_t cur, int dx, int dy, int delta) {
  const uint8_t minDest = midiMsgPresetMode ? 1u : MIDI_MSG_DEST_TRK;
  if (dy > 0) {
    if (cur == MIDI_MSG_DEST_TRK) return 1u;
    if (cur <= 16u) return 17u;
    return MIDI_MSG_DEST_MAX;
  }
  if (dy < 0) {
    if (cur >= 17u) return 1u;
    if (cur >= 1u) return minDest;
    return minDest;
  }
  (void)dx;
  return (uint8_t)constrain((int)cur + delta, (int)minDest, (int)MIDI_MSG_DEST_MAX);
}

FLASHMEM static uint8_t stepOptional127(uint8_t cur, int step) {
  if (step == 0) return cur;
  if (cur > 127u) {
    return (step > 0) ? 0u : MIDI_MSG_VAL_NONE;
  }
  if (cur == 0u && step < 0) {
    return MIDI_MSG_VAL_NONE;
  }
  int next = (int)cur + step;
  if (next < 0) next = 0;
  if (next > 127) next = 127;
  return (uint8_t)next;
}

FLASHMEM bool isMidiMsgModalOpen() {
  return midiMsgModalOpen && (midiMsgPresetMode || noteEdActive);
}

FLASHMEM bool isMidiMsgPresetMode() {
  return midiMsgModalOpen && midiMsgPresetMode;
}

FLASHMEM bool isSongMidiMsgSenderListOpen() {
  return midiMsgSenderListOpen && !midiMsgModalOpen;
}

FLASHMEM void openMidiMsgModal(int track, uint32_t cellTick) {
  if (!noteEdActive) return;
  const uint32_t stepTicks = MIDI_PPQN / 8u;
  midiMsgPresetMode = false;
  midiMsgSenderListOpen = false;
  midiMsgTopCol = 0;
  midiMsgTrack = (uint8_t)constrain(track, 0, NUM_MIDI_TRACKS - 1);
  midiMsgCellTick = (cellTick / stepTicks) * stepTicks;
  midiSeqLoadMidiMsgCell((int)midiMsgTrack, midiMsgCellTick, midiMsgPkg);
  midiMsgZone = MIDI_MSG_ZONE_LIST;
  midiMsgRow = 0;
  midiMsgScroll = 0;
  midiMsgCol = 1;
  midiMsgClrConfirm = false;
  midiMsgModalOpen = true;
  syncMidiMsgScroll();
  invalidateMidiNoteEditorCache();
  uiShowToast("", 0);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void closeMidiMsgModal(bool commit) {
  if (!midiMsgModalOpen) return;
  if (midiMsgPresetMode) {
    char focus[MAX_SONG_NAME_LEN + 1];
    snprintf(focus, sizeof(focus), "%s",
             (midiMsgPresetOrigName[0] != '\0') ? midiMsgPresetOrigName : midiMsgPresetName);
    midiMsgModalOpen = false;
    midiMsgPresetMode = false;
    midiMsgClrConfirm = false;
    openSongMidiMsgSenderModal(focus[0] ? focus : nullptr);
    inputSwallowModalKeys();
    uiForceRedraw();
    return;
  }
  if (commit) {
    commitMidiMsgModalNow();
  }
  midiMsgModalOpen = false;
  midiMsgClrConfirm = false;
  invalidateMidiNoteEditorCache();
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void midiMsgModalDir(uint8_t dir) {
  if (!isMidiMsgModalOpen()) return;
  int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  int dy = ((dir & BTN_DOWN) ? 1 : 0) - ((dir & BTN_UP) ? 1 : 0);
  const int total = midiMsgTotalRows();

  if (dy != 0) {
    midiMsgClrConfirm = false;
    if (midiMsgZone == MIDI_MSG_ZONE_CLR) {
      if (dy > 0 && total > 0) {
        midiMsgZone = MIDI_MSG_ZONE_LIST;
        midiMsgRow = 0;
        midiMsgScroll = 0;
        if (midiMsgPresetMode) {
          int cols0 = midiMsgRowColCount(0);
          midiMsgCol = (midiMsgTopCol == 0) ? 0
                     : (midiMsgTopCol == 2) ? (int8_t)(cols0 - 1)
                                            : 1;
        } else {
          midiMsgCol = (int8_t)constrain((int)midiMsgCol, 0, midiMsgRowColCount(0) - 1);
        }
      }
    } else if (dy < 0 && midiMsgRow <= 0) {
      midiMsgZone = MIDI_MSG_ZONE_CLR;
      if (midiMsgPresetMode) {
        int cols0 = midiMsgRowColCount(0);
        midiMsgTopCol = ((int)midiMsgCol == 0) ? 0u
                      : ((int)midiMsgCol >= cols0 - 2) ? 2u
                                                       : 1u;
      }
    } else {
      int prevCols = midiMsgRowColCount((int)midiMsgRow);
      bool wasOnClr  = (prevCols >= 4 && (int)midiMsgCol == prevCols - 1);
      bool wasOnSend = (prevCols >= 4 && (int)midiMsgCol == prevCols - 2);
      midiMsgRow = (int8_t)constrain((int)midiMsgRow + dy, 0, max(0, total - 1));
      int nextCols = midiMsgRowColCount((int)midiMsgRow);
      if (wasOnClr && nextCols >= 4) {
        midiMsgCol = (int8_t)(nextCols - 1);
      } else if (wasOnSend && nextCols >= 4) {
        midiMsgCol = (int8_t)(nextCols - 2);
      } else {
        midiMsgCol = (int8_t)constrain((int)midiMsgCol, 0, nextCols - 1);
      }
      syncMidiMsgScroll();
    }
  }
  if (dx != 0) {
    midiMsgClrConfirm = false;
    if (midiMsgZone == MIDI_MSG_ZONE_CLR) {
      if (midiMsgPresetMode) {
        midiMsgTopCol = (uint8_t)constrain((int)midiMsgTopCol + dx, 0, 2);
      }
    } else if (midiMsgZone == MIDI_MSG_ZONE_LIST) {
      int cols = midiMsgRowColCount((int)midiMsgRow);
      midiMsgCol = (int8_t)constrain((int)midiMsgCol + dx, 0, max(0, cols - 1));
    }
  }
  uiForceRedraw();
}

FLASHMEM void midiMsgModalAdjust(int dx, int dy, int delta) {
  if (!isMidiMsgModalOpen() || delta == 0) return;
  midiMsgClrConfirm = false;
  if (midiMsgZone != MIDI_MSG_ZONE_LIST) return;
  syncMidiMsgScroll();

  const int row = (int)midiMsgRow;
  const int col = (int)midiMsgCol;
  const int total = midiMsgTotalRows();
  if (row >= total - 1) return; // NEW button row

  const int numStep = (dx != 0) ? dx : (dy * 10);
  bool changed = false;

  if (row == 0) { // Song Select
    if (col == 0) {
      uint8_t next = (uint8_t)(((int)midiMsgPkg.songSelPort + delta + (int)MIDI_MSG_PORT_COUNT) % (int)MIDI_MSG_PORT_COUNT);
      changed = (next != midiMsgPkg.songSelPort);
      midiMsgPkg.songSelPort = next;
    } else if (col == 1) {
      uint8_t next = stepOptional127(midiMsgPkg.songSelVal, numStep);
      changed = (next != midiMsgPkg.songSelVal);
      midiMsgPkg.songSelVal = next;
    }
  } else if (row == 1) { // Start / Cont / Stop
    if (col == 0) {
      uint8_t next = (uint8_t)(((int)midiMsgPkg.transportPort + delta + (int)MIDI_MSG_PORT_COUNT) % (int)MIDI_MSG_PORT_COUNT);
      changed = (next != midiMsgPkg.transportPort);
      midiMsgPkg.transportPort = next;
    } else if (col == 1) {
      uint8_t next = (uint8_t)(((int)midiMsgPkg.transportCmd + delta + (int)MIDI_MSG_TR_COUNT) % (int)MIDI_MSG_TR_COUNT);
      changed = (next != midiMsgPkg.transportCmd);
      midiMsgPkg.transportCmd = next;
    }
  } else if (row == 2) { // Set SPP
    if (col == 0) {
      uint8_t next = (uint8_t)(((int)midiMsgPkg.sppPort + delta + (int)MIDI_MSG_PORT_COUNT) % (int)MIDI_MSG_PORT_COUNT);
      changed = (next != midiMsgPkg.sppPort);
      midiMsgPkg.sppPort = next;
    } else if (col == 1) {
      midiMsgPkg.sppOn = (midiMsgPkg.sppOn == 0u) ? 1u : 0u;
      changed = true;
    }
  } else if (row == 3) { // Bank / PC
    if (col == 0) {
      uint8_t next = stepMidiMsgDest(midiMsgPkg.bankPcDest, dx, dy, delta);
      changed = (next != midiMsgPkg.bankPcDest);
      midiMsgPkg.bankPcDest = next;
    } else if (col == 1) {
      uint8_t next = stepOptional127(midiMsgPkg.bankVal, numStep);
      changed = (next != midiMsgPkg.bankVal);
      midiMsgPkg.bankVal = next;
    } else if (col == 2) {
      uint8_t next = stepOptional127(midiMsgPkg.pcVal, numStep);
      changed = (next != midiMsgPkg.pcVal);
      midiMsgPkg.pcVal = next;
    }
  } else if (row == 4) { // All Notes Off
    if (col == 0) {
      uint8_t next = stepMidiMsgDest(midiMsgPkg.allNotesDest, dx, dy, delta);
      changed = (next != midiMsgPkg.allNotesDest);
      midiMsgPkg.allNotesDest = next;
    } else if (col == 1) {
      midiMsgPkg.allNotesOn = (midiMsgPkg.allNotesOn == 0u) ? 1u : 0u;
      changed = true;
    }
  } else if (row == 5) { // All Sounds Off
    if (col == 0) {
      uint8_t next = stepMidiMsgDest(midiMsgPkg.allSoundsDest, dx, dy, delta);
      changed = (next != midiMsgPkg.allSoundsDest);
      midiMsgPkg.allSoundsDest = next;
    } else if (col == 1) {
      midiMsgPkg.allSoundsOn = (midiMsgPkg.allSoundsOn == 0u) ? 1u : 0u;
      changed = true;
    }
  } else if (row >= 6) { // CC#: VALUE
    int ccIdx = row - 6;
    if (ccIdx >= 0 && ccIdx < (int)midiMsgPkg.ccCount) {
      MidiMsgCcEntry &ce = midiMsgPkg.ccs[ccIdx];
      if (col == 0) {
        uint8_t next = stepMidiMsgDest(ce.dest, dx, dy, delta);
        changed = (next != ce.dest);
        ce.dest = next;
      } else if (col == 1) {
        uint8_t next = stepOptional127(ce.cc, numStep);
        if (next != ce.cc) {
          ce.cc = next;
          if (ce.cc <= 127u && ce.val > 127u) ce.val = 0u;
          changed = true;
        }
      } else if (col == 2) {
        uint8_t next = stepOptional127(ce.val, numStep);
        if (next != ce.val) {
          ce.val = next;
          if (ce.val <= 127u && ce.cc > 127u) ce.cc = 0u;
          changed = true;
        }
      }
    }
  }

  if (changed) {
    commitMidiMsgModalNow();
  }
  uiForceRedraw();
}

FLASHMEM static void clearOrRemoveMidiMsgRow(int row) {
  const uint8_t defDest = midiMsgPresetMode ? 1u : MIDI_MSG_DEST_TRK;
  if (row == 0) {
    midiMsgPkg.songSelPort = MIDI_MSG_PORT_BOTH;
    midiMsgPkg.songSelVal  = MIDI_MSG_VAL_NONE;
  } else if (row == 1) {
    midiMsgPkg.transportPort = MIDI_MSG_PORT_BOTH;
    midiMsgPkg.transportCmd  = MIDI_MSG_TR_NONE;
  } else if (row == 2) {
    midiMsgPkg.sppPort = MIDI_MSG_PORT_BOTH;
    midiMsgPkg.sppOn   = 0u;
  } else if (row == 3) {
    midiMsgPkg.bankPcDest = defDest;
    midiMsgPkg.bankVal    = MIDI_MSG_VAL_NONE;
    midiMsgPkg.pcVal      = MIDI_MSG_VAL_NONE;
  } else if (row == 4) {
    midiMsgPkg.allNotesDest = defDest;
    midiMsgPkg.allNotesOn   = 0u;
  } else if (row == 5) {
    midiMsgPkg.allSoundsDest = defDest;
    midiMsgPkg.allSoundsOn   = 0u;
  } else if (row >= 6) {
    int ccIdx = row - 6;
    if (ccIdx >= 0 && ccIdx < (int)midiMsgPkg.ccCount) {
      if (midiMsgPkg.ccCount > 1u) {
        for (int i = ccIdx; i + 1 < (int)midiMsgPkg.ccCount; i++) {
          midiMsgPkg.ccs[i] = midiMsgPkg.ccs[i + 1];
        }
        midiMsgPkg.ccCount--;
        midiMsgPkg.ccs[midiMsgPkg.ccCount] = {defDest, MIDI_MSG_VAL_NONE, MIDI_MSG_VAL_NONE};
        int maxCcRow = 6 + (int)midiMsgPkg.ccCount - 1;
        if ((int)midiMsgRow > maxCcRow) {
          midiMsgRow = (int8_t)maxCcRow;
        }
      } else {
        midiMsgPkg.ccs[0] = {defDest, MIDI_MSG_VAL_NONE, MIDI_MSG_VAL_NONE};
      }
    }
  }
  syncMidiMsgScroll();
  commitMidiMsgModalNow();
}

FLASHMEM void midiMsgModalSendCurrentRow() {
  if (!isMidiMsgModalOpen()) return;
  midiMsgClrConfirm = false;
  syncMidiMsgScroll();
  if (midiMsgZone != MIDI_MSG_ZONE_LIST) {
    uiForceRedraw();
    return;
  }
  const int row = (int)midiMsgRow;
  const int total = midiMsgTotalRows();
  if (row < 0 || row >= total - 1) {
    uiForceRedraw();
    return;
  }
  if (midiMsgPresetMode) {
    uint32_t curTick = framesToMidiTicks(transport.tapeFrame, bpm);
    midiSeqTriggerMidiMsgRow(-1, curTick, midiMsgPkg, row, nullptr);
    uiForceRedraw();
    return;
  }
  bool trackOutOff = false;
  midiSeqTriggerMidiMsgRow((int)midiMsgTrack, midiMsgCellTick, midiMsgPkg, row, &trackOutOff);
  if (trackOutOff) {
    uiShowToast("TRACK OUT IS OFF");
  }
  uiForceRedraw();
}

FLASHMEM void commitMidiMsgPresetNameKeyboard(const char *enteredName) {
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeIdentifierName(enteredName ? enteredName : "", clean, sizeof(clean));
  if (clean[0] != '\0') {
    snprintf(midiMsgPresetName, sizeof(midiMsgPresetName), "%s", clean);
  }
  prevPianoStripKey[0] = 0;
  uiForceRedraw();
}

FLASHMEM void midiMsgPresetExecuteSave() {
  if (!isMidiMsgPresetMode()) return;
  char savedClean[MAX_SONG_NAME_LEN + 1] = {};
  bool ok = saveSongMidiMsgPreset(midiMsgPresetName, midiMsgPresetOrigName, midiMsgPkg,
                                  savedClean, sizeof(savedClean));
  if (ok) {
    snprintf(midiMsgPresetName, sizeof(midiMsgPresetName), "%s", savedClean);
    snprintf(midiMsgPresetOrigName, sizeof(midiMsgPresetOrigName), "%s", savedClean);
    char msg[28];
    snprintf(msg, sizeof(msg), "SAVED: %s", savedClean);
    uiShowToast(msg);
  } else {
    uiShowToast("SAVE FAILED");
  }
  prevPianoStripKey[0] = 0;
  uiForceRedraw();
}

FLASHMEM void midiMsgModalEditPress() {
  if (!isMidiMsgModalOpen()) return;
  syncMidiMsgScroll();

  if (midiMsgZone == MIDI_MSG_ZONE_CLR) {
    if (midiMsgPresetMode && midiMsgTopCol == 0) {
      midiMsgClrConfirm = false;
      openMidiMsgPresetKeyboard(midiMsgPresetName, true);
      inputSwallowModalKeys();
      return;
    }
    if (midiMsgPresetMode && midiMsgTopCol == 1) {
      midiMsgClrConfirm = false;
      char clean[MAX_SONG_NAME_LEN + 1] = {};
      sanitizeIdentifierName(midiMsgPresetName, clean, sizeof(clean));
      if (clean[0] == '\0') {
        assignNextDefaultMidiMsgPresetName(clean, sizeof(clean));
        snprintf(midiMsgPresetName, sizeof(midiMsgPresetName), "%s", clean);
      }
      char existLbl[28] = {};
      bool isRenameOrNew = (midiMsgPresetOrigName[0] == '\0' || strcasecmp(clean, midiMsgPresetOrigName) != 0);
      if (isRenameOrNew && songMidiMsgPresetExists(clean, existLbl, sizeof(existLbl))) {
        openOverwriteConfirmModal(OverwriteSource::MidiMsgPreset, existLbl);
        inputSwallowModalKeys();
        uiForceRedraw();
        return;
      }
      midiMsgPresetExecuteSave();
      return;
    }
    if (activeMidiMsgClrConfirm()) {
      midiMsgClrConfirm = false;
      midiMsgPackageInitDefault(midiMsgPkg, !midiMsgPresetMode);
      midiMsgRow = 0;
      midiMsgScroll = 0;
      midiMsgCol = 1;
      syncMidiMsgScroll();
      commitMidiMsgModalNow();
      uiShowToast("MIDI MSG CLEARED");
    } else {
      midiMsgClrConfirm = true;
      midiMsgClrConfirmUntilMs = millis() + 3000u;
      uiShowToast("CLR ALL? EDIT AGAIN", 3000);
    }
    uiForceRedraw();
    return;
  }

  midiMsgClrConfirm = false;
  const int row = (int)midiMsgRow;
  const int col = (int)midiMsgCol;
  const int total = midiMsgTotalRows();

  // Bottom [ ADD CC#: VALUE ] button row: append another "CC#: VALUE" row
  if (row == total - 1) {
    if (midiMsgPkg.ccCount < MAX_MIDI_MSG_CC_ROWS) {
      int newIdx = (int)midiMsgPkg.ccCount;
      const uint8_t defDest = midiMsgPresetMode ? 1u : MIDI_MSG_DEST_TRK;
      midiMsgPkg.ccs[newIdx] = {defDest, MIDI_MSG_VAL_NONE, MIDI_MSG_VAL_NONE};
      midiMsgPkg.ccCount++;
      midiMsgRow = (int8_t)(6 + newIdx);
      midiMsgCol = 1;
      syncMidiMsgScroll();
    } else {
      uiShowToast("MAX 16 CC ROWS");
    }
    uiForceRedraw();
    return;
  }

  const int cols = midiMsgRowColCount(row);
  if (col == cols - 2) {
    midiMsgModalSendCurrentRow();
    return;
  }
  if (col == cols - 1) {
    clearOrRemoveMidiMsgRow(row);
    uiForceRedraw();
    return;
  }

  // Toggle/cycle on single EDIT press
  bool changed = false;
  if (row == 0 && col == 0) {
    midiMsgPkg.songSelPort = (uint8_t)((midiMsgPkg.songSelPort + 1u) % MIDI_MSG_PORT_COUNT);
    changed = true;
  } else if (row == 1) {
    if (col == 0) {
      midiMsgPkg.transportPort = (uint8_t)((midiMsgPkg.transportPort + 1u) % MIDI_MSG_PORT_COUNT);
      changed = true;
    } else if (col == 1) {
      midiMsgPkg.transportCmd = (uint8_t)((midiMsgPkg.transportCmd + 1u) % MIDI_MSG_TR_COUNT);
      changed = true;
    }
  } else if (row == 2) {
    if (col == 0) {
      midiMsgPkg.sppPort = (uint8_t)((midiMsgPkg.sppPort + 1u) % MIDI_MSG_PORT_COUNT);
      changed = true;
    } else if (col == 1) {
      midiMsgPkg.sppOn = (midiMsgPkg.sppOn == 0u) ? 1u : 0u;
      changed = true;
    }
  } else if (row == 4 && col == 1) {
    midiMsgPkg.allNotesOn = (midiMsgPkg.allNotesOn == 0u) ? 1u : 0u;
    changed = true;
  } else if (row == 5 && col == 1) {
    midiMsgPkg.allSoundsOn = (midiMsgPkg.allSoundsOn == 0u) ? 1u : 0u;
    changed = true;
  }

  if (changed) {
    commitMidiMsgModalNow();
  }
  uiForceRedraw();
}

FLASHMEM void midiMsgModalResetPress() {
  if (!isMidiMsgModalOpen()) return;
  midiMsgClrConfirm = false;
  if (midiMsgZone != MIDI_MSG_ZONE_LIST) return;
  syncMidiMsgScroll();

  const int row = (int)midiMsgRow;
  const int col = (int)midiMsgCol;
  const int total = midiMsgTotalRows();
  if (row >= total - 1) return;

  const int cols = midiMsgRowColCount(row);
  if (col == cols - 1) {
    clearOrRemoveMidiMsgRow(row);
    uiForceRedraw();
    return;
  }
  if (col == cols - 2) {
    return;
  }

  const uint8_t defDest = midiMsgPresetMode ? 1u : MIDI_MSG_DEST_TRK;
  if (row == 0) {
    if (col == 0) midiMsgPkg.songSelPort = MIDI_MSG_PORT_BOTH;
    else midiMsgPkg.songSelVal = MIDI_MSG_VAL_NONE;
  } else if (row == 1) {
    if (col == 0) midiMsgPkg.transportPort = MIDI_MSG_PORT_BOTH;
    else midiMsgPkg.transportCmd = MIDI_MSG_TR_NONE;
  } else if (row == 2) {
    if (col == 0) midiMsgPkg.sppPort = MIDI_MSG_PORT_BOTH;
    else midiMsgPkg.sppOn = 0u;
  } else if (row == 3) {
    if (col == 0) midiMsgPkg.bankPcDest = defDest;
    else if (col == 1) midiMsgPkg.bankVal = MIDI_MSG_VAL_NONE;
    else if (col == 2) midiMsgPkg.pcVal = MIDI_MSG_VAL_NONE;
  } else if (row == 4) {
    if (col == 0) midiMsgPkg.allNotesDest = defDest;
    else midiMsgPkg.allNotesOn = 0u;
  } else if (row == 5) {
    if (col == 0) midiMsgPkg.allSoundsDest = defDest;
    else midiMsgPkg.allSoundsOn = 0u;
  } else if (row >= 6) {
    int ccIdx = row - 6;
    if (ccIdx >= 0 && ccIdx < (int)midiMsgPkg.ccCount) {
      if (col == 0) midiMsgPkg.ccs[ccIdx].dest = defDest;
      else if (col == 1) midiMsgPkg.ccs[ccIdx].cc = MIDI_MSG_VAL_NONE;
      else if (col == 2) midiMsgPkg.ccs[ccIdx].val = MIDI_MSG_VAL_NONE;
    }
  }
  commitMidiMsgModalNow();
  uiForceRedraw();
}

FLASHMEM void drawMidiMsgModal(bool full) {
  if (!isMidiMsgModalOpen()) return;
  syncMidiMsgScroll();

  const int totalRows = midiMsgTotalRows();
  const bool confirmClr = activeMidiMsgClrConfirm();
  const bool editHeld = inputEditHeld();
  const bool shiftHeld = inputShiftHeld();
  const bool plainEditHeld = editHeld && !shiftHeld;
  const bool shiftEditHeld = editHeld && shiftHeld;

  // 1. Top Control Banner:
  //    - Piano Roll mode:    [M1 MIDI MSG at 001.1.1.1.1]  [CLR ALL]
  //    - Song Preset mode:   [ <NAME> ]  [SAVE]  [CLR ALL]
  {
    const bool inClrZone = (midiMsgZone == MIDI_MSG_ZONE_CLR);
    if (midiMsgPresetMode) {
      const char *nameStr = (midiMsgPresetName[0] != '\0') ? midiMsgPresetName : "MSG_01";
      uint64_t bk = hashStr(hashInit(), nameStr);
      bk = hashMix(bk, 0x50525354ULL);
      bk = hashMix(bk, (uint64_t)inClrZone);
      bk = hashMix(bk, (uint64_t)midiMsgTopCol);
      bk = hashMix(bk, (uint64_t)confirmClr);
      bk = hashMix(bk, (uint64_t)ACCENT);
      if (full || bk != prevPianoStripKey[0]) {
        prevPianoStripKey[0] = bk;
        const int bw = SX(308), bh = SY(22);
        const int py = max(1, (bh - SY(16)) / 2);
        const int ph = SY(16);
        Surface s(bw, bh);
        s.drawBox(DARK, inClrZone ? ACCENT : MID);

        // Col 0: Clickable preset name box
        const bool nSel = inClrZone && (midiMsgTopCol == 0);
        const int nX = SX(4), nW = SX(164);
        uint16_t nBg = nSel ? ACCENT : PANEL;
        uint16_t nFg = nSel ? BG : ACCENT;
        uint16_t nBd = nSel ? INK : MID;
        s.fillRect(nX, py, nW, ph, nBd);
        s.fillRect(nX + 1, py + 1, nW - 2, ph - 2, nBg);
        char dispName[MAX_SONG_NAME_LEN + 1];
        snprintf(dispName, sizeof(dispName), "%s", nameStr);
        while (textWidth(dispName) > nW - SX(10) && strlen(dispName) > 3) {
          dispName[strlen(dispName) - 1] = '\0';
        }
        s.drawText(nX + SX(5), py + TY(ph), dispName, nFg);

        // Col 1: [SAVE] button
        const bool sSel = inClrZone && (midiMsgTopCol == 1);
        s.drawPill(SX(172), py, SX(58), ph, "SAVE",
                   sSel ? BG : COLOR_PLAY,
                   sSel ? COLOR_PLAY : PANEL,
                   sSel ? INK : COLOR_PLAY);

        // Col 2: [CLR ALL] / [SURE?] button
        const bool cSel = inClrZone && (midiMsgTopCol == 2);
        const char *clrLbl = confirmClr ? "SURE?" : "CLR ALL";
        uint16_t cBg = cSel ? (confirmClr ? COLOR_REC : COLOR_WARN)
                            : (confirmClr ? COLOR_REC_DIM : PANEL);
        uint16_t cFg = cSel ? BG : (confirmClr ? COLOR_REC : LIGHT);
        uint16_t cBd = cSel ? INK : (confirmClr ? COLOR_REC : MID);
        s.drawPill(SX(234), py, SX(69), ph, clrLbl, cFg, cBg, cBd);

        s.blit(SX(6), SY(26));
      }
    } else {
      const int32_t total32nds = (int32_t)(midiMsgCellTick / (MIDI_PPQN / 8u));
      const int32_t sub32Bar = max((int32_t)1, songTimeSigSub32PerBar());
      const int32_t sub32Pulse = max((int32_t)1, songTimeSigSub32PerPulse());
      const int32_t barNum = total32nds / sub32Bar + 1;
      const int32_t rem32 = total32nds % sub32Bar;
      const int32_t beatNum = rem32 / sub32Pulse + 1;
      const int32_t eighthNum = rem32 / 4 + 1;
      const int32_t sixteenthNum = rem32 / 2 + 1;
      const int32_t sub32Num = rem32 + 1;

      char leftTxt[44];
      snprintf(leftTxt, sizeof(leftTxt), "M%d MIDI MSG at %03ld.%ld.%ld.%ld.%ld",
               (int)midiMsgTrack + 1, (long)barNum, (long)beatNum,
               (long)eighthNum, (long)sixteenthNum, (long)sub32Num);
      while (textWidth(leftTxt) > SX(228) && strlen(leftTxt) > 8) {
        leftTxt[strlen(leftTxt) - 1] = '\0';
      }

      uint64_t bk = hashStr(hashInit(), leftTxt);
      bk = hashMix(bk, (uint64_t)inClrZone);
      bk = hashMix(bk, (uint64_t)confirmClr);
      bk = hashMix(bk, (uint64_t)ACCENT);
      if (full || bk != prevPianoStripKey[0]) {
        prevPianoStripKey[0] = bk;
        const int bw = SX(308), bh = SY(22);
        Surface s(bw, bh);
        s.drawBox(DARK, inClrZone ? ACCENT : MID);
        s.drawText(SX(6), TY(bh), leftTxt, ACCENT);

        const int py = max(1, (bh - SY(16)) / 2);
        const int ph = SY(16);
        const char *clrLbl = confirmClr ? "SURE?" : "CLR ALL";
        uint16_t pBg = inClrZone ? (confirmClr ? COLOR_REC : COLOR_WARN)
                                 : (confirmClr ? COLOR_REC_DIM : PANEL);
        uint16_t pFg = inClrZone ? BG : (confirmClr ? COLOR_REC : LIGHT);
        uint16_t pBd = inClrZone ? INK : (confirmClr ? COLOR_REC : MID);
        s.drawPill(SX(238), py, SX(64), ph, clrLbl, pFg, pBg, pBd);
        s.blit(SX(6), SY(26));
      }
    }
  }
  keepStreaming();

  // 2. Scrollable 7-Row MIDI Message Table
  for (int vis = 0; vis < MIDI_MSG_VISIBLE_ROWS; vis++) {
    const int idx = (int)midiMsgScroll + vis;
    const int y = SY(50) + vis * SY(26);
    const int rw = SX(308), rh = SY(24);
    const int py = max(1, (rh - SY(16)) / 2);
    const int ph = SY(16);

    if (idx >= totalRows) {
      uint64_t rk = hashMix(hashInit(), (uint64_t)(vis + 1) | 0x80000000ULL);
      if (full || rk != prevPianoStripKey[1 + vis]) {
        prevPianoStripKey[1 + vis] = rk;
        Surface s(rw, rh);
        s.drawBox(PANEL, MID);
        s.fillRect(PX, PX, SX(3), rh - 2 * PX, DIM);
        s.blit(SX(6), y);
      }
      keepStreaming();
      continue;
    }

    const bool rowSel = (midiMsgZone == MIDI_MSG_ZONE_LIST && (int)midiMsgRow == idx);
    const bool isNewRow = (idx == totalRows - 1);

    if (isNewRow) {
      const bool canAdd = (midiMsgPkg.ccCount < MAX_MIDI_MSG_CC_ROWS);
      uint64_t rk = hashMix(hashInit(), 0x4E455700ULL);
      rk = hashMix(rk, (rowSel ? 1ULL : 0ULL) | (canAdd ? 2ULL : 0ULL) | ((uint64_t)midiMsgPkg.ccCount << 8));
      if (full || rk != prevPianoStripKey[1 + vis]) {
        prevPianoStripKey[1 + vis] = rk;
        Surface s(rw, rh);
        s.drawBox(rowSel ? DARK : PANEL, rowSel ? ACCENT : MID);
        s.fillRect(PX, PX, SX(3), rh - 2 * PX, rowSel ? ACCENT : DIM);
        uint16_t pBg = rowSel ? (canAdd ? ACCENT : DARK) : PANEL;
        uint16_t pFg = rowSel ? (canAdd ? BG : DIM) : (canAdd ? ACCENT : DIM);
        uint16_t pBd = rowSel ? INK : (canAdd ? ACCENT : MID);
        s.drawPill(SX(86), py, SX(136), ph, "ADD CC#: VALUE", pFg, pBg, pBd);
        s.blit(SX(6), y);
      }
      keepStreaming();
      continue;
    }

    const char *rowLbl = (idx < 6) ? MIDI_MSG_FIXED_ROW_LABELS[idx] : "CC#: VALUE";
    char col0[8] = "";
    char col1[10] = "";
    char col2[10] = "";
    const char *sepStr = nullptr;
    bool activeRow = false;
    int colCount = 4;

    if (idx == 0) {
      snprintf(col0, sizeof(col0), "%s", MIDI_MSG_PORT_LABELS[midiMsgPkg.songSelPort % MIDI_MSG_PORT_COUNT]);
      if (midiMsgPkg.songSelVal <= 127u) {
        snprintf(col1, sizeof(col1), "%u", (unsigned)midiMsgPkg.songSelVal);
        activeRow = true;
      } else {
        snprintf(col1, sizeof(col1), "---");
      }
    } else if (idx == 1) {
      snprintf(col0, sizeof(col0), "%s", MIDI_MSG_PORT_LABELS[midiMsgPkg.transportPort % MIDI_MSG_PORT_COUNT]);
      snprintf(col1, sizeof(col1), "%s", MIDI_MSG_TR_LABELS[midiMsgPkg.transportCmd % MIDI_MSG_TR_COUNT]);
      activeRow = (midiMsgPkg.transportCmd != MIDI_MSG_TR_NONE);
    } else if (idx == 2) {
      snprintf(col0, sizeof(col0), "%s", MIDI_MSG_PORT_LABELS[midiMsgPkg.sppPort % MIDI_MSG_PORT_COUNT]);
      snprintf(col1, sizeof(col1), "%s", (midiMsgPkg.sppOn != 0u) ? "YES" : "---");
      activeRow = (midiMsgPkg.sppOn != 0u);
    } else if (idx == 3) {
      colCount = 5;
      sepStr = "/";
      formatMidiMsgDestLabel(midiMsgPkg.bankPcDest, col0, sizeof(col0));
      if (midiMsgPkg.bankVal <= 127u) snprintf(col1, sizeof(col1), "%u", (unsigned)midiMsgPkg.bankVal);
      else snprintf(col1, sizeof(col1), "---");
      if (midiMsgPkg.pcVal <= 127u) snprintf(col2, sizeof(col2), "%u", (unsigned)midiMsgPkg.pcVal);
      else snprintf(col2, sizeof(col2), "---");
      activeRow = (midiMsgPkg.bankVal <= 127u || midiMsgPkg.pcVal <= 127u);
    } else if (idx == 4) {
      formatMidiMsgDestLabel(midiMsgPkg.allNotesDest, col0, sizeof(col0));
      snprintf(col1, sizeof(col1), "%s", (midiMsgPkg.allNotesOn != 0u) ? "YES" : "---");
      activeRow = (midiMsgPkg.allNotesOn != 0u);
    } else if (idx == 5) {
      formatMidiMsgDestLabel(midiMsgPkg.allSoundsDest, col0, sizeof(col0));
      snprintf(col1, sizeof(col1), "%s", (midiMsgPkg.allSoundsOn != 0u) ? "YES" : "---");
      activeRow = (midiMsgPkg.allSoundsOn != 0u);
    } else {
      colCount = 5;
      sepStr = ":";
      const MidiMsgCcEntry &ce = midiMsgPkg.ccs[idx - 6];
      formatMidiMsgDestLabel(ce.dest, col0, sizeof(col0));
      if (ce.cc <= 127u) snprintf(col1, sizeof(col1), "%u", (unsigned)ce.cc);
      else snprintf(col1, sizeof(col1), "---");
      if (ce.val <= 127u) snprintf(col2, sizeof(col2), "%u", (unsigned)ce.val);
      else snprintf(col2, sizeof(col2), "---");
      activeRow = (ce.cc <= 127u && ce.val <= 127u);
    }

    uint64_t rk = hashStr(hashInit(), rowLbl);
    rk = hashStr(rk, col0);
    rk = hashStr(rk, col1);
    rk = hashStr(rk, col2);
    rk = hashMix(rk, (uint64_t)idx |
                     ((uint64_t)rowSel << 8) |
                     ((uint64_t)(rowSel ? (int)midiMsgCol : 0) << 12) |
                     ((uint64_t)activeRow << 16) |
                     ((uint64_t)(rowSel && plainEditHeld) << 20) |
                     ((uint64_t)(rowSel && shiftEditHeld) << 21));

    if (full || rk != prevPianoStripKey[1 + vis]) {
      prevPianoStripKey[1 + vis] = rk;
      Surface s(rw, rh);
      const uint16_t bg = rowSel ? DARK : PANEL;
      const uint16_t border = rowSel ? ACCENT : MID;
      const uint16_t barCol = rowSel ? ACCENT : (activeRow ? COLOR_PLAY : DIM);
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      uint16_t nameFg = rowSel ? INK : (activeRow ? LIGHT : DIM);
      s.drawText(SX(7), TY(rh), rowLbl, nameFg);

      auto drawCellPill = [&](int cIdx, int px, int pw, const char *txt, uint8_t kind, bool hasVal) FLASHMEM {
        // kind: 0 = value/dest, 1 = SEND, 2 = CLR
        bool cSel = (rowSel && (int)midiMsgCol == cIdx);
        uint16_t pBg = PANEL;
        uint16_t pFg = (kind == 2) ? (rowSel ? LIGHT : DIM)
                     : (kind == 1) ? (hasVal ? COLOR_PLAY : DIM)
                                   : (hasVal ? INK : (activeRow ? LIGHT : DIM));
        uint16_t pBd = MID;
        if (kind == 1 && rowSel && shiftEditHeld && hasVal) {
          pBg = ACCENT;
          pFg = BG;
          pBd = INK;
        } else if (cSel) {
          if (kind == 2) {
            pBg = COLOR_WARN;
            pFg = BG;
          } else if (kind == 1) {
            pBg = hasVal ? ((plainEditHeld || shiftEditHeld) ? ACCENT : COLOR_PLAY) : DARK;
            pFg = hasVal ? BG : DIM;
          } else {
            pBg = plainEditHeld ? COLOR_PLAY : ACCENT;
            pFg = BG;
          }
          pBd = INK;
        }
        s.drawPill(px, py, pw, ph, txt, pFg, pBg, pBd);
      };

      drawCellPill(0, SX(114), SX(35), col0, 0, activeRow);
      if (colCount == 4) {
        drawCellPill(1, SX(152), SX(78), col1, 0, activeRow);
        drawCellPill(2, SX(233), SX(38), "SEND", 1, activeRow);
        drawCellPill(3, SX(274), SX(29), "CLR", 2, false);
      } else {
        drawCellPill(1, SX(152), SX(35), col1, 0, strcmp(col1, "---") != 0);
        if (sepStr) {
          int sw = textWidth(sepStr);
          int sepX = SX(187) + max(0, (SX(8) - sw) / 2);
          s.drawText(sepX, TY(rh), sepStr, rowSel ? INK : LIGHT);
        }
        drawCellPill(2, SX(195), SX(35), col2, 0, strcmp(col2, "---") != 0);
        drawCellPill(3, SX(233), SX(38), "SEND", 1, activeRow);
        drawCellPill(4, SX(274), SX(29), "CLR", 2, false);
      }
      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}

// ============================================================================
// Song Settings MIDI MSG SENDER Preset Manager ([MIDI MSG SENDER] [NEW] + 7 Rows)
// ============================================================================
FLASHMEM static uint8_t activeMidiMsgListConfirm(int rowIdx) {
  if (midiMsgListConfirmAct == 0u) return 0u;
  if ((int32_t)(millis() - midiMsgListConfirmUntilMs) >= 0) {
    midiMsgListConfirmAct = 0u;
    midiMsgListConfirmIdx = -1;
    return 0u;
  }
  if (rowIdx >= 0 && (int)midiMsgListConfirmIdx != rowIdx) return 0u;
  return midiMsgListConfirmAct;
}

FLASHMEM static void syncSongMidiMsgSenderScroll() {
  int total = songMidiMsgPresetCount();
  if (total <= 0) {
    midiMsgListInHdr = true;
    midiMsgListCursor = 0;
    midiMsgListScroll = 0;
    midiMsgListCol = 0;
    return;
  }
  midiMsgListCursor = (int8_t)constrain((int)midiMsgListCursor, 0, total - 1);
  int maxScroll = max(0, total - MIDI_MSG_VISIBLE_ROWS);
  if ((int)midiMsgListCursor < (int)midiMsgListScroll) {
    midiMsgListScroll = midiMsgListCursor;
  } else if ((int)midiMsgListCursor >= (int)midiMsgListScroll + MIDI_MSG_VISIBLE_ROWS) {
    midiMsgListScroll = (int8_t)((int)midiMsgListCursor - MIDI_MSG_VISIBLE_ROWS + 1);
  }
  midiMsgListScroll = (int8_t)constrain((int)midiMsgListScroll, 0, maxScroll);
  midiMsgListCol = (uint8_t)constrain((int)midiMsgListCol, 0, 2);
}

FLASHMEM void openSongMidiMsgSenderModal(const char *focusName) {
  midiMsgModalOpen = false;
  midiMsgPresetMode = false;
  midiMsgClrConfirm = false;
  midiMsgSenderListOpen = true;
  midiMsgListConfirmAct = 0u;
  midiMsgListConfirmIdx = -1;
  midiMsgListCol = 0;

  scanSongMidiMsgPresets();
  int total = songMidiMsgPresetCount();
  if (total <= 0) {
    midiMsgListInHdr = true;
    midiMsgListCursor = 0;
    midiMsgListScroll = 0;
  } else {
    midiMsgListInHdr = false;
    int idx = (focusName && focusName[0] != '\0') ? findSongMidiMsgPresetIndex(focusName) : -1;
    midiMsgListCursor = (int8_t)((idx >= 0) ? idx : constrain((int)midiMsgListCursor, 0, total - 1));
    midiMsgListScroll = 0;
    syncSongMidiMsgSenderScroll();
  }
  invalidateMidiNoteEditorCache();
  uiForceRedraw();
}

FLASHMEM void closeSongMidiMsgSender() {
  bool wasOpen = midiMsgSenderListOpen || midiMsgPresetMode;
  midiMsgSenderListOpen = false;
  if (midiMsgPresetMode) {
    midiMsgModalOpen = false;
    midiMsgPresetMode = false;
    midiMsgClrConfirm = false;
  }
  midiMsgListConfirmAct = 0u;
  midiMsgListConfirmIdx = -1;
  if (wasOpen) {
    invalidateMidiNoteEditorCache();
    uiForceRedraw();
  }
}

FLASHMEM bool songMidiMsgSenderCancelConfirm() {
  if (activeMidiMsgListConfirm(-1) != 0u) {
    midiMsgListConfirmAct = 0u;
    midiMsgListConfirmIdx = -1;
    uiShowToast("", 0);
    uiForceRedraw();
    return true;
  }
  return false;
}

FLASHMEM void songMidiMsgSenderMove(int dx, int dy) {
  if (!isSongMidiMsgSenderListOpen()) return;
  midiMsgListConfirmAct = 0u;
  midiMsgListConfirmIdx = -1;
  const int total = songMidiMsgPresetCount();

  if (dy != 0) {
    if (midiMsgListInHdr) {
      if (dy > 0 && total > 0) {
        midiMsgListInHdr = false;
        midiMsgListCursor = 0;
        midiMsgListScroll = 0;
        midiMsgListCol = 0;
      }
    } else if (dy < 0 && midiMsgListCursor <= 0) {
      midiMsgListInHdr = true;
    } else if (total > 0) {
      midiMsgListCursor = (int8_t)constrain((int)midiMsgListCursor + dy, 0, total - 1);
      syncSongMidiMsgSenderScroll();
    }
  }
  if (dx != 0 && !midiMsgListInHdr && total > 0) {
    midiMsgListCol = (uint8_t)constrain((int)midiMsgListCol + dx, 0, 2);
  }
  uiForceRedraw();
}

FLASHMEM void songMidiMsgSenderEditPress() {
  if (!isSongMidiMsgSenderListOpen()) return;
  const int total = songMidiMsgPresetCount();

  if (midiMsgListInHdr) {
    midiMsgListConfirmAct = 0u;
    midiMsgListConfirmIdx = -1;
    assignNextDefaultMidiMsgPresetName(midiMsgPresetName, sizeof(midiMsgPresetName));
    midiMsgPresetOrigName[0] = '\0';
    midiMsgPackageInitDefault(midiMsgPkg, false);
    midiMsgSenderListOpen = false;
    midiMsgPresetMode = true;
    midiMsgModalOpen = true;
    midiMsgZone = MIDI_MSG_ZONE_LIST;
    midiMsgTopCol = 1;
    midiMsgRow = 0;
    midiMsgScroll = 0;
    midiMsgCol = 1;
    midiMsgClrConfirm = false;
    syncMidiMsgScroll();
    invalidateMidiNoteEditorCache();
    uiShowToast("", 0);
    inputSwallowModalKeys();
    uiForceRedraw();
    return;
  }

  if (total <= 0) return;
  syncSongMidiMsgSenderScroll();
  const int cur = constrain((int)midiMsgListCursor, 0, total - 1);
  char selName[MAX_SONG_NAME_LEN + 1];
  snprintf(selName, sizeof(selName), "%s", songMidiMsgPresetNameAt(cur));
  if (selName[0] == '\0') return;

  if (midiMsgListCol == 0) { // EDIT
    midiMsgListConfirmAct = 0u;
    midiMsgListConfirmIdx = -1;
    if (!loadSongMidiMsgPreset(selName, midiMsgPkg)) {
      uiShowToast("LOAD FAILED");
      uiForceRedraw();
      return;
    }
    snprintf(midiMsgPresetName, sizeof(midiMsgPresetName), "%s", selName);
    snprintf(midiMsgPresetOrigName, sizeof(midiMsgPresetOrigName), "%s", selName);
    midiMsgSenderListOpen = false;
    midiMsgPresetMode = true;
    midiMsgModalOpen = true;
    midiMsgZone = MIDI_MSG_ZONE_LIST;
    midiMsgTopCol = 1;
    midiMsgRow = 0;
    midiMsgScroll = 0;
    midiMsgCol = 1;
    midiMsgClrConfirm = false;
    syncMidiMsgScroll();
    invalidateMidiNoteEditorCache();
    uiShowToast("", 0);
    inputSwallowModalKeys();
    uiForceRedraw();
    return;
  }

  if (midiMsgListCol == 1) { // SEND (with SURE? confirmation)
    if (activeMidiMsgListConfirm(cur) == 1u) {
      midiMsgListConfirmAct = 0u;
      midiMsgListConfirmIdx = -1;
      MidiMsgPackage tmpPkg{};
      if (!loadSongMidiMsgPreset(selName, tmpPkg)) {
        uiShowToast("LOAD FAILED");
      } else {
        uint32_t curTick = framesToMidiTicks(transport.tapeFrame, bpm);
        int sent = midiSeqTriggerMidiMsgPackage(-1, curTick, tmpPkg);
        if (sent > 0) {
          char msg[28];
          snprintf(msg, sizeof(msg), "SENT: %s", selName);
          uiShowToast(msg);
        } else {
          uiShowToast("PRESET IS EMPTY");
        }
      }
    } else {
      midiMsgListConfirmAct = 1u;
      midiMsgListConfirmIdx = (int8_t)cur;
      midiMsgListConfirmUntilMs = millis() + 3000u;
      uiShowToast("SEND PRESET? EDIT AGAIN", 3000);
    }
    uiForceRedraw();
    return;
  }

  // DEL (col == 2, with SURE? confirmation)
  if (activeMidiMsgListConfirm(cur) == 2u) {
    midiMsgListConfirmAct = 0u;
    midiMsgListConfirmIdx = -1;
    bool ok = deleteSongMidiMsgPreset(selName);
    scanSongMidiMsgPresets();
    syncSongMidiMsgSenderScroll();
    invalidateMidiNoteEditorCache();
    if (ok) {
      char msg[28];
      snprintf(msg, sizeof(msg), "DELETED: %s", selName);
      uiShowToast(msg);
    } else {
      uiShowToast("DELETE FAILED");
    }
  } else {
    midiMsgListConfirmAct = 2u;
    midiMsgListConfirmIdx = (int8_t)cur;
    midiMsgListConfirmUntilMs = millis() + 3000u;
    uiShowToast("DELETE? EDIT AGAIN", 3000);
  }
  uiForceRedraw();
}

FLASHMEM void songMidiMsgSenderOptEditPress() {
  if (!isSongMidiMsgSenderListOpen()) return;
  if (midiMsgListInHdr || songMidiMsgPresetCount() <= 0) return;
  midiMsgListCol = 2; // Focus DEL and arm/confirm
  songMidiMsgSenderEditPress();
}

FLASHMEM void drawSongMidiMsgSenderModal(bool full) {
  if (!isSongMidiMsgSenderListOpen()) return;
  syncSongMidiMsgSenderScroll();

  const bool inHdr = midiMsgListInHdr;

  // 1. Header Banner: [MIDI MSG SENDER]  [NEW]
  {
    uint64_t bk = hashMix(hashInit(), 0x4D534753ULL);
    bk = hashMix(bk, (uint64_t)inHdr);
    bk = hashMix(bk, (uint64_t)ACCENT);
    if (full || bk != prevPianoStripKey[0]) {
      prevPianoStripKey[0] = bk;
      const int bw = SX(308), bh = SY(22);
      Surface s(bw, bh);
      s.drawBox(DARK, inHdr ? ACCENT : MID);
      s.drawText(SX(6), TY(bh), "MIDI MSG SENDER", ACCENT);

      const int pw = SX(44), ph = SY(16);
      const int px = bw - SX(5) - pw;
      const int py = max(1, (bh - ph) / 2);
      s.drawPill(px, py, pw, ph, "NEW",
                 inHdr ? BG : LIGHT,
                 inHdr ? ACCENT : PANEL,
                 inHdr ? INK : ACCENT);
      s.blit(SX(6), SY(26));
    }
  }
  keepStreaming();

  // 2. Scrollable 7-Row Preset List ([Name]  [EDIT]  [SEND/SURE?]  [DEL/SURE?])
  const int total = songMidiMsgPresetCount();
  const int cur = (int)midiMsgListCursor;
  const int scroll = (int)midiMsgListScroll;

  for (int r = 0; r < MIDI_MSG_VISIBLE_ROWS; r++) {
    const int y = SY(50) + r * SY(26);
    const int rw = SX(308), rh = SY(24);
    const int idx = scroll + r;
    const bool hasRow = (idx >= 0 && idx < total);
    const bool sel = !inHdr && hasRow && (idx == cur);
    const uint8_t conf = hasRow ? activeMidiMsgListConfirm(idx) : 0u;
    const bool isSendConf = (conf == 1u);
    const bool isDelConf = (conf == 2u);
    const int actCol = sel ? (int)midiMsgListCol : -1;

    uint16_t bg = isDelConf ? COLOR_REC_DIM : (sel ? DARK : PANEL);
    uint16_t border = isDelConf ? COLOR_REC : (sel ? ACCENT : MID);
    uint16_t barCol = !hasRow ? DIM : (isDelConf ? COLOR_REC : (sel ? ACCENT : COLOR_PLAY));

    const char *nameTxt = hasRow ? songMidiMsgPresetNameAt(idx)
                                 : ((total == 0 && r == 0) ? "NO MIDI MSG PRESETS" : "");

    uint64_t rk = hashStr(hashInit(), nameTxt);
    rk = hashMix(rk, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)barCol << 32) |
                     ((uint64_t)(actCol + 2) << 48) | ((uint64_t)conf << 52) | ((uint64_t)r << 56));
    if (full || rk != prevPianoStripKey[1 + r]) {
      prevPianoStripKey[1 + r] = rk;
      Surface s(rw, rh);
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      if (nameTxt[0] != '\0') {
        char dispName[24];
        snprintf(dispName, sizeof(dispName), "%s", nameTxt);
        if (hasRow) {
          const int maxNameW = SX(156);
          while (textWidth(dispName) > maxNameW && strlen(dispName) > 3) {
            dispName[strlen(dispName) - 1] = '\0';
          }
        }
        uint16_t fg = !hasRow ? DIM : (sel ? INK : ACCENT);
        s.drawText(SX(8), TY(rh), dispName, fg);
      }

      if (hasRow) {
        const int ph = SY(16);
        const int py = (rh - ph) / 2;

        // EDIT pill (col 0)
        const bool eSel = (actCol == 0);
        s.drawPill(SX(171), py, SX(38), ph, "EDIT",
                   eSel ? BG : LIGHT,
                   eSel ? ACCENT : PANEL,
                   eSel ? INK : MID);

        // SEND / SURE? pill (col 1)
        const bool sSel = (actCol == 1);
        const char *sendLbl = isSendConf ? "SURE?" : "SEND";
        uint16_t sBg = sSel ? (isSendConf ? COLOR_WARN : COLOR_PLAY)
                            : (isSendConf ? DARK : PANEL);
        uint16_t sFg = sSel ? BG : (isSendConf ? COLOR_WARN : COLOR_PLAY);
        uint16_t sBd = sSel ? INK : (isSendConf ? COLOR_WARN : MID);
        s.drawPill(SX(212), py, SX(44), ph, sendLbl, sFg, sBg, sBd);

        // DEL / SURE? pill (col 2)
        const bool dSel = (actCol == 2);
        const char *delLbl = isDelConf ? "SURE?" : "DEL";
        uint16_t dBg = dSel ? (isDelConf ? COLOR_REC : COLOR_WARN)
                            : (isDelConf ? COLOR_REC_DIM : PANEL);
        uint16_t dFg = dSel ? BG : (isDelConf ? COLOR_REC : LIGHT);
        uint16_t dBd = dSel ? INK : (isDelConf ? COLOR_REC : MID);
        s.drawPill(SX(259), py, SX(44), ph, delLbl, dFg, dBg, dBd);
      }
      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}
