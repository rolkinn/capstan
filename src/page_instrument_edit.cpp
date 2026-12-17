// page_instrument_edit.cpp — Synthesizer & Sampler Parameter Editor Page UI & Input
// Unified scrollable editor per instrument:
//   1. Specific Instrument Controls first (2-Op FM, Phase Dist, Sampler 4-Octave Keyboard, or Noise Drone)
//   2. General Instrument Controls below as the cursor scrolls down (AMP, FLT, FX)
#include "page_instrument_edit.h"
#include "inst_fm2op.h"
#include "inst_sampler.h"
#include "inst_sf2.h"
#include "midi_map.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>

using namespace m8;
using namespace looper;

static constexpr int FM_MAX_COLS = 7;
static constexpr int INST_EDIT_CACHE_SLOTS = 1 + INST_EDIT_MAX_VIS_BODY_ROWS; // 0 = Header, 1..5 = visible viewport slots
static uint64_t prevFmCellKey[INST_EDIT_CACHE_SLOTS][FM_MAX_COLS] = {};
static uint64_t prevSectionTitleKey[INST_EDIT_MAX_VIS_BODY_ROWS] = {};
static bool prevSamplerKbValid = false;
static int prevSamplerKbInst = -1;
static int prevSamplerKbScrollW = -1;
static bool prevSamplerKbRowSel = false;
static int prevSamplerKbSelKey = -1;
static uint64_t prevSamplerKbHasMask = 0;
static uint64_t prevSamplerKbPlayMask = 0;
static int8_t prevSamplerKbPadKey[SAMPLER_NUM_6PAD_BTNS] = {
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};
static uint64_t prevBrowserBannerKey = 0;
static uint64_t prevBrowserRowKey[SAMPLER_BROWSER_VISIBLE_ROWS] = {};
static uint64_t prevSf2BrowserBannerKey = 0;
static uint64_t prevSf2BrowserRowKey[SF2_BROWSER_VISIBLE_ROWS] = {};
static uint64_t prevInstBrowserBannerKey = 0;
static uint64_t prevInstBrowserRowKey[INST_BROWSER_VISIBLE_ROWS] = {};
static uint64_t prevSaveToBannerKey = 0;
static uint64_t prevSaveToRowKey[2] = {};
static uint64_t prevSmpKeyRowKey[7] = {};
static uint64_t prevSmpKeyRecKey = 0;
static bool smpKeyModalActive = false;
static bool smpKeyRecModeActive = false;
static bool smpKeyClearModeActive = false;
static bool smpKeyClearCanDelWav = false;
static bool smpKeyDelConfirmActive = false;
static uint32_t smpKeyDelConfirmUntilMs = 0;
static int smpKeyModalCursor = 0;   // 0 = Load, 1 = Record, 2 = Randomize, 3 = Choke [OFF,1..4], 4 = 6-SMPLR [L..EDIT], 5 = SHIFT+ [L..EDIT]
static int smpKeyModalCol = 0;      // 0..4 on row 3 (Choke), 0..5 on rows 4..5 (6-SMPLR)
static int smpKeyRecModeCursor = 0; // 0 = ThreshAutoStartStop, 1 = ThreshAutoManualStop, 2 = ManualStartStop
static int smpKeyClearCursor = 0;   // 0 = Clear from key, 1 = Clear & delete WAV
static int smpKeyModalInst = 0;
static int smpKeyModalKey = 0;
static uint8_t samplerSelectedKey[NUM_INSTRUMENTS] = {};
static uint8_t samplerKbScrollWhite[NUM_INSTRUMENTS] = {};
static int prevDrawnInstIdx = -1;
static uint8_t prevDrawnInstType = 0;
static int prevDrawnScroll = -1;
static uint16_t prevDrawnSf2ModShape = 0xFFFFu;

// Per-Instrument MIDI CC Mapping Subview State (SHIFT + RIGHT from Instrument Edit)
static constexpr int INST_MIDI_MAP_VISIBLE_ROWS = 7;
static constexpr uint8_t INST_MAP_ZONE_LIST = 0;
static constexpr uint8_t INST_MAP_ZONE_CLR  = 1;
static bool instMidiMapOpen = false;
static uint8_t instMidiMapZone = INST_MAP_ZONE_LIST;
static int instMidiMapCursor = 0;
static int instMidiMapScroll = 0;
static int instMidiMapCol = 0;
static bool instMidiMapClrConfirm = false;
static uint32_t instMidiMapClrConfirmUntilMs = 0;
static uint64_t prevInstMidiMapBannerKey = 0;
static uint64_t prevInstMidiMapRowKey[INST_MIDI_MAP_VISIBLE_ROWS] = {};

FLASHMEM static const char *instEditHeaderTitle() {
  const InstEngineOps *ops = instEngineForType((InstType)fmSynthPatch(instListCursor).type);
  return ops ? ops->shortBadge : "INST";
}

FLASHMEM static void instEditOnEnter() {
  instMidiMapCancelLearn();
  instMidiMapOpen = false;
  instMidiMapClrConfirm = false;
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const InstType iType = (InstType)fmSynthPatch(instIdx).type;
  fmEditRow = constrain(fmEditRow, 0, instEditRowCount() - 1);
  syncInstEditScroll();
  if (iType == InstType::Sampler && fmEditRow == SMP_ROW_KEYS) {
    fmEditCol = constrain((int)samplerSelectedKey[instIdx], 0, SAMPLER_NUM_KEYS - 1);
  } else {
    fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
  }
}

FLASHMEM void invalidateInstBrowserCache() {
  prevInstBrowserBannerKey = 0;
  memset(prevInstBrowserRowKey, 0, sizeof(prevInstBrowserRowKey));
}

FLASHMEM static void instEditInvalidateCache() {
  memset(prevFmCellKey, 0, sizeof(prevFmCellKey));
  memset(prevSectionTitleKey, 0, sizeof(prevSectionTitleKey));
  prevSamplerKbValid = false;
  memset(prevSamplerKbPadKey, 0xFF, sizeof(prevSamplerKbPadKey));
  prevBrowserBannerKey = 0;
  memset(prevBrowserRowKey, 0, sizeof(prevBrowserRowKey));
  prevSf2BrowserBannerKey = 0;
  memset(prevSf2BrowserRowKey, 0, sizeof(prevSf2BrowserRowKey));
  prevSaveToBannerKey = 0;
  memset(prevSaveToRowKey, 0, sizeof(prevSaveToRowKey));
  memset(prevSmpKeyRowKey, 0, sizeof(prevSmpKeyRowKey));
  prevSmpKeyRecKey = 0;
  prevInstMidiMapBannerKey = 0;
  memset(prevInstMidiMapRowKey, 0, sizeof(prevInstMidiMapRowKey));
  prevDrawnInstIdx = -1;
  prevDrawnInstType = 0;
  prevDrawnScroll = -1;
  prevDrawnSf2ModShape = 0xFFFFu;
  invalidateInstBrowserCache();
}

FLASHMEM static void blitBgStrip(int x, int y, int w, int h) {
  if (w <= 0 || h <= 0) return;
  board.tft().fillRect(x, y, w, h, BG);
}

FLASHMEM static void drawSectionTitle(int slotIdx, int y, int h, const char *title, uint16_t color, bool force) {
  uint64_t tk = hashStr(hashInit(), title ? title : "");
  tk = hashMix(tk, (uint64_t)color | ((uint64_t)y << 16) | ((uint64_t)h << 32));
  if (!force && tk == prevSectionTitleKey[slotIdx]) return;
  prevSectionTitleKey[slotIdx] = tk;
  Surface s(SX(308), h);
  s.fillRect(0, 0, SX(308), h, BG);
  if (title && title[0]) {
    s.drawText(0, 0, title, color);
  }
  s.blit(SX(6), y);
}

FLASHMEM static void drawFmParamCell(int cacheSlot, int r, int c, int x, int y, int w, int h, int gapAfterW,
                            const char *label, const char *valStr,
                            int barVal, int barMax, uint16_t accentCol, bool full) {
  bool sel = (fmEditRow == r && fmEditCol == c);
  bool editHeld = sel && inputEditHeld();
  uint16_t bg = sel ? DARK : PANEL;
  uint16_t border = sel ? (editHeld ? ACCENT : INK) : DARK;

  uint64_t ck = hashStr(hashInit(), label);
  ck = hashStr(ck, valStr);
  ck = hashMix(ck, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)accentCol << 32) | ((uint64_t)barVal << 48));
  ck = hashMix(ck, (uint64_t)y | ((uint64_t)h << 16) | ((uint64_t)gapAfterW << 32) | ((uint64_t)(uint16_t)r << 48));
  const bool hasCacheSlot = ((unsigned)cacheSlot < (unsigned)INST_EDIT_CACHE_SLOTS) && ((unsigned)c < (unsigned)FM_MAX_COLS);
  if (!full && hasCacheSlot && ck == prevFmCellKey[cacheSlot][c]) return;
  if (hasCacheSlot) prevFmCellKey[cacheSlot][c] = ck;

  Surface s(w + gapAfterW, h);
  if (gapAfterW > 0) {
    s.fillRect(w, 0, gapAfterW, h, BG);
  }
  s.fillRect(0, 0, w, PX, border);
  s.fillRect(0, h - PX, w, PX, border);
  s.fillRect(0, PX, PX, h - 2 * PX, border);
  s.fillRect(w - PX, PX, PX, h - 2 * PX, border);
  s.fillRect(PX, PX, w - 2 * PX, h - 2 * PX, bg);
  const int padX = (w <= SX(52)) ? SX(2) : SX(4);
  s.drawText(padX, SY(3), label, sel ? LIGHT : DIM);
  int vw = textWidth(valStr);
  s.drawText(max(padX, w - padX - vw), SY(14), valStr, sel ? INK : accentCol);

  if (barMax > 0) {
    int trackW = w - 2 * padX;
    int barY = h - SY(6);
    int barH = SY(3);
    s.fillRect(padX, barY, trackW, barH, BG);
    int fillW = constrain(barVal * trackW / barMax, 0, trackW);
    if (fillW > 0) s.fillRect(padX, barY, fillW, barH, accentCol);
  }
  s.blit(x, y);
}

FLASHMEM static void drawSf2ModParamCell(int cacheSlot, int r, int c, int x, int y, int w, int h, int gapAfterW,
                                         const char *modTag, uint8_t cc, uint8_t val,
                                         uint16_t accentCol, bool full) {
  bool sel = (fmEditRow == r && fmEditCol == c);
  bool editHeld = sel && inputEditHeld();
  uint16_t bg = sel ? DARK : PANEL;
  uint16_t border = sel ? (editHeld ? ACCENT : INK) : DARK;

  uint64_t ck = hashStr(hashInit(), modTag);
  ck = hashMix(ck, (uint64_t)bg | ((uint64_t)border << 16) |
                   ((uint64_t)accentCol << 32) | ((uint64_t)cc << 48) | ((uint64_t)val << 56));
  ck = hashMix(ck, (uint64_t)y | ((uint64_t)h << 16) |
                   ((uint64_t)gapAfterW << 32) | ((uint64_t)(uint16_t)r << 48));
  const bool hasCacheSlot = ((unsigned)cacheSlot < (unsigned)INST_EDIT_CACHE_SLOTS) &&
                            ((unsigned)c < (unsigned)FM_MAX_COLS);
  if (!full && hasCacheSlot && ck == prevFmCellKey[cacheSlot][c]) return;
  if (hasCacheSlot) prevFmCellKey[cacheSlot][c] = ck;

  Surface s(w + gapAfterW, h);
  if (gapAfterW > 0) {
    s.fillRect(w, 0, gapAfterW, h, BG);
  }
  s.fillRect(0, 0, w, PX, border);
  s.fillRect(0, h - PX, w, PX, border);
  s.fillRect(0, PX, PX, h - 2 * PX, border);
  s.fillRect(w - PX, PX, PX, h - 2 * PX, border);
  s.fillRect(PX, PX, w - 2 * PX, h - 2 * PX, bg);

  const int padX = SX(4);
  char ccStr[8];
  char valStr[8];
  snprintf(ccStr, sizeof(ccStr), "CC%03u", (unsigned)(cc & 0x7Fu));
  snprintf(valStr, sizeof(valStr), "%u", (unsigned)(val & 0x7Fu));

  s.drawText(padX, SY(3), modTag, sel ? INK : LIGHT);
  s.drawText(padX, SY(14), ccStr, sel ? LIGHT : DIM);
  int vw = textWidth(valStr);
  s.drawText(max(padX, w - padX - vw), SY(14), valStr, sel ? INK : accentCol);

  int trackW = w - 2 * padX;
  int barY = h - SY(6);
  int barH = SY(3);
  s.fillRect(padX, barY, trackW, barH, BG);
  int fillW = constrain((int)val * trackW / 127, 0, trackW);
  if (fillW > 0) s.fillRect(padX, barY, fillW, barH, accentCol);

  s.blit(x, y);
}

FLASHMEM static uint8_t getEnvField(const InstEnvParams &env, int col) {
  switch (col) {
    case INST_ENV_AMT: default: return env.amt;
    case INST_ENV_ATK: return env.attack;
    case INST_ENV_DEC: return env.decay;
    case INST_ENV_SUS: return env.sustain;
    case INST_ENV_REL: return env.release;
  }
}

FLASHMEM static void setEnvField(InstEnvParams &env, int col, uint8_t val) {
  val = (uint8_t)constrain((int)val, 0, (int)INST_ENV_MAX);
  switch (col) {
    case INST_ENV_AMT: env.amt = val; break;
    case INST_ENV_ATK: env.attack = val; break;
    case INST_ENV_DEC: env.decay = val; break;
    case INST_ENV_SUS: env.sustain = val; break;
    case INST_ENV_REL: env.release = val; break;
  }
}

FLASHMEM static uint8_t getInstFxColVal(int instIdx, const FmPatch &p, int col) {
  switch (col) {
    case INST_FX_DRIVE:  default: return p.fx.drive;
    case INST_FX_CHORUS: return p.fx.chorus;
    case INST_FX_DELAY:  return p.fx.delay;
    case INST_FX_DFB:    return p.fx.delayFeedback;
    case INST_FX_REVERB: return p.fx.reverb;
    case INST_FX_TAPE:   return instGetTape(instIdx);
    case INST_FX_COMP:   return instGetComp(instIdx);
  }
}

FLASHMEM static void setInstFxColVal(int instIdx, FmPatch &p, int col, uint8_t val) {
  val = (uint8_t)constrain((int)val, 0, (int)INST_FX_MAX);
  switch (col) {
    case INST_FX_DRIVE:  p.fx.drive = val; break;
    case INST_FX_CHORUS: p.fx.chorus = val; break;
    case INST_FX_DELAY:  p.fx.delay = val; break;
    case INST_FX_DFB:    p.fx.delayFeedback = val; break;
    case INST_FX_REVERB: p.fx.reverb = val; break;
    case INST_FX_TAPE:   instSetTape(instIdx, val); break;
    case INST_FX_COMP:   instSetComp(instIdx, val); break;
  }
}

PROGMEM static const char ENV_COL_LABELS[INST_ENV_COUNT][4] = {
  "AMT", "ATK", "DEC", "SUS", "REL"
};

PROGMEM static const char FILTER_COL_LABELS[INST_FLT_COL_COUNT][5] = {
  "TYPE", "CUT", "RES"
};

PROGMEM static const char FX_COL_LABELS[INST_FX_COUNT][5] = {
  "DRV", "CHOR", "DLAY", "D.FB", "RVRB", "TAPE", "COMP"
};

FLASHMEM static void formatEnvCellValue(int col, uint8_t v, char *outVal, size_t valSz) {
  if (col == INST_ENV_ATK) {
    snprintf(outVal, valSz, "%u", (unsigned)instEnvAttackMs(v));
  } else if (col == INST_ENV_DEC || col == INST_ENV_REL) {
    snprintf(outVal, valSz, "%u", (unsigned)instEnvDecayReleaseMs(v));
  } else {
    snprintf(outVal, valSz, "%u", (unsigned)v);
  }
}

FLASHMEM static void drawFmAlgoToggle(uint8_t algo, bool full) {
  const int x = SX(6), y = SY(54), w = SX(96), h = SY(24);
  const bool sel = (fmEditRow == FM_ROW_ALGO);
  const bool editHeld = sel && inputEditHeld();
  const uint16_t bg = sel ? DARK : PANEL;
  const uint16_t border = sel ? (editHeld ? ACCENT : INK) : DARK;

  uint64_t ck = hashMix(hashInit(), (uint64_t)bg | ((uint64_t)border << 16) |
                                        ((uint64_t)algo << 32) | ((uint64_t)sel << 40));
  if (!full && ck == prevFmCellKey[FM_ROW_ALGO][0]) return;
  prevFmCellKey[FM_ROW_ALGO][0] = ck;

  Surface s(w, h);
  s.drawBox(bg, border);
  s.drawText(SX(6), TY(h), "ALG", sel ? LIGHT : DIM);

  const int opW = SX(18), opH = SY(16);
  const int opY = (h - opH) / 2;
  const int leftX = SX(38);
  const int rightX = SX(72);

  if (algo == (uint8_t)FmAlgo::Fm) {
    // Algorithm 2: Two small boxes with an arrow between the two: [B] > [A]
    s.drawPill(leftX, opY, opW, opH, "B", sel ? INK : COLOR_MIDI, BG, COLOR_MIDI);
    int arrowW = textWidth(">");
    int gapX = leftX + opW;
    int gapW = rightX - gapX;
    s.drawText(gapX + max(0, (gapW - arrowW) / 2), TY(h), ">", sel ? INK : LIGHT);
    s.drawPill(rightX, opY, opW, opH, "A", sel ? INK : ACCENT, BG, ACCENT);
  } else if (algo == (uint8_t)FmAlgo::FmAB) {
    // Algorithm 3: Two small boxes with an arrow between the two: [A] > [B]
    s.drawPill(leftX, opY, opW, opH, "A", sel ? INK : ACCENT, BG, ACCENT);
    int arrowW = textWidth(">");
    int gapX = leftX + opW;
    int gapW = rightX - gapX;
    s.drawText(gapX + max(0, (gapW - arrowW) / 2), TY(h), ">", sel ? INK : LIGHT);
    s.drawPill(rightX, opY, opW, opH, "B", sel ? INK : COLOR_MIDI, BG, COLOR_MIDI);
  } else {
    // Algorithm 1: Two independent small boxes labeled A and B: [A]   [B]
    s.drawPill(leftX, opY, opW, opH, "A", sel ? INK : ACCENT, BG, ACCENT);
    s.drawPill(rightX, opY, opW, opH, "B", sel ? INK : COLOR_MIDI, BG, COLOR_MIDI);
  }
  s.blit(x, y);
}

// ============================================================================
// Sampler Specific View: PRESS Toggle, Key Sample Status & Scrollable 4-Octave Keyboard (C2..B5)
// ============================================================================
static constexpr int SAMPLER_TOTAL_WHITE_KEYS = 28;   // 4 octaves (C2..B5) * 7 white keys
static constexpr int SAMPLER_VISIBLE_WHITE_KEYS = 11; // 11 white keys visible across SX(308)

PROGMEM static const uint8_t WHITE_SEMI_OFFSETS[7] = {
  0, 2, 4, 5, 7, 9, 11
};

PROGMEM static const uint8_t SEMI_TO_LEFT_WHITE_DEG[12] = {
  0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6
};

static inline int whiteKeyToKeyIdx(int wGlobal) {
  return (wGlobal / 7) * 12 + (int)WHITE_SEMI_OFFSETS[wGlobal % 7];
}

FLASHMEM static void drawSamplerPressAndKeyStatus(int instIdx, uint8_t pressMode, int curKey, bool full) {
  const int y = SY(54), h = SY(24);

  // 1. Left Box: Cycling Toggle [PRESS: STOP | ONCE | REP | REPTHRU]
  {
    const int x = SX(6), w = SX(128);
    const bool sel = (fmEditRow == SMP_ROW_PRESS);
    const bool editHeld = sel && inputEditHeld();
    const uint16_t bg = sel ? DARK : PANEL;
    const uint16_t border = sel ? (editHeld ? ACCENT : INK) : MID;
    const char *modeStr = samplerPressModeName(pressMode);

    uint64_t ck = hashStr(hashInit(), modeStr);
    ck = hashMix(ck, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)sel << 32));
    if (full || ck != prevFmCellKey[SMP_ROW_PRESS][0]) {
      prevFmCellKey[SMP_ROW_PRESS][0] = ck;
      Surface s(w, h);
      s.drawBox(bg, border);
      s.drawText(SX(6), TY(h), "PRESS", sel ? INK : LIGHT);

      const int pw = SX(68), ph = SY(16);
      const int px = w - SX(4) - pw, py = (h - ph) / 2;
      uint16_t pBg = sel ? ACCENT : DARK;
      uint16_t pFg = sel ? BG : ACCENT;
      uint16_t pBd = sel ? INK : ACCENT;
      s.drawPill(px, py, pw, ph, modeStr, pFg, pBg, pBd);
      s.blit(x, y);
    }
  }

  // 2. Right Box: Selected Key, Optional Choke Tag & Connected Sample Filename ("C4 [C1]: HAT.WAV" or "C4: ---")
  {
    const int x = SX(138), w = SX(176);
    const bool hasSmp = samplerHasSample(instIdx, curKey);
    const bool randOn = hasSmp && samplerIsKeyRandomize(instIdx, curKey);
    const uint8_t chokeGrp = samplerGetKeyChokeGroup(instIdx, curKey);
    const char *noteStr = samplerKeyNoteName(curKey);
    const char *smpName = samplerSampleDisplayName(instIdx, curKey);

    char keyPrefix[12];
    if (chokeGrp > 0u) {
      snprintf(keyPrefix, sizeof(keyPrefix), "%s[C%u]", noteStr, (unsigned)chokeGrp);
    } else {
      snprintf(keyPrefix, sizeof(keyPrefix), "%s", noteStr);
    }

    char infoTxt[44];
    const size_t sLen = strlen(smpName);
    if (randOn && sLen >= 5 && strcasecmp(smpName + sLen - 4, ".wav") == 0) {
      snprintf(infoTxt, sizeof(infoTxt), "%s: %.*s*%s",
               keyPrefix, (int)(sLen - 4), smpName, smpName + sLen - 4);
    } else {
      snprintf(infoTxt, sizeof(infoTxt), "%s: %s", keyPrefix, smpName);
    }
    while (textWidth(infoTxt) > w - SX(12) && strlen(infoTxt) > 6) {
      infoTxt[strlen(infoTxt) - 1] = '\0';
    }

    uint16_t bg = PANEL;
    uint16_t border = DARK;
    uint64_t ck = hashStr(hashInit(), infoTxt);
    ck = hashMix(ck, (uint64_t)bg | ((uint64_t)border << 16) |
                     ((uint64_t)hasSmp << 32) | ((uint64_t)randOn << 33) |
                     ((uint64_t)chokeGrp << 36));
    if (full || ck != prevFmCellKey[SMP_ROW_PRESS][1]) {
      prevFmCellKey[SMP_ROW_PRESS][1] = ck;
      Surface s(w, h);
      s.drawBox(bg, border);
      s.drawText(SX(6), TY(h), infoTxt, hasSmp ? ACCENT : (chokeGrp > 0u ? LIGHT : DIM));
      s.blit(x, y);
    }
  }
}

static inline void fillStripRectLocal(Surface &s, int stripY0, int x, int y, int rw, int rh, uint16_t col) {
  int y0 = max(stripY0, y) - stripY0;
  int y1 = min(stripY0 + s.h, y + rh) - stripY0;
  if (y0 < y1) {
    s.fillRect(x, y0, rw, y1 - y0, col);
  }
}

static inline void drawStripBoxLocal(Surface &s, int stripY0, int x, int y, int rw, int rh,
                                     uint16_t fill, uint16_t border) {
  fillStripRectLocal(s, stripY0, x, y, rw, rh, border);
  if (rw > 2 * PX && rh > 2 * PX) {
    fillStripRectLocal(s, stripY0, x + PX, y + PX, rw - 2 * PX, rh - 2 * PX, fill);
  }
}

static inline void drawStripTextLocal(Surface &s, int stripY0, int x, int y, const char *txt, uint16_t ink) {
  if (y + FONT_H <= stripY0 || y >= stripY0 + s.h) return;
  s.drawText(x, y - stripY0, txt, ink);
}

FLASHMEM static void drawSamplerKeyboard(int instIdx, int selKey, bool rowSel, bool full) {
  selKey = constrain(selKey, 0, SAMPLER_NUM_KEYS - 1);
  int wLeft = (selKey / 12) * 7 + (int)SEMI_TO_LEFT_WHITE_DEG[selKey % 12];
  int wRight = samplerIsBlackKey(selKey) ? (wLeft + 1) : wLeft;
  int scrollW = (int)samplerKbScrollWhite[instIdx];
  if (wLeft < scrollW) {
    scrollW = wLeft;
  } else if (wRight > scrollW + (SAMPLER_VISIBLE_WHITE_KEYS - 1)) {
    scrollW = wRight - (SAMPLER_VISIBLE_WHITE_KEYS - 1);
  }
  scrollW = constrain(scrollW, 0, SAMPLER_TOTAL_WHITE_KEYS - SAMPLER_VISIBLE_WHITE_KEYS);
  samplerKbScrollWhite[instIdx] = (uint8_t)scrollW;

  const uint64_t hasMask = samplerKeyMask(instIdx);
  const uint64_t playMask = samplerPlayingKeyMask(instIdx);

  const int kbX = SX(6);
  const int kbY = SY(84);
  const int kbW = SX(308); // 11 white keys * SX(28) = SX(308)
  const int kbH = SY(144); // 6 strips * SY(24) = SY(144)
  const int stripH = SY(24);
  const int whiteW = SX(28);
  const int blackW = SX(22);
  const int blackH = SY(86);

  const bool fullKb = full || !prevSamplerKbValid ||
                      (prevSamplerKbInst != instIdx) ||
                      (prevSamplerKbScrollW != scrollW);

  int sliceX0 = 0;
  int sliceX1 = kbW;
  bool dirtyWhiteVis = true;

  uint64_t padDirtyKeys = 0;
  for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
    int curK = samplerGet6PadKey(instIdx, b);
    int oldK = (int)prevSamplerKbPadKey[b];
    if (curK != oldK) {
      if (curK >= 0 && curK < SAMPLER_NUM_KEYS) padDirtyKeys |= (1ULL << curK);
      if (oldK >= 0 && oldK < SAMPLER_NUM_KEYS) padDirtyKeys |= (1ULL << oldK);
    }
  }

  if (!fullKb) {
    uint64_t dirtyKeys = (hasMask ^ prevSamplerKbHasMask) | (playMask ^ prevSamplerKbPlayMask) | padDirtyKeys;
    if (rowSel != prevSamplerKbRowSel || selKey != prevSamplerKbSelKey) {
      dirtyKeys |= (1ULL << selKey);
      if (prevSamplerKbSelKey >= 0 && prevSamplerKbSelKey < SAMPLER_NUM_KEYS) {
        dirtyKeys |= (1ULL << prevSamplerKbSelKey);
      }
    }
    if (dirtyKeys == 0) return;

    sliceX0 = kbW;
    sliceX1 = 0;
    dirtyWhiteVis = false;

    for (int wVis = 0; wVis < SAMPLER_VISIBLE_WHITE_KEYS; wVis++) {
      int k = whiteKeyToKeyIdx(scrollW + wVis);
      if (dirtyKeys & (1ULL << k)) {
        sliceX0 = min(sliceX0, wVis * whiteW);
        sliceX1 = max(sliceX1, (wVis + 1) * whiteW);
        dirtyWhiteVis = true;
      }
    }
    for (int wVis = 0; wVis < SAMPLER_VISIBLE_WHITE_KEYS - 1; wVis++) {
      int wGlobal = scrollW + wVis;
      int deg = wGlobal % 7;
      if (deg == 2 || deg == 6) continue;
      int k = whiteKeyToKeyIdx(wGlobal) + 1;
      if (dirtyKeys & (1ULL << k)) {
        int bx = (wVis + 1) * whiteW - blackW / 2;
        sliceX0 = min(sliceX0, bx);
        sliceX1 = max(sliceX1, bx + blackW);
      }
    }

    sliceX0 = max(0, sliceX0);
    sliceX1 = min(kbW, sliceX1);
  }

  prevSamplerKbValid = true;
  prevSamplerKbInst = instIdx;
  prevSamplerKbScrollW = scrollW;
  prevSamplerKbRowSel = rowSel;
  prevSamplerKbSelKey = selKey;
  prevSamplerKbHasMask = hasMask;
  prevSamplerKbPlayMask = playMask;
  for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
    prevSamplerKbPadKey[b] = (int8_t)samplerGet6PadKey(instIdx, b);
  }

  if (sliceX0 >= sliceX1) return;
  const int sliceW = sliceX1 - sliceX0;

  for (int strip = 0; strip < 6; strip++) {
    const int stripY0 = strip * stripH;
    if (!fullKb && !dirtyWhiteVis && stripY0 >= blackH) {
      continue;
    }
    Surface s(sliceW, stripH);
    s.fillRect(0, 0, sliceW, stripH, BG);

    // 1. Draw visible White Keys overlapping [sliceX0, sliceX1)
    for (int wVis = 0; wVis < SAMPLER_VISIBLE_WHITE_KEYS; wVis++) {
      int wx = wVis * whiteW - sliceX0;
      if (wx + whiteW <= 0 || wx >= sliceW) continue;
      int wGlobal = scrollW + wVis;
      int k = whiteKeyToKeyIdx(wGlobal);
      bool isCur = rowSel && (selKey == k);
      bool isRef = !rowSel && (selKey == k);
      bool isPlay = (playMask & (1ULL << k)) != 0;
      bool hasSmp = (hasMask & (1ULL << k)) != 0;

      uint16_t fill = isCur  ? (isPlay ? COLOR_PLAY : ACCENT)
                    : isPlay ? COLOR_PLAY
                    : hasSmp ? LIGHT
                             : PANEL;
      uint16_t border = isCur ? INK : (isRef ? ACCENT : DARK);
      drawStripBoxLocal(s, stripY0, wx, 0, whiteW, kbH, fill, border);

      int padBtn = samplerGetKey6PadBtn(instIdx, k);
      if (padBtn >= 0) {
        uint16_t bCol = (isCur || isPlay || hasSmp) ? BG : ACCENT;
        if (sampler6PadIsShift(padBtn)) {
          int shW = textWidth("SH");
          drawStripTextLocal(s, stripY0, wx + max(1, (whiteW - shW) / 2), SY(89), "SH", bCol);
        }
        const char *ab = sampler6PadShortChar(padBtn);
        int abW = textWidth(ab);
        drawStripTextLocal(s, stripY0, wx + max(1, (whiteW - abW) / 2), SY(101), ab, bCol);
      }

      if (hasSmp) {
        uint16_t dotCol = (isCur || isPlay) ? BG : ACCENT_DARK;
        int dotW = SX(14), dotH = SY(4);
        fillStripRectLocal(s, stripY0, wx + (whiteW - dotW) / 2, SY(114), dotW, dotH, dotCol);
      }

      const char *lbl = samplerKeyNoteName(k);
      int lw = textWidth(lbl);
      uint16_t txtCol = (isCur || isPlay || hasSmp) ? BG : LIGHT;
      drawStripTextLocal(s, stripY0, wx + max(1, (whiteW - lw) / 2), SY(126), lbl, txtCol);
    }

    // 2. Draw Black Keys overlapping [sliceX0, sliceX1) across top SY(86)
    if (stripY0 < blackH) {
      for (int wVis = 0; wVis < SAMPLER_VISIBLE_WHITE_KEYS - 1; wVis++) {
        int wGlobal = scrollW + wVis;
        int deg = wGlobal % 7;
        if (deg == 2 || deg == 6) continue; // No black key after E or B
        int center = (wVis + 1) * whiteW;
        int bx = center - blackW / 2 - sliceX0;
        if (bx + blackW <= 0 || bx >= sliceW) continue;
        int k = whiteKeyToKeyIdx(wGlobal) + 1;
        bool isCur = rowSel && (selKey == k);
        bool isRef = !rowSel && (selKey == k);
        bool isPlay = (playMask & (1ULL << k)) != 0;
        bool hasSmp = (hasMask & (1ULL << k)) != 0;

        uint16_t fill = isCur  ? (isPlay ? COLOR_PLAY : ACCENT)
                      : isPlay ? COLOR_PLAY
                      : hasSmp ? DARK
                               : BG;
        uint16_t border = isCur ? INK : ((isRef || hasSmp) ? ACCENT : MID);
        drawStripBoxLocal(s, stripY0, bx, 0, blackW, blackH, fill, border);

        int padBtn = samplerGetKey6PadBtn(instIdx, k);
        if (padBtn >= 0) {
          uint16_t bCol = (isCur || isPlay) ? BG : (hasSmp ? INK : ACCENT);
          if (sampler6PadIsShift(padBtn)) {
            int shW = textWidth("SH");
            drawStripTextLocal(s, stripY0, bx + max(1, (blackW - shW) / 2), SY(27), "SH", bCol);
          }
          const char *ab = sampler6PadShortChar(padBtn);
          int abW = textWidth(ab);
          drawStripTextLocal(s, stripY0, bx + max(1, (blackW - abW) / 2), SY(39), ab, bCol);
        }

        if (hasSmp) {
          uint16_t dotCol = (isCur || isPlay) ? BG : ACCENT;
          int dotW = SX(10), dotH = SY(4);
          fillStripRectLocal(s, stripY0, bx + (blackW - dotW) / 2, SY(52), dotW, dotH, dotCol);
        }

        const char *lbl = samplerKeyShortLabel(k);
        int lw = textWidth(lbl);
        uint16_t txtCol = (isCur || isPlay) ? BG : (hasSmp ? ACCENT : DIM);
        drawStripTextLocal(s, stripY0, bx + max(1, (blackW - lw) / 2), SY(64), lbl, txtCol);
      }
    }

    s.blit(kbX + sliceX0, kbY + stripY0);
    keepStreaming();
  }
}

FLASHMEM void drawSamplerBrowserModal(bool full) {
  if (!isSamplerBrowserOpen()) return;

  const int keyIdx = samplerBrowserTargetKey();
  const char *noteStr = samplerKeyNoteName(keyIdx);
  const char *curDir = samplerBrowserCurrentDir();

  // 1. Header Banner: [C4 SAMPLE] and current directory path
  {
    char leftTxt[20];
    snprintf(leftTxt, sizeof(leftTxt), "%s SAMPLE:", noteStr);

    const char *dirDisp = curDir;
    int maxDirW = SX(308) - SX(16) - textWidth(leftTxt);
    while (*dirDisp && textWidth(dirDisp) > maxDirW) {
      dirDisp++;
    }

    uint64_t bk = hashStr(hashInit(), leftTxt);
    bk = hashStr(bk, dirDisp);
    if (full || bk != prevBrowserBannerKey) {
      prevBrowserBannerKey = bk;
      const int bw = SX(308), bh = SY(22);
      Surface s(bw, bh);
      s.drawBox(DARK, ACCENT);
      s.drawText(SX(6), TY(bh), leftTxt, ACCENT);
      int dw = textWidth(dirDisp);
      s.drawText(max(SX(80), bw - SX(6) - dw), TY(bh), dirDisp, LIGHT);
      s.blit(SX(6), SY(26));
    }
  }

  // 2. Scrollable 7-Row Directory & .WAV File List
  const int total = samplerBrowserEntryCount();
  const int cur = samplerBrowserCursor();
  const int scroll = samplerBrowserScroll();

  for (int r = 0; r < SAMPLER_BROWSER_VISIBLE_ROWS; r++) {
    const int y = SY(50) + r * SY(26);
    const int rw = SX(308), rh = SY(24);
    const int idx = scroll + r;
    const SamplerBrowserEntry *ent = samplerBrowserEntryAt(idx);
    const bool sel = (ent != nullptr) && (idx == cur);

    uint16_t bg = sel ? DARK : PANEL;
    uint16_t border = sel ? ACCENT : MID;
    uint16_t barCol = !ent ? DIM : (sel ? ACCENT : (ent->isDir ? COLOR_MIDI : COLOR_PLAY));

    uint64_t rk = hashStr(hashInit(), ent ? ent->name : "");
    rk = hashMix(rk, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)barCol << 32) |
                     ((uint64_t)sel << 48) | ((uint64_t)r << 52) |
                     ((uint64_t)(ent ? ent->isDir : 2) << 56) | ((uint64_t)(total == 0) << 58));
    if (full || rk != prevBrowserRowKey[r]) {
      prevBrowserRowKey[r] = rk;
      char rowTxt[56] = "";
      const char *pillLbl = nullptr;
      if (ent) {
        if (ent->isDir) {
          if (strcmp(ent->name, "..") == 0) {
            snprintf(rowTxt, sizeof(rowTxt), "[..]  PARENT FOLDER");
          } else {
            snprintf(rowTxt, sizeof(rowTxt), "[DIR] %.42s", ent->name);
          }
          pillLbl = "OPEN";
        } else {
          snprintf(rowTxt, sizeof(rowTxt), "%.42s", ent->name);
          pillLbl = "LOAD";
        }
      } else if (total == 0 && r == 0) {
        snprintf(rowTxt, sizeof(rowTxt), "NO .WAV FILES IN FOLDER");
      }
      int maxRowTxtW = rw - (sel ? SX(64) : SX(16));
      while (textWidth(rowTxt) > maxRowTxtW && strlen(rowTxt) > 4) {
        rowTxt[strlen(rowTxt) - 1] = '\0';
      }

      Surface s(rw, rh);
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      if (rowTxt[0] != '\0') {
        uint16_t fg = !ent ? DIM : (sel ? INK : (ent->isDir ? COLOR_MIDI : LIGHT));
        s.drawText(SX(10), TY(rh), rowTxt, fg);
      }

      if (sel && pillLbl) {
        const int pw = SX(48), ph = SY(16);
        const int px = rw - SX(6) - pw, py = (rh - ph) / 2;
        s.drawPill(px, py, pw, ph, pillLbl, BG, ACCENT, INK);
      }
      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}

FLASHMEM void drawSf2BrowserModal(bool full) {
  if (!isSf2BrowserOpen()) return;

  const Sf2BrowserMode mode = sf2BrowserMode();
  const int slotIdx = constrain(sf2BrowserTargetSlot(), 0, NUM_INSTRUMENTS - 1);
  const int total = sf2BrowserEntryCount();
  const int cur = sf2BrowserCursor();
  const int scroll = sf2BrowserScroll();

  // 1. Header Banner: [I01 SF2: <dir>] or [I01 SF2 PRST: <file> (<count>)]
  {
    char leftTxt[24];
    char rightBuf[64];
    const char *rightDisp = rightBuf;

    if (mode == Sf2BrowserMode::PresetList) {
      snprintf(leftTxt, sizeof(leftTxt), "I%02d SF2 PRST:", slotIdx + 1);
      snprintf(rightBuf, sizeof(rightBuf), "%s (%d)", sf2FileDisplayName(slotIdx), total);
      int maxRightW = SX(308) - SX(16) - textWidth(leftTxt);
      while (textWidth(rightBuf) > maxRightW && strlen(rightBuf) > 6) {
        rightBuf[strlen(rightBuf) - 1] = '\0';
      }
    } else {
      snprintf(leftTxt, sizeof(leftTxt), "I%02d SF2:", slotIdx + 1);
      snprintf(rightBuf, sizeof(rightBuf), "%s", sf2BrowserCurrentDir());
      int maxDirW = SX(308) - SX(16) - textWidth(leftTxt);
      while (*rightDisp && textWidth(rightDisp) > maxDirW) {
        rightDisp++;
      }
    }

    uint64_t bk = hashStr(hashInit(), leftTxt);
    bk = hashStr(bk, rightDisp);
    bk = hashMix(bk, (uint64_t)mode);
    if (full || bk != prevSf2BrowserBannerKey) {
      prevSf2BrowserBannerKey = bk;
      const int bw = SX(308), bh = SY(22);
      Surface s(bw, bh);
      s.drawBox(DARK, ACCENT);
      s.drawText(SX(6), TY(bh), leftTxt, ACCENT);
      int dw = textWidth(rightDisp);
      s.drawText(max(SX(72), bw - SX(6) - dw), TY(bh), rightDisp, LIGHT);
      s.blit(SX(6), SY(26));
    }
  }

  // 2. Scrollable 7-Row Directory/.SF2 File List or BBB:PPP Preset List
  for (int r = 0; r < SF2_BROWSER_VISIBLE_ROWS; r++) {
    const int y = SY(50) + r * SY(26);
    const int rw = SX(308), rh = SY(24);
    const int idx = scroll + r;
    Sf2BrowserRowInfo info{};
    const bool hasEnt = sf2BrowserRowAt(idx, info);
    const bool sel = hasEnt && (idx == cur);

    uint16_t bg = sel ? DARK : PANEL;
    uint16_t border = sel ? ACCENT : MID;
    uint16_t barCol = !hasEnt ? DIM
                    : sel     ? ACCENT
                    : (mode == Sf2BrowserMode::PresetList) ? COLOR_MIDI
                    : info.isDir ? COLOR_MIDI : COLOR_PLAY;

    uint64_t rk = hashStr(hashInit(), hasEnt ? info.label : "");
    rk = hashMix(rk, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)barCol << 32) |
                     ((uint64_t)sel << 48) | ((uint64_t)r << 52) |
                     ((uint64_t)(hasEnt ? (info.isDir ? 1u : 0u) : 2u) << 56) |
                     ((uint64_t)(total == 0) << 58) | ((uint64_t)mode << 60));
    if (full || rk != prevSf2BrowserRowKey[r]) {
      prevSf2BrowserRowKey[r] = rk;
      char rowTxt[56] = "";
      const char *pillLbl = nullptr;
      if (hasEnt) {
        if (mode == Sf2BrowserMode::PresetList) {
          snprintf(rowTxt, sizeof(rowTxt), "%.44s", info.label);
          pillLbl = "LOAD";
        } else if (info.isDir) {
          if (strcmp(info.label, "..") == 0) {
            snprintf(rowTxt, sizeof(rowTxt), "[..]  PARENT FOLDER");
          } else {
            snprintf(rowTxt, sizeof(rowTxt), "[DIR] %.42s", info.label);
          }
          pillLbl = "OPEN";
        } else {
          snprintf(rowTxt, sizeof(rowTxt), "%.42s", info.label);
          pillLbl = "LOAD";
        }
      } else if (total == 0 && r == 0) {
        snprintf(rowTxt, sizeof(rowTxt), "%s",
                 (mode == Sf2BrowserMode::PresetList) ? "NO PRESETS IN .SF2" : "NO .SF2 FILES IN FOLDER");
      }

      int maxRowTxtW = rw - (sel ? SX(64) : SX(16));
      while (textWidth(rowTxt) > maxRowTxtW && strlen(rowTxt) > 4) {
        rowTxt[strlen(rowTxt) - 1] = '\0';
      }

      Surface s(rw, rh);
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      if (rowTxt[0] != '\0') {
        uint16_t fg = !hasEnt ? DIM
                    : sel     ? INK
                    : (mode == Sf2BrowserMode::PresetList) ? LIGHT
                    : info.isDir ? COLOR_MIDI : LIGHT;
        s.drawText(SX(10), TY(rh), rowTxt, fg);
      }

      if (sel && pillLbl) {
        const int pw = SX(48), ph = SY(16);
        const int px = rw - SX(6) - pw, py = (rh - ph) / 2;
        s.drawPill(px, py, pw, ph, pillLbl, BG, ACCENT, INK);
      }
      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}

FLASHMEM void drawInstBrowserModal(bool full) {
  if (!isInstBrowserOpen()) return;

  const int slotIdx = instBrowserTargetSlot();
  const char *curDir = instBrowserCurrentDir();

  // 1. Header Banner: [I01 LOAD:] and current directory path
  {
    char leftTxt[20];
    snprintf(leftTxt, sizeof(leftTxt), "I%02d LOAD:", slotIdx + 1);

    const char *dirDisp = curDir;
    int maxDirW = SX(308) - SX(16) - textWidth(leftTxt);
    while (*dirDisp && textWidth(dirDisp) > maxDirW) {
      dirDisp++;
    }

    uint64_t bk = hashStr(hashInit(), leftTxt);
    bk = hashStr(bk, dirDisp);
    if (full || bk != prevInstBrowserBannerKey) {
      prevInstBrowserBannerKey = bk;
      const int bw = SX(308), bh = SY(22);
      Surface s(bw, bh);
      s.drawBox(DARK, ACCENT);
      s.drawText(SX(6), TY(bh), leftTxt, ACCENT);
      int dw = textWidth(dirDisp);
      s.drawText(max(SX(72), bw - SX(6) - dw), TY(bh), dirDisp, LIGHT);
      s.blit(SX(6), SY(26));
    }
  }

  // 2. Scrollable 7-Row Directory & .FMI Instrument File List
  const int total = instBrowserEntryCount();
  const int cur = instBrowserCursor();
  const int scroll = instBrowserScroll();

  for (int r = 0; r < INST_BROWSER_VISIBLE_ROWS; r++) {
    const int y = SY(50) + r * SY(26);
    const int rw = SX(308), rh = SY(24);
    const int idx = scroll + r;
    const InstBrowserEntry *ent = instBrowserEntryAt(idx);
    const bool sel = (ent != nullptr) && (idx == cur);

    uint16_t bg = sel ? DARK : PANEL;
    uint16_t border = sel ? ACCENT : MID;
    uint16_t barCol = !ent ? DIM : (sel ? ACCENT : (ent->isDir ? COLOR_MIDI : COLOR_PLAY));

    uint64_t rk = hashStr(hashInit(), ent ? ent->name : "");
    rk = hashMix(rk, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)barCol << 32) |
                     ((uint64_t)sel << 48) | ((uint64_t)r << 52) |
                     ((uint64_t)(ent ? ent->isDir : 2) << 56) | ((uint64_t)(total == 0) << 58));
    if (full || rk != prevInstBrowserRowKey[r]) {
      prevInstBrowserRowKey[r] = rk;
      char rowTxt[56] = "";
      const char *pillLbl = nullptr;
      if (ent) {
        if (ent->isDir) {
          if (strcmp(ent->name, "..") == 0) {
            snprintf(rowTxt, sizeof(rowTxt), "[..]  PARENT FOLDER");
          } else {
            snprintf(rowTxt, sizeof(rowTxt), "[DIR] %.42s", ent->name);
          }
          pillLbl = "OPEN";
        } else {
          snprintf(rowTxt, sizeof(rowTxt), "%.42s", ent->name);
          pillLbl = "LOAD";
        }
      } else if (total == 0 && r == 0) {
        snprintf(rowTxt, sizeof(rowTxt), "NO .FMI FILES IN FOLDER");
      }
      int maxRowTxtW = rw - (sel ? SX(64) : SX(16));
      while (textWidth(rowTxt) > maxRowTxtW && strlen(rowTxt) > 4) {
        rowTxt[strlen(rowTxt) - 1] = '\0';
      }

      Surface s(rw, rh);
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      if (rowTxt[0] != '\0') {
        uint16_t fg = !ent ? DIM : (sel ? INK : (ent->isDir ? COLOR_MIDI : LIGHT));
        s.drawText(SX(10), TY(rh), rowTxt, fg);
      }

      if (sel && pillLbl) {
        const int pw = SX(48), ph = SY(16);
        const int px = rw - SX(6) - pw, py = (rh - ph) / 2;
        s.drawPill(px, py, pw, ph, pillLbl, BG, ACCENT, INK);
      }
      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}

PROGMEM static const char SAVE_TO_LABELS[2][14] = {
  "SONG PRESET",
  "GLOBAL PRESET"
};

FLASHMEM void drawInstSaveToModal(bool full) {
  if (!isInstSaveToModalOpen()) return;

  const int ovX = SX(40);
  const int ovW = SX(240);
  const int hdrY = SY(68);
  const int hdrH = SY(22);
  const int rowH = SY(24);
  const int cur = constrain(instSaveToModalCursor(), 0, 1);
  const int slot = constrain(instListCursor + 1, 1, NUM_INSTRUMENTS);

  // 1. Header Banner Strip
  {
    char hdrTitle[28];
    if (isPresetEditSessionActive()) {
      snprintf(hdrTitle, sizeof(hdrTitle), "SAVE TO...");
    } else {
      snprintf(hdrTitle, sizeof(hdrTitle), "SAVE I%02d TO...", slot);
    }
    uint64_t bk = hashStr(hashInit(), hdrTitle);
    bk = hashMix(bk, (uint64_t)ACCENT);
    if (full || bk != prevSaveToBannerKey) {
      prevSaveToBannerKey = bk;
      Surface s(ovW, hdrH);
      s.fillRect(0, 0, ovW, hdrH, DARK);
      s.fillRect(0, 0, ovW, PX, ACCENT);
      s.fillRect(0, 0, PX, hdrH, ACCENT);
      s.fillRect(ovW - PX, 0, PX, hdrH, ACCENT);
      s.fillRect(PX, hdrH - 1, ovW - 2 * PX, 1, MID);
      int tw = textWidth(hdrTitle);
      s.drawText(max(SX(6), (ovW - tw) / 2), TY(hdrH), hdrTitle, ACCENT);
      s.blit(ovX, hdrY);
    }
  }

  // 2. Option Pill Rows: [ SONG PRESET ] and [ GLOBAL PRESET ]
  for (int i = 0; i < 2; i++) {
    const bool sel = (cur == i);
    const bool isLast = (i == 1);
    const int ry = hdrY + hdrH + i * rowH;

    uint16_t pillBg = sel ? ACCENT : PANEL;
    uint16_t pillFg = sel ? BG : INK;
    uint16_t pillBd = sel ? INK : MID;

    uint64_t rk = hashStr(hashInit(), SAVE_TO_LABELS[i]);
    rk = hashMix(rk, (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                     ((uint64_t)pillBd << 32) | ((uint64_t)sel << 48));
    if (full || rk != prevSaveToRowKey[i]) {
      prevSaveToRowKey[i] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, ACCENT);
      s.fillRect(ovW - PX, 0, PX, rowH, ACCENT);
      if (isLast) {
        s.fillRect(0, rowH - PX, ovW, PX, ACCENT);
      }

      const int pw = ovW - SX(20);
      const int ph = rowH - SY(4);
      const int px = SX(10);
      const int py = (rowH - ph) / 2 - (isLast ? (PX / 2) : 0);
      s.drawPill(px, max(1, py), pw, ph, SAVE_TO_LABELS[i], pillFg, pillBg, pillBd);
      s.blit(ovX, ry);
    }
  }
}

FLASHMEM static bool isSamplerKeyDelConfirmActive() {
  if (!smpKeyDelConfirmActive) return false;
  if ((int32_t)(smpKeyDelConfirmUntilMs - millis()) <= 0) {
    smpKeyDelConfirmActive = false;
    return false;
  }
  return true;
}

FLASHMEM bool isSamplerKeyModalOpen() {
  return smpKeyModalActive || storageIsSamplerKeyRecordingOpen();
}

FLASHMEM uint8_t samplerKeyModalState() {
  if (storageIsSamplerKeyRecordingOpen()) return 3;
  if (smpKeyModalActive && smpKeyClearModeActive) return 4;
  if (smpKeyModalActive && smpKeyRecModeActive) return 2;
  if (smpKeyModalActive) return 1;
  return 0;
}

FLASHMEM void openSamplerKeyModal(int instIdx, int keyIdx) {
  closeSaveKeyboard();
  closeSamplerBrowser();
  closeSf2Browser();
  closeInstBrowser();
  closeInstSaveToModal();
  storageCancelSamplerKeyRecord();
  smpKeyModalInst = constrain(instIdx, 0, NUM_INSTRUMENTS - 1);
  smpKeyModalKey = constrain(keyIdx, 0, SAMPLER_NUM_KEYS - 1);
  smpKeyModalCursor = 0;
  smpKeyModalCol = 0;
  smpKeyRecModeCursor = 0;
  smpKeyRecModeActive = false;
  smpKeyClearModeActive = false;
  smpKeyDelConfirmActive = false;
  smpKeyModalActive = true;
  memset(prevSmpKeyRowKey, 0, sizeof(prevSmpKeyRowKey));
  prevSmpKeyRecKey = 0;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void openSamplerKeyClearModal(int instIdx, int keyIdx) {
  closeSaveKeyboard();
  closeSamplerBrowser();
  closeSf2Browser();
  closeInstBrowser();
  closeInstSaveToModal();
  storageCancelSamplerKeyRecord();
  smpKeyModalInst = constrain(instIdx, 0, NUM_INSTRUMENTS - 1);
  smpKeyModalKey = constrain(keyIdx, 0, SAMPLER_NUM_KEYS - 1);
  smpKeyClearCanDelWav = samplerCanDeleteKeySampleFile(smpKeyModalInst, smpKeyModalKey);
  smpKeyClearCursor = 0;
  smpKeyRecModeActive = false;
  smpKeyClearModeActive = true;
  smpKeyDelConfirmActive = false;
  smpKeyModalActive = true;
  memset(prevSmpKeyRowKey, 0, sizeof(prevSmpKeyRowKey));
  prevSmpKeyRecKey = 0;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void closeSamplerKeyModal() {
  if (!smpKeyModalActive && !storageIsSamplerKeyRecordingOpen()) return;
  storageCancelSamplerKeyRecord();
  smpKeyModalActive = false;
  smpKeyRecModeActive = false;
  smpKeyClearModeActive = false;
  smpKeyClearCanDelWav = false;
  smpKeyDelConfirmActive = false;
  memset(prevSmpKeyRowKey, 0, sizeof(prevSmpKeyRowKey));
  prevSmpKeyRecKey = 0;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM bool cancelSamplerKeyModalConfirm() {
  if (smpKeyModalActive && smpKeyClearModeActive && isSamplerKeyDelConfirmActive()) {
    smpKeyDelConfirmActive = false;
    uiShowToast("", 0);
    uiForceRedraw();
    return true;
  }
  return false;
}

FLASHMEM void samplerKeyModalMove(int dx, int dy) {
  if (!smpKeyModalActive || storageIsSamplerKeyRecordingOpen()) return;
  if (dx == 0 && dy == 0) return;
  if (smpKeyClearModeActive) {
    if (!smpKeyClearCanDelWav) {
      smpKeyClearCursor = 0;
      return;
    }
    int delta = (dy != 0) ? dy : dx;
    if (delta != 0) {
      if (smpKeyDelConfirmActive) {
        smpKeyDelConfirmActive = false;
        uiShowToast("", 0);
      }
      smpKeyClearCursor = (smpKeyClearCursor + delta + 2) % 2;
      uiForceRedraw();
    }
    return;
  }
  if (smpKeyRecModeActive) {
    int delta = (dy != 0) ? dy : dx;
    if (delta != 0) {
      smpKeyRecModeCursor = (smpKeyRecModeCursor + delta + 3) % 3;
      uiForceRedraw();
    }
    return;
  }

  int prevRow = smpKeyModalCursor;
  int prevCol = smpKeyModalCol;
  if (dy != 0) {
    int nextRow = constrain(smpKeyModalCursor + dy, 0, 5);
    if (nextRow != smpKeyModalCursor) {
      if (nextRow == 3) {
        smpKeyModalCol = (int)samplerGetKeyChokeGroup(smpKeyModalInst, smpKeyModalKey);
      } else if (smpKeyModalCursor <= 3 && nextRow == 4) {
        int curBtn = samplerGetKey6PadBtn(smpKeyModalInst, smpKeyModalKey);
        smpKeyModalCol = (curBtn >= 0 && curBtn < SAMPLER_NUM_6PAD_BTNS) ? (curBtn % 6) : 0;
      } else if (nextRow >= 4) {
        smpKeyModalCol = constrain(smpKeyModalCol, 0, 5);
      }
      smpKeyModalCursor = nextRow;
    }
  }
  if (dx != 0) {
    if (smpKeyModalCursor == 3) {
      smpKeyModalCol = constrain(smpKeyModalCol + dx, 0, (int)SAMPLER_MAX_CHOKE_GROUP);
    } else if (smpKeyModalCursor >= 4) {
      smpKeyModalCol = constrain(smpKeyModalCol + dx, 0, 5);
    } else {
      int nextRow = constrain(smpKeyModalCursor + dx, 0, 3);
      if (nextRow == 3) {
        smpKeyModalCol = (int)samplerGetKeyChokeGroup(smpKeyModalInst, smpKeyModalKey);
      }
      smpKeyModalCursor = nextRow;
    }
  }
  if (smpKeyModalCursor != prevRow || smpKeyModalCol != prevCol) {
    uiForceRedraw();
  }
}

FLASHMEM void samplerKeyModalConfirm() {
  if (!smpKeyModalActive || storageIsSamplerKeyRecordingOpen()) return;
  int instIdx = constrain(smpKeyModalInst, 0, NUM_INSTRUMENTS - 1);
  int keyIdx = constrain(smpKeyModalKey, 0, SAMPLER_NUM_KEYS - 1);
  if (smpKeyClearModeActive) {
    int cur = constrain(smpKeyClearCursor, 0, smpKeyClearCanDelWav ? 1 : 0);
    if (cur == 0) {
      samplerClearKey(instIdx, keyIdx);
      samplerClearKey6Pad(instIdx, keyIdx);
      if (!isPresetEditSessionActive()) {
        saveSessionWhenIdle();
      }
      closeSamplerKeyModal();
      uiShowToast("SAMPLE CLEARED");
      return;
    }
    if (!isSamplerKeyDelConfirmActive()) {
      smpKeyDelConfirmActive = true;
      smpKeyDelConfirmUntilMs = millis() + 3000u;
      uiShowToast("DEL WAV FROM SD? EDIT AGAIN", 3000);
      uiForceRedraw();
      return;
    }
    smpKeyDelConfirmActive = false;
    int delRes = samplerDeleteKeySampleFile(instIdx, keyIdx);
    if (!isPresetEditSessionActive()) {
      saveSessionWhenIdle();
    }
    closeSamplerKeyModal();
    uiShowToast((delRes > 0) ? "SAMPLE WAV DELETED"
                             : (delRes == 0 ? "SAMPLE CLEARED" : "WAV DELETE ERR"));
    return;
  }
  if (!smpKeyRecModeActive) {
    if (smpKeyModalCursor == 0) {
      smpKeyModalActive = false;
      openSamplerBrowser(instIdx, keyIdx);
      inputSwallowModalKeys();
    } else if (smpKeyModalCursor == 1) {
      smpKeyRecModeActive = true;
      smpKeyRecModeCursor = 0;
      memset(prevSmpKeyRowKey, 0, sizeof(prevSmpKeyRowKey));
      inputSwallowModalKeys();
    } else if (smpKeyModalCursor == 2) {
      samplerToggleKeyRandomize(instIdx, keyIdx);
      if (!isPresetEditSessionActive()) {
        saveSessionWhenIdle();
      }
      inputSwallowModalKeys();
    } else if (smpKeyModalCursor == 3) {
      uint8_t selGrp = (uint8_t)constrain(smpKeyModalCol, 0, (int)SAMPLER_MAX_CHOKE_GROUP);
      uint8_t curGrp = samplerGetKeyChokeGroup(instIdx, keyIdx);
      uint8_t nextGrp = (selGrp > 0u && selGrp == curGrp) ? 0u : selGrp;
      samplerSetKeyChokeGroup(instIdx, keyIdx, nextGrp);
      smpKeyModalCol = (int)nextGrp;
      prevFmCellKey[SMP_ROW_PRESS][1] = 0;
      if (!isPresetEditSessionActive()) {
        saveSessionWhenIdle();
      }
      inputSwallowModalKeys();
    } else {
      int btnIdx = ((smpKeyModalCursor == 4) ? 0 : 6) + constrain(smpKeyModalCol, 0, 5);
      if (samplerGet6PadKey(instIdx, btnIdx) == keyIdx) {
        samplerSet6PadKey(instIdx, btnIdx, -1);
      } else {
        samplerSet6PadKey(instIdx, btnIdx, keyIdx);
      }
      saveSessionWhenIdle();
      closeSamplerKeyModal();
      return;
    }
  } else {
    SamplerRecMode mode = (SamplerRecMode)constrain(smpKeyRecModeCursor, 0, 2);
    if (!storageStartSamplerKeyRecord(instIdx, keyIdx, mode)) {
      smpKeyModalActive = false;
      smpKeyRecModeActive = false;
      uiShowToast("REC INIT ERR");
    }
    inputSwallowModalKeys();
  }
  uiForceRedraw();
}

PROGMEM static const char SMP_KEY_ACT_LABELS[2][21] = {
  "Load from file",
  "Record from audio in"
};

PROGMEM static const char SMP_6PAD_BTN_LABELS[6][5] = {
  "L", "U", "R", "D", "OPT", "EDIT"
};

PROGMEM static const char SMP_CHOKE_LABELS[5][4] = {
  "OFF", "1", "2", "3", "4"
};

PROGMEM static const char SMP_REC_MODE_LABELS[3][31] = {
  "THRESH AUTO START STOP",
  "THRESH AUTO START, MANUAL STOP",
  "MANUAL START STOP"
};

FLASHMEM void drawSamplerKeyModal(bool full) {
  if (!isSamplerKeyModalOpen()) return;

  const uint16_t accent = ACCENT;

  if (storageIsSamplerKeyRecordingOpen()) {
    const int ovX = SX(40);
    const int ovW = SX(240);
    const int ovY = SY(102);
    const int ovH = SY(28);
    const bool triggered = storageIsSamplerKeyRecordTriggered();
    const SamplerRecMode recMode = storageSamplerKeyRecMode();
    const bool blinkOn = triggered || (((millis() / 250) % 2) == 0);
    const char *txt = "Waiting for audio...";
    if (triggered) {
      txt = (recMode == SamplerRecMode::ThreshAutoStartStop)
                ? "Recording..."
                : "Recording... EDIT to stop";
    } else if (recMode == SamplerRecMode::ManualStartStop) {
      txt = "Waiting for EDIT...";
    }
    uint64_t rk = hashStr(hashInit(), txt);
    rk = hashMix(rk, (uint64_t)accent |
                     ((uint64_t)blinkOn << 16) |
                     ((uint64_t)triggered << 24) |
                     ((uint64_t)recMode << 32) |
                     (1ULL << 40));
    if (full || rk != prevSmpKeyRecKey) {
      prevSmpKeyRecKey = rk;
      Surface s(ovW, ovH);
      s.drawBox(DARK, accent);
      const int r = SY(4);
      const int gap = SX(6);
      const int tw = textWidth(txt);
      const int totalW = 2 * r + gap + tw;
      const int startX = max(SX(8), (ovW - totalW) / 2);
      const int cx = startX + r;
      const int cy = ovH / 2;
      s.drawCircle(cx, cy, r, blinkOn ? COLOR_REC : COLOR_REC_DIM);
      s.drawText(startX + 2 * r + gap, TY(ovH), txt, INK);
      s.blit(ovX, ovY);
    }
    return;
  }

  if (smpKeyClearModeActive) {
    const int ovW = SX(268);
    const int ovX = (SCREEN_W - ovW) / 2;
    const int rowCount = smpKeyClearCanDelWav ? 2 : 1;
    const int hdrY = (rowCount == 2) ? SY(80) : SY(92);
    const int hdrH = SY(22);
    const int rowH = SY(24);
    const int cur = constrain(smpKeyClearCursor, 0, rowCount - 1);
    const bool delConfirm = isSamplerKeyDelConfirmActive();
    const int instIdx = constrain(smpKeyModalInst, 0, NUM_INSTRUMENTS - 1);
    const int targetKey = constrain(smpKeyModalKey, 0, SAMPLER_NUM_KEYS - 1);

    // 1. Header Banner Strip ("C3: SAMPLE.WAV")
    {
      char hdrTitle[40];
      snprintf(hdrTitle, sizeof(hdrTitle), "%s: %s",
               samplerKeyNoteName(targetKey),
               samplerSampleDisplayName(instIdx, targetKey));
      while (textWidth(hdrTitle) > ovW - SX(12) && strlen(hdrTitle) > 6) {
        hdrTitle[strlen(hdrTitle) - 1] = '\0';
      }
      uint64_t bk = hashStr(hashInit(), hdrTitle);
      bk = hashMix(bk, (uint64_t)accent | ((uint64_t)(uint16_t)hdrY << 16));
      if (full || bk != prevSmpKeyRowKey[0]) {
        prevSmpKeyRowKey[0] = bk;
        Surface s(ovW, hdrH);
        s.fillRect(0, 0, ovW, hdrH, DARK);
        s.fillRect(0, 0, ovW, PX, accent);
        s.fillRect(0, 0, PX, hdrH, accent);
        s.fillRect(ovW - PX, 0, PX, hdrH, accent);
        s.fillRect(PX, hdrH - 1, ovW - 2 * PX, 1, MID);
        int tw = textWidth(hdrTitle);
        s.drawText(max(SX(6), (ovW - tw) / 2), TY(hdrH), hdrTitle, accent);
        s.blit(ovX, hdrY);
      }
    }

    // 2. Option Pill Rows: [ CLEAR FROM KEY ] and optional [ CLEAR & DELETE WAV / SURE? DELETE WAV ]
    for (int i = 0; i < rowCount; i++) {
      const bool sel = (cur == i);
      const bool isLast = (i == rowCount - 1);
      const bool isConfirmRow = (i == 1 && delConfirm);
      const int ry = hdrY + hdrH + i * rowH;
      const char *lbl = (i == 0) ? "CLEAR FROM KEY"
                                 : (isConfirmRow ? "SURE? DELETE WAV" : "CLEAR & DELETE WAV");

      uint16_t rowBg = isConfirmRow ? COLOR_REC_DIM : PANEL;
      uint16_t pillBg = sel ? ((i == 0) ? accent : (isConfirmRow ? COLOR_REC : COLOR_WARN))
                            : (isConfirmRow ? COLOR_REC_DIM : PANEL);
      uint16_t pillFg = sel ? BG : (isConfirmRow ? COLOR_REC : INK);
      uint16_t pillBd = sel ? INK : (isConfirmRow ? COLOR_REC : MID);

      uint64_t rk = hashStr(hashInit(), lbl);
      rk = hashMix(rk, (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                       ((uint64_t)pillBd << 32) | ((uint64_t)rowBg << 48));
      rk = hashMix(rk, (sel ? 1ULL : 0ULL) | (isLast ? 2ULL : 0ULL) | ((uint64_t)(uint16_t)ry << 16));
      if (full || rk != prevSmpKeyRowKey[1 + i]) {
        prevSmpKeyRowKey[1 + i] = rk;
        Surface s(ovW, rowH);
        s.fillRect(0, 0, ovW, rowH, rowBg);
        s.fillRect(0, 0, PX, rowH, accent);
        s.fillRect(ovW - PX, 0, PX, rowH, accent);
        if (isLast) {
          s.fillRect(0, rowH - PX, ovW, PX, accent);
        }

        const int pw = ovW - SX(20);
        const int ph = rowH - SY(4);
        const int px = SX(10);
        const int py = (rowH - ph) / 2 - (isLast ? (PX / 2) : 0);
        s.drawPill(px, max(1, py), pw, ph, lbl, pillFg, pillBg, pillBd);
        s.blit(ovX, ry);
      }
    }
    return;
  }

  if (smpKeyRecModeActive) {
    const int ovW = SX(268);
    const int ovX = (SCREEN_W - ovW) / 2;
    const int r0Y = SY(80);
    const int rowH = SY(24);
    const int cur = constrain(smpKeyRecModeCursor, 0, 2);
    const bool blinkOn = (((millis() / 250) % 2) == 0);

    for (int i = 0; i < 3; i++) {
      const bool sel = (cur == i);
      const bool isFirst = (i == 0);
      const bool isLast = (i == 2);
      const int ry = r0Y + i * rowH;

      uint16_t pillBg = sel ? accent : PANEL;
      uint16_t pillFg = sel ? BG : INK;
      uint16_t pillBd = sel ? INK : MID;

      uint64_t rk = hashStr(hashInit(), SMP_REC_MODE_LABELS[i]);
      rk = hashMix(rk, (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                       ((uint64_t)pillBd << 32) | ((uint64_t)sel << 48) |
                       ((uint64_t)(isFirst && blinkOn) << 56));
      if (full || rk != prevSmpKeyRowKey[i]) {
        prevSmpKeyRowKey[i] = rk;
        Surface s(ovW, rowH);
        s.fillRect(0, 0, ovW, rowH, PANEL);
        s.fillRect(0, 0, PX, rowH, accent);
        s.fillRect(ovW - PX, 0, PX, rowH, accent);
        if (isFirst) {
          s.fillRect(0, 0, ovW, PX, accent);
        }
        if (isLast) {
          s.fillRect(0, rowH - PX, ovW, PX, accent);
        }

        const int ph = rowH - SY(4);
        const int py = max(1, (rowH - ph) / 2 + (isFirst ? (PX / 2) : (isLast ? -(PX / 2) : 0)));
        if (isFirst) {
          const int r = SY(4);
          const int cx = SX(10) + r;
          const int cy = py + ph / 2;
          s.drawCircle(cx, cy, r, blinkOn ? LIGHT : MID);
          const int px = SX(10) + 2 * r + SX(6);
          const int pw = ovW - px - SX(10);
          s.drawPill(px, py, pw, ph, SMP_REC_MODE_LABELS[i], pillFg, pillBg, pillBd);
        } else {
          const int px = SX(10);
          const int pw = ovW - SX(20);
          s.drawPill(px, py, pw, ph, SMP_REC_MODE_LABELS[i], pillFg, pillBg, pillBd);
        }
        s.blit(ovX, ry);
      }
    }
    return;
  }

  const int ovW = SX(284);
  const int ovX = (SCREEN_W - ovW) / 2;
  const int r0Y = SY(50);
  const int rowH = SY(24);
  const int hdrH = SY(18);
  const int curRow = constrain(smpKeyModalCursor, 0, 5);
  const int instIdx = constrain(smpKeyModalInst, 0, NUM_INSTRUMENTS - 1);
  const int targetKey = constrain(smpKeyModalKey, 0, SAMPLER_NUM_KEYS - 1);

  // Visual Rows 0..1: [Load from file] and [Record from audio in]
  for (int i = 0; i < 2; i++) {
    const bool sel = (curRow == i);
    const bool isFirst = (i == 0);
    const int ry = r0Y + i * rowH;

    uint16_t pillBg = sel ? accent : PANEL;
    uint16_t pillFg = sel ? BG : INK;
    uint16_t pillBd = sel ? INK : MID;

    uint64_t rk = hashStr(hashInit(), SMP_KEY_ACT_LABELS[i]);
    rk = hashMix(rk, (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                     ((uint64_t)pillBd << 32) | ((uint64_t)sel << 48));
    if (full || rk != prevSmpKeyRowKey[i]) {
      prevSmpKeyRowKey[i] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      if (isFirst) {
        s.fillRect(0, 0, ovW, PX, accent);
      }

      const int pw = ovW - SX(16);
      const int ph = rowH - SY(4);
      const int px = SX(8);
      const int py = (rowH - ph) / 2 + (isFirst ? (PX / 2) : 0);
      s.drawPill(px, max(1, py), pw, ph, SMP_KEY_ACT_LABELS[i], pillFg, pillBg, pillBd);
      s.blit(ovX, ry);
    }
  }

  // Visual Row 2: Checkbox [x] RANDOMIZE [sample]*.wav
  {
    const int ry = r0Y + 2 * rowH;
    const bool sel = (curRow == 2);
    const bool hasSmp = samplerHasSample(instIdx, targetKey);
    const bool randOn = samplerIsKeyRandomize(instIdx, targetKey);
    const int varCnt = (randOn && hasSmp) ? samplerKeyRandomVariantCount(instIdx, targetKey) : 0;

    char randLbl[56];
    if (hasSmp) {
      const char *disp = samplerSampleDisplayName(instIdx, targetKey);
      const size_t dLen = strlen(disp);
      const size_t stemLen = (dLen >= 5 && strcasecmp(disp + dLen - 4, ".wav") == 0) ? (dLen - 4u) : dLen;
      snprintf(randLbl, sizeof(randLbl), "RANDOMIZE %.*s*.wav", (int)stemLen, disp);
    } else {
      snprintf(randLbl, sizeof(randLbl), "RANDOMIZE [sample]*.wav");
    }

    char cntTxt[12] = "";
    if (randOn && hasSmp) {
      snprintf(cntTxt, sizeof(cntTxt), "(%d)", varCnt);
    }

    const int bx = SX(8);
    const int bw = ovW - SX(16);
    const int bh = rowH - SY(4);
    const int by = max(1, (rowH - bh) / 2);
    const int cbS = SY(12);
    const int cbX = bx + SX(6);
    const int cbY = by + (bh - cbS) / 2;
    const int textX = cbX + cbS + SX(6);
    const int cntW = (cntTxt[0] != '\0') ? (textWidth(cntTxt) + SX(6)) : 0;
    const int maxTextW = max(SX(40), (bx + bw - SX(6) - cntW) - textX);
    while (textWidth(randLbl) > maxTextW && strlen(randLbl) > 10) {
      randLbl[strlen(randLbl) - 1] = '\0';
    }

    uint64_t rk = hashStr(hashInit(), randLbl);
    rk = hashStr(rk, cntTxt);
    rk = hashMix(rk, (uint64_t)accent);
    rk = hashMix(rk, (sel ? 1ULL : 0ULL) | (randOn ? 2ULL : 0ULL) | (hasSmp ? 4ULL : 0ULL));
    if (full || rk != prevSmpKeyRowKey[2]) {
      prevSmpKeyRowKey[2] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);

      const uint16_t boxBg = sel ? DARK : PANEL;
      const uint16_t boxBd = sel ? accent : (randOn ? ACCENT_DARK : MID);
      s.fillRect(bx, by, bw, bh, boxBd);
      s.fillRect(bx + PX, by + PX, bw - 2 * PX, bh - 2 * PX, boxBg);

      const uint16_t cbBd = randOn ? accent : (sel ? INK : MID);
      s.fillRect(cbX, cbY, cbS, cbS, cbBd);
      s.fillRect(cbX + PX, cbY + PX, cbS - 2 * PX, cbS - 2 * PX, BG);
      if (randOn) {
        const int inPad = PX + 1;
        s.fillRect(cbX + inPad, cbY + inPad, cbS - 2 * inPad, cbS - 2 * inPad, accent);
      }

      const uint16_t txtFg = sel ? INK : (randOn ? accent : LIGHT);
      s.drawText(textX, by + TY(bh), randLbl, txtFg);
      if (cntTxt[0] != '\0') {
        const int cw = textWidth(cntTxt);
        const uint16_t cntFg = (varCnt >= 2) ? COLOR_PLAY : DIM;
        s.drawText(bx + bw - SX(6) - cw, by + TY(bh), cntTxt, cntFg);
      }
      s.blit(ovX, ry);
    }
  }

  // Visual Row 3: Choke Group selector (CHOKE: [OFF] [1] [2] [3] [4])
  {
    const int ry = r0Y + 3 * rowH;
    const bool inChokeRow = (curRow == 3);
    const int curCol = constrain(smpKeyModalCol, 0, (int)SAMPLER_MAX_CHOKE_GROUP);
    const uint8_t activeGrp = samplerGetKeyChokeGroup(instIdx, targetKey);

    uint64_t rk = hashStr(hashInit(), "CHOKE:");
    rk = hashMix(rk, (uint64_t)accent | ((uint64_t)activeGrp << 16) |
                     ((uint64_t)(inChokeRow ? (curCol + 1) : 0) << 24));
    if (full || rk != prevSmpKeyRowKey[3]) {
      prevSmpKeyRowKey[3] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      s.drawText(SX(8), TY(rowH), "CHOKE:", inChokeRow ? ACCENT : LIGHT);

      const int ph = rowH - SY(4);
      const int py = max(1, (rowH - ph) / 2);
      const int gap = SX(4);
      int px = SX(60);
      const int totalW = (ovW - SX(8)) - px;
      const int baseW = (totalW - 4 * gap) / 5;
      for (int c = 0; c <= (int)SAMPLER_MAX_CHOKE_GROUP; c++) {
        int pw = (c == (int)SAMPLER_MAX_CHOKE_GROUP) ? ((ovW - SX(8)) - px) : baseW;
        bool sel = inChokeRow && (curCol == c);
        bool isActive = ((int)activeGrp == c);
        uint16_t pillBg = sel ? accent : (isActive ? ((c == 0) ? DARK : ACCENT_DARK) : PANEL);
        uint16_t pillFg = sel ? BG     : (isActive ? INK : LIGHT);
        uint16_t pillBd = sel ? INK    : (isActive ? ((c == 0) ? LIGHT : accent) : MID);
        s.drawPill(px, py, pw, ph, SMP_CHOKE_LABELS[c], pillFg, pillBg, pillBd);
        px += pw + gap;
      }
      s.blit(ovX, ry);
    }
  }

  // Visual Row 4: Section label "6-SMPLR assign:"
  {
    const int ry = r0Y + 4 * rowH;
    const bool inAssignSec = (curRow >= 4);
    uint64_t rk = hashStr(hashInit(), "6-SMPLR assign:");
    rk = hashMix(rk, (uint64_t)accent);
    rk = hashMix(rk, inAssignSec ? 1ULL : 0ULL);
    if (full || rk != prevSmpKeyRowKey[4]) {
      prevSmpKeyRowKey[4] = rk;
      Surface s(ovW, hdrH);
      s.fillRect(0, 0, ovW, hdrH, PANEL);
      s.fillRect(0, 0, PX, hdrH, accent);
      s.fillRect(ovW - PX, 0, PX, hdrH, accent);
      s.fillRect(SX(8), SY(2), ovW - SX(16), 1, MID);
      s.drawText(SX(8), SY(5), "6-SMPLR assign:", inAssignSec ? ACCENT : LIGHT);
      s.blit(ovX, ry);
    }
  }

  // Visual Rows 5..6: [L] [U] [R] [D] [OPT] [EDIT] and SHIFT+ [L] [U] [R] [D] [OPT] [EDIT]
  for (int bank = 0; bank < 2; bank++) {
    const int selRow = 4 + bank;
    const int cacheIdx = 5 + bank;
    const bool isShiftRow = (bank == 1);
    const int ry = r0Y + (4 + bank) * rowH + hdrH;
    const int curCol = constrain(smpKeyModalCol, 0, 5);
    const int btnBase = bank * 6;

    uint64_t rk = hashInit();
    rk = hashMix(rk, (uint64_t)accent);
    rk = hashMix(rk, (uint64_t)(curRow == selRow ? (curCol + 1) : 0));
    for (int c = 0; c < 6; c++) {
      int ak = samplerGet6PadKey(instIdx, btnBase + c);
      uint64_t st = (ak == targetKey) ? 2ULL : (ak >= 0 ? 1ULL : 0ULL);
      rk = hashMix(rk, st);
    }
    if (full || rk != prevSmpKeyRowKey[cacheIdx]) {
      prevSmpKeyRowKey[cacheIdx] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      if (isShiftRow) {
        s.fillRect(0, rowH - PX, ovW, PX, accent);
        s.drawText(SX(8), TY(rowH), "SHIFT+", (curRow == selRow) ? INK : LIGHT);
      }

      const int ph = rowH - SY(4);
      const int py = max(1, (rowH - ph) / 2 - (isShiftRow ? (PX / 2) : 0));
      const int gap = SX(3);
      int px = SX(58);
      for (int c = 0; c < 6; c++) {
        int pw = (c < 4) ? SX(28) : (c == 4) ? SX(42) : ((ovW - SX(8)) - px);
        bool sel = (curRow == selRow && curCol == c);
        int ak = samplerGet6PadKey(instIdx, btnBase + c);
        bool isThisKey = (ak == targetKey);
        bool isOtherKey = (ak >= 0 && !isThisKey);

        uint16_t pillBg = sel ? accent : (isThisKey ? ACCENT_DARK : PANEL);
        uint16_t pillFg = sel ? BG     : (isThisKey ? INK : (isOtherKey ? ACCENT : LIGHT));
        uint16_t pillBd = sel ? INK    : (isThisKey ? accent : (isOtherKey ? ACCENT_DARK : MID));

        s.drawPill(px, py, pw, ph, SMP_6PAD_BTN_LABELS[c], pillFg, pillBg, pillBd);
        px += pw + gap;
      }
      s.blit(ovX, ry);
    }
  }
}

FLASHMEM static void drawSectionRowInSlot(const FmPatch &p, InstType iType, const InstEngineOps *ops,
                                          int slotIdx, int rowIdx, int rowTopY, bool hasHdr, bool forceFull) {
  const int cacheSlot = 1 + slotIdx;
  const int titleY  = rowTopY;
  const int titleH  = hasHdr ? SY(12) : 0;
  const int cellY   = rowTopY + titleH;
  const int cellH   = SY(34);
  const int genBase = instGenBaseRow();

  if (rowIdx == genBase + INST_GEN_OFF_AMP) {
    drawSectionTitle(slotIdx, titleY, titleH, "AMP: ENVELOPE", COLOR_PLAY, forceFull);
    for (int c = 0; c < INST_ENV_COUNT; c++) {
      int x = SX(6) + c * SX(62);
      int w = SX(60);
      int gapW = (c + 1 < INST_ENV_COUNT) ? SX(2) : 0;
      uint8_t v = getEnvField(p.amp, c);
      char val[12];
      formatEnvCellValue(c, v, val, sizeof(val));
      drawFmParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW,
                      ENV_COL_LABELS[c], val, v, INST_ENV_MAX, COLOR_PLAY, forceFull);
    }
    return;
  }

  if (rowIdx == genBase + INST_GEN_OFF_FILTER) {
    const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
    const InstFilterParams flt = instGetFilter(instIdx);
    drawSectionTitle(slotIdx, titleY, titleH, "FILTER", COLOR_MIDI, forceFull);
    for (int c = 0; c < INST_FLT_COL_COUNT; c++) {
      int x = SX(6) + c * SX(104);
      int w = SX(100);
      int gapW = (c + 1 < INST_FLT_COL_COUNT) ? SX(4) : 0;
      char val[12];
      int barV = 0;
      int barMax = 100;
      if (c == INST_FLT_COL_TYPE) {
        snprintf(val, sizeof(val), "%s", (flt.type == (uint8_t)InstFilterType::HighPass) ? "HP" : "LP");
        barV = (int)flt.type + 1;
        barMax = NUM_INST_FILTER_TYPES;
      } else if (c == INST_FLT_COL_CUT) {
        snprintf(val, sizeof(val), "%u", (unsigned)flt.cutoff);
        barV = (int)flt.cutoff;
        barMax = (int)INST_FILTER_CUT_MAX;
      } else {
        snprintf(val, sizeof(val), "%u", (unsigned)flt.res);
        barV = (int)flt.res;
        barMax = (int)INST_FILTER_RES_MAX;
      }
      drawFmParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW,
                      FILTER_COL_LABELS[c], val, barV, barMax, COLOR_MIDI, forceFull);
    }
    return;
  }

  if (rowIdx == genBase + INST_GEN_OFF_FLT_ENV) {
    drawSectionTitle(slotIdx, titleY, titleH, "FILTER: ENVELOPE", COLOR_PUNCH, forceFull);
    for (int c = 0; c < INST_ENV_COUNT; c++) {
      int x = SX(6) + c * SX(62);
      int w = SX(60);
      int gapW = (c + 1 < INST_ENV_COUNT) ? SX(2) : 0;
      uint8_t v = getEnvField(p.flt, c);
      char val[12];
      formatEnvCellValue(c, v, val, sizeof(val));
      drawFmParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW,
                      ENV_COL_LABELS[c], val, v, INST_ENV_MAX, COLOR_PUNCH, forceFull);
    }
    return;
  }

  if (rowIdx == genBase + INST_GEN_OFF_FX) {
    const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
    drawSectionTitle(slotIdx, titleY, titleH, "INSTRUMENT FX", ACCENT, forceFull);
    for (int c = 0; c < INST_FX_COUNT; c++) {
      int x = SX(6) + (c * SX(266)) / 6;
      int nextX = (c + 1 < INST_FX_COUNT) ? (SX(6) + ((c + 1) * SX(266)) / 6) : SX(314);
      int w = SX(42);
      int gapW = max(0, nextX - (x + w));
      uint8_t v = getInstFxColVal(instIdx, p, c);
      char val[12];
      snprintf(val, sizeof(val), "%u%%", (unsigned)v);
      const char *colLbl = (c == INST_FX_DFB) ? delayFbBoxLabel(false) : FX_COL_LABELS[c];
      drawFmParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW,
                      colLbl, val, v, INST_FX_MAX, ACCENT, forceFull);
    }
    return;
  }

  if (rowIdx == genBase + INST_GEN_OFF_LEVEL) {
    drawSectionTitle(slotIdx, titleY, titleH, "OUT: OUTPUT LEVEL", COLOR_WARN, forceFull);
    int lvl = instPatchLevel(p);
    char val[12];
    if (lvl <= 0) {
      snprintf(val, sizeof(val), "OFF");
    } else {
      snprintf(val, sizeof(val), "%d", lvl);
    }
    drawFmParamCell(cacheSlot, rowIdx, 0, SX(6), cellY, SX(100), cellH, 0,
                    "LEVEL", val, lvl, VOLUME_MAX, COLOR_WARN, forceFull);
    if (forceFull) {
      blitBgStrip(SX(6) + SX(100), cellY, SX(308) - SX(100), cellH);
    }
    return;
  }

  if (iType == InstType::SoundFont && (rowIdx == 1 || rowIdx == 2)) {
    const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
    const bool hasFile = sf2HasFile(instIdx);
    const bool sel = (fmEditRow == rowIdx);
    const bool editHeld = sel && inputEditHeld();
    const uint16_t bg = sel ? DARK : PANEL;
    const uint16_t border = sel ? (editHeld ? ACCENT : INK) : DARK;

    // Split SX(308) x SY(34) into Left (SX(214) x SY(34)) + Right (SX(94) x SY(34))
    // so both surfaces fit strictly within CELL_BUF_MAX (7,400 on M01 / 15,000 on M02) without height clamping.
    const int wTotal = SX(308);
    const int wL = SX(214);
    const int wR = wTotal - wL;

    if (rowIdx == 1) {
      drawSectionTitle(slotIdx, titleY, titleH, ops->sec0Title, ACCENT, forceFull);
      const char *dispFile = hasFile ? sf2FileDisplayName(instIdx) : "--- (EDIT TO LOAD)";
      uint64_t ck = hashStr(hashInit(), dispFile);
      ck = hashMix(ck, (uint64_t)bg | ((uint64_t)border << 16) |
                       ((uint64_t)hasFile << 32) | ((uint64_t)sel << 36) |
                       ((uint64_t)slotIdx << 40) | ((uint64_t)cellY << 44) | (1ULL << 56));
      if (forceFull || ck != prevFmCellKey[cacheSlot][0]) {
        prevFmCellKey[cacheSlot][0] = ck;

        char valTxt[44];
        snprintf(valTxt, sizeof(valTxt), "%s", dispFile);
        while (textWidth(valTxt) > wL - SX(12) && strlen(valTxt) > 4) {
          valTxt[strlen(valTxt) - 1] = '\0';
        }
        uint16_t valFg = hasFile ? (sel ? INK : ACCENT) : (sel ? LIGHT : DIM);

        {
          Surface sL(wL, cellH);
          sL.fillRect(0, 0, wL, PX, border);
          sL.fillRect(0, cellH - PX, wL, PX, border);
          sL.fillRect(0, PX, PX, cellH - 2 * PX, border);
          sL.fillRect(PX, PX, wL - PX, cellH - 2 * PX, bg);
          sL.drawText(SX(8), TY(cellH), valTxt, valFg);
          sL.blit(SX(6), cellY);
        }
        {
          Surface sR(wR, cellH);
          sR.fillRect(0, 0, wR, PX, border);
          sR.fillRect(0, cellH - PX, wR, PX, border);
          sR.fillRect(wR - PX, PX, PX, cellH - 2 * PX, border);
          sR.fillRect(0, PX, wR - PX, cellH - 2 * PX, bg);

          const int pw = SX(66), ph = SY(22);
          const int px = max(0, wR - SX(6) - pw), py = (cellH - ph) / 2;
          uint16_t pBg = sel ? ACCENT : PANEL;
          uint16_t pFg = sel ? BG : LIGHT;
          uint16_t pBd = sel ? INK : MID;
          sR.drawPill(px, py, pw, ph, "BROWSE", pFg, pBg, pBd);
          sR.blit(SX(6) + wL, cellY);
        }
      }
      return;
    }

    // rowIdx == 2: BANK & PRESET
    char secTitleBuf[44];
    char valTxt[48];
    if (hasFile) {
      snprintf(secTitleBuf, sizeof(secTitleBuf), "%s  (%dP / %dZ)",
               ops->sec1Title, sf2PresetCount(instIdx), sf2ActiveZoneCount(instIdx));
      snprintf(valTxt, sizeof(valTxt), "%03u:%03u %s",
               (unsigned)min(sf2CurrentBank(instIdx), (uint16_t)999u),
               (unsigned)min(sf2CurrentPresetNum(instIdx), (uint16_t)999u),
               sf2CurrentPresetName(instIdx));
    } else {
      snprintf(secTitleBuf, sizeof(secTitleBuf), "%s", ops->sec1Title);
      snprintf(valTxt, sizeof(valTxt), "NO .SF2 LOADED");
    }
    drawSectionTitle(slotIdx, titleY, titleH, secTitleBuf, COLOR_MIDI, forceFull);

    uint64_t ck = hashStr(hashInit(), valTxt);
    ck = hashMix(ck, (uint64_t)bg | ((uint64_t)border << 16) |
                     ((uint64_t)hasFile << 32) | ((uint64_t)sel << 36) |
                     ((uint64_t)slotIdx << 40) | ((uint64_t)cellY << 44) | (2ULL << 56));
    if (forceFull || ck != prevFmCellKey[cacheSlot][0]) {
      prevFmCellKey[cacheSlot][0] = ck;

      while (textWidth(valTxt) > wL - SX(12) && strlen(valTxt) > 4) {
        valTxt[strlen(valTxt) - 1] = '\0';
      }
      uint16_t valFg = hasFile ? (sel ? INK : COLOR_MIDI) : DIM;

      {
        Surface sL(wL, cellH);
        sL.fillRect(0, 0, wL, PX, border);
        sL.fillRect(0, cellH - PX, wL, PX, border);
        sL.fillRect(0, PX, PX, cellH - 2 * PX, border);
        sL.fillRect(PX, PX, wL - PX, cellH - 2 * PX, bg);
        sL.drawText(SX(8), TY(cellH), valTxt, valFg);
        sL.blit(SX(6), cellY);
      }
      {
        Surface sR(wR, cellH);
        sR.fillRect(0, 0, wR, PX, border);
        sR.fillRect(0, cellH - PX, wR, PX, border);
        sR.fillRect(wR - PX, PX, PX, cellH - 2 * PX, border);
        sR.fillRect(0, PX, wR - PX, cellH - 2 * PX, bg);

        const int pw = SX(54), ph = SY(22);
        const int px = max(0, wR - SX(6) - pw), py = (cellH - ph) / 2;
        uint16_t pBg = (sel && hasFile) ? ACCENT : PANEL;
        uint16_t pFg = (sel && hasFile) ? BG : (hasFile ? LIGHT : DIM);
        uint16_t pBd = (sel && hasFile) ? INK : MID;
        sR.drawPill(px, py, pw, ph, "LIST", pFg, pBg, pBd);
        sR.blit(SX(6) + wL, cellY);
      }
    }
    return;
  }

  if (iType == InstType::SoundFont && rowIdx >= 4 && rowIdx < genBase) {
    const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
    const int pRows = sf2PresetModRowCount(instIdx);
    const bool isPresetSec = (rowIdx < 4 + pRows);
    const int subRow = isPresetSec ? (rowIdx - 4) : (rowIdx - (4 + pRows));
    const int modCnt = isPresetSec ? sf2PresetModCount(instIdx) : sf2InstModCount(instIdx);
    const uint16_t secCol = isPresetSec ? ACCENT : COLOR_MIDI;

    if (hasHdr) {
      const char *secTitle = isPresetSec ? "PRESET MODULATORS" : "INSTRUMENT MODULATORS";
      drawSectionTitle(slotIdx, titleY, titleH, secTitle, secCol, forceFull);
    }

    if (modCnt <= 0) {
      drawFmParamCell(cacheSlot, rowIdx, 0, SX(6), cellY, SX(74), cellH, 0,
                      "NONE", "---", 0, 0, DIM, forceFull);
      if (forceFull) {
        blitBgStrip(SX(6) + SX(74), cellY, SX(308) - SX(74), cellH);
      }
      return;
    }

    const int colsOnRow = constrain(modCnt - subRow * SF2_MOD_COLS_PER_ROW, 1, SF2_MOD_COLS_PER_ROW);
    for (int c = 0; c < colsOnRow; c++) {
      int modIdx = subRow * SF2_MOD_COLS_PER_ROW + c;
      int x = SX(6) + c * SX(78);
      int w = SX(74);
      int gapW = (c + 1 < colsOnRow) ? SX(4) : 0;
      char modTag[12] = "";
      uint8_t cc = 0, val = 0;
      sf2GetModCellInfo(instIdx, isPresetSec, modIdx, modTag, sizeof(modTag), cc, val);
      drawSf2ModParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW,
                          modTag, cc, val, secCol, forceFull);
    }
    if (forceFull && colsOnRow < SF2_MOD_COLS_PER_ROW) {
      int usedRightX = SX(6) + (colsOnRow - 1) * SX(78) + SX(74);
      blitBgStrip(usedRightX, cellY, (SX(6) + SX(308)) - usedRightX, cellH);
    }
    return;
  }

  if (iType == InstType::PhaseDist || iType == InstType::NoiseDrone || iType == InstType::SoundFont) {
    int opIdx = rowIdx - 1;
    const char *title = (opIdx == 0) ? ops->sec0Title : (opIdx == 1) ? ops->sec1Title : ops->sec2Title;
    uint16_t mainCol = (opIdx == 0) ? ACCENT : (opIdx == 1) ? COLOR_MIDI : COLOR_PUNCH;
    drawSectionTitle(slotIdx, titleY, titleH, title, mainCol, forceFull);

    int numCols = fmRowColCount(rowIdx);
    for (int c = 0; c < numCols; c++) {
      int x = SX(6);
      int w = SX(60);
      int gapW = 0;
      if (numCols == 6) {
        x = SX(6) + (c * SX(258)) / 5;
        int nextX = (c + 1 < 6) ? (SX(6) + ((c + 1) * SX(258)) / 5) : SX(314);
        w = SX(50);
        gapW = max(0, nextX - (x + w));
      } else if (numCols == 5) {
        x = SX(6) + c * SX(62);
        w = SX(60);
        gapW = (c + 1 < 5) ? SX(2) : 0;
      } else {
        x = SX(6) + c * SX(104);
        w = SX(100);
        gapW = (c + 1 < 3) ? SX(4) : 0;
      }
      const char *lbl = "";
      char val[16] = "";
      int barV = 0, barMax = 100;
      if (ops && ops->formatMainCell) {
        ops->formatMainCell(p, opIdx, c, lbl, val, sizeof(val), barV, barMax);
      }
      drawFmParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW, lbl, val, barV, barMax, mainCol, forceFull);
    }
    return;
  }

  // 2-Op FM Operator A (rowIdx == 2) or Operator B (rowIdx == 3)
  int opIdx = (rowIdx == FM_ROW_OP1_MAIN) ? 0 : 1;
  const char *title = (opIdx == 0) ? ops->sec0Title : ops->sec1Title;
  uint16_t mainCol = (opIdx == 0) ? ACCENT : COLOR_MIDI;
  drawSectionTitle(slotIdx, titleY, titleH, title, mainCol, forceFull);
  for (int c = 0; c < 4; c++) {
    int x = SX(6) + c * SX(78);
    int w = SX(74);
    int gapW = (c + 1 < 4) ? SX(4) : 0;
    const char *lbl = "";
    char val[16] = "";
    int barV = 0, barMax = 100;
    if (ops && ops->formatMainCell) {
      ops->formatMainCell(p, opIdx, c, lbl, val, sizeof(val), barV, barMax);
    }
    drawFmParamCell(cacheSlot, rowIdx, c, x, cellY, w, cellH, gapW, lbl, val, barV, barMax, mainCol, forceFull);
  }
}

FLASHMEM static bool activeInstMidiMapClrConfirm() {
  if (!instMidiMapClrConfirm) return false;
  if ((int32_t)(instMidiMapClrConfirmUntilMs - millis()) <= 0) {
    instMidiMapClrConfirm = false;
    return false;
  }
  return true;
}

FLASHMEM static void syncInstMidiMapScroll(int rowCount) {
  instMidiMapCursor = constrain(instMidiMapCursor, 0, max(0, rowCount - 1));
  if (instMidiMapCursor < instMidiMapScroll) {
    instMidiMapScroll = instMidiMapCursor;
  } else if (instMidiMapCursor >= instMidiMapScroll + INST_MIDI_MAP_VISIBLE_ROWS) {
    instMidiMapScroll = instMidiMapCursor - INST_MIDI_MAP_VISIBLE_ROWS + 1;
  }
  instMidiMapScroll = constrain(instMidiMapScroll, 0, max(0, rowCount - INST_MIDI_MAP_VISIBLE_ROWS));
  instMidiMapCol = constrain(instMidiMapCol, 0, 3);
}

FLASHMEM bool isInstMidiMapOpen() {
  return instMidiMapOpen;
}

FLASHMEM static void openInstMidiMap() {
  closeSf2Browser();
  instMidiMapCancelLearn();
  instMidiMapOpen = true;
  instMidiMapZone = INST_MAP_ZONE_LIST;
  instMidiMapClrConfirm = false;
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const InstType iType = (InstType)fmSynthPatch(instIdx).type;
  syncInstMidiMapScroll(instMidiMapRowCount(iType));
  instEditInvalidateCache();
  uiForceRedraw();
}

FLASHMEM void closeInstMidiMap() {
  if (!instMidiMapOpen) return;
  instMidiMapCancelLearn();
  instMidiMapClrConfirm = false;
  instMidiMapOpen = false;
  instEditInvalidateCache();
  uiForceRedraw();
}

FLASHMEM bool cancelInstMidiMapLearnOrConfirm() {
  if (!instMidiMapOpen) return false;
  if (instMidiMapIsLearning()) {
    instMidiMapCancelLearn();
    uiShowToast("LEARN CANCELLED");
    uiForceRedraw();
    return true;
  }
  if (activeInstMidiMapClrConfirm()) {
    instMidiMapClrConfirm = false;
    uiShowToast("", 0);
    uiForceRedraw();
    return true;
  }
  return false;
}

FLASHMEM static void drawInstMidiMapView(bool full) {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const FmPatch &p = fmSynthPatch(instIdx);
  const InstType iType = (InstType)p.type;
  const int rowCount = instMidiMapRowCount(iType);
  syncInstMidiMapScroll(rowCount);
  const bool confirmClr = activeInstMidiMapClrConfirm();

  // 1. Top Control Banner: [I01 MIDI MAP: <NAME>]   [CLR ALL]
  {
    const bool inClrZone = (instMidiMapZone == INST_MAP_ZONE_CLR);
    char leftTxt[32];
    snprintf(leftTxt, sizeof(leftTxt), "I%02d MIDI MAP: %s", instIdx + 1, p.name);
    while (textWidth(leftTxt) > SX(216) && strlen(leftTxt) > 6) {
      leftTxt[strlen(leftTxt) - 1] = '\0';
    }

    uint64_t bk = hashStr(hashInit(), leftTxt);
    bk = hashMix(bk, (uint64_t)inClrZone |
                     ((uint64_t)confirmClr << 4) |
                     ((uint64_t)ACCENT << 16));
    if (full || bk != prevInstMidiMapBannerKey) {
      prevInstMidiMapBannerKey = bk;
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
      s.drawPill(SX(228), py, SX(74), ph, clrLbl, pFg, pBg, pBd);

      s.blit(SX(6), SY(26));
    }
  }

  // 2. Scrollable 7-Row Parameter Mapping Table
  for (int vis = 0; vis < INST_MIDI_MAP_VISIBLE_ROWS; vis++) {
    const int idx = instMidiMapScroll + vis;
    const int y = SY(50) + vis * SY(26);
    const int rw = SX(308), rh = SY(24);

    if (idx >= rowCount) {
      uint64_t rk = hashMix(hashInit(), (uint64_t)(vis + 1) | 0x80000000ULL);
      if (full || rk != prevInstMidiMapRowKey[vis]) {
        prevInstMidiMapRowKey[vis] = rk;
        Surface s(rw, rh);
        s.drawBox(PANEL, MID);
        s.fillRect(PX, PX, SX(3), rh - 2 * PX, DIM);
        s.blit(SX(6), y);
      }
      keepStreaming();
      continue;
    }

    const int slot = instMidiMapRowToSlot(iType, idx);
    const bool rowSel = (instMidiMapZone == INST_MAP_ZONE_LIST && instMidiMapCursor == idx);
    const MidiCcMapEntry eff = instMidiMapGetSlot(instIdx, slot);
    const bool isLearningRow = instMidiMapIsLearning() &&
                               (instMidiMapLearningInst() == instIdx) &&
                               (instMidiMapLearningSlot() == slot);
    const char *paramLbl = instMidiMapRowLabel(iType, idx);

    uint64_t rk = hashStr(hashInit(), paramLbl);
    rk = hashMix(rk, (uint64_t)instIdx |
                     ((uint64_t)iType << 4) |
                     ((uint64_t)idx << 8) |
                     ((uint64_t)rowSel << 16) |
                     ((uint64_t)(instMidiMapCol & 3) << 20) |
                     ((uint64_t)isLearningRow << 24) |
                     ((uint64_t)eff.channel << 32) |
                     ((uint64_t)eff.cc << 40));
    rk = hashMix(rk, (uint64_t)ACCENT);

    if (full || rk != prevInstMidiMapRowKey[vis]) {
      prevInstMidiMapRowKey[vis] = rk;
      Surface s(rw, rh);
      const bool activeMap = (eff.channel != MIDI_MAP_CH_OFF);
      const uint16_t bg = rowSel ? DARK : PANEL;
      const uint16_t border = rowSel ? ACCENT : MID;
      const uint16_t barCol = isLearningRow ? COLOR_REC
                            : rowSel        ? ACCENT
                            : activeMap     ? LIGHT : DIM;
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      uint16_t nameFg = rowSel ? INK : (activeMap ? LIGHT : DIM);
      s.drawText(SX(8), TY(rh), paramLbl, nameFg);

      // 4 Columns on the right: [CH] [CC] [LRN] [CLR]
      char chStr[10];
      if (eff.channel == MIDI_MAP_CH_OFF) {
        snprintf(chStr, sizeof(chStr), "OFF");
      } else if (eff.channel == MIDI_MAP_CH_ALL) {
        snprintf(chStr, sizeof(chStr), "ALL");
      } else {
        snprintf(chStr, sizeof(chStr), "C%02u", (unsigned)eff.channel);
      }

      char ccStr[10];
      if (!activeMap) {
        snprintf(ccStr, sizeof(ccStr), "---");
      } else {
        snprintf(ccStr, sizeof(ccStr), "CC%03u", (unsigned)eff.cc);
      }

      const char *lrnStr = isLearningRow ? "..." : "LRN";
      const char *clrStr = "CLR";
      const char *colTexts[4] = {chStr, ccStr, lrnStr, clrStr};

      const int colX[4] = {SX(154), SX(189), SX(240), SX(273)};
      const int colW[4] = {SX(32),  SX(48),  SX(30),  SX(30)};
      const int py = max(1, (rh - SY(16)) / 2);
      const int ph = SY(16);

      for (int c = 0; c < 4; c++) {
        bool cSel = (rowSel && instMidiMapCol == c);
        uint16_t pBg = PANEL;
        uint16_t pFg = activeMap ? LIGHT : DIM;
        uint16_t pBd = MID;

        if (c == 2 && isLearningRow) {
          pBg = COLOR_REC;
          pFg = INK;
          pBd = INK;
        } else if (cSel) {
          uint16_t selCol = (c == 3) ? COLOR_WARN
                          : (c == 2) ? COLOR_PLAY
                                     : ACCENT;
          pBg = selCol;
          pFg = BG;
          pBd = INK;
        } else if (c >= 2) {
          pFg = rowSel ? LIGHT : DIM;
        }

        s.drawPill(colX[c], py, colW[c], ph, colTexts[c], pFg, pBg, pBd);
      }

      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}

FLASHMEM static void instEditDrawPage(bool full) {
  if (isSaveKeyboardOpen()) {
    drawSaveKeyboardModal(full);
    return;
  }
  if (isSamplerBrowserOpen()) {
    drawSamplerBrowserModal(full);
    return;
  }
  if (isSf2BrowserOpen()) {
    drawSf2BrowserModal(full);
    return;
  }
  if (isInstBrowserOpen()) {
    drawInstBrowserModal(full);
    return;
  }
  if (instMidiMapOpen) {
    drawInstMidiMapView(full);
    return;
  }

  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const FmPatch &p = fmSynthPatch(instIdx);
  const InstType iType = (InstType)p.type;
  const InstEngineOps *ops = instEngineForType(iType);
  if (!ops) {
    ops = instEngineAt(0);
  }
  const uint16_t curSf2ModShape = (iType == InstType::SoundFont)
                                      ? (uint16_t)(((uint16_t)sf2PresetModCount(instIdx) << 8) |
                                                   (uint16_t)sf2InstModCount(instIdx))
                                      : 0u;
  if (curSf2ModShape != prevDrawnSf2ModShape) {
    fmEditRow = constrain(fmEditRow, 0, instEditRowCount() - 1);
    if (!(iType == InstType::Sampler && fmEditRow == SMP_ROW_KEYS)) {
      fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
    }
  }
  syncInstEditScroll();

  bool scrollOrTypeChanged = full ||
                             (instIdx != prevDrawnInstIdx) ||
                             ((uint8_t)iType != prevDrawnInstType) ||
                             (instEditScroll != prevDrawnScroll) ||
                             (curSf2ModShape != prevDrawnSf2ModShape);
  if (scrollOrTypeChanged) {
    prevDrawnInstIdx = instIdx;
    prevDrawnInstType = (uint8_t)iType;
    prevDrawnScroll = instEditScroll;
    prevDrawnSf2ModShape = curSf2ModShape;
    for (int s = 1; s < INST_EDIT_CACHE_SLOTS; s++) {
      memset(prevFmCellKey[s], 0, sizeof(prevFmCellKey[s]));
    }
    memset(prevSectionTitleKey, 0, sizeof(prevSectionTitleKey));
    prevSamplerKbValid = false;
  memset(prevSamplerKbPadKey, 0xFF, sizeof(prevSamplerKbPadKey));
  }

  // Row 0: [0: Instrument Name] [1: Load] [2: Save To...]
  {
    const int y0 = SY(26), h0 = SY(24);

    // (0, 0) Instrument Slot & Name
    {
      const int x0 = SX(6), w0 = SX(152);
      bool sel = (fmEditRow == FM_ROW_HEADER && fmEditCol == INST_HDR_NAME);
      uint16_t bg = sel ? DARK : PANEL;
      uint16_t border = sel ? (inputEditHeld() ? ACCENT : INK) : MID;
      char title[24];
      if (isPresetEditSessionActive()) {
        snprintf(title, sizeof(title), "%s: %s",
                 isPresetEditSongMode() ? "SNG" : "GLB", p.name);
      } else {
        snprintf(title, sizeof(title), "I%02d: %s", instIdx + 1, p.name);
      }
      while (textWidth(title) > w0 - SX(8) && strlen(title) > 5) {
        title[strlen(title) - 1] = '\0';
      }
      uint64_t k = hashStr(hashInit(), title);
      k = hashMix(k, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)sel << 32));
      if (full || k != prevFmCellKey[0][INST_HDR_NAME]) {
        prevFmCellKey[0][INST_HDR_NAME] = k;
        Surface s(w0, h0);
        s.drawBox(bg, border);
        s.drawText(SX(6), TY(h0), title, sel ? INK : ACCENT);
        s.blit(x0, y0);
      }
    }

    // (0, 1..2) Action Buttons: [ LOAD ] [ SAVE TO... ]
    PROGMEM static const int btnX[2] = { SX(162), SX(224) };
    PROGMEM static const int btnW[2] = { SX(58),  SX(90)  };
    PROGMEM static const char *const btnLbl[2] = { "LOAD", "SAVE TO..." };

    const bool overlayOpen = isInstSaveToModalOpen() || isSamplerKeyModalOpen() || isOverwriteConfirmModalOpen();
    for (int b = 0; b < 2; b++) {
      int colIdx = INST_HDR_LOAD + b;
      int bx = btnX[b];
      int bw = btnW[b];
      bool sel = (fmEditRow == FM_ROW_HEADER && fmEditCol == colIdx);
      bool showInit = (colIdx == INST_HDR_LOAD) && sel && !overlayOpen &&
                      !inputIsModalKeySwallowed() && inputOptHeld() && !inputShiftHeld();
      bool editHeld = sel && inputEditHeld();
      const char *lbl = showInit ? "INIT?" : btnLbl[b];
      uint16_t bg = sel ? (showInit ? COLOR_REC : (editHeld ? INK : ACCENT)) : PANEL;
      uint16_t border = sel ? INK : MID;
      uint16_t fg = sel ? BG : LIGHT;

      uint64_t k = hashStr(hashInit(), lbl);
      k = hashMix(k, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)fg << 32));
      if (full || k != prevFmCellKey[0][colIdx]) {
        prevFmCellKey[0][colIdx] = k;
        Surface s(bw, h0);
        s.drawBox(bg, border);
        int lw = textWidth(lbl);
        s.drawText(max(SX(2), (bw - lw) / 2), TY(h0), lbl, fg);
        s.blit(bx, y0);
      }
    }
  }
  keepStreaming();

  // Body Viewport (y = INST_EDIT_VIEWPORT_TOP_Y..INST_EDIT_VIEWPORT_BOTTOM_Y): Specific controls at top, scrolling down to AMP / FLT / FX
  const int viewportBottomY = INST_EDIT_VIEWPORT_BOTTOM_Y;
  if (iType == InstType::Sampler && instEditScroll == 0) {
    if (scrollOrTypeChanged) {
      const int leftEnd = SX(6) + SX(128);
      blitBgStrip(leftEnd, SY(54), SX(138) - leftEnd, SY(24));
      const int pressBottomY = SY(54) + SY(24);
      blitBgStrip(SX(6), pressBottomY, SX(308), SY(84) - pressBottomY);
      const int kbBottomY = SY(84) + 6 * SY(24);
      if (kbBottomY < viewportBottomY) {
        blitBgStrip(SX(6), kbBottomY, SX(308), viewportBottomY - kbBottomY);
      }
    }
    if (fmEditRow == SMP_ROW_KEYS) {
      samplerSelectedKey[instIdx] = (uint8_t)constrain(fmEditCol, 0, SAMPLER_NUM_KEYS - 1);
    }
    int curKey = constrain((int)samplerSelectedKey[instIdx], 0, SAMPLER_NUM_KEYS - 1);
    drawSamplerPressAndKeyStatus(instIdx, p.algorithm, curKey, scrollOrTypeChanged);
    drawSamplerKeyboard(instIdx, curKey, fmEditRow == SMP_ROW_KEYS, scrollOrTypeChanged);
  } else if (iType == InstType::Fm2Op && instEditScroll == 0) {
    const int algoY      = SY(54);
    const int algoH      = SY(24);
    const int sec0TitleY = SY(84);
    const int sec0CellY  = SY(97);
    const int sec1TitleY = SY(145);
    const int sec1CellY  = SY(158);
    const int cellH      = SY(40);

    if (scrollOrTypeChanged) {
      const int algoRightX = SX(6) + SX(96);
      blitBgStrip(algoRightX, algoY, (SX(6) + SX(308)) - algoRightX, algoH);
      blitBgStrip(SX(6), algoY + algoH, SX(308), sec0TitleY - (algoY + algoH));
      blitBgStrip(SX(6), sec0CellY + cellH, SX(308), sec1TitleY - (sec0CellY + cellH));
      blitBgStrip(SX(6), sec1CellY + cellH, SX(308), viewportBottomY - (sec1CellY + cellH));
    }

    drawFmAlgoToggle(p.algorithm, scrollOrTypeChanged);
    drawSectionTitle(0, sec0TitleY, sec0CellY - sec0TitleY, ops->sec0Title, ACCENT, scrollOrTypeChanged);
    drawSectionTitle(1, sec1TitleY, sec1CellY - sec1TitleY, ops->sec1Title, COLOR_MIDI, scrollOrTypeChanged);

    for (int opIdx = 0; opIdx < 2; opIdx++) {
      const int mainRow = (opIdx == 0) ? FM_ROW_OP1_MAIN : FM_ROW_OP2_MAIN;
      const int mainY   = (opIdx == 0) ? sec0CellY : sec1CellY;
      const uint16_t mainCol = (opIdx == 0) ? ACCENT : COLOR_MIDI;

      for (int c = 0; c < 4; c++) {
        int x = SX(6) + c * SX(78);
        int w = SX(74);
        int gapW = (c + 1 < 4) ? SX(4) : 0;
        const char *lbl = "";
        char val[16] = "";
        int barV = 0, barMax = 100;
        if (ops && ops->formatMainCell) {
          ops->formatMainCell(p, opIdx, c, lbl, val, sizeof(val), barV, barMax);
        }
        drawFmParamCell(2 + opIdx, mainRow, c, x, mainY, w, cellH, gapW, lbl, val, barV, barMax, mainCol, scrollOrTypeChanged);
      }
      keepStreaming();
    }
  } else {
    const int totalRows = instEditRowCount();
    int curY = INST_EDIT_VIEWPORT_TOP_Y;
    int slotIdx = 0;
    int bodyIdx = (iType == InstType::Sampler) ? ((SMP_ROW_AMP - 1) + (instEditScroll - 1))
                                               : instEditScroll;
    for (; (1 + bodyIdx) < totalRows && slotIdx < INST_EDIT_MAX_VIS_BODY_ROWS; bodyIdx++, slotIdx++) {
      const int rowIdx = 1 + bodyIdx;
      const bool hasHdr = (iType == InstType::SoundFont) ? instEditRowStartsSection(rowIdx) : true;
      const int gapY = (slotIdx == 0) ? 0 : (hasHdr ? SY(10) : SY(4));
      const int titleH = hasHdr ? SY(12) : 0;
      const int nextBottom = curY + gapY + titleH + SY(34);
      if (slotIdx > 0 && nextBottom > viewportBottomY) {
        break;
      }
      if (scrollOrTypeChanged && gapY > 0) {
        blitBgStrip(SX(6), curY, SX(308), gapY);
      }
      drawSectionRowInSlot(p, iType, ops, slotIdx, rowIdx, curY + gapY, hasHdr, scrollOrTypeChanged);
      curY = nextBottom;
      keepStreaming();
    }
    if (scrollOrTypeChanged && curY < viewportBottomY) {
      blitBgStrip(SX(6), curY, SX(308), viewportBottomY - curY);
    }
  }
}

FLASHMEM static void instEditOnShiftNavigate(uint8_t dir) {
  if (instMidiMapOpen) {
    if (dir & BTN_LEFT) {
      if (!cancelInstMidiMapLearnOrConfirm()) {
        closeInstMidiMap();
      }
    } else if (dir & BTN_UP) {
      instMidiMapCancelLearn();
      instMidiMapClrConfirm = false;
      instMidiMapOpen = false;
      setPage(lastRow1Page());
    } else if (dir & BTN_DOWN) {
      instMidiMapCancelLearn();
      instMidiMapClrConfirm = false;
      instMidiMapOpen = false;
      setPage(Page::Master);
    }
    return;
  }

  if (dir & BTN_LEFT) {
    if (isPresetEditSessionActive()) {
      appReturnFromPresetEditSession();
    } else {
      setPage(Page::Instruments);
    }
  }
  else if (dir & BTN_RIGHT) openInstMidiMap();
  else if (dir & BTN_UP) setPage(lastRow1Page());
  else if (dir & BTN_DOWN) setPage(Page::Master);
}

FLASHMEM static void instEditOnCursorMove(int dx, int dy, uint8_t dir) {
  (void)dir;
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  const InstType iType = (InstType)fmSynthPatch(instIdx).type;

  if (instMidiMapOpen) {
    const int rowCount = instMidiMapRowCount(iType);
    if (dy != 0) {
      instMidiMapCancelLearn();
      instMidiMapClrConfirm = false;
      if (instMidiMapZone == INST_MAP_ZONE_CLR) {
        if (dy > 0 && rowCount > 0) {
          instMidiMapZone = INST_MAP_ZONE_LIST;
          instMidiMapCursor = 0;
          instMidiMapScroll = 0;
        }
      } else {
        if (dy < 0 && instMidiMapCursor <= 0) {
          instMidiMapZone = INST_MAP_ZONE_CLR;
        } else {
          instMidiMapCursor = constrain(instMidiMapCursor + dy, 0, max(0, rowCount - 1));
          syncInstMidiMapScroll(rowCount);
        }
      }
    }
    if (dx != 0) {
      instMidiMapClrConfirm = false;
      if (instMidiMapZone == INST_MAP_ZONE_LIST) {
        instMidiMapCol = constrain(instMidiMapCol + dx, 0, 3);
      }
    }
    uiForceRedraw();
    return;
  }

  const bool isSmp = (iType == InstType::Sampler);

  int maxRow = instEditRowCount() - 1;
  if (dy != 0) {
    if (isSmp && fmEditRow == SMP_ROW_KEYS) {
      samplerSelectedKey[instIdx] = (uint8_t)constrain(fmEditCol, 0, SAMPLER_NUM_KEYS - 1);
    }
    fmEditRow = constrain(fmEditRow + dy, 0, maxRow);
    syncInstEditScroll();
    int maxCol = fmRowColCount(fmEditRow) - 1;
    if (isSmp && fmEditRow == SMP_ROW_KEYS) {
      fmEditCol = constrain((int)samplerSelectedKey[instIdx], 0, maxCol);
    } else {
      fmEditCol = constrain(fmEditCol, 0, maxCol);
    }
  }
  if (dx != 0) {
    int maxCol = fmRowColCount(fmEditRow) - 1;
    fmEditCol = constrain(fmEditCol + dx, 0, maxCol);
    if (isSmp && fmEditRow == SMP_ROW_KEYS) {
      samplerSelectedKey[instIdx] = (uint8_t)fmEditCol;
    }
  }
  uiForceRedraw();
}

FLASHMEM static void instEditOnOptAdjust(int dx, int dy, int delta) {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  FmPatch &p = fmSynthPatch(instIdx);
  const InstType iType = (InstType)p.type;

  if (instMidiMapOpen) {
    instMidiMapCancelLearn();
    instMidiMapClrConfirm = false;
    if (instMidiMapZone == INST_MAP_ZONE_LIST) {
      const int rowCount = instMidiMapRowCount(iType);
      syncInstMidiMapScroll(rowCount);
      const int slot = instMidiMapRowToSlot(iType, instMidiMapCursor);
      if (instMidiMapCol == 0) {
        instMidiMapStepChannel(instIdx, slot, delta);
      } else if (instMidiMapCol == 1) {
        int ccStep = (dx != 0) ? dx : (dy * 10);
        instMidiMapStepCc(instIdx, slot, ccStep);
      }
    }
    uiForceRedraw();
    return;
  }

  const InstEngineOps *ops = instEngineForType(iType);
  const int genBase = instGenBaseRow();
  int step = (dx != 0) ? dx : (dy * 5);

  if (fmEditRow == FM_ROW_HEADER) {
    if (dx != 0) {
      fmEditCol = constrain(fmEditCol + dx, 0, INST_HDR_COL_COUNT - 1);
    }
  } else if (fmEditRow == genBase + INST_GEN_OFF_AMP) {
    int cur = (int)getEnvField(p.amp, fmEditCol);
    setEnvField(p.amp, fmEditCol, (uint8_t)constrain(cur + step, 0, (int)INST_ENV_MAX));
    fmSynthRefreshEnvelopeRates(instIdx);
    if (iType == InstType::SoundFont && fmEditCol != INST_ENV_AMT) {
      sf2RefreshLivePatchParams(instIdx);
    }
    saveSessionWhenIdle();
  } else if (fmEditRow == genBase + INST_GEN_OFF_FILTER) {
    if (fmEditCol == INST_FLT_COL_TYPE) {
      int nextType = ((int)instGetFilterType(instIdx) + delta + NUM_INST_FILTER_TYPES) % NUM_INST_FILTER_TYPES;
      instSetFilterType(instIdx, nextType);
    } else if (fmEditCol == INST_FLT_COL_CUT) {
      instSetFilterCutoff(instIdx, (int)instGetFilterCutoff(instIdx) + step);
    } else if (fmEditCol == INST_FLT_COL_RES) {
      instSetFilterRes(instIdx, (int)instGetFilterRes(instIdx) + step);
    }
    saveSessionWhenIdle();
  } else if (fmEditRow == genBase + INST_GEN_OFF_FLT_ENV) {
    int cur = (int)getEnvField(p.flt, fmEditCol);
    setEnvField(p.flt, fmEditCol, (uint8_t)constrain(cur + step, 0, (int)INST_ENV_MAX));
    fmSynthRefreshEnvelopeRates(instIdx);
    saveSessionWhenIdle();
  } else if (fmEditRow == genBase + INST_GEN_OFF_FX) {
    int cur = (int)getInstFxColVal(instIdx, p, fmEditCol);
    setInstFxColVal(instIdx, p, fmEditCol, (uint8_t)constrain(cur + step, 0, (int)INST_FX_MAX));
    saveSessionWhenIdle();
  } else if (fmEditRow == genBase + INST_GEN_OFF_LEVEL) {
    int cur = (int)instPatchLevel(p);
    setInstPatchLevel(p, (uint8_t)constrain(cur + step, 0, (int)VOLUME_MAX));
    saveSessionWhenIdle();
  } else if (iType == InstType::Sampler) {
    if (fmEditRow == SMP_ROW_PRESS) {
      p.algorithm = (uint8_t)(((int)p.algorithm + delta + NUM_SAMPLER_PRESS_MODES) % NUM_SAMPLER_PRESS_MODES);
      saveSessionWhenIdle();
    } else if (fmEditRow == SMP_ROW_KEYS) {
      int octDir = (dx != 0) ? dx : dy;
      fmEditCol = constrain(fmEditCol + octDir * 12, 0, SAMPLER_NUM_KEYS - 1);
      samplerSelectedKey[instIdx] = (uint8_t)fmEditCol;
    }
  } else if (iType == InstType::SoundFont) {
    if (fmEditRow == 2) {
      int pStep = (dx != 0) ? dx : (dy * 10);
      if (sf2StepPreset(instIdx, pStep)) {
        syncInstEditScroll();
        fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
        saveSessionWhenIdle();
      }
    } else if (fmEditRow == 3) {
      if (ops && ops->adjustMainCell) {
        ops->adjustMainCell(p, 2, fmEditCol, dx, dy, delta, step);
      }
      if (fmEditCol == 4) {
        sf2RefreshLivePatchParams(instIdx);
      }
      saveSessionWhenIdle();
    } else if (fmEditRow >= 4 && fmEditRow < genBase) {
      const int pRows = sf2PresetModRowCount(instIdx);
      const bool isPresetSec = (fmEditRow < 4 + pRows);
      const int subRow = isPresetSec ? (fmEditRow - 4) : (fmEditRow - (4 + pRows));
      const int modIdx = subRow * SF2_MOD_COLS_PER_ROW + fmEditCol;
      if (sf2AdjustModCell(instIdx, isPresetSec, modIdx, step)) {
        saveSessionWhenIdle();
      }
    }
  } else if (iType == InstType::PhaseDist || iType == InstType::NoiseDrone) {
    int opIdx = fmEditRow - 1;
    if (ops && ops->adjustMainCell) {
      ops->adjustMainCell(p, opIdx, fmEditCol, dx, dy, delta, step);
    }
    saveSessionWhenIdle();
  } else if (fmEditRow == FM_ROW_ALGO) {
    p.algorithm = (uint8_t)(((int)p.algorithm + delta + NUM_FM_ALGOS) % NUM_FM_ALGOS);
    saveSessionWhenIdle();
  } else {
    int opIdx = (fmEditRow == FM_ROW_OP1_MAIN) ? 0 : 1;
    if (ops && ops->adjustMainCell) {
      ops->adjustMainCell(p, opIdx, fmEditCol, dx, dy, delta, step);
    }
    saveSessionWhenIdle();
  }
  uiForceRedraw();
}

FLASHMEM static void instEditOnEditPress(bool shiftHeld) {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  FmPatch &p = fmSynthPatch(instIdx);
  const InstType iType = (InstType)p.type;

  if (instMidiMapOpen) {
    const int rowCount = instMidiMapRowCount(iType);
    syncInstMidiMapScroll(rowCount);
    const int slot = instMidiMapRowToSlot(iType, instMidiMapCursor);

    if (instMidiMapZone == INST_MAP_ZONE_CLR) {
      instMidiMapCancelLearn();
      if (activeInstMidiMapClrConfirm()) {
        instMidiMapClrConfirm = false;
        instMidiMapClearInst(instIdx);
        uiShowToast("INST MAPS CLEARED");
      } else {
        instMidiMapClrConfirm = true;
        instMidiMapClrConfirmUntilMs = millis() + 3000u;
        uiShowToast("CLR INST MAPS? EDIT AGAIN", 3000);
      }
      uiForceRedraw();
      return;
    }

    if (instMidiMapZone == INST_MAP_ZONE_LIST && slot >= 0) {
      if (instMidiMapCol == 0) {
        instMidiMapCancelLearn();
        instMidiMapClrConfirm = false;
        instMidiMapStepChannel(instIdx, slot, 1);
      } else if (instMidiMapCol == 1) {
        instMidiMapCancelLearn();
        instMidiMapClrConfirm = false;
        instMidiMapStepCc(instIdx, slot, 1);
      } else if (instMidiMapCol == 2) {
        instMidiMapClrConfirm = false;
        if (instMidiMapIsLearning() &&
            instMidiMapLearningInst() == instIdx &&
            instMidiMapLearningSlot() == slot) {
          instMidiMapCancelLearn();
          uiShowToast("LEARN CANCELLED");
        } else {
          instMidiMapStartLearn(instIdx, slot);
          uiShowToast("SEND MIDI CC...");
        }
      } else if (instMidiMapCol == 3) {
        instMidiMapCancelLearn();
        instMidiMapClrConfirm = false;
        instMidiMapClearSlot(instIdx, slot);
        uiShowToast("MAPPING CLEARED");
      }
      uiForceRedraw();
    }
    return;
  }

  if (fmEditRow == FM_ROW_HEADER) {
    if (fmEditCol == INST_HDR_NAME) {
      openInstrumentKeyboard(instIdx, shiftHeld);
      inputSwallowModalKeys();
    } else if (fmEditCol == INST_HDR_LOAD) {
      openInstBrowser(instIdx);
      inputSwallowModalKeys();
      uiForceRedraw();
    } else if (fmEditCol == INST_HDR_SAVE_TO) {
      openInstSaveToModal();
    }
    return;
  } else if (iType == InstType::Sampler && fmEditRow < SMP_ROW_AMP) {
    if (fmEditRow == SMP_ROW_PRESS) {
      p.algorithm = (uint8_t)(((int)p.algorithm + 1) % NUM_SAMPLER_PRESS_MODES);
      saveSessionWhenIdle();
      uiForceRedraw();
      return;
    }
    if (fmEditRow == SMP_ROW_KEYS) {
      int keyIdx = constrain(fmEditCol, 0, SAMPLER_NUM_KEYS - 1);
      samplerSelectedKey[instIdx] = (uint8_t)keyIdx;
      if (shiftHeld) {
        openSamplerKeyModal(instIdx, keyIdx);
      }
      uiForceRedraw();
      return;
    }
  } else if (iType == InstType::SoundFont && (fmEditRow == 1 || fmEditRow == 2)) {
    if (fmEditRow == 1) {
      openSf2FileBrowser(instIdx);
    } else if (!sf2HasFile(instIdx) || !openSf2PresetBrowser(instIdx)) {
      openSf2FileBrowser(instIdx);
    }
    inputSwallowModalKeys();
    uiForceRedraw();
    return;
  } else if (iType == InstType::Fm2Op && fmEditRow == FM_ROW_ALGO) {
    p.algorithm = (uint8_t)(((int)p.algorithm + 1) % NUM_FM_ALGOS);
    saveSessionWhenIdle();
    uiForceRedraw();
  } else if (!shiftHeld && fmEditRow == instGenBaseRow() + INST_GEN_OFF_FILTER && fmEditCol == INST_FLT_COL_TYPE) {
    instSetFilterType(instIdx, ((int)instGetFilterType(instIdx) + 1) % NUM_INST_FILTER_TYPES);
    saveSessionWhenIdle();
    uiForceRedraw();
  } else if (!shiftHeld && fmEditRow == instGenBaseRow() + INST_GEN_OFF_FX && fmEditCol == INST_FX_DFB) {
    cycleDelaySubdiv(bpm);
    saveSessionWhenIdle();
    uiShowToast(delaySubdivToastLabel());
    uiForceRedraw();
  }
}

FLASHMEM static void instEditOnResetParam() {
  const int instIdx = constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  FmPatch &p = fmSynthPatch(instIdx);
  InstType iType = (InstType)p.type;

  if (instMidiMapOpen) {
    const int rowCount = instMidiMapRowCount(iType);
    syncInstMidiMapScroll(rowCount);
    const int slot = instMidiMapRowToSlot(iType, instMidiMapCursor);
    instMidiMapCancelLearn();
    instMidiMapClrConfirm = false;
    if (instMidiMapZone == INST_MAP_ZONE_LIST && slot >= 0) {
      instMidiMapClearSlot(instIdx, slot);
      uiShowToast("MAPPING CLEARED");
    }
    uiForceRedraw();
    return;
  }

  const InstEngineOps *ops = instEngineForType(iType);
  const FmPatch &def = fmSynthDefaultPatch(iType);
  const int genBase = instGenBaseRow();

  if (fmEditRow == FM_ROW_HEADER) {
    if (fmEditCol != INST_HDR_LOAD) {
      return;
    }
    fmSynthResetToDefault(instIdx, true);
    if (iType == InstType::SoundFont) {
      syncInstEditScroll();
    }
    char toast[32];
    snprintf(toast, sizeof(toast), "%s INIT", instTypeName(iType));
    uiShowToast(toast);
  } else if (fmEditRow == genBase + INST_GEN_OFF_AMP) {
    setEnvField(p.amp, fmEditCol, getEnvField(def.amp, fmEditCol));
    fmSynthRefreshEnvelopeRates(instIdx);
    if (iType == InstType::SoundFont && fmEditCol != INST_ENV_AMT) {
      sf2RefreshLivePatchParams(instIdx);
    }
  } else if (fmEditRow == genBase + INST_GEN_OFF_FILTER) {
    const InstFilterParams defFlt = defaultInstFilterForType(iType);
    if (fmEditCol == INST_FLT_COL_TYPE) {
      instSetFilterType(instIdx, (int)defFlt.type);
    } else if (fmEditCol == INST_FLT_COL_CUT) {
      instSetFilterCutoff(instIdx, (int)defFlt.cutoff);
    } else if (fmEditCol == INST_FLT_COL_RES) {
      instSetFilterRes(instIdx, (int)defFlt.res);
    }
  } else if (fmEditRow == genBase + INST_GEN_OFF_FLT_ENV) {
    setEnvField(p.flt, fmEditCol, getEnvField(def.flt, fmEditCol));
    fmSynthRefreshEnvelopeRates(instIdx);
  } else if (fmEditRow == genBase + INST_GEN_OFF_FX) {
    uint8_t defVal = (fmEditCol < INST_FX_TAPE) ? getInstFxColVal(instIdx, def, fmEditCol) : 0u;
    if (fmEditCol == INST_FX_DFB && getInstFxColVal(instIdx, p, fmEditCol) == defVal &&
        getDelaySubdiv() != DLY_SUBDIV_FREE) {
      setDelaySubdiv(DLY_SUBDIV_FREE, bpm);
      uiShowToast(delaySubdivToastLabel());
    } else {
      setInstFxColVal(instIdx, p, fmEditCol, defVal);
    }
  } else if (fmEditRow == genBase + INST_GEN_OFF_LEVEL) {
    setInstPatchLevel(p, instPatchLevel(def));
  } else if (iType == InstType::Sampler) {
    if (fmEditRow == SMP_ROW_PRESS) {
      p.algorithm = (uint8_t)SamplerPressMode::Stop;
    } else if (fmEditRow == SMP_ROW_KEYS) {
      int keyIdx = constrain(fmEditCol, 0, SAMPLER_NUM_KEYS - 1);
      samplerSelectedKey[instIdx] = (uint8_t)keyIdx;
      if (samplerHasSample(instIdx, keyIdx)) {
        openSamplerKeyClearModal(instIdx, keyIdx);
        return;
      }
      bool clearedPad = samplerClearKey6Pad(instIdx, keyIdx);
      bool hadChoke = (samplerGetKeyChokeGroup(instIdx, keyIdx) > 0u);
      if (hadChoke) {
        samplerSetKeyChokeGroup(instIdx, keyIdx, 0u);
      }
      uiShowToast(clearedPad ? "6-SMPLR CLEARED" : (hadChoke ? "CHOKE CLEARED" : "SAMPLE CLEARED"));
    }
  } else if (iType == InstType::SoundFont) {
    if (fmEditRow == 1) {
      if (sf2HasFile(instIdx)) {
        sf2UnloadFile(instIdx);
        syncInstEditScroll();
        fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
        uiShowToast("SF2 UNLOADED");
      }
    } else if (fmEditRow == 2) {
      if (sf2HasFile(instIdx)) {
        sf2SelectPresetByIndex(instIdx, 0);
        syncInstEditScroll();
        fmEditCol = constrain(fmEditCol, 0, fmRowColCount(fmEditRow) - 1);
        uiShowToast("PRESET RESET");
      }
    } else if (fmEditRow == 3) {
      if (ops && ops->resetMainCell) {
        ops->resetMainCell(p, def, 2, fmEditCol);
      }
      if (fmEditCol == 4) {
        sf2RefreshLivePatchParams(instIdx);
      }
    } else if (fmEditRow >= 4 && fmEditRow < genBase) {
      const int pRows = sf2PresetModRowCount(instIdx);
      const bool isPresetSec = (fmEditRow < 4 + pRows);
      const int subRow = isPresetSec ? (fmEditRow - 4) : (fmEditRow - (4 + pRows));
      const int modIdx = subRow * SF2_MOD_COLS_PER_ROW + fmEditCol;
      sf2ResetModCell(instIdx, isPresetSec, modIdx);
    }
  } else if (iType == InstType::PhaseDist || iType == InstType::NoiseDrone) {
    int opIdx = fmEditRow - 1;
    if (ops && ops->resetMainCell) {
      ops->resetMainCell(p, def, opIdx, fmEditCol);
    }
  } else if (fmEditRow == FM_ROW_ALGO) {
    p.algorithm = def.algorithm;
  } else {
    int opIdx = (fmEditRow == FM_ROW_OP1_MAIN) ? 0 : 1;
    if (ops && ops->resetMainCell) {
      ops->resetMainCell(p, def, opIdx, fmEditCol);
    }
  }
  saveSessionWhenIdle();
  uiForceRedraw();
}

PROGMEM static const PageOps INST_EDIT_PAGE_OPS = {
  Page::InstrumentEdit,
  instEditHeaderTitle,
  instEditOnEnter,
  instEditInvalidateCache,
  instEditDrawPage,
  instEditOnShiftNavigate,
  instEditOnCursorMove,
  instEditOnOptAdjust,
  instEditOnEditPress,
  instEditOnResetParam
};

FLASHMEM const PageOps &pageInstrumentEditOps() {
  return INST_EDIT_PAGE_OPS;
}
