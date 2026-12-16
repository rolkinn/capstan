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
static constexpr int PIANO_MAX_STRIPS  = 56;      // Up to ~4.3 octaves visible at 4px/6px compact key height
static constexpr int PIANO_DEFAULT_BASE_NOTE = 36; // Starts anchored at C2 (cursor at C4 = 60)
static bool noteEdActive = false;
static int noteEdTrack = 0;
static int noteEdCursorNote = 60; // C4 (Middle C in Scientific Pitch C4 = 60)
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
                   ((uint64_t)(punchOn ? 1u : 0u) << 32));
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
      s.fillRect(offX + playCol, offY, 1, innerH, mt.recWindowActive ? COLOR_REC : INK);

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
// - Un-highlighted C landmark keys:   6px (Model:01) /  8px (Model:02)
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
  int n = constrain(note, 0, 127);
  if ((expMask[n >> 5] & (1u << (n & 31))) != 0) {
    return tallKeyH;
  }
  return ((n % 12) == 0) ? cKeyH : PIANO_SMALL_KEY_H;
}

// Highest baseNote whose [baseNote..127] suffix fits note 127 at full height inside totalOverlayH
FLASHMEM static int computeMaxValidPianoBase(int totalOverlayH, const uint32_t expMask[4]) {
  int maxValidBase = 0;
  int suffixPx = 0;
  for (int n = 127; n >= 0; n--) {
    int h = pianoRowHeightPx(n, expMask);
    if (suffixPx + h > totalOverlayH) {
      maxValidBase = min(127, n + 1);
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
  const int cur = constrain(noteEdCursorNote, 0, 127);
  uint32_t expMask[4];
  int minReq = cur, maxReq = cur, expCount = 1;
  buildExpandedKeyMask(expMask, minReq, maxReq, expCount);

  const int maxValidBase = computeMaxValidPianoBase(totalOverlayH, expMask);

  const bool chordActive = !noteEdHasPickup && (noteEdStampShape != STAMP_SINGLE);
  const bool optPrevNow = noteEdOptPreview && inputOptHeld();
  const bool twoLineChordBox = !noteEdHasPickup &&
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
    auditionNoteEditorStamp((uint8_t)noteEdCursorNote, (uint8_t)constrain(noteEdVelocity, 1, 127), false);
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
    auditionNoteEditorStamp((uint8_t)noteEdCursorNote, (uint8_t)constrain(noteEdVelocity, 1, 127), noteEdHasPickup);
    invalidateMidiNoteEditorCache();
    uiForceRedraw();
  }
}

FLASHMEM void midiNoteEditorOptDir(uint8_t dir) {
  if (!noteEdActive) return;
  int dy = ((dir & BTN_UP) ? 1 : 0) - ((dir & BTN_DOWN) ? 1 : 0);
  const bool left  = (dir & BTN_LEFT) != 0;
  const bool right = (dir & BTN_RIGHT) != 0;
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
    noteEdCursorNote = constrain(noteEdCursorNote + pitchStep, 0, 127);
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
  {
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

  // Pack rows upward from baseNote into TOTAL_OVERLAY_H (12/16px highlighted, 6/8px C keys, 4/6px other keys)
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
    for (int n = baseNote; n <= 127 && remPx > 0 && visCount < PIANO_MAX_STRIPS; n++) {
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
  static constexpr int MAX_VIS_NOTES = 160;
  static constexpr int MAX_OFFSCREEN_TICKS = 64;
  VisNoteBox visNotes[MAX_VIS_NOTES];
  int visNoteCount = 0;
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
  if (noteEdPlacing) {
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
  const bool showStampNotes = !noteEdHasPickup && ((noteEdStampShape != STAMP_SINGLE) || optPreviewNow);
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
    if (twoLineInfoBox) {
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
    const int semi = note % 12;
    const bool isBlack = (semi == 1 || semi == 3 || semi == 6 || semi == 8 || semi == 10);
    const int pKeyH = (int)stripH[st];
    const int stripY0 = (int)stripY[st];
    const int stripY1 = stripY0 + pKeyH;
    const bool isExpKey = ((expandedKeyMask[note >> 5] & (1u << (note & 31))) != 0);
    const bool isTallKey = isExpKey && (pKeyH >= tallKeyH - 2);
    const bool stripHasCursor = (note == noteEdCursorNote);
    const bool stripHasStampTone = ((stampNoteMask[note >> 5] & (1u << (note & 31))) != 0);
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
    for (int v = 0; v < visNoteCount; v++) {
      if (visNotes[v].note == (uint8_t)note) {
        hk = hashMix(hk, (uint64_t)visNotes[v].note |
                         ((uint64_t)visNotes[v].flags << 8) |
                         ((uint64_t)visNotes[v].vel << 16) |
                         ((uint64_t)(uint16_t)visNotes[v].x0 << 24) |
                         ((uint64_t)(uint16_t)visNotes[v].x1 << 40));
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

    // 1. Draw Realistic Piano Key (shorter black keys w/ wrapped white-key shoulders) & Grid Row Background
    {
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

    // 3. Draw Recorded Horizontal Rectangular Note Boxes
    {
      int by = (pKeyH <= 4) ? 0 : 1;
      int bh = max(2, pKeyH - 1 - by);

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
