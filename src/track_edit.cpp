// track_edit.cpp — Modular Track Timeline Region Highlighting & Editing (Audio & MIDI)
#include "track_edit.h"
#include "midi_gen.h"
#include "inst_sampler.h"
#include "pages.h"
#include "page_audio.h"
#include "page_midi.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>

using namespace m8;
using namespace looper;

static TrackEditPhase tePhase = TrackEditPhase::Off;
static Page tePage = Page::Audio;
static int teTrack = 0;
static uint32_t hlStartFrame = 0;
static uint32_t hlEndFrame = 0;
static bool editingEnd = false;
static int teMenuCursor = TE_OP_SET_PUNCH;
static int teGenCursor = TE_OP_GENERATE;
static int teBottomCursor = TE_OP_COPY;
static int teAudioEditCursor = TE_OP_REV;
static int teMidiCropTrimCursor = TE_OP_CROP;
static int teClearCursor = TE_OP_CLR_NOTES;
static int teClipIoCursor = TE_OP_LOAD_CLIP;
static char teHdrTitleBuf[12] = "";

// Clipboard state for COPY / CUT -> PASTE workflow (backed by SD temp files)
static bool clipValid = false;
static bool clipIsCut = false;
static Page clipPage = Page::Audio;
static int clipSourceTrack = 0;
static uint32_t clipStartFrame = 0;
static uint32_t clipEndFrame = 0;

// Reveal timer (hides overlay briefly to show duplicate events, then brings overlay back)
static constexpr uint32_t DUPL_REVEAL_MS = 420;
static uint32_t duplRevealUntilMs = 0;
static int revealReturnCursor = TE_OP_DUPL;

// Overlay dirty-check cache keys (up to 8 visual rows)
static constexpr int TE_MAX_VIS_ROWS = 8;
static uint64_t prevTeBannerKey = 0;
static uint64_t prevTeRowKey[TE_MAX_VIS_ROWS] = {};
static uint64_t prevMidiBrowserBannerKey = 0;
static uint64_t prevMidiBrowserRowKey[MIDI_BROWSER_VISIBLE_ROWS] = {};

// Bounce-to-Sampler Modal state (P4.3)
PROGMEM static const uint8_t BOUNCE_SLICE_COUNTS[4] = {1, 4, 8, 16};
static bool bounceModalOpen = false;
static Page bounceSrcPage = Page::Audio;
static int bounceSrcTrack = 0;
static uint32_t bounceStartFrame = 0;
static uint32_t bounceEndFrame = 0;
static int bounceRow = 0;          // 0=SLOT, 1=CHOP+KEY, 2=SRC, 3=BOUNCE/CANCEL
static int bounceCol = 0;          // Row 1: 0=SLICES, 1=START KEY; Row 3: 0=BOUNCE, 1=CANCEL
static int bounceDestInst = 0;     // 0..7 (I01..I08)
static int bounceSliceIdx = 0;     // 0..3 -> 1, 4, 8, 16
static int bounceStartKey = 0;     // 0..47 (C3..B6)
static SamplerBounceSrc bounceSrcMode = SamplerBounceSrc::TrackDry;
static bool bounceConvertConfirm = false;
static uint64_t prevBounceRowKey[5] = {};

FLASHMEM void invalidateBounceSamplerModalCache() {
  memset(prevBounceRowKey, 0, sizeof(prevBounceRowKey));
}

FLASHMEM void invalidateMidiClipBrowserCache() {
  prevMidiBrowserBannerKey = 0;
  memset(prevMidiBrowserRowKey, 0, sizeof(prevMidiBrowserRowKey));
}

FLASHMEM void invalidateTrackEditOverlayCache() {
  prevTeBannerKey = 0;
  memset(prevTeRowKey, 0, sizeof(prevTeRowKey));
  invalidateMidiClipBrowserCache();
  invalidateBounceSamplerModalCache();
}

static constexpr uint32_t ONE_MS_MIN_FRAMES = SAMPLE_RATE_HZ / 1000u; // 44 frames

FLASHMEM static uint32_t framesToRoundedMs(uint32_t frames) {
  return (uint32_t)(((uint64_t)frames * 1000ULL + (SAMPLE_RATE_HZ / 2u)) / SAMPLE_RATE_HZ);
}

FLASHMEM static uint32_t roundedMsToFrames(uint32_t ms) {
  uint32_t f = (uint32_t)(((uint64_t)ms * SAMPLE_RATE_HZ + 500ULL) / 1000ULL);
  return min(f, (uint32_t)MAX_REC_FRAMES);
}

FLASHMEM static uint32_t maxStartOneMsBeforeEnd(uint32_t endFrame) {
  if (endFrame <= ONE_MS_MIN_FRAMES) return 0u;
  uint32_t endMs = framesToRoundedMs(endFrame);
  if (endFrame == roundedMsToFrames(endMs)) {
    return (endMs > 0u) ? roundedMsToFrames(endMs - 1u) : 0u;
  }
  uint32_t cand = endFrame - ONE_MS_MIN_FRAMES;
  if (framesToRoundedMs(cand) >= endMs && endMs > 0u) {
    cand = min(cand, roundedMsToFrames(endMs - 1u));
  }
  return cand;
}

FLASHMEM static uint32_t minEndOneMsAfterStart(uint32_t startFrame) {
  constexpr uint32_t MAX_MS = (uint32_t)MAX_TAPE_SECONDS * 1000u;
  if (startFrame >= (uint32_t)MAX_REC_FRAMES - ONE_MS_MIN_FRAMES) {
    return (uint32_t)MAX_REC_FRAMES;
  }
  uint32_t startMs = framesToRoundedMs(startFrame);
  uint32_t cand = startFrame + ONE_MS_MIN_FRAMES;
  if (startFrame == roundedMsToFrames(startMs)) {
    cand = roundedMsToFrames(min(startMs + 1u, MAX_MS));
  } else if (framesToRoundedMs(cand) <= startMs) {
    cand = max(cand, roundedMsToFrames(min(startMs + 1u, MAX_MS)));
  }
  return constrain(cand, min((uint32_t)MAX_REC_FRAMES, startFrame + 1u), (uint32_t)MAX_REC_FRAMES);
}

FLASHMEM static uint32_t twoBarsAfterFrame(uint32_t frame, bool useBarGrid) {
  uint32_t clamped = min(frame, (uint32_t)MAX_REC_FRAMES - 1u);
  if (useBarGrid) {
    int64_t idx32 = max((int64_t)0, (int64_t)(framesToBeats(clamped, bpm) * 8.0 + 1e-6));
    return max(clamped + 1u, frameForBar32ndIndex(idx32 + (int64_t)songTimeSigSub32PerBar() * 2LL));
  }
  uint32_t twoBars = max(1u, songOneBarFrames(bpm) * 2u);
  return max(clamped + 1u, min((uint32_t)MAX_REC_FRAMES, clamped + twoBars));
}

FLASHMEM static uint32_t twoBarsBeforeFrame(uint32_t frame, bool useBarGrid) {
  uint32_t clamped = constrain(frame, 1u, (uint32_t)MAX_REC_FRAMES);
  if (useBarGrid) {
    int64_t idx32 = max((int64_t)1, (int64_t)(framesToBeats(clamped, bpm) * 8.0 + 1e-6));
    int64_t prev32 = max((int64_t)0, idx32 - (int64_t)songTimeSigSub32PerBar() * 2LL);
    return min(clamped - 1u, frameForBar32ndIndex(prev32));
  }
  uint32_t twoBars = max(1u, songOneBarFrames(bpm) * 2u);
  uint32_t sub = (clamped > twoBars) ? (clamped - twoBars) : 0u;
  return min(clamped - 1u, sub);
}

FLASHMEM static bool isFrameOn32ndGrid(uint32_t frame) {
  int64_t idx32 = max((int64_t)0, (int64_t)(framesToBeats(frame, bpm) * 8.0 + 1e-6));
  uint32_t gf = frameForBar32ndIndex(idx32);
  return (frame <= gf + 1u) && (gf <= frame + 1u);
}

FLASHMEM static void discardClipboard() {
  clipValid = false;
  clipIsCut = false;
  storageRemoveClipboardFiles();
}

FLASHMEM static void placeCursorOnTrackTimeline(Page page, int track) {
  int t = constrain(track, 0, TRACK_ROWS - 1);
  if (page == Page::Midi) {
    midiRow = t;
    midiCell = MID_CELL_WAVE;
    midiRememberTrackCursor();
    syncMidiScroll();
  } else {
    audioRow = t;
    audioCell = AUD_CELL_WAVE;
    audioRememberTrackCursor();
    syncAudioScroll();
  }
}

FLASHMEM static void placeCursorInHeader(Page page) {
  headerCell = constrain(headerCell, 0, HEADER_CELL_COUNT - 1);
  if (page == Page::Midi) {
    midiRow = HEADER_ROW;
  } else {
    audioRow = HEADER_ROW;
  }
}

// ============================================================================
// Modular Track Edit Operation Handlers
// ============================================================================
FLASHMEM static bool opEnabledInActionMenu(const TrackEditContext &ctx) {
  (void)ctx;
  return tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::DuplReveal;
}

FLASHMEM static bool opQuantizeEnabled(const TrackEditContext &ctx) {
  return (ctx.page == Page::Midi) &&
         (tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::DuplReveal);
}

FLASHMEM static bool opCutEnabled(const TrackEditContext &ctx) {
  (void)ctx;
  return (tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::DuplReveal) && !clipValid;
}

FLASHMEM static bool opPasteEnabled(const TrackEditContext &ctx) {
  (void)ctx;
  return (tePhase == TrackEditPhase::PasteMenu) && clipValid;
}

FLASHMEM static void opExecSetPunch(const TrackEditContext &ctx) {
  SongSettings &ps = songSettings();
  ps.punchInFrame = min(ctx.startFrame, (uint32_t)MAX_REC_FRAMES - 1u);
  ps.punchOutFrame = constrain(max(ps.punchInFrame + 1u, ctx.endFrame), 1u, (uint32_t)MAX_REC_FRAMES);
  storageSyncLoopState();
  saveSessionWhenIdle();

  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecQuantize(const TrackEditContext &ctx) {
  if (ctx.page != Page::Midi) return;
  openMidiGenModal(MidiGenKind::Quantize, ctx.track, ctx.startFrame, ctx.endFrame);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void startCopyOrCut(const TrackEditContext &ctx, bool isCut) {
  bool ok = false;
  if (ctx.page == Page::Midi) {
    ok = midiSeqCopyRegionToClip(ctx.track, ctx.startFrame, ctx.endFrame, bpm);
  } else {
    ok = storageCopyAudioRegionToClip(ctx.track, ctx.startFrame, ctx.endFrame);
  }
  if (!ok) {
    uiShowToast("CLIPBOARD ERROR");
    tePhase = TrackEditPhase::Off;
    placeCursorOnTrackTimeline(ctx.page, ctx.track);
    inputSwallowModalKeys();
    uiForceRedraw();
    return;
  }

  clipValid = true;
  clipIsCut = isCut;
  clipPage = ctx.page;
  clipSourceTrack = ctx.track;
  clipStartFrame = ctx.startFrame;
  clipEndFrame = ctx.endFrame;

  tePhase = TrackEditPhase::PickPasteTrack;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecCopy(const TrackEditContext &ctx) {
  startCopyOrCut(ctx, false);
}

FLASHMEM static void opExecCut(const TrackEditContext &ctx) {
  if (clipValid) return;
  startCopyOrCut(ctx, true);
}

FLASHMEM static void execPasteWithDir(const TrackEditContext &ctx, bool reverseAudio) {
  if (!clipValid) return;
  uint32_t clipFrames = (clipEndFrame > clipStartFrame) ? (clipEndFrame - clipStartFrame) : 0u;
  uint32_t pasteFrame = min(ctx.playheadFrame, (uint32_t)MAX_REC_FRAMES - 1u);

  if (clipFrames > 0) {
    if (clipPage == Page::Midi) {
      if (clipIsCut) {
        midiSeqDeleteRegion(clipSourceTrack, clipStartFrame, clipEndFrame, bpm);
      }
      midiSeqPasteClipToTrack(ctx.track, pasteFrame, clipFrames, bpm);
    } else {
      if (clipIsCut) {
        storageDeleteAudioRegion(clipSourceTrack, clipStartFrame, clipEndFrame);
      }
      storagePasteAudioClipToTrack(ctx.track, pasteFrame, clipFrames, reverseAudio);
    }
  }

  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecPaste(const TrackEditContext &ctx) {
  execPasteWithDir(ctx, false);
}

FLASHMEM static void opExecDupl(const TrackEditContext &ctx) {
  uint32_t lenFrames = (ctx.endFrame > ctx.startFrame) ? (ctx.endFrame - ctx.startFrame) : 0u;
  if (lenFrames == 0 || ctx.endFrame >= MAX_REC_FRAMES) {
    return;
  }

  uint32_t destStart = ctx.endFrame;
  uint32_t destEnd = min((uint32_t)MAX_REC_FRAMES, destStart + lenFrames);
  uint32_t actualFrames = destEnd - destStart;
  bool ok = false;

  if (ctx.page == Page::Midi) {
    if (midiSeqCopyRegionToClip(ctx.track, ctx.startFrame, ctx.endFrame, bpm)) {
      ok = midiSeqPasteClipToTrack(ctx.track, destStart, actualFrames, bpm);
    }
  } else {
    if (storageCopyAudioRegionToClip(ctx.track, ctx.startFrame, ctx.endFrame)) {
      ok = storagePasteAudioClipToTrack(ctx.track, destStart, actualFrames);
    }
  }
  storageRemoveClipboardFiles();

  if (ok) {
    hlStartFrame = destStart;
    hlEndFrame = destEnd;
    appSeekTape(destStart);
  }

  teMenuCursor = TE_OP_DUPL;
  revealReturnCursor = TE_OP_DUPL;
  tePhase = TrackEditPhase::DuplReveal;
  duplRevealUntilMs = millis() + DUPL_REVEAL_MS;
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static bool opAudioRevEnabled(const TrackEditContext &ctx) {
  if (ctx.page != Page::Audio) return false;
  if (tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::DuplReveal) return true;
  return (tePhase == TrackEditPhase::PasteMenu) && clipValid && (clipPage == Page::Audio);
}

FLASHMEM static bool opAudioDelEnabled(const TrackEditContext &ctx) {
  return (ctx.page == Page::Audio) &&
         (tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::DuplReveal);
}

FLASHMEM static bool opMidiClearEnabled(const TrackEditContext &ctx) {
  return (ctx.page == Page::Midi) &&
         (tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::DuplReveal);
}

FLASHMEM static void opExecRev(const TrackEditContext &ctx) {
  if (tePhase == TrackEditPhase::PasteMenu) {
    execPasteWithDir(ctx, true);
    return;
  }
  if (ctx.page == Page::Audio && ctx.endFrame > ctx.startFrame) {
    storageReverseAudioRegion(ctx.track, ctx.startFrame, ctx.endFrame);
    if (transport.tapeFrame != ctx.startFrame) {
      appSeekTape(ctx.startFrame);
    }
  }
  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecDel(const TrackEditContext &ctx) {
  if (ctx.endFrame > ctx.startFrame) {
    if (ctx.page == Page::Midi) {
      midiSeqDeleteRegion(ctx.track, ctx.startFrame, ctx.endFrame, bpm, MidiClearMode::All);
    } else {
      storageDeleteAudioRegion(ctx.track, ctx.startFrame, ctx.endFrame);
    }
  }

  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecCrop(const TrackEditContext &ctx) {
  if (ctx.endFrame > ctx.startFrame) {
    if (ctx.page == Page::Midi) {
      midiSeqCropRegion(ctx.track, ctx.startFrame, ctx.endFrame, bpm);
    } else {
      storageCropAudioRegion(ctx.track, ctx.startFrame, ctx.endFrame);
    }
    if (transport.tapeFrame != ctx.startFrame) {
      appSeekTape(ctx.startFrame);
    }
  }

  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecTrim(const TrackEditContext &ctx) {
  if (ctx.endFrame > ctx.startFrame) {
    if (ctx.page == Page::Midi) {
      midiSeqTrimRegion(ctx.track, ctx.startFrame, ctx.endFrame, bpm);
    } else {
      storageTrimAudioRegion(ctx.track, ctx.startFrame, ctx.endFrame);
    }
    if (transport.tapeFrame != ctx.startFrame) {
      appSeekTape(ctx.startFrame);
    }
  }

  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void execMidiClearRegion(const TrackEditContext &ctx, MidiClearMode mode) {
  if (ctx.page == Page::Midi && ctx.endFrame > ctx.startFrame) {
    midiSeqDeleteRegion(ctx.track, ctx.startFrame, ctx.endFrame, bpm, mode);
  }
  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecClrNotes(const TrackEditContext &ctx) {
  execMidiClearRegion(ctx, MidiClearMode::Notes);
}

FLASHMEM static void opExecClrCcPb(const TrackEditContext &ctx) {
  execMidiClearRegion(ctx, MidiClearMode::CcPb);
}

FLASHMEM static void opExecClrAll(const TrackEditContext &ctx) {
  execMidiClearRegion(ctx, MidiClearMode::All);
}

FLASHMEM static void opExecExportClip(const TrackEditContext &ctx) {
  bool ok = false;
  const bool isMidi = (ctx.page == Page::Midi);
  if (ctx.endFrame > ctx.startFrame) {
    if (isMidi) {
      ok = midiSeqExportClipMid(ctx.track, ctx.startFrame, ctx.endFrame, bpm);
    } else if (ctx.page == Page::Audio) {
      ok = storageExportAudioClipWav(ctx.track, ctx.startFrame, ctx.endFrame);
    }
  }
  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(ctx.page, ctx.track);
  uiShowToast(ok ? (isMidi ? "EXPORTED MIDI CLIP" : "EXPORTED AUDIO CLIP") : "CLIP EXPORT FAILED");
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecLoadClip(const TrackEditContext &ctx) {
  if (ctx.page == Page::Midi) {
    openMidiClipBrowser(ctx.track, ctx.startFrame);
  } else if (ctx.page == Page::Audio) {
    openAudioClipBrowser(ctx.track, ctx.startFrame);
  } else {
    return;
  }
  invalidateMidiClipBrowserCache();
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecGenerate(const TrackEditContext &ctx) {
  if (ctx.page != Page::Midi) return;
  openMidiGenModal(MidiGenKind::Generate, ctx.track, ctx.startFrame, ctx.endFrame);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecMutate(const TrackEditContext &ctx) {
  if (ctx.page != Page::Midi) return;
  openMidiGenModal(MidiGenKind::Mutate, ctx.track, ctx.startFrame, ctx.endFrame);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecHumanize(const TrackEditContext &ctx) {
  if (ctx.page != Page::Midi) return;
  openMidiGenModal(MidiGenKind::Humanize, ctx.track, ctx.startFrame, ctx.endFrame);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static bool opBounceSamplerEnabled(const TrackEditContext &ctx) {
  return tePhase == TrackEditPhase::ActionMenu && ctx.endFrame > ctx.startFrame;
}

FLASHMEM static void openBounceSamplerModal(const TrackEditContext &ctx) {
  bounceSrcPage = ctx.page;
  bounceSrcTrack = constrain(ctx.track, 0, TRACK_ROWS - 1);
  bounceStartFrame = ctx.startFrame;
  bounceEndFrame = ctx.endFrame;
  bounceRow = 0;
  bounceCol = 0;
  bounceSliceIdx = 0;
  bounceStartKey = 0;
  bounceConvertConfirm = false;
  bounceSrcMode = (ctx.page == Page::Midi) ? SamplerBounceSrc::TrackWet : SamplerBounceSrc::TrackDry;

  // Smart default slot: first existing Sampler, else first empty slot, else I01
  int pick = -1;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if (!fmSynthIsSlotEmpty(i) && (InstType)fmSynthPatch(i).type == InstType::Sampler) {
      pick = i;
      break;
    }
  }
  if (pick < 0) {
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      if (fmSynthIsSlotEmpty(i)) {
        pick = i;
        break;
      }
    }
  }
  bounceDestInst = (pick >= 0) ? pick : 0;
  bounceModalOpen = true;
  invalidateBounceSamplerModalCache();
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM static void opExecBounceSampler(const TrackEditContext &ctx) {
  if (ctx.endFrame <= ctx.startFrame) return;
  openBounceSamplerModal(ctx);
}

PROGMEM static const TrackEditOpDesc TRACK_EDIT_OPS[TE_OP_COUNT] = {
  {TE_OP_SET_PUNCH,      "SET PUNCH/LOOP REGION", opEnabledInActionMenu,  opExecSetPunch},
  {TE_OP_QUANTIZE,       "QUANTIZE",              opQuantizeEnabled,      opExecQuantize},
  {TE_OP_GENERATE,       "GENERATE",              opQuantizeEnabled,      opExecGenerate},
  {TE_OP_MUTATE,         "MUTATE",                opMidiClearEnabled,     opExecMutate},
  {TE_OP_HUMANIZE,       "HUMANIZE",              opMidiClearEnabled,     opExecHumanize},
  {TE_OP_COPY,           "COPY",                  opEnabledInActionMenu,  opExecCopy},
  {TE_OP_CUT,            "CUT",                   opCutEnabled,           opExecCut},
  {TE_OP_PASTE,          "PASTE",                 opPasteEnabled,         opExecPaste},
  {TE_OP_DUPL,           "DUPL",                  opEnabledInActionMenu,  opExecDupl},
  {TE_OP_REV,            "REV",                   opAudioRevEnabled,      opExecRev},
  {TE_OP_DEL,            "CLR",                   opAudioDelEnabled,      opExecDel},
  {TE_OP_CROP,           "CROP",                  opEnabledInActionMenu,  opExecCrop},
  {TE_OP_TRIM,           "TRIM",                  opEnabledInActionMenu,  opExecTrim},
  {TE_OP_CLR_NOTES,      "CLR NOTES",             opMidiClearEnabled,     opExecClrNotes},
  {TE_OP_CLR_CC_PB,      "CLR CC/PB",             opMidiClearEnabled,     opExecClrCcPb},
  {TE_OP_CLR_ALL,        "CLR ALL",               opMidiClearEnabled,     opExecClrAll},
  {TE_OP_EXPORT_CLIP,    "EXPORT MIDI CLIP",      opEnabledInActionMenu,  opExecExportClip},
  {TE_OP_LOAD_CLIP,      "LOAD MIDI CLIP",        opEnabledInActionMenu,  opExecLoadClip},
  {TE_OP_BOUNCE_SAMPLER, "BOUNCE TO SAMPLER",     opBounceSamplerEnabled, opExecBounceSampler}
};

FLASHMEM static TrackEditContext buildContext() {
  return TrackEditContext{
    tePage,
    teTrack,
    hlStartFrame,
    hlEndFrame,
    transport.tapeFrame
  };
}

// ============================================================================
// Public State Queries & Transitions
// ============================================================================
FLASHMEM TrackEditPhase trackEditPhase() {
  return tePhase;
}

FLASHMEM bool trackEditIsActive() {
  return tePhase != TrackEditPhase::Off;
}

FLASHMEM bool trackEditIsModalOpen() {
  if (isMidiGenModalOpen() || bounceModalOpen) return false;
  return tePhase == TrackEditPhase::ActionMenu || tePhase == TrackEditPhase::PasteMenu;
}

FLASHMEM Page trackEditPage() {
  return tePage;
}

FLASHMEM const char *trackEditHeaderTitle(Page page) {
  if (isMidiGenModalOpen() && page == Page::Midi) {
    return midiGenHeaderTitle();
  }
  if (tePhase == TrackEditPhase::Off || page != tePage) return nullptr;
  char prefix = (page == Page::Midi) ? 'M' : 'A';
  int trkNum = constrain(teTrack + 1, 1, 8);
  switch (tePhase) {
    case TrackEditPhase::SelectRegion:
      snprintf(teHdrTitleBuf, sizeof(teHdrTitleBuf), "%c%d:%s", prefix, trkNum, editingEnd ? "END" : "STRT");
      return teHdrTitleBuf;
    case TrackEditPhase::PickPasteTrack:
      snprintf(teHdrTitleBuf, sizeof(teHdrTitleBuf), "%s:TRK", clipIsCut ? "CUT" : "CPY");
      return teHdrTitleBuf;
    case TrackEditPhase::PickPastePos:
    case TrackEditPhase::PasteMenu:
      snprintf(teHdrTitleBuf, sizeof(teHdrTitleBuf), "%c%d:PAST", prefix, trkNum);
      return teHdrTitleBuf;
    case TrackEditPhase::ActionMenu:
    case TrackEditPhase::DuplReveal:
      snprintf(teHdrTitleBuf, sizeof(teHdrTitleBuf), "%c%d:EDIT", prefix, trkNum);
      return teHdrTitleBuf;
    default:
      return nullptr;
  }
}

FLASHMEM bool trackEditGetHighlight(Page page, int track,
                                    uint32_t &outStartFrame, uint32_t &outEndFrame,
                                    bool &outEditingEnd) {
  if (tePhase == TrackEditPhase::Off || page != tePage) return false;

  if (tePhase == TrackEditPhase::SelectRegion ||
      tePhase == TrackEditPhase::ActionMenu ||
      tePhase == TrackEditPhase::DuplReveal) {
    if (track != teTrack) return false;
    outStartFrame = hlStartFrame;
    outEndFrame = hlEndFrame;
    outEditingEnd = editingEnd;
    return true;
  }

  if (tePhase == TrackEditPhase::PickPasteTrack) {
    if (!clipValid || page != clipPage || track != clipSourceTrack) return false;
    outStartFrame = clipStartFrame;
    outEndFrame = clipEndFrame;
    outEditingEnd = false;
    return true;
  }

  if (tePhase == TrackEditPhase::PickPastePos || tePhase == TrackEditPhase::PasteMenu) {
    if (!clipValid || track != teTrack) return false;
    uint32_t dur = (clipEndFrame > clipStartFrame) ? (clipEndFrame - clipStartFrame) : 1u;
    outStartFrame = min((uint32_t)transport.tapeFrame, (uint32_t)MAX_REC_FRAMES - 1u);
    outEndFrame = min((uint32_t)MAX_REC_FRAMES, outStartFrame + dur);
    outEditingEnd = false;
    return true;
  }

  return false;
}

FLASHMEM void trackEditEnter(Page page, int track) {
  if (page != Page::Audio && page != Page::Midi) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  discardClipboard();

  tePage = page;
  teTrack = constrain(track, 0, TRACK_ROWS - 1);
  hlStartFrame = min((uint32_t)transport.tapeFrame, (uint32_t)MAX_REC_FRAMES - 1u);
  bool onGrid = isFrameOn32ndGrid(hlStartFrame) || (headerCell >= HDR_CELL_BAR);
  hlEndFrame = twoBarsAfterFrame(hlStartFrame, onGrid);
  editingEnd = false;
  tePhase = TrackEditPhase::SelectRegion;

  placeCursorInHeader(page);
  uiShowToast("", 0); // ensure header bar time/bar.beats are visible immediately
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void trackEditToggleEndpoint() {
  if (tePhase != TrackEditPhase::SelectRegion) return;
  editingEnd = !editingEnd;
  appSeekTape(editingEnd ? hlEndFrame : hlStartFrame);
  uiForceRedraw();
}

FLASHMEM void trackEditMatchPunchWindow() {
  if (tePhase != TrackEditPhase::SelectRegion) return;
  const SongSettings &ps = songSettings();
  hlStartFrame = min(ps.punchInFrame, (uint32_t)MAX_REC_FRAMES - 1u);
  hlEndFrame = constrain(max(hlStartFrame + 1u, ps.punchOutFrame), 1u, (uint32_t)MAX_REC_FRAMES);
  appSeekTape(editingEnd ? hlEndFrame : hlStartFrame);
  uiShowToast("", 0);
  uiForceRedraw();
}

FLASHMEM void trackEditOnPlayheadAdjusted() {
  if (tePhase != TrackEditPhase::SelectRegion) return;
  bool barGrid = (headerCell >= HDR_CELL_BAR);
  uint32_t tf = transport.tapeFrame;

  if (timelineZoom == ZOOM_1_BEAT) {
    if (!editingEnd) {
      uint32_t maxStart = maxStartOneMsBeforeEnd(hlEndFrame);
      uint32_t nextStart = min(tf, (uint32_t)MAX_REC_FRAMES - 1u);
      if (nextStart > maxStart) {
        nextStart = maxStart;
        if (transport.tapeFrame != nextStart) {
          appSeekTape(nextStart);
        }
      }
      hlStartFrame = nextStart;
    } else {
      uint32_t minEnd = minEndOneMsAfterStart(hlStartFrame);
      uint32_t nextEnd = constrain(tf, 1u, (uint32_t)MAX_REC_FRAMES);
      if (nextEnd < minEnd) {
        nextEnd = minEnd;
        if (transport.tapeFrame != nextEnd) {
          appSeekTape(nextEnd);
        }
      }
      hlEndFrame = nextEnd;
    }
    uiForceRedraw();
    return;
  }

  if (!editingEnd) {
    uint32_t nextStart = min(tf, (uint32_t)MAX_REC_FRAMES - 1u);
    hlStartFrame = nextStart;
    if (hlStartFrame >= hlEndFrame) {
      hlEndFrame = twoBarsAfterFrame(hlStartFrame, barGrid);
    }
  } else {
    uint32_t nextEnd = constrain(tf, 1u, (uint32_t)MAX_REC_FRAMES);
    hlEndFrame = nextEnd;
    if (hlEndFrame <= hlStartFrame) {
      hlStartFrame = twoBarsBeforeFrame(hlEndFrame, barGrid);
    }
  }
  uiForceRedraw();
}

FLASHMEM void trackEditOpenActionMenu() {
  if (tePhase != TrackEditPhase::SelectRegion && tePhase != TrackEditPhase::DuplReveal) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  tePhase = TrackEditPhase::ActionMenu;
  TrackEditContext ctx = buildContext();
  if (teMenuCursor < 0 || teMenuCursor >= TE_OP_COUNT || !TRACK_EDIT_OPS[teMenuCursor].isEnabled(ctx)) {
    teMenuCursor = TE_OP_SET_PUNCH;
  }
  invalidateTrackEditOverlayCache();
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void trackEditBeginPastePositioning(int targetTrack) {
  if (tePhase != TrackEditPhase::PickPasteTrack || !clipValid) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  teTrack = constrain(targetTrack, 0, TRACK_ROWS - 1);
  tePhase = TrackEditPhase::PickPastePos;
  appSeekTape(clipStartFrame);
  placeCursorInHeader(tePage);
  uiShowToast("", 0);
  uiForceRedraw();
}

FLASHMEM void trackEditOpenPasteMenu() {
  if (tePhase != TrackEditPhase::PickPastePos || !clipValid) return;
  if (transport.mode != TransportMode::Stopped) {
    appStopTransport();
  }
  tePhase = TrackEditPhase::PasteMenu;
  teMenuCursor = TE_OP_PASTE;
  invalidateTrackEditOverlayCache();
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void trackEditCancel() {
  resetMidiGenModal(true);
  closeMidiClipBrowser();
  closeBounceSamplerModal();
  if (tePhase == TrackEditPhase::Off) return;
  Page pg = tePage;
  int trk = teTrack;
  discardClipboard();
  tePhase = TrackEditPhase::Off;
  placeCursorOnTrackTimeline(pg, trk);
  inputSwallowModalKeys();
  uiForceRedraw();
}

FLASHMEM void trackEditReset(bool restorePreview) {
  resetMidiGenModal(restorePreview);
  closeMidiClipBrowser();
  closeBounceSamplerModal();
  discardClipboard();
  tePhase = TrackEditPhase::Off;
  invalidateTrackEditOverlayCache();
}

FLASHMEM void trackEditTick() {
  if (tePhase == TrackEditPhase::DuplReveal) {
    if ((int32_t)(millis() - duplRevealUntilMs) >= 0) {
      tePhase = TrackEditPhase::ActionMenu;
      teMenuCursor = revealReturnCursor;
      invalidateTrackEditOverlayCache();
      uiForceRedraw();
    }
  }
}

FLASHMEM static int pickEnabledClipRowOp(const TrackEditContext &ctx, int preferred) {
  int p = constrain(preferred, (int)TE_OP_COPY, (int)TE_OP_DUPL);
  if (TRACK_EDIT_OPS[p].isEnabled(ctx)) return p;
  for (int op = TE_OP_COPY; op <= TE_OP_DUPL; op++) {
    if (TRACK_EDIT_OPS[op].isEnabled(ctx)) return op;
  }
  return TE_OP_COPY;
}

FLASHMEM void trackEditModalDir(uint8_t dir) {
  if (!trackEditIsModalOpen()) return;
  TrackEditContext ctx = buildContext();
  int cur = constrain(teMenuCursor, 0, TE_OP_COUNT - 1);

  const bool isMidi = (tePage == Page::Midi);
  const int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  const int dy = ((dir & BTN_DOWN) ? 1 : 0) - ((dir & BTN_UP) ? 1 : 0);

  if (tePhase == TrackEditPhase::PasteMenu) {
    if (!isMidi && TRACK_EDIT_OPS[TE_OP_REV].isEnabled(ctx)) {
      int nextCur = teMenuCursor;
      if (dy != 0) {
        nextCur = (cur == TE_OP_PASTE) ? (int)TE_OP_REV : (int)TE_OP_PASTE;
      } else if (dx < 0) {
        nextCur = TE_OP_REV;
      } else if (dx > 0) {
        nextCur = TE_OP_PASTE;
      }
      if (nextCur != teMenuCursor) {
        teMenuCursor = nextCur;
        uiForceRedraw();
      }
    } else {
      teMenuCursor = TE_OP_PASTE;
    }
    return;
  }

  // Vertical navigation between rows:
  //   Row 0: SET PUNCH/LOOP REGION
  //   Row 1 (MIDI only): QUANTIZE (opens live-audition Quantize modal)
  //   Row 2 (MIDI only): GENERATE / MUTATE / HUMANIZE
  //   Row 3 on MIDI / Row 1 on Audio: COPY / CUT / PASTE / DUPL
  //   Row 4 on MIDI ([ CROP ] [ TRIM ]) / Row 2 on Audio ([ REV ] [ CLR ] [ CROP ] [ TRIM ])
  //   Row 5 (MIDI only): CLR NOTES / CLR CC/PB / CLR ALL
  //   Row 6 on MIDI ([ EXPORT MIDI CLIP ] [ LOAD MIDI CLIP ]) / Row 3 on Audio ([ EXPORT AUDIO CLIP ] [ LOAD AUDIO CLIP ])
  if (dy != 0) {
    const int numRows = isMidi ? 7 : 5;
    const int minEditOp = isMidi ? (int)TE_OP_CROP : (int)TE_OP_REV;
    int curRow = 0;
    if (cur == TE_OP_SET_PUNCH) {
      curRow = 0;
    } else if (isMidi && cur == TE_OP_QUANTIZE) {
      curRow = 1;
    } else if (isMidi && cur >= TE_OP_GENERATE && cur <= TE_OP_HUMANIZE) {
      curRow = 2;
    } else if (cur >= TE_OP_COPY && cur <= TE_OP_DUPL) {
      curRow = isMidi ? 3 : 1;
    } else if (cur >= minEditOp && cur <= TE_OP_TRIM) {
      curRow = isMidi ? 4 : 2;
    } else if (isMidi && cur >= TE_OP_CLR_NOTES && cur <= TE_OP_CLR_ALL) {
      curRow = 5;
    } else if (cur == TE_OP_EXPORT_CLIP || cur == TE_OP_LOAD_CLIP || (isMidi && cur == TE_OP_BOUNCE_SAMPLER)) {
      curRow = isMidi ? 6 : 3;
    } else if (!isMidi && cur == TE_OP_BOUNCE_SAMPLER) {
      curRow = 4;
    } else {
      curRow = isMidi ? 3 : 1;
    }
    int nextRow = (curRow + dy + numRows) % numRows;
    int nextCur = cur;
    if (nextRow == 0) {
      nextCur = TE_OP_SET_PUNCH;
    } else if (isMidi && nextRow == 1) {
      nextCur = TE_OP_QUANTIZE;
    } else if (isMidi && nextRow == 2) {
      int pref = constrain(teGenCursor, (int)TE_OP_GENERATE, (int)TE_OP_HUMANIZE);
      nextCur = TRACK_EDIT_OPS[pref].isEnabled(ctx) ? pref : (int)TE_OP_GENERATE;
      teGenCursor = nextCur;
    } else if ((isMidi && nextRow == 3) || (!isMidi && nextRow == 1)) {
      nextCur = pickEnabledClipRowOp(ctx, teBottomCursor);
      teBottomCursor = nextCur;
    } else if (isMidi && nextRow == 4) {
      nextCur = constrain(teMidiCropTrimCursor, (int)TE_OP_CROP, (int)TE_OP_TRIM);
      teMidiCropTrimCursor = nextCur;
    } else if (!isMidi && nextRow == 2) {
      nextCur = constrain(teAudioEditCursor, (int)TE_OP_REV, (int)TE_OP_TRIM);
      teAudioEditCursor = nextCur;
    } else if (isMidi && nextRow == 5) {
      nextCur = constrain(teClearCursor, (int)TE_OP_CLR_NOTES, (int)TE_OP_CLR_ALL);
      teClearCursor = nextCur;
    } else if (!isMidi && nextRow == 4) {
      nextCur = TE_OP_BOUNCE_SAMPLER;
    } else {
      const int maxIoOp = isMidi ? (int)TE_OP_BOUNCE_SAMPLER : (int)TE_OP_LOAD_CLIP;
      int pref = constrain(teClipIoCursor, (int)TE_OP_EXPORT_CLIP, maxIoOp);
      nextCur = TRACK_EDIT_OPS[pref].isEnabled(ctx) ? pref : (int)TE_OP_LOAD_CLIP;
      teClipIoCursor = nextCur;
    }
    if (nextCur != teMenuCursor) {
      teMenuCursor = nextCur;
      uiForceRedraw();
    }
    return;
  }

  // Horizontal navigation within the active row
  if (dx != 0) {
    if (isMidi && cur >= TE_OP_GENERATE && cur <= TE_OP_HUMANIZE) {
      int cand = cur + dx;
      while (cand >= TE_OP_GENERATE && cand <= TE_OP_HUMANIZE) {
        if (TRACK_EDIT_OPS[cand].isEnabled(ctx)) {
          teMenuCursor = cand;
          teGenCursor = cand;
          uiForceRedraw();
          return;
        }
        cand += dx;
      }
      return;
    }
    if (cur >= TE_OP_COPY && cur <= TE_OP_DUPL) {
      int cand = cur + dx;
      while (cand >= TE_OP_COPY && cand <= TE_OP_DUPL) {
        if (TRACK_EDIT_OPS[cand].isEnabled(ctx)) {
          teMenuCursor = cand;
          teBottomCursor = cand;
          uiForceRedraw();
          return;
        }
        cand += dx;
      }
      return;
    }
    const int minEditOp = isMidi ? (int)TE_OP_CROP : (int)TE_OP_REV;
    if (cur >= minEditOp && cur <= TE_OP_TRIM) {
      int nextEditOp = constrain(cur + dx, minEditOp, (int)TE_OP_TRIM);
      if (nextEditOp != teMenuCursor && TRACK_EDIT_OPS[nextEditOp].isEnabled(ctx)) {
        teMenuCursor = nextEditOp;
        if (isMidi) {
          teMidiCropTrimCursor = nextEditOp;
        } else {
          teAudioEditCursor = nextEditOp;
        }
        uiForceRedraw();
      }
      return;
    }
    if (isMidi && cur >= TE_OP_CLR_NOTES && cur <= TE_OP_CLR_ALL) {
      int nextClr = constrain(cur + dx, (int)TE_OP_CLR_NOTES, (int)TE_OP_CLR_ALL);
      if (nextClr != teMenuCursor && TRACK_EDIT_OPS[nextClr].isEnabled(ctx)) {
        teMenuCursor = nextClr;
        teClearCursor = nextClr;
        uiForceRedraw();
      }
      return;
    }
    const int maxIoOp = isMidi ? (int)TE_OP_BOUNCE_SAMPLER : (int)TE_OP_LOAD_CLIP;
    if (cur >= TE_OP_EXPORT_CLIP && cur <= maxIoOp) {
      int cand = constrain(cur + dx, (int)TE_OP_EXPORT_CLIP, maxIoOp);
      if (cand != teMenuCursor && TRACK_EDIT_OPS[cand].isEnabled(ctx)) {
        teMenuCursor = cand;
        teClipIoCursor = cand;
        uiForceRedraw();
      }
      return;
    }
  }
}

FLASHMEM void trackEditModalEditPress() {
  if (tePhase == TrackEditPhase::DuplReveal) {
    if (revealReturnCursor == TE_OP_DUPL) {
      TrackEditContext ctx = buildContext();
      opExecDupl(ctx);
    } else {
      tePhase = TrackEditPhase::ActionMenu;
      teMenuCursor = revealReturnCursor;
      invalidateTrackEditOverlayCache();
      inputSwallowModalKeys();
      uiForceRedraw();
    }
    return;
  }
  if (!trackEditIsModalOpen()) return;
  TrackEditContext ctx = buildContext();
  int cur = constrain(teMenuCursor, 0, TE_OP_COUNT - 1);
  if (cur >= TE_OP_GENERATE && cur <= TE_OP_HUMANIZE) {
    teGenCursor = cur;
  } else if (cur >= TE_OP_COPY && cur <= TE_OP_DUPL) {
    teBottomCursor = cur;
  } else if (ctx.page == Page::Midi && cur >= TE_OP_CROP && cur <= TE_OP_TRIM) {
    teMidiCropTrimCursor = cur;
  } else if (ctx.page != Page::Midi && cur >= TE_OP_REV && cur <= TE_OP_TRIM) {
    if (tePhase != TrackEditPhase::PasteMenu) {
      teAudioEditCursor = cur;
    }
  } else if (cur >= TE_OP_CLR_NOTES && cur <= TE_OP_CLR_ALL) {
    teClearCursor = cur;
  } else if (cur == TE_OP_EXPORT_CLIP || cur == TE_OP_LOAD_CLIP ||
             (ctx.page == Page::Midi && cur == TE_OP_BOUNCE_SAMPLER)) {
    teClipIoCursor = cur;
  }
  const TrackEditOpDesc &op = TRACK_EDIT_OPS[cur];
  if (op.isEnabled(ctx) && op.execute) {
    op.execute(ctx);
  }
}

// ============================================================================
// Track Edit Overlay Rendering (Flicker-Free Surface Strips)
// ============================================================================
FLASHMEM void drawTrackEditOverlay(bool full) {
  if (!trackEditIsModalOpen()) return;

  const bool isMidi = (tePage == Page::Midi);
  const uint16_t pageAccent = isMidi ? COLOR_MIDI : ACCENT;
  const int ovX = SX(8);
  const int ovW = SX(304);
  const int hdrH = isMidi ? SY(18) : SY(22);
  const int rowH = isMidi ? SY(20) : SY(24);
  const int numVisRows = isMidi ? 7 : 5;
  const int totalH = hdrH + numVisRows * rowH;
  const int hdrY = SY(26) + (SY(162) - totalH) / 2;

  TrackEditContext ctx = buildContext();

  // 1. Header Banner Strip
  {
    char hdrTitle[28];
    char trkPrefix = isMidi ? 'M' : 'A';
    int trkNum = constrain(teTrack + 1, 1, 8);
    if (tePhase == TrackEditPhase::PasteMenu) {
      snprintf(hdrTitle, sizeof(hdrTitle), "PASTE -> %s %c%d",
               isMidi ? "MIDI" : "AUDIO", trkPrefix, trkNum);
    } else {
      snprintf(hdrTitle, sizeof(hdrTitle), "%s %c%d TRACK EDIT",
               isMidi ? "MIDI" : "AUDIO", trkPrefix, trkNum);
    }

    uint64_t bk = hashStr(hashInit(), hdrTitle);
    bk = hashMix(bk, (uint64_t)pageAccent | ((uint64_t)tePhase << 16));
    if (full || bk != prevTeBannerKey) {
      prevTeBannerKey = bk;
      Surface s(ovW, hdrH);
      s.fillRect(0, 0, ovW, hdrH, DARK);
      s.fillRect(0, 0, ovW, PX, pageAccent);
      s.fillRect(0, 0, PX, hdrH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, hdrH, pageAccent);
      s.fillRect(PX, hdrH - 1, ovW - 2 * PX, 1, MID);
      int tw = textWidth(hdrTitle);
      s.drawText(max(SX(6), (ovW - tw) / 2), TY(hdrH), hdrTitle, pageAccent);
      s.blit(ovX, hdrY);
    }
  }

  const int px = SX(6);
  const int pw = ovW - 2 * px;
  const int ph = rowH - SY(4);
  const int gap = SX(4);

  // 2. Row 0: [ SET PUNCH REGION ]
  {
    const TrackEditOpDesc &op = TRACK_EDIT_OPS[TE_OP_SET_PUNCH];
    const bool enabled = op.isEnabled(ctx);
    const bool sel = enabled && (teMenuCursor == TE_OP_SET_PUNCH);
    const int ry = hdrY + hdrH;

    uint16_t pillBg = !enabled ? BG : (sel ? pageAccent : PANEL);
    uint16_t pillFg = !enabled ? MID : (sel ? BG : INK);
    uint16_t pillBd = !enabled ? DARK : (sel ? INK : MID);

    uint64_t rk = hashStr(hashInit(), op.label);
    rk = hashMix(rk, (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                     ((uint64_t)pillBd << 32) | ((uint64_t)enabled << 48) |
                     ((uint64_t)sel << 49));
    if (full || rk != prevTeRowKey[0]) {
      prevTeRowKey[0] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);
      const int py = max(1, (rowH - ph) / 2);
      s.drawPill(px, py, pw, ph, op.label, pillFg, pillBg, pillBd);
      s.blit(ovX, ry);
    }
  }

  // 3. Row 1 (MIDI only): [ QUANTIZE ] (opens live-audition Grid / Strength / Swing modal)
  if (isMidi) {
    const TrackEditOpDesc &op = TRACK_EDIT_OPS[TE_OP_QUANTIZE];
    const bool enabled = op.isEnabled(ctx);
    const bool sel = enabled && (teMenuCursor == TE_OP_QUANTIZE);
    const int ry = hdrY + hdrH + rowH;

    uint16_t pillBg = !enabled ? BG : (sel ? pageAccent : PANEL);
    uint16_t pillFg = !enabled ? MID : (sel ? BG : INK);
    uint16_t pillBd = !enabled ? DARK : (sel ? INK : MID);

    uint64_t rk = hashStr(hashInit(), op.label);
    rk = hashMix(rk, (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                     ((uint64_t)pillBd << 32) | ((uint64_t)enabled << 48) |
                     ((uint64_t)sel << 49));
    if (full || rk != prevTeRowKey[1]) {
      prevTeRowKey[1] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);
      const int py = max(1, (rowH - ph) / 2);
      s.drawPill(px, py, pw, ph, op.label, pillFg, pillBg, pillBd);
      s.blit(ovX, ry);
    }
  }

  // 3b. Row 2 (MIDI only): [ GENERATE ] [ MUTATE ] [ HUMANIZE ]
  if (isMidi) {
    const int ryGen = hdrY + hdrH + 2 * rowH;
    const int numCols = 3;
    const int rowColW = (pw - (numCols - 1) * gap) / numCols;

    uint64_t gk = hashInit();
    gk = hashMix(gk, (uint64_t)pageAccent | ((uint64_t)teMenuCursor << 16) | ((uint64_t)tePhase << 24));
    for (int opIdx = TE_OP_GENERATE; opIdx <= TE_OP_HUMANIZE; opIdx++) {
      bool opEn = TRACK_EDIT_OPS[opIdx].isEnabled(ctx);
      bool opSel = opEn && (teMenuCursor == opIdx);
      gk = hashMix(gk, (uint64_t)opIdx | ((uint64_t)opEn << 8) | ((uint64_t)opSel << 9));
    }

    if (full || gk != prevTeRowKey[2]) {
      prevTeRowKey[2] = gk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);

      const int py = max(1, (rowH - ph) / 2);
      for (int col = 0; col < numCols; col++) {
        const int opIdx = TE_OP_GENERATE + col;
        const TrackEditOpDesc &op = TRACK_EDIT_OPS[opIdx];
        const bool opEn = op.isEnabled(ctx);
        const bool opSel = opEn && (teMenuCursor == opIdx);

        uint16_t pBg = !opEn ? BG : (opSel ? pageAccent : PANEL);
        uint16_t pFg = !opEn ? MID : (opSel ? BG : INK);
        uint16_t pBd = !opEn ? DARK : (opSel ? INK : MID);

        const int bx = px + col * (rowColW + gap);
        const int bw = (col == numCols - 1) ? (px + pw - bx) : rowColW;
        s.drawPill(bx, py, bw, ph, op.label, pFg, pBg, pBd);
      }
      s.blit(ovX, ryGen);
    }
  }

  // 4. Row 3 on MIDI / Row 1 on Audio: [ COPY ] [ CUT ] [ PASTE ] [ DUPL ]
  {
    const int visRow = isMidi ? 3 : 1;
    const int ry = hdrY + hdrH + visRow * rowH;
    const int numCols = 4;
    const int maxOp = TE_OP_DUPL;
    const int rowColW = (pw - (numCols - 1) * gap) / numCols;

    uint64_t rk = hashInit();
    rk = hashMix(rk, (uint64_t)pageAccent | ((uint64_t)teMenuCursor << 16) |
                     ((uint64_t)tePhase << 24) | ((uint64_t)isMidi << 32));
    for (int opIdx = TE_OP_COPY; opIdx <= maxOp; opIdx++) {
      bool opEn = TRACK_EDIT_OPS[opIdx].isEnabled(ctx);
      bool opSel = opEn && (teMenuCursor == opIdx);
      rk = hashMix(rk, (uint64_t)opIdx | ((uint64_t)opEn << 8) | ((uint64_t)opSel << 9));
    }

    const int cacheIdx = isMidi ? 3 : 2;
    if (full || rk != prevTeRowKey[cacheIdx]) {
      prevTeRowKey[cacheIdx] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);

      const int py = max(1, (rowH - ph) / 2);
      for (int col = 0; col < numCols; col++) {
        const int opIdx = TE_OP_COPY + col;
        const TrackEditOpDesc &op = TRACK_EDIT_OPS[opIdx];
        const bool opEn = op.isEnabled(ctx);
        const bool opSel = opEn && (teMenuCursor == opIdx);

        uint16_t pBg = !opEn ? BG : (opSel ? pageAccent : PANEL);
        uint16_t pFg = !opEn ? MID : (opSel ? BG : INK);
        uint16_t pBd = !opEn ? DARK : (opSel ? INK : MID);
        if (!isMidi && opSel && opIdx == TE_OP_CUT) {
          pBg = COLOR_WARN;
        }

        const int bx = px + col * (rowColW + gap);
        const int bw = (col == numCols - 1) ? (px + pw - bx) : rowColW;
        s.drawPill(bx, py, bw, ph, op.label, pFg, pBg, pBd);
      }
      s.blit(ovX, ry);
    }
  }

  // 5. Row 4 on MIDI ([ CROP ] [ TRIM ]) / Row 2 on Audio ([ REV / PASTE REV ] [ CLR ] [ CROP ] [ TRIM ])
  {
    const int visRow = isMidi ? 4 : 2;
    const int ry = hdrY + hdrH + visRow * rowH;
    const int numCols = isMidi ? 2 : 4;
    const int firstOp = isMidi ? (int)TE_OP_CROP : (int)TE_OP_REV;
    const int rowColW = (pw - (numCols - 1) * gap) / numCols;

    uint64_t rk = hashInit();
    rk = hashMix(rk, (uint64_t)pageAccent | ((uint64_t)teMenuCursor << 16) |
                     ((uint64_t)tePhase << 24) | ((uint64_t)isMidi << 32));
    for (int col = 0; col < numCols; col++) {
      const int opIdx = firstOp + col;
      bool opEn = TRACK_EDIT_OPS[opIdx].isEnabled(ctx);
      bool opSel = opEn && (teMenuCursor == opIdx);
      rk = hashMix(rk, (uint64_t)opIdx | ((uint64_t)opEn << 8) | ((uint64_t)opSel << 9));
    }

    const int cacheIdx = isMidi ? 4 : 3;
    if (full || rk != prevTeRowKey[cacheIdx]) {
      prevTeRowKey[cacheIdx] = rk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);

      const int py = max(1, (rowH - ph) / 2);
      const int audioRevW = SX(80);
      const int audioRestW = (pw - audioRevW - 3 * gap) / 3;
      int curBx = px;
      for (int col = 0; col < numCols; col++) {
        const int opIdx = firstOp + col;
        const TrackEditOpDesc &op = TRACK_EDIT_OPS[opIdx];
        const bool opEn = op.isEnabled(ctx);
        const bool opSel = opEn && (teMenuCursor == opIdx);
        const char *lbl = (!isMidi && opIdx == TE_OP_REV && tePhase == TrackEditPhase::PasteMenu)
                              ? "PASTE REV"
                              : op.label;

        const uint16_t selCol = (isMidi || opIdx == TE_OP_REV) ? pageAccent : COLOR_WARN;
        uint16_t pBg = !opEn ? BG : (opSel ? selCol : PANEL);
        uint16_t pFg = !opEn ? MID : (opSel ? BG : INK);
        uint16_t pBd = !opEn ? DARK : (opSel ? INK : MID);

        int bx = curBx;
        int bw = (col == numCols - 1) ? (px + pw - bx)
               : isMidi               ? rowColW
               : (col == 0)           ? audioRevW
                                      : audioRestW;
        s.drawPill(bx, py, bw, ph, lbl, pFg, pBg, pBd);
        curBx = bx + bw + gap;
      }
      s.blit(ovX, ry);
    }
  }

  // 6. Row 5 (MIDI only): [ CLR NOTES ] [ CLR CC/PB ] [ CLR ALL ]
  if (isMidi) {
    const int ryClr = hdrY + hdrH + 5 * rowH;
    const int numCols = 3;
    const int rowColW = (pw - (numCols - 1) * gap) / numCols;

    uint64_t clrKey = hashInit();
    clrKey = hashMix(clrKey, (uint64_t)pageAccent | ((uint64_t)teMenuCursor << 16) | ((uint64_t)tePhase << 24));
    for (int opIdx = TE_OP_CLR_NOTES; opIdx <= TE_OP_CLR_ALL; opIdx++) {
      bool opEn = TRACK_EDIT_OPS[opIdx].isEnabled(ctx);
      bool opSel = opEn && (teMenuCursor == opIdx);
      clrKey = hashMix(clrKey, (uint64_t)opIdx | ((uint64_t)opEn << 8) | ((uint64_t)opSel << 9));
    }

    if (full || clrKey != prevTeRowKey[5]) {
      prevTeRowKey[5] = clrKey;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);

      const int py = max(1, (rowH - ph) / 2);
      for (int col = 0; col < numCols; col++) {
        const int opIdx = TE_OP_CLR_NOTES + col;
        const TrackEditOpDesc &op = TRACK_EDIT_OPS[opIdx];
        const bool opEn = op.isEnabled(ctx);
        const bool opSel = opEn && (teMenuCursor == opIdx);

        const uint16_t selCol = isMidi ? pageAccent : COLOR_WARN;
        uint16_t pBg = !opEn ? BG : (opSel ? selCol : PANEL);
        uint16_t pFg = !opEn ? MID : (opSel ? BG : INK);
        uint16_t pBd = !opEn ? DARK : (opSel ? INK : MID);

        const int bx = px + col * (rowColW + gap);
        const int bw = (col == numCols - 1) ? (px + pw - bx) : rowColW;
        s.drawPill(bx, py, bw, ph, op.label, pFg, pBg, pBd);
      }
      s.blit(ovX, ryClr);
    }
  }

  // 7. Clip I/O Row: MIDI Row 6 ([ EXP CLIP ] [ LOAD CLIP ] [ -> SMPLR ]) or Audio Row 3 ([ EXPORT AUDIO CLIP ] [ LOAD AUDIO CLIP ])
  {
    const int ryLoad = hdrY + hdrH + (isMidi ? 6 : 3) * rowH;
    const int numCols = isMidi ? 3 : 2;
    const int rowColW = (pw - (numCols - 1) * gap) / numCols;
    uint64_t ioKey = hashInit();
    ioKey = hashMix(ioKey, (uint64_t)pageAccent | ((uint64_t)teMenuCursor << 16) |
                           ((uint64_t)tePhase << 24) | ((uint64_t)isMidi << 32));
    for (int col = 0; col < numCols; col++) {
      const int opIdx = TE_OP_EXPORT_CLIP + col;
      bool opEn = TRACK_EDIT_OPS[opIdx].isEnabled(ctx);
      bool opSel = opEn && (teMenuCursor == opIdx);
      ioKey = hashMix(ioKey, (uint64_t)opIdx | ((uint64_t)opEn << 8) | ((uint64_t)opSel << 9));
    }
    if (full || ioKey != prevTeRowKey[6]) {
      prevTeRowKey[6] = ioKey;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);
      if (isMidi) {
        s.fillRect(0, rowH - PX, ovW, PX, pageAccent);
      }

      const int py = max(1, (rowH - (isMidi ? PX : 0) - ph) / 2);
      for (int col = 0; col < numCols; col++) {
        const int opIdx = TE_OP_EXPORT_CLIP + col;
        const char *lbl = isMidi
                              ? ((col == 0) ? "EXP CLIP" : (col == 1 ? "LOAD CLIP" : "-> SMPLR"))
                              : ((col == 0) ? "EXPORT AUDIO CLIP" : "LOAD AUDIO CLIP");
        const bool opEn = TRACK_EDIT_OPS[opIdx].isEnabled(ctx);
        const bool opSel = opEn && (teMenuCursor == opIdx);
        uint16_t pBg = !opEn ? BG : (opSel ? pageAccent : PANEL);
        uint16_t pFg = !opEn ? MID : (opSel ? BG : INK);
        uint16_t pBd = !opEn ? DARK : (opSel ? INK : MID);
        const int bx = px + col * (rowColW + gap);
        const int bw = (col == numCols - 1) ? (px + pw - bx) : rowColW;
        s.drawPill(bx, py, bw, ph, lbl, pFg, pBg, pBd);
      }
      s.blit(ovX, ryLoad);
    }
  }

  // 8. Row 4 (Audio only): [ BOUNCE TO SAMPLER ]
  if (!isMidi) {
    const TrackEditOpDesc &op = TRACK_EDIT_OPS[TE_OP_BOUNCE_SAMPLER];
    const bool enabled = op.isEnabled(ctx);
    const bool sel = enabled && (teMenuCursor == TE_OP_BOUNCE_SAMPLER);
    const int ry = hdrY + hdrH + 4 * rowH;

    uint16_t pillBg = !enabled ? BG : (sel ? pageAccent : PANEL);
    uint16_t pillFg = !enabled ? MID : (sel ? BG : INK);
    uint16_t pillBd = !enabled ? DARK : (sel ? INK : MID);

    uint64_t bk = hashMix(hashInit(), (uint64_t)pillBg | ((uint64_t)pillFg << 16) |
                                      ((uint64_t)pillBd << 32) | ((uint64_t)enabled << 48) |
                                      ((uint64_t)sel << 49));
    if (full || bk != prevTeRowKey[7]) {
      prevTeRowKey[7] = bk;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, pageAccent);
      s.fillRect(ovW - PX, 0, PX, rowH, pageAccent);
      s.fillRect(0, rowH - PX, ovW, PX, pageAccent);
      const int py = max(1, (rowH - PX - ph) / 2);
      s.drawPill(px, py, pw, ph, op.label, pillFg, pillBg, pillBd);
      s.blit(ovX, ry);
    }
  }
}

// ============================================================================
// Direct "Bounce Loop to Sampler Key" & 4/8/16 Auto-Chopper Modal (P4.3)
// ============================================================================
FLASHMEM bool isBounceSamplerModalOpen() {
  return bounceModalOpen;
}

FLASHMEM void closeBounceSamplerModal() {
  if (!bounceModalOpen) return;
  bounceModalOpen = false;
  bounceConvertConfirm = false;
  invalidateTrackEditOverlayCache();
  uiForceRedraw();
}

FLASHMEM static void clampBounceStartKey() {
  int slices = (int)BOUNCE_SLICE_COUNTS[constrain(bounceSliceIdx, 0, 3)];
  int maxKey = max(0, SAMPLER_NUM_KEYS - slices);
  if (bounceStartKey > maxKey) bounceStartKey = maxKey;
  if (bounceStartKey < 0) bounceStartKey = 0;
}

FLASHMEM void bounceSamplerModalDir(uint8_t dir) {
  if (!bounceModalOpen) return;
  const int dx = ((dir & BTN_RIGHT) ? 1 : 0) - ((dir & BTN_LEFT) ? 1 : 0);
  const int dy = ((dir & BTN_DOWN) ? 1 : 0) - ((dir & BTN_UP) ? 1 : 0);
  bounceConvertConfirm = false;
  if (dy != 0) {
    bounceRow = (bounceRow + dy + 4) % 4;
    if (bounceRow == 1 || bounceRow == 3) {
      bounceCol = constrain(bounceCol, 0, 1);
    } else {
      bounceCol = 0;
    }
    uiForceRedraw();
    return;
  }
  if (dx != 0) {
    if (bounceRow == 1 || bounceRow == 3) {
      bounceCol = (bounceCol + dx + 2) % 2;
      uiForceRedraw();
    } else {
      bounceSamplerModalAdjust(dx, 0);
    }
  }
}

FLASHMEM void bounceSamplerModalAdjust(int dx, int dy) {
  if (!bounceModalOpen) return;
  int delta = (dx != 0) ? dx : dy;
  if (delta == 0) return;
  bounceConvertConfirm = false;
  if (bounceRow == 0) {
    bounceDestInst = (bounceDestInst + delta + NUM_INSTRUMENTS) % NUM_INSTRUMENTS;
  } else if (bounceRow == 1) {
    if (bounceCol == 0) {
      bounceSliceIdx = (bounceSliceIdx + delta + 4) % 4;
      clampBounceStartKey();
    } else {
      int slices = (int)BOUNCE_SLICE_COUNTS[constrain(bounceSliceIdx, 0, 3)];
      int maxKey = max(0, SAMPLER_NUM_KEYS - slices);
      int step = (dy != 0) ? (dy * 12) : dx;
      bounceStartKey = constrain(bounceStartKey + step, 0, maxKey);
    }
  } else if (bounceRow == 2) {
    if (bounceSrcPage == Page::Midi) {
      bounceSrcMode = (bounceSrcMode == SamplerBounceSrc::TrackWet)
                          ? SamplerBounceSrc::FullMix
                          : SamplerBounceSrc::TrackWet;
    } else {
      int next = ((int)bounceSrcMode + delta + 3) % 3;
      bounceSrcMode = (SamplerBounceSrc)next;
    }
  } else {
    bounceCol = (bounceCol + delta + 2) % 2;
  }
  uiForceRedraw();
}

FLASHMEM void bounceSamplerModalConfirm() {
  if (!bounceModalOpen) return;
  if (bounceRow == 0 || bounceRow == 1 || bounceRow == 2) {
    bounceSamplerModalAdjust(1, 0);
    return;
  }
  if (bounceCol == 1) {
    closeBounceSamplerModal();
    inputSwallowModalKeys();
    return;
  }

  // Row 3 Col 0: [ BOUNCE ] — ask "SURE?" once if converting a populated non-Sampler slot
  bool willConvert = !fmSynthIsSlotEmpty(bounceDestInst) &&
                     ((InstType)fmSynthPatch(bounceDestInst).type != InstType::Sampler);
  if (willConvert && !bounceConvertConfirm) {
    bounceConvertConfirm = true;
    char msg[36];
    snprintf(msg, sizeof(msg), "REPLACE I%02d AS SAMPLER?", bounceDestInst + 1);
    uiShowToast(msg, 3000);
    uiForceRedraw();
    return;
  }

  const int slices = (int)BOUNCE_SLICE_COUNTS[constrain(bounceSliceIdx, 0, 3)];
  const int dstInst = bounceDestInst;
  const int sKey = bounceStartKey;
  const Page srcPg = bounceSrcPage;
  const int srcTrk = bounceSrcTrack;
  const uint32_t sF = bounceStartFrame;
  const uint32_t eF = bounceEndFrame;
  const SamplerBounceSrc mode = bounceSrcMode;

  bounceModalOpen = false;
  bounceConvertConfirm = false;

  MasterExportResult res = storageBounceRegionToSampler(
      srcPg == Page::Midi, srcTrk, sF, eF, dstInst, slices, sKey, mode);

  if (res == MasterExportResult::Ok) {
    trackEditCancel();
    char msg[40];
    if (slices == 1) {
      snprintf(msg, sizeof(msg), "BOUNCED -> I%02d %s", dstInst + 1, samplerKeyNoteName(sKey));
    } else {
      snprintf(msg, sizeof(msg), "%d SLICES -> I%02d %s", slices, dstInst + 1, samplerKeyNoteName(sKey));
    }
    uiShowToast(msg);
  } else if (res == MasterExportResult::Cancelled) {
    uiShowToast("BOUNCE CANCELLED");
  } else if (res == MasterExportResult::Empty) {
    uiShowToast("REGION IS EMPTY");
  } else if (res == MasterExportResult::Dropout) {
    uiShowToast("BOUNCE DROPOUT");
  } else {
    uiShowToast("BOUNCE FAILED");
  }
  invalidateTrackEditOverlayCache();
  uiForceRedraw();
}

FLASHMEM void drawBounceSamplerModal(bool full) {
  if (!bounceModalOpen) return;
  const bool isMidi = (bounceSrcPage == Page::Midi);
  const uint16_t accent = isMidi ? COLOR_MIDI : ACCENT;
  const int ovX = SX(10);
  const int ovW = SX(300);
  const int hdrH = SY(22);
  const int rowH = SY(24);
  const int totalH = hdrH + 4 * rowH;
  const int baseY = SY(26) + (SY(162) - totalH) / 2;
  const int pillH = SY(16);
  const int pillY = max(1, (rowH - pillH) / 2);

  // Header
  {
    char hdr[32];
    snprintf(hdr, sizeof(hdr), "BOUNCE %c%d -> SAMPLER", isMidi ? 'M' : 'A', bounceSrcTrack + 1);
    uint64_t k = hashStr(hashInit(), hdr);
    k = hashMix(k, (uint64_t)accent);
    if (full || k != prevBounceRowKey[0]) {
      prevBounceRowKey[0] = k;
      Surface s(ovW, hdrH);
      s.fillRect(0, 0, ovW, hdrH, DARK);
      s.fillRect(0, 0, ovW, PX, accent);
      s.fillRect(0, 0, PX, hdrH, accent);
      s.fillRect(ovW - PX, 0, PX, hdrH, accent);
      s.fillRect(PX, hdrH - 1, ovW - 2 * PX, 1, MID);
      s.drawText(max(SX(6), (ovW - textWidth(hdr)) / 2), TY(hdrH), hdr, accent);
      s.blit(ovX, baseY);
    }
  }

  // Row 0: SLOT I01..I08
  {
    char slotVal[24];
    if (fmSynthIsSlotEmpty(bounceDestInst)) {
      snprintf(slotVal, sizeof(slotVal), "I%02d EMPTY (NEW)", bounceDestInst + 1);
    } else {
      const FmPatch &p = fmSynthPatch(bounceDestInst);
      snprintf(slotVal, sizeof(slotVal), "I%02d %s", bounceDestInst + 1, instTypeName((InstType)p.type));
    }
    const bool sel = (bounceRow == 0);
    uint64_t k = hashStr(hashInit(), slotVal);
    k = hashMix(k, (uint64_t)sel | ((uint64_t)accent << 8));
    if (full || k != prevBounceRowKey[1]) {
      prevBounceRowKey[1] = k;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      s.drawText(SX(10), TY(rowH), "SLOT:", LIGHT);
      s.drawPill(SX(72), pillY, ovW - SX(82), pillH, slotVal,
                 sel ? BG : INK, sel ? accent : DARK, sel ? INK : MID);
      s.blit(ovX, baseY + hdrH);
    }
  }

  // Row 1: SLICES + START KEY
  {
    const int slices = (int)BOUNCE_SLICE_COUNTS[constrain(bounceSliceIdx, 0, 3)];
    char slcVal[14], keyVal[20];
    if (slices == 1) snprintf(slcVal, sizeof(slcVal), "1 SHOT");
    else snprintf(slcVal, sizeof(slcVal), "%d SLICES", slices);
    if (slices == 1) {
      snprintf(keyVal, sizeof(keyVal), "KEY %s", samplerKeyNoteName(bounceStartKey));
    } else {
      snprintf(keyVal, sizeof(keyVal), "%s..%s",
               samplerKeyNoteName(bounceStartKey),
               samplerKeyNoteName(min(SAMPLER_NUM_KEYS - 1, bounceStartKey + slices - 1)));
    }
    const bool sel0 = (bounceRow == 1 && bounceCol == 0);
    const bool sel1 = (bounceRow == 1 && bounceCol == 1);
    uint64_t k = hashStr(hashStr(hashInit(), slcVal), keyVal);
    k = hashMix(k, (uint64_t)sel0 | ((uint64_t)sel1 << 1) | ((uint64_t)accent << 8));
    if (full || k != prevBounceRowKey[2]) {
      prevBounceRowKey[2] = k;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      s.drawText(SX(10), TY(rowH), "CHOP:", LIGHT);
      s.drawPill(SX(72), pillY, SX(98), pillH, slcVal,
                 sel0 ? BG : INK, sel0 ? accent : DARK, sel0 ? INK : MID);
      s.drawPill(SX(176), pillY, ovW - SX(186), pillH, keyVal,
                 sel1 ? BG : INK, sel1 ? accent : DARK, sel1 ? INK : MID);
      s.blit(ovX, baseY + hdrH + rowH);
    }
  }

  // Row 2: SOURCE (TRACK DRY / TRACK WET / FULL MIX)
  {
    const char *srcVal = (bounceSrcMode == SamplerBounceSrc::TrackDry) ? "TRACK DRY (FAST)"
                       : (bounceSrcMode == SamplerBounceSrc::TrackWet) ? "TRACK WET (FX)"
                                                                       : "FULL MIX (BUS)";
    const bool sel = (bounceRow == 2);
    uint64_t k = hashStr(hashInit(), srcVal);
    k = hashMix(k, (uint64_t)sel | ((uint64_t)accent << 8));
    if (full || k != prevBounceRowKey[3]) {
      prevBounceRowKey[3] = k;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      s.drawText(SX(10), TY(rowH), "SRC:", LIGHT);
      s.drawPill(SX(72), pillY, ovW - SX(82), pillH, srcVal,
                 sel ? BG : INK, sel ? accent : DARK, sel ? INK : MID);
      s.blit(ovX, baseY + hdrH + 2 * rowH);
    }
  }

  // Row 3: [ BOUNCE ] / [ CANCEL ]
  {
    const bool sel0 = (bounceRow == 3 && bounceCol == 0);
    const bool sel1 = (bounceRow == 3 && bounceCol == 1);
    const char *bLbl = bounceConvertConfirm ? "SURE? REPLACE" : "BOUNCE";
    uint64_t k = hashMix(hashInit(), (uint64_t)sel0 | ((uint64_t)sel1 << 1) |
                                     ((uint64_t)bounceConvertConfirm << 2) |
                                     ((uint64_t)accent << 8));
    if (full || k != prevBounceRowKey[4]) {
      prevBounceRowKey[4] = k;
      Surface s(ovW, rowH);
      s.fillRect(0, 0, ovW, rowH, PANEL);
      s.fillRect(0, 0, PX, rowH, accent);
      s.fillRect(ovW - PX, 0, PX, rowH, accent);
      s.fillRect(0, rowH - PX, ovW, PX, accent);
      const int py = max(1, (rowH - PX - pillH) / 2);
      uint16_t bBg = sel0 ? (bounceConvertConfirm ? COLOR_REC : COLOR_PLAY)
                          : (bounceConvertConfirm ? COLOR_REC_DIM : DARK);
      uint16_t bFg = sel0 ? BG : (bounceConvertConfirm ? COLOR_REC : INK);
      s.drawPill(SX(10), py, SX(140), pillH, bLbl, bFg, bBg, sel0 ? INK : MID);
      s.drawPill(SX(158), py, ovW - SX(168), pillH, "CANCEL",
                 sel1 ? BG : INK, sel1 ? COLOR_WARN : DARK, sel1 ? INK : MID);
      s.blit(ovX, baseY + hdrH + 3 * rowH);
    }
  }
}

FLASHMEM void drawMidiClipBrowserModal(bool full) {
  if (!isMidiClipBrowserOpen()) return;

  const bool isAudio = isAudioClipBrowserMode();
  const uint16_t accentCol = isAudio ? ACCENT : COLOR_MIDI;
  const int trk = constrain(midiClipBrowserTargetTrack() + 1, 1, 8);
  const char *curDir = midiClipBrowserCurrentDir();

  // 1. Header Banner: [M1 LOAD:] / [A1 LOAD:] and current directory path
  {
    char leftTxt[20];
    snprintf(leftTxt, sizeof(leftTxt), "%c%d LOAD:", isAudio ? 'A' : 'M', trk);

    const char *dirDisp = curDir;
    int maxDirW = SX(308) - SX(16) - textWidth(leftTxt);
    while (*dirDisp && textWidth(dirDisp) > maxDirW) {
      dirDisp++;
    }

    uint64_t bk = hashStr(hashInit(), leftTxt);
    bk = hashStr(bk, dirDisp);
    if (full || bk != prevMidiBrowserBannerKey) {
      prevMidiBrowserBannerKey = bk;
      const int bw = SX(308), bh = SY(22);
      Surface s(bw, bh);
      s.drawBox(DARK, accentCol);
      s.drawText(SX(6), TY(bh), leftTxt, accentCol);
      int dw = textWidth(dirDisp);
      s.drawText(max(SX(68), bw - SX(6) - dw), TY(bh), dirDisp, LIGHT);
      s.blit(SX(6), SY(26));
    }
  }

  // 2. Scrollable 7-Row Directory & .MID/.WAV File List
  const int total = midiClipBrowserEntryCount();
  const int cur = midiClipBrowserCursor();
  const int scroll = midiClipBrowserScroll();

  for (int r = 0; r < MIDI_BROWSER_VISIBLE_ROWS; r++) {
    const int y = SY(50) + r * SY(26);
    const int rw = SX(308), rh = SY(24);
    const int idx = scroll + r;
    const MidiBrowserEntry *ent = midiClipBrowserEntryAt(idx);
    const bool sel = (ent != nullptr) && (idx == cur);

    uint16_t bg = sel ? DARK : PANEL;
    uint16_t border = sel ? accentCol : MID;
    uint16_t barCol = !ent ? DIM : (sel ? accentCol : (ent->isDir ? ACCENT : COLOR_PLAY));

    uint64_t rk = hashStr(hashInit(), ent ? ent->name : "");
    rk = hashMix(rk, (uint64_t)bg | ((uint64_t)border << 16) | ((uint64_t)barCol << 32) |
                     ((uint64_t)sel << 48) | ((uint64_t)r << 52) |
                     ((uint64_t)(ent ? ent->isDir : 2) << 56) | ((uint64_t)(total <= 1) << 58) |
                     ((uint64_t)isAudio << 60));
    if (full || rk != prevMidiBrowserRowKey[r]) {
      prevMidiBrowserRowKey[r] = rk;
      char rowTxt[68] = "";
      const char *pillLbl = nullptr;
      if (ent) {
        if (ent->isDir) {
          if (strcmp(ent->name, "..") == 0) {
            snprintf(rowTxt, sizeof(rowTxt), "[..]  PARENT FOLDER");
          } else {
            snprintf(rowTxt, sizeof(rowTxt), "[DIR] %.56s", ent->name);
          }
          pillLbl = "OPEN";
        } else {
          snprintf(rowTxt, sizeof(rowTxt), "%.62s", ent->name);
          pillLbl = "LOAD";
        }
      } else if (total <= 1 && r == 1) {
        snprintf(rowTxt, sizeof(rowTxt), isAudio ? "NO .WAV FILES IN FOLDER" : "NO .MID FILES IN FOLDER");
      }
      int maxRowTxtW = rw - (sel ? SX(64) : SX(16));
      while (textWidth(rowTxt) > maxRowTxtW && strlen(rowTxt) > 4) {
        rowTxt[strlen(rowTxt) - 1] = '\0';
      }

      Surface s(rw, rh);
      s.drawBox(bg, border);
      s.fillRect(PX, PX, SX(3), rh - 2 * PX, barCol);

      if (rowTxt[0] != '\0') {
        uint16_t fg = !ent ? DIM : (sel ? INK : (ent->isDir ? ACCENT : LIGHT));
        s.drawText(SX(10), TY(rh), rowTxt, fg);
      }

      if (sel && pillLbl) {
        const int pw = SX(48), ph = SY(16);
        const int px = rw - SX(6) - pw, py = (rh - ph) / 2;
        s.drawPill(px, py, pw, ph, pillLbl, BG, accentCol, INK);
      }
      s.blit(SX(6), y);
    }
    keepStreaming();
  }
}
