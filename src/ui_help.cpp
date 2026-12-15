// ui_help.cpp — Flash-resident context-specific user guide & scrollable help overlay
#include "ui_help.h"
#include "pages.h"
#include "page_midi.h"
#include "page_song_settings.h"
#include "midi_perf.h"
#include "midi_gen.h"
#include "track_edit.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>

// ============================================================================
// PROGMEM Help Page Titles & Structured Multi-Line Bodies (0 bytes in DTCM)
// Format per line: "<indent 0..3>|<item text>\n"
// ============================================================================

PROGMEM static const char HELP_TITLE_GLOBAL[] = "GLOBAL";
PROGMEM static const char HELP_BODY_GLOBAL[] =
    "0|SHIFT+U/D/L/R - navigate through pages\n"
    "0|EDIT+U/D/L/R - change value\n"
    "0|tap EDIT - when on a toggle button toggles on/off\n"
    "0|OPT+EDIT - resets value to default or off\n"
    "0|PLAY - start/stop playback\n"
    "0|SHIFT+PLAY - cycle playhead: zero, punch/loop start, end\n"
    "0|OPT+U/D - navigate and snap playhead by beat\n"
    "0|OPT+L/R - navigate playhead by milliseconds\n"
    "0|(SHIFT+)OPT - cancel action, exit page\n"
    "0|SHIFT+L - cancel action, exit page\n"
    "0|U+D+L+R - opens context help\n";

PROGMEM static const char HELP_TITLE_TUNER[] = "TUNER";
PROGMEM static const char HELP_BODY_TUNER[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|in A4 REF box:\n"
    "1|SHIFT+EDIT - uses SOURCE audio to set new reference pitch\n"
    "1|OPT+EDIT - reset back to 440 Hz\n";

PROGMEM static const char HELP_TITLE_TRANSPORT[] = "TRANSPORT";
PROGMEM static const char HELP_BODY_TRANSPORT[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+U/D - when on AUDIO and MIDI pages first navigates cursor through main page area\n"
    "0|tap EDIT - 4+ taps on BPM to set to tap tempo\n"
    "0|2xOPT - when on BPM/MET/CNT toggles between this and punch/loop times\n"
    "0|SHIFT+EDIT - on record button toggles punch in\n"
    "0|OPT+U/D/L/R - on punch/loop times scrubs playhead, then SHIFT+EDIT to set IN/OUT point\n"
    "0|SHIFT+EDIT - on << and >> buttons to seek playhead to punch/loop in and out points\n"
    "0|SHIFT+EDIT - on play button cycles speed mode (RATIO 0.25x, SEMI +/-12st, FINE +/-50c)\n"
    "0|EDIT+U/D - on play button flips forward and reverse direction\n"
    "0|EDIT+L/R - on play button changes speed/pitch (armed rec supports +/-0.5x, +/-1.0x, +/-2.0x)\n"
    "0|OPT+EDIT - on play button resets to 1.0x fwrd playback\n"
    "0|Bar/Beat punch/loop windows rescale automatically with BPM (set TIME SIGNATURE, VARISPEED LINK, and TAPE MOTOR in Song Settings)\n";

PROGMEM static const char HELP_TITLE_AUDIO[] = "AUDIO";
PROGMEM static const char HELP_BODY_AUDIO[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+U/D - navigates cursor first to top and bottom transport bars before moving pages\n"
    "0|2xOPT - change timeline zoom (except when noted)\n"
    "0|2xOPT - on VOL/BAL cycles through track FX\n"
    "1|tap EDIT - on DFB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)\n"
    "1|tap EDIT - on TAP cycles tape oxide mode (CHROME, WORN 4-TRK, STUDIO)\n"
    "0|2xSHIFT - invoke CHORD/NOTE input tool (defaults to 6-DUB tape dub macros)\n"
    "0|SHIFT+EDIT - on track header box will toggle punch recording on/off\n"
    "0|on VOL box:\n"
    "1|EDIT - toggle track SOLO on/off\n"
    "1|SHIFT+EDIT - toggle track MUTED on/off\n"
    "0|on track waveform box:\n"
    "1|EDIT - toggle arm recording on/off\n"
    "1|SHIFT+EDIT - toggle punch+arm recording on/off\n"
    "1|OPT+EDIT - undo/redo last audio pass or clear track\n"
    "1|SHIFT+OPT - start track editor selection. then:\n"
    "2|OPT - toggle between defining start/end points\n"
    "2|when selecting start/end - use cursor in top timeline bar to define point\n"
    "2|when selecting start/end - OPT+U/D/L/R can be used for ms and beat adjustment\n"
    "2|when selecting start/end - SHIFT+EDIT set highlight region to match punch/loop window\n"
    "2|then SHIFT+OPT to confirm region and open track edit options\n"
    "2|OPT - at any point after this cancels operation\n"
    "2|QUANTIZE - opens live-audition modal (GRID, STRENGTH, SWING)\n"
    "2|BOUNCE TO SAMPLER - bounces/slices region (1, 4, 8, 16 keys) directly to Sampler\n"
    "2|if COPY/CUT chosen:\n"
    "3|use EDIT to select destination track\n"
    "3|then define start point\n"
    "3|then EDIT again to confirm\n";

PROGMEM static const char HELP_TITLE_MIDI[] = "MIDI";
PROGMEM static const char HELP_BODY_MIDI[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+U/D - navigates cursor first to top and bottom transport bars before moving pages\n"
    "0|2xOPT - change timeline zoom (except when noted)\n"
    "0|2xEDIT - on track waveform to invoke piano roll editor\n"
    "0|2xSHIFT - invoke CHORD/NOTE input tool\n"
    "0|SHIFT+EDIT - on track header box will toggle punch recording on/off\n"
    "0|on IN box:\n"
    "1|EDIT - toggle track SOLO on/off\n"
    "1|SHIFT+EDIT - toggle track MUTED on/off\n"
    "0|on track waveform box:\n"
    "1|EDIT - toggle arm recording on/off\n"
    "1|SHIFT+EDIT - toggle punch+arm recording on/off\n"
    "1|SHIFT+OPT - start track editor selection. then:\n"
    "2|OPT - toggle between defining start/end points\n"
    "2|when selecting start/end - use cursor in top timeline bar to define point\n"
    "2|when selecting start/end - OPT+U/D/L/R can be used for ms and beat adjustment\n"
    "2|when selecting start/end - SHIFT+EDIT set highlight region to match punch/loop window\n"
    "2|then SHIFT+OPT to confirm region and open track edit options\n"
    "2|OPT - at any point after this cancels operation\n"
    "2|QUANTIZE - opens live-audition modal (GRID, STRENGTH, SWING)\n"
    "2|-> SMPLR - bounces/slices MIDI region (1, 4, 8, 16 keys) directly to Sampler\n"
    "2|if COPY/CUT chosen:\n"
    "3|use EDIT to select destination track\n"
    "3|then define start point\n"
    "3|then EDIT again to confirm\n";

PROGMEM static const char HELP_TITLE_INSTRUMENT[] = "INSTRUMENT";
PROGMEM static const char HELP_BODY_INSTRUMENT[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+R/L - flip between instrument MIDI learn assignments and edit views\n"
    "0|2xSHIFT - invoke CHORD/NOTE input tool\n"
    "0|Currently available instruments:\n"
    "1|2-OP FM\n"
    "1|PHASE DIST\n"
    "1|SAMPLER\n"
    "2|keys C2..B5 (C4 = 60); SHIFT+EDIT on key for CHOKE groups (OFF, 1..4)\n"
    "1|NOISE TEXTURE DRONE\n"
    "1|SOUNDFONT\n"
    "0|tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)\n";

PROGMEM static const char HELP_TITLE_CHORD_INPUT[] = "CHORD/NOTE INPUT";
PROGMEM static const char HELP_BODY_CHORD_INPUT[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|2xSHIFT - toggle between PLAY and SETUP views\n"
    "0|COMPASS mode: maps keys combo to all 7 chord degrees\n"
    "0|6-CHORD mode: maps keys to chord degrees\n"
    "0|6-NOTE mode: maps keys to scale notes\n"
    "0|6-SMPLR mode: maps keys to sampler instr\n"
    "0|6-DUB mode: momentary tape dub macros (L:stutter, U:dub dly, R:verb wash, D:flutter, OPT:radio EQ, EDT:brake; SHIFT:intense)\n"
    "0|COMPASS, 6-CHORD play modes:\n"
    "1|hold SHIFT - common borrowed chords from parallel keys\n"
    "1|PLAY+U/D - changes chord voicings\n"
    "1|PLAY+L/R - changes chord inversions and turn off v.lead\n"
    "1|PLAY+OPT - turns on v.lead and resets v.lead back to home position\n";

PROGMEM static const char HELP_TITLE_PIANO_ROLL[] = "PIANO ROLL EDITOR";
PROGMEM static const char HELP_BODY_PIANO_ROLL[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|U/D/L/R - navigate cursor across grid\n"
    "0|EDIT - start note placement\n"
    "1|L/R - change note length (hold SHIFT for larger adjustments)\n"
    "1|U/D - change note pitch\n"
    "1|SHIFT+U/D - change note velocity\n"
    "1|EDIT again to confirm note placement\n"
    "0|if cursor on existing note:\n"
    "1|EDIT - allow changing note length and pitch\n"
    "1|OPT+EDIT - delete note\n"
    "1|SHIFT+EDIT - add note to multiselection\n"
    "2|EDIT+U/D/L/R - change all notes pitch and position\n"
    "0|OPT+U/D - cycle through chord degrees\n"
    "0|OPT+L - toggle bass note on/off\n"
    "0|OPT+R - toggle extended note on/off\n"
    "0|PLAY+U/D - cycle through chord voicings\n"
    "0|PLAY+L/R - cycle through chord inversions\n"
    "0|2xSHIFT - open top quick bar\n"
    "1|STP supports straight and triplet grids (1/16T, 1/8T, 1/4T)\n"
    "0|if cursor on empty space:\n"
    "1|OPT+EDIT - reset all chord/voicings to single note entry\n";

PROGMEM static const char HELP_TITLE_MASTER[] = "MASTER";
PROGMEM static const char HELP_BODY_MASTER[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|2xOPT - in track columns toggles between AUDIO and MIDI tracks\n"
    "0|on track VOL / IN box:\n"
    "1|EDIT - toggle track SOLO on/off\n"
    "1|SHIFT+EDIT - toggle track MUTED on/off\n"
    "0|EDIT+L/R - in the M and S boxes will toggle all tracks in the direction pressed\n"
    "0|2xOPT - in bottom FX/EQ row will toggle between FX/EQ\n"
    "0|tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4); OPT+EDIT resets % then FREE\n"
    "0|tap EDIT - on TAPE cycles oxide mode (CHROME, WORN 4-TRK, STUDIO); OPT+EDIT resets % then CHROME\n"
    "0|2xSHIFT - invoke 6-DUB momentary tape dub macros\n";

struct HelpPageDef {
  const char *title;
  const char *body;
  bool isMidiAccent;
};

PROGMEM static const HelpPageDef HELP_PAGES[HELP_PAGE_COUNT] = {
  {HELP_TITLE_GLOBAL,      HELP_BODY_GLOBAL,      false},
  {HELP_TITLE_TUNER,       HELP_BODY_TUNER,       false},
  {HELP_TITLE_TRANSPORT,   HELP_BODY_TRANSPORT,   false},
  {HELP_TITLE_AUDIO,       HELP_BODY_AUDIO,       false},
  {HELP_TITLE_MIDI,        HELP_BODY_MIDI,        true},
  {HELP_TITLE_INSTRUMENT,  HELP_BODY_INSTRUMENT,  true},
  {HELP_TITLE_CHORD_INPUT, HELP_BODY_CHORD_INPUT, true},
  {HELP_TITLE_PIANO_ROLL,  HELP_BODY_PIANO_ROLL,  true},
  {HELP_TITLE_MASTER,      HELP_BODY_MASTER,      false}
};

// ============================================================================
// Layout Constants & Compact Runtime State
// ============================================================================
constexpr int HELP_X            = SX(6);
constexpr int HELP_W            = SX(308);
constexpr int HELP_BANNER_Y     = SY(26);
constexpr int HELP_BANNER_H     = SY(22);
constexpr int HELP_BOX_Y        = SY(50);
constexpr int HELP_CAP_H        = SY(3);
constexpr int HELP_ROW_H        = SY(15);
constexpr int HELP_VISIBLE_ROWS = 12;

static bool helpActive = false;
static uint8_t helpPageIndex = 0;
static int16_t helpScrollRow = 0;
static int16_t helpTotalRows = 0;

static uint64_t prevHelpBannerKey = 0;
static uint64_t prevHelpViewKey = 0;
static uint64_t prevHelpRowKey[HELP_VISIBLE_ROWS] = {};

struct HelpVisRow {
  const char *itemBase;
  uint16_t relStart;
  uint16_t relLen;
  uint16_t accentEnd;
  uint16_t dimStart;
  uint16_t dimEnd;
  uint8_t indent;
  bool isContinuation;
  bool isSectionHeader;
};

FLASHMEM static inline int helpBulletX(int lvl) {
  return PX + SX(5) + lvl * SX(10);
}

FLASHMEM static inline int helpFirstLineX(int lvl) {
  return helpBulletX(lvl) + SX(6);
}

FLASHMEM static inline int helpWrapLineX(int lvl) {
  return helpFirstLineX(lvl) + SX(8);
}

FLASHMEM static inline int helpMaxTextRight() {
  return HELP_W - PX - SX(8);
}

FLASHMEM static inline int helpCharPx(char c) {
  const Glyph *g = glyphFor(c);
  return g ? (glyphWidth(*g) * FONT_SCALE) : 0;
}

FLASHMEM static void analyzeItemPrefix(const char *s, int itemLen,
                                       uint16_t &outAccentEnd,
                                       uint16_t &outDimStart,
                                       uint16_t &outDimEnd,
                                       bool &outIsSectionHdr) {
  outAccentEnd = 0;
  outDimStart = 0;
  outDimEnd = 0;
  outIsSectionHdr = false;

  // 1. Check for " - " key/condition separator
  for (int i = 0; i + 2 < itemLen; i++) {
    if (s[i] == ' ' && s[i + 1] == '-' && s[i + 2] == ' ') {
      outAccentEnd = (uint16_t)i;
      outDimStart = (uint16_t)i;
      outDimEnd = (uint16_t)(i + 3);
      return;
    }
  }

  // 2. Check for trailing ':' section/context header (e.g. "in A4 REF box:")
  if (itemLen > 0 && s[itemLen - 1] == ':') {
    outAccentEnd = (uint16_t)itemLen;
    outDimStart = (uint16_t)itemLen;
    outDimEnd = (uint16_t)itemLen;
    outIsSectionHdr = true;
    return;
  }

  // 3. Check for inline ": " mode prefix (e.g. "COMPASS mode: maps keys...")
  for (int i = 0; i + 1 < itemLen; i++) {
    if (s[i] == ':' && s[i + 1] == ' ') {
      outAccentEnd = (uint16_t)(i + 1);
      outDimStart = (uint16_t)(i + 1);
      outDimEnd = (uint16_t)(i + 1);
      return;
    }
  }
}

// Single-pass streaming word-wrapper over a PROGMEM help page body.
// Returns total wrapped visual row count, and optionally populates `outVis[0..maxVis-1]`
// starting at `scrollStart`.
FLASHMEM static int layoutHelpBody(const char *body, int scrollStart,
                                   HelpVisRow *outVis, int maxVis) {
  if (outVis && maxVis > 0) {
    memset(outVis, 0, (size_t)maxVis * sizeof(HelpVisRow));
  }
  if (!body) return 0;

  const int maxRight = helpMaxTextRight();
  int totalLines = 0;
  const char *p = body;

  while (*p != '\0') {
    int lvl = 0;
    if (p[0] >= '0' && p[0] <= '3' && p[1] == '|') {
      lvl = p[0] - '0';
      p += 2;
    }

    const char *itemStart = p;
    while (*p != '\0' && *p != '\n') {
      p++;
    }
    const int itemLen = (int)(p - itemStart);
    if (*p == '\n') {
      p++;
    }
    if (itemLen <= 0) continue;

    uint16_t accentEnd = 0, dimStart = 0, dimEnd = 0;
    bool isSectionHdr = false;
    analyzeItemPrefix(itemStart, itemLen, accentEnd, dimStart, dimEnd, isSectionHdr);

    int pos = 0;
    bool isCont = false;
    while (pos < itemLen) {
      if (isCont) {
        while (pos < itemLen && itemStart[pos] == ' ') pos++;
        if (pos >= itemLen) break;
      }

      const int startX = isCont ? helpWrapLineX(lvl) : helpFirstLineX(lvl);
      const int availW = max(SX(40), maxRight - startX);

      int curW = 0;
      bool anyGlyph = false;
      int lastSpace = -1;
      int fitChars = 0;

      for (int i = pos; i < itemLen; i++) {
        const char ch = itemStart[i];
        if (ch == ' ' && i > pos) {
          lastSpace = i;
        }
        const int gw = helpCharPx(ch);
        const int nextW = curW + (anyGlyph ? FONT_GAP : 0) + gw;
        if (nextW > availW) {
          break;
        }
        curW = nextW;
        anyGlyph = true;
        fitChars = (i - pos) + 1;
      }

      int lineEnd = itemLen;
      if (pos + fitChars < itemLen) {
        if (lastSpace > pos) {
          lineEnd = lastSpace;
        } else {
          lineEnd = pos + max(1, fitChars);
        }
      }

      int drawLen = lineEnd - pos;
      while (drawLen > 0 && itemStart[pos + drawLen - 1] == ' ') {
        drawLen--;
      }

      if (outVis && totalLines >= scrollStart && (totalLines - scrollStart) < maxVis) {
        HelpVisRow &vr = outVis[totalLines - scrollStart];
        vr.itemBase = itemStart;
        vr.relStart = (uint16_t)pos;
        vr.relLen = (uint16_t)drawLen;
        vr.accentEnd = accentEnd;
        vr.dimStart = dimStart;
        vr.dimEnd = dimEnd;
        vr.indent = (uint8_t)lvl;
        vr.isContinuation = isCont;
        vr.isSectionHeader = isSectionHdr;
      }

      totalLines++;
      pos = lineEnd;
      while (pos < itemLen && itemStart[pos] == ' ') {
        pos++;
      }
      isCont = true;
    }
  }

  return totalLines;
}

FLASHMEM static void selectHelpPageInternal(uint8_t idx) {
  helpPageIndex = (uint8_t)constrain((int)idx, 0, (int)HELP_PAGE_COUNT - 1);
  helpScrollRow = 0;
  helpTotalRows = (int16_t)layoutHelpBody(HELP_PAGES[helpPageIndex].body, 0, nullptr, 0);
}

// ============================================================================
// Public State & Context Resolution API
// ============================================================================

FLASHMEM bool isHelpOverlayOpen() {
  return helpActive;
}

FLASHMEM static HelpPageId resolveHelpPageForCurrentContext() {
  if (isMidiPerfOverlayOpen()) {
    return HELP_PAGE_CHORD_INPUT;
  }

  const Page pg = currentPage();
  if (pg == Page::Midi && isMidiNoteEditorOpen()) {
    return HELP_PAGE_PIANO_ROLL;
  }
  if (pg == Page::SongSettings && isSongTunerOpen()) {
    return HELP_PAGE_TUNER;
  }

  const bool bottomBarObscured =
      trackEditIsModalOpen() || isClearTrackModalOpen() || isClearTrackModalRevealing() ||
      isMidiClipBrowserOpen() || isMidiGenModalOpen();
  if (!bottomBarObscured) {
    if ((pg == Page::Audio && (audioRow == INFO_ROW || audioRow == TRANSPORT_ROW)) ||
        (pg == Page::Midi && (midiRow == INFO_ROW || midiRow == TRANSPORT_ROW)) ||
        (pg == Page::Master && (masterRow == MASTER_ROW_INFO || masterRow == MASTER_ROW_TRANSPORT))) {
      return HELP_PAGE_TRANSPORT;
    }
  }

  if (pg == Page::Audio)          return HELP_PAGE_AUDIO;
  if (pg == Page::Midi)           return HELP_PAGE_MIDI;
  if (pg == Page::InstrumentEdit) return HELP_PAGE_INSTRUMENT;
  if (pg == Page::Master)         return HELP_PAGE_MASTER;
  return HELP_PAGE_GLOBAL;
}

FLASHMEM void openHelpOverlayForCurrentContext() {
  selectHelpPageInternal((uint8_t)resolveHelpPageForCurrentContext());
  invalidateHelpOverlayCache();
  helpActive = true;
  uiForceRedraw();
}

FLASHMEM void closeHelpOverlay() {
  if (!helpActive) return;
  helpActive = false;
  invalidateHelpOverlayCache();
  uiForceRedraw();
}

FLASHMEM void helpOverlayScroll(int dy) {
  if (!helpActive || dy == 0) return;
  const int maxScroll = max(0, (int)helpTotalRows - HELP_VISIBLE_ROWS);
  const int nextScroll = constrain((int)helpScrollRow + dy, 0, maxScroll);
  if (nextScroll != (int)helpScrollRow) {
    helpScrollRow = (int16_t)nextScroll;
    uiForceRedraw();
  }
}

FLASHMEM void helpOverlaySwitchPage(int dx) {
  if (!helpActive || dx == 0) return;
  const int nextIdx = constrain((int)helpPageIndex + dx, 0, (int)HELP_PAGE_COUNT - 1);
  if (nextIdx != (int)helpPageIndex) {
    selectHelpPageInternal((uint8_t)nextIdx);
    uiForceRedraw();
  }
}

FLASHMEM void invalidateHelpOverlayCache() {
  prevHelpBannerKey = 0;
  prevHelpViewKey = 0;
  memset(prevHelpRowKey, 0, sizeof(prevHelpRowKey));
}

// ============================================================================
// Flicker-Free Surface Renderer
// ============================================================================

FLASHMEM static void drawHelpSpan(Surface &s, int &curX, int y,
                                  const char *base, int spanStart, int spanEnd,
                                  uint16_t color) {
  if (spanEnd <= spanStart) return;
  char buf[72];
  int len = min(spanEnd - spanStart, (int)sizeof(buf) - 1);
  memcpy(buf, base + spanStart, (size_t)len);
  buf[len] = '\0';
  s.drawText(curX, y, buf, color);
  curX += textWidth(buf) + FONT_GAP;
}

FLASHMEM static void drawHelpBoxCap(int y, bool isTop) {
  Surface s(HELP_W, HELP_CAP_H);
  s.fillRect(0, 0, HELP_W, HELP_CAP_H, PANEL);
  s.fillRect(0, 0, PX, HELP_CAP_H, MID);
  s.fillRect(HELP_W - PX, 0, PX, HELP_CAP_H, MID);
  if (isTop) {
    s.fillRect(0, 0, HELP_W, PX, MID);
  } else {
    s.fillRect(0, HELP_CAP_H - PX, HELP_W, PX, MID);
  }
  s.blit(HELP_X, y);
}

FLASHMEM void drawHelpOverlay(bool full) {
  if (!helpActive) return;

  const uint8_t pgIdx = (uint8_t)constrain((int)helpPageIndex, 0, (int)HELP_PAGE_COUNT - 1);
  const HelpPageDef &def = HELP_PAGES[pgIdx];
  const uint16_t accent = def.isMidiAccent ? COLOR_MIDI : ACCENT;

  // 1. Top Help Page Switcher Banner: [ < TITLE >                1/9 ]
  uint64_t bk = hashStr(hashInit(), def.title);
  bk = hashMix(bk, (uint64_t)pgIdx | ((uint64_t)accent << 8));
  if (full || bk != prevHelpBannerKey) {
    prevHelpBannerKey = bk;
    Surface s(HELP_W, HELP_BANNER_H);
    s.drawBox(DARK, accent);

    const int ty = TY(HELP_BANNER_H);
    const uint16_t leftCol  = (pgIdx > 0) ? accent : DIM;
    const uint16_t rightCol = (pgIdx + 1 < HELP_PAGE_COUNT) ? accent : DIM;

    int cx = SX(7);
    s.drawText(cx, ty, "<", leftCol);
    cx += textWidth("<") + SX(5);
    s.drawText(cx, ty, def.title, INK);
    cx += textWidth(def.title) + SX(5);
    s.drawText(cx, ty, ">", rightCol);

    char idxTxt[12];
    snprintf(idxTxt, sizeof(idxTxt), "%u/%u", (unsigned)(pgIdx + 1u), (unsigned)HELP_PAGE_COUNT);
    const int idxW = textWidth(idxTxt);
    s.drawText(HELP_W - SX(7) - idxW, ty, idxTxt, accent);
    s.blit(HELP_X, HELP_BANNER_Y);
    keepStreaming();
  }

  // 2. Top & Bottom Frame Caps on full redraw
  if (full) {
    drawHelpBoxCap(HELP_BOX_Y, true);
    drawHelpBoxCap(HELP_BOX_Y + HELP_CAP_H + HELP_VISIBLE_ROWS * HELP_ROW_H, false);
    prevHelpViewKey = 0;
  }

  // Fast skip on steady-state playback ticks when page & scroll haven't changed
  uint64_t vk = hashMix(hashInit(), (uint64_t)pgIdx | ((uint64_t)(uint16_t)helpScrollRow << 16));
  if (!full && vk == prevHelpViewKey) {
    return;
  }
  prevHelpViewKey = vk;

  // 3. Layout visible rows & compute scrollbar geometry
  HelpVisRow vis[HELP_VISIBLE_ROWS];
  const int totalLines = layoutHelpBody(def.body, (int)helpScrollRow, vis, HELP_VISIBLE_ROWS);
  helpTotalRows = (int16_t)totalLines;
  const int maxScroll = max(0, totalLines - HELP_VISIBLE_ROWS);
  const int scroll = constrain((int)helpScrollRow, 0, maxScroll);
  helpScrollRow = (int16_t)scroll;

  const bool hasScrollbar = (totalLines > HELP_VISIBLE_ROWS);
  const int trackTotalH = HELP_VISIBLE_ROWS * HELP_ROW_H;
  const int sbX = HELP_W - PX - SX(5);
  const int sbW = SX(3);
  int thumbY0 = 0, thumbY1 = 0;
  if (hasScrollbar) {
    const int thumbH = max(SY(14), (trackTotalH * HELP_VISIBLE_ROWS) / max(1, totalLines));
    thumbY0 = ((trackTotalH - thumbH) * scroll) / max(1, maxScroll);
    thumbY1 = thumbY0 + thumbH;
  }

  // 4. Composite each visible row via Surface + keepStreaming()
  for (int r = 0; r < HELP_VISIBLE_ROWS; r++) {
    const HelpVisRow &vr = vis[r];
    const int rowTrackY0 = r * HELP_ROW_H;
    const int rowTrackY1 = rowTrackY0 + HELP_ROW_H;
    const int ov0 = max(rowTrackY0, thumbY0);
    const int ov1 = min(rowTrackY1, thumbY1);
    const int sbLocalY = (hasScrollbar && ov1 > ov0) ? (ov0 - rowTrackY0) : -1;
    const int sbLocalH = (hasScrollbar && ov1 > ov0) ? (ov1 - ov0) : 0;

    uint64_t rk = hashInit();
    if (vr.itemBase && vr.relLen > 0) {
      for (uint16_t i = 0; i < vr.relLen; i++) {
        rk = hashMix(rk, (uint8_t)vr.itemBase[vr.relStart + i]);
      }
      rk = hashMix(rk, (uint64_t)vr.relStart | ((uint64_t)vr.accentEnd << 16) |
                       ((uint64_t)vr.dimStart << 32) | ((uint64_t)vr.dimEnd << 48));
      rk = hashMix(rk, (uint64_t)vr.indent |
                       ((uint64_t)vr.isContinuation << 4) |
                       ((uint64_t)vr.isSectionHeader << 5));
    }
    rk = hashMix(rk, (uint64_t)accent |
                     ((uint64_t)hasScrollbar << 16) |
                     ((uint64_t)(uint16_t)(sbLocalY + 2) << 20) |
                     ((uint64_t)(uint16_t)sbLocalH << 36));

    if (!full && rk == prevHelpRowKey[r]) {
      continue;
    }
    prevHelpRowKey[r] = rk;

    Surface s(HELP_W, HELP_ROW_H);
    s.fillRect(0, 0, HELP_W, HELP_ROW_H, PANEL);
    s.fillRect(0, 0, PX, HELP_ROW_H, MID);
    s.fillRect(HELP_W - PX, 0, PX, HELP_ROW_H, MID);

    if (vr.itemBase && vr.relLen > 0) {
      const int textY = TY(HELP_ROW_H);
      const int lvl = (int)vr.indent;

      if (!vr.isContinuation) {
        const int bx = helpBulletX(lvl);
        const int by = (FONT_SCALE > 1) ? (textY + 4) : (textY + 5);
        const uint16_t bCol = (lvl == 0) ? accent : ((lvl == 1) ? LIGHT : DIM);
        s.fillRect(bx, by, PX, PX, bCol);
      }

      int curX = vr.isContinuation ? helpWrapLineX(lvl) : helpFirstLineX(lvl);
      const int lineStart = (int)vr.relStart;
      const int lineEnd   = lineStart + (int)vr.relLen;
      const int accEnd    = (int)vr.accentEnd;
      const int dmStart   = (int)vr.dimStart;
      const int dmEnd     = (int)vr.dimEnd;
      const uint16_t prefixCol = vr.isSectionHeader ? INK : accent;

      // Span 1: Key combo or section header prefix [0 .. accEnd)
      drawHelpSpan(s, curX, textY, vr.itemBase,
                   lineStart, min(lineEnd, max(lineStart, accEnd)), prefixCol);
      // Span 2: " - " separator [dmStart .. dmEnd)
      drawHelpSpan(s, curX, textY, vr.itemBase,
                   max(lineStart, dmStart), min(lineEnd, max(lineStart, dmEnd)), DIM);
      // Span 3: Description body [dmEnd .. itemLen)
      drawHelpSpan(s, curX, textY, vr.itemBase,
                   max(lineStart, dmEnd), lineEnd, LIGHT);
    }

    if (hasScrollbar) {
      s.fillRect(sbX, 0, sbW, HELP_ROW_H, DARK);
      if (sbLocalH > 0) {
        s.fillRect(sbX, sbLocalY, sbW, sbLocalH, accent);
      }
    }

    s.blit(HELP_X, HELP_BOX_Y + HELP_CAP_H + r * HELP_ROW_H);
    keepStreaming();
  }
}
