// ui_help.h — Context-specific on-device user guide & scrollable help overlay
#pragma once
#include <stdint.h>

enum HelpPageId : uint8_t {
  HELP_PAGE_GLOBAL      = 0,
  HELP_PAGE_TUNER       = 1,
  HELP_PAGE_TRANSPORT   = 2,
  HELP_PAGE_AUDIO       = 3,
  HELP_PAGE_MIDI        = 4,
  HELP_PAGE_INSTRUMENT  = 5,
  HELP_PAGE_CHORD_INPUT = 6,
  HELP_PAGE_PIANO_ROLL  = 7,
  HELP_PAGE_MASTER      = 8,
  HELP_PAGE_COUNT       = 9
};

bool isHelpOverlayOpen();
void openHelpOverlayForCurrentContext();
void closeHelpOverlay();

// Scroll vertically (dy: -1 = up, +1 = down) or switch pages (dx: -1 = prev, +1 = next, clamped)
void helpOverlayScroll(int dy);
void helpOverlaySwitchPage(int dx);

void invalidateHelpOverlayCache();
void drawHelpOverlay(bool full);
