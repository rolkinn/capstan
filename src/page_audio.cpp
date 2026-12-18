// page_audio.cpp — Audio Recording Page (8 Audio Tracks: 4 Stereo + 4 Mono, 4-Row Viewport + Transport) UI & Input
#include "page_audio.h"
#include "page_midi.h"
#include "track_edit.h"
#include <Arduino.h>
#include <stdio.h>
#include <math.h>

using namespace m8;
using namespace looper;

static uint64_t prevAudioTrackKey[VISIBLE_TRACK_ROWS][AUD_CELL_COUNT] = {};
static uint64_t prevAudioMeterKey[VISIBLE_TRACK_ROWS] = {};
static uint16_t prevAudioWaveBorder[VISIBLE_TRACK_ROWS] = {};
static uint8_t prevAudioRowParamMode[VISIBLE_TRACK_ROWS] = {};
static float trSmooth[NUM_AUDIO_TRACKS] = {};
static int lastAudioTrackRow = 0;
static int lastAudioTrackCell = AUD_CELL_WAVE;
static int lastAudioSrcTrigCell = AUD_CELL_SRC;

FLASHMEM static bool audioParamCellFxSlot(AudioParamMode mode, int cell,
                                          AudioTrackFxSlot &outSlot, const char *&outLbl) {
  switch (mode) {
    case AUD_PMODE_DRV_CHOR:
      if (cell == AUD_CELL_VOL) { outSlot = AUD_FX_DRIVE; outLbl = "DRV"; return true; }
      if (cell == AUD_CELL_PAN) { outSlot = AUD_FX_CHOR;  outLbl = "CHR"; return true; }
      return false;
    case AUD_PMODE_DLY_DFB:
      if (cell == AUD_CELL_VOL) { outSlot = AUD_FX_DLAY;  outLbl = "DLY"; return true; }
      if (cell == AUD_CELL_PAN) { outSlot = AUD_FX_DFB;   outLbl = delayFbBoxLabel(true); return true; }
      return false;
    case AUD_PMODE_RVB_TAPE:
      if (cell == AUD_CELL_VOL) { outSlot = AUD_FX_RVRB;  outLbl = "RVB"; return true; }
      if (cell == AUD_CELL_PAN) { outSlot = AUD_FX_TAPE;  outLbl = tapeBoxLabel(true); return true; }
      return false;
    case AUD_PMODE_COMP:
      if (cell == AUD_CELL_VOL || cell == AUD_CELL_PAN) {
        outSlot = AUD_FX_COMP;
        outLbl = "COMP";
        return true;
      }
      return false;
    case AUD_PMODE_MIX:
    default:
      return false;
  }
}

FLASHMEM static void formatAudioFxVal(uint8_t pct, char *out, size_t outSz) {
  if (pct == 0) {
    snprintf(out, outSz, "OFF");
  } else {
    snprintf(out, outSz, "%02u", (unsigned)pct);
  }
}

FLASHMEM static const char *audioHeaderTitle() {
  const char *teTitle = trackEditHeaderTitle(Page::Audio);
  return teTitle ? teTitle : "AUDIO";
}

FLASHMEM static void audioInvalidateCache() {
  memset(prevAudioTrackKey, 0, sizeof(prevAudioTrackKey));
  memset(prevAudioMeterKey, 0, sizeof(prevAudioMeterKey));
  memset(prevAudioWaveBorder, 0, sizeof(prevAudioWaveBorder));
  memset(prevAudioRowParamMode, 0xFF, sizeof(prevAudioRowParamMode));
}

FLASHMEM static void drawAudioTrackRow(int visSlot, int t, const TimelineFrameCtx &ctx, bool full) {
  const Track &tr = tracks[t];
  const bool anySolo = anyTrackSolo();
  const bool silencedBySolo = anySolo && !tr.solo;
  const int y = SY(74) + visSlot * SY(41);
  const int h = SY(39);
  const bool rowSel = (audioRow == t);
  const int selC = rowSel ? audioCell : -1;
  const bool staticDue = full || uiTierDue(6);

  // Cell 0: Track Badge & Arm Mode ("01".."08" + record circle & mono L/R/LR tag when armed)
  if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_ARM] == 0) {
    drawTrackArmBadgeCell(SX(2), y, SX(28), h, t, tr.armMode,
                          tr.state == TrackState::Muted || silencedBySolo, selC == AUD_CELL_ARM,
                          ACCENT, prevAudioTrackKey[visSlot][AUD_CELL_ARM], full,
                          audioTrackArmTag(t));
  }

  // Cell 1 (top half): Recording Source ("SRC", "LIN", "USB", "M01".."M08", "A01".."A08", "PRE", "PST")
  // Cell 2 (bottom half): Trigger Mode ("TRG", highlighted only when ON)
  {
    const int halfH = SY(19);
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_SRC] == 0) {
      drawTrackSrcBadgeCell(SX(32), y, SX(32), halfH, tr.recSrc, selC == AUD_CELL_SRC,
                            ACCENT, prevAudioTrackKey[visSlot][AUD_CELL_SRC], full);
    }
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_TRIG] == 0) {
      drawTrackTrigBadgeCell(SX(32), y + h - halfH, SX(32), halfH, tr.trigMode, selC == AUD_CELL_TRIG,
                             ACCENT, prevAudioTrackKey[visSlot][AUD_CELL_TRIG], full);
    }
  }

  // Cell 2: Scrolling Waveform Timeline (15 Hz 2-row round-robin while running) + 30 Hz Level Meter
  {
    const int cx = SX(66), cw = SX(184);
    const int innerW = cw - 4;
    const int innerX = 2;
    const int innerY = 2;
    const int innerH = h - SY(8); // leave bottom strip for live track level meter
    const int meterH = SY(3);
    const int meterY = h - SY(5);

    float pL, pR;
    takeTrackPeaks(t, pL, pR);
    float pk = max(pL, pR);
    trSmooth[t] = max(pk, trSmooth[t] * 0.78f);
    if (trSmooth[t] < 0.002f) trSmooth[t] = 0.0f;
    int mw = constrain((int)(sqrtf(trSmooth[t]) * (float)innerW), 0, innerW);
    const uint16_t meterFg = (tr.state == TrackState::Muted || silencedBySolo) ? DIM : ACCENT;
    const uint64_t meterKey = ((uint64_t)(uint32_t)t << 32) | ((uint64_t)(uint16_t)mw << 16) | (uint64_t)meterFg;

#if defined(ARDUINO_TEENSY_MICROMOD)
    const bool rrDue = (visSlot == (int)uiTimelineRrSlot());
#else
    const bool rrDue = ((visSlot >> 1) == (int)uiTimelineRrSlot());
#endif
    const bool waveDue = full || (prevAudioTrackKey[visSlot][AUD_CELL_WAVE] == 0) ||
                         uiIsImmediateFrame() || (transport.mode != TransportMode::Running) || rrDue;

    bool drewFullWave = false;
    if (waveDue) {
      const int playCol = innerW / 2;
      const bool sel = (selC == AUD_CELL_WAVE);
      uint32_t hlStart = 0, hlEnd = 0;
      bool hlEditEnd = false;
      const bool hlActive = trackEditGetHighlight(Page::Audio, t, hlStart, hlEnd, hlEditEnd);
      uint16_t border = sel ? ACCENT : (hlActive ? COLOR_WARN : MID);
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

      bool recHere = recording.activeInWindow && recording.track == t;
      uint16_t waveColor = (tr.state == TrackState::Muted) ? DIM
                         : (tr.armMode == ArmMode::Record && recHere) ? COLOR_REC
                         : (tr.armMode == ArmMode::Overdub && recHere) ? COLOR_OVERDUB
                         : silencedBySolo ? DIM
                         : ACCENT;
      uint16_t phColor = recHere ? COLOR_REC : INK;

      uint32_t recTenths = (uint32_t)((uint64_t)tr.recordedFrames * 10 / SAMPLE_RATE_HZ);

      uint64_t k = hashInit();
      k = hashMix(k, (uint32_t)t);
      k = hashMix(k, border);
      k = hashMix(k, ctx.scrollStep);
      k = hashMix(k, zoom);
      k = hashMix(k, ctx.bpmKey);
      k = hashMix(k, (transport.mode == TransportMode::Running) ? recTenths : tr.recordedFrames);
      k = hashMix(k, (uint64_t)(uint32_t)(cp0 + 2) | ((uint64_t)(uint32_t)(cp1 + 2) << 16) |
                     ((uint64_t)(punchOn ? 1u : 0u) << 32) |
                     ((uint64_t)(ctx.playheadAtPunch ? 1u : 0u) << 33));
      k = hashMix(k, (uint32_t)waveColor | ((uint32_t)phColor << 16));
      k = hashMix(k, tr.overviewVersion);
      k = hashMix(k, (uint32_t)tr.state | ((uint32_t)(tr.solo ? 1u : 0u) << 8) |
                     ((uint32_t)(silencedBySolo ? 1u : 0u) << 9));
      k = hashMix(k, recTenths);
      k = hashMix(k, hlActive ? ((uint64_t)(uint32_t)(hlX0 + 10000) |
                                 ((uint64_t)(uint32_t)(hlX1 + 10000) << 32) |
                                 ((uint64_t)hlEditEnd << 62) | (1ULL << 63))
                              : 0ULL);

      if (full || k != prevAudioTrackKey[visSlot][AUD_CELL_WAVE]) {
        const bool needFullBox = full || (prevAudioTrackKey[visSlot][AUD_CELL_WAVE] == 0) ||
                                 (prevAudioWaveBorder[visSlot] != border);
        prevAudioTrackKey[visSlot][AUD_CELL_WAVE] = k;
        prevAudioWaveBorder[visSlot] = border;
        const int offX = needFullBox ? innerX : 0;
        const int offY = needFullBox ? innerY : 0;
        Surface s(needFullBox ? cw : innerW, needFullBox ? h : innerH);
        if (needFullBox) {
          prevAudioMeterKey[visSlot] = meterKey;
          drewFullWave = true;
          s.drawBox(BG, border);
        } else {
          s.fillRect(0, 0, innerW, innerH, BG);
        }

        const int midY = offY + innerH / 2;
        const uint16_t hlFill = blend565(ACCENT, BG, 56);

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
            s.fillRect(offX + hx0, offY, hw, 1, ACCENT);
            s.fillRect(offX + hx0, offY + innerH - 1, hw, 1, ACCENT);
          }
        }

        drawTimelineTicksInWindow(s, offX, offY, innerW, innerH, curFrame, playCol, winFrames, bpm, zoom);

        if (tr.recordedFrames == 0) {
          int zeroCol = max(0, timelineFrameToCol(0, curFrame, playCol, innerW, winFrames));
          if (zeroCol < innerW) {
            s.fillRect(offX + zeroCol, midY, innerW - zeroCol, 1, DARK);
          }
        } else {
          for (int col = 0; col < innerW; col++) {
            int px = offX + col;
            int64_t f0 = curFrame + ((int64_t)(col - playCol) * (int64_t)winFrames) / innerW;
            int64_t f1 = curFrame + ((int64_t)(col + 1 - playCol) * (int64_t)winFrames) / innerW;
            if (f1 <= f0) f1 = f0 + 1;

            uint8_t ov = 0;
            if (f1 > 0 && f0 < (int64_t)tr.recordedFrames) {
              int64_t cf0 = max((int64_t)0, f0);
              int64_t cf1 = min((int64_t)tr.recordedFrames - 1, max(cf0, f1 - 1));
              int b0 = constrain((int)(cf0 / FRAMES_PER_PEAK_BIN), 0, WAVE_PEAK_BINS - 1);
              int b1 = constrain((int)(cf1 / FRAMES_PER_PEAK_BIN), b0, WAVE_PEAK_BINS - 1);
              for (int b = b0; b <= b1; b++) {
                uint8_t pkVal = tr.getWavePeak(b);
                if (pkVal > ov) ov = pkVal;
              }
            }

            if (ov > 0) {
              int barH = max(2, (int)ov * (innerH - 2) / 255);
              int top = midY - barH / 2;
              s.fillRect(px, top, 1, barH, waveColor);
            } else if (f1 > 0) {
              s.drawPixel(px, midY, DARK);
            }
          }
        }

        const uint16_t punchBarCol = punchOn ? COLOR_PUNCH : COLOR_PUNCH_DIM;
        if (punchX0 >= 0 && punchX0 < innerW) s.drawDottedVLine(offX + punchX0, offY, innerH, punchBarCol);
        if (punchX1 >= 0 && punchX1 < innerW) s.drawDottedVLine(offX + punchX1, offY, innerH, punchBarCol);
        if (hlActive) {
          if (hlX0 >= 0 && hlX0 < innerW) {
            bool isActiveEdge = (trackEditPhase() == TrackEditPhase::SelectRegion) ? !hlEditEnd : true;
            s.fillRect(offX + hlX0, offY, 1, innerH, isActiveEdge ? COLOR_WARN : ACCENT);
          }
          if (hlX1 >= 0 && hlX1 < innerW) {
            bool isActiveEdge = (trackEditPhase() == TrackEditPhase::SelectRegion) ? hlEditEnd : true;
            s.fillRect(offX + hlX1, offY, 1, innerH, isActiveEdge ? COLOR_WARN : ACCENT);
          }
        }
        if (ctx.playheadAtPunch) {
          s.drawDashedVLine(offX + playCol, offY, innerH, phColor, punchOn ? GREY_12 : BG);
        } else {
          s.fillRect(offX + playCol, offY, 1, innerH, phColor);
        }

        if (tr.state == TrackState::Muted) {
          s.drawText(SX(6) - (innerX - offX), SY(8) - (innerY - offY), "MUTED", DIM, BG);
        } else if (tr.solo) {
          s.drawText(SX(6) - (innerX - offX), SY(8) - (innerY - offY), "SOLO", COLOR_WARN, BG);
        } else if (tr.state == TrackState::Empty) {
          s.drawText(SX(6) - (innerX - offX), SY(8) - (innerY - offY), "EMPTY", DIM, BG);
        }

        if (needFullBox) {
          // Bottom stereo level meter bar
          s.fillRect(innerX, meterY, innerW, meterH, DARK);
          if (mw > 0) {
            s.fillRect(innerX, meterY, mw, meterH, meterFg);
          }
          s.blit(cx, y);
        } else {
          s.blit(cx + innerX, y + innerY);
        }
      }
    }

    if (!drewFullWave && (prevAudioMeterKey[visSlot] == 0 || uiTierDue(METER_TIER_PERIOD)) &&
        meterKey != prevAudioMeterKey[visSlot]) {
      prevAudioMeterKey[visSlot] = meterKey;
      Surface ms(innerW, meterH);
      ms.fillRect(0, 0, innerW, meterH, DARK);
      if (mw > 0) {
        ms.fillRect(0, 0, mw, meterH, meterFg);
      }
      ms.blit(cx + innerX, y + meterY);
    }
  }

  // Cells 3 & 4: Right-hand parameter pair (cycled via double-tap OPT:
  //   [VOL, BAL/PAN] -> [DRV, CHR] -> [DLY, DFB] -> [RVB, TAP] -> [COMP])
  const AudioParamMode pMode = audioParamMode();
  const bool modeChanged = full || (prevAudioRowParamMode[visSlot] != (uint8_t)pMode);
  if (modeChanged) {
    if (!full && prevAudioRowParamMode[visSlot] == (uint8_t)AUD_PMODE_COMP && pMode != AUD_PMODE_COMP) {
      // Clear the 2px gap at SX(284) previously spanned by the full-width COMP cell
      board.tft().fillRect(SX(284), y, SX(2), h, BG);
    }
    prevAudioRowParamMode[visSlot] = (uint8_t)pMode;
    prevAudioTrackKey[visSlot][AUD_CELL_VOL] = 0;
    prevAudioTrackKey[visSlot][AUD_CELL_PAN] = 0;
  }

  if (pMode == AUD_PMODE_MIX) {
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_VOL] == 0) {
      char vStr[8];
      if (tr.volume <= 0) snprintf(vStr, sizeof(vStr), "OFF");
      else snprintf(vStr, sizeof(vStr), "%02d", (int)tr.volume);
      drawTwoLineParamBox(SX(252), y, SX(32), h, "VOL", vStr,
                          selC == AUD_CELL_VOL, tr.volume > 0, ACCENT,
                          SY(7), SY(21), prevAudioTrackKey[visSlot][AUD_CELL_VOL], full);
    }
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_PAN] == 0) {
      const char *panLbl = isAudioTrackMono(t) ? "PAN" : "BAL";
      char pStr[8];
      if (tr.balance == 0) snprintf(pStr, sizeof(pStr), "C");
      else if (tr.balance <= -PAN_MAX) snprintf(pStr, sizeof(pStr), "L");
      else if (tr.balance >= PAN_MAX) snprintf(pStr, sizeof(pStr), "R");
      else if (tr.balance < 0) snprintf(pStr, sizeof(pStr), "L%02d", -(int)tr.balance);
      else snprintf(pStr, sizeof(pStr), "R%02d", (int)tr.balance);
      drawTwoLineParamBox(SX(286), y, SX(32), h, panLbl, pStr,
                          selC == AUD_CELL_PAN, true, ACCENT,
                          SY(7), SY(21), prevAudioTrackKey[visSlot][AUD_CELL_PAN], full);
    }
  } else if (pMode == AUD_PMODE_COMP) {
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_VOL] == 0) {
      uint8_t pct = getAudioTrackFx(t, AUD_FX_COMP);
      char fStr[8];
      formatAudioFxVal(pct, fStr, sizeof(fStr));
      drawTwoLineParamBox(SX(252), y, SX(66), h, "COMP", fStr,
                          selC == AUD_CELL_VOL || selC == AUD_CELL_PAN, pct > 0, ACCENT,
                          SY(7), SY(21), prevAudioTrackKey[visSlot][AUD_CELL_VOL], full);
    }
  } else {
    AudioTrackFxSlot slotL = AUD_FX_DRIVE, slotR = AUD_FX_CHOR;
    const char *lblL = "DRV", *lblR = "CHR";
    audioParamCellFxSlot(pMode, AUD_CELL_VOL, slotL, lblL);
    audioParamCellFxSlot(pMode, AUD_CELL_PAN, slotR, lblR);
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_VOL] == 0) {
      uint8_t pctL = getAudioTrackFx(t, slotL);
      char lStr[8];
      formatAudioFxVal(pctL, lStr, sizeof(lStr));
      drawTwoLineParamBox(SX(252), y, SX(32), h, lblL, lStr,
                          selC == AUD_CELL_VOL, pctL > 0, ACCENT,
                          SY(7), SY(21), prevAudioTrackKey[visSlot][AUD_CELL_VOL], full);
    }
    if (staticDue || prevAudioTrackKey[visSlot][AUD_CELL_PAN] == 0) {
      uint8_t pctR = getAudioTrackFx(t, slotR);
      char rStr[8];
      formatAudioFxVal(pctR, rStr, sizeof(rStr));
      bool activeR = (pctR > 0) ||
                     (slotR == AUD_FX_DFB && getDelaySubdiv() != DLY_SUBDIV_FREE) ||
                     (slotR == AUD_FX_TAPE && getTapeOxideMode() != TAPE_OXIDE_CHROME);
      drawTwoLineParamBox(SX(286), y, SX(32), h, lblR, rStr,
                          selC == AUD_CELL_PAN, activeR, ACCENT,
                          SY(7), SY(21), prevAudioTrackKey[visSlot][AUD_CELL_PAN], full);
    }
  }
}

FLASHMEM static void audioDrawPage(bool full) {
  syncAudioScroll();
  drawTransportBar(audioRow == TRANSPORT_ROW, audioCell, full);
  const int cw = SX(184);
  const int innerW = cw - 4;
  TimelineFrameCtx ctx;
  computeTimelineFrameCtx(ctx, innerW, innerW / 2);
  for (int vis = 0; vis < VISIBLE_TRACK_ROWS; vis++) {
    drawAudioTrackRow(vis, audioScroll + vis, ctx, full);
    keepStreaming();
  }
}

FLASHMEM void audioRememberTrackCursor() {
  if (audioRow >= 0 && audioRow < TRACK_ROWS) {
    lastAudioTrackRow = audioRow;
    lastAudioTrackCell = (audioCell >= 0 && audioCell < AUD_CELL_COUNT) ? audioCell : -1;
    if (audioCell == AUD_CELL_SRC || audioCell == AUD_CELL_TRIG) {
      lastAudioSrcTrigCell = audioCell;
    }
  }
}

FLASHMEM void audioRestoreLastTrackCursor() {
  int row = (lastAudioTrackRow >= 0 && lastAudioTrackRow < TRACK_ROWS) ? lastAudioTrackRow : 0;
  int cell = (lastAudioTrackRow >= 0 && lastAudioTrackRow < TRACK_ROWS &&
              lastAudioTrackCell >= 0 && lastAudioTrackCell < AUD_CELL_COUNT)
                 ? lastAudioTrackCell
                 : AUD_CELL_WAVE;
  if (audioParamMode() == AUD_PMODE_COMP && cell == AUD_CELL_PAN) {
    cell = AUD_CELL_VOL;
  }
  audioRow = row;
  audioCell = cell;
  lastAudioTrackRow = row;
  lastAudioTrackCell = cell;
  if (cell == AUD_CELL_SRC || cell == AUD_CELL_TRIG) {
    lastAudioSrcTrigCell = cell;
  }
  syncAudioScroll();
}

FLASHMEM static void enterAudioTopArea() {
  int targetRow = isTopAreaRow(lastTopAreaRow) ? lastTopAreaRow : TRANSPORT_ROW;
  audioRow = targetRow;
  lastTopAreaRow = targetRow;
  if (targetRow == HEADER_ROW) {
    headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
  } else if (targetRow == INFO_ROW) {
    audioCell = constrain(lastTopAreaCell, 0, activeInfoCellCount() - 1);
    lastTopAreaCell = audioCell;
  } else {
    audioCell = constrain(lastTopAreaCell, 0, TR_CELL_COUNT - 1);
    lastTopAreaCell = audioCell;
  }
}

FLASHMEM void audioSyncCursorFromMidi() {
  audioRememberTrackCursor();
  if (midiRow == HEADER_ROW) {
    audioRow = HEADER_ROW;
    lastTopAreaRow = HEADER_ROW;
    headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
  } else if (midiRow == INFO_ROW) {
    audioRow = INFO_ROW;
    audioCell = constrain(midiCell, 0, activeInfoCellCount() - 1);
    lastTopAreaRow = INFO_ROW;
    lastTopAreaCell = audioCell;
  } else if (midiRow == TRANSPORT_ROW) {
    audioRow = TRANSPORT_ROW;
    audioCell = constrain(midiCell, 0, TR_CELL_COUNT - 1);
    lastTopAreaRow = TRANSPORT_ROW;
    lastTopAreaCell = audioCell;
  } else {
    audioRestoreLastTrackCursor();
  }
}

FLASHMEM static void audioOnShiftNavigate(uint8_t dir) {
  if (trackEditIsActive()) {
    if (dir & BTN_DOWN) {
      trackEditCancel();
    }
    return;
  }
  if (dir & BTN_RIGHT) {
    audioRememberTrackCursor();
    midiSyncCursorFromAudio();
    setPage(Page::Midi);
  } else if (dir & BTN_UP) {
    if (!isTopAreaRow(audioRow)) {
      audioRememberTrackCursor();
      enterAudioTopArea();
      uiForceRedraw();
    } else {
      setPage(lastRow1Page());
    }
  } else if (dir & BTN_DOWN) {
    if (isTopAreaRow(audioRow)) {
      audioRestoreLastTrackCursor();
      uiForceRedraw();
    } else {
      audioRememberTrackCursor();
      setPage(Page::Master);
    }
  }
}

FLASHMEM static void audioOnCursorMove(int dx, int dy, uint8_t dir) {
  (void)dir;
  const TrackEditPhase tep = trackEditPhase();
  if (tep == TrackEditPhase::PickPasteTrack) {
    if (dy != 0) {
      audioRow = constrain(audioRow + dy, 0, TRACK_ROWS - 1);
      syncAudioScroll();
    }
    audioCell = AUD_CELL_WAVE;
    lastAudioTrackRow = audioRow;
    lastAudioTrackCell = audioCell;
    uiForceRedraw();
    return;
  }
  const bool lockHeaderForTe = (tep == TrackEditPhase::SelectRegion || tep == TrackEditPhase::PickPastePos);
  if (dy != 0) {
    if (lockHeaderForTe) {
      // Keep cursor in HEADER_ROW while positioning Track Edit region or paste start
    } else if (isTopAreaRow(audioRow)) {
      int topIdx = (audioRow == HEADER_ROW) ? 0 : (audioRow == INFO_ROW ? 1 : 2);
      topIdx = constrain(topIdx + dy, 0, 2);
      audioRow = (topIdx == 0) ? HEADER_ROW : (topIdx == 1 ? INFO_ROW : TRANSPORT_ROW);
      lastTopAreaRow = audioRow;
      if (audioRow != HEADER_ROW) {
        int maxC = (audioRow == TRANSPORT_ROW) ? (TR_CELL_COUNT - 1) : (activeInfoCellCount() - 1);
        audioCell = constrain(lastTopAreaCell, 0, maxC);
        lastTopAreaCell = audioCell;
      }
    } else if (audioCell == AUD_CELL_SRC) {
      if (dy > 0) {
        audioCell = AUD_CELL_TRIG;
      } else if (audioRow > 0) {
        audioRow--;
        audioCell = AUD_CELL_TRIG;
        syncAudioScroll();
      }
    } else if (audioCell == AUD_CELL_TRIG) {
      if (dy < 0) {
        audioCell = AUD_CELL_SRC;
      } else if (audioRow < TRACK_ROWS - 1) {
        audioRow++;
        audioCell = AUD_CELL_SRC;
        syncAudioScroll();
      }
    } else {
      audioRow = constrain(audioRow + dy, 0, TRACK_ROWS - 1);
      syncAudioScroll();
    }
    const int maxTrackCell = (audioParamMode() == AUD_PMODE_COMP) ? AUD_CELL_VOL : (AUD_CELL_COUNT - 1);
    if (audioRow == HEADER_ROW) {
      headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
    } else if (audioRow == TRANSPORT_ROW) {
      audioCell = constrain(audioCell, 0, TR_CELL_COUNT - 1);
    } else if (audioRow == INFO_ROW) {
      audioCell = constrain(audioCell, 0, activeInfoCellCount() - 1);
    } else {
      audioCell = constrain(audioCell, 0, maxTrackCell);
    }
  }
  if (dx != 0) {
    const int maxTrackCell = (audioParamMode() == AUD_PMODE_COMP) ? AUD_CELL_VOL : (AUD_CELL_COUNT - 1);
    if (audioRow == HEADER_ROW) {
      headerCell = constrain(headerCell + dx, 0, HEADER_CELL_COUNT - 1);
    } else if (audioRow == TRANSPORT_ROW) {
      audioCell = constrain(audioCell + dx, 0, TR_CELL_COUNT - 1);
      lastTopAreaCell = audioCell;
    } else if (audioRow == INFO_ROW) {
      audioCell = constrain(audioCell + dx, 0, activeInfoCellCount() - 1);
      lastTopAreaCell = audioCell;
    } else {
      int stCell = (lastAudioSrcTrigCell == AUD_CELL_TRIG) ? AUD_CELL_TRIG : AUD_CELL_SRC;
      if (dx > 0) {
        if (audioCell == AUD_CELL_ARM) audioCell = stCell;
        else if (audioCell == AUD_CELL_SRC || audioCell == AUD_CELL_TRIG) audioCell = AUD_CELL_WAVE;
        else audioCell = constrain(audioCell + 1, AUD_CELL_WAVE, maxTrackCell);
      } else {
        if (audioCell == AUD_CELL_WAVE) audioCell = stCell;
        else if (audioCell == AUD_CELL_SRC || audioCell == AUD_CELL_TRIG) audioCell = AUD_CELL_ARM;
        else if (audioCell > AUD_CELL_WAVE) audioCell = min(audioCell, maxTrackCell) - 1;
      }
      noteAudioParamCursorCol(audioCell);
    }
  }
  if (audioRow >= 0 && audioRow < TRACK_ROWS) {
    if (audioCell == AUD_CELL_SRC || audioCell == AUD_CELL_TRIG) {
      lastAudioSrcTrigCell = audioCell;
    }
    lastAudioTrackRow = audioRow;
    lastAudioTrackCell = audioCell;
  }
  uiForceRedraw();
}

FLASHMEM static void syncAudioTrackRecConfig(int t) {
  Track &tr = tracks[t];
  if (tr.armMode != ArmMode::Off && tr.recSrc != AudioRecSrc::Off) {
    appEnsureValidRecordingSpeed();
  }
  if (transport.mode != TransportMode::Stopped) {
    storageSyncArmedAudioTrack();
  }
  updateMetronomeState();
  saveSessionWhenIdle();
}

FLASHMEM static void audioOnOptAdjust(int dx, int dy, int delta) {
  if (audioRow == HEADER_ROW) {
    handleHeaderCellOptAdjust(headerCell, dx, dy);
    return;
  }
  if (audioRow < TRACK_ROWS) {
    int t = audioRow;
    Track &tr = tracks[t];
    if (audioCell == AUD_CELL_ARM) {
      stepAudioTrackArm(t, delta);
    } else if (audioCell == AUD_CELL_SRC) {
      tr.recSrc = stepAudioRecSrc(t, tr.recSrc, dy, delta, false);
      syncAudioTrackRecConfig(t);
    } else if (audioCell == AUD_CELL_TRIG) {
      int m = ((int)tr.trigMode + delta) % 2;
      if (m < 0) m += 2;
      tr.trigMode = (TrigMode)m;
      if (transport.mode != TransportMode::Stopped && tr.armMode != ArmMode::Off) {
        storageSyncArmedAudioTrack();
      }
      saveSessionWhenIdle();
    } else if (audioCell == AUD_CELL_VOL || audioCell == AUD_CELL_PAN) {
      int step = (dx != 0) ? dx : (dy * 5);
      const AudioParamMode pMode = audioParamMode();
      AudioTrackFxSlot fxSlot = AUD_FX_DRIVE;
      const char *fxLbl = nullptr;
      if (audioParamCellFxSlot(pMode, audioCell, fxSlot, fxLbl)) {
        int cur = (int)getAudioTrackFx(t, fxSlot);
        int next = constrain(cur + step, 0, 100);
        if (next != cur) {
          setAudioTrackFx(t, fxSlot, next);
          saveSessionWhenIdle();
        }
      } else if (audioCell == AUD_CELL_VOL) {
        int v = constrain((int)tr.volume + step, 0, VOLUME_MAX);
        setTrackMix(t, v, tr.balance);
        saveSessionWhenIdle();
      } else {
        int b = constrain((int)tr.balance + step, -PAN_MAX, PAN_MAX);
        setTrackMix(t, tr.volume, b);
        saveSessionWhenIdle();
      }
    }
    uiForceRedraw();
  } else if (audioRow == INFO_ROW) {
    handleInfoCellOptAdjust(audioCell, dx, dy, delta);
  } else if (audioRow == TRANSPORT_ROW) {
    handleTransportCellOptAdjust(audioCell, dx, dy, delta);
  }
}

FLASHMEM static void stepAudioWavePunchAndArm(int t) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  stepAudioTrackArm(t, 1);
  SongSettings &ps = songSettings();
  const bool trackArmed = (tracks[t].armMode != ArmMode::Off);
  const bool wantPunch = trackArmed ? true : anyTrackArmed();
  if ((trackArmed && !ps.punchEnabled) || (!trackArmed && ps.punchEnabled && !wantPunch)) {
    ps.punchEnabled = trackArmed;
    storageSyncLoopState();
    onInfoPunchOrLoopToggled(ps.punchEnabled);
    saveSessionWhenIdle();
  }
}

FLASHMEM static void audioOnEditPress(bool shiftHeld) {
  if (trackEditPhase() == TrackEditPhase::PickPasteTrack) {
    if (!shiftHeld && audioRow >= 0 && audioRow < TRACK_ROWS) {
      trackEditBeginPastePositioning(audioRow);
    }
    return;
  }
  if (audioRow == HEADER_ROW) {
    handleHeaderCellEditPress(shiftHeld);
    return;
  }
  if (audioRow == TRANSPORT_ROW) {
    handleTransportCellAction(audioCell, shiftHeld);
    return;
  }
  if (audioRow == INFO_ROW) {
    handleInfoCellEditPress(audioCell, shiftHeld);
    return;
  }
  int t = audioRow;
  Track &tr = tracks[t];
  if (audioCell == AUD_CELL_WAVE) {
    const bool recNow = (transport.mode == TransportMode::Running) &&
                        (tr.armMode != ArmMode::Off) &&
                        recording.activeInWindow && (recording.track == t);
    if (recNow) {
      armAudioTrack(t, ArmMode::Off);
    } else if (shiftHeld) {
      stepAudioWavePunchAndArm(t);
    } else {
      stepAudioTrackArm(t, 1);
    }
    uiForceRedraw();
  } else if (audioCell == AUD_CELL_ARM) {
    if (shiftHeld) {
      handleTogglePunchWindow();
    } else {
      stepAudioTrackArm(t, 1);
      uiForceRedraw();
    }
  } else if (audioCell == AUD_CELL_SRC) {
    tr.recSrc = stepAudioRecSrc(t, tr.recSrc, 0, 1, true);
    syncAudioTrackRecConfig(t);
    uiForceRedraw();
  } else if (audioCell == AUD_CELL_TRIG) {
    tr.trigMode = (tr.trigMode == TrigMode::Manual) ? TrigMode::Threshold : TrigMode::Manual;
    if (transport.mode != TransportMode::Stopped && tr.armMode != ArmMode::Off) {
      storageSyncArmedAudioTrack();
    }
    saveSessionWhenIdle();
    uiForceRedraw();
  } else if (audioParamMode() == AUD_PMODE_MIX && audioCell == AUD_CELL_VOL) {
    if (shiftHeld) {
      appToggleAudioTrackMute(t);
    } else {
      appToggleAudioTrackSolo(t);
    }
    uiForceRedraw();
  } else if (audioParamMode() == AUD_PMODE_MIX && audioCell == AUD_CELL_PAN) {
    setTrackMix(t, tr.volume, 0);
    saveSessionWhenIdle();
    uiForceRedraw();
  } else if (!shiftHeld && audioParamMode() == AUD_PMODE_DLY_DFB && audioCell == AUD_CELL_PAN) {
    cycleDelaySubdiv(bpm);
    saveSessionWhenIdle();
    audioInvalidateCache();
    uiShowToast(delaySubdivToastLabel());
    uiForceRedraw();
  } else if (!shiftHeld && audioParamMode() == AUD_PMODE_RVB_TAPE && audioCell == AUD_CELL_PAN) {
    cycleTapeOxideMode();
    saveSessionWhenIdle();
    audioInvalidateCache();
    uiShowToast(tapeOxideToastLabel());
    uiForceRedraw();
  }
}

FLASHMEM static void audioOnResetParam() {
  if (audioRow == HEADER_ROW) {
    handleHeaderCellReset(headerCell);
    return;
  }
  if (audioRow < TRACK_ROWS) {
    int t = audioRow;
    if (audioCell == AUD_CELL_WAVE) {
      openClearTrackModal(Page::Audio, t);
    } else if (audioCell == AUD_CELL_ARM) {
      armAudioTrack(t, ArmMode::Off);
    } else if (audioCell == AUD_CELL_SRC) {
      tracks[t].recSrc = AudioRecSrc::Off;
      syncAudioTrackRecConfig(t);
    } else if (audioCell == AUD_CELL_TRIG) {
      tracks[t].trigMode = TrigMode::Manual;
      tracks[t].threshDb = songSettings().defaultThreshDb;
      if (transport.mode != TransportMode::Stopped && tracks[t].armMode != ArmMode::Off) {
        storageSyncArmedAudioTrack();
      }
      saveSessionWhenIdle();
    } else if (audioCell == AUD_CELL_VOL || audioCell == AUD_CELL_PAN) {
      AudioTrackFxSlot fxSlot = AUD_FX_DRIVE;
      const char *fxLbl = nullptr;
      if (audioParamCellFxSlot(audioParamMode(), audioCell, fxSlot, fxLbl)) {
        if (getAudioTrackFx(t, fxSlot) != 0) {
          setAudioTrackFx(t, fxSlot, 0);
          saveSessionWhenIdle();
        } else if (fxSlot == AUD_FX_DFB && getDelaySubdiv() != DLY_SUBDIV_FREE) {
          setDelaySubdiv(DLY_SUBDIV_FREE, bpm);
          saveSessionWhenIdle();
          audioInvalidateCache();
          uiShowToast(delaySubdivToastLabel());
        } else if (fxSlot == AUD_FX_TAPE && getTapeOxideMode() != TAPE_OXIDE_CHROME) {
          setTapeOxideMode(TAPE_OXIDE_CHROME);
          saveSessionWhenIdle();
          audioInvalidateCache();
          uiShowToast(tapeOxideToastLabel());
        }
      } else if (audioCell == AUD_CELL_VOL) {
        setTrackMix(t, VOLUME_UNITY, tracks[t].balance);
        saveSessionWhenIdle();
      } else {
        setTrackMix(t, tracks[t].volume, 0);
        saveSessionWhenIdle();
      }
    }
    uiForceRedraw();
  } else if (audioRow == INFO_ROW) {
    handleInfoCellReset(audioCell);
  } else if (audioRow == TRANSPORT_ROW) {
    handleTransportCellReset(audioCell);
  }
}

PROGMEM static const PageOps AUDIO_PAGE_OPS = {
  Page::Audio,
  audioHeaderTitle,
  nullptr,
  audioInvalidateCache,
  audioDrawPage,
  audioOnShiftNavigate,
  audioOnCursorMove,
  audioOnOptAdjust,
  audioOnEditPress,
  audioOnResetParam
};

FLASHMEM const PageOps &pageAudioOps() {
  return AUDIO_PAGE_OPS;
}
