// ui.cpp — Flicker-free UI shell & shared widgets for M8 Capstan
//
// Core frame lifecycle (uiRefresh, screen blanking, toast notifications),
// shared top header bar, transport bar, modal on-screen keyboard, and
// dispatch to per-page modules (src/page_*.cpp via PageOps).
#include "pages.h"
#include "page_audio.h"
#include "page_midi.h"
#include "page_song_settings.h"
#include "page_main.h"
#include "page_system_settings.h"
#include "page_instruments.h"
#include "page_instrument_type.h"
#include "page_instrument_edit.h"
#include "page_master.h"
#include "track_edit.h"
#include "midi_gen.h"
#include "midi_perf.h"
#include "ui_help.h"
#include "inst_sampler.h"
#include "inst_sf2.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

uint32_t uiGeneration = 1;

static uint32_t lastDrawnGen = 0;
static Page lastDrawnPage = Page::Audio;
static bool uiImmediate = true;
static bool uiCurFrameImmediate = true;
static uint32_t uiFramePhase = 0;
static uint32_t lastActivityMs = 0;
static bool screenBlanked = false;

static char toastMsg[36] = "";
static uint32_t toastUntilMs = 0;

// Shared offscreen compositing buffer in fast DTCM (RAM1): fits up to 308x24 (7,392 px) or 184x39 (7,176 px)
uint16_t cellBuf[CELL_BUF_MAX];

// Shared header, transport, and modal keyboard state caches
static uint64_t prevHeaderKey = 0;
static uint64_t prevHeaderTagKey = 0;
static uint64_t prevHeaderProgKey = 0;
static int16_t prevHeaderMidX = -1;
static int16_t prevHeaderSubX0 = 0;
static int16_t prevHeaderSubX1 = 0;
static bool prevHeaderWasPlain = false;
static TransportMode lastHeaderTm = TransportMode::Stopped;
static bool lastHeaderArmed = false;
static int lastBatteryPct = -2;
static bool lastBatteryChg = false;
static uint64_t prevStripKey = 0;
static uint64_t prevInOutMeterKey = 0;
static float trSmoothInL = 0.0f, trSmoothInR = 0.0f;
static float trSmoothOutL = 0.0f, trSmoothOutR = 0.0f;
static uint64_t prevBtnKey[TR_CELL_COUNT] = {};
static uint64_t prevKbBannerKey = 0;
static uint64_t prevKbKey[KB_GRID_ROWS][KB_GRID_COLS] = {};
static uint64_t prevKbBtnKey[2] = {};
static uint64_t prevClearTrackRowKey[3] = {};
static uint64_t prevOverwriteRowKey[2] = {};

FLASHMEM bool uiIsImmediateFrame() {
  return uiCurFrameImmediate;
}

FLASHMEM bool uiTierDue(uint8_t periodTicks) {
  if (uiCurFrameImmediate || periodTicks <= 1) return true;
  return (uiFramePhase % periodTicks) == 0;
}

FLASHMEM uint8_t uiTimelineRrSlot() {
#if defined(ARDUINO_TEENSY_MICROMOD)
  return (uint8_t)(uiFramePhase & 3u);
#else
  return (uint8_t)(uiFramePhase & 1u);
#endif
}

FLASHMEM static uint32_t timelineRoundedMs(uint32_t frames) {
  return (uint32_t)(((uint64_t)frames * 1000ULL + (looper::SAMPLE_RATE_HZ / 2u)) / looper::SAMPLE_RATE_HZ);
}

FLASHMEM static bool timelineFramesMatchTime(uint32_t a, uint32_t b) {
  if ((a <= b + 1u) && (b <= a + 1u)) return true;
  return timelineRoundedMs(a) == timelineRoundedMs(b);
}

FLASHMEM void computeTimelineFrameCtx(TimelineFrameCtx &ctx, int innerW, int playCol) {
  ctx.curFrame = (int64_t)transport.tapeFrame;
  ctx.zoom = timelineZoom;
  ctx.bpmKey = ((uint32_t)songTimeSigIndex() << 24) | (uint32_t)(bpm * 10.0f + 0.5f);
  ctx.winFrames = timelineWindowFrames(ctx.zoom, bpm);
  ctx.halfWinFrames = ctx.winFrames / 2u;
  if (transport.mode == looper::TransportMode::Running) {
    ctx.scrollStep = (uint32_t)(((uint64_t)transport.tapeFrame * (uint64_t)innerW) / max(1u, ctx.winFrames));
#if defined(ARDUINO_TEENSY_MICROMOD)
    ctx.scrollStep >>= 1;
#endif
  } else {
    ctx.scrollStep = (uint32_t)ctx.curFrame;
  }
  ctx.curTick = framesToMidiTicks((uint32_t)ctx.curFrame, bpm);
  ctx.windowTicks = max((int64_t)1, (int64_t)framesToMidiTicks(ctx.winFrames, bpm));
  int64_t winStartF = max((int64_t)0, ctx.curFrame - (int64_t)ctx.halfWinFrames);
  int64_t winEndF = max((int64_t)0, ctx.curFrame + (int64_t)ctx.halfWinFrames);
  ctx.startTick = framesToMidiTicks((uint32_t)winStartF, bpm);
  ctx.endTick = framesToMidiTicks((uint32_t)winEndF, bpm);
  const uint32_t curF  = (uint32_t)max((int64_t)0, ctx.curFrame);
  const uint32_t pInF  = transport.punchInFrame;
  const uint32_t pOutF = transport.punchOutFrame;
  ctx.punchOn = isPunchOrLoopWindowActive();
  ctx.playheadAtPunch = (pOutF >= pInF && curF >= pInF && curF <= pOutF) ||
                        timelineFramesMatchTime(curF, pInF) ||
                        timelineFramesMatchTime(curF, pOutF);
  ctx.punchX0 = timelineFrameToCol((int64_t)pInF, ctx.curFrame, playCol, innerW, ctx.winFrames);
  ctx.punchX1 = timelineFrameToCol((int64_t)pOutF, ctx.curFrame, playCol, innerW, ctx.winFrames);
}

FLASHMEM const PageOps &pageOpsFor(Page p) {
  switch (p) {
    case Page::Audio:           return pageAudioOps();
    case Page::Midi:            return pageMidiOps();
    case Page::SongSettings: return pageSongSettingsOps();
    case Page::Main:            return pageMainOps();
    case Page::SystemSettings:  return pageSystemSettingsOps();
    case Page::Instruments:     return pageInstrumentsOps();
    case Page::InstrumentType:  return pageInstrumentTypeOps();
    case Page::InstrumentEdit:  return pageInstrumentEditOps();
    case Page::Master:          return pageMasterOps();
  }
  return pageAudioOps();
}

FLASHMEM void invalidateAllPagesCache() {
  for (int i = 0; i < NUM_UI_PAGES; i++) {
    const PageOps &ops = pageOpsFor((Page)i);
    if (ops.invalidateCache) {
      ops.invalidateCache();
    }
  }
}

FLASHMEM static void invalidateUiCache() {
  prevHeaderKey = 0;
  prevHeaderTagKey = 0;
  prevHeaderProgKey = 0;
  prevHeaderMidX = -1;
  prevHeaderSubX0 = 0;
  prevHeaderSubX1 = 0;
  prevHeaderWasPlain = false;
  prevStripKey = 0;
  prevInOutMeterKey = 0;
  memset(prevBtnKey, 0, sizeof(prevBtnKey));
  prevKbBannerKey = 0;
  memset(prevKbKey, 0, sizeof(prevKbKey));
  memset(prevKbBtnKey, 0, sizeof(prevKbBtnKey));
  memset(prevClearTrackRowKey, 0, sizeof(prevClearTrackRowKey));
  memset(prevOverwriteRowKey, 0, sizeof(prevOverwriteRowKey));
  invalidateTrackEditOverlayCache();
  invalidateMidiGenModalCache();
  invalidateMidiPerfOverlayCache();
  invalidateHelpOverlayCache();
  invalidateAllPagesCache();
}

FLASHMEM void uiForceRedraw() {
  uiImmediate = true;
}

FLASHMEM void noteUserActivity() {
  lastActivityMs = millis();
  if (screenBlanked) {
    screenBlanked = false;
    uiGeneration++;
    uiImmediate = true;
    board.setBacklight(brightnessToPwm(systemSettings().brightness));
  }
}

FLASHMEM bool isScreenBlanked() {
  return screenBlanked;
}

FLASHMEM void uiShowToast(const char *msg, uint32_t durationMs) {
  snprintf(toastMsg, sizeof(toastMsg), "%s", msg ? msg : "");
  toastUntilMs = millis() + durationMs;
  uiImmediate = true;
}

// Format stereo frame index as MM:SS.mmm (up to 666 seconds = 11:06.000)
FLASHMEM void formatTime(uint32_t frames, char *out, size_t sz) {
  uint32_t totalMs = (uint32_t)(((uint64_t)frames * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
  uint32_t totalSec = totalMs / 1000;
  uint32_t ms = totalMs % 1000;
  uint32_t mm = totalSec / 60;
  uint32_t ss = totalSec % 60;
  snprintf(out, sz, "%02lu:%02lu.%03lu", (unsigned long)mm, (unsigned long)ss, (unsigned long)ms);
}

// Format stereo frame index as BBB.B.E.S.T (Bars.Beats.8ths.16ths.32nds in active time signature)
FLASHMEM void formatBarBeat(uint32_t frames, float curBpm, char *out, size_t sz) {
  int64_t total32nds = framesTo32nds(frames, curBpm);
  const int32_t sub32PerBar = max((int32_t)1, songTimeSigSub32PerBar());
  const int32_t sub32PerPulse = max((int32_t)1, songTimeSigSub32PerPulse());
  int32_t bar = (int32_t)(total32nds / sub32PerBar) + 1;
  int32_t sub32InBar = (int32_t)(total32nds % sub32PerBar);
  int32_t beatInBar = (sub32InBar / sub32PerPulse) + 1;
  int32_t eighthInBar = (sub32InBar / 4) + 1;
  int32_t sixteenthInBar = (sub32InBar / 2) + 1;
  int32_t thirtySecondInBar = sub32InBar + 1;
  snprintf(out, sz, "%03ld.%ld.%ld.%ld.%ld",
           (long)bar, (long)beatInBar, (long)eighthInBar, (long)sixteenthInBar, (long)thirtySecondInBar);
}

FLASHMEM void drawBatteryIcon(bool all, uint16_t ink, uint16_t ground) {
  if (!all && !uiTierDue(6)) return;
  int pct = board.batteryPercent();
  bool chg = board.batteryCharging();
  if (!all && pct == lastBatteryPct && chg == lastBatteryChg) return;
  lastBatteryPct = pct;
  lastBatteryChg = chg;

  auto &t = board.tft();
  const int bw = SX(16), bh = SY(8);
  const int padX = SX(2), padY = SY(2);
  const int x = SCREEN_W - SX(22), y = SY(7);
  t.fillRect(x - padX, y - padY, SX(22), SY(12), ground);
  uint16_t c = (pct >= 0 && pct <= 15 && !chg) ? COLOR_REC : ink;
  t.drawRect(x, y, bw, bh, c);
  t.fillRect(x + bw, y + padY, padX, bh - 2 * padY, c);
  const int maxFill = bw - 2 * padX;
  int fillW = pct < 0 ? SX(10) : constrain(pct * maxFill / 100, 1, maxFill);
  t.fillRect(x + padX, y + padY, fillW, bh - 2 * padY, chg ? COLOR_PLAY : c);
}

// Draw the 3-row M8 spatial page map at (x, y)
// Row 1: [SYSTEM] [SONG] [MAIN]
// Row 2: [AUDIO] [MIDI] [INSTR] [TYPE/EDIT]
// Row 3: [MASTER]
FLASHMEM static void drawPageMap(int x, int y, Page active) {
  const int w = SX(28), h = SY(18);
  const int nw = SX(5), nh = SY(4);
  Surface s(w, h);
  s.fillRect(0, 0, w, h, PANEL);

  // Row 1 (top): SYSTEM, SONG, MAIN
  s.fillRect(SX(1),  SY(1),  nw, nh, (active == Page::SystemSettings) ? ACCENT : DIM);
  s.fillRect(SX(8),  SY(1),  nw, nh, (active == Page::SongSettings)   ? ACCENT : DIM);
  s.fillRect(SX(15), SY(1),  nw, nh, (active == Page::Main)           ? ACCENT : DIM);

  // Row 2 (middle): AUDIO, MIDI, INST, TYPE/EDIT
  s.fillRect(SX(1),  SY(7),  nw, nh, (active == Page::Audio)          ? ACCENT : DIM);
  s.fillRect(SX(8),  SY(7),  nw, nh, (active == Page::Midi)           ? ACCENT : DIM);
  s.fillRect(SX(15), SY(7),  nw, nh, (active == Page::Instruments)    ? ACCENT : DIM);
  s.fillRect(SX(22), SY(7),  nw, nh, (active == Page::InstrumentType || active == Page::InstrumentEdit) ? ACCENT : DIM);

  // Row 3 (bottom): MASTER FX
  s.fillRect(SX(1),  SY(13), nw, nh, (active == Page::Master)         ? ACCENT : DIM);
  s.blit(x, y);
}

// Bottom edge of Top Header Bar: Punch/Loop window & armed Pre-Roll progress + beat-pulsed turnaround cue
FLASHMEM static void drawHeaderPunchLoopBar(bool full, Page pg) {
  constexpr int progH = (SCREEN_H >= 320) ? 3 : 2;
  const int hdrH = SY(24);
  const int progY = hdrH - progH;

  bool armedRec = false;
  bool armedDub = false;
  bool recActive = looper::recording.activeInWindow;
  for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
    if (tracks[i].recSrc == AudioRecSrc::Off) continue;
    if (tracks[i].armMode == ArmMode::Record) armedRec = true;
    else if (tracks[i].armMode == ArmMode::Overdub) armedDub = true;
  }
  for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
    if (midiTracks[i].armMode == ArmMode::Record) {
      armedRec = true;
      if (midiTracks[i].recWindowActive) recActive = true;
    } else if (midiTracks[i].armMode == ArmMode::Overdub) {
      armedDub = true;
      if (midiTracks[i].recWindowActive) recActive = true;
    }
  }

  const looper::PunchLoopCue cue = looper::evaluatePunchLoopCue(armedRec || armedDub);
  if (!cue.active) {
    const uint64_t idleKey = hashMix(hashInit(), 0ULL);
    if (full) {
      prevHeaderProgKey = idleKey;
      return;
    }
    if (prevHeaderProgKey == idleKey) return;
    prevHeaderProgKey = idleKey;
    Surface s(SCREEN_W, progH);
    if (progH > 1) {
      s.fillRect(0, 0, SCREEN_W, progH - 1, PANEL);
    }
    s.fillRect(0, progH - 1, SCREEN_W, 1, DARK);
    s.blit(0, progY);
    return;
  }

  const int fillW = constrain(((int)cue.permille * SCREEN_W + 500) / 1000, PX, SCREEN_W);
  bool beatPulse = false;
  if (cue.tier == 2 && transport.speedQuarter != 0) {
    const uint32_t safeSpb = max(1u, (uint32_t)transport.spb);
    const uint32_t sib = min((uint32_t)transport.sampleInBeat, safeSpb - 1u);
    beatPulse = (sib < (safeSpb * 2u) / 5u);
  }

  const uint16_t pageAccent = (pg == Page::Midi) ? COLOR_MIDI : ACCENT;
  const uint16_t armCol = armedRec ? COLOR_REC : (armedDub ? COLOR_OVERDUB : pageAccent);
  const uint16_t warnTrackGlow = blend565(COLOR_WARN, DARK, 110);
  const uint16_t armTrackGlow = armedRec ? COLOR_REC_DIM : (armedDub ? COLOR_DUB_DIM : warnTrackGlow);

  uint16_t barCol = pageAccent;
  uint16_t tipCol = INK;
  uint16_t trackCol = DARK;
  uint16_t endCapCol = DIM;

  if (cue.isPreRoll) {
    if (cue.tier >= 2) {
      barCol    = beatPulse ? INK : armCol;
      tipCol    = INK;
      trackCol  = beatPulse ? armTrackGlow : DARK;
      endCapCol = beatPulse ? INK : armCol;
    } else {
      barCol    = COLOR_WARN;
      tipCol    = armCol;
      trackCol  = DARK;
      endCapCol = armCol;
    }
  } else {
    const uint16_t baseCol = recActive ? armCol : pageAccent;
    if (cue.tier >= 2) {
      const bool punchOutStop = !transport.loopEnabled && recActive;
      barCol    = beatPulse ? INK : (punchOutStop ? armCol : COLOR_WARN);
      tipCol    = INK;
      trackCol  = beatPulse ? (punchOutStop ? armTrackGlow : warnTrackGlow) : DARK;
      endCapCol = beatPulse ? INK : COLOR_WARN;
    } else if (cue.tier == 1) {
      barCol    = COLOR_WARN;
      tipCol    = INK;
      trackCol  = DARK;
      endCapCol = COLOR_WARN;
    } else {
      barCol    = baseCol;
      tipCol    = INK;
      trackCol  = DARK;
      endCapCol = DIM;
    }
  }

  uint64_t pk = hashMix(hashInit(), 1ULL);
  pk = hashMix(pk, (uint32_t)fillW);
  pk = hashMix(pk, (uint64_t)barCol | ((uint64_t)tipCol << 16) |
                   ((uint64_t)trackCol << 32) | ((uint64_t)endCapCol << 48));
  if (!full && pk == prevHeaderProgKey) return;
  prevHeaderProgKey = pk;

  Surface s(SCREEN_W, progH);
  if (fillW < SCREEN_W) {
    s.fillRect(fillW, 0, SCREEN_W - fillW, progH, trackCol);
    const int capX = max(fillW, SCREEN_W - PX);
    if (capX < SCREEN_W) {
      s.fillRect(capX, 0, SCREEN_W - capX, progH, endCapCol);
    }
  }
  s.fillRect(0, 0, fillW, progH, barCol);
  if (fillW > PX && tipCol != barCol) {
    s.fillRect(fillW - PX, 0, PX, progH, tipCol);
  }
  s.blit(0, progY);
}

// Top Header Bar: Page title, Playhead MM:SS.mmm + Bar.Beat, Page map, Battery
FLASHMEM static void drawHeaderBar(bool full) {
  auto &t = board.tft();
  Page pg = currentPage();
  const PageOps &ops = pageOpsFor(pg);
  const bool helpOpenHdr = isHelpOverlayOpen();
  const bool perfOpenHdr = isMidiPerfOverlayOpen();
  const bool perfBgLat   = isMidiPerfBackgroundLatchActive();
  const char *title = helpOpenHdr ? "HELP"
                                  : (perfOpenHdr ? midiPerfHeaderTitle()
                                                 : ((ops.headerTitle) ? ops.headerTitle() : "AUDIO"));
  const bool teActive = helpOpenHdr || perfOpenHdr || perfBgLat ||
                        (trackEditIsActive() && (pg == trackEditPage())) ||
                        (pg == Page::Midi && isMidiNoteEditorOpen());
  uint64_t tk = hashStr(hashMix(hashInit(), (uint64_t)pg | ((uint64_t)teActive << 8)), title);
  const int hdrH = SY(24);
  const int boxH = SY(20);
  const int tagW = max(SX(62), textWidth(title) + SX(8));
  const int midX = SX(2) + tagW + SX(2);
  const int midW = SX(264) - midX;
  const int boxY = SY(2);

  if (full) {
    t.fillRect(0, 0, SCREEN_W, hdrH, PANEL);
    t.fillRect(0, hdrH - 1, SCREEN_W, 1, DARK);
    keepStreaming();
    drawPageMap(SX(266), SY(3), pg);
    drawBatteryIcon(true, LIGHT, PANEL);
    prevHeaderKey = 0;
    prevHeaderTagKey = 0;
    prevHeaderProgKey = 0;
    prevHeaderMidX = -1;
    prevHeaderWasPlain = false;
  } else {
    drawBatteryIcon(false, LIGHT, PANEL);
  }

  drawHeaderPunchLoopBar(full, pg);

  // Toast notification or live playhead counter in the middle of the header bar
  bool hasToast = toastMsg[0] && (int32_t)(toastUntilMs - millis()) > 0;
  if (!hasToast && toastMsg[0]) {
    toastMsg[0] = '\0';
    prevHeaderKey = 0;
    prevHeaderTagKey = 0;
    prevHeaderMidX = -1;
    prevHeaderWasPlain = false;
    Surface clearS(midW, boxH);
    clearS.fillRect(0, 0, midW, boxH, PANEL);
    clearS.blit(midX, boxY);
    drawPageMap(SX(266), SY(3), pg);
    drawBatteryIcon(true, LIGHT, PANEL);
  }

  if (full || tk != prevHeaderTagKey) {
    prevHeaderTagKey = tk;
    Surface s(tagW, boxH);
    s.fillRect(0, 0, tagW, boxH, PANEL);
    s.drawText(SX(4), TY(boxH), title, teActive ? COLOR_WARN : INK);
    s.blit(SX(2), boxY);
  }

  if (hasToast) {
    uint64_t hk = hashMix(hashStr(hashInit(), toastMsg), 1);
    if (hk != prevHeaderKey) {
      prevHeaderKey = hk;
      prevHeaderWasPlain = false;
      Surface s(midW, boxH);
      s.fillRect(0, 0, midW, boxH, PANEL);
      int msgW = textWidth(toastMsg);
      int pillW = constrain(msgW + SX(12), SX(64), midW - SX(4));
      int pillX = (midW - pillW) / 2;
      int pillY = SY(2);
      int pillH = boxH - 2 * pillY;
      s.fillRect(pillX, pillY, pillW, pillH, COLOR_WARN);
      int tx = pillX + max(2, (pillW - msgW) / 2);
      s.drawText(tx, TY(boxH), toastMsg, BG);
      s.blit(midX, boxY);
    }
    return;
  }

  TransportMode tm = transport.mode;
  const bool armedNow = anyTrackArmed();
  const bool hdrSel = isHeaderRowSelected();
  const int selField = hdrSel ? constrain(headerCell, 0, HEADER_CELL_COUNT - 1) : -1;
  const int optHlField = inputOptHeaderHighlightCell();

  // During steady-state playback, update the live MM:SS.mmm & BBB.B.E.S.T header counter at 10 Hz
  if (!full && prevHeaderKey != 0 && tm == TransportMode::Running &&
      lastHeaderTm == TransportMode::Running && armedNow == lastHeaderArmed &&
      !hdrSel && optHlField < 0 && !uiTierDue(3)) {
    return;
  }
  lastHeaderTm = tm;
  lastHeaderArmed = armedNow;

  char timeStr[16], barStr[20], combined[40];
  uint16_t c = LIGHT;
  bool isStatusMsg = false;
  uint32_t tf = transport.tapeFrame;
  if (tm == TransportMode::CountIn) {
    snprintf(combined, sizeof(combined), "COUNT-IN %ld", (long)(transport.countInRemainingBeats + 1));
    c = COLOR_WARN;
    isStatusMsg = true;
  } else if (tm == TransportMode::WaitThreshold) {
    snprintf(combined, sizeof(combined), "%s", transport.waitAudioThresh ? "WAIT AUDIO THR" : "WAIT MIDI IN");
    c = ((millis() / 250) % 2) ? COLOR_WARN : DIM;
    isStatusMsg = true;
  } else {
    formatTime(tf, timeStr, sizeof(timeStr));
    formatBarBeat(tf, bpm, barStr, sizeof(barStr));
    snprintf(combined, sizeof(combined), "%s %s", timeStr, barStr);
    c = (tm == TransportMode::Running)
            ? (armedNow ? COLOR_REC : COLOR_PLAY)
            : LIGHT;
  }

  const uint16_t pageAccent = (pg == Page::Midi) ? COLOR_MIDI : ACCENT;

  uint64_t hk = hashMix(hashStr(hashInit(), combined), c);
  hk = hashMix(hk, (uint64_t)(selField + 2) | ((uint64_t)(optHlField + 2) << 4) |
                   ((uint64_t)pageAccent << 8) | ((uint64_t)songTimeSigIndex() << 24));
  if (hk != prevHeaderKey) {
    prevHeaderKey = hk;
    int cw = textWidth(combined);
    int refW = isStatusMsg ? cw : textWidth("00:00.000 001.4.8.16.32");
    int targetX = (SX(66) + SX(198) / 2) - midX - refW / 2;
    int tx = constrain(targetX, SX(2), max(SX(2), midW - cw - SX(2)));
    const bool isPlain = isStatusMsg || (selField < 0 && optHlField < 0);
    const int curX0 = tx;
    const int curX1 = min(midW, tx + cw);

    if (!full && isPlain && prevHeaderWasPlain && prevHeaderMidX == midX &&
        prevHeaderSubX1 > prevHeaderSubX0 && curX1 > curX0) {
      int uX0 = min(curX0, (int)prevHeaderSubX0);
      int uX1 = max(curX1, (int)prevHeaderSubX1);
      int uW = uX1 - uX0;
      Surface s(uW, FONT_H);
      s.fillRect(0, 0, uW, FONT_H, PANEL);
      s.drawText(curX0 - uX0, 0, combined, c);
      s.blit(midX + uX0, boxY + TY(boxH));
    } else {
      Surface s(midW, boxH);
      s.fillRect(0, 0, midW, boxH, PANEL);

      if (isPlain) {
        s.drawText(tx, TY(boxH), combined, c);
      } else {
        uint32_t totalMs = (uint32_t)(((uint64_t)tf * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
        uint32_t totalSec = totalMs / 1000;
        uint32_t ms = totalMs % 1000;
        uint32_t mm = totalSec / 60;
        uint32_t ss = totalSec % 60;

        int64_t total32nds = framesTo32nds(tf, bpm);
        const int32_t sub32PerBar = max((int32_t)1, songTimeSigSub32PerBar());
        const int32_t sub32PerPulse = max((int32_t)1, songTimeSigSub32PerPulse());
        int32_t bar = (int32_t)(total32nds / sub32PerBar) + 1;
        int32_t sub32InBar = (int32_t)(total32nds % sub32PerBar);
        int32_t beatInBar = (sub32InBar / sub32PerPulse) + 1;
        int32_t eighthInBar = (sub32InBar / 4) + 1;
        int32_t sixteenthInBar = (sub32InBar / 2) + 1;
        int32_t thirtySecondInBar = sub32InBar + 1;

        char tok[HEADER_CELL_COUNT][16];
        snprintf(tok[0], sizeof(tok[0]), "%02lu", (unsigned long)mm);
        snprintf(tok[1], sizeof(tok[1]), "%02lu", (unsigned long)ss);
        snprintf(tok[2], sizeof(tok[2]), "%03lu", (unsigned long)ms);
        snprintf(tok[3], sizeof(tok[3]), "%03ld", (long)bar);
        snprintf(tok[4], sizeof(tok[4]), "%ld", (long)beatInBar);
        snprintf(tok[5], sizeof(tok[5]), "%ld", (long)eighthInBar);
        snprintf(tok[6], sizeof(tok[6]), "%ld", (long)sixteenthInBar);
        snprintf(tok[7], sizeof(tok[7]), "%ld", (long)thirtySecondInBar);

        PROGMEM static const char *const SEP[HEADER_CELL_COUNT] = {":", ".", " ", ".", ".", ".", ".", ""};
        int curX = tx;
        int ty = TY(boxH);
        int pillY = max(0, ty - SY(2));
        int pillH = min(boxH - pillY, FONT_H + SY(4));

        for (int i = 0; i < HEADER_CELL_COUNT; i++) {
          int tw = textWidth(tok[i]);
          if (i == optHlField) {
            s.fillRect(max(0, curX - PX), pillY, tw + 2 * PX, pillH, LIGHT);
            s.drawText(curX, ty, tok[i], BG);
          } else if (i == selField) {
            s.fillRect(max(0, curX - PX), pillY, tw + 2 * PX, pillH, pageAccent);
            s.drawText(curX, ty, tok[i], BG);
          } else {
            s.drawText(curX, ty, tok[i], c);
          }
          curX += tw + FONT_GAP;
          if (SEP[i][0] != '\0') {
            s.drawText(curX, ty, SEP[i], c);
            curX += textWidth(SEP[i]) + FONT_GAP;
          }
        }
      }
      s.blit(midX, boxY);
    }
    prevHeaderMidX = (int16_t)midX;
    prevHeaderWasPlain = isPlain;
    prevHeaderSubX0 = (int16_t)curX0;
    prevHeaderSubX1 = (int16_t)curX1;
  }
}

// Shared Track Arm Badge Cell (Cell 0 on Audio & MIDI Pages)
FLASHMEM void drawTrackArmBadgeCell(int x, int y, int w, int h, int trackIdx,
                           ArmMode armMode, bool muted, bool sel,
                           uint16_t pageAccent, uint64_t &cacheKey, bool full,
                           const char *armTag) {
  uint16_t badgeBg = sel ? DARK : PANEL;
  uint16_t badgeFg = sel ? pageAccent : (muted ? DIM : LIGHT);
  uint16_t badgeBorder = sel ? pageAccent : MID;
  uint16_t circleCol = 0;

  if (armMode == ArmMode::Record) {
    badgeBg = COLOR_REC_DIM;
    badgeFg = sel ? INK : COLOR_REC;
    badgeBorder = sel ? pageAccent : COLOR_REC;
    circleCol = COLOR_REC;
  } else if (armMode == ArmMode::Overdub) {
    badgeBg = COLOR_DUB_DIM;
    badgeFg = sel ? INK : COLOR_OVERDUB;
    badgeBorder = sel ? pageAccent : COLOR_OVERDUB;
    circleCol = COLOR_OVERDUB;
  }

  const bool punchOn = (circleCol != 0) && songSettings().punchEnabled;
  const uint16_t punchFg = sel ? pageAccent : LIGHT;

  uint64_t k = hashMix(hashInit(), (uint64_t)badgeBg | ((uint64_t)badgeFg << 16) |
                                       ((uint64_t)badgeBorder << 32) | ((uint64_t)circleCol << 48));
  k = hashMix(k, (uint64_t)(uint32_t)trackIdx | ((uint64_t)(punchOn ? 1u : 0u) << 32) |
                     ((uint64_t)punchFg << 40));
  if (armTag && armTag[0]) {
    k = hashStr(k, armTag);
  }
  if (!full && k == cacheKey) return;
  cacheKey = k;

  char badge[12];
  char prefix = (pageAccent == COLOR_MIDI) ? 'M' : 'A';
  snprintf(badge, sizeof(badge), "%c%u", prefix, (unsigned)constrain(trackIdx + 1, 1, 99));
  Surface s(w, h);
  s.drawBox(badgeBg, badgeBorder);
  int tx = (w - textWidth(badge)) / 2;
  if (circleCol != 0) {
    const int r = SY(3);
    if (armTag && armTag[0]) {
      if (punchOn) {
        const int cx = w / 2;
        const int barY = SY(3);
        const int cy = barY + FONT_H / 2;
        const int barW = textWidth("|");
        const int leftX = max(PX + 1, cx - r - SX(2) - barW);
        const int rightX = min(w - PX - 1 - barW, cx + r + SX(2));
        s.drawCircle(cx, cy, r, circleCol);
        s.drawText(leftX, barY, "|", punchFg);
        s.drawText(rightX, barY, "|", punchFg);
        s.drawText((w - textWidth(armTag)) / 2, SY(15), armTag, badgeFg);
        s.drawText(tx, SY(27), badge, badgeFg);
      } else {
        const int diam = 2 * r + 1;
        const int gap = SX(2);
        const int tagW = textWidth(armTag);
        const int totW = diam + gap + tagW;
        const int startX = max(PX + 1, (w - totW) / 2);
        const int topY = SY(5);
        s.drawCircle(startX + r, topY + FONT_H / 2, r, circleCol);
        s.drawText(startX + diam + gap, topY, armTag, badgeFg);
        s.drawText(tx, SY(21), badge, badgeFg);
      }
    } else {
      const int cx = w / 2;
      const int cy = SY(10);
      s.drawCircle(cx, cy, r, circleCol);
      if (punchOn) {
        const int barW = textWidth("|");
        const int barY = cy - FONT_H / 2;
        const int leftX = max(PX + 1, cx - r - SX(2) - barW);
        const int rightX = min(w - PX - 1 - barW, cx + r + SX(2));
        s.drawText(leftX, barY, "|", punchFg);
        s.drawText(rightX, barY, "|", punchFg);
      }
      s.drawText(tx, SY(21), badge, badgeFg);
    }
  } else {
    s.drawText(tx, TY(h), badge, badgeFg);
  }
  s.blit(x, y);
}

// Audio Track Recording Source Badge Cell (top half of Cell 1 column on Audio Page)
FLASHMEM void drawTrackSrcBadgeCell(int x, int y, int w, int h,
                            AudioRecSrc recSrc, bool sel,
                            uint16_t pageAccent, uint64_t &cacheKey, bool full) {
  const bool srcOn = (recSrc != AudioRecSrc::Off);
  const char *lbl = audioRecSrcLabel(recSrc);
  uint16_t bg = srcOn ? pageAccent : (sel ? DARK : PANEL);
  uint16_t border = srcOn ? (sel ? INK : pageAccent) : (sel ? pageAccent : MID);
  uint16_t fg = srcOn ? BG : (sel ? LIGHT : DIM);

  uint64_t k = hashMix(hashInit(), (uint64_t)bg | ((uint64_t)border << 16) |
                                       ((uint64_t)fg << 32) | ((uint64_t)recSrc << 48) |
                                       ((uint64_t)sel << 56));
  if (!full && k == cacheKey) return;
  cacheKey = k;

  Surface s(w, h);
  if (srcOn && sel) {
    s.drawBox(BG, border);
    s.fillRect(2 * PX, 2 * PX, w - 4 * PX, h - 4 * PX, bg);
  } else {
    s.drawBox(bg, border);
  }
  int tw = textWidth(lbl);
  s.drawText((w - tw) / 2, TY(h), lbl, fg);
  s.blit(x, y);
}

// Shared Track Trigger Badge Cell (bottom half on Audio Page, full Cell 1 on MIDI Page)
FLASHMEM void drawTrackTrigBadgeCell(int x, int y, int w, int h,
                            TrigMode trigMode, bool sel,
                            uint16_t pageAccent, uint64_t &cacheKey, bool full) {
  const bool trigOn = (trigMode == TrigMode::Threshold);
  const char *lbl = "TRG";
  uint16_t bg = trigOn ? pageAccent : (sel ? DARK : PANEL);
  uint16_t border = trigOn ? (sel ? INK : pageAccent) : (sel ? pageAccent : MID);
  uint16_t fg = trigOn ? BG : (sel ? LIGHT : DIM);

  uint64_t k = hashMix(hashInit(), (uint64_t)bg | ((uint64_t)border << 16) |
                                       ((uint64_t)fg << 32) | ((uint64_t)trigMode << 48) |
                                       ((uint64_t)sel << 50));
  if (!full && k == cacheKey) return;
  cacheKey = k;

  Surface s(w, h);
  if (trigOn && sel) {
    s.drawBox(BG, border);
    s.fillRect(2 * PX, 2 * PX, w - 4 * PX, h - 4 * PX, bg);
  } else {
    s.drawBox(bg, border);
  }
  int tw = textWidth(lbl);
  s.drawText((w - tw) / 2, TY(h), lbl, fg);
  s.blit(x, y);
}

// Shared Two-Line Labeled Parameter Box (Audio VOL/PAN, MIDI IN/OUT, Master FX/VOL)
FLASHMEM void drawTwoLineParamBox(int x, int y, int w, int h,
                         const char *label, const char *valStr,
                         bool sel, bool active, uint16_t pageAccent,
                         int lblY, int valY, uint64_t &cacheKey, bool full) {
  uint16_t bg = sel ? DARK : PANEL;
  uint16_t border = sel ? pageAccent : MID;
  uint16_t lblCol = sel ? INK : LIGHT;
  uint16_t valCol = sel ? pageAccent : (active ? LIGHT : DIM);

  uint64_t k = hashStr(hashInit(), label);
  k = hashStr(k, valStr);
  k = hashMix(k, (uint64_t)bg | ((uint64_t)border << 16) |
                     ((uint64_t)lblCol << 32) | ((uint64_t)valCol << 48));
  if (!full && k == cacheKey) return;
  cacheKey = k;

  Surface s(w, h);
  s.drawBox(bg, border);
  int lw = textWidth(label);
  s.drawText((w - lw) / 2, lblY, label, lblCol);
  int vw = textWidth(valStr);
  s.drawText((w - vw) / 2, valY, valStr, valCol);
  s.blit(x, y);
}

// Shared Settings Table Row (Song Settings & System Settings Pages)
FLASHMEM void drawSettingsTableRow(int y, uint32_t rowId, const char *label, const char *valStr,
                          bool sel, bool isOff, bool isPill,
                          uint64_t &cacheKey, bool full) {
  const int rw = SX(308), rh = SY(24);
  uint16_t vColor = sel ? ACCENT : (isOff ? DIM : LIGHT);
  uint16_t bg = sel ? DARK : PANEL;
  uint16_t border = sel ? ACCENT : MID;
  uint16_t barCol = DIM;

  uint64_t rk = hashStr(hashInit(), label);
  rk = hashStr(rk, valStr);
  rk = hashMix(rk, (uint64_t)rowId | ((uint64_t)bg << 32) | ((uint64_t)border << 48));
  rk = hashMix(rk, (uint64_t)vColor | ((uint64_t)barCol << 16) |
                       ((uint64_t)sel << 32) | ((uint64_t)isPill << 33));
  if (!full && rk == cacheKey) return;
  cacheKey = rk;

  Surface s(rw, rh);
  s.drawBox(bg, border);
  s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);
  s.drawText(SX(10), TY(rh), label, sel ? INK : LIGHT);

  if (isPill) {
    const int pw = SX(80), ph = SY(16);
    const int px = rw - SX(6) - pw, py = (rh - ph) / 2;
    uint16_t pBg = sel ? ACCENT : PANEL;
    uint16_t pFg = sel ? BG : LIGHT;
    uint16_t pBd = sel ? INK : MID;
    s.drawPill(px, py, pw, ph, valStr, pFg, pBg, pBd);
  } else {
    int vw = textWidth(valStr);
    s.drawText(rw - SX(8) - vw, TY(rh), valStr, vColor);
  }
  s.blit(SX(6), y);
}

// Draw a clockwise circular loop arrow icon centered at (cx, cy)
FLASHMEM static void drawLoopArrowIcon(Surface &s, int cx, int cy, uint16_t color) {
  const int rOut = SY(6);       // 6 on Model:01, 8 on Model:02
  const int rIn = rOut - PX;    // 4 on Model:01, 6 on Model:02
  const int rMid = rOut - 1;    // 5 on Model:01, 7 on Model:02
  const int rOut2 = rOut * rOut + rOut / 2;
  const int rIn2 = rIn * rIn - rIn / 2;
  const int gapMaxY = (rOut >= 8) ? 3 : 2;

  // 1. Circular arc (~300 degrees), leaving a gap on the lower-right below the arrowhead
  for (int dy = -rOut; dy <= rOut; dy++) {
    for (int dx = -rOut; dx <= rOut; dx++) {
      int d2 = dx * dx + dy * dy;
      if (d2 >= rIn2 && d2 <= rOut2) {
        if (dx > 0 && dy >= -1 && dy <= gapMaxY) continue;
        s.drawPixel(cx + dx, cy + dy, color);
      }
    }
  }

  // 2. Clockwise downward-pointing triangular arrowhead on the right side of the ring
  const int arrowRows = (rOut >= 8) ? 4 : 3;
  for (int row = 0; row < arrowRows; row++) {
    int py = cy - row;
    int halfW = row;
    for (int dx = -halfW; dx <= halfW; dx++) {
      s.drawPixel(cx + rMid + dx, py, color);
    }
  }
}

PROGMEM static const char *const ZOOM_BTN_LABELS[TIMELINE_ZOOM_COUNT] = {
  "1b", "4B", "16B", "32B", "FUL"
};

FLASHMEM static void getTransportBtnLayout(int btnX[TR_CELL_COUNT], int btnW[TR_CELL_COUNT]) {
  constexpr int gap = SX(2);
  constexpr int btnH = SY(26);
  constexpr int recLoopW = btnH + SX(2);
  constexpr int zoomW = SX(34);
  constexpr int zoomX = 3 * gap + 2 * recLoopW;
  constexpr int rtzX = zoomX + zoomW + gap;
  constexpr int remW = (SCREEN_W - gap) - rtzX - 3 * gap;
  constexpr int navW = (remW - SX(34)) / 4;
  constexpr int playW = remW - 3 * navW;
  btnX[TR_CELL_REC]  = gap;
  btnX[TR_CELL_LOOP] = 2 * gap + recLoopW;
  btnX[TR_CELL_ZOOM] = zoomX;
  btnX[TR_CELL_RTZ]  = rtzX;
  btnX[TR_CELL_REW]  = rtzX + navW + gap;
  btnX[TR_CELL_PLAY] = rtzX + 2 * (navW + gap);
  btnX[TR_CELL_FF]   = rtzX + 2 * (navW + gap) + playW + gap;
  btnW[TR_CELL_REC]  = recLoopW;
  btnW[TR_CELL_LOOP] = recLoopW;
  btnW[TR_CELL_ZOOM] = zoomW;
  btnW[TR_CELL_RTZ]  = navW;
  btnW[TR_CELL_REW]  = navW;
  btnW[TR_CELL_PLAY] = playW;
  btnW[TR_CELL_FF]   = navW;
}

// Shared Top Transport & Locator Bar for Page::Audio, Page::Midi, and Page::Master
FLASHMEM void drawTransportBar(bool isSelectedRow, int selCell, bool full) {
  auto &t = board.tft();
  if (full) {
    t.fillRect(0, SY(71), SCREEN_W, 1, DARK);
  }

  // 1. Interactive Information Bar (5 Hz tier in steady-state) + Live stereo input/output meter strip (30 Hz)
  const SongSettings &ps = songSettings();
  const Page pg = currentPage();
  const bool isMidiPage = (pg == Page::Midi);
  const uint16_t pageAccent = isMidiPage ? COLOR_MIDI : ACCENT;
  const int stripH = SY(16);
  const int infoStripW = SX(244);
  const int meterStripX = infoStripW;
  const int meterStripW = SCREEN_W - meterStripX;

  if (full || prevStripKey == 0 || uiTierDue(6)) {
    const bool winOn = isInfoPunchWindowVisible();
    const bool isInfoRow = (pg == Page::Midi)   ? (midiRow == INFO_ROW)
                         : (pg == Page::Audio)  ? (audioRow == INFO_ROW)
                         : (pg == Page::Master) ? (masterRow == MASTER_ROW_INFO)
                                                : false;
    const int maxInfoCell = activeInfoCellCount();
    const int infoSelCell = isInfoRow ? constrain(selCell, 0, maxInfoCell - 1) : -1;
    const bool barBeatMode = isPunchBarBeatMode();
    const bool windowActive = ps.punchEnabled || ps.loopEnabled;

    char cellTxt[INFO_CELL_COUNT][24];
    bool cellDim[INFO_CELL_COUNT] = {false, false, false};

    int bpmTenths = (int)(bpm * 10.0f + 0.5f);
    snprintf(cellTxt[INFO_CELL_BPM], sizeof(cellTxt[INFO_CELL_BPM]), "%3d.%dBPM",
             bpmTenths / 10, bpmTenths % 10);

    if (winOn) {
      char inT[20], outT[20];
      if (barBeatMode) {
        formatBarBeat(ps.punchInFrame, bpm, inT, sizeof(inT));
        formatBarBeat(ps.punchOutFrame, bpm, outT, sizeof(outT));
      } else {
        formatTime(ps.punchInFrame, inT, sizeof(inT));
        formatTime(ps.punchOutFrame, outT, sizeof(outT));
      }
      snprintf(cellTxt[INFO_CELL_SLOT1], sizeof(cellTxt[INFO_CELL_SLOT1]), "IN %s", inT);
      snprintf(cellTxt[INFO_CELL_SLOT2], sizeof(cellTxt[INFO_CELL_SLOT2]), "OUT %s", outT);
    } else {
      const char *met = (ps.metroMode == MetroMode::AlwaysOn) ? "MET:ON"
                      : (ps.metroMode == MetroMode::RecOnly)  ? "MET:REC" : "MET:OFF";
      snprintf(cellTxt[INFO_CELL_SLOT1], sizeof(cellTxt[INFO_CELL_SLOT1]), "%s", met);
      cellDim[INFO_CELL_SLOT1] = (ps.metroMode == MetroMode::Off);

      int countInBars = (int)ps.countInBeats / 4;
      snprintf(cellTxt[INFO_CELL_SLOT2], sizeof(cellTxt[INFO_CELL_SLOT2]), "CIN:%dB", countInBars);
      cellDim[INFO_CELL_SLOT2] = (countInBars == 0);
    }

    uint64_t sk = hashInit();
    for (int c = 0; c < INFO_CELL_COUNT; c++) {
      sk = hashStr(sk, cellTxt[c]);
      sk = hashMix(sk, cellDim[c] ? 1 : 0);
    }
    sk = hashMix(sk, (uint64_t)(infoSelCell + 2) | ((uint64_t)pageAccent << 8) |
                     ((uint64_t)winOn << 24) | ((uint64_t)barBeatMode << 25) |
                     ((uint64_t)windowActive << 26) |
                     ((uint64_t)songTimeSigIndex() << 28));

    if (full || sk != prevStripKey) {
      prevStripKey = sk;
      Surface s(infoStripW, stripH);
      s.fillRect(0, 0, infoStripW, stripH, BG);

      if (winOn) {
        PROGMEM static const int punchX[2] = {SX(2), SX(123)};
        PROGMEM static const int punchW[2] = {SX(119), SX(119)};
        PROGMEM static const char *const PUNCH_PREFIX[2] = {"IN", "OUT"};
        uint32_t punchFrames[2] = {ps.punchInFrame, ps.punchOutFrame};
        const int cellsPerBox = barBeatMode ? 5 : 3;

        for (int b = 0; b < 2; b++) {
          int baseCell = b * cellsPerBox;
          bool boxSel = (infoSelCell >= baseCell && infoSelCell < baseCell + cellsPerBox);
          int subSel = boxSel ? (infoSelCell - baseCell) : -1;
          int cx = punchX[b], cw = punchW[b];
          uint16_t bg = boxSel ? DARK : PANEL;
          uint16_t border = boxSel ? pageAccent : MID;
          uint16_t fg = !windowActive ? DIM : (boxSel ? INK : LIGHT);
          uint16_t pfxFg = !windowActive ? DIM : (boxSel ? pageAccent : LIGHT);

          s.fillRect(cx, 0, cw, stripH, border);
          s.fillRect(cx + 1, 1, cw - 2, stripH - 2, bg);

          char tok[5][16];
          PROGMEM static const char *const TIME_SEP[3] = {":", ".", ""};
          PROGMEM static const char *const BAR_SEP[5] = {".", ".", ".", ".", ""};
          const char *const *sep = barBeatMode ? BAR_SEP : TIME_SEP;

          if (barBeatMode) {
            int64_t total32nds = framesTo32nds(punchFrames[b], bpm);
            const int32_t sub32PerBar = max((int32_t)1, songTimeSigSub32PerBar());
            const int32_t sub32PerPulse = max((int32_t)1, songTimeSigSub32PerPulse());
            int32_t bar = (int32_t)(total32nds / sub32PerBar) + 1;
            int32_t sub32InBar = (int32_t)(total32nds % sub32PerBar);
            int32_t beatInBar = (sub32InBar / sub32PerPulse) + 1;
            int32_t eighthInBar = (sub32InBar / 4) + 1;
            int32_t sixteenthInBar = (sub32InBar / 2) + 1;
            int32_t thirtySecondInBar = sub32InBar + 1;

            snprintf(tok[0], sizeof(tok[0]), "%03ld", (long)bar);
            snprintf(tok[1], sizeof(tok[1]), "%ld", (long)beatInBar);
            snprintf(tok[2], sizeof(tok[2]), "%ld", (long)eighthInBar);
            snprintf(tok[3], sizeof(tok[3]), "%ld", (long)sixteenthInBar);
            snprintf(tok[4], sizeof(tok[4]), "%ld", (long)thirtySecondInBar);
          } else {
            uint32_t totalMs = (uint32_t)(((uint64_t)punchFrames[b] * 1000 + SAMPLE_RATE_HZ / 2) / SAMPLE_RATE_HZ);
            uint32_t totalSec = totalMs / 1000;
            uint32_t ms = totalMs % 1000;
            uint32_t mm = totalSec / 60;
            uint32_t ss = totalSec % 60;

            snprintf(tok[0], sizeof(tok[0]), "%02lu", (unsigned long)mm);
            snprintf(tok[1], sizeof(tok[1]), "%02lu", (unsigned long)ss);
            snprintf(tok[2], sizeof(tok[2]), "%03lu", (unsigned long)ms);
          }

          int valW = 0;
          for (int i = 0; i < cellsPerBox; i++) {
            valW += textWidth(tok[i]);
            if (i + 1 < cellsPerBox) valW += FONT_GAP;
            if (sep[i][0] != '\0') {
              valW += textWidth(sep[i]) + FONT_GAP;
            }
          }

          const int lblX = cx + SX(4);
          const int pfxW = textWidth(PUNCH_PREFIX[b]);
          const int ty = TY(stripH);
          const int pillY = max(1, ty - SY(2));
          const int pillH = min(stripH - 1 - pillY, FONT_H + SY(4));

          s.drawText(lblX, ty, PUNCH_PREFIX[b], pfxFg);

          const int minValX = lblX + pfxW + PX + 1;
          const int valZoneX = max(minValX, cx + SX(29));
          const int valRight = cx + cw - (PX + 2);
          const int valZoneW = max(0, valRight - valZoneX);
          int curX = valZoneX + (valZoneW - valW) / 2;
          if (curX + valW > valRight) curX = valRight - valW;
          if (curX < minValX) curX = minValX;

          for (int i = 0; i < cellsPerBox; i++) {
            int tw = textWidth(tok[i]);
            if (i == subSel) {
              s.fillRect(curX - PX, pillY, tw + 2 * PX, pillH, pageAccent);
              s.drawText(curX, ty, tok[i], BG);
            } else {
              s.drawText(curX, ty, tok[i], fg);
            }
            curX += tw + FONT_GAP;
            if (sep[i][0] != '\0') {
              s.drawText(curX, ty, sep[i], fg);
              curX += textWidth(sep[i]) + FONT_GAP;
            }
          }
        }
      } else {
        PROGMEM static const int infoX[INFO_CELL_COUNT] = {SX(2), SX(76), SX(160)};
        PROGMEM static const int infoW[INFO_CELL_COUNT] = {SX(72), SX(82), SX(82)};

        for (int c = 0; c < INFO_CELL_COUNT; c++) {
          bool sel = (infoSelCell == c);
          int cx = infoX[c], cw = infoW[c];
          uint16_t bg = sel ? DARK : PANEL;
          uint16_t border = sel ? pageAccent : MID;
          uint16_t fg = sel ? pageAccent : (cellDim[c] ? DIM : LIGHT);

          s.fillRect(cx, 0, cw, stripH, border);
          s.fillRect(cx + 1, 1, cw - 2, stripH - 2, bg);
          int tw = textWidth(cellTxt[c]);
          s.drawText(cx + max(2, (cw - tw) / 2), TY(stripH), cellTxt[c], fg);
        }
      }
      s.blit(0, SY(26));
    }
  }

  float inL, inR;
  takeInputPeaks(inL, inR);
  trSmoothInL = max(inL, trSmoothInL * 0.8f);
  trSmoothInR = max(inR, trSmoothInR * 0.8f);
  if (trSmoothInL < 0.002f) trSmoothInL = 0.0f;
  if (trSmoothInR < 0.002f) trSmoothInR = 0.0f;

  float outL, outR;
  takeOutputPeaks(outL, outR);
  trSmoothOutL = max(outL, trSmoothOutL * 0.8f);
  trSmoothOutR = max(outR, trSmoothOutR * 0.8f);
  if (trSmoothOutL < 0.002f) trSmoothOutL = 0.0f;
  if (trSmoothOutR < 0.002f) trSmoothOutR = 0.0f;

  const int barMaxH = SY(12);
  int inHL  = constrain((int)(sqrtf(trSmoothInL)  * (float)barMaxH + 0.5f), 0, barMaxH);
  int inHR  = constrain((int)(sqrtf(trSmoothInR)  * (float)barMaxH + 0.5f), 0, barMaxH);
  int outHL = constrain((int)(sqrtf(trSmoothOutL) * (float)barMaxH + 0.5f), 0, barMaxH);
  int outHR = constrain((int)(sqrtf(trSmoothOutR) * (float)barMaxH + 0.5f), 0, barMaxH);
  bool clipInL  = trSmoothInL  > 0.9f;
  bool clipInR  = trSmoothInR  > 0.9f;
  bool clipOutL = trSmoothOutL > 0.9f;
  bool clipOutR = trSmoothOutR > 0.9f;

  uint64_t mk = hashMix(hashInit(),
                        (uint64_t)inHL | ((uint64_t)inHR << 8) |
                        ((uint64_t)outHL << 16) | ((uint64_t)outHR << 24) |
                        ((uint64_t)clipInL << 32) | ((uint64_t)clipInR << 33) |
                        ((uint64_t)clipOutL << 34) | ((uint64_t)clipOutR << 35) |
                        ((uint64_t)pageAccent << 40));
  if (full || prevInOutMeterKey == 0 ||
      (uiTierDue(METER_TIER_PERIOD) && mk != prevInOutMeterKey)) {
    prevInOutMeterKey = mk;
    Surface ms(meterStripW, stripH);
    ms.fillRect(0, 0, meterStripW, stripH, BG);

    const int barW = SX(3);
    const int barGap = SX(2);
    const int barY = (stripH - barMaxH) / 2;

    const int inLblX = SX(248) - meterStripX;
    ms.drawText(inLblX, TY(stripH), "IN", DIM);
    const int inBarX0 = inLblX + textWidth("IN") + SX(3);
    const int inBarX1 = inBarX0 + barW + barGap;
    ms.fillRect(inBarX0, barY, barW, barMaxH, DARK);
    ms.fillRect(inBarX1, barY, barW, barMaxH, DARK);
    if (inHL > 0) ms.fillRect(inBarX0, barY + (barMaxH - inHL), barW, inHL, clipInL ? COLOR_REC : pageAccent);
    if (inHR > 0) ms.fillRect(inBarX1, barY + (barMaxH - inHR), barW, inHR, clipInR ? COLOR_REC : pageAccent);

    const int outLblX = SX(281) - meterStripX;
    ms.drawText(outLblX, TY(stripH), "OUT", DIM);
    const int outBarX0 = outLblX + textWidth("OUT") + SX(3);
    const int outBarX1 = outBarX0 + barW + barGap;
    ms.fillRect(outBarX0, barY, barW, barMaxH, DARK);
    ms.fillRect(outBarX1, barY, barW, barMaxH, DARK);
    if (outHL > 0) ms.fillRect(outBarX0, barY + (barMaxH - outHL), barW, outHL, clipOutL ? COLOR_REC : pageAccent);
    if (outHR > 0) ms.fillRect(outBarX1, barY + (barMaxH - outHR), barW, outHR, clipOutR ? COLOR_REC : pageAccent);
    ms.blit(meterStripX, SY(26));
  }
  keepStreaming();

  // 2. Six Transport Buttons: [ REC/PUNCH ] [ LOOP ] [ |< ] [ << ] [ PLAY ] [ >> ]
  bool armedRec = false;
  bool armedDub = false;
  for (int i = 0; i < NUM_AUDIO_TRACKS; i++) {
    if (tracks[i].armMode == ArmMode::Record) armedRec = true;
    else if (tracks[i].armMode == ArmMode::Overdub) armedDub = true;
  }
  for (int i = 0; i < NUM_MIDI_TRACKS; i++) {
    if (midiTracks[i].armMode == ArmMode::Record) armedRec = true;
    else if (midiTracks[i].armMode == ArmMode::Overdub) armedDub = true;
  }

  const int btnY = SY(43);
  const int btnH = SY(26);
  int btnX[TR_CELL_COUNT];
  int btnW[TR_CELL_COUNT];
  getTransportBtnLayout(btnX, btnW);
  TransportMode tm = transport.mode;

  for (int c = 0; c < TR_CELL_COUNT; c++) {
    bool sel = isSelectedRow && (selCell == c);

    if (c == TR_CELL_REC) {
      uint16_t aBg = sel ? DARK : PANEL;
      uint16_t aBorder = sel ? pageAccent : MID;
      uint16_t aCircle = DIM;
      if (armedRec) {
        aBg = COLOR_REC_DIM;
        aBorder = sel ? pageAccent : COLOR_REC;
        aCircle = COLOR_REC;
      } else if (armedDub) {
        aBg = COLOR_DUB_DIM;
        aBorder = sel ? pageAccent : COLOR_OVERDUB;
        aCircle = COLOR_OVERDUB;
      }
      uint16_t punchFg = sel ? pageAccent : LIGHT;

      uint64_t bk = hashMix(hashInit(),
                            (uint64_t)aBg | ((uint64_t)aBorder << 16) |
                            ((uint64_t)aCircle << 32) | ((uint64_t)punchFg << 48));
      bk = hashMix(bk, ps.punchEnabled ? 1ULL : 0ULL);
      if (full || bk != prevBtnKey[c]) {
        prevBtnKey[c] = bk;
        const int bw = btnW[c];
        Surface s(bw, btnH);
        s.drawBox(aBg, aBorder);
        const int cx = bw / 2;
        const int cy = btnH / 2;
        const int r = SY(6) - 1;
        s.drawCircle(cx, cy, r, aCircle);
        if (ps.punchEnabled) {
          int barW = textWidth("|");
          int leftX = max(PX + 1, cx - r - SX(2) - barW);
          int rightX = min(bw - PX - 1 - barW, cx + r + SX(2));
          s.drawText(leftX, TY(btnH), "|", punchFg);
          s.drawText(rightX, TY(btnH), "|", punchFg);
        }
        s.blit(btnX[c], btnY);
      }
      continue;
    }

    if (c == TR_CELL_LOOP) {
      const bool loopOn = ps.loopEnabled;
      uint16_t lBg = loopOn ? pageAccent : (sel ? DARK : PANEL);
      uint16_t lBorder = loopOn ? (sel ? INK : pageAccent) : (sel ? pageAccent : MID);
      uint16_t lFg = loopOn ? BG : DIM;

      uint64_t bk = hashMix(hashInit(),
                            (uint64_t)lBg | ((uint64_t)lBorder << 16) |
                            ((uint64_t)lFg << 32) | ((uint64_t)loopOn << 48) |
                            ((uint64_t)sel << 49));
      if (full || bk != prevBtnKey[c]) {
        prevBtnKey[c] = bk;
        const int bw = btnW[c];
        Surface s(bw, btnH);
        if (loopOn && sel) {
          s.drawBox(BG, lBorder);
          s.fillRect(2 * PX, 2 * PX, bw - 4 * PX, btnH - 4 * PX, lBg);
        } else {
          s.drawBox(lBg, lBorder);
        }
        drawLoopArrowIcon(s, bw / 2, btnH / 2, lFg);
        s.blit(btnX[c], btnY);
      }
      continue;
    }

    const char *label = "";
    char playLabel[16];
    uint16_t fg = LIGHT, bg = PANEL, border = sel ? pageAccent : MID;

    switch (c) {
      case TR_CELL_ZOOM:
        label = ZOOM_BTN_LABELS[constrain((int)timelineZoom, 0, (int)TIMELINE_ZOOM_COUNT - 1)];
        break;
      case TR_CELL_RTZ:
        label = "|<";
        break;
      case TR_CELL_REW:
        label = "<<";
        break;
      case TR_CELL_PLAY: {
        if (tm == TransportMode::Running) {
          appFormatPlaybackSpeedLabel(playLabel, sizeof(playLabel), false);
          label = playLabel;
          bg = transport.spinDownStopping ? COLOR_WARN : pageAccent;
          fg = BG;
          if (sel) border = INK;
        } else if (tm == TransportMode::CountIn) {
          label = "CNT";
          bg = COLOR_WARN;
          fg = BG;
          if (sel) border = INK;
        } else if (tm == TransportMode::WaitThreshold) {
          label = "WAIT";
          bg = COLOR_WARN;
          fg = BG;
          if (sel) border = INK;
        } else {
          appFormatPlaybackSpeedLabel(playLabel, sizeof(playLabel), true);
          label = playLabel;
        }
        break;
      }
      case TR_CELL_FF:
        label = ">>";
        break;
    }

    if (sel && bg == PANEL) {
      bg = DARK;
      if (fg == LIGHT) fg = pageAccent;
    }

    uint64_t bk = hashStr(hashInit(), label);
    bk = hashMix(bk, (uint64_t)bg | ((uint64_t)fg << 16) | ((uint64_t)border << 32) | ((uint64_t)sel << 48));
    if (full || bk != prevBtnKey[c]) {
      prevBtnKey[c] = bk;
      Surface s(btnW[c], btnH);
      if (sel && bg != DARK && bg != PANEL) {
        s.drawBox(BG, border);
        s.fillRect(2 * PX, 2 * PX, btnW[c] - 4 * PX, btnH - 4 * PX, bg);
      } else {
        s.drawBox(bg, border);
      }
      if (c == TR_CELL_PLAY && tm == TransportMode::Running) {
        const int sq = SY(10);
        const int gapSq = SX(4);
        int tw = textWidth(label);
        int totalW = sq + gapSq + tw;
        int startX = max(2, (btnW[c] - totalW) / 2);
        s.fillRect(startX, (btnH - sq) / 2, sq, sq, fg);
        s.drawText(startX + sq + gapSq, TY(btnH), label, fg);
      } else {
        int tw = textWidth(label);
        s.drawText(max(2, (btnW[c] - tw) / 2), TY(btnH), label, fg);
      }
      s.blit(btnX[c], btnY);
    }
  }
}

// Shared On-Screen Keyboard Modal for Naming & Saving a Song or Instrument
PROGMEM static const char *const KB_LABELS[KB_GRID_ROWS][KB_GRID_COLS] = {
  {"A", "B", "C", "D", "E", "F", "G", "H", "I", "J"},
  {"K", "L", "M", "N", "O", "P", "Q", "R", "S", "T"},
  {"U", "V", "W", "X", "Y", "Z", "_", "-", "0", "1"},
  {"2", "3", "4", "5", "6", "7", "8", "9", "DEL", "CLR"}
};

FLASHMEM void drawSaveKeyboardModal(bool full) {
  const KeyboardTarget tgt = saveKeyboardTarget();
  const bool isInst = (tgt == KeyboardTarget::Instrument);
  const bool isPlaylist = (tgt == KeyboardTarget::PlaylistNew || tgt == KeyboardTarget::PlaylistRename);
  const bool isSampleRec = (tgt == KeyboardTarget::SamplerRecord);
  const bool isMidiMapPreset = (tgt == KeyboardTarget::MidiMapPreset);
  const bool isMidiMsgPreset = (tgt == KeyboardTarget::MidiMsgPreset);
  const int maxLen = saveKeyboardMaxLen();

  // 1. Name Input Box
  {
    int len = (int)strlen(saveKeyboardBuf);
    char disp[32];
    snprintf(disp, sizeof(disp), "%s%s", saveKeyboardBuf, (len < maxLen) ? "_" : "");
    char countStr[12];
    snprintf(countStr, sizeof(countStr), "%d/%d", len, maxLen);
    const char *prompt = isInst ? "INST NAME: "
                       : (tgt == KeyboardTarget::PlaylistNew) ? "PLAYLIST: "
                       : (tgt == KeyboardTarget::PlaylistRename) ? "RENAME: "
                       : isSampleRec ? "SAMPLE: "
                       : isMidiMapPreset ? "PRESET: "
                       : isMidiMsgPreset ? "MSG NAME: "
                                         : "SAVE AS: ";

    uint64_t bk = hashStr(hashInit(), disp);
    bk = hashStr(bk, prompt);
    bk = hashMix(bk, (uint64_t)len | ((uint64_t)maxLen << 8) | ((uint64_t)ACCENT << 16));
    if (full || bk != prevKbBannerKey) {
      prevKbBannerKey = bk;
      const int bw = SX(308), bh = SY(24);
      const int promptX = SX(8);
      const int dispX = promptX + textWidth(prompt) + FONT_GAP;
      const int cw = textWidth(countStr);
      const int countX = bw - SX(8) - cw;
      const int maxDispW = max(SX(20), countX - SX(6) - dispX);
      const char *dispView = disp;
      while (*dispView != '\0' && textWidth(dispView) > maxDispW) {
        dispView++;
      }
      Surface s(bw, bh);
      s.drawBox(DARK, ACCENT);
      s.drawText(promptX, TY(bh), prompt, LIGHT);
      s.drawText(dispX, TY(bh), dispView, ACCENT);
      s.drawText(countX, TY(bh), countStr, DIM);
      s.blit(SX(6), SY(28));
    }
  }
  keepStreaming();

  // 2. 10x4 Character Grid
  for (int r = 0; r < KB_GRID_ROWS; r++) {
    int y = SY(60) + r * SY(33);
    int h = SY(29);
    for (int c = 0; c < KB_GRID_COLS; c++) {
      int x = (c < 8) ? (SX(6) + c * SX(30)) : (c == 8 ? SX(246) : SX(282));
      int w = (c < 8) ? SX(28) : SX(32);
      bool sel = (saveKeyboardRow == r && saveKeyboardCol == c);
      const char *lbl = KB_LABELS[r][c];
      bool isSpecial = (r == 3 && c >= 8);

      uint16_t bg = sel ? ACCENT : (isSpecial ? DARK : PANEL);
      uint16_t fg = sel ? BG : (isSpecial ? COLOR_WARN : INK);
      uint16_t border = sel ? INK : MID;

      uint64_t kk = hashMix(hashInit(), (uint64_t)bg | ((uint64_t)fg << 16) | ((uint64_t)border << 32));
      if (full || kk != prevKbKey[r][c]) {
        prevKbKey[r][c] = kk;
        Surface s(w, h);
        s.drawBox(bg, border);
        int tw = textWidth(lbl);
        s.drawText(max(2, (w - tw) / 2), TY(h), lbl, fg);
        s.blit(x, y);
      }
    }
    keepStreaming();
  }

  // 3. Bottom Action Row: [ SAVE SONG / SAVE NAME / SAVE ] and [ CANCEL ]
  const char *btn0 = (isInst || isMidiMsgPreset) ? "SAVE NAME" : ((isPlaylist || isSampleRec || isMidiMapPreset) ? "SAVE" : "SAVE SONG");
  for (int b = 0; b < 2; b++) {
    const char *btnTitle = (b == 0) ? btn0 : "CANCEL";
    int x = (b == 0) ? SX(6) : SX(164);
    int w = SX(150), h = SY(32);
    bool sel = (saveKeyboardRow == KB_BTN_ROW && saveKeyboardCol == b);
    uint16_t bg = sel ? (b == 0 ? COLOR_PLAY : COLOR_WARN) : PANEL;
    uint16_t fg = sel ? BG : (b == 0 ? COLOR_PLAY : LIGHT);
    uint16_t border = sel ? INK : (b == 0 ? COLOR_PLAY : MID);

    uint64_t bk = hashStr(hashInit(), btnTitle);
    bk = hashMix(bk, (uint64_t)bg | ((uint64_t)fg << 16) | ((uint64_t)border << 32));
    if (full || bk != prevKbBtnKey[b]) {
      prevKbBtnKey[b] = bk;
      Surface s(w, h);
      s.drawBox(bg, border);
      int tw = textWidth(btnTitle);
      s.drawText(max(4, (w - tw) / 2), TY(h), btnTitle, fg);
      s.blit(x, SY(198));
    }
  }
}

// Clear Track Recording & Quick Transport/Punch/Loop Overlay
// Row 0 (Audio): "Clear track recording?        [YES / SURE?]"
// Row 0 (MIDI):  "CLEAR:    [ALL / SURE?]   [NOTES / SURE?]   [CC/PB / SURE?]"
// Row 1:         "[RETURN TO ZERO]   [SEEK TO IN]   [SEEK TO OUT]"
// Row 2:         "[PUNCH ON/OFF]   [LOOP ON/OFF]   [SET IN]   [SET OUT]"
FLASHMEM static void drawClearTrackModal(bool full) {
  if (!isClearTrackModalOpen()) return;

  const bool isMidi = (clearTrackModalPage() == Page::Midi);
  const uint16_t pageAccent = isMidi ? COLOR_MIDI : ACCENT;
  const int curRow = constrain(clearTrackModalRow(), 0, 2);
  const int curCol = clearTrackModalCursor();
  const int confirmCol = clearTrackModalConfirmCol();
  const SongSettings &ps = songSettings();

  const int ovX = SX(6);
  const int baseY = SY(118);
  const int ovW = SX(308);
  const int rowH = SY(24);
  const int pillH = SY(16);
  const int pillY = max(1, (rowH - pillH) / 2);

  // Row 0: Undo/Redo Pass & Clear Track Recording
  {
    const int rowSel = (curRow == 0) ? curCol : -1;
    const int trkIdx = clearTrackModalTrack();
    const bool canUndo = !isMidi && storageCanUndoTapePass(trkIdx);
    const bool isRedo = !isMidi && storageIsTapePassRedo(trkIdx);
    uint64_t k0 = hashMix(hashInit(), (uint64_t)pageAccent | ((uint64_t)(rowSel + 2) << 16) |
                                      ((uint64_t)trkIdx << 24) |
                                      ((uint64_t)isMidi << 32) |
                                      ((uint64_t)canUndo << 33) |
                                      ((uint64_t)isRedo << 34));
    k0 = hashMix(k0, (uint64_t)(confirmCol + 2));
    if (full || k0 != prevClearTrackRowKey[0]) {
      prevClearTrackRowKey[0] = k0;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, (confirmCol >= 0) ? COLOR_REC_DIM : DARK);
      s.fillRect(0, 0, ovW, PX, pageAccent);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);

      if (isMidi) {
        s.drawText(SX(8), TY(rowH), "CLEAR:", INK);
        const char *const midiLabels[3] = {"ALL", "NOTES", "CC/PB"};
        const int pillW = SX(74);
        const int pillX[3] = {SX(72), SX(150), SX(228)};
        for (int i = 0; i < 3; i++) {
          const bool sel = (rowSel == i);
          const bool isConfirm = (confirmCol == i);
          const char *lbl = isConfirm ? "SURE?" : midiLabels[i];
          uint16_t pBg = sel ? (isConfirm ? COLOR_REC : COLOR_WARN)
                             : (isConfirm ? COLOR_REC_DIM : PANEL);
          uint16_t pFg = sel ? BG : (isConfirm ? COLOR_REC : INK);
          uint16_t pBd = sel ? INK : (isConfirm ? COLOR_REC : MID);
          s.drawPill(pillX[i], pillY, pillW, pillH, lbl, pFg, pBg, pBd);
        }
      } else {
        char trkLbl[16];
        snprintf(trkLbl, sizeof(trkLbl), "AUDIO A%d:", trkIdx + 1);
        s.drawText(SX(8), TY(rowH), trkLbl, INK);
        const bool selUndo = (rowSel == 0);
        const char *undoLbl = isRedo ? "REDO PASS" : "UNDO PASS";
        uint16_t uBg = selUndo ? (canUndo ? pageAccent : DARK) : (canUndo ? PANEL : BG);
        uint16_t uFg = selUndo ? (canUndo ? BG : DIM) : (canUndo ? INK : MID);
        uint16_t uBd = selUndo ? (canUndo ? INK : DIM) : (canUndo ? MID : DARK);
        s.drawPill(SX(84), pillY, SX(112), pillH, undoLbl, uFg, uBg, uBd);

        const bool selClr = (rowSel == 1);
        const bool isConfirm = (confirmCol == 1);
        const char *clrLbl = isConfirm ? "SURE?" : "CLEAR";
        uint16_t cBg = selClr ? (isConfirm ? COLOR_REC : COLOR_WARN)
                              : (isConfirm ? COLOR_REC_DIM : PANEL);
        uint16_t cFg = selClr ? BG : (isConfirm ? COLOR_REC : INK);
        uint16_t cBd = selClr ? INK : (isConfirm ? COLOR_REC : MID);
        s.drawPill(SX(202), pillY, SX(100), pillH, clrLbl, cFg, cBg, cBd);
      }
      s.blit(ovX, baseY);
    }
  }

  // Row 1: [RETURN TO ZERO]   [SEEK TO IN]   [SEEK TO OUT]
  {
    const int rowSel = (curRow == 1) ? curCol : -1;
    uint64_t k1 = hashMix(hashInit(), (uint64_t)pageAccent | ((uint64_t)(rowSel + 2) << 16));
    if (full || k1 != prevClearTrackRowKey[1]) {
      prevClearTrackRowKey[1] = k1;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, DARK);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);

      PROGMEM static const char *const SEEK_LABELS[3] = {"RETURN TO ZERO", "SEEK TO IN", "SEEK TO OUT"};
      PROGMEM static const int seekX[3] = {SX(6), SX(126), SX(214)};
      PROGMEM static const int seekW[3] = {SX(116), SX(84), SX(88)};
      for (int i = 0; i < 3; i++) {
        bool sel = (rowSel == i);
        uint16_t pBg = sel ? pageAccent : PANEL;
        uint16_t pFg = sel ? BG : INK;
        uint16_t pBd = sel ? INK : MID;
        s.drawPill(seekX[i], pillY, seekW[i], pillH, SEEK_LABELS[i], pFg, pBg, pBd);
      }
      s.blit(ovX, baseY + rowH);
    }
  }

  // Row 2: [PUNCH ON/OFF]   [LOOP ON/OFF]   [SET IN]   [SET OUT]
  {
    const int rowSel = (curRow == 2) ? curCol : -1;
    const bool punchOn = ps.punchEnabled;
    const bool loopOn = ps.loopEnabled;
    uint64_t k2 = hashMix(hashInit(), (uint64_t)pageAccent | ((uint64_t)(rowSel + 2) << 16) |
                                      ((uint64_t)punchOn << 24) | ((uint64_t)loopOn << 25));
    if (full || k2 != prevClearTrackRowKey[2]) {
      prevClearTrackRowKey[2] = k2;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, DARK);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);
      s.fillRect(0, rowH - PX, ovW, PX, pageAccent);

      const char *row2Labels[4] = {
        punchOn ? "PUNCH ON" : "PUNCH OFF",
        loopOn ? "LOOP ON" : "LOOP OFF",
        "SET IN",
        "SET OUT"
      };
      PROGMEM static const int row2X[4] = {SX(6), SX(90), SX(166), SX(234)};
      PROGMEM static const int row2W[4] = {SX(80), SX(72), SX(64), SX(68)};
      for (int i = 0; i < 4; i++) {
        bool sel = (rowSel == i);
        uint16_t pBg = sel ? pageAccent : PANEL;
        uint16_t pFg = sel ? BG : INK;
        uint16_t pBd = sel ? INK : MID;
        s.drawPill(row2X[i], pillY, row2W[i], pillH, row2Labels[i], pFg, pBg, pBd);
      }
      s.blit(ovX, baseY + 2 * rowH);
    }
  }
}

PROGMEM static const char CONFIRM_MODAL_OPT_LABELS[2][4] = {"YES", "NO"};

FLASHMEM static void drawOverwriteConfirmModal(bool full) {
  if (!isOverwriteConfirmModalOpen()) return;

  const int cur = constrain(overwriteConfirmModalCursor(), 0, 1);
  const int ovX = SX(12);
  const int ovW = SX(296);
  const int r0Y = SY(84);
  const int r0H = SY(22);
  const int r1Y = r0Y + r0H;
  const int r1H = SY(24);

  // Row 0: "EXISTS: <FILENAME>"
  {
    char line0[40];
    snprintf(line0, sizeof(line0), "EXISTS: %s", overwriteConfirmModalLabel());
    const int maxW = ovW - SX(18);
    while (textWidth(line0) > maxW && strlen(line0) > 10) {
      line0[strlen(line0) - 1] = '\0';
    }
    uint64_t k0 = hashStr(hashInit(), line0);
    if (full || k0 != prevOverwriteRowKey[0]) {
      prevOverwriteRowKey[0] = k0;
      Surface s(ovW, r0H);
      s.fillRect(0, 0, ovW, r0H, DARK);
      s.fillRect(0, 0, ovW, PX, COLOR_WARN);
      s.fillRect(0, 0, PX, r0H, COLOR_WARN);
      s.fillRect(ovW - PX, 0, PX, r0H, COLOR_WARN);
      s.fillRect(PX, r0H - 1, ovW - 2 * PX, 1, MID);
      s.drawText(SX(10), TY(r0H), line0, COLOR_WARN);
      s.blit(ovX, r0Y);
    }
  }

  // Row 1: "Overwrite?                 [YES]  [NO]"
  {
    uint64_t k1 = hashMix(hashInit(), (uint64_t)(cur + 1) | ((uint64_t)ACCENT << 16));
    if (full || k1 != prevOverwriteRowKey[1]) {
      prevOverwriteRowKey[1] = k1;
      Surface s(ovW, r1H);
      s.fillRect(0, 0, ovW, r1H, DARK);
      s.fillRect(0, 0, PX, r1H, COLOR_WARN);
      s.fillRect(ovW - PX, 0, PX, r1H, COLOR_WARN);
      s.fillRect(0, r1H - PX, ovW, PX, COLOR_WARN);
      s.drawText(SX(10), TY(r1H), "Overwrite?", INK);

      const int pillW = SX(42);
      const int pillH = SY(16);
      const int pillY = max(1, (r1H - pillH) / 2 - PX / 2);
      const int pillX[2] = {SX(196), SX(244)};

      for (int i = 0; i < 2; i++) {
        const bool sel = (cur == i);
        uint16_t pBg = sel ? (i == 0 ? COLOR_WARN : COLOR_PLAY) : PANEL;
        uint16_t pFg = sel ? BG : INK;
        uint16_t pBd = sel ? INK : MID;
        s.drawPill(pillX[i], pillY, pillW, pillH, CONFIRM_MODAL_OPT_LABELS[i], pFg, pBg, pBd);
      }
      s.blit(ovX, r1Y);
    }
  }
}

FLASHMEM void uiClearRegionStreaming(int y0, int h, uint16_t color) {
  if (h <= 0) return;
  keepStreaming();
  auto &t = board.tft();
  const int stepH = SY(24);
  for (int y = y0; y < y0 + h; y += stepH) {
    int bandH = min(stepH, (y0 + h) - y);
    t.fillRect(0, y, SCREEN_W, bandH, color);
    keepStreaming();
  }
}

FLASHMEM static inline void fillBgIfPos(int x, int y, int w, int h) {
  if (w > 0 && h > 0) {
    board.tft().fillRect(x, y, w, h, BG);
  }
}

FLASHMEM static void clearTransportBarGutters() {
  const int infoTopY = SY(26);
  const int infoBotY = infoTopY + SY(16);
  const int btnY = SY(43);
  const int btnH = SY(26);
  const int divY = SY(71);
  fillBgIfPos(0, SY(24), SCREEN_W, infoTopY - SY(24));
  fillBgIfPos(0, infoBotY, SCREEN_W, btnY - infoBotY);

  int btnX[TR_CELL_COUNT];
  int btnW[TR_CELL_COUNT];
  getTransportBtnLayout(btnX, btnW);
  int curX = 0;
  for (int c = 0; c < TR_CELL_COUNT; c++) {
    fillBgIfPos(curX, btnY, btnX[c] - curX, btnH);
    curX = btnX[c] + btnW[c];
  }
  fillBgIfPos(curX, btnY, SCREEN_W - curX, btnH);
  fillBgIfPos(0, btnY + btnH, SCREEN_W, divY - (btnY + btnH));
  keepStreaming();
}

FLASHMEM static void clearCenteredTableGutters(int firstY, int rowH, int rowPitch, int numRows,
                                               int hdrY = -1, int hdrH = 0) {
  const int leftW = SX(6);
  const int boxW = SX(308);
  const int rightX = leftW + boxW;
  fillBgIfPos(0, SY(24), leftW, SCREEN_H - SY(24));
  fillBgIfPos(rightX, SY(24), SCREEN_W - rightX, SCREEN_H - SY(24));
  if (hdrH > 0 && hdrY >= SY(24)) {
    fillBgIfPos(leftW, SY(24), boxW, hdrY - SY(24));
    fillBgIfPos(leftW, hdrY + hdrH, boxW, firstY - (hdrY + hdrH));
  } else {
    fillBgIfPos(leftW, SY(24), boxW, firstY - SY(24));
  }
  for (int r = 0; r + 1 < numRows; r++) {
    fillBgIfPos(leftW, firstY + r * rowPitch + rowH, boxW, rowPitch - rowH);
  }
  const int endY = (numRows > 0) ? (firstY + (numRows - 1) * rowPitch + rowH) : firstY;
  fillBgIfPos(leftW, endY, boxW, SCREEN_H - endY);
  keepStreaming();
}

FLASHMEM static void clearPageBodyGutters(Page pg) {
  keepStreaming();
  switch (pg) {
    case Page::Audio:
    case Page::Midi: {
      clearTransportBarGutters();
      const int firstY = SY(74);
      const int rowH = SY(39);
      const int pitch = SY(41);
      const int bandEnd = firstY + (VISIBLE_TRACK_ROWS - 1) * pitch + rowH;
      const int bandH = bandEnd - firstY;
      fillBgIfPos(0, SY(71) + 1, SCREEN_W, firstY - (SY(71) + 1));

      fillBgIfPos(0, firstY, SX(2), bandH);
      fillBgIfPos(SX(2) + SX(28), firstY, SX(32) - (SX(2) + SX(28)), bandH);
      fillBgIfPos(SX(32) + SX(32), firstY, SX(66) - (SX(32) + SX(32)), bandH);
      fillBgIfPos(SX(66) + SX(184), firstY, SX(252) - (SX(66) + SX(184)), bandH);
      if (pg == Page::Midi || audioParamMode() != AUD_PMODE_COMP) {
        fillBgIfPos(SX(252) + SX(32), firstY, SX(286) - (SX(252) + SX(32)), bandH);
      }
      const int rightEdge = SX(286) + SX(32);
      fillBgIfPos(rightEdge, firstY, SCREEN_W - rightEdge, bandH);

      for (int vis = 0; vis < VISIBLE_TRACK_ROWS; vis++) {
        const int ry = firstY + vis * pitch;
        if (pg == Page::Audio) {
          fillBgIfPos(SX(32), ry + SY(19), SX(32), rowH - 2 * SY(19));
        }
        if (vis + 1 < VISIBLE_TRACK_ROWS) {
          fillBgIfPos(0, ry + rowH, SCREEN_W, pitch - rowH);
        }
      }
      fillBgIfPos(0, bandEnd, SCREEN_W, SCREEN_H - bandEnd);
      keepStreaming();
      break;
    }

    case Page::Master: {
      clearTransportBarGutters();
      const int trkW = SX(38), trkH = SY(122), trkPitch = SX(40);
      const int trkX0 = (SCREEN_W - ((TRACK_ROWS - 1) * trkPitch + trkW)) / 2;
      const int trkY = SY(74);
      fillBgIfPos(0, SY(71) + 1, SCREEN_W, trkY - (SY(71) + 1));
      fillBgIfPos(0, trkY, trkX0, trkH);
      for (int t = 0; t + 1 < TRACK_ROWS; t++) {
        fillBgIfPos(trkX0 + t * trkPitch + trkW, trkY, trkPitch - trkW, trkH);
      }
      const int trkEndX = trkX0 + (TRACK_ROWS - 1) * trkPitch + trkW;
      fillBgIfPos(trkEndX, trkY, SCREEN_W - trkEndX, trkH);

      const int fxW = SX(43), fxH = SY(37), fxPitch = SX(45);
      const int fxX0 = (SCREEN_W - ((MASTER_FX_ROW_COLS - 1) * fxPitch + fxW)) / 2;
      const int fxY = SY(201);
      fillBgIfPos(0, trkY + trkH, SCREEN_W, fxY - (trkY + trkH));
      fillBgIfPos(0, fxY, fxX0, fxH);
      for (int c = 0; c + 1 < MASTER_FX_ROW_COLS; c++) {
        fillBgIfPos(fxX0 + c * fxPitch + fxW, fxY, fxPitch - fxW, fxH);
      }
      const int fxEndX = fxX0 + (MASTER_FX_ROW_COLS - 1) * fxPitch + fxW;
      fillBgIfPos(fxEndX, fxY, SCREEN_W - fxEndX, fxH);
      fillBgIfPos(0, fxY + fxH, SCREEN_W, SCREEN_H - (fxY + fxH));
      keepStreaming();
      break;
    }

    case Page::Instruments:
      clearCenteredTableGutters(SY(28), SY(24), SY(26), INST_LIST_VISIBLE_ROWS);
      break;

    case Page::SongSettings:
      clearCenteredTableGutters(SY(28), SY(24), SY(26), 7);
      break;

    case Page::SystemSettings:
      clearCenteredTableGutters(SY(28), SY(24), SY(26),
                                board.supportsUsbChargeControl() ? SSET_COUNT : (SSET_COUNT - 1));
      break;

    case Page::InstrumentType:
      clearCenteredTableGutters(SY(40), SY(22), SY(24), INST_TYPE_ROW_COUNT, SY(26), SY(12));
      break;

    case Page::Main: {
      const int leftX = SX(6);
      const int rightX = max(SX(6) + SX(308), SX(310) + SX(4));
      const int spanW = rightX - leftX;
      const int sessY = SY(26), sessH = SY(24);
      const int secY = SY(55), secH = SY(12);
      const int listY = SY(70), rowH = SY(21), rowPitch = SY(23);
      const int listH = (MAIN_LIST_VISIBLE_ROWS - 1) * rowPitch + rowH;
      const int listEndY = listY + listH;

      fillBgIfPos(0, SY(24), leftX, SCREEN_H - SY(24));
      fillBgIfPos(rightX, SY(24), SCREEN_W - rightX, SCREEN_H - SY(24));
      fillBgIfPos(leftX, SY(24), spanW, sessY - SY(24));
      fillBgIfPos(leftX + SX(246), sessY, SX(256) - (leftX + SX(246)), sessH);
      fillBgIfPos(SX(256) + SX(58), sessY, rightX - (SX(256) + SX(58)), sessH);
      fillBgIfPos(leftX, sessY + sessH, spanW, secY - (sessY + sessH));
      fillBgIfPos(leftX + SX(308), secY, rightX - (leftX + SX(308)), secH);
      fillBgIfPos(leftX, secY + secH, spanW, listY - (secY + secH));
      fillBgIfPos(leftX + SX(302), listY, SX(310) - (leftX + SX(302)), listH);
      for (int r = 0; r + 1 < MAIN_LIST_VISIBLE_ROWS; r++) {
        fillBgIfPos(leftX, listY + r * rowPitch + rowH, SX(302), rowPitch - rowH);
      }
      fillBgIfPos(leftX, listEndY, spanW, SCREEN_H - listEndY);
      keepStreaming();
      break;
    }

    case Page::InstrumentEdit: {
      const int leftX = SX(6), boxW = SX(308), rightX = leftX + boxW;
      const int row0Y = SY(26), row0H = SY(24);
      fillBgIfPos(0, SY(24), leftX, SCREEN_H - SY(24));
      fillBgIfPos(rightX, SY(24), SCREEN_W - rightX, SCREEN_H - SY(24));
      fillBgIfPos(leftX, SY(24), boxW, row0Y - SY(24));
      fillBgIfPos(leftX + SX(152), row0Y, SX(162) - (leftX + SX(152)), row0H);
      fillBgIfPos(SX(162) + SX(58), row0Y, SX(224) - (SX(162) + SX(58)), row0H);
      fillBgIfPos(leftX, row0Y + row0H, boxW, INST_EDIT_VIEWPORT_TOP_Y - (row0Y + row0H));
      fillBgIfPos(leftX, INST_EDIT_VIEWPORT_BOTTOM_Y, boxW, SCREEN_H - INST_EDIT_VIEWPORT_BOTTOM_Y);
      keepStreaming();
      break;
    }

    default:
      uiClearRegionStreaming(SY(24), SCREEN_H - SY(24), BG);
      break;
  }
}

FLASHMEM void uiRefresh() {
  static uint32_t lastRefreshMs = 0;
  sysPlaylistPlayService();
  uint32_t now = millis();
  if (lastActivityMs == 0) {
    lastActivityMs = now;
  }
  if (!screenBlanked && (uint32_t)(now - lastActivityMs) >= SCREEN_BLANK_TIMEOUT_MS) {
    screenBlanked = true;
    board.setBacklight(0);
    board.tft().fillScreen(BG);
    return;
  }
  if (screenBlanked) {
    return;
  }

  trackEditTick();
  clearTrackModalTick();

  Page pg = currentPage();
  static bool lastKeyboardOpen = false;
  static bool lastOverwriteConfirmOpen = false;
  static bool lastTeModalOpen = false;
  static bool lastClearModalOpen = false;
  static bool lastMidiMsgOpen = false;
  static bool lastNoteEdOpen = false;
  static bool lastSmpBrowserOpen = false;
  static uint8_t lastSf2BrowserState = 0;
  static uint8_t lastSmpKeyModalState = 0;
  static bool lastInstBrowserOpen = false;
  static bool lastInstSaveToOpen = false;
  static bool lastInstMidiMapOpen = false;
  static uint8_t lastSysPresetsState = 0;
  static bool lastUsbSavePromptOpen = false;
  static uint8_t lastSysPlaylistState = 0;
  static uint8_t lastSysMidiMapState = 0;
  static bool lastTypePresetOpen = false;
  static bool lastMidiBrowserOpen = false;
  static bool lastMidiGenOpen = false;
  static bool lastBounceModalOpen = false;
  static bool lastPerfOverlayOpen = false;
  static bool lastHelpOpen = false;
  static uint8_t lastSongSubState = 0;
  bool kbOpen = isSaveKeyboardOpen() &&
                (pg == Page::Main || pg == Page::Instruments || pg == Page::InstrumentEdit ||
                 pg == Page::SystemSettings || pg == Page::SongSettings);
  bool overwriteConfirmOpen = isOverwriteConfirmModalOpen();
  bool teModalOpen = trackEditIsModalOpen() && (pg == Page::Audio || pg == Page::Midi);
  bool clearModalOpen = isClearTrackModalOpen() && (pg == Page::Audio || pg == Page::Midi);
  bool midiMsgOpen = isMidiMsgModalOpen() && !kbOpen && (pg == Page::Midi || pg == Page::SongSettings);
  bool noteEdOpen = isMidiNoteEditorOpen() && (pg == Page::Midi);
  bool smpBrowserOpen = isSamplerBrowserOpen() && (pg == Page::InstrumentEdit);
  uint8_t sf2BrowserSt = (pg == Page::InstrumentEdit) ? (uint8_t)sf2BrowserMode() : 0;
  uint8_t smpKeyModalSt = (pg == Page::InstrumentEdit) ? samplerKeyModalState() : 0;
  bool instBrowserOpen = isInstBrowserOpen() &&
                         (pg == Page::Instruments || pg == Page::InstrumentEdit);
  bool instSaveToOpen = isInstSaveToModalOpen() && (pg == Page::InstrumentEdit);
  bool instMidiMapOpen = isInstMidiMapOpen() && (pg == Page::InstrumentEdit);
  uint8_t sysPresetsState = (pg == Page::SystemSettings || pg == Page::SongSettings)
                                ? sysPresetsModalState()
                                : 0;
  bool sysPresetSmpDelOpen = (sysPresetsState & 2u) != 0;
  bool usbSavePromptOpen = isUsbSavePromptModalOpen() && (pg == Page::SystemSettings);
  uint8_t sysPlaylistState = (pg == Page::SystemSettings) ? sysPlaylistsModalState() : 0;
  bool sysPlaylistConfirmOpen = isSysPlaylistsConfirmOpen() && (pg == Page::SystemSettings);
  uint8_t sysMidiMapState = (pg == Page::SystemSettings) ? sysMidiMapModalState() : 0;
  bool typePresetOpen = isTypePresetModalOpen() && (pg == Page::InstrumentType);
  bool midiBrowserOpen = isMidiClipBrowserOpen() && (pg == Page::Midi || pg == Page::Audio);
  bool midiGenOpen = isMidiGenModalOpen() && (pg == Page::Midi);
  bool bounceModalOpen = isBounceSamplerModalOpen() && (pg == Page::Audio || pg == Page::Midi);
  bool perfOverlayOpen = isMidiPerfOverlayOpen();
  bool helpOpen = isHelpOverlayOpen();
  uint8_t songSubSt = (pg == Page::SongSettings)
                          ? (uint8_t)((isSongTunerOpen() ? 1u : 0u) |
                                      (isSongInputFxOpen() ? 2u : 0u) |
                                      (isSongExportSpeedModalOpen() ? 4u : 0u) |
                                      (isSongMidiMsgSenderListOpen() ? 8u : 0u))
                          : 0u;
  bool pageOrScreenChanged = (lastDrawnGen != uiGeneration) || (lastDrawnPage != pg);
  bool modalChanged = (!pageOrScreenChanged) &&
                      ((kbOpen != lastKeyboardOpen) ||
                       (overwriteConfirmOpen != lastOverwriteConfirmOpen) ||
                       (teModalOpen != lastTeModalOpen) ||
                       (clearModalOpen != lastClearModalOpen) ||
                       (midiMsgOpen != lastMidiMsgOpen) ||
                       (noteEdOpen != lastNoteEdOpen) || (smpBrowserOpen != lastSmpBrowserOpen) ||
                       (sf2BrowserSt != lastSf2BrowserState) ||
                       (smpKeyModalSt != lastSmpKeyModalState) ||
                       (instBrowserOpen != lastInstBrowserOpen) || (instSaveToOpen != lastInstSaveToOpen) ||
                       (instMidiMapOpen != lastInstMidiMapOpen) ||
                       (sysPresetsState != lastSysPresetsState) ||
                       (usbSavePromptOpen != lastUsbSavePromptOpen) || (sysPlaylistState != lastSysPlaylistState) ||
                       (sysMidiMapState != lastSysMidiMapState) ||
                       (typePresetOpen != lastTypePresetOpen) || (midiBrowserOpen != lastMidiBrowserOpen) ||
                       (midiGenOpen != lastMidiGenOpen) ||
                       (bounceModalOpen != lastBounceModalOpen) ||
                       (perfOverlayOpen != lastPerfOverlayOpen) ||
                       (helpOpen != lastHelpOpen) ||
                       (songSubSt != lastSongSubState));

  if (!pageOrScreenChanged && !modalChanged && !uiImmediate && (now - lastRefreshMs < 33)) return;
  lastRefreshMs = now;
  uiCurFrameImmediate = pageOrScreenChanged || modalChanged || uiImmediate;
  uiImmediate = false;
  if (!uiCurFrameImmediate) {
    uiFramePhase++;
  }

  const bool prevFullScreenPlaylist = (lastSysPlaylistState == 4) && !lastHelpOpen;
  const bool curFullScreenPlaylist  = (sysPlaylistState == 4) && !helpOpen;
  const bool playlistPlayChanged = (curFullScreenPlaylist != prevFullScreenPlaylist);
  bool headerDrawnFull = false;
  if (pageOrScreenChanged) {
    keepStreaming(true);
    lastDrawnGen = uiGeneration;
    lastDrawnPage = pg;
    lastKeyboardOpen = kbOpen;
    lastOverwriteConfirmOpen = overwriteConfirmOpen;
    lastTeModalOpen = teModalOpen;
    lastClearModalOpen = clearModalOpen;
    lastMidiMsgOpen = midiMsgOpen;
    lastNoteEdOpen = noteEdOpen;
    lastSmpBrowserOpen = smpBrowserOpen;
    lastSf2BrowserState = sf2BrowserSt;
    lastSmpKeyModalState = smpKeyModalSt;
    lastInstBrowserOpen = instBrowserOpen;
    lastInstSaveToOpen = instSaveToOpen;
    lastInstMidiMapOpen = instMidiMapOpen;
    lastSysPresetsState = sysPresetsState;
    lastUsbSavePromptOpen = usbSavePromptOpen;
    lastSysPlaylistState = sysPlaylistState;
    lastSysMidiMapState = sysMidiMapState;
    lastTypePresetOpen = typePresetOpen;
    lastMidiBrowserOpen = midiBrowserOpen;
    lastMidiGenOpen = midiGenOpen;
    lastBounceModalOpen = bounceModalOpen;
    lastPerfOverlayOpen = perfOverlayOpen;
    lastHelpOpen = helpOpen;
    lastSongSubState = songSubSt;
    invalidateUiCache();
    if (!curFullScreenPlaylist) {
      drawHeaderBar(true);
      headerDrawnFull = true;
      const bool hasModalOrSubview =
          helpOpen || overwriteConfirmOpen || kbOpen || teModalOpen || clearModalOpen || midiMsgOpen || noteEdOpen || smpBrowserOpen ||
          (sf2BrowserSt != 0) || (smpKeyModalSt != 0) || instBrowserOpen || instSaveToOpen ||
          instMidiMapOpen || (sysPresetsState != 0) || usbSavePromptOpen ||
          (sysPlaylistState != 0) || sysPlaylistConfirmOpen || (sysMidiMapState != 0) || typePresetOpen ||
          midiBrowserOpen || midiGenOpen || bounceModalOpen || perfOverlayOpen || (songSubSt != 0);
      if (hasModalOrSubview) {
        uiClearRegionStreaming(SY(24), SCREEN_H - SY(24), BG);
      } else {
        clearPageBodyGutters(pg);
      }
    } else {
      uiClearRegionStreaming(0, SCREEN_H, BG);
    }
  } else if (modalChanged) {
    keepStreaming(true);
    lastKeyboardOpen = kbOpen;
    lastOverwriteConfirmOpen = overwriteConfirmOpen;
    lastTeModalOpen = teModalOpen;
    lastClearModalOpen = clearModalOpen;
    lastMidiMsgOpen = midiMsgOpen;
    lastNoteEdOpen = noteEdOpen;
    lastSmpBrowserOpen = smpBrowserOpen;
    lastSf2BrowserState = sf2BrowserSt;
    lastSmpKeyModalState = smpKeyModalSt;
    lastInstBrowserOpen = instBrowserOpen;
    lastInstSaveToOpen = instSaveToOpen;
    lastInstMidiMapOpen = instMidiMapOpen;
    lastSysPresetsState = sysPresetsState;
    lastUsbSavePromptOpen = usbSavePromptOpen;
    lastSysPlaylistState = sysPlaylistState;
    lastSysMidiMapState = sysMidiMapState;
    lastTypePresetOpen = typePresetOpen;
    lastMidiBrowserOpen = midiBrowserOpen;
    lastMidiGenOpen = midiGenOpen;
    lastBounceModalOpen = bounceModalOpen;
    lastPerfOverlayOpen = perfOverlayOpen;
    lastHelpOpen = helpOpen;
    lastSongSubState = songSubSt;
    invalidateUiCache();
    if (playlistPlayChanged) {
      if (!curFullScreenPlaylist) {
        drawHeaderBar(true);
        headerDrawnFull = true;
        uiClearRegionStreaming(SY(24), SCREEN_H - SY(24), BG);
      } else {
        uiClearRegionStreaming(0, SCREEN_H, BG);
      }
    } else {
      uiClearRegionStreaming(SY(24), SCREEN_H - SY(24), BG);
    }
  }

  if (!curFullScreenPlaylist && !headerDrawnFull) {
    drawHeaderBar(false);
  }
  keepStreaming();

  const PageOps &ops = pageOpsFor(pg);
  if (helpOpen) {
    drawHelpOverlay(pageOrScreenChanged || modalChanged);
  } else if (overwriteConfirmOpen) {
    if (pageOrScreenChanged || modalChanged) {
      if (ops.drawPage) {
        ops.drawPage(true);
      }
      if (instSaveToOpen) {
        drawInstSaveToModal(true);
      }
    }
    drawOverwriteConfirmModal(pageOrScreenChanged || modalChanged);
  } else if (smpKeyModalSt != 0) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawSamplerKeyModal(pageOrScreenChanged || modalChanged);
  } else if (instSaveToOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawInstSaveToModal(pageOrScreenChanged || modalChanged);
  } else if (sysPresetSmpDelOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawSysPresetSamplerDelModal(pageOrScreenChanged || modalChanged);
  } else if (sysPlaylistConfirmOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawSysPlaylistsConfirmModal(pageOrScreenChanged || modalChanged);
  } else if (usbSavePromptOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawUsbSavePromptModal(pageOrScreenChanged || modalChanged);
  } else if (clearModalOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawClearTrackModal(pageOrScreenChanged || modalChanged);
  } else if (midiGenOpen) {
    drawMidiGenModal(pageOrScreenChanged || modalChanged);
  } else if (bounceModalOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawBounceSamplerModal(pageOrScreenChanged || modalChanged);
  } else if (midiBrowserOpen) {
    drawMidiClipBrowserModal(pageOrScreenChanged || modalChanged);
  } else if (teModalOpen) {
    if ((pageOrScreenChanged || modalChanged) && ops.drawPage) {
      ops.drawPage(true);
    }
    drawTrackEditOverlay(pageOrScreenChanged || modalChanged);
  } else if (midiMsgOpen) {
    drawMidiMsgModal(pageOrScreenChanged || modalChanged);
  } else if (noteEdOpen) {
    drawMidiNoteEditorOverlay(pageOrScreenChanged || modalChanged);
  } else if (perfOverlayOpen) {
    drawMidiPerfOverlay(pageOrScreenChanged || modalChanged);
  } else if (ops.drawPage) {
    ops.drawPage(pageOrScreenChanged || modalChanged);
  }

  // Guarantee at least 10 ms of foreground loop() time (key scanning, MIDI service, SD streaming)
  // after slow or ISR-preempted redraws so back-to-back 33 ms frames never starve input or thrash I-cache.
  uint32_t endMs = millis();
  if ((uint32_t)(endMs - lastRefreshMs) > 23u) {
    lastRefreshMs = endMs - 23u;
  }
}

FLASHMEM void Surface::drawDottedVLine(int x, int y, int rh, uint16_t c) {
  const int dotH = max(1, SY(2));
  const int step = dotH * 2;
  for (int dy = 0; dy < rh; dy += step) {
    fillRect(x, y + dy, 1, min(dotH, rh - dy), c);
  }
}

FLASHMEM void Surface::drawDashedVLine(int x, int y, int rh, uint16_t fg, uint16_t gapBg) {
  const int dashH = max(2, SY(4));
  const int gapH  = max(2, SY(3));
  const int step  = dashH + gapH;
  for (int dy = 0; dy < rh; dy += step) {
    const int onH = min(dashH, rh - dy);
    fillRect(x, y + dy, 1, onH, fg);
    const int rem = rh - (dy + onH);
    if (rem > 0) {
      fillRect(x, y + dy + onH, 1, min(gapH, rem), gapBg);
    }
  }
}

FLASHMEM void Surface::drawCircle(int cx, int cy, int r, uint16_t c) {
  int r2Max = r * r + r / 2;
  for (int dy = -r; dy <= r; dy++) {
    for (int dx = -r; dx <= r; dx++) {
      if (dx * dx + dy * dy <= r2Max) {
        drawPixel(cx + dx, cy + dy, c);
      }
    }
  }
}

FLASHMEM void Surface::drawBox(uint16_t fill, uint16_t border) {
  if (border != BG && border != fill) {
    fillRect(0, 0, w, PX, border);
    fillRect(0, h - PX, w, PX, border);
    fillRect(0, PX, PX, h - 2 * PX, border);
    fillRect(w - PX, PX, PX, h - 2 * PX, border);
    fillRect(PX, PX, w - 2 * PX, h - 2 * PX, fill);
  } else {
    fillRect(0, 0, w, h, fill);
  }
}

FLASHMEM void Surface::drawText(int x, int y, const char *text, uint16_t ink, int bgColor) {
  constexpr int RENDER_ROWS = (FONT_SCALE == 1) ? FONT_ROWS : 6;
  constexpr int RENDER_H    = RENDER_ROWS * FONT_SCALE;
  if (bgColor >= 0) {
    int tw = textWidth(text);
    fillRect(x - 1, y - 1, tw + 2, RENDER_H + 2, (uint16_t)bgColor);
  }
  int curX = x;
  for (const char *p = text; *p; p++) {
    const Glyph *g = glyphFor(*p);
    if (!g) continue;
    const int gw = glyphWidth(*g);
    const int gwPx = gw * FONT_SCALE;
    const bool hasDesc = (RENDER_ROWS > FONT_ROWS) && (g->rows[FONT_ROWS] != 0);
    const int glyphRows = hasDesc ? RENDER_ROWS : FONT_ROWS;
    const int glyphH    = glyphRows * FONT_SCALE;
    if (curX >= 0 && curX + gwPx <= w && y >= 0 && y + glyphH <= h) {
      for (int r = 0; r < glyphRows; r++) {
        uint32_t bits = (uint32_t)g->rows[r];
        if (!bits) continue;
        if constexpr (FONT_SCALE == 1) {
          uint16_t *rowPtr = px + (y + r) * w + curX;
          while (bits) {
            int c = __builtin_ctz(bits);
            rowPtr[c] = ink;
            bits &= bits - 1u;
          }
        } else {
          uint16_t *row0 = px + (y + r * 2) * w + curX;
          uint16_t *row1 = row0 + w;
          while (bits) {
            int c2 = __builtin_ctz(bits) << 1;
            row0[c2]     = ink;
            row0[c2 + 1] = ink;
            row1[c2]     = ink;
            row1[c2 + 1] = ink;
            bits &= bits - 1u;
          }
        }
      }
    } else if (curX < w && curX + gwPx > 0 && y < h && y + glyphH > 0) {
      for (int r = 0; r < glyphRows; r++) {
        uint32_t bits = (uint32_t)g->rows[r];
        while (bits) {
          int c = __builtin_ctz(bits);
          fillRect(curX + c * FONT_SCALE, y + r * FONT_SCALE, FONT_SCALE, FONT_SCALE, ink);
          bits &= bits - 1u;
        }
      }
    }
    curX += gwPx + FONT_GAP;
  }
}

FLASHMEM void Surface::drawPill(int x, int y, int pw, int ph, const char *label,
                       uint16_t fg, uint16_t bg, uint16_t border) {
  fillRect(x, y, pw, ph, border);
  fillRect(x + 1, y + 1, pw - 2, ph - 2, bg);
  int tw = textWidth(label);
  drawText(x + max(1, (pw - tw) / 2), y + TY(ph), label, fg);
}

FLASHMEM void Surface::fillRect(int x, int y, int rw, int rh, uint16_t c) {
  int x0 = max(0, x), y0 = max(0, y);
  int x1 = min(w, x + rw), y1 = min(h, y + rh);
  for (int py = y0; py < y1; py++) {
    uint16_t *row = px + py * w;
    for (int cx = x0; cx < x1; cx++) row[cx] = c;
  }
}

FLASHMEM void Surface::blit(int screenX, int screenY) {
  board.tft().writeRect(screenX, screenY, w, h, px);
}

FLASHMEM static int timelineSearchCol(int64_t fSearch, int64_t curFrame, int playCol, int innerW, uint32_t winFrames) {
  int col = playCol + (int)(((fSearch - curFrame) * innerW) / (int64_t)winFrames);
  while (col < innerW && (curFrame + ((int64_t)(col + 1 - playCol) * (int64_t)winFrames) / innerW) <= fSearch) col++;
  while (col >= 0 && (curFrame + ((int64_t)(col - playCol) * (int64_t)winFrames) / innerW) > fSearch) col--;
  return col;
}

FLASHMEM void drawTimelineTicksInWindow(Surface &s, int innerX, int innerY, int innerW, int innerH,
                                        int64_t curFrame, int playCol, uint32_t winFrames,
                                        float curBpm, uint8_t zoom) {
  if (innerW <= 0 || winFrames == 0) return;
  int64_t winStartF = curFrame - ((int64_t)playCol * (int64_t)winFrames) / innerW;
  int64_t winEndF   = curFrame + ((int64_t)(innerW - playCol) * (int64_t)winFrames) / innerW;
  if (winEndF <= 0 || winStartF > (int64_t)looper::MAX_REC_FRAMES) return;

  int64_t cfStart = max((int64_t)0, winStartF);
  int64_t cfEnd   = min((int64_t)looper::MAX_REC_FRAMES, winEndF);

  const uint32_t barTicks = looper::songTimeSigBarTicks();
  const uint32_t pulseTicks = (uint32_t)looper::songTimeSigPulseEighths() * (looper::MIDI_PPQN / 2u);
  const uint32_t pulsesPerBar = looper::songTimeSigPulsesPerBar();

  uint32_t smallTimeFrames = looper::SAMPLE_RATE_HZ;
  uint32_t largeTimeMult   = 5;
  uint32_t smallBeatTicks  = pulseTicks;
  uint32_t largeBeatMult   = pulsesPerBar;

  switch (zoom) {
    case looper::ZOOM_1_BEAT:
      smallTimeFrames = looper::SAMPLE_RATE_HZ / 100; // 10 ms (441 frames)
      largeTimeMult   = 5;                            // 50 ms
      smallBeatTicks  = looper::MIDI_PPQN / 8;        // 1/32nd note
      largeBeatMult   = 4;                            // 1/8th note
      break;
    case looper::ZOOM_4_BARS:
      smallTimeFrames = looper::SAMPLE_RATE_HZ / 10;
      largeTimeMult   = 10;
      smallBeatTicks  = pulseTicks;
      largeBeatMult   = pulsesPerBar;
      break;
    case looper::ZOOM_16_BARS:
      smallTimeFrames = looper::SAMPLE_RATE_HZ;
      largeTimeMult   = 5;
      smallBeatTicks  = pulseTicks;
      largeBeatMult   = pulsesPerBar;
      break;
    case looper::ZOOM_32_BARS:
      smallTimeFrames = 5 * looper::SAMPLE_RATE_HZ;
      largeTimeMult   = 2;
      smallBeatTicks  = barTicks;
      largeBeatMult   = 4;
      break;
    case looper::ZOOM_FULL:
    default:
      smallTimeFrames = 30 * looper::SAMPLE_RATE_HZ;
      largeTimeMult   = 2;
      smallBeatTicks  = 16u * barTicks;
      largeBeatMult   = 2;
      break;
  }

  uint32_t uMin = (uint32_t)(cfStart / smallTimeFrames);
  uint32_t uMax = (uint32_t)((cfEnd + smallTimeFrames - 1) / smallTimeFrames);
  int lastTimeCol = -1;
  bool lastTimeLarge = false;
  for (uint32_t u = uMin; u <= uMax; u++) {
    int64_t fTick = (int64_t)u * smallTimeFrames;
    if (fTick > (int64_t)looper::MAX_REC_FRAMES) break;
    int col = timelineSearchCol(u == 0 ? 0 : (fTick - 1), curFrame, playCol, innerW, winFrames);
    if (col < 0 || col >= innerW) continue;
    bool isLarge = ((u % largeTimeMult) == 0);
    if (col == lastTimeCol && (lastTimeLarge || !isLarge)) continue;
    lastTimeCol = col;
    lastTimeLarge = isLarge;
    int tickH = isLarge ? SY(6) : SY(3);
    s.fillRect(innerX + col, innerY, 1, tickH, COLOR_TICK_TIME);
  }

  uint32_t tMin = looper::framesToMidiTicks((uint32_t)cfStart, curBpm);
  uint32_t tMax = looper::framesToMidiTicks((uint32_t)cfEnd, curBpm);
  uint32_t bMin = tMin / smallBeatTicks;
  uint32_t bMax = (tMax + smallBeatTicks - 1) / smallBeatTicks;
  int lastBeatCol = -1;
  bool lastBeatLarge = false;
  for (uint32_t b = bMin; b <= bMax; b++) {
    uint32_t tk = b * smallBeatTicks;
    int64_t fTick = (int64_t)looper::midiTicksToFrames(tk, curBpm);
    if (fTick > (int64_t)looper::MAX_REC_FRAMES) break;
    int col = timelineSearchCol(b == 0 ? 0 : max((int64_t)0, fTick - 1), curFrame, playCol, innerW, winFrames);
    if (col < 0 || col >= innerW) continue;
    bool isLarge = ((b % largeBeatMult) == 0);
    if (col == lastBeatCol && (lastBeatLarge || !isLarge)) continue;
    lastBeatCol = col;
    lastBeatLarge = isLarge;
    int tickH = isLarge ? SY(6) : SY(3);
    s.fillRect(innerX + col, innerY + innerH - tickH, 1, tickH, COLOR_TICK_BEAT);
  }
}
