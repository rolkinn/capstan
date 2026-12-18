// midi_seq.h — 8-Track Linear MIDI Recorder & Sequencer (Notes, CC, Pitch Bend)
#pragma once
#include <stdint.h>
#include <SD.h>
#include "config.h"
#include "engine.h"

namespace looper {

// 8-byte compact MIDI event stored in DMAMEM (RAM2) and persisted in MIDI.DAT
// Standard channel events use status high nibble 0x80/0x90/0xB0/0xE0.
// Piano Roll MIDI MSG transmitter events use status < 0x80 (MIDI_MSG_ST_*).
struct MidiEvent {
  uint32_t tick;       // musical tick (480 PPQN from tape start 0:00.0)
  uint8_t status;      // 0x80/0x90/0xB0/0xE0 or MIDI_MSG_ST_* (< 0x80)
  uint8_t data1;       // note / CC# / PB LSB / MIDI MSG port, dest, bank, or CC#
  uint8_t data2;       // vel / CC val / PB MSB / MIDI MSG song, cmd, PC, or CC val
  uint8_t reserved;
};
static_assert(sizeof(MidiEvent) == 8, "MidiEvent must be 8 bytes");

// Piano Roll MIDI MSG Transmitter event tags (numerical order = MIDI 1.0 safe wire order)
static constexpr uint8_t MIDI_MSG_PORT_BOTH = 0u;
static constexpr uint8_t MIDI_MSG_PORT_TRS  = 1u;
static constexpr uint8_t MIDI_MSG_PORT_USB  = 2u;
static constexpr uint8_t MIDI_MSG_PORT_COUNT = 3u;

static constexpr uint8_t MIDI_MSG_DEST_TRK  = 0u; // Follow track's OUT setting
static constexpr uint8_t MIDI_MSG_DEST_MAX  = 24u; // 0=TRK, 1..16=C01..C16, 17..24=I01..I08

static constexpr uint8_t MIDI_MSG_TR_NONE   = 0u;
static constexpr uint8_t MIDI_MSG_TR_START  = 1u; // 0xFA
static constexpr uint8_t MIDI_MSG_TR_CONT   = 2u; // 0xFB
static constexpr uint8_t MIDI_MSG_TR_STOP   = 3u; // 0xFC
static constexpr uint8_t MIDI_MSG_TR_COUNT  = 4u;

static constexpr uint8_t MIDI_MSG_VAL_NONE  = 0xFFu;

static constexpr uint8_t MIDI_MSG_ST_SONG_SEL       = 0x11u; // d1=port(0..2), d2=song(0..127)
static constexpr uint8_t MIDI_MSG_ST_SET_SPP        = 0x12u; // d1=port(0..2), d2=1 (tick/120)
static constexpr uint8_t MIDI_MSG_ST_ALL_SOUNDS_OFF = 0x13u; // d1=dest(0..24), d2=1
static constexpr uint8_t MIDI_MSG_ST_ALL_NOTES_OFF  = 0x14u; // d1=dest(0..24), d2=1
static constexpr uint8_t MIDI_MSG_ST_BANK_PC_BASE   = 0x20u; // 0x20+dest (0x20..0x38), d1=bank/0xFF, d2=pc/0xFF
static constexpr uint8_t MIDI_MSG_ST_CC_BASE        = 0x40u; // 0x40+dest (0x40..0x58), d1=cc(0..127), d2=val(0..127)
static constexpr uint8_t MIDI_MSG_ST_TRANSPORT      = 0x5Fu; // d1=port(0..2), d2=cmd(1..3)

static constexpr int MAX_MIDI_MSG_CC_ROWS = 16;

constexpr bool isMidiMsgStatus(uint8_t st) {
  return (st >= MIDI_MSG_ST_SONG_SEL && st <= MIDI_MSG_ST_ALL_NOTES_OFF) ||
         (st >= MIDI_MSG_ST_BANK_PC_BASE && st <= (uint8_t)(MIDI_MSG_ST_BANK_PC_BASE + MIDI_MSG_DEST_MAX)) ||
         (st >= MIDI_MSG_ST_CC_BASE && st <= (uint8_t)(MIDI_MSG_ST_CC_BASE + MIDI_MSG_DEST_MAX)) ||
         (st == MIDI_MSG_ST_TRANSPORT);
}

constexpr bool isMidiMsgEvent(const MidiEvent &e) {
  return isMidiMsgStatus(e.status);
}

struct MidiMsgCcEntry {
  uint8_t dest; // 0=TRK, 1..16=C01..C16, 17..24=I01..I08
  uint8_t cc;   // 0..127, or MIDI_MSG_VAL_NONE ("---")
  uint8_t val;  // 0..127, or MIDI_MSG_VAL_NONE ("---")
};

struct MidiMsgPackage {
  uint8_t songSelPort;   // 0..2
  uint8_t songSelVal;    // 0..127 or MIDI_MSG_VAL_NONE
  uint8_t transportPort; // 0..2
  uint8_t transportCmd;  // 0..3
  uint8_t sppPort;       // 0..2
  uint8_t sppOn;         // 0 or 1
  uint8_t bankPcDest;    // 0..24
  uint8_t bankVal;       // 0..127 or MIDI_MSG_VAL_NONE
  uint8_t pcVal;         // 0..127 or MIDI_MSG_VAL_NONE
  uint8_t allNotesDest;  // 0..24
  uint8_t allNotesOn;    // 0 or 1
  uint8_t allSoundsDest; // 0..24
  uint8_t allSoundsOn;   // 0 or 1
  uint8_t ccCount;       // 1..MAX_MIDI_MSG_CC_ROWS
  MidiMsgCcEntry ccs[MAX_MIDI_MSG_CC_ROWS];
};

struct MidiTrack {
  ArmMode armMode = ArmMode::Off;
  TrigMode trigMode = TrigMode::Manual;   // Manual or Threshold (MIDI input trigger)
  bool muted = false;
  volatile bool solo = false;
  uint8_t inChannel = 0;                  // 0 = ALL (1..16), 1..16 = specific MIDI channel, 17 (MIDI_IN_OFF) = OFF
  uint8_t outChannel = 17;                // 0 = OFF, 1..16 = Ext MIDI C01..C16, 17..24 = Internal Inst I01..I08

  uint32_t eventCount = 0;
  uint32_t playIndex = 0;                 // next event index to play during transport run
  bool recWindowActive = false;           // currently inside active/punch recording window
  uint32_t recEraseCursorTick = 0;        // in Record (Replace) mode: ticks erased up to here

  // Visual version counter and live activity indicator for the MIDI Page UI
  uint8_t overviewVersion = 0;
  uint8_t lastStatus = 0;
  uint8_t lastData1 = 0;
  uint8_t lastData2 = 0;
  uint32_t lastActivityMs = 0;
  uint32_t activeNoteMask[4] = {};        // 128-bit mask of currently active/playing notes (0..127)
};

enum class MidiClearMode : uint8_t {
  Notes = 0,
  CcPb  = 1,
  All   = 2
};

extern MidiTrack midiTracks[NUM_MIDI_TRACKS];

inline bool anyTrackSolo() {
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].solo) return true;
  }
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    if (midiTracks[t].solo) return true;
  }
  return false;
}

void midiSeqInit();
void midiSeqClearAll();
void midiSeqClearTrack(int t);
void midiSeqClearTrackMode(int t, MidiClearMode mode);

// Called from ISR or poll when a channel voice message arrives (TRS Serial or USB MIDI)
// status: 0x80..0xEF (includes channel 0..15 in low nibble), fromSource: 0 = TRS Serial, 1 = USB MIDI
void midiSeqInputEvent(uint8_t status, uint8_t d1, uint8_t d2, uint8_t fromSource = 0);

// Inject a live performance note from loop() (targetMidiTrack 0..7, or targetInstIdx 0..7 when targetMidiTrack < 0)
void midiSeqInjectLocalNote(int targetMidiTrack, int targetInstIdx, bool noteOn, uint8_t note, uint8_t velocity);
void midiSeqSilenceTarget(int targetMidiTrack, int targetInstIdx);

// Called from loop() every pass to advance MIDI playback, handle punch-in/out & replace,
// and flush newly arrived MIDI input events into the armed MIDI tracks.
int midiSeqFocusedTrack();
int midiSeqAudioRecTargetTrack();
void midiSeqService(float bpm, int selectedMidiTrack, bool midiThruEnabled);
void midiSeqFastService();
void midiSeqIsrTick();

// Called when transport starts, stops, or seeks to a new tapeFrame
void midiSeqOnTransportStart(uint32_t tapeFrame, float bpm);
void midiSeqOnTransportStop();
void midiSeqOnSeek(uint32_t tapeFrame, float bpm);
void midiSeqAllNotesOff();
void midiSeqSilenceMutedTracks();
void midiSeqStepInChannel(int t, int delta);
void midiSeqSetOutChannel(int t, uint8_t dest);
void midiSeqStepOutChannel(int t, int dy, int delta);
void midiSeqCycleOutChannel(int t);

// Increment overview version counters for all MIDI tracks
void midiSeqRebuildAllOverviews(float bpm, uint32_t displayMaxFrames);

// SD card persistence for a song's 8 MIDI tracks
bool midiSeqSave(FsFile &f);
bool midiSeqLoad(FsFile &f, float bpm, uint32_t displayMaxFrames);

// Access events and remaining shared pool capacity
const MidiEvent *midiSeqEvents(int t, uint32_t &count);
uint32_t midiSeqRemainingPoolEvents();

// Region editing (Copy/Cut/Paste/Duplicate/Delete/Quantize via SD temp file /Capstan/_CLIPMID.TMP)
constexpr const char *MIDI_CLIP_FILE_PATH = "/Capstan/_CLIPMID.TMP";
constexpr const char *MIDI_GEN_UNDO_FILE_PATH = "/Capstan/_GENUNDO.TMP";
bool midiSeqCopyRegionToClip(int srcTrack, uint32_t startFrame, uint32_t endFrame, float bpm);
bool midiSeqPasteClipToTrack(int dstTrack, uint32_t destStartFrame, uint32_t regionFrames, float bpm);
bool midiSeqClearRegionNotesLive(int track, uint32_t startTick, uint32_t endTick, float bpm);
bool midiSeqRestoreClipLive(int dstTrack, uint32_t destStartFrame, uint32_t regionFrames, float bpm);
bool midiSeqSaveTrackUndoSnapshot(int track);
bool midiSeqRestoreTrackUndoSnapshot(int track, float bpm);
bool midiSeqDeleteRegion(int track, uint32_t startFrame, uint32_t endFrame, float bpm,
                         MidiClearMode mode = MidiClearMode::All);
bool midiSeqCropRegion(int track, uint32_t startFrame, uint32_t endFrame, float bpm);
bool midiSeqTrimRegion(int track, uint32_t startFrame, uint32_t endFrame, float bpm);
bool midiSeqQuantizeRegion(int track, uint32_t startFrame, uint32_t endFrame, uint32_t gridTicks, float bpm,
                           uint8_t strengthPct = 100, uint8_t swingPct = 50);

// Note-level sequence editing (Piano Roll MIDI Note Editor & Batch Generators)
bool midiSeqFindNoteAt(int track, uint8_t note, uint32_t tick,
                       uint32_t &outStartTick, uint32_t &outEndTick, uint8_t &outVelocity);
bool midiSeqInsertNoteFast(int track, uint8_t note, uint32_t startTick, uint32_t endTick,
                           uint8_t velocity, uint32_t maxAllowedTick,
                           bool *outPoolFull = nullptr, bool preserveLegato = false);
void midiSeqFinalizeBatchEdit(int track, float bpm);
bool midiSeqInsertNote(int track, uint8_t note, uint32_t startTick, uint32_t endTick, uint8_t velocity, float bpm);
bool midiSeqDeleteNoteAt(int track, uint8_t note, uint32_t tick, float bpm);
bool midiSeqDeleteExactNote(int track, uint8_t note, uint32_t startTick, uint32_t endTick, float bpm);

// Piano Roll MIDI MSG Transmitter package load/save/clear (anchored to 1/32nd cell ticks)
void midiMsgPackageInitDefault(MidiMsgPackage &pkg, bool allowTrk = true);
int midiSeqCountMidiMsgAtCell(int track, uint32_t cellTick);
void midiSeqLoadMidiMsgCell(int track, uint32_t cellTick, MidiMsgPackage &outPkg);
bool midiSeqSaveMidiMsgCell(int track, uint32_t cellTick, const MidiMsgPackage &pkg,
                            float bpm, bool *outPoolFull = nullptr);
bool midiSeqClearMidiMsgCell(int track, uint32_t cellTick, float bpm);
bool midiSeqTriggerMidiMsgRow(int track, uint32_t cellTick, const MidiMsgPackage &pkg,
                              int row, bool *outTrackOutOff = nullptr);
int midiSeqTriggerMidiMsgPackage(int track, uint32_t cellTick, const MidiMsgPackage &pkg);

// Standard MIDI File (.mid) export & import (/Capstan/SONGS/<SongName>/MIDI/)
bool midiSeqExportAllTracksMid(float bpm);
bool midiSeqExportClipMid(int track, uint32_t startFrame, uint32_t endFrame, float bpm);
bool midiSeqLoadMidFileToTrack(int dstTrack, uint32_t destStartFrame, const char *filePath, float bpm);

// SD Card MIDI Clip Browser Modal state & actions
constexpr int MIDI_BROWSER_VISIBLE_ROWS = 7;

struct MidiBrowserEntry {
  char name[63];
  uint8_t isDir;
};

bool isMidiClipBrowserOpen();
bool isAudioClipBrowserMode();
int midiClipBrowserTargetTrack();
const char *midiClipBrowserCurrentDir();
int midiClipBrowserEntryCount();
int midiClipBrowserCursor();
int midiClipBrowserScroll();
const MidiBrowserEntry *midiClipBrowserEntryAt(int idx);

void openMidiClipBrowser(int track, uint32_t startFrame);
void openAudioClipBrowser(int track, uint32_t startFrame);
void closeMidiClipBrowser();
void midiClipBrowserMove(int dy, int pageDelta = 0);
bool midiClipBrowserConfirm(float bpm); // returns true if a .mid file was loaded and browser closed
void midiClipBrowserTogglePreview();

}  // namespace looper
