// storage.h — SD card streaming, 666s linear WAV recording/overdubbing, and manual song persistence
#pragma once
#include "engine.h"
#include "midi_seq.h"

namespace looper {

struct SongSettings {
  float bpm = DEFAULT_BPM;
  ClockSource clockSource = ClockSource::Internal;
  MetroMode metroMode = MetroMode::RecOnly;
  uint8_t countInBeats = 4;              // 0 (Off), 4 (1 bar), 8 (2 bars), 12 (3 bars), 16 (4 bars)
  bool punchEnabled = false;
  uint32_t punchInFrame = 0;             // in 44.1 kHz stereo frames
  uint32_t punchOutFrame = 4 * 22050;    // default 2.0 s (1 bar at 120 BPM)
  uint8_t masterChorus = 0;              // 0..100% Stereo Chorus macro (intensity & wet mix)
  uint8_t masterDelay = 0;               // 0..100% Stereo Delay dry/wet mix
  uint8_t masterDelayFeedback = 0;       // 0..100% Stereo Delay feedback amount
  uint8_t masterReverb = 0;              // 0..100% Lofi Oddity Reverb macro
  uint8_t masterTape = 0;                // 0..100% Lofi Oddity Tape macro
  uint8_t masterComp = 0;                // 0..100% Lofi Oddity Comp macro
  uint8_t masterVolume = MASTER_VOLUME_DEFAULT; // 0 (Off) .. MASTER_VOLUME_MAX (100), default 40
  AudioInputSource audioInputSource = AudioInputSource::All;
  bool inputMonitor = true;              // Legacy v1 field retained for SONG.DAT v2 layout compatibility (superseded by lineMonitor)
  bool usbInputMonitor = true;           // Legacy v1 field retained for SONG.DAT v2 layout compatibility (superseded by usbMonitor)
  int8_t defaultThreshDb = DEFAULT_THRESH_DB;
  bool midiThru = false;
  MidiClockOut midiClockOut = MidiClockOut::Off;
  bool loopEnabled = false;
  bool recLineIn = true;
  bool recUsbIn = true;
  bool recInternalInstr = true;
  MonitorMode lineMonitor = MonitorMode::On;
  MonitorMode usbMonitor = MonitorMode::On;
  MidiTransportIn midiTransportIn = MidiTransportIn::Auto;
  int16_t lineInGainTenths = DEFAULT_LINE_IN_GAIN_TENTHS; // -120..+120 (-12.0..+12.0 dB, default 0 = 0.0 dB)
  uint8_t masterVolHpEnc = (uint8_t)(MASTER_VOLUME_HP_DEFAULT + 1);   // 0 = unset/legacy -> masterVolume, 1..101 = 0..100 remembered Headphones VOL (default 50)
  uint8_t masterVolSpkEnc = (uint8_t)(MASTER_VOLUME_SPK_DEFAULT + 1); // 0 = unset/legacy -> masterVolume, 1..101 = 0..100 remembered Speaker VOL (default 40)
};

constexpr uint8_t NUM_TIME_SIGS = 12;
constexpr uint8_t DEFAULT_TIME_SIG_IDX = 2; // 4/4

uint8_t songTimeSigIndex();
void setSongTimeSigIndex(int idx, bool markDirty = true);
void stepSongTimeSig(int delta);
const char *songTimeSigLabel(int idx = -1);
uint8_t songTimeSigNum();
uint8_t songTimeSigDen();
uint8_t songTimeSigBarEighths();
uint8_t songTimeSigPulseEighths();
uint8_t songTimeSigPulsesPerBar();
int32_t songTimeSigSub32PerBar();
int32_t songTimeSigSub32PerPulse();
uint32_t songTimeSigBarTicks();
uint32_t songOneBarFrames(float curBpm);

struct SystemSettings {
  uint8_t brightness = DEFAULT_BRIGHTNESS;             // 5..100 (default 50, scaled to 0..255 PWM)
  uint8_t metroVolume = DEFAULT_METRO_VOLUME;          // 0..100 (default 80)
  bool usbChargeWhileOn = true;                        // Charge battery over USB while powered on (default ON)
};

bool storageBegin(void (*progress)(const char *));
bool cardResponds();
bool cardRestart();
void storageForget();
void serviceStorage();
void keepStreaming(bool topUp = false);

// Named song management (/Capstan/SONGS/<NAME>) with manual save only
void sanitizeIdentifierName(const char *in, char *out, size_t outSz, bool trimTrailingPunct = true);
const char *currentSongName();
bool songIsSaved();
bool songHasUnsavedChanges();
void markSongDirty();
void setSongDirtyState(bool dirty);

int songCount();
const char *songNameAt(int index);
int findSongIndex(const char *name);
void scanSongFolders();

bool loadSongByName(const char *name);
bool loadSong(int slot);
bool saveCurrentSong();
bool saveSongAs(const char *newName);
bool storageSongSaveTargetExists(const char *newName, char *outLabel = nullptr, size_t labelSz = 0);
bool createNewSong();
bool deleteSongByName(const char *name);
bool deleteSongAt(int index);
uint32_t songMaxFrames();                // max recordedFrames across tracks (or at least 16 bars for ruler)

// Playlist files (/Capstan/PLAYLISTS/<NAME>.plst — ordered list of song names)
int playlistCount();
const char *playlistNameAt(int index);
int findPlaylistIndex(const char *name);
void scanPlaylistFiles();
bool createEmptyPlaylistFile(const char *name, char *outCleanName = nullptr, size_t outSz = 0);
bool renamePlaylistFile(const char *oldName, const char *newName, char *outCleanName = nullptr, size_t outSz = 0);
bool storagePlaylistNewTargetExists(const char *name, char *outLabel = nullptr, size_t labelSz = 0);
bool storagePlaylistRenameTargetExists(const char *oldName, const char *newName, char *outLabel = nullptr, size_t labelSz = 0);
bool deletePlaylistFile(const char *name);
int loadPlaylistSongs(const char *playlistName, char outSongs[][MAX_SONG_NAME_LEN + 1], int maxSongs);
bool savePlaylistSongs(const char *playlistName, const char songs[][MAX_SONG_NAME_LEN + 1], int count);

// Global MIDI mapping preset files (/Capstan/MIDI_MAPS/<NAME>.mmap)
const char *activeMidiMapPresetName();
void clearActiveMidiMapPresetName();
int midiMapPresetCount();
const char *midiMapPresetNameAt(int index);
int findMidiMapPresetIndex(const char *name);
void scanMidiMapPresetFiles();
bool saveMidiMapPresetFile(const char *name, char *outCleanName = nullptr, size_t outSz = 0);
bool storageMidiMapPresetTargetExists(const char *name, char *outLabel = nullptr, size_t labelSz = 0);
bool loadMidiMapPresetFile(const char *name);
bool deleteMidiMapPresetFile(const char *name);

// Per-song MIDI MSG Sender preset files (/Capstan/SONGS/<Song>/MIDI_MSGS/<NAME>.mmsg)
struct MidiMsgPackage;
int songMidiMsgPresetCount();
const char *songMidiMsgPresetNameAt(int index);
int findSongMidiMsgPresetIndex(const char *name);
void scanSongMidiMsgPresets();
void assignNextDefaultMidiMsgPresetName(char *out, size_t sz);
bool songMidiMsgPresetExists(const char *name, char *outLabel = nullptr, size_t labelSz = 0);
bool loadSongMidiMsgPreset(const char *name, MidiMsgPackage &outPkg);
bool saveSongMidiMsgPreset(const char *name, const char *origDiskNameToReplace,
                           const MidiMsgPackage &pkg, char *outCleanName = nullptr, size_t outSz = 0);
bool deleteSongMidiMsgPreset(const char *name);

// Tape transport & recording control from app / UI
void prefillTrackStreams(uint32_t fromTapeFrame);
void storageStartTransport(bool countIn, bool waitAudio, bool waitMidi);
void storageStopTransport();
void storageSeekTape(uint32_t tapeFrame);
void storageSetPlaybackSpeedQuarter(int8_t speedQuarter);
void storageSetPlaybackSpeedFp(int32_t speedFp);
void storageSyncArmedAudioTrack();
void storageSyncLoopState();
bool storageEngageLiveStutter(uint32_t stutterFrames);
void storageReleaseLiveStutter();
void clearAudioTrack(int t);
bool storageCanUndoTapePass(int track);
bool storageIsTapePassRedo(int track);
bool storageToggleUndoLastTapePass(int track);
void storageClearTapeUndoState();
enum class MasterExportResult : uint8_t {
  Ok        = 0,
  Empty     = 1,
  Cancelled = 2,
  Error     = 3,
  Dropout   = 4
};

bool storageCopyAudioRegionToClip(int srcTrack, uint32_t startFrame, uint32_t endFrame);
bool storagePasteAudioClipToTrack(int dstTrack, uint32_t destStartFrame, uint32_t frameCount, bool reverse = false);
bool storageLoadWavFileToTrack(int dstTrack, uint32_t destStartFrame, const char *fullPath);
bool storageReverseAudioRegion(int t, uint32_t startFrame, uint32_t endFrame);
bool storageExportAudioClipWav(int srcTrack, uint32_t startFrame, uint32_t endFrame);
bool storageDeleteAudioRegion(int t, uint32_t startFrame, uint32_t endFrame);
bool storageCropAudioRegion(int t, uint32_t startFrame, uint32_t endFrame);
bool storageTrimAudioRegion(int t, uint32_t startFrame, uint32_t endFrame);
void storageRemoveClipboardFiles();
uint32_t storageSongMaxAudibleFrame();
bool storageAnyTailFxActive();
MasterExportResult storageExportMasterAudioWav(int32_t exportSpeedFp = SPEED_FP_ONE);
MasterExportResult storageExportSongStemsWav(int32_t exportSpeedFp = SPEED_FP_ONE);
int storageLastExportedStemCount();
enum class SamplerBounceSrc : uint8_t {
  TrackDry = 0,
  TrackWet = 1,
  FullMix  = 2
};
MasterExportResult storageBounceRegionToSampler(bool srcIsMidi, int srcTrack,
                                                uint32_t startFrame, uint32_t endFrame,
                                                int destInstIdx, int sliceCount,
                                                int startKeyIdx, SamplerBounceSrc srcMode);
enum class SamplerRecMode : uint8_t {
  ThreshAutoStartStop  = 0,
  ThreshAutoManualStop = 1,
  ManualStartStop      = 2
};

bool storageStartSamplerKeyRecord(int instIdx, int keyIdx,
                                  SamplerRecMode mode = SamplerRecMode::ThreshAutoStartStop);
void storageTriggerSamplerKeyRecordNow();
void storageCancelSamplerKeyRecord();
bool storageFinishSamplerKeyRecordNow();
bool storageCommitPendingSamplerKeyRecord(const char *sampleName);
bool storagePendingSamplerRecTargetExists(const char *sampleName, char *outLabel = nullptr, size_t labelSz = 0);
void storageDiscardPendingSamplerKeyRecord();
bool storageIsSamplerKeyRecordingOpen();
bool storageIsSamplerKeyRecordTriggered();
SamplerRecMode storageSamplerKeyRecMode();
void flushHeaders();

// System settings persistence
bool saveSystemSettings();
void markSystemSettingsDirty();
void flushSystemSettingsIfDirty(bool force = false);

// Shared 16 KB RAM1 staging buffer (also reused by USB Mass Storage mode when transport is stopped)
uint32_t *storageSharedChunkBuf();
void storageKeepTracksStreaming();

extern volatile const char *debugStage;

}  // namespace looper
