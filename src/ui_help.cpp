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
    "0|SHIFT+PLAY - cycle playhead: zero, punch/loop start, punch/loop end, song end\n"
    "0|OPT+U/D - navigate and snap playhead by beat\n"
    "0|OPT+L/R - navigate playhead by milliseconds\n"
    "0|(SHIFT+)OPT - cancel action, exit page\n"
    "0|SHIFT+L - cancel action, exit page\n"
    "0|U+D+L+R - opens context help\n";

PROGMEM static const char HELP_TITLE_TUNER[] = "TUNER";
PROGMEM static const char HELP_BODY_TUNER[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SOURCE box: select LINE IN, USB IN, TRACK 1..8, or MASTER OUT\n"
    "0|A4 REF box (400..480 Hz, C4 = 60): tunes Tuner and all internal instruments for the song\n"
    "1|EDIT+L/R - adjust by 0.1 Hz (EDIT+U/D by 1.0 Hz)\n"
    "1|OPT+EDIT - reset back to 440.0 Hz\n"
    "0|SHIFT+EDIT - match A4 REF to locked SOURCE audio pitch\n"
    "0|LIVE/MUTE box: tap EDIT to mute output for silent tuning\n";

PROGMEM static const char HELP_TITLE_TRANSPORT[] = "TRANSPORT";
PROGMEM static const char HELP_BODY_TRANSPORT[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+U/D - on AUDIO and MIDI pages moves between top transport area and tracks before changing pages (U/D moves within top area)\n"
    "0|top time/bar row: EDIT+U/D/L/R steps field, SHIFT+EDIT seeks IN/OUT, OPT+EDIT zeroes/snaps field\n"
    "0|tap EDIT - 4+ taps on BPM sets tap tempo\n"
    "0|2xOPT - on IN/OUT or BPM/MET/CIN row toggles between punch/loop IN/OUT and BPM/MET/CIN\n"
    "1|tap OPT - on IN/OUT toggles Time vs Bar.Beat display (Bar.Beat windows rescale with BPM)\n"
    "1|OPT+U/D/L/R - scrubs playhead, then SHIFT+EDIT sets IN or OUT to playhead\n"
    "0|on record button: EDIT arms last track, SHIFT+EDIT toggles punch, OPT+EDIT disarms all\n"
    "0|on << and >> buttons: hold EDIT scrubs ms, tap OPT steps 1/32 bar, SHIFT+EDIT seeks IN/OUT\n"
    "0|on play button:\n"
    "1|SHIFT+EDIT - cycle speed mode (RATIO 0.25x, SEMI +/-12st, FINE +/-50c)\n"
    "1|EDIT+U/D - set forward (U) or reverse (D) direction\n"
    "1|EDIT+L/R - change speed/pitch (armed rec supports +/-0.5x, +/-1.0x, +/-2.0x)\n"
    "1|OPT+EDIT - reset to 1.00x forward RATIO playback\n";

PROGMEM static const char HELP_TITLE_AUDIO[] = "AUDIO";
PROGMEM static const char HELP_BODY_AUDIO[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+U/D - navigates cursor between tracks and top transport area (or down to MASTER)\n"
    "0|2xOPT - change timeline zoom (except on VOL/BAL and info strip)\n"
    "0|2xOPT - on VOL/BAL cycles track FX (DRV/CHR, DLY/DFB, RVB/TAP, COMP)\n"
    "1|tap EDIT - on DFB (subdiv) cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)\n"
    "1|tap EDIT - on TAP (WRN/STD) cycles tape oxide mode (CHROME, WORN 4-TRK, STUDIO)\n"
    "1|OPT+EDIT - on DFB or TAP resets % to OFF, then resets FREE or CHROME\n"
    "0|2xSHIFT - invoke CHORD/NOTE input tool (defaults to 6-DUB tape dub macros)\n"
    "0|on track header (01..08): EDIT cycles arm/overdub (and mono L/R/LR on 05..08), SHIFT+EDIT toggles punch\n"
    "0|on SRC / TRG boxes: select input/stem/bus source and threshold auto-start\n"
    "0|on VOL / BAL(PAN) boxes:\n"
    "1|EDIT on VOL - toggle SOLO (SHIFT+EDIT toggles MUTED)\n"
    "1|EDIT on BAL/PAN - center balance/pan\n"
    "0|on track waveform box:\n"
    "1|EDIT - cycle arm/overdub (and mono L/R/LR on 05..08); SHIFT+EDIT cycles with punch on\n"
    "1|OPT+EDIT - UNDO/REDO last recording pass, CLEAR track, or quick seek/punch/loop\n"
    "1|SHIFT+OPT - start track editor selection, then:\n"
    "2|OPT - toggle start/end point (use top bar, OPT+U/D/L/R, or SHIFT+EDIT to match punch/loop)\n"
    "2|SHIFT+OPT - confirm region and open edit menu (OPT cancels)\n"
    "2|REV / CLR / CROP / TRIM and EXPORT / LOAD AUDIO CLIP (PLAY previews WAV)\n"
    "2|BOUNCE TO SAMPLER - bounces/chops region (1, 4, 8, 16 keys, DRY/WET/MIX) to Sampler\n"
    "2|if COPY/CUT chosen: EDIT picks destination track, set start point, EDIT opens PASTE / PASTE REV\n";

PROGMEM static const char HELP_TITLE_MIDI[] = "MIDI";
PROGMEM static const char HELP_BODY_MIDI[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+U/D - navigates cursor between tracks and top transport area (or down to MASTER)\n"
    "0|2xOPT - change timeline zoom (except on info strip)\n"
    "0|2xEDIT - on track waveform to open piano roll editor\n"
    "0|2xSHIFT - invoke CHORD/NOTE input tool\n"
    "0|on track header (01..08): EDIT cycles arm/overdub, SHIFT+EDIT toggles punch\n"
    "0|on TRG box: EDIT toggles MIDI note-triggered recording start\n"
    "0|on IN / OUT boxes:\n"
    "1|EDIT on IN - toggle SOLO (SHIFT+EDIT toggles MUTED)\n"
    "1|EDIT on OUT - cycle OFF, C01..C16, I01..I08 (SHIFT+EDIT on I01..I08 jumps to Instrument)\n"
    "0|on track waveform box:\n"
    "1|EDIT - cycle arm/overdub; SHIFT+EDIT cycles with punch on\n"
    "1|OPT+EDIT - CLEAR (ALL, NOTES, CC/PB) or quick seek/punch/loop\n"
    "1|SHIFT+OPT - start track editor selection, then:\n"
    "2|OPT - toggle start/end point (use top bar, OPT+U/D/L/R, or SHIFT+EDIT to match punch/loop)\n"
    "2|SHIFT+OPT - confirm region and open edit menu (OPT cancels)\n"
    "2|QUANTIZE - live-audition modal (GRID w/ 1/8T & 1/16T, STRENGTH, SWING)\n"
    "2|GENERATE / MUTATE / HUMANIZE - live loop audition (PLAY), SEED/REROLL/APPLY (OPT restores)\n"
    "2|CROP / TRIM, CLR (NOTES, CC/PB, ALL), EXPORT / LOAD MIDI CLIP (.mid)\n"
    "2|BOUNCE TO SAMPLER - renders/chops MIDI region (1, 4, 8, 16 keys) directly to Sampler\n"
    "2|if COPY/CUT chosen: EDIT picks destination track, set start point, EDIT confirms PASTE\n";

PROGMEM static const char HELP_TITLE_INSTRUMENT[] = "INSTRUMENT";
PROGMEM static const char HELP_BODY_INSTRUMENT[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+R/L - flip between instrument MIDI learn assignments and edit views\n"
    "0|2xSHIFT - invoke CHORD/NOTE input tool\n"
    "0|on LOAD button: hold OPT (INIT?), then OPT+EDIT resets instrument\n"
    "0|Currently available instruments:\n"
    "1|2-OP FM\n"
    "1|PHASE DIST\n"
    "1|SAMPLER\n"
    "2|keys C2..B5 (C4 = 60), SHIFT+EDIT on key for CHOKE groups (OFF, 1..4)\n"
    "1|NOISE TEXTURE DRONE\n"
    "1|SOUNDFONT\n"
    "0|FILTER section: LP/HP type, CUT (0 closed..100 open), and RES (0..100)\n"
    "0|tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)\n";

PROGMEM static const char HELP_TITLE_CHORD_INPUT[] = "CHORD/NOTE INPUT";
PROGMEM static const char HELP_BODY_CHORD_INPUT[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|2xSHIFT - toggle between PLAY and SETUP views\n"
    "0|COMPASS mode: maps keys combo to all 7 chord degrees\n"
    "0|6-CHORD mode: maps keys to chord degrees\n"
    "0|6-NOTE mode: maps keys to scale notes\n"
    "0|6-SMPLR mode: maps keys to sampler instr\n"
    "0|6-DUB mode: tape dub macros (L:stutter, U:delay, R:wash, D:distort, OPT:radio, EDT:brake, SHIFT:intense)\n"
    "0|COMPASS, 6-CHORD play modes:\n"
    "1|hold SHIFT - common borrowed chords from parallel keys\n"
    "1|PLAY+U/D - changes chord voicings\n"
    "1|PLAY+L/R - changes chord inversions and turn off v.lead\n"
    "1|PLAY+OPT - turns on v.lead and resets v.lead back to home position\n";

PROGMEM static const char HELP_TITLE_PIANO_ROLL[] = "PIANO ROLL EDITOR";
PROGMEM static const char HELP_BODY_PIANO_ROLL[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|SHIFT+OPT - close piano roll editor\n"
    "0|U/D/L/R - move cursor (SHIFT+L/R jumps beat/bar, SHIFT+U/D jumps 5 semitones, 2xOPT zooms)\n"
    "0|EDIT - start note/chord placement (or 1-press stamp & advance when STP is active)\n"
    "1|L/R - change length (hold SHIFT for beat steps), U/D - pitch, SHIFT+U/D - velocity\n"
    "1|EDIT confirms placement, OPT+EDIT cancels and restores note\n"
    "0|if cursor on existing note:\n"
    "1|EDIT - pick up to resize/re-pitch, OPT+EDIT - delete note\n"
    "1|SHIFT+EDIT - toggle note in multiselection\n"
    "2|EDIT+U/D/L/R moves selection, SHIFT+EDIT on empty space pastes copy, OPT+EDIT deletes selection, tap OPT clears selection\n"
    "0|OPT+U/D - step cursor in-scale, OPT+L - toggle bass note, OPT+R - toggle extended note\n"
    "0|PLAY+U/D - cycle chord voicings, PLAY+L/R - cycle chord inversions\n"
    "0|2xSHIFT - toggle top quick bar (KEY, SCALE, CHD, STP):\n"
    "1|STP supports OFF, straight, and triplet grids (1/16T, 1/8T, 1/4T) plus external MIDI step input\n"
    "0|on empty space (no selection): OPT+EDIT resets chord/voicing to single-note entry\n"
    "0|top MSG row (above G9):\n"
    "1|EDIT - open MIDI message overlay (SHIFT+EDIT sends row), OPT+EDIT - clear cell\n";

PROGMEM static const char HELP_TITLE_MASTER[] = "MASTER";
PROGMEM static const char HELP_BODY_MASTER[] =
    "0|[see also pg1 GLOBAL help]\n"
    "0|2xOPT - in track columns toggles between AUDIO and MIDI tracks\n"
    "0|on track VOL / IN box:\n"
    "1|EDIT - toggle track SOLO on/off\n"
    "1|SHIFT+EDIT - toggle track MUTED on/off\n"
    "0|EDIT+L/R - in the M and S boxes will toggle all tracks in the direction pressed\n"
    "0|2xOPT - in bottom FX/EQ row will toggle between FX/EQ\n"
    "0|SHIFT+EDIT - in bottom FX/EQ row bypasses all Master FX or EQ\n"
    "0|tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4), OPT+EDIT resets % then FREE\n"
    "0|tap EDIT - on TAPE cycles oxide mode (CHROME, WORN 4-TRK, STUDIO), OPT+EDIT resets % then CHROME\n"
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

  const bool topTransportHelpFree =
      !trackEditIsActive() && !isClearTrackModalOpen() && !isClearTrackModalRevealing() &&
      !isMidiClipBrowserOpen() && !isMidiGenModalOpen() && !isBounceSamplerModalOpen();
  if (topTransportHelpFree) {
    if ((pg == Page::Audio && isTopAreaRow(audioRow)) ||
        (pg == Page::Midi && isTopAreaRow(midiRow)) ||
        (pg == Page::Master && (masterRow == HEADER_ROW || masterRow == MASTER_ROW_INFO ||
                                masterRow == MASTER_ROW_TRANSPORT))) {
      return HELP_PAGE_TRANSPORT;
    }
  }

  if (pg == Page::Audio)          return HELP_PAGE_AUDIO;
  if (pg == Page::Midi)           return HELP_PAGE_MIDI;
  if (pg == Page::Instruments || pg == Page::InstrumentType || pg == Page::InstrumentEdit) return HELP_PAGE_INSTRUMENT;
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
