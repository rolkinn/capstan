// storage.cpp — SD card streaming, 666s linear WAV recording/overdubbing, and manual song persistence
#include "storage.h"
#include "dsp_math.h"
#include "midi_map.h"
#include "midi_in.h"
#include "instruments.h"
#include "inst_sampler.h"
#include "inst_sf2.h"
#include "app.h"
#include "ui.h"
#include "pages.h"
#include "page_song_settings.h"
#include "page_midi.h"
#include "page_instrument_edit.h"
#include "input.h"
#include "usb_drive.h"
#include "track_edit.h"
#include "tuner.h"
#include "music_scale.h"
#include <Arduino.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>

namespace looper {

volatile const char *debugStage = "init";

// IMPORTANT: chunk[] MUST reside in RAM1 (not DMAMEM) because SdFat's SDIO DMA
// engine transfers directly to/from it without cache maintenance.
alignas(32) static uint32_t chunk[CHUNK_FRAMES];

uint32_t *storageSharedChunkBuf() {
  return chunk;
}

// List of saved song folder names in RAM2 (DMAMEM) — never passed directly to SdFat DMA
DMAMEM static char songList[MAX_SONGS][MAX_SONG_NAME_LEN + 1];
static int numSavedSongs = 0;

static char activeSongName[MAX_SONG_NAME_LEN + 1] = "";
static char lastActiveSongName[MAX_SONG_NAME_LEN + 1] = "";
static bool songSaved = false;
static bool songDirty = false;

struct TimeSigDef {
  uint8_t num;
  uint8_t den;
  uint8_t barEighths;
  uint8_t pulseEighths;
  const char *label;
};

PROGMEM static const TimeSigDef TIME_SIG_TABLE[NUM_TIME_SIGS] = {
  { 2, 4,  4, 2, "2/4"  },
  { 3, 4,  6, 2, "3/4"  },
  { 4, 4,  8, 2, "4/4"  },
  { 5, 4, 10, 2, "5/4"  },
  { 6, 4, 12, 2, "6/4"  },
  { 7, 4, 14, 2, "7/4"  },
  { 3, 8,  3, 1, "3/8"  },
  { 5, 8,  5, 1, "5/8"  },
  { 6, 8,  6, 3, "6/8"  },
  { 7, 8,  7, 1, "7/8"  },
  { 9, 8,  9, 3, "9/8"  },
  {12, 8, 12, 3, "12/8" }
};

static uint8_t gSongTimeSigIdx = DEFAULT_TIME_SIG_IDX;

FLASHMEM uint8_t songTimeSigIndex() {
  return gSongTimeSigIdx;
}

FLASHMEM void setSongTimeSigIndex(int idx, bool markDirty) {
  int next = idx % (int)NUM_TIME_SIGS;
  if (next < 0) next += (int)NUM_TIME_SIGS;
  const TimeSigDef &td = TIME_SIG_TABLE[next];
  bool changed = (gSongTimeSigIdx != (uint8_t)next);
  gSongTimeSigIdx = (uint8_t)next;
  uint32_t irq = saveIrq();
  transport.barEighths = td.barEighths;
  transport.metroPulseEighths = td.pulseEighths;
  restoreIrq(irq);
  if (changed && markDirty) {
    markSongDirty();
  }
}

FLASHMEM void stepSongTimeSig(int delta) {
  if (delta == 0) return;
  setSongTimeSigIndex((int)gSongTimeSigIdx + delta, true);
}

FLASHMEM const char *songTimeSigLabel(int idx) {
  int i = (idx < 0) ? (int)gSongTimeSigIdx : (idx % (int)NUM_TIME_SIGS);
  if (i < 0) i += (int)NUM_TIME_SIGS;
  return TIME_SIG_TABLE[i].label;
}

FLASHMEM uint8_t songTimeSigNum() {
  return TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].num;
}

FLASHMEM uint8_t songTimeSigDen() {
  return TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].den;
}

FLASHMEM uint8_t songTimeSigBarEighths() {
  return TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].barEighths;
}

FLASHMEM uint8_t songTimeSigPulseEighths() {
  return TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].pulseEighths;
}

FLASHMEM uint8_t songTimeSigPulsesPerBar() {
  const TimeSigDef &td = TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS];
  return (uint8_t)max(1, (int)td.barEighths / max(1, (int)td.pulseEighths));
}

FLASHMEM int32_t songTimeSigSub32PerBar() {
  return (int32_t)TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].barEighths * 4;
}

FLASHMEM int32_t songTimeSigSub32PerPulse() {
  return (int32_t)TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].pulseEighths * 4;
}

FLASHMEM uint32_t songTimeSigBarTicks() {
  return (uint32_t)TIME_SIG_TABLE[gSongTimeSigIdx % NUM_TIME_SIGS].barEighths * (MIDI_PPQN / 2u);
}

FLASHMEM uint32_t songOneBarFrames(float curBpm) {
  return max(1u, midiTicksToFrames(songTimeSigBarTicks(), curBpm));
}

FLASHMEM void markSongDirty() {
  if (isPresetEditSessionActive() && recording.mode == Recording::Idle) return;
  songDirty = true;
}

FLASHMEM void setSongDirtyState(bool dirty) {
  songDirty = dirty;
}

FLASHMEM bool songIsSaved() {
  return songSaved;
}

FLASHMEM bool songHasUnsavedChanges() {
  return songDirty;
}

FLASHMEM const char *currentSongName() {
  return activeSongName;
}

FLASHMEM int songCount() {
  return numSavedSongs;
}

FLASHMEM const char *songNameAt(int index) {
  if (index < 0 || index >= numSavedSongs) return "";
  return songList[index];
}

FLASHMEM int findSongIndex(const char *name) {
  if (!name || !name[0]) return -1;
  for (int i = 0; i < numSavedSongs; i++) {
    if (strcasecmp(songList[i], name) == 0) return i;
  }
  return -1;
}

// Sanitize a user-supplied song or instrument identifier (uppercase A-Z, 0-9, '_', '-')
FLASHMEM void sanitizeIdentifierName(const char *in, char *out, size_t outSz, bool trimTrailingPunct) {
  if (outSz == 0) return;
  size_t maxLen = min(outSz - 1, (size_t)MAX_SONG_NAME_LEN);
  size_t w = 0;
  if (in) {
    for (size_t i = 0; in[i] != '\0' && w < maxLen; i++) {
      char c = in[i];
      if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
      if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
        out[w++] = c;
      } else if (c == ' ') {
        out[w++] = '_';
      }
    }
  }
  if (trimTrailingPunct) {
    while (w > 0 && (out[w - 1] == '_' || out[w - 1] == '-')) {
      w--;
    }
  }
  out[w] = '\0';
}

FLASHMEM static void sanitizeSongName(const char *in, char *out, size_t outSz) {
  sanitizeIdentifierName(in, out, outSz, true);
}

FLASHMEM static void sanitizeSampleRecName(const char *in, char *out, size_t outSz) {
  if (outSz == 0) return;
  size_t maxLen = min(outSz - 1, (size_t)MAX_SAMPLE_REC_NAME_LEN);
  size_t w = 0;
  if (in) {
    for (size_t i = 0; in[i] != '\0' && w < maxLen; i++) {
      char c = in[i];
      if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
      if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '-' || c == '#') {
        out[w++] = c;
      } else if (c == ' ' && w > 0) {
        out[w++] = ' ';
      }
    }
  }
  while (w > 0 && out[w - 1] == ' ') {
    w--;
  }
  out[w] = '\0';
}

FLASHMEM static void ensureSongsRootDir() {
  if (!SD.sdfs.exists(ROOT_DIR)) SD.sdfs.mkdir(ROOT_DIR);
  if (!SD.sdfs.exists(SONGS_DIR)) SD.sdfs.mkdir(SONGS_DIR);
  if (!SD.sdfs.exists(PLAYLISTS_DIR)) SD.sdfs.mkdir(PLAYLISTS_DIR);
  if (!SD.sdfs.exists(MIDI_MAPS_DIR)) SD.sdfs.mkdir(MIDI_MAPS_DIR);
}

FLASHMEM static void songDirByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s", SONGS_DIR, name);
}

FLASHMEM static void audioDirByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s/AUDIO", SONGS_DIR, name);
}

FLASHMEM static void ensureSongAudioDir(const char *name) {
  ensureSongsRootDir();
  char dir[64], aDir[64];
  songDirByName(name, dir, sizeof(dir));
  if (!SD.sdfs.exists(dir)) SD.sdfs.mkdir(dir);
  audioDirByName(name, aDir, sizeof(aDir));
  if (!SD.sdfs.exists(aDir)) SD.sdfs.mkdir(aDir);
}

FLASHMEM static void trackWavByName(const char *name, int t, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s/AUDIO/TRACK%d.WAV", SONGS_DIR, name, t + 1);
}

FLASHMEM static void songDatByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s/SONG.DAT", SONGS_DIR, name);
}

FLASHMEM static void midiDatByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s/MIDI.DAT", SONGS_DIR, name);
}

FLASHMEM static void instDatByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s/INST.DAT", SONGS_DIR, name);
}

FLASHMEM static void nextDefaultSongName(char *out, size_t sz) {
  for (int n = 1; n <= 999; n++) {
    char cand[MAX_SONG_NAME_LEN + 1];
    snprintf(cand, sizeof(cand), "SONG_%03u", (unsigned)(n % 1000));
    if (findSongIndex(cand) < 0) {
      char dPath[48];
      songDirByName(cand, dPath, sizeof(dPath));
      if (!SD.sdfs.exists(dPath)) {
        memcpy(out, cand, min(sz, sizeof(cand)));
        if (sz > 0) out[sz - 1] = '\0';
        return;
      }
    }
  }
  snprintf(out, sz, "SONG_001");
}

static inline uint64_t trackWavByteOffset(int t, uint32_t frame) {
  return (uint64_t)WAV_DATA_OFFSET + (uint64_t)frame * audioTrackBytesPerFrame(t);
}

// Write a standard 44-byte RIFF WAVE header padded to WAV_DATA_OFFSET (512 bytes)
FLASHMEM static bool writeWavHeader(FsFile &f, uint32_t frames, int trackIdx = 0) {
  if (!f.isOpen()) return false;
  uint8_t hdr[WAV_DATA_OFFSET];
  memset(hdr, 0, sizeof(hdr));

  uint16_t numCh = (uint16_t)audioTrackChannels(trackIdx);
  uint16_t blockAlign = (uint16_t)audioTrackBytesPerFrame(trackIdx);
  uint32_t byteRate = SAMPLE_RATE_HZ * (uint32_t)blockAlign;
  uint32_t dataBytes = frames * (uint32_t)blockAlign;
  uint32_t riffSize = (WAV_DATA_OFFSET - 8) + dataBytes;
  uint32_t junkSize = WAV_DATA_OFFSET - 44 - 8;

  auto put32 = [&](int off, uint32_t v) {
    hdr[off + 0] = (uint8_t)(v & 0xFF);
    hdr[off + 1] = (uint8_t)((v >> 8) & 0xFF);
    hdr[off + 2] = (uint8_t)((v >> 16) & 0xFF);
    hdr[off + 3] = (uint8_t)((v >> 24) & 0xFF);
  };
  auto put16 = [&](int off, uint16_t v) {
    hdr[off + 0] = (uint8_t)(v & 0xFF);
    hdr[off + 1] = (uint8_t)((v >> 8) & 0xFF);
  };

  memcpy(hdr + 0, "RIFF", 4);
  put32(4, riffSize);
  memcpy(hdr + 8, "WAVE", 4);
  memcpy(hdr + 12, "fmt ", 4);
  put32(16, 16);                 // PCM fmt chunk size
  put16(20, 1);                  // AudioFormat = 1 (PCM)
  put16(22, numCh);              // NumChannels = 2 (Stereo) or 1 (Mono)
  put32(24, SAMPLE_RATE_HZ);     // SampleRate = 44100
  put32(28, byteRate);           // ByteRate = 176400 (Stereo) or 88200 (Mono)
  put16(32, blockAlign);         // BlockAlign = 4 (Stereo) or 2 (Mono)
  put16(34, 16);                 // BitsPerSample = 16
  memcpy(hdr + 36, "JUNK", 4);
  put32(40, junkSize);
  memcpy(hdr + WAV_DATA_OFFSET - 8, "data", 4);
  put32(WAV_DATA_OFFSET - 4, dataBytes);

  if (!f.seekSet(0)) return false;
  return f.write(hdr, sizeof(hdr)) == (int)sizeof(hdr);
}

FLASHMEM static void finalizeTrackWavFile(FsFile &f, uint32_t frames, int trackIdx) {
  if (!f.isOpen()) return;
  uint64_t validBytes = trackWavByteOffset(trackIdx, frames);
  if (f.fileSize() > validBytes && f.seekSet(validBytes)) {
    f.truncate();
  }
  writeWavHeader(f, frames, trackIdx);
  f.sync();
}

FLASHMEM bool cardResponds() {
  return SD.sdfs.card() && SD.sdfs.card()->status() != 0xFFFFFFFFu;
}

FLASHMEM bool cardRestart() {
  return SD.sdfs.begin(SdioConfig(DMA_SDIO)) && cardResponds();
}

FLASHMEM void storageForget() {
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    tracks[t].file = FsFile();
    tracks[t].state = TrackState::Empty;
    tracks[t].solo = false;
    tracks[t].recordedFrames = 0;
    tracks[t].live = false;
    tracks[t].head = tracks[t].tail = 0;
    tracks[t].clearWavePeaks();
    tracks[t].overviewVersion++;
  }
}

FLASHMEM uint32_t songMaxFrames() {
  uint32_t minSpan = max(1u, midiTicksToFrames(16u * songTimeSigBarTicks(), bpm)); // at least 16 bars visible
  uint32_t m = max(minSpan, transport.tapeFrame + SAMPLE_RATE_HZ * 4);
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].recordedFrames > m) m = tracks[t].recordedFrames;
  }
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    uint32_t cnt = 0;
    const MidiEvent *evs = midiSeqEvents(t, cnt);
    if (cnt > 0 && evs) {
      uint32_t endF = midiTicksToFrames(evs[cnt - 1].tick, bpm);
      if (endF > m) m = endF;
    }
  }
  if ((transport.punchEnabled || transport.loopEnabled) && transport.punchOutFrame > m) {
    m = transport.punchOutFrame;
  }
  return min(m, MAX_REC_FRAMES);
}

// Update waveform overview columns for a newly written chunk of frames
FLASHMEM static void updateTrackOverviewChunk(int t, uint32_t startFrame, const uint32_t *frames, uint32_t count) {
  Track &tr = tracks[t];
  if (count == 0) return;

  uint16_t maxAbs = 0;
  if (isAudioTrackMono(t)) {
    const int16_t *mono = reinterpret_cast<const int16_t *>(frames);
    for (uint32_t i = 0; i < count; i += 4) {
      uint16_t a = (uint16_t)abs((int)mono[i]);
      if (a > maxAbs) maxAbs = a;
    }
  } else {
    for (uint32_t i = 0; i < count; i += 4) {
      uint32_t v = frames[i];
      int16_t l = (int16_t)(v & 0xFFFF);
      int16_t r = (int16_t)(v >> 16);
      uint16_t a = (uint16_t)max(abs((int)l), abs((int)r));
      if (a > maxAbs) maxAbs = a;
    }
  }
  uint8_t level = (uint8_t)min(255, (int)(sqrtf((float)maxAbs / 32768.0f) * 255.0f + 0.5f));

  // Update fixed-resolution peak bins across the 666s tape
  int b0 = constrain((int)(startFrame / FRAMES_PER_PEAK_BIN), 0, WAVE_PEAK_BINS - 1);
  int b1 = constrain((int)((startFrame + count - 1) / FRAMES_PER_PEAK_BIN), b0, WAVE_PEAK_BINS - 1);
  for (int b = b0; b <= b1; b++) {
    uint8_t curPeak = tr.getWavePeak(b);
    uint8_t nextPeak = level;
    if (recording.overdub || (b >= recording.firstOverviewCol && b <= recording.lastOverviewCol)) {
      nextPeak = max(curPeak, level);
    } else {
      if ((int16_t)b < recording.firstOverviewCol) recording.firstOverviewCol = (int16_t)b;
      if ((int16_t)b > recording.lastOverviewCol)  recording.lastOverviewCol  = (int16_t)b;
    }
    tr.setWavePeak(b, nextPeak);
  }
  tr.overviewVersion++;
}

// ---- Song & System Settings serialization structs
struct LegacySystemSettingsV4 {
  uint8_t brightness;
  uint8_t metroVolume;
};

struct DiskSystemV4 {
  char magic[4]; // "M8SY"
  uint16_t version; // 4
  LegacySystemSettingsV4 ss;
  char lastSongName[MAX_SONG_NAME_LEN + 1];
  MidiCcMapEntry globalMidiMap[LEGACY_MIDI_TARGET_COUNT_V5];
};

struct DiskSystem {
  char magic[4]; // "M8SY"
  uint16_t version; // 5
  LegacySystemSettingsV4 ss;
  uint8_t reservedHpGain; // Preserves SYSTEM.DAT v5 layout offset before lastSongName & globalMidiMap
  char lastSongName[MAX_SONG_NAME_LEN + 1];
  MidiCcMapEntry globalMidiMap[LEGACY_MIDI_TARGET_COUNT_V5];
  uint8_t usbChargeOffEnc; // 0 = USB CHARGE WHILE ON enabled (default), 1 = disabled
  MidiCcMapEntry globalMidiMapExt[MIDI_TARGET_COUNT - LEGACY_MIDI_TARGET_COUNT_V5];
  char activeMidiMapPreset[MAX_MIDI_MAP_PRESET_NAME_LEN + 1];
};

struct DiskAudioTrack {
  int8_t volume;
  int8_t balance;
  uint8_t muted;
  uint8_t trigMode;
  int8_t threshDb;
  uint8_t armMode;
  uint8_t monoInput;
  uint8_t solo;
  uint32_t recordedFrames;
  uint8_t overview[OVERVIEW_COLS]; // Legacy v1/v2 field retained for SONG.DAT v2 read compatibility
};

struct DiskSong {
  char magic[4]; // "M8PR"
  uint16_t version; // 2
  SongSettings ps;
  uint32_t tapeFrame;
  uint8_t selectedAudioTrack;
  uint8_t selectedMidiTrack;
  uint16_t tunerRefTenthsEnc; // 0 = DEFAULT_TUNER_REF_TENTHS (440.0 Hz), else 4000..4800
  DiskAudioTrack audio[NUM_AUDIO_TRACKS];
};

// SONG.DAT v3 (compact 232-byte single-sector format with explicit recSrc, track FX, and input FX/vol)
static constexpr uint16_t DISK_SONG_VERSION = 3;

struct DiskAudioTrackV3 {
  int8_t volume;
  int8_t balance;
  uint8_t muted;
  uint8_t trigMode;
  int8_t threshDb;
  uint8_t armMode;
  uint8_t monoInput;      // 0 = L, 1 = R, 2 = L+R (used by mono tracks 5..8)
  uint8_t solo;           // 1 = Solo active on Master page
  uint8_t recSrc;         // AudioRecSrc (0..20)
  AudioTrackFxParams fx;  // 7 bytes: drive, chorus, delay, delayFeedback, reverb, tape, comp
  uint32_t recordedFrames;
};

struct DiskSongV3 {
  char magic[4];            // "M8PR"
  uint16_t version;         // 3 (DISK_SONG_VERSION)
  uint16_t structBytes;     // sizeof(DiskSongV3) = 232
  SongSettings ps;          // 40 bytes
  uint32_t tapeFrame;
  uint8_t selectedAudioTrack;
  uint8_t selectedMidiTrack;
  uint16_t tunerRefTenthsEnc; // 0 = DEFAULT_TUNER_REF_TENTHS (440.0 Hz), else 4000..4800
  AudioTrackFxParams inputFx; // 7 bytes: Line/USB Audio Input FX
  uint8_t inputVol;           // 0..100 (80 = unity)
  int8_t masterEqLowHalfDb;   // -48..+24 (-24.0..+12.0 dB, 0 = flat)
  uint8_t masterEqLowFreqEnc; // 0 = default (100 Hz), 1..231 = idx 0..230 (20..250 Hz)
  int8_t masterEqMidHalfDb;   // -48..+24 (-24.0..+12.0 dB, 0 = flat)
  uint8_t masterEqMidFreqEnc; // 0 = default (1.00 kHz), 1..136 = idx 0..135 (250..4000 Hz)
  int8_t masterEqHighHalfDb;  // -48..+24 (-24.0..+12.0 dB, 0 = flat)
  uint8_t masterEqHighFreqEnc;// 0 = default (8.00 kHz), 1..221 = idx 0..220 (4000..20000 Hz)
  uint8_t musicRootEnc;       // 0 = default (C = 0), 1..12 = root 0..11
  uint8_t musicScaleEnc;      // 0 = default (SCALE_MAJOR = 1), 1..15 = scale 0..14
  DiskAudioTrackV3 audio[NUM_AUDIO_TRACKS]; // 8 * 20 = 160 bytes
};

static_assert(sizeof(SongSettings) == 40, "SongSettings must remain 40 bytes for SONG.DAT layout compatibility");
static_assert(sizeof(DiskAudioTrackV3) == 20, "DiskAudioTrackV3 must be 20 bytes");
static_assert(sizeof(DiskSongV3) == 232, "DiskSongV3 must be 232 bytes");
static_assert(offsetof(DiskSystem, lastSongName) == 9, "DiskSystem v5 lastSongName offset must remain 9");
static_assert(offsetof(DiskSystem, usbChargeOffEnc) == 200, "DiskSystem v5 usbChargeOffEnc offset must remain 200");
static_assert(sizeof(DiskSystem) <= 512, "DiskSystem must fit in one 512-byte sector");
static_assert(sizeof(DiskSong) <= sizeof(chunk), "DiskSong must fit in RAM1 chunk buffer");
static_assert(256u + sizeof(DiskSong) <= 2048u && 2048u + sizeof(DiskSong) <= sizeof(chunk),
              "DiskSong v2/v3 staging slices must fit in RAM1 chunk buffer");

FLASHMEM static void syncSdCard() {
  if (SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }
}

static uint8_t savedUsbChargeOffEnc = 0;
static char curMidiMapPresetName[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = "";
static bool sysSettingsDirty = false;
static uint32_t sysSettingsDirtyAtMs = 0;

FLASHMEM static void midiMapPresetFileByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s.mmap", MIDI_MAPS_DIR, name);
}

FLASHMEM void markSystemSettingsDirty() {
  sysSettingsDirty = true;
  sysSettingsDirtyAtMs = millis();
}

FLASHMEM void flushSystemSettingsIfDirty(bool force) {
  if (!sysSettingsDirty) return;
  if (!force && (int32_t)(millis() - sysSettingsDirtyAtMs) < 500) return;
  saveSystemSettings();
}

FLASHMEM bool saveSystemSettings() {
  sysSettingsDirty = false;
  ensureSongsRootDir();
  if (!SD.sdfs.exists(INST_PRESETS_DIR)) {
    SD.sdfs.mkdir(INST_PRESETS_DIR);
  }
  if (!SD.sdfs.exists(SOUNDFONTS_DIR)) {
    SD.sdfs.mkdir(SOUNDFONTS_DIR);
  }
  if (!SD.sdfs.exists(SAMPLES_DIR)) {
    SD.sdfs.mkdir(SAMPLES_DIR);
  }
  char path[32];
  snprintf(path, sizeof(path), "%s/SYSTEM.DAT", ROOT_DIR);
  FsFile f = SD.sdfs.open(path, O_RDWR | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;
  const SystemSettings &ss = systemSettings();
  DiskSystem ds{};
  memcpy(ds.magic, "M8SY", 4);
  ds.version = 5;
  ds.ss.brightness = ss.brightness;
  ds.ss.metroVolume = ss.metroVolume;
  snprintf(ds.lastSongName, sizeof(ds.lastSongName), "%s", lastActiveSongName);
  const MidiCcMapEntry *gSrc = midiMapGlobalTable();
  memcpy(ds.globalMidiMap, gSrc, sizeof(ds.globalMidiMap));
  if (board.supportsUsbChargeControl()) {
    savedUsbChargeOffEnc = ss.usbChargeWhileOn ? 0u : 1u;
  }
  ds.usbChargeOffEnc = savedUsbChargeOffEnc;
  memcpy(ds.globalMidiMapExt, gSrc + LEGACY_MIDI_TARGET_COUNT_V5, sizeof(ds.globalMidiMapExt));
  snprintf(ds.activeMidiMapPreset, sizeof(ds.activeMidiMapPreset), "%s", curMidiMapPresetName);
  memset(chunk, 0, 512);
  memcpy(chunk, &ds, sizeof(ds));
  bool ok = (f.write(chunk, sizeof(ds)) == (int)sizeof(ds));
  f.truncate();
  f.sync();
  f.close();
  syncSdCard();
  return ok;
}

FLASHMEM static bool loadSystemSettingsFromDisk() {
  char path[32];
  snprintf(path, sizeof(path), "%s/SYSTEM.DAT", ROOT_DIR);
  FsFile f = SD.sdfs.open(path, O_RDONLY);
  if (!f.isOpen()) return false;
  memset(chunk, 0, 512);
  int rd = f.read(chunk, 512);
  f.close();
  if (rd < 6) return false;

  char magic[4];
  uint16_t ver = 0;
  memcpy(magic, chunk, 4);
  memcpy(&ver, (const uint8_t *)chunk + 4, 2);
  if (memcmp(magic, "M8SY", 4) != 0) return false;

  SystemSettings &ss = systemSettings();
  constexpr int MIN_V5_SIZE = 4 + 2 + (int)sizeof(LegacySystemSettingsV4) + 1;
  if (ver == 5 && rd >= MIN_V5_SIZE) {
    DiskSystem ds{};
    constexpr size_t LEGACY_V5_164_EXT = 164u - (size_t)LEGACY_MIDI_TARGET_COUNT_V5;
    constexpr size_t LEGACY_V5_164_PRESET_OFF =
        offsetof(DiskSystem, globalMidiMapExt) + LEGACY_V5_164_EXT * sizeof(MidiCcMapEntry);
    constexpr size_t LEGACY_V5_164_SIZE =
        LEGACY_V5_164_PRESET_OFF + sizeof(ds.activeMidiMapPreset);
    if ((size_t)rd == LEGACY_V5_164_SIZE) {
      // Pre-Phase4 SYSTEM.DAT v5 (164 global MIDI targets before MIDI_TGT_TAPE_BRAKE):
      // copy the 75 legacy ext entries and preserve activeMidiMapPreset at its 351-byte offset.
      memcpy(&ds, chunk, LEGACY_V5_164_PRESET_OFF);
      memcpy(ds.activeMidiMapPreset,
             reinterpret_cast<const uint8_t *>(chunk) + LEGACY_V5_164_PRESET_OFF,
             sizeof(ds.activeMidiMapPreset));
    } else {
      memcpy(&ds, chunk, min((size_t)rd, sizeof(DiskSystem)));
    }
    ss.brightness = (uint8_t)constrain((int)ds.ss.brightness, (int)MIN_BRIGHTNESS, (int)MAX_BRIGHTNESS);
    ss.metroVolume = (uint8_t)constrain((int)ds.ss.metroVolume, 0, (int)VOLUME_MAX);
    savedUsbChargeOffEnc = (ds.usbChargeOffEnc != 0) ? 1u : 0u;
    ss.usbChargeWhileOn = board.supportsUsbChargeControl() ? (savedUsbChargeOffEnc == 0) : true;
    ds.lastSongName[MAX_SONG_NAME_LEN] = '\0';
    sanitizeSongName(ds.lastSongName, lastActiveSongName, sizeof(lastActiveSongName));
    ds.activeMidiMapPreset[MAX_MIDI_MAP_PRESET_NAME_LEN] = '\0';
    sanitizeSongName(ds.activeMidiMapPreset, curMidiMapPresetName, sizeof(curMidiMapPresetName));
    if (curMidiMapPresetName[0] != '\0') {
      char mmPath[64];
      midiMapPresetFileByName(curMidiMapPresetName, mmPath, sizeof(mmPath));
      if (!SD.sdfs.exists(mmPath)) {
        curMidiMapPresetName[0] = '\0';
      }
    }
    MidiCcMapEntry *gMap = midiMapGlobalTableMut();
    for (int i = 0; i < MIDI_TARGET_COUNT; i++) {
      const MidiCcMapEntry &src = (i < LEGACY_MIDI_TARGET_COUNT_V5)
                                      ? ds.globalMidiMap[i]
                                      : ds.globalMidiMapExt[i - LEGACY_MIDI_TARGET_COUNT_V5];
      uint8_t ch = src.channel;
      if (ch > MIDI_MAP_CH_ALL) ch = MIDI_MAP_CH_OFF;
      gMap[i].channel = ch;
      gMap[i].cc = src.cc & 0x7F;
    }
    midiMapRebuildMask();
    applySystemSettings();
    return true;
  }
  constexpr int LEGACY_V4_SIZE = 4 + 2 + (int)sizeof(LegacySystemSettingsV4);
  if (ver == 4 && rd >= LEGACY_V4_SIZE) {
    DiskSystemV4 ds4{};
    memcpy(&ds4, chunk, min((size_t)rd, sizeof(DiskSystemV4)));
    ss.brightness = (uint8_t)constrain((int)ds4.ss.brightness, (int)MIN_BRIGHTNESS, (int)MAX_BRIGHTNESS);
    ss.metroVolume = (uint8_t)constrain((int)ds4.ss.metroVolume, 0, (int)VOLUME_MAX);
    savedUsbChargeOffEnc = 0u;
    ss.usbChargeWhileOn = true;
    ds4.lastSongName[MAX_SONG_NAME_LEN] = '\0';
    sanitizeSongName(ds4.lastSongName, lastActiveSongName, sizeof(lastActiveSongName));
    curMidiMapPresetName[0] = '\0';
    MidiCcMapEntry *gMap = midiMapGlobalTableMut();
    for (int i = 0; i < MIDI_TARGET_COUNT; i++) {
      if (i < LEGACY_MIDI_TARGET_COUNT_V5) {
        uint8_t ch = ds4.globalMidiMap[i].channel;
        if (ch > MIDI_MAP_CH_ALL) ch = MIDI_MAP_CH_OFF;
        gMap[i].channel = ch;
        gMap[i].cc = ds4.globalMidiMap[i].cc & 0x7F;
      } else {
        gMap[i].channel = MIDI_MAP_CH_OFF;
        gMap[i].cc = 0;
      }
    }
    midiMapRebuildMask();
    applySystemSettings();
    return true;
  }
  if (ver == 3 && rd >= 7) {
    uint8_t oldBright = *((const uint8_t *)chunk + 6);
    ss.brightness = (oldBright == 125)
                        ? DEFAULT_BRIGHTNESS
                        : (uint8_t)constrain(((int)oldBright * 100 + 127) / 255,
                                             (int)MIN_BRIGHTNESS, (int)MAX_BRIGHTNESS);
    ss.metroVolume = DEFAULT_METRO_VOLUME;
    savedUsbChargeOffEnc = 0u;
    ss.usbChargeWhileOn = true;
    curMidiMapPresetName[0] = '\0';
    applySystemSettings();
    return true;
  }
  return false;
}

FLASHMEM static void rebuildTrackOverviewFromFile(int t) {
  Track &tr = tracks[t];
  tr.clearWavePeaks();
  if (!tr.file.isOpen() || tr.recordedFrames == 0) {
    tr.overviewVersion++;
    return;
  }
  const uint32_t bpf = audioTrackBytesPerFrame(t);
  const bool isMono = isAudioTrackMono(t);
  const uint32_t totalF = min(tr.recordedFrames, (uint32_t)MAX_REC_FRAMES);
  if (!tr.file.seekSet(WAV_DATA_OFFSET)) {
    tr.overviewVersion++;
    return;
  }

  uint32_t framePos = 0;
  int curBin = 0;
  uint16_t binMaxAbs = 0;
  while (framePos < totalF) {
    uint32_t toRead = min((uint32_t)CHUNK_FRAMES, totalF - framePos);
    int rd = tr.file.read(chunk, toRead * bpf);
    uint32_t got = (rd > 0) ? ((uint32_t)rd / bpf) : 0;
    if (got == 0) break;

    if (isMono) {
      const int16_t *mono = reinterpret_cast<const int16_t *>(chunk);
      for (uint32_t i = 0; i < got; i += 4) {
        uint16_t a = (uint16_t)abs((int)mono[i]);
        int bin = (int)((framePos + i) / FRAMES_PER_PEAK_BIN);
        if (bin >= WAVE_PEAK_BINS) bin = WAVE_PEAK_BINS - 1;
        if (bin != curBin) {
          uint8_t pk = (uint8_t)min(255, (int)(sqrtf((float)binMaxAbs / 32768.0f) * 255.0f + 0.5f));
          tr.setWavePeak(curBin, pk);
          curBin = bin;
          binMaxAbs = a;
        } else if (a > binMaxAbs) {
          binMaxAbs = a;
        }
      }
    } else {
      for (uint32_t i = 0; i < got; i += 4) {
        uint32_t v = chunk[i];
        int16_t l = (int16_t)(v & 0xFFFF);
        int16_t r = (int16_t)(v >> 16);
        uint16_t a = (uint16_t)max(abs((int)l), abs((int)r));
        int bin = (int)((framePos + i) / FRAMES_PER_PEAK_BIN);
        if (bin >= WAVE_PEAK_BINS) bin = WAVE_PEAK_BINS - 1;
        if (bin != curBin) {
          uint8_t pk = (uint8_t)min(255, (int)(sqrtf((float)binMaxAbs / 32768.0f) * 255.0f + 0.5f));
          tr.setWavePeak(curBin, pk);
          curBin = bin;
          binMaxAbs = a;
        } else if (a > binMaxAbs) {
          binMaxAbs = a;
        }
      }
    }
    framePos += got;
  }
  if (framePos > 0) {
    uint8_t pk = (uint8_t)min(255, (int)(sqrtf((float)binMaxAbs / 32768.0f) * 255.0f + 0.5f));
    tr.setWavePeak(curBin, pk);
  }
  tr.overviewVersion++;
}

FLASHMEM static void removeFlatDirFilesAndRmdir(const char *dirPath) {
  if (!SD.sdfs.exists(dirPath)) return;
  FsFile dir = SD.sdfs.open(dirPath, O_RDONLY);
  if (dir.isOpen()) {
    FsFile ent;
    while (ent.openNext(&dir, O_RDONLY)) {
      bool isSub = ent.isDir();
      char fName[96] = {};
      ent.getName(fName, sizeof(fName));
      ent.close();
      if (!isSub && fName[0] != '\0' && strcmp(fName, ".") != 0 && strcmp(fName, "..") != 0) {
        char fPath[192];
        snprintf(fPath, sizeof(fPath), "%s/%s", dirPath, fName);
        SD.sdfs.remove(fPath);
      }
    }
    dir.close();
  }
  SD.sdfs.rmdir(dirPath);
}

FLASHMEM static void removeSongSubfolder(const char *dPath, const char *subName) {
  char subDir[80];
  snprintf(subDir, sizeof(subDir), "%s/%s", dPath, subName);
  if (!SD.sdfs.exists(subDir)) return;
  FsFile sub = SD.sdfs.open(subDir, O_RDONLY);
  if (sub.isOpen()) {
    FsFile ent;
    while (ent.openNext(&sub, O_RDONLY)) {
      bool isSub = ent.isDir();
      char fName[96] = {};
      ent.getName(fName, sizeof(fName));
      ent.close();
      if (fName[0] != '\0' && strcmp(fName, ".") != 0 && strcmp(fName, "..") != 0) {
        char fPath[176];
        snprintf(fPath, sizeof(fPath), "%s/%s", subDir, fName);
        if (isSub) {
          removeFlatDirFilesAndRmdir(fPath);
        } else {
          SD.sdfs.remove(fPath);
        }
      }
    }
    sub.close();
  }
  SD.sdfs.rmdir(subDir);
}

// Remove all song files inside /Capstan/<folderName> and attempt to rmdir
FLASHMEM static void removeSongFolderFiles(const char *folderName) {
  if (!folderName || !folderName[0]) return;
  samplerInvalidateAllStreams();
  char mPath[64], iPath[64], pPath[64], dPath[64], expPath[96];
  songDirByName(folderName, dPath, sizeof(dPath));
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    char wPath[80];
    trackWavByName(folderName, t, wPath, sizeof(wPath));
    if (SD.sdfs.exists(wPath)) SD.sdfs.remove(wPath);
    snprintf(wPath, sizeof(wPath), "%s/TRACK%d.WAV", dPath, t + 1);
    if (SD.sdfs.exists(wPath)) SD.sdfs.remove(wPath);
  }
  midiDatByName(folderName, mPath, sizeof(mPath));
  if (SD.sdfs.exists(mPath)) SD.sdfs.remove(mPath);
  instDatByName(folderName, iPath, sizeof(iPath));
  if (SD.sdfs.exists(iPath)) SD.sdfs.remove(iPath);
  songDatByName(folderName, pPath, sizeof(pPath));
  if (SD.sdfs.exists(pPath)) SD.sdfs.remove(pPath);
  snprintf(expPath, sizeof(expPath), "%s/%s.wav", dPath, folderName);
  if (SD.sdfs.exists(expPath)) SD.sdfs.remove(expPath);
  removeSongSubfolder(dPath, "AUDIO");
  removeSongSubfolder(dPath, "INSTRUMENTS");
  removeSongSubfolder(dPath, "MIDI");
  removeSongSubfolder(dPath, "MIDI_MSGS");
  removeSongSubfolder(dPath, "SAMPLES");
  if (SD.sdfs.exists(dPath)) SD.sdfs.rmdir(dPath);
}

// Check if /Capstan/<folderName> is a valid saved song on disk
FLASHMEM static bool inspectSongFolder(const char *folderName, bool cleanUnsavedOrGhost) {
  char pPath[64];
  songDatByName(folderName, pPath, sizeof(pPath));
  if (!SD.sdfs.exists(pPath)) {
    if (cleanUnsavedOrGhost) {
      // Unsaved temporary folder without SONG.DAT: remove any leftover scratch files
      removeSongFolderFiles(folderName);
    }
    return false;
  }

  FsFile pf = SD.sdfs.open(pPath, O_RDONLY);
  if (!pf.isOpen()) return false;

  bool hasValidDat = false;
  char magic[4] = {};
  uint16_t ver = 0;
  if (pf.read(magic, 4) == 4 && memcmp(magic, "M8PR", 4) == 0 &&
      pf.read(&ver, 2) == 2 && (ver == 2 || ver == DISK_SONG_VERSION)) {
    hasValidDat = true;
  }
  pf.close();

  if (!hasValidDat && cleanUnsavedOrGhost) {
    removeSongFolderFiles(folderName);
  }
  return hasValidDat;
}

FLASHMEM void scanSongFolders() {
  numSavedSongs = 0;
  ensureSongsRootDir();

  FsFile root = SD.sdfs.open(SONGS_DIR, O_RDONLY);
  if (!root.isOpen()) return;

  FsFile entry;
  while (entry.openNext(&root, O_RDONLY)) {
    bool isSubDir = entry.isDir();
    char nameBuf[64] = {};
    entry.getName(nameBuf, sizeof(nameBuf));
    entry.close();

    if (!isSubDir) continue;
    if (nameBuf[0] == '\0' || nameBuf[0] == '.' || nameBuf[0] == '_') continue;
    if (strlen(nameBuf) > MAX_SONG_NAME_LEN) continue;

    char clean[MAX_SONG_NAME_LEN + 1];
    sanitizeSongName(nameBuf, clean, sizeof(clean));
    if (clean[0] == '\0' || strcasecmp(clean, nameBuf) != 0) continue;
    if (strcasecmp(clean, "SAMPLES") == 0 || strcasecmp(clean, "INSTRUMENTS") == 0 ||
        strcasecmp(clean, "MIDI_MSGS") == 0) continue;

    // Do not delete the currently active unsaved session folder while scanning in-session
    bool isActiveUnsaved = (!songSaved && strcasecmp(clean, activeSongName) == 0);
    if (inspectSongFolder(clean, !isActiveUnsaved)) {
      if (numSavedSongs < MAX_SONGS) {
        snprintf(songList[numSavedSongs], MAX_SONG_NAME_LEN + 1, "%s", clean);
        numSavedSongs++;
      }
    }
  }
  root.close();

  // Sort songList alphabetically (case-insensitive insertion sort)
  for (int i = 1; i < numSavedSongs; i++) {
    char key[MAX_SONG_NAME_LEN + 1];
    memcpy(key, songList[i], sizeof(key));
    int j = i - 1;
    while (j >= 0 && strcasecmp(songList[j], key) > 0) {
      memcpy(songList[j + 1], songList[j], sizeof(key));
      j--;
    }
    memcpy(songList[j + 1], key, sizeof(key));
  }
}

// ============================================================================
// Playlist Files (/Capstan/PLAYLISTS/<NAME>.plst — Ordered List of Song Names)
// ============================================================================
DMAMEM static char playlistList[MAX_PLAYLISTS][MAX_PLAYLIST_NAME_LEN + 1];
static int numSavedPlaylists = 0;

FLASHMEM static void playlistFileByName(const char *name, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s.plst", PLAYLISTS_DIR, name);
}

FLASHMEM int playlistCount() {
  return numSavedPlaylists;
}

FLASHMEM const char *playlistNameAt(int index) {
  if (index < 0 || index >= numSavedPlaylists) return "";
  return playlistList[index];
}

FLASHMEM int findPlaylistIndex(const char *name) {
  if (!name || !name[0]) return -1;
  for (int i = 0; i < numSavedPlaylists; i++) {
    if (strcasecmp(playlistList[i], name) == 0) return i;
  }
  return -1;
}

FLASHMEM static void nextDefaultPlaylistName(char *out, size_t sz) {
  for (int n = 1; n <= 999; n++) {
    char cand[MAX_PLAYLIST_NAME_LEN + 1];
    snprintf(cand, sizeof(cand), "LIST_%03u", (unsigned)(n % 1000));
    if (findPlaylistIndex(cand) < 0) {
      char pPath[64];
      playlistFileByName(cand, pPath, sizeof(pPath));
      if (!SD.sdfs.exists(pPath)) {
        snprintf(out, sz, "%s", cand);
        return;
      }
    }
  }
  snprintf(out, sz, "LIST_001");
}

FLASHMEM void scanPlaylistFiles() {
  numSavedPlaylists = 0;
  ensureSongsRootDir();

  FsFile dir = SD.sdfs.open(PLAYLISTS_DIR, O_RDONLY);
  if (!dir.isOpen()) return;

  FsFile entry;
  while (entry.openNext(&dir, O_RDONLY)) {
    bool isSubDir = entry.isDir();
    char nameBuf[64] = {};
    entry.getName(nameBuf, sizeof(nameBuf));
    entry.close();

    if (isSubDir || nameBuf[0] == '\0' || nameBuf[0] == '.') continue;
    size_t len = strlen(nameBuf);
    if (len < 6 || strcasecmp(nameBuf + len - 5, ".plst") != 0) continue;

    size_t baseLen = len - 5;
    if (baseLen > MAX_PLAYLIST_NAME_LEN) continue;
    char base[MAX_PLAYLIST_NAME_LEN + 1] = {};
    memcpy(base, nameBuf, baseLen);
    base[baseLen] = '\0';

    char clean[MAX_PLAYLIST_NAME_LEN + 1] = {};
    sanitizeSongName(base, clean, sizeof(clean));
    if (clean[0] == '\0' || strcasecmp(clean, base) != 0) continue;

    if (numSavedPlaylists < MAX_PLAYLISTS) {
      snprintf(playlistList[numSavedPlaylists], MAX_PLAYLIST_NAME_LEN + 1, "%s", clean);
      numSavedPlaylists++;
    }
  }
  dir.close();

  for (int i = 1; i < numSavedPlaylists; i++) {
    char key[MAX_PLAYLIST_NAME_LEN + 1];
    memcpy(key, playlistList[i], sizeof(key));
    int j = i - 1;
    while (j >= 0 && strcasecmp(playlistList[j], key) > 0) {
      memcpy(playlistList[j + 1], playlistList[j], sizeof(key));
      j--;
    }
    memcpy(playlistList[j + 1], key, sizeof(key));
  }
}

FLASHMEM bool savePlaylistSongs(const char *playlistName, const char songs[][MAX_SONG_NAME_LEN + 1], int count) {
  char clean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(playlistName, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  ensureSongsRootDir();
  char pPath[64];
  playlistFileByName(clean, pPath, sizeof(pPath));

  // Stage text content through RAM1 chunk for DMA_SDIO safety
  char *buf = reinterpret_cast<char *>(chunk);
  const size_t cap = sizeof(chunk);
  size_t pos = 0;

  if (songs != nullptr && count > 0) {
    int limit = min(count, MAX_SONGS_PER_PLAYLIST);
    for (int i = 0; i < limit; i++) {
      char sClean[MAX_SONG_NAME_LEN + 1] = {};
      sanitizeSongName(songs[i], sClean, sizeof(sClean));
      if (sClean[0] == '\0') continue;
      size_t sLen = strlen(sClean);
      if (pos + sLen + 2 >= cap) break;
      memcpy(buf + pos, sClean, sLen);
      pos += sLen;
      buf[pos++] = '\n';
    }
  }

  FsFile f = SD.sdfs.open(pPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;
  bool ok = true;
  if (pos > 0) {
    ok = (f.write(buf, pos) == pos);
  }
  f.truncate();
  f.sync();
  f.close();
  syncSdCard();
  return ok;
}

FLASHMEM int loadPlaylistSongs(const char *playlistName, char outSongs[][MAX_SONG_NAME_LEN + 1], int maxSongs) {
  if (!outSongs || maxSongs <= 0) return 0;
  char clean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(playlistName, clean, sizeof(clean));
  if (clean[0] == '\0') return 0;

  char pPath[64];
  playlistFileByName(clean, pPath, sizeof(pPath));
  FsFile f = SD.sdfs.open(pPath, O_RDONLY);
  if (!f.isOpen()) return 0;

  char *buf = reinterpret_cast<char *>(chunk);
  int rd = f.read(buf, sizeof(chunk) - 1);
  f.close();
  if (rd <= 0) return 0;
  buf[rd] = '\0';

  int count = 0;
  int i = 0;
  while (i < rd && count < maxSongs) {
    while (i < rd && (buf[i] == '\r' || buf[i] == '\n' || buf[i] == ' ' || buf[i] == '\t')) i++;
    if (i >= rd) break;
    int start = i;
    while (i < rd && buf[i] != '\r' && buf[i] != '\n') i++;
    int len = i - start;
    char line[32] = {};
    int copyLen = min(len, (int)sizeof(line) - 1);
    memcpy(line, buf + start, copyLen);
    line[copyLen] = '\0';

    char sClean[MAX_SONG_NAME_LEN + 1] = {};
    sanitizeSongName(line, sClean, sizeof(sClean));
    if (sClean[0] != '\0') {
      snprintf(outSongs[count], MAX_SONG_NAME_LEN + 1, "%s", sClean);
      count++;
    }
  }
  return count;
}

FLASHMEM bool createEmptyPlaylistFile(const char *name, char *outCleanName, size_t outSz) {
  ensureSongsRootDir();
  scanPlaylistFiles();

  char clean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') {
    nextDefaultPlaylistName(clean, sizeof(clean));
  }
  if (!savePlaylistSongs(clean, nullptr, 0)) return false;
  scanPlaylistFiles();
  if (outCleanName && outSz > 0) {
    snprintf(outCleanName, outSz, "%s", clean);
  }
  return true;
}

FLASHMEM bool renamePlaylistFile(const char *oldName, const char *newName, char *outCleanName, size_t outSz) {
  char oldClean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  char newClean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(oldName, oldClean, sizeof(oldClean));
  sanitizeSongName(newName, newClean, sizeof(newClean));
  if (oldClean[0] == '\0' || newClean[0] == '\0') return false;

  if (strcasecmp(oldClean, newClean) == 0) {
    if (outCleanName && outSz > 0) snprintf(outCleanName, outSz, "%s", oldClean);
    return true;
  }

  char oldPath[64], newPath[64];
  playlistFileByName(oldClean, oldPath, sizeof(oldPath));
  playlistFileByName(newClean, newPath, sizeof(newPath));
  if (!SD.sdfs.exists(oldPath)) return false;
  if (SD.sdfs.exists(newPath)) {
    SD.sdfs.remove(newPath);
  }
  if (!SD.sdfs.rename(oldPath, newPath)) return false;
  syncSdCard();
  scanPlaylistFiles();
  if (outCleanName && outSz > 0) {
    snprintf(outCleanName, outSz, "%s", newClean);
  }
  return true;
}

FLASHMEM bool storagePlaylistNewTargetExists(const char *name, char *outLabel, size_t labelSz) {
  char clean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;
  char pPath[64];
  playlistFileByName(clean, pPath, sizeof(pPath));
  if (!SD.sdfs.exists(pPath)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s.PLST", clean);
  }
  return true;
}

FLASHMEM bool storagePlaylistRenameTargetExists(const char *oldName, const char *newName,
                                                char *outLabel, size_t labelSz) {
  char oldClean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  char newClean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(oldName, oldClean, sizeof(oldClean));
  sanitizeSongName(newName, newClean, sizeof(newClean));
  if (oldClean[0] == '\0' || newClean[0] == '\0') return false;
  if (strcasecmp(oldClean, newClean) == 0) return false;
  char newPath[64];
  playlistFileByName(newClean, newPath, sizeof(newPath));
  if (!SD.sdfs.exists(newPath)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s.PLST", newClean);
  }
  return true;
}

FLASHMEM bool deletePlaylistFile(const char *name) {
  char clean[MAX_PLAYLIST_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  char pPath[64];
  playlistFileByName(clean, pPath, sizeof(pPath));
  if (!SD.sdfs.exists(pPath)) return false;
  bool ok = SD.sdfs.remove(pPath);
  syncSdCard();
  scanPlaylistFiles();
  return ok;
}

// ============================================================================
// Global MIDI Mapping Presets (/Capstan/MIDI_MAPS/<NAME>.mmap)
// ============================================================================
static char (*const midiMapPresetList)[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] =
    reinterpret_cast<char (*)[MAX_MIDI_MAP_PRESET_NAME_LEN + 1]>(sharedBrowserPool);
static_assert(MAX_MIDI_MAP_PRESETS * (MAX_MIDI_MAP_PRESET_NAME_LEN + 1) <= 2048,
              "midiMapPresetList must fit in sharedBrowserPool");
static int numSavedMidiMapPresets = 0;

static constexpr uint16_t DISK_MIDI_MAP_PRESET_VERSION = 1;
struct DiskMidiMapPreset {
  char magic[4];       // "M8MM"
  uint16_t version;    // 1
  uint16_t entryCount; // MIDI_TARGET_COUNT
  MidiCcMapEntry entries[MIDI_TARGET_COUNT];
};
static_assert(sizeof(DiskMidiMapPreset) <= 512, "DiskMidiMapPreset must fit in one 512-byte sector");

FLASHMEM const char *activeMidiMapPresetName() {
  return curMidiMapPresetName;
}

FLASHMEM void clearActiveMidiMapPresetName() {
  curMidiMapPresetName[0] = '\0';
}

FLASHMEM int midiMapPresetCount() {
  return numSavedMidiMapPresets;
}

FLASHMEM const char *midiMapPresetNameAt(int index) {
  if (index < 0 || index >= numSavedMidiMapPresets) return "";
  return midiMapPresetList[index];
}

FLASHMEM int findMidiMapPresetIndex(const char *name) {
  if (!name || !name[0]) return -1;
  for (int i = 0; i < numSavedMidiMapPresets; i++) {
    if (strcasecmp(midiMapPresetList[i], name) == 0) return i;
  }
  return -1;
}

FLASHMEM static void nextDefaultMidiMapPresetName(char *out, size_t sz) {
  for (int n = 1; n <= 999; n++) {
    char cand[MAX_MIDI_MAP_PRESET_NAME_LEN + 1];
    snprintf(cand, sizeof(cand), "MAP_%03u", (unsigned)(n % 1000));
    if (findMidiMapPresetIndex(cand) < 0) {
      char mmPath[64];
      midiMapPresetFileByName(cand, mmPath, sizeof(mmPath));
      if (!SD.sdfs.exists(mmPath)) {
        snprintf(out, sz, "%s", cand);
        return;
      }
    }
  }
  snprintf(out, sz, "MAP_001");
}

FLASHMEM void scanMidiMapPresetFiles() {
  numSavedMidiMapPresets = 0;
  ensureSongsRootDir();

  FsFile dir = SD.sdfs.open(MIDI_MAPS_DIR, O_RDONLY);
  if (!dir.isOpen()) return;

  FsFile entry;
  while (entry.openNext(&dir, O_RDONLY)) {
    bool isSubDir = entry.isDir();
    char nameBuf[64] = {};
    entry.getName(nameBuf, sizeof(nameBuf));
    entry.close();

    if (isSubDir || nameBuf[0] == '\0' || nameBuf[0] == '.') continue;
    size_t len = strlen(nameBuf);
    if (len < 6 || strcasecmp(nameBuf + len - 5, ".mmap") != 0) continue;

    size_t baseLen = len - 5;
    if (baseLen > MAX_MIDI_MAP_PRESET_NAME_LEN) continue;
    char base[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = {};
    memcpy(base, nameBuf, baseLen);
    base[baseLen] = '\0';

    char clean[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = {};
    sanitizeSongName(base, clean, sizeof(clean));
    if (clean[0] == '\0' || strcasecmp(clean, base) != 0) continue;

    if (numSavedMidiMapPresets < MAX_MIDI_MAP_PRESETS) {
      snprintf(midiMapPresetList[numSavedMidiMapPresets], MAX_MIDI_MAP_PRESET_NAME_LEN + 1, "%s", clean);
      numSavedMidiMapPresets++;
    }
  }
  dir.close();

  for (int i = 1; i < numSavedMidiMapPresets; i++) {
    char key[MAX_MIDI_MAP_PRESET_NAME_LEN + 1];
    memcpy(key, midiMapPresetList[i], sizeof(key));
    int j = i - 1;
    while (j >= 0 && strcasecmp(midiMapPresetList[j], key) > 0) {
      memcpy(midiMapPresetList[j + 1], midiMapPresetList[j], sizeof(key));
      j--;
    }
    memcpy(midiMapPresetList[j + 1], key, sizeof(key));
  }
}

FLASHMEM bool storageMidiMapPresetTargetExists(const char *name, char *outLabel, size_t labelSz) {
  char clean[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;
  char mmPath[64];
  midiMapPresetFileByName(clean, mmPath, sizeof(mmPath));
  if (!SD.sdfs.exists(mmPath)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s.MMAP", clean);
  }
  return true;
}

FLASHMEM bool saveMidiMapPresetFile(const char *name, char *outCleanName, size_t outSz) {
  ensureSongsRootDir();
  scanMidiMapPresetFiles();

  char clean[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') {
    nextDefaultMidiMapPresetName(clean, sizeof(clean));
  }

  char mmPath[64];
  midiMapPresetFileByName(clean, mmPath, sizeof(mmPath));

  DiskMidiMapPreset dp{};
  memcpy(dp.magic, "M8MM", 4);
  dp.version = DISK_MIDI_MAP_PRESET_VERSION;
  dp.entryCount = (uint16_t)MIDI_TARGET_COUNT;
  memcpy(dp.entries, midiMapGlobalTable(), sizeof(dp.entries));

  memset(chunk, 0, 512);
  memcpy(chunk, &dp, sizeof(dp));

  FsFile f = SD.sdfs.open(mmPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;
  bool ok = (f.write(chunk, sizeof(dp)) == (int)sizeof(dp));
  f.truncate();
  f.sync();
  f.close();
  syncSdCard();
  if (!ok) return false;

  snprintf(curMidiMapPresetName, sizeof(curMidiMapPresetName), "%s", clean);
  saveSystemSettings();
  scanMidiMapPresetFiles();
  if (outCleanName && outSz > 0) {
    snprintf(outCleanName, outSz, "%s", clean);
  }
  return true;
}

FLASHMEM bool loadMidiMapPresetFile(const char *name) {
  char clean[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  char mmPath[64];
  midiMapPresetFileByName(clean, mmPath, sizeof(mmPath));
  FsFile f = SD.sdfs.open(mmPath, O_RDONLY);
  if (!f.isOpen()) return false;

  memset(chunk, 0, 512);
  int rd = f.read(chunk, 512);
  f.close();
  if (rd < 8) return false;

  DiskMidiMapPreset dp{};
  memcpy(&dp, chunk, min((size_t)rd, sizeof(DiskMidiMapPreset)));
  if (memcmp(dp.magic, "M8MM", 4) != 0 || dp.version != DISK_MIDI_MAP_PRESET_VERSION) {
    return false;
  }

  int availEntries = (rd - 8) / (int)sizeof(MidiCcMapEntry);
  int count = min((int)dp.entryCount, min(availEntries, (int)MIDI_TARGET_COUNT));

  midiMapCancelLearn();
  midiMapResetGlobal();
  MidiCcMapEntry *gMap = midiMapGlobalTableMut();
  for (int i = 0; i < count; i++) {
    uint8_t ch = dp.entries[i].channel;
    if (ch > MIDI_MAP_CH_ALL) ch = MIDI_MAP_CH_OFF;
    gMap[i].channel = ch;
    gMap[i].cc = dp.entries[i].cc & 0x7F;
  }
  midiMapRebuildMask();

  snprintf(curMidiMapPresetName, sizeof(curMidiMapPresetName), "%s", clean);
  saveSystemSettings();
  return true;
}

FLASHMEM bool deleteMidiMapPresetFile(const char *name) {
  char clean[MAX_MIDI_MAP_PRESET_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  char mmPath[64];
  midiMapPresetFileByName(clean, mmPath, sizeof(mmPath));
  if (!SD.sdfs.exists(mmPath)) return false;
  bool ok = SD.sdfs.remove(mmPath);
  syncSdCard();
  if (ok && curMidiMapPresetName[0] != '\0' && strcasecmp(curMidiMapPresetName, clean) == 0) {
    curMidiMapPresetName[0] = '\0';
    saveSystemSettings();
  }
  scanMidiMapPresetFiles();
  return ok;
}

// ============================================================================
// Per-Song MIDI MSG Sender Presets (/Capstan/SONGS/<Song>/MIDI_MSGS/<NAME>.mmsg)
// ============================================================================
static constexpr int MAX_MIDI_MSG_PRESETS = 64;
static char (*const midiMsgPresetList)[MAX_SONG_NAME_LEN + 1] =
    reinterpret_cast<char (*)[MAX_SONG_NAME_LEN + 1]>(sharedBrowserPool);
static_assert(MAX_MIDI_MSG_PRESETS * (MAX_SONG_NAME_LEN + 1) <= 2048,
              "midiMsgPresetList must fit in sharedBrowserPool");
static uint8_t numSavedMidiMsgPresets = 0;

static constexpr uint16_t DISK_MIDI_MSG_PRESET_VERSION = 1;
struct DiskMidiMsgPreset {
  char magic[4];       // "M8MS"
  uint16_t version;    // 1
  uint16_t reserved;   // 0
  MidiMsgPackage pkg;
  uint8_t pad;
};
static_assert(sizeof(DiskMidiMsgPreset) <= 512, "DiskMidiMsgPreset must fit in one 512-byte sector");

FLASHMEM static void getSongMidiMsgsDir(char *outDir, size_t outCap) {
  const char *song = (activeSongName[0] != '\0') ? activeSongName : "SONG_001";
  snprintf(outDir, outCap, "%s/%s/MIDI_MSGS", SONGS_DIR, song);
}

FLASHMEM static void songMidiMsgFileByName(const char *cleanName, char *outPath, size_t outCap) {
  char dirPath[80];
  getSongMidiMsgsDir(dirPath, sizeof(dirPath));
  snprintf(outPath, outCap, "%s/%s.mmsg", dirPath, cleanName);
}

FLASHMEM int songMidiMsgPresetCount() {
  return (int)numSavedMidiMsgPresets;
}

FLASHMEM const char *songMidiMsgPresetNameAt(int index) {
  if (index < 0 || index >= (int)numSavedMidiMsgPresets) return "";
  return midiMsgPresetList[index];
}

FLASHMEM int findSongMidiMsgPresetIndex(const char *name) {
  if (!name || !name[0]) return -1;
  for (int i = 0; i < (int)numSavedMidiMsgPresets; i++) {
    if (strcasecmp(midiMsgPresetList[i], name) == 0) return i;
  }
  return -1;
}

FLASHMEM void scanSongMidiMsgPresets() {
  numSavedMidiMsgPresets = 0;
  char dirPath[80];
  getSongMidiMsgsDir(dirPath, sizeof(dirPath));

  FsFile dir = SD.sdfs.open(dirPath, O_RDONLY);
  if (!dir.isOpen()) return;

  FsFile entry;
  while (entry.openNext(&dir, O_RDONLY)) {
    bool isSubDir = entry.isDir();
    char nameBuf[64] = {};
    entry.getName(nameBuf, sizeof(nameBuf));
    entry.close();

    if (isSubDir || nameBuf[0] == '\0' || nameBuf[0] == '.') continue;
    size_t len = strlen(nameBuf);
    if (len < 6 || strcasecmp(nameBuf + len - 5, ".mmsg") != 0) continue;

    size_t baseLen = len - 5;
    if (baseLen > MAX_SONG_NAME_LEN) continue;
    char base[MAX_SONG_NAME_LEN + 1] = {};
    memcpy(base, nameBuf, baseLen);
    base[baseLen] = '\0';

    char clean[MAX_SONG_NAME_LEN + 1] = {};
    sanitizeSongName(base, clean, sizeof(clean));
    if (clean[0] == '\0' || strcasecmp(clean, base) != 0) continue;

    if ((int)numSavedMidiMsgPresets < MAX_MIDI_MSG_PRESETS) {
      snprintf(midiMsgPresetList[numSavedMidiMsgPresets], MAX_SONG_NAME_LEN + 1, "%s", clean);
      numSavedMidiMsgPresets++;
    }
  }
  dir.close();

  for (int i = 1; i < (int)numSavedMidiMsgPresets; i++) {
    char key[MAX_SONG_NAME_LEN + 1];
    memcpy(key, midiMsgPresetList[i], sizeof(key));
    int j = i - 1;
    while (j >= 0 && strcasecmp(midiMsgPresetList[j], key) > 0) {
      memcpy(midiMsgPresetList[j + 1], midiMsgPresetList[j], sizeof(key));
      j--;
    }
    memcpy(midiMsgPresetList[j + 1], key, sizeof(key));
  }
}

FLASHMEM void assignNextDefaultMidiMsgPresetName(char *out, size_t sz) {
  if (!out || sz == 0) return;
  for (int n = 1; n <= 99; n++) {
    char cand[MAX_SONG_NAME_LEN + 1];
    snprintf(cand, sizeof(cand), "MSG_%02u", (unsigned)n);
    char path[112];
    songMidiMsgFileByName(cand, path, sizeof(path));
    if (!SD.sdfs.exists(path)) {
      snprintf(out, sz, "%s", cand);
      return;
    }
  }
  snprintf(out, sz, "MSG_01");
}

FLASHMEM bool songMidiMsgPresetExists(const char *name, char *outLabel, size_t labelSz) {
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;
  char path[112];
  songMidiMsgFileByName(clean, path, sizeof(path));
  if (!SD.sdfs.exists(path)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s.MMSG", clean);
  }
  return true;
}

FLASHMEM bool loadSongMidiMsgPreset(const char *name, MidiMsgPackage &outPkg) {
  midiMsgPackageInitDefault(outPkg, false);
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  char path[112];
  songMidiMsgFileByName(clean, path, sizeof(path));
  FsFile f = SD.sdfs.open(path, O_RDONLY);
  if (!f.isOpen()) return false;

  DiskMidiMsgPreset rec{};
  int rd = f.read(&rec, sizeof(rec));
  f.close();
  if (rd < (int)sizeof(DiskMidiMsgPreset) - 1 ||
      memcmp(rec.magic, "M8MS", 4) != 0 ||
      rec.version != DISK_MIDI_MSG_PRESET_VERSION) {
    return false;
  }

  outPkg = rec.pkg;
  outPkg.songSelPort   = min(outPkg.songSelPort, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u));
  outPkg.transportPort = min(outPkg.transportPort, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u));
  outPkg.transportCmd  = min(outPkg.transportCmd, (uint8_t)(MIDI_MSG_TR_COUNT - 1u));
  outPkg.sppPort       = min(outPkg.sppPort, (uint8_t)(MIDI_MSG_PORT_COUNT - 1u));
  outPkg.sppOn         = outPkg.sppOn ? 1u : 0u;
  outPkg.bankPcDest    = (uint8_t)constrain((int)outPkg.bankPcDest, 1, (int)MIDI_MSG_DEST_MAX);
  outPkg.allNotesDest  = (uint8_t)constrain((int)outPkg.allNotesDest, 1, (int)MIDI_MSG_DEST_MAX);
  outPkg.allNotesOn    = outPkg.allNotesOn ? 1u : 0u;
  outPkg.allSoundsDest = (uint8_t)constrain((int)outPkg.allSoundsDest, 1, (int)MIDI_MSG_DEST_MAX);
  outPkg.allSoundsOn   = outPkg.allSoundsOn ? 1u : 0u;
  outPkg.ccCount       = (uint8_t)constrain((int)outPkg.ccCount, 1, MAX_MIDI_MSG_CC_ROWS);
  for (int i = 0; i < MAX_MIDI_MSG_CC_ROWS; i++) {
    outPkg.ccs[i].dest = (uint8_t)constrain((int)outPkg.ccs[i].dest, 1, (int)MIDI_MSG_DEST_MAX);
  }
  return true;
}

FLASHMEM bool saveSongMidiMsgPreset(const char *name, const char *origDiskNameToReplace,
                                    const MidiMsgPackage &pkg, char *outCleanName, size_t outSz) {
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') {
    assignNextDefaultMidiMsgPresetName(clean, sizeof(clean));
  }

  ensureSongsRootDir();
  const char *song = (activeSongName[0] != '\0') ? activeSongName : "SONG_001";
  char songDir[64];
  snprintf(songDir, sizeof(songDir), "%s/%s", SONGS_DIR, song);
  if (!SD.sdfs.exists(songDir)) SD.sdfs.mkdir(songDir);
  char dirPath[80];
  snprintf(dirPath, sizeof(dirPath), "%s/MIDI_MSGS", songDir);
  if (!SD.sdfs.exists(dirPath)) SD.sdfs.mkdir(dirPath);

  char path[112];
  snprintf(path, sizeof(path), "%s/%s.mmsg", dirPath, clean);

  DiskMidiMsgPreset rec{};
  memcpy(rec.magic, "M8MS", 4);
  rec.version = DISK_MIDI_MSG_PRESET_VERSION;
  rec.reserved = 0u;
  rec.pkg = pkg;
  rec.pad = 0u;

  FsFile f = SD.sdfs.open(path, O_WRONLY | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;
  int wr = f.write(&rec, sizeof(rec));
  f.close();
  if (wr != (int)sizeof(rec)) return false;

  if (origDiskNameToReplace && origDiskNameToReplace[0] != '\0') {
    char origClean[MAX_SONG_NAME_LEN + 1] = {};
    sanitizeSongName(origDiskNameToReplace, origClean, sizeof(origClean));
    if (origClean[0] != '\0' && strcasecmp(origClean, clean) != 0) {
      char oldPath[112];
      snprintf(oldPath, sizeof(oldPath), "%s/%s.mmsg", dirPath, origClean);
      if (SD.sdfs.exists(oldPath)) {
        SD.sdfs.remove(oldPath);
      }
    }
  }

  syncSdCard();
  saveSessionWhenIdle();
  if (outCleanName && outSz > 0) {
    snprintf(outCleanName, outSz, "%s", clean);
  }
  return true;
}

FLASHMEM bool deleteSongMidiMsgPreset(const char *name) {
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  char path[112];
  songMidiMsgFileByName(clean, path, sizeof(path));
  if (!SD.sdfs.exists(path)) return false;
  bool ok = SD.sdfs.remove(path);
  syncSdCard();
  if (ok) {
    saveSessionWhenIdle();
  }
  return ok;
}

FLASHMEM static void resetSongToDefaults() {
  SongSettings &ps = songSettings();
  ps.bpm = DEFAULT_BPM;
  ps.clockSource = ClockSource::Internal;
  ps.metroMode = MetroMode::RecOnly;
  ps.countInBeats = 4;
  ps.punchEnabled = false;
  ps.punchInFrame = 0;
  setSongTimeSigIndex(DEFAULT_TIME_SIG_IDX, false);
  ps.punchOutFrame = midiTicksToFrames(4u * songTimeSigBarTicks(), DEFAULT_BPM);
  ps.masterChorus = 0;
  ps.masterDelay = 0;
  ps.masterDelayFeedback = 0;
  setDelaySubdiv(DLY_SUBDIV_FREE, DEFAULT_BPM, true);
  setTapeOxideMode(TAPE_OXIDE_CHROME);
  ps.masterReverb = 0;
  ps.masterTape = 0;
  ps.masterComp = 0;
  ps.masterVolHpEnc = (uint8_t)(MASTER_VOLUME_HP_DEFAULT + 1);
  ps.masterVolSpkEnc = (uint8_t)(MASTER_VOLUME_SPK_DEFAULT + 1);
  ps.masterVolume = ::appDefaultMasterVolume();
  ps.audioInputSource = AudioInputSource::All;
  ps.inputMonitor = true;
  ps.usbInputMonitor = true;
  ps.defaultThreshDb = DEFAULT_THRESH_DB;
  ps.midiThru = false;
  ps.midiClockOut = MidiClockOut::Off;
  ps.loopEnabled = false;
  ps.recLineIn = true;
  ps.recUsbIn = true;
  ps.recInternalInstr = true;
  ps.lineMonitor = MonitorMode::On;
  ps.usbMonitor = MonitorMode::On;
  ps.midiTransportIn = MidiTransportIn::Auto;
  ps.lineInGainTenths = DEFAULT_LINE_IN_GAIN_TENTHS;
  musicSetRoot(0, false);
  musicSetScale(SCALE_MAJOR, false);
  setMasterEqParams(MasterEqParams{}, true);
  applySongSettings();
  resetMasterFxState();

  bpm = ps.bpm;
  transport.spb = spbForBpm(ps.bpm);
  transport.speedQuarter = DEFAULT_SPEED_QUARTER;
  transport.targetSpeedFp = SPEED_FP_ONE;
  transport.curSpeedFp = SPEED_FP_ONE;
  transport.subFrame = 0;
  transport.subFrameFp = 0;
  transport.motorMode = TapeMotorMode::Instant;
  transport.varispeedPitchLink = false;
  transport.tapeBrakeHeld = false;
  transport.tapeBrakeFastOverride = false;
  transport.spinDownStopping = false;
  transport.spinDownDone = false;
  instVarispeedPitchRatio = 1.0f;
  ::appResetVarispeedUiState();
  transport.punchEnabled = ps.punchEnabled;
  transport.loopEnabled = ps.loopEnabled;
  transport.punchInFrame = ps.punchInFrame;
  transport.punchOutFrame = ps.punchOutFrame;
  syncInfoPunchWindowFromSettings();

  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    Track &tr = tracks[t];
    tr.state = TrackState::Empty;
    tr.armMode = ArmMode::Off;
    tr.monoInput = MonoInput::Left;
    tr.solo = false;
    tr.recSrc = AudioRecSrc::Off;
    tr.trigMode = TrigMode::Manual;
    tr.threshDb = ps.defaultThreshDb;
    tr.recordedFrames = 0;
    tr.clearWavePeaks();
    tr.overviewVersion++;
    tr.fx = AudioTrackFxParams{};
    syncAudioTrackFxParams(t, tr.fx);
    setTrackMix(t, VOLUME_UNITY, 0);
  }
  resetAllAudioTrackFxState();
  setAllAudioInputFx(AudioTrackFxParams{});
  resetAudioInputFxState();
  midiSeqClearAll();
  fmSynthResetAll();
  trackEditReset(false);
  closeSongTuner();
  resetSongTunerUiState();
  closeSongInputFx();
  closeSongMidiMsgSender();
  setTunerRefTenths(DEFAULT_TUNER_REF_TENTHS);
  setAudioParamMode(AUD_PMODE_MIX);
  audioRow = 0;
  audioScroll = 0;
  audioCell = AUD_CELL_WAVE;
  midiRow = 0;
  midiScroll = 0;
  midiCell = MID_CELL_WAVE;
  masterRow = MASTER_ROW_TRK_PARAM1;
  masterCell = 0;
  lastTopAreaRow = TRANSPORT_ROW;
  lastTopAreaCell = 0;
}

static void drainRecordingBuffer(bool flushAll);
static void finalizeTapeUndoPass();

// Copy up to `numBytes` from `srcPath` to `dstPath` using RAM1 `chunk[]`
FLASHMEM static bool copyFileChunked(const char *srcPath, const char *dstPath, uint64_t numBytes) {
  FsFile src = SD.sdfs.open(srcPath, O_RDONLY);
  if (!src.isOpen()) return false;
  FsFile dst = SD.sdfs.open(dstPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!dst.isOpen()) {
    src.close();
    return false;
  }
  uint64_t rem = min(numBytes, src.fileSize());
  bool ok = true;
  while (rem > 0) {
    size_t toCopy = (size_t)min(rem, (uint64_t)sizeof(chunk));
    int rd = src.read(chunk, toCopy);
    if (rd <= 0) {
      ok = false;
      break;
    }
    if (dst.write(chunk, (size_t)rd) != (size_t)rd) {
      ok = false;
      break;
    }
    rem -= (uint64_t)rd;
  }
  dst.truncate();
  dst.sync();
  dst.close();
  src.close();
  return ok;
}

FLASHMEM static bool isTrackStemWavName(const char *fName) {
  if (!fName || strncasecmp(fName, "TRACK", 5) != 0) return false;
  if (fName[5] < '1' || fName[5] > '8') return false;
  return strcasecmp(fName + 6, ".WAV") == 0;
}

FLASHMEM static void copySongSubfolder(const char *srcFolder, const char *dstFolder, const char *subName) {
  char srcSub[80], dstSub[80];
  snprintf(srcSub, sizeof(srcSub), "%s/%s/%s", SONGS_DIR, srcFolder, subName);
  snprintf(dstSub, sizeof(dstSub), "%s/%s/%s", SONGS_DIR, dstFolder, subName);
  if (!SD.sdfs.exists(srcSub)) return;
  if (!SD.sdfs.exists(dstSub)) SD.sdfs.mkdir(dstSub);
  const bool skipTrackStems = (strcasecmp(subName, "AUDIO") == 0);

  FsFile dir = SD.sdfs.open(srcSub, O_RDONLY);
  if (!dir.isOpen()) return;
  FsFile ent;
  while (ent.openNext(&dir, O_RDONLY)) {
    bool isSub = ent.isDir();
    uint64_t fSize = isSub ? 0 : ent.fileSize();
    char fName[96] = {};
    ent.getName(fName, sizeof(fName));
    ent.close();
    if (fName[0] == '\0' || strcmp(fName, ".") == 0 || strcmp(fName, "..") == 0) {
      continue;
    }
    if (isSub) {
      char sChild[176], dChild[176];
      snprintf(sChild, sizeof(sChild), "%s/%s", srcSub, fName);
      snprintf(dChild, sizeof(dChild), "%s/%s", dstSub, fName);
      if (!SD.sdfs.exists(dChild)) SD.sdfs.mkdir(dChild);
      FsFile cDir = SD.sdfs.open(sChild, O_RDONLY);
      if (cDir.isOpen()) {
        FsFile cEnt;
        while (cEnt.openNext(&cDir, O_RDONLY)) {
          bool cIsSub = cEnt.isDir();
          uint64_t cSize = cIsSub ? 0 : cEnt.fileSize();
          char cName[96] = {};
          cEnt.getName(cName, sizeof(cName));
          cEnt.close();
          if (!cIsSub && cName[0] != '\0' && cSize > 0) {
            char sFile[224], dFile[224];
            snprintf(sFile, sizeof(sFile), "%s/%s", sChild, cName);
            snprintf(dFile, sizeof(dFile), "%s/%s", dChild, cName);
            copyFileChunked(sFile, dFile, cSize);
          }
        }
        cDir.close();
      }
    } else if (fSize > 0 &&
               !(skipTrackStems && (isTrackStemWavName(fName) || strcasecmp(fName, "_UNDO.TMP") == 0))) {
      char sFile[176], dFile[176];
      snprintf(sFile, sizeof(sFile), "%s/%s", srcSub, fName);
      snprintf(dFile, sizeof(dFile), "%s/%s", dstSub, fName);
      copyFileChunked(sFile, dFile, fSize);
    }
  }
  dir.close();
}

FLASHMEM static void copySongInstrumentsSubfolder(const char *srcFolder, const char *dstFolder) {
  copySongSubfolder(srcFolder, dstFolder, "AUDIO");
  copySongSubfolder(srcFolder, dstFolder, "INSTRUMENTS");
  copySongSubfolder(srcFolder, dstFolder, "MIDI");
  copySongSubfolder(srcFolder, dstFolder, "MIDI_MSGS");
  copySongSubfolder(srcFolder, dstFolder, "SAMPLES");
}

// Read and deserialize SONG.DAT (v3 or legacy v2) from `/Capstan/<folderName>` into `chunk`
FLASHMEM static const DiskSongV3 *readDiskSongFromFolder(const char *folderName) {
  char pPath[64];
  songDatByName(folderName, pPath, sizeof(pPath));
  FsFile pf = SD.sdfs.open(pPath, O_RDONLY);
  if (!pf.isOpen()) return nullptr;

  DiskSongV3 &outV3 = *reinterpret_cast<DiskSongV3 *>(chunk);
  DiskSong &dp = *reinterpret_cast<DiskSong *>(reinterpret_cast<uint8_t *>(chunk) + 256);
  uint8_t *raw = reinterpret_cast<uint8_t *>(chunk) + 2048;

  outV3 = DiskSongV3{};
  outV3.inputVol = VOLUME_UNITY;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    outV3.audio[t].volume = VOLUME_UNITY;
    outV3.audio[t].threshDb = DEFAULT_THRESH_DB;
  }

  int rd = pf.read(raw, sizeof(DiskSong));
  pf.close();

  // SONG.DAT v3 fast path
  if (rd >= (int)sizeof(DiskSongV3) && memcmp(raw, "M8PR", 4) == 0) {
    uint16_t hdrVer = 0;
    memcpy(&hdrVer, raw + 4, sizeof(hdrVer));
    if (hdrVer == DISK_SONG_VERSION) {
      memcpy(static_cast<void *>(&outV3), raw, sizeof(DiskSongV3));
      return &outV3;
    }
  }

  // Legacy SONG.DAT v2 compatibility paths (all 6 historical struct revisions)
  dp = DiskSong{};
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    dp.audio[t].volume = VOLUME_UNITY;
    dp.audio[t].threshDb = DEFAULT_THRESH_DB;
  }

  constexpr int LEGACY_4TRK_SIZE = (int)(sizeof(DiskSong) - 4 * sizeof(DiskAudioTrack));
  constexpr int PREV_PS_DELTA = 4; // 36-byte SongSettings (before lineInGainTenths / dual masterVol)
  constexpr int OLD_PS_DELTA  = 8; // 32-byte SongSettings
  bool parsedV2 = false;
  if (rd == (int)sizeof(DiskSong) || rd == LEGACY_4TRK_SIZE) {
    memcpy(static_cast<void *>(&dp), raw, (size_t)rd);
    if (dp.ps.masterVolHpEnc == 0 && dp.ps.masterVolSpkEnc == 0 && raw[8 + 37] == 0) {
      // Migrate earlier 40-byte SongSettings where offset 36 stored 0..15 SGTL5000 step
      int lvl = constrain((int)raw[8 + 36], 0, (int)SGTL_MAX_LINE_IN_LEVEL);
      dp.ps.lineInGainTenths = (int16_t)((lvl - (int)SGTL_UNITY_LINE_IN_LEVEL) * 15);
    }
    parsedV2 = true;
  } else if (rd == (int)sizeof(DiskSong) - PREV_PS_DELTA || rd == LEGACY_4TRK_SIZE - PREV_PS_DELTA) {
    memcpy(static_cast<void *>(&dp), raw, 8 + 36);
    dp.ps.lineInGainTenths = DEFAULT_LINE_IN_GAIN_TENTHS;
    dp.ps.masterVolHpEnc = 0;
    dp.ps.masterVolSpkEnc = 0;
    size_t tailBytes = (size_t)rd - (8 + 36);
    memcpy(static_cast<void *>(&dp.tapeFrame), raw + 8 + 36, tailBytes);
    parsedV2 = true;
  } else if (rd == (int)sizeof(DiskSong) - OLD_PS_DELTA || rd == LEGACY_4TRK_SIZE - OLD_PS_DELTA) {
    memcpy(static_cast<void *>(&dp), raw, 8 + 30);
    AudioInputSource src = dp.ps.audioInputSource;
    dp.ps.recLineIn = (src == AudioInputSource::LineAndSynth || src == AudioInputSource::All ||
                       src == AudioInputSource::LineOnly || (uint8_t)src >= (uint8_t)SELECTABLE_AUDIO_INPUT_SOURCES);
    dp.ps.recUsbIn = (src == AudioInputSource::UsbAndSynth || src == AudioInputSource::All ||
                      src == AudioInputSource::UsbOnly);
    dp.ps.recInternalInstr = (src == AudioInputSource::LineAndSynth || src == AudioInputSource::UsbAndSynth ||
                              src == AudioInputSource::All || src == AudioInputSource::SynthOnly ||
                              (uint8_t)src >= (uint8_t)SELECTABLE_AUDIO_INPUT_SOURCES);
    dp.ps.lineMonitor = dp.ps.inputMonitor ? MonitorMode::On : MonitorMode::Off;
    dp.ps.usbMonitor = dp.ps.usbInputMonitor ? MonitorMode::On : MonitorMode::Off;
    dp.ps.lineInGainTenths = DEFAULT_LINE_IN_GAIN_TENTHS;
    dp.ps.masterVolHpEnc = 0;
    dp.ps.masterVolSpkEnc = 0;
    size_t tailBytes = (size_t)rd - (8 + 32);
    memcpy(static_cast<void *>(&dp.tapeFrame), raw + 8 + 32, tailBytes);
    parsedV2 = true;
  }

  if (!parsedV2 || memcmp(dp.magic, "M8PR", 4) != 0 || dp.version != 2) {
    return nullptr;
  }

  memcpy(outV3.magic, dp.magic, 4);
  outV3.version = dp.version;
  outV3.structBytes = sizeof(DiskSongV3);
  outV3.ps = dp.ps;
  outV3.tapeFrame = dp.tapeFrame;
  outV3.selectedAudioTrack = dp.selectedAudioTrack;
  outV3.selectedMidiTrack = dp.selectedMidiTrack;
  outV3.tunerRefTenthsEnc = dp.tunerRefTenthsEnc;

  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    DiskAudioTrackV3 &dst = outV3.audio[t];
    const DiskAudioTrack &src = dp.audio[t];
    dst.volume = src.volume;
    dst.balance = src.balance;
    dst.muted = src.muted;
    dst.trigMode = src.trigMode;
    dst.threshDb = src.threshDb;
    dst.armMode = src.armMode;
    dst.monoInput = src.monoInput;
    dst.solo = src.solo;
    dst.recordedFrames = src.recordedFrames;
    if (src.overview[1] == 0xCA) {
      dst.recSrc = src.overview[0];
    } else if (src.trigMode == 2) {
      dst.recSrc = (uint8_t)AudioRecSrc::ResamplePost;
    } else {
      dst.recSrc = (uint8_t)AudioRecSrc::Off;
    }
    if (dp.audio[t].overview[2] == 0xF1) {
      dst.fx.drive         = dp.audio[t].overview[3];
      dst.fx.chorus        = dp.audio[t].overview[4];
      dst.fx.delay         = dp.audio[t].overview[5];
      dst.fx.delayFeedback = dp.audio[t].overview[6];
      dst.fx.reverb        = dp.audio[t].overview[7];
      dst.fx.tape          = dp.audio[t].overview[8];
      dst.fx.comp          = dp.audio[t].overview[9];
    } else {
      dst.fx = AudioTrackFxParams{};
    }
  }
  if (dp.audio[0].overview[10] == 0xF2) {
    outV3.inputFx.drive         = dp.audio[0].overview[11];
    outV3.inputFx.chorus        = dp.audio[0].overview[12];
    outV3.inputFx.delay         = dp.audio[0].overview[13];
    outV3.inputFx.delayFeedback = dp.audio[0].overview[14];
    outV3.inputFx.reverb        = dp.audio[0].overview[15];
    outV3.inputFx.tape          = dp.audio[0].overview[16];
    outV3.inputFx.comp          = dp.audio[0].overview[17];
    uint8_t volEnc              = dp.audio[0].overview[18];
    outV3.inputVol = (volEnc == 0) ? (uint8_t)VOLUME_UNITY
                                   : (uint8_t)constrain((int)volEnc - 1, 0, VOLUME_MAX);
  } else {
    outV3.inputFx = AudioTrackFxParams{};
    outV3.inputVol = VOLUME_UNITY;
  }
  return &outV3;
}

// Restore a saved song's WAV files to match its saved SONG.DAT lengths (used after Save-As)
FLASHMEM static void restoreSavedFolderWavLengths(const char *folderName) {
  const DiskSongV3 *sp = readDiskSongFromFolder(folderName);
  if (!sp) return;
  const DiskAudioTrackV3 *savedAudio = sp->audio;

  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    char wPath[64];
    trackWavByName(folderName, t, wPath, sizeof(wPath));
    uint32_t savedFrames = min(savedAudio[t].recordedFrames, MAX_REC_FRAMES);
    if (savedFrames == 0) {
      if (SD.sdfs.exists(wPath)) SD.sdfs.remove(wPath);
    } else if (SD.sdfs.exists(wPath)) {
      FsFile wf = SD.sdfs.open(wPath, O_RDWR);
      if (wf.isOpen()) {
        finalizeTrackWavFile(wf, savedFrames, t);
        wf.close();
      }
    }
  }
}

FLASHMEM bool storageSongSaveTargetExists(const char *newName, char *outLabel, size_t labelSz) {
  char targetName[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeSongName(newName, targetName, sizeof(targetName));
  if (targetName[0] == '\0') {
    sanitizeSongName(activeSongName, targetName, sizeof(targetName));
  }
  if (targetName[0] == '\0') return false;
  char pPath[64];
  songDatByName(targetName, pPath, sizeof(pPath));
  if (!SD.sdfs.exists(pPath)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s", targetName);
  }
  return true;
}

FLASHMEM bool saveSongAs(const char *newName) {
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  } else if (recording.activeInWindow || recording.windowExited) {
    drainRecordingBuffer(true);
  }

  char targetName[MAX_SONG_NAME_LEN + 1];
  sanitizeSongName(newName, targetName, sizeof(targetName));
  if (targetName[0] == '\0') {
    sanitizeSongName(activeSongName, targetName, sizeof(targetName));
  }
  if (targetName[0] == '\0') {
    nextDefaultSongName(targetName, sizeof(targetName));
  }

  bool sameFolder = (strcasecmp(targetName, activeSongName) == 0);
  char oldDir[64], newDir[64], pPath[64], mPath[64];
  songDirByName(activeSongName, oldDir, sizeof(oldDir));
  songDirByName(targetName, newDir, sizeof(newDir));

  if (!sameFolder) {
    // Close open WAV handles before renaming or copying
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      if (tracks[t].file.isOpen()) tracks[t].file.close();
    }

    // If the target folder already exists on disk, clear its old files first
    if (SD.sdfs.exists(newDir)) {
      removeSongFolderFiles(targetName);
    }

    if (!songSaved) {
      // Current song was an unsaved session: rename its temporary folder directly if it exists
      if (SD.sdfs.exists(oldDir)) {
        if (!SD.sdfs.rename(oldDir, newDir)) {
          ensureSongAudioDir(targetName);
          for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
            if (tracks[t].recordedFrames > 0) {
              char srcW[64], dstW[64];
              trackWavByName(activeSongName, t, srcW, sizeof(srcW));
              trackWavByName(targetName, t, dstW, sizeof(dstW));
              uint64_t bytes = trackWavByteOffset(t, tracks[t].recordedFrames);
              copyFileChunked(srcW, dstW, bytes);
            }
          }
          copySongInstrumentsSubfolder(activeSongName, targetName);
          removeSongFolderFiles(activeSongName);
        }
      }
    } else {
      // Current song was already saved: preserve old folder and copy active WAVs to new folder
      ensureSongAudioDir(targetName);
      for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
        if (tracks[t].recordedFrames > 0) {
          char srcW[64], dstW[64];
          trackWavByName(activeSongName, t, srcW, sizeof(srcW));
          trackWavByName(targetName, t, dstW, sizeof(dstW));
          uint64_t bytes = trackWavByteOffset(t, tracks[t].recordedFrames);
          copyFileChunked(srcW, dstW, bytes);
        }
      }
      copySongInstrumentsSubfolder(activeSongName, targetName);
      // Restore the original saved song's WAV lengths in case new audio was recorded before Save-As
      restoreSavedFolderWavLengths(activeSongName);
    }

    samplerRemapSongFolder(activeSongName, targetName);
    sf2RemapSongFolder(activeSongName, targetName);
    snprintf(activeSongName, sizeof(activeSongName), "%s", targetName);
  }

  ensureSongAudioDir(activeSongName);
  char songInstDir[80];
  snprintf(songInstDir, sizeof(songInstDir), "%s/INSTRUMENTS", newDir);
  if (!SD.sdfs.exists(songInstDir)) {
    SD.sdfs.mkdir(songInstDir);
  }

  // Sync and finalize all 4 audio track WAV files in the target folder
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    Track &tr = tracks[t];
    char wPath[64];
    trackWavByName(activeSongName, t, wPath, sizeof(wPath));
    if (tr.recordedFrames > 0) {
      if (!tr.file.isOpen()) {
        tr.file = SD.sdfs.open(wPath, O_RDWR);
      }
      if (tr.file.isOpen()) {
        finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
      }
    } else {
      if (tr.file.isOpen()) {
        tr.file.close();
      }
      if (SD.sdfs.exists(wPath)) {
        SD.sdfs.remove(wPath);
      }
    }
  }

  // Write SONG.DAT (version 3) staged directly inside RAM1 chunk
  songDatByName(activeSongName, pPath, sizeof(pPath));
  FsFile pf = SD.sdfs.open(pPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!pf.isOpen()) return false;

  DiskSongV3 &sp = *reinterpret_cast<DiskSongV3 *>(chunk);
  sp = DiskSongV3{};
  memcpy(sp.magic, "M8PR", 4);
  sp.version = DISK_SONG_VERSION;
  sp.structBytes = (uint16_t)sizeof(DiskSongV3);
  sp.ps = songSettings();
  sp.tapeFrame = transport.tapeFrame;
  const uint8_t aRowNib   = (uint8_t)(constrain(audioRow, 0, PAGE_ROWS - 1) & 0x0Fu);
  const uint8_t vsLinkBit = transport.varispeedPitchLink ? 0x10u : 0x00u;
  const uint8_t motorBits = (uint8_t)(((uint8_t)transport.motorMode & 0x03u) << 5);
  sp.selectedAudioTrack = (uint8_t)(aRowNib | vsLinkBit | motorBits);
  const uint8_t mRowNib  = (uint8_t)(constrain(midiRow, 0, PAGE_ROWS - 1) & 0x0Fu);
  const uint8_t oxBits   = (uint8_t)(((uint8_t)getTapeOxideMode() & 0x03u) << 4);
  sp.selectedMidiTrack = (uint8_t)(mRowNib | oxBits);
  sp.tunerRefTenthsEnc = tunerRefTenths();
  sp.inputFx = audioInputFxParams();
  sp.inputVol = (uint8_t)constrain((int)getAudioInputVolume(), 0, VOLUME_MAX);
  const MasterEqParams &eq = masterEqParams();
  sp.masterEqLowHalfDb   = eq.lowHalfDb;
  sp.masterEqLowFreqEnc  = (uint8_t)(constrain((int)eq.lowFreqIdx, 0, (int)MASTER_EQ_LOW_FREQ_MAX_IDX) + 1);
  sp.masterEqMidHalfDb   = eq.midHalfDb;
  sp.masterEqMidFreqEnc  = (uint8_t)(constrain((int)eq.midFreqIdx, 0, (int)MASTER_EQ_MID_FREQ_MAX_IDX) + 1);
  sp.masterEqHighHalfDb  = eq.highHalfDb;
  sp.masterEqHighFreqEnc = (uint8_t)(constrain((int)eq.highFreqIdx, 0, (int)MASTER_EQ_HIGH_FREQ_MAX_IDX) + 1);
  const uint8_t rootNib = (uint8_t)(((musicRoot() % MUSIC_NUM_ROOTS) + 1) & 0x0Fu);
  const uint8_t tsNib   = (songTimeSigIndex() == DEFAULT_TIME_SIG_IDX)
                              ? 0u
                              : (uint8_t)((songTimeSigIndex() + 1u) & 0x0Fu);
  sp.musicRootEnc        = (uint8_t)(rootNib | (tsNib << 4));
  const uint8_t sclNib  = (uint8_t)(((musicScale() % MUSIC_NUM_SCALES) + 1) & 0x0Fu);
  const uint8_t dlyNib  = (uint8_t)(getDelaySubdiv() & 0x0Fu);
  sp.musicScaleEnc       = (uint8_t)(sclNib | (dlyNib << 4));
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    const Track &tr = tracks[t];
    DiskAudioTrackV3 &dst = sp.audio[t];
    dst.volume = tr.volume;
    dst.balance = tr.balance;
    dst.muted = (tr.state == TrackState::Muted) ? 1 : 0;
    dst.trigMode = (uint8_t)tr.trigMode;
    dst.threshDb = tr.threshDb;
    dst.armMode = (uint8_t)tr.armMode;
    dst.monoInput = (uint8_t)tr.monoInput;
    dst.solo = tr.solo ? 1 : 0;
    dst.recSrc = (uint8_t)tr.recSrc;
    dst.fx = tr.fx;
    dst.recordedFrames = tr.recordedFrames;
  }
  bool ok = (pf.write(chunk, sizeof(DiskSongV3)) == (int)sizeof(DiskSongV3));
  pf.truncate();
  pf.sync();
  pf.close();

  // Write MIDI.DAT (version 2)
  midiDatByName(activeSongName, mPath, sizeof(mPath));
  FsFile mf = SD.sdfs.open(mPath, O_RDWR | O_CREAT | O_TRUNC);
  if (mf.isOpen()) {
    if (!midiSeqSave(mf)) ok = false;
    mf.close();
  } else {
    ok = false;
  }

  // Write INST.DAT (song's 8 2-Op FM Synth instances)
  char iPath[64];
  instDatByName(activeSongName, iPath, sizeof(iPath));
  FsFile instFile = SD.sdfs.open(iPath, O_RDWR | O_CREAT | O_TRUNC);
  if (instFile.isOpen()) {
    if (!fmSynthSaveSong(instFile)) ok = false;
    instFile.close();
  } else {
    ok = false;
  }

  if (ok) {
    songSaved = true;
    songDirty = false;
    scanSongFolders();

    snprintf(lastActiveSongName, sizeof(lastActiveSongName), "%s", activeSongName);
    saveSystemSettings();
  } else if (!songSaved) {
    SD.sdfs.remove(pPath);
  }

  applySongSettings();
  syncSdCard();
  return ok;
}

FLASHMEM static void closeAllAudioTrackFiles(bool syncFirst = false) {
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].file.isOpen()) {
      if (syncFirst) tracks[t].file.sync();
      tracks[t].file.close();
    }
  }
}

FLASHMEM static void discardUnsavedSessionChanges(const char *incomingFolder = nullptr) {
  storageClearTapeUndoState();
  storageCancelSamplerKeyRecord();
  storageDiscardPendingSamplerKeyRecord();
  closeAllAudioTrackFiles(false);
  if (!songSaved && activeSongName[0] != '\0' &&
      (!incomingFolder || strcasecmp(activeSongName, incomingFolder) != 0)) {
    removeSongFolderFiles(activeSongName);
  } else if (songSaved && songDirty && activeSongName[0] != '\0') {
    restoreSavedFolderWavLengths(activeSongName);
  }
}

FLASHMEM bool saveCurrentSong() {
  return saveSongAs(activeSongName);
}

FLASHMEM bool loadSongByName(const char *name) {
  char clean[MAX_SONG_NAME_LEN + 1];
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  char pPath[64], mPath[64];
  songDatByName(clean, pPath, sizeof(pPath));
  if (!SD.sdfs.exists(pPath)) return false;

  // Stop transport WITHOUT auto-saving
  storageStopTransport();
  storageClearTapeUndoState();
  discardUnsavedSessionChanges(clean);

  storageForget();
  snprintf(activeSongName, sizeof(activeSongName), "%s", clean);
  songSaved = true;
  songDirty = false;

  resetSongToDefaults();
  SongSettings &ps = songSettings();
  uint32_t restoredTapeFrame = 0;
  bool mutedFlags[NUM_AUDIO_TRACKS] = {};
  bool loadedDiskSong = false;

  uint8_t loadedDelaySubdiv = DLY_SUBDIV_FREE;
  if (const DiskSongV3 *spPtr = readDiskSongFromFolder(clean)) {
    const DiskSongV3 &sp = *spPtr;
    loadedDiskSong = true;
    ps = sp.ps;
    setTunerRefTenths(sp.tunerRefTenthsEnc);
    restoredTapeFrame = min(sp.tapeFrame, MAX_REC_FRAMES);
    audioRow = constrain((int)(sp.selectedAudioTrack & 0x0Fu), 0, PAGE_ROWS - 1);
    if (isTopAreaRow(audioRow)) {
      lastTopAreaRow = audioRow;
    }
    transport.varispeedPitchLink = ((sp.selectedAudioTrack & 0x10u) != 0u);
    const uint8_t rawMotor = (uint8_t)((sp.selectedAudioTrack >> 5) & 0x03u);
    transport.motorMode = (TapeMotorMode)min((int)rawMotor, (int)TapeMotorMode::Brake450ms);
    midiRow = constrain((int)(sp.selectedMidiTrack & 0x0Fu), 0, PAGE_ROWS - 1);
    const uint8_t rawOxide = (uint8_t)((sp.selectedMidiTrack >> 4) & 0x03u);
    setTapeOxideMode(rawOxide);
    syncAudioScroll();
    syncMidiScroll();
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      Track &tr = tracks[t];
      const DiskAudioTrackV3 &sa = sp.audio[t];
      uint8_t tm = sa.trigMode;
      tr.trigMode = (tm == (uint8_t)TrigMode::Threshold) ? TrigMode::Threshold : TrigMode::Manual;
      uint8_t rs = sa.recSrc;
      if (rs >= (uint8_t)AudioRecSrc::Count || rs == (uint8_t)AudioRecSrc::Audio1 + t) {
        rs = (uint8_t)AudioRecSrc::Off;
      }
      tr.recSrc = (AudioRecSrc)rs;
      tr.threshDb = (int8_t)constrain((int)sa.threshDb, MIN_THRESH_DB, MAX_THRESH_DB);
      uint8_t arm = sa.armMode;
      tr.armMode = (arm == (uint8_t)ArmMode::Record)  ? ArmMode::Record :
                   (arm == (uint8_t)ArmMode::Overdub) ? ArmMode::Overdub : ArmMode::Off;
      uint8_t mi = sa.monoInput;
      tr.monoInput = (mi == (uint8_t)MonoInput::Right) ? MonoInput::Right :
                     (mi == (uint8_t)MonoInput::SumLR) ? MonoInput::SumLR : MonoInput::Left;
      tr.solo = (sa.solo != 0);
      tr.recordedFrames = min(sa.recordedFrames, MAX_REC_FRAMES);
      tr.overviewVersion++;
      tr.fx.drive         = (uint8_t)constrain((int)sa.fx.drive, 0, 100);
      tr.fx.chorus        = (uint8_t)constrain((int)sa.fx.chorus, 0, 100);
      tr.fx.delay         = (uint8_t)constrain((int)sa.fx.delay, 0, 100);
      tr.fx.delayFeedback = (uint8_t)constrain((int)sa.fx.delayFeedback, 0, 100);
      tr.fx.reverb        = (uint8_t)constrain((int)sa.fx.reverb, 0, 100);
      tr.fx.tape          = (uint8_t)constrain((int)sa.fx.tape, 0, 100);
      tr.fx.comp          = (uint8_t)constrain((int)sa.fx.comp, 0, 100);
      syncAudioTrackFxParams(t, tr.fx);
      setTrackMix(t, sa.volume, sa.balance);
      mutedFlags[t] = (sa.muted != 0);
    }
    AudioTrackFxParams inFx;
    inFx.drive         = (uint8_t)constrain((int)sp.inputFx.drive, 0, 100);
    inFx.chorus        = (uint8_t)constrain((int)sp.inputFx.chorus, 0, 100);
    inFx.delay         = (uint8_t)constrain((int)sp.inputFx.delay, 0, 100);
    inFx.delayFeedback = (uint8_t)constrain((int)sp.inputFx.delayFeedback, 0, 100);
    inFx.reverb        = (uint8_t)constrain((int)sp.inputFx.reverb, 0, 100);
    inFx.tape          = (uint8_t)constrain((int)sp.inputFx.tape, 0, 100);
    inFx.comp          = (uint8_t)constrain((int)sp.inputFx.comp, 0, 100);
    int inVol = constrain((int)sp.inputVol, 0, VOLUME_MAX);
    setAllAudioInputFx(inFx, inVol);

    MasterEqParams eq;
    eq.lowHalfDb   = (int8_t)constrain((int)sp.masterEqLowHalfDb, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
    eq.lowFreqIdx  = (sp.masterEqLowFreqEnc == 0)
                         ? MASTER_EQ_LOW_FREQ_DEF_IDX
                         : (uint8_t)constrain((int)sp.masterEqLowFreqEnc - 1, 0, (int)MASTER_EQ_LOW_FREQ_MAX_IDX);
    eq.midHalfDb   = (int8_t)constrain((int)sp.masterEqMidHalfDb, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
    eq.midFreqIdx  = (sp.masterEqMidFreqEnc == 0)
                         ? MASTER_EQ_MID_FREQ_DEF_IDX
                         : (uint8_t)constrain((int)sp.masterEqMidFreqEnc - 1, 0, (int)MASTER_EQ_MID_FREQ_MAX_IDX);
    eq.highHalfDb  = (int8_t)constrain((int)sp.masterEqHighHalfDb, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
    eq.highFreqIdx = (sp.masterEqHighFreqEnc == 0)
                         ? MASTER_EQ_HIGH_FREQ_DEF_IDX
                         : (uint8_t)constrain((int)sp.masterEqHighFreqEnc - 1, 0, (int)MASTER_EQ_HIGH_FREQ_MAX_IDX);
    setMasterEqParams(eq, true);
    const uint8_t rawRoot = (uint8_t)(sp.musicRootEnc & 0x0Fu);
    const uint8_t rawTs   = (uint8_t)((sp.musicRootEnc >> 4) & 0x0Fu);
    const uint8_t rawScl  = (uint8_t)(sp.musicScaleEnc & 0x0Fu);
    const uint8_t rawDly  = (uint8_t)((sp.musicScaleEnc >> 4) & 0x0Fu);
    int loadedRoot  = (rawRoot == 0)
                          ? 0
                          : constrain((int)rawRoot - 1, 0, (int)MUSIC_NUM_ROOTS - 1);
    int loadedScale = (rawScl == 0)
                          ? (int)SCALE_MAJOR
                          : constrain((int)rawScl - 1, 0, (int)MUSIC_NUM_SCALES - 1);
    int loadedTs    = (rawTs == 0 || rawTs > NUM_TIME_SIGS)
                          ? (int)DEFAULT_TIME_SIG_IDX
                          : ((int)rawTs - 1);
    loadedDelaySubdiv = (rawDly < (uint8_t)DLY_SUBDIV_COUNT) ? rawDly : (uint8_t)DLY_SUBDIV_FREE;
    musicSetRoot(loadedRoot, false);
    musicSetScale(loadedScale, false);
    setSongTimeSigIndex(loadedTs, false);
  }

  ps.bpm = constrain(ps.bpm, MIN_BPM, MAX_BPM);
  setDelaySubdiv(loadedDelaySubdiv, ps.bpm, true);
  if ((uint8_t)ps.clockSource > (uint8_t)ClockSource::ExternalTrs) {
    ps.clockSource = ClockSource::Internal;
  }
  ps.countInBeats = (uint8_t)constrain((int)ps.countInBeats, 0, 16);
  ps.punchInFrame = min(ps.punchInFrame, MAX_REC_FRAMES - 1u);
  if (ps.punchOutFrame > MAX_REC_FRAMES) {
    ps.punchOutFrame = MAX_REC_FRAMES;
  }
  if (ps.punchOutFrame <= ps.punchInFrame) {
    ps.punchOutFrame = min(MAX_REC_FRAMES, ps.punchInFrame + SAMPLE_RATE_HZ * 2);
  }
  ps.masterChorus = (uint8_t)constrain((int)ps.masterChorus, 0, 100);
  ps.masterDelay = (uint8_t)constrain((int)ps.masterDelay, 0, 100);
  ps.masterDelayFeedback = (uint8_t)constrain((int)ps.masterDelayFeedback, 0, 100);
  ps.masterReverb = (uint8_t)constrain((int)ps.masterReverb, 0, 100);
  ps.masterTape = (uint8_t)constrain((int)ps.masterTape, 0, 100);
  ps.masterComp = (uint8_t)constrain((int)ps.masterComp, 0, 100);
  ps.masterVolume = (uint8_t)constrain((int)ps.masterVolume, 0, MASTER_VOLUME_MAX);
  if ((uint8_t)ps.audioInputSource >= (uint8_t)AudioInputSource::Count) {
    ps.audioInputSource = AudioInputSource::All;
  }
  ps.defaultThreshDb = (int8_t)constrain((int)ps.defaultThreshDb, MIN_THRESH_DB, MAX_THRESH_DB);
  if ((uint8_t)ps.midiClockOut > (uint8_t)MidiClockOut::Both) {
    ps.midiClockOut = MidiClockOut::Off;
  }
  if ((uint8_t)ps.lineMonitor > (uint8_t)MonitorMode::Arm) {
    ps.lineMonitor = ps.inputMonitor ? MonitorMode::On : MonitorMode::Off;
  }
  if ((uint8_t)ps.usbMonitor > (uint8_t)MonitorMode::Arm) {
    ps.usbMonitor = ps.usbInputMonitor ? MonitorMode::On : MonitorMode::Off;
  }
  if ((uint8_t)ps.midiTransportIn > (uint8_t)MidiTransportIn::Off) {
    ps.midiTransportIn = MidiTransportIn::Auto;
  }
  ps.lineInGainTenths = (int16_t)constrain((int)ps.lineInGainTenths,
                                           (int)MIN_LINE_IN_GAIN_TENTHS,
                                           (int)MAX_LINE_IN_GAIN_TENTHS);
  if (ps.masterVolHpEnc == 0 || ps.masterVolHpEnc > (uint8_t)(MASTER_VOLUME_MAX + 1)) {
    ps.masterVolHpEnc = (uint8_t)(ps.masterVolume + 1);
  }
  if (ps.masterVolSpkEnc == 0 || ps.masterVolSpkEnc > (uint8_t)(MASTER_VOLUME_MAX + 1)) {
    ps.masterVolSpkEnc = (uint8_t)(ps.masterVolume + 1);
  }
  applySongSettings();
  resetMasterFxState();

  bpm = ps.bpm;
  transport.spb = spbForBpm(ps.bpm);
  transport.speedQuarter = DEFAULT_SPEED_QUARTER;
  transport.targetSpeedFp = SPEED_FP_ONE;
  transport.curSpeedFp = SPEED_FP_ONE;
  transport.subFrame = 0;
  transport.subFrameFp = 0;
  transport.tapeBrakeHeld = false;
  transport.tapeBrakeFastOverride = false;
  transport.spinDownStopping = false;
  transport.spinDownDone = false;
  instVarispeedPitchRatio = 1.0f;
  ::appResetVarispeedUiState();
  transport.punchEnabled = ps.punchEnabled;
  transport.loopEnabled = ps.loopEnabled;
  transport.punchInFrame = ps.punchInFrame;
  transport.punchOutFrame = ps.punchOutFrame;
  syncInfoPunchWindowFromSettings();

  // Open audio track WAV files matching the saved song state
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    Track &tr = tracks[t];
    char wPath[64];
    trackWavByName(clean, t, wPath, sizeof(wPath));
    if (!SD.sdfs.exists(wPath)) {
      char legPath[64];
      snprintf(legPath, sizeof(legPath), "%s/%s/TRACK%d.WAV", SONGS_DIR, clean, t + 1);
      if (SD.sdfs.exists(legPath)) {
        ensureSongAudioDir(clean);
        SD.sdfs.rename(legPath, wPath);
      }
    }
    if (SD.sdfs.exists(wPath)) {
      if (loadedDiskSong && tr.recordedFrames == 0) {
        // Track was empty when song was last saved; remove any unsaved WAV file
        SD.sdfs.remove(wPath);
        tr.state = mutedFlags[t] ? TrackState::Muted : TrackState::Empty;
        continue;
      }
      tr.file = SD.sdfs.open(wPath, O_RDWR);
      if (tr.file.isOpen()) {
        const uint32_t bpf = audioTrackBytesPerFrame(t);
        uint64_t fsz = tr.file.fileSize();
        uint32_t fileFrames = (fsz > WAV_DATA_OFFSET)
            ? (uint32_t)min((uint64_t)MAX_REC_FRAMES, (fsz - WAV_DATA_OFFSET) / bpf)
            : 0;
        if (!loadedDiskSong && tr.recordedFrames == 0 && fileFrames > 0) {
          tr.recordedFrames = fileFrames;
        } else if (tr.recordedFrames > fileFrames) {
          tr.recordedFrames = fileFrames;
        } else if (loadedDiskSong && fileFrames > tr.recordedFrames && tr.recordedFrames > 0) {
          // Truncate any unsaved audio recorded past the last manual save point
          finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
        }
        if (tr.recordedFrames > 0) {
          tr.state = mutedFlags[t] ? TrackState::Muted : TrackState::Playing;
          rebuildTrackOverviewFromFile(t);
        } else {
          tr.file.close();
          tr.state = mutedFlags[t] ? TrackState::Muted : TrackState::Empty;
        }
      } else {
        tr.recordedFrames = 0;
        tr.state = mutedFlags[t] ? TrackState::Muted : TrackState::Empty;
      }
    } else {
      tr.recordedFrames = 0;
      tr.state = mutedFlags[t] ? TrackState::Muted : TrackState::Empty;
    }
  }

  midiDatByName(clean, mPath, sizeof(mPath));
  FsFile mf = SD.sdfs.open(mPath, O_RDONLY);
  if (mf.isOpen()) {
    midiSeqLoad(mf, ps.bpm, songMaxFrames());
    mf.close();
  }
  midiSeqRebuildAllOverviews(ps.bpm, songMaxFrames());

  char iPath[64];
  instDatByName(clean, iPath, sizeof(iPath));
  FsFile instFile = SD.sdfs.open(iPath, O_RDONLY);
  if (instFile.isOpen()) {
    fmSynthLoadSong(instFile);
    instFile.close();
  }

  storageSeekTape(restoredTapeFrame);
  songDirty = false;
  if (strcasecmp(lastActiveSongName, clean) != 0) {
    snprintf(lastActiveSongName, sizeof(lastActiveSongName), "%s", clean);
    saveSystemSettings();
  }
  return true;
}

FLASHMEM bool loadSong(int slot) {
  // Stop transport WITHOUT saving onto the incoming song
  storageStopTransport();

  if (slot < 0 || slot >= numSavedSongs) return false;
  char target[MAX_SONG_NAME_LEN + 1];
  snprintf(target, sizeof(target), "%s", songList[slot]);
  return loadSongByName(target);
}

FLASHMEM bool createNewSong() {
  storageStopTransport();
  storageClearTapeUndoState();
  discardUnsavedSessionChanges(nullptr);

  storageForget();
  scanSongFolders();

  char nextName[MAX_SONG_NAME_LEN + 1];
  nextDefaultSongName(nextName, sizeof(nextName));
  snprintf(activeSongName, sizeof(activeSongName), "%s", nextName);

  songSaved = false;
  songDirty = false;

  resetSongToDefaults();
  storageSeekTape(0);
  applySystemSettings();
  return true;
}

FLASHMEM bool deleteSongByName(const char *name) {
  if (!name || !name[0]) return false;
  char clean[MAX_SONG_NAME_LEN + 1];
  sanitizeSongName(name, clean, sizeof(clean));
  if (clean[0] == '\0') return false;

  bool isCurrent = (strcasecmp(clean, activeSongName) == 0);
  if (isCurrent) {
    storageStopTransport();
    storageClearTapeUndoState();
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      Track &tr = tracks[t];
      noInterrupts();
      tr.live = false;
      tr.state = TrackState::Empty;
      tr.solo = false;
      tr.recordedFrames = 0;
      tr.head = tr.tail = 0;
      interrupts();
      if (tr.file.isOpen()) tr.file.close();
    }
  }

  removeSongFolderFiles(clean);
  syncSdCard();
  scanSongFolders();
  if (strcasecmp(clean, lastActiveSongName) == 0) {
    lastActiveSongName[0] = '\0';
    saveSystemSettings();
  }

  if (isCurrent) {
    songSaved = false;
    songDirty = false;
    resetSongToDefaults();
    storageSeekTape(0);
    char nextName[MAX_SONG_NAME_LEN + 1];
    nextDefaultSongName(nextName, sizeof(nextName));
    snprintf(activeSongName, sizeof(activeSongName), "%s", nextName);
    applySystemSettings();
  }
  return true;
}

FLASHMEM bool deleteSongAt(int index) {
  if (index < 0 || index >= numSavedSongs) return false;
  char target[MAX_SONG_NAME_LEN + 1];
  snprintf(target, sizeof(target), "%s", songList[index]);
  return deleteSongByName(target);
}

FLASHMEM void clearAudioTrack(int t) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  if (storageCanUndoTapePass(t)) {
    storageClearTapeUndoState();
  }
  Track &tr = tracks[t];
  noInterrupts();
  tr.live = false;
  tr.state = TrackState::Empty;
  tr.solo = false;
  tr.recordedFrames = 0;
  tr.head = tr.tail = 0;
  tr.peakL = 0.0f;
  tr.peakR = 0.0f;
  tr.lastPlayL = 0.0f;
  tr.lastPlayR = 0.0f;
  tr.spliceDeltaL = 0.0f;
  tr.spliceDeltaR = 0.0f;
  tr.spliceRem = 0;
  memset(tr.curMix, 0, sizeof(tr.curMix));
  interrupts();
  resetAudioTrackFxState(t);
  tr.fileFrame = transport.tapeFrame;

  if (tr.file.isOpen()) {
    if (tr.file.seekSet(0)) {
      tr.file.truncate();
      tr.file.sync();
    }
    tr.file.close();
  }
  if (activeSongName[0] != '\0') {
    char wPath[64];
    trackWavByName(activeSongName, t, wPath, sizeof(wPath));
    if (SD.sdfs.exists(wPath) && !SD.sdfs.remove(wPath)) {
      FsFile wf = SD.sdfs.open(wPath, O_RDWR | O_TRUNC);
      if (wf.isOpen()) {
        wf.truncate();
        wf.sync();
        wf.close();
      }
    }
    char legPath[64];
    snprintf(legPath, sizeof(legPath), "%s/%s/TRACK%d.WAV", SONGS_DIR, activeSongName, t + 1);
    if (SD.sdfs.exists(legPath)) {
      SD.sdfs.remove(legPath);
    }
    syncSdCard();
  }
  tr.clearWavePeaks();
  tr.overviewVersion++;
  songDirty = true;
}

static constexpr const char *AUDIO_CLIP_PATH = "/Capstan/_CLIP.TMP";
static constexpr const char *MIDI_CLIP_PATH  = "/Capstan/_CLIPMID.TMP";

static void ensureTrackWavOpen(int recTrk);
static bool padTrackFileToBytePos(FsFile &f, uint64_t targetBytePos, bool keepStreamsAlive, int trackIdx);

FLASHMEM void storageRemoveClipboardFiles() {
  if (SD.sdfs.exists(AUDIO_CLIP_PATH)) {
    SD.sdfs.remove(AUDIO_CLIP_PATH);
  }
  if (SD.sdfs.exists(MIDI_CLIP_PATH)) {
    SD.sdfs.remove(MIDI_CLIP_PATH);
  }
  if (SD.sdfs.exists(MIDI_GEN_UNDO_FILE_PATH)) {
    SD.sdfs.remove(MIDI_GEN_UNDO_FILE_PATH);
  }
}

FLASHMEM bool storageCopyAudioRegionToClip(int srcTrack, uint32_t startFrame, uint32_t endFrame) {
  if (srcTrack < 0 || srcTrack >= NUM_AUDIO_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  endFrame = min(endFrame, (uint32_t)MAX_REC_FRAMES);
  if (startFrame >= endFrame) return false;

  FsFile clipFile = SD.sdfs.open(AUDIO_CLIP_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (!clipFile.isOpen()) return false;

  Track &tr = tracks[srcTrack];
  const uint32_t bpf = audioTrackBytesPerFrame(srcTrack);
  const bool isMono = isAudioTrackMono(srcTrack);
  uint32_t curFrame = startFrame;
  bool ok = true;

  while (curFrame < endFrame) {
    uint32_t n = min((uint32_t)CHUNK_FRAMES, endFrame - curFrame);
    if (tr.file.isOpen() && curFrame < tr.recordedFrames) {
      uint32_t availFile = min(n, tr.recordedFrames - curFrame);
      uint64_t bytePos = trackWavByteOffset(srcTrack, curFrame);
      uint32_t gotFrames = 0;
      if (tr.file.seekSet(bytePos)) {
        int rd = tr.file.read(chunk, availFile * bpf);
        gotFrames = (rd > 0) ? ((uint32_t)rd / bpf) : 0;
      }
      if (gotFrames < n) {
        memset((uint8_t *)chunk + gotFrames * bpf, 0, (n - gotFrames) * bpf);
      }
      if (isMono) {
        int16_t *mono = reinterpret_cast<int16_t *>(chunk);
        for (int i = (int)n - 1; i >= 0; i--) {
          uint16_t s = (uint16_t)mono[i];
          chunk[i] = (uint32_t)s | ((uint32_t)s << 16);
        }
      }
    } else {
      memset(chunk, 0, n * sizeof(uint32_t));
    }

    size_t writeBytes = (size_t)n * sizeof(uint32_t);
    if (clipFile.write(chunk, writeBytes) != writeBytes) {
      ok = false;
      break;
    }
    curFrame += n;
  }

  clipFile.truncate();
  clipFile.sync();
  clipFile.close();
  return ok;
}

FLASHMEM static void reverseAudioFramesInBuf(void *buf, uint32_t count, bool isMono) {
  if (count <= 1u) return;
  if (isMono) {
    uint16_t *p = reinterpret_cast<uint16_t *>(buf);
    for (uint32_t i = 0, j = count - 1u; i < j; i++, j--) {
      uint16_t tmp = p[i];
      p[i] = p[j];
      p[j] = tmp;
    }
  } else {
    uint32_t *p = reinterpret_cast<uint32_t *>(buf);
    for (uint32_t i = 0, j = count - 1u; i < j; i++, j--) {
      uint32_t tmp = p[i];
      p[i] = p[j];
      p[j] = tmp;
    }
  }
}

FLASHMEM bool storagePasteAudioClipToTrack(int dstTrack, uint32_t destStartFrame, uint32_t frameCount, bool reverse) {
  if (dstTrack < 0 || dstTrack >= NUM_AUDIO_TRACKS || frameCount == 0 || destStartFrame >= MAX_REC_FRAMES) {
    return false;
  }
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  if (storageCanUndoTapePass(dstTrack)) {
    storageClearTapeUndoState();
  }

  FsFile clipFile = SD.sdfs.open(AUDIO_CLIP_PATH, O_RDONLY);
  if (!clipFile.isOpen()) return false;

  ensureTrackWavOpen(dstTrack);
  Track &tr = tracks[dstTrack];
  if (!tr.file.isOpen()) {
    clipFile.close();
    return false;
  }

  uint32_t framesToPaste = min(frameCount, (uint32_t)MAX_REC_FRAMES - destStartFrame);
  uint64_t startBytePos = trackWavByteOffset(dstTrack, destStartFrame);
  if (tr.file.fileSize() < startBytePos) {
    if (!padTrackFileToBytePos(tr.file, startBytePos, false, dstTrack)) {
      clipFile.close();
      return false;
    }
  }

  const uint32_t bpf = audioTrackBytesPerFrame(dstTrack);
  const bool isMono = isAudioTrackMono(dstTrack);
  uint32_t rem = framesToPaste;
  uint32_t curFrame = destStartFrame;
  uint32_t clipEndCursor = frameCount;
  bool ok = true;

  while (rem > 0) {
    uint32_t n = min((uint32_t)CHUNK_FRAMES, rem);
    size_t clipBytes = (size_t)n * sizeof(uint32_t);
    int rd = 0;
    if (reverse) {
      if (clipEndCursor < n) n = clipEndCursor;
      if (n == 0) break;
      clipBytes = (size_t)n * sizeof(uint32_t);
      uint64_t clipPos = (uint64_t)(clipEndCursor - n) * sizeof(uint32_t);
      if (clipFile.seekSet(clipPos)) {
        rd = clipFile.read(chunk, clipBytes);
      }
      clipEndCursor -= n;
    } else {
      rd = clipFile.read(chunk, clipBytes);
    }
    uint32_t got = (rd > 0) ? ((uint32_t)rd / sizeof(uint32_t)) : 0;
    if (got < n) {
      memset(chunk + got, 0, (n - got) * sizeof(uint32_t));
    }
    if (reverse) {
      reverseAudioFramesInBuf(chunk, n, false);
    }
    if (isMono) {
      int16_t *mono = reinterpret_cast<int16_t *>(chunk);
      for (uint32_t i = 0; i < n; i++) {
        uint32_t v = chunk[i];
        int16_t l = (int16_t)(v & 0xFFFF);
        int16_t r = (int16_t)(v >> 16);
        mono[i] = (int16_t)(((int32_t)l + (int32_t)r) >> 1);
      }
    }

    uint64_t bytePos = trackWavByteOffset(dstTrack, curFrame);
    size_t writeBytes = (size_t)n * bpf;
    if (!tr.file.seekSet(bytePos) || tr.file.write(chunk, writeBytes) != writeBytes) {
      ok = false;
      break;
    }
    curFrame += n;
    rem -= n;
  }

  clipFile.close();

  if (curFrame > tr.recordedFrames) {
    tr.recordedFrames = curFrame;
  }
  if (tr.recordedFrames > 0 && tr.state == TrackState::Empty) {
    tr.state = TrackState::Playing;
  }
  finalizeTrackWavFile(tr.file, tr.recordedFrames, dstTrack);
  rebuildTrackOverviewFromFile(dstTrack);
  prefillTrackStreams(transport.tapeFrame);
  songDirty = true;
  return ok;
}

FLASHMEM bool storageReverseAudioRegion(int t, uint32_t startFrame, uint32_t endFrame) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  endFrame = min(endFrame, (uint32_t)MAX_REC_FRAMES);
  if (startFrame >= endFrame) return false;

  Track &tr = tracks[t];
  if (tr.recordedFrames == 0 || startFrame >= tr.recordedFrames) {
    return true;
  }
  if (storageCanUndoTapePass(t)) {
    storageClearTapeUndoState();
  }
  if (endFrame - startFrame <= 1u) {
    return true;
  }

  ensureTrackWavOpen(t);
  if (!tr.file.isOpen()) return false;

  const uint64_t endBytePos = trackWavByteOffset(t, endFrame);
  if (tr.file.fileSize() < endBytePos) {
    if (!padTrackFileToBytePos(tr.file, endBytePos, false, t)) {
      return false;
    }
  }
  if (endFrame > tr.recordedFrames) {
    tr.recordedFrames = endFrame;
  }

  const uint32_t bpf = audioTrackBytesPerFrame(t);
  const bool isMono = isAudioTrackMono(t);
  const uint32_t fullCapFrames = (uint32_t)(sizeof(chunk) / bpf);
  const uint32_t halfBytes = (uint32_t)(sizeof(chunk) / 2u);
  const uint32_t halfCapFrames = halfBytes / bpf;
  uint8_t *bufLo = reinterpret_cast<uint8_t *>(chunk);
  uint8_t *bufHi = reinterpret_cast<uint8_t *>(chunk) + halfBytes;

  uint32_t lo = startFrame;
  uint32_t hi = endFrame;
  bool ok = true;

  while (hi - lo > 1u) {
    uint32_t rem = hi - lo;
    if (rem <= fullCapFrames) {
      size_t bytes = (size_t)rem * bpf;
      uint64_t pos = trackWavByteOffset(t, lo);
      int rd = tr.file.seekSet(pos) ? tr.file.read(bufLo, bytes) : 0;
      uint32_t got = (rd > 0) ? ((uint32_t)rd / bpf) : 0u;
      if (got < rem) {
        memset(bufLo + (size_t)got * bpf, 0, (size_t)(rem - got) * bpf);
      }
      reverseAudioFramesInBuf(bufLo, rem, isMono);
      if (!tr.file.seekSet(pos) || tr.file.write(bufLo, bytes) != bytes) {
        ok = false;
      }
      break;
    }

    uint32_t n = halfCapFrames;
    size_t bytes = (size_t)n * bpf;
    uint64_t loPos = trackWavByteOffset(t, lo);
    uint64_t hiPos = trackWavByteOffset(t, hi - n);

    int rdLo = tr.file.seekSet(loPos) ? tr.file.read(bufLo, bytes) : 0;
    uint32_t gotLo = (rdLo > 0) ? ((uint32_t)rdLo / bpf) : 0u;
    if (gotLo < n) {
      memset(bufLo + (size_t)gotLo * bpf, 0, (size_t)(n - gotLo) * bpf);
    }

    int rdHi = tr.file.seekSet(hiPos) ? tr.file.read(bufHi, bytes) : 0;
    uint32_t gotHi = (rdHi > 0) ? ((uint32_t)rdHi / bpf) : 0u;
    if (gotHi < n) {
      memset(bufHi + (size_t)gotHi * bpf, 0, (size_t)(n - gotHi) * bpf);
    }

    reverseAudioFramesInBuf(bufLo, n, isMono);
    reverseAudioFramesInBuf(bufHi, n, isMono);

    if (!tr.file.seekSet(loPos) || tr.file.write(bufHi, bytes) != bytes ||
        !tr.file.seekSet(hiPos) || tr.file.write(bufLo, bytes) != bytes) {
      ok = false;
      break;
    }

    lo += n;
    hi -= n;
  }

  finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
  rebuildTrackOverviewFromFile(t);
  prefillTrackStreams(transport.tapeFrame);
  songDirty = true;
  return ok;
}

FLASHMEM static void formatClipTimeTag(uint32_t frames, char *out, size_t sz) {
  uint32_t totalMs = (uint32_t)(((uint64_t)frames * 1000ULL + (SAMPLE_RATE_HZ / 2u)) / SAMPLE_RATE_HZ);
  uint32_t totalSec = totalMs / 1000u;
  uint32_t ms = totalMs % 1000u;
  uint32_t mm = totalSec / 60u;
  uint32_t ss = totalSec % 60u;
  snprintf(out, sz, "%02lum%02lu.%03lus",
           (unsigned long)mm, (unsigned long)ss, (unsigned long)ms);
}

FLASHMEM bool storageExportAudioClipWav(int srcTrack, uint32_t startFrame, uint32_t endFrame) {
  if (srcTrack < 0 || srcTrack >= NUM_AUDIO_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  endFrame = min(endFrame, (uint32_t)MAX_REC_FRAMES);
  if (startFrame >= endFrame) return false;

  const char *song = currentSongName();
  if (!song || !song[0]) return false;
  ensureSongAudioDir(song);

  char aDir[64], t0Tag[20], t1Tag[20], outPath[144];
  audioDirByName(song, aDir, sizeof(aDir));
  formatClipTimeTag(startFrame, t0Tag, sizeof(t0Tag));
  formatClipTimeTag(endFrame, t1Tag, sizeof(t1Tag));
  snprintf(outPath, sizeof(outPath), "%s/A%d_%s-%s.wav",
           aDir, srcTrack + 1, t0Tag, t1Tag);

  FsFile outFile = SD.sdfs.open(outPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!outFile.isOpen()) return false;

  const uint32_t totalFrames = endFrame - startFrame;
  if (!writeWavHeader(outFile, totalFrames, srcTrack)) {
    outFile.close();
    SD.sdfs.remove(outPath);
    return false;
  }

  Track &tr = tracks[srcTrack];
  const uint32_t bpf = audioTrackBytesPerFrame(srcTrack);
  const uint32_t batchCap = (uint32_t)(sizeof(chunk) / bpf);
  uint32_t curFrame = startFrame;
  bool ok = true;

  while (curFrame < endFrame) {
    uint32_t n = min(batchCap, endFrame - curFrame);
    size_t bytes = (size_t)n * bpf;
    uint32_t gotFrames = 0;
    if (tr.file.isOpen() && curFrame < tr.recordedFrames) {
      uint32_t avail = min(n, tr.recordedFrames - curFrame);
      uint64_t bytePos = trackWavByteOffset(srcTrack, curFrame);
      if (tr.file.seekSet(bytePos)) {
        int rd = tr.file.read(chunk, (size_t)avail * bpf);
        gotFrames = (rd > 0) ? ((uint32_t)rd / bpf) : 0u;
      }
    }
    if (gotFrames < n) {
      memset(reinterpret_cast<uint8_t *>(chunk) + (size_t)gotFrames * bpf,
             0, (size_t)(n - gotFrames) * bpf);
    }
    if (outFile.write(chunk, bytes) != bytes) {
      ok = false;
      break;
    }
    curFrame += n;
  }

  if (ok) {
    outFile.truncate();
    outFile.sync();
    outFile.close();
    syncSdCard();
  } else {
    outFile.close();
    SD.sdfs.remove(outPath);
  }
  return ok;
}

static inline int16_t decodeClipWavSample(const uint8_t *p, uint16_t bits, uint16_t audioFmt) {
  if (bits == 16) return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
  if (bits == 24) return (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8));
  if (bits == 8)  return (int16_t)(((int)p[0] - 128) << 8);
  if (bits == 32) {
    if (audioFmt == 3) {
      float fv = 0.0f;
      memcpy(&fv, p, sizeof(float));
      if (!(fv >= -4.0f && fv <= 4.0f)) return 0;
      return (int16_t)constrain((int32_t)(fv * 32767.0f), -32768, 32767);
    }
    return (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
  }
  return 0;
}

FLASHMEM bool storageLoadWavFileToTrack(int dstTrack, uint32_t destStartFrame, const char *fullPath) {
  if (dstTrack < 0 || dstTrack >= NUM_AUDIO_TRACKS || destStartFrame >= MAX_REC_FRAMES) return false;
  if (!fullPath || !fullPath[0]) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  FsFile srcFile = SD.sdfs.open(fullPath, O_RDONLY);
  if (!srcFile.isOpen()) return false;
  uint64_t fSize = srcFile.fileSize();
  if (fSize < 44) {
    srcFile.close();
    return false;
  }

  alignas(4) uint8_t hdr[44];
  if (!srcFile.seekSet(0) || srcFile.read(hdr, 12) != 12 ||
      memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
    srcFile.close();
    return false;
  }

  bool gotFmt = false;
  uint16_t audioFmt = 1, numCh = 1, blockAlign = 0, bits = 16;
  uint32_t sRate = SAMPLE_RATE_HZ;
  uint64_t dataOffset = 0;
  uint32_t srcTotalFrames = 0;
  uint8_t srcBpf = 4;

  uint64_t pos = 12;
  while (pos + 8 <= fSize) {
    if (!srcFile.seekSet(pos)) break;
    alignas(4) uint8_t chdr[8];
    if (srcFile.read(chdr, 8) != 8) break;
    uint32_t cSize = (uint32_t)chdr[4] | ((uint32_t)chdr[5] << 8) |
                     ((uint32_t)chdr[6] << 16) | ((uint32_t)chdr[7] << 24);
    uint64_t dataPos = pos + 8;

    if (memcmp(chdr, "fmt ", 4) == 0 && cSize >= 16) {
      size_t toRead = (size_t)min((uint32_t)sizeof(hdr), cSize);
      if (srcFile.read(hdr, toRead) != (int)toRead) break;
      audioFmt   = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
      numCh      = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
      sRate      = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
      blockAlign = (uint16_t)hdr[12] | ((uint16_t)hdr[13] << 8);
      bits       = (uint16_t)hdr[14] | ((uint16_t)hdr[15] << 8);
      if (audioFmt == 0xFFFEu && toRead >= 26) {
        audioFmt = (uint16_t)hdr[24] | ((uint16_t)hdr[25] << 8);
      }
      gotFmt = true;
    } else if (memcmp(chdr, "data", 4) == 0 && gotFmt) {
      if ((audioFmt == 1 || audioFmt == 3) &&
          numCh >= 1 && numCh <= 4 &&
          (bits == 8 || bits == 16 || bits == 24 || bits == 32) &&
          (audioFmt != 3 || bits == 32) &&
          sRate >= 4000 && sRate <= 192000) {
        uint8_t bytesPerCh = (uint8_t)((bits + 7u) / 8u);
        uint8_t bpf = (uint8_t)(numCh * bytesPerCh);
        if (blockAlign >= bpf && blockAlign <= 16 && (blockAlign % numCh) == 0) {
          bpf = (uint8_t)blockAlign;
        }
        uint64_t remBytes = (fSize > dataPos) ? (fSize - dataPos) : 0;
        uint64_t availBytes = (cSize == 0 || cSize > remBytes) ? remBytes : (uint64_t)cSize;
        uint32_t frames = (bpf > 0) ? (uint32_t)(availBytes / bpf) : 0;
        if (frames > 0) {
          dataOffset = dataPos;
          srcTotalFrames = frames;
          srcBpf = bpf;
        }
      }
      break;
    }
    uint64_t nextPos = dataPos + (uint64_t)cSize + (cSize & 1u);
    if (nextPos <= pos) break;
    pos = nextPos;
  }

  if (srcTotalFrames == 0 || !srcFile.seekSet(dataOffset)) {
    srcFile.close();
    return false;
  }

  FsFile clipFile = SD.sdfs.open(AUDIO_CLIP_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (!clipFile.isOpen()) {
    srcFile.close();
    return false;
  }

  const uint32_t maxOutFrames = (uint32_t)MAX_REC_FRAMES - destStartFrame;
  const uint8_t chStride = (numCh > 0) ? (srcBpf / numCh) : (uint8_t)(bits / 8);
  uint8_t *rawIn = reinterpret_cast<uint8_t *>(chunk) + 8192;
  uint32_t writtenFrames = 0;
  bool ok = true;

  if (sRate == SAMPLE_RATE_HZ) {
    const uint32_t srcLimitFrames = min(srcTotalFrames, maxOutFrames);
    const uint32_t maxBatch = min(2048u, (uint32_t)(8192u / srcBpf));
    uint32_t remFrames = srcLimitFrames;
    while (remFrames > 0) {
      uint32_t n = min(remFrames, maxBatch);
      size_t rdBytes = (size_t)n * srcBpf;
      int rd = srcFile.read(rawIn, rdBytes);
      uint32_t got = (rd > 0) ? ((uint32_t)rd / srcBpf) : 0;
      if (got == 0) break;

      for (uint32_t i = 0; i < got; i++) {
        const uint8_t *fp = rawIn + i * srcBpf;
        int16_t sL = decodeClipWavSample(fp, bits, audioFmt);
        int16_t sR = (numCh >= 2) ? decodeClipWavSample(fp + chStride, bits, audioFmt) : sL;
        chunk[i] = (uint32_t)(uint16_t)sL | ((uint32_t)(uint16_t)sR << 16);
      }

      size_t wrBytes = (size_t)got * sizeof(uint32_t);
      if (clipFile.write(chunk, wrBytes) != wrBytes) {
        ok = false;
        break;
      }
      writtenFrames += got;
      remFrames -= got;
    }
  } else {
    // 32.32 fixed-point linear resampler staged completely inside RAM1 chunk[]
    constexpr uint32_t OUT_CAP = 1024u;
    constexpr uint32_t IN_CAP = 1024u;
    uint32_t *outBuf = chunk;
    uint32_t *inBuf = chunk + OUT_CAP;
    const uint32_t rawBatchMax = min(IN_CAP, (uint32_t)(8192u / srcBpf));
    const uint64_t stepQ32 = (((uint64_t)sRate << 32) + (SAMPLE_RATE_HZ / 2u)) / (uint64_t)SAMPLE_RATE_HZ;

    uint64_t phaseQ32 = 0;
    uint32_t decodedBase = 0;
    uint32_t decodedCount = 0;
    uint32_t srcCursor = 0;
    uint32_t outPos = 0;
    bool eofSrc = false;

    while (writtenFrames + outPos < maxOutFrames) {
      uint32_t s0 = (uint32_t)(phaseQ32 >> 32);
      if (s0 >= srcTotalFrames) break;
      uint32_t s1 = (s0 + 1u < srcTotalFrames) ? (s0 + 1u) : s0;

      while (!eofSrc && s1 >= decodedBase + decodedCount) {
        if (s0 > decodedBase) {
          if (s0 < decodedBase + decodedCount) {
            uint32_t keep = (decodedBase + decodedCount) - s0;
            memmove(inBuf, inBuf + (s0 - decodedBase), keep * sizeof(uint32_t));
            decodedBase = s0;
            decodedCount = keep;
          } else {
            decodedBase += decodedCount;
            decodedCount = 0;
          }
        }
        uint32_t space = IN_CAP - decodedCount;
        uint32_t remSrc = (srcCursor < srcTotalFrames) ? (srcTotalFrames - srcCursor) : 0u;
        uint32_t want = min(remSrc, min(space, rawBatchMax));
        if (want == 0) {
          eofSrc = true;
          break;
        }
        int rd = srcFile.read(rawIn, (size_t)want * srcBpf);
        uint32_t got = (rd > 0) ? ((uint32_t)rd / srcBpf) : 0u;
        if (got == 0) {
          eofSrc = true;
          break;
        }
        for (uint32_t j = 0; j < got; j++) {
          const uint8_t *fp = rawIn + j * srcBpf;
          int16_t sL = decodeClipWavSample(fp, bits, audioFmt);
          int16_t sR = (numCh >= 2) ? decodeClipWavSample(fp + chStride, bits, audioFmt) : sL;
          inBuf[decodedCount + j] = (uint32_t)(uint16_t)sL | ((uint32_t)(uint16_t)sR << 16);
        }
        decodedCount += got;
        srcCursor += got;
      }

      if (s0 >= decodedBase + decodedCount) break;
      uint32_t p0 = inBuf[s0 - decodedBase];
      uint32_t p1 = (s1 < decodedBase + decodedCount) ? inBuf[s1 - decodedBase] : p0;

      int32_t fracQ15 = (int32_t)((phaseQ32 >> 17) & 0x7FFFu);
      int32_t l0 = (int16_t)(p0 & 0xFFFF);
      int32_t r0 = (int16_t)(p0 >> 16);
      int32_t l1 = (int16_t)(p1 & 0xFFFF);
      int32_t r1 = (int16_t)(p1 >> 16);
      int16_t outL = (int16_t)(l0 + (((l1 - l0) * fracQ15) >> 15));
      int16_t outR = (int16_t)(r0 + (((r1 - r0) * fracQ15) >> 15));
      outBuf[outPos++] = (uint32_t)(uint16_t)outL | ((uint32_t)(uint16_t)outR << 16);

      if (outPos == OUT_CAP) {
        size_t wrBytes = (size_t)outPos * sizeof(uint32_t);
        if (clipFile.write(outBuf, wrBytes) != wrBytes) {
          ok = false;
          outPos = 0;
          break;
        }
        writtenFrames += outPos;
        outPos = 0;
      }
      phaseQ32 += stepQ32;
    }

    if (ok && outPos > 0) {
      size_t wrBytes = (size_t)outPos * sizeof(uint32_t);
      if (clipFile.write(outBuf, wrBytes) != wrBytes) {
        ok = false;
      } else {
        writtenFrames += outPos;
      }
    }
  }

  srcFile.close();
  clipFile.truncate();
  clipFile.sync();
  clipFile.close();

  if (!ok || writtenFrames == 0) {
    storageRemoveClipboardFiles();
    return false;
  }

  bool pasted = storagePasteAudioClipToTrack(dstTrack, destStartFrame, writtenFrames);
  storageRemoveClipboardFiles();
  return pasted;
}

FLASHMEM bool storageDeleteAudioRegion(int t, uint32_t startFrame, uint32_t endFrame) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  Track &tr = tracks[t];
  if (tr.recordedFrames == 0 || startFrame >= tr.recordedFrames) {
    return true;
  }
  if (storageCanUndoTapePass(t)) {
    storageClearTapeUndoState();
  }

  uint32_t delEnd = min(endFrame, tr.recordedFrames);
  if (startFrame == 0 && delEnd >= tr.recordedFrames) {
    clearAudioTrack(t);
    return true;
  }

  if (delEnd >= tr.recordedFrames) {
    tr.recordedFrames = startFrame;
    finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
  } else if (tr.file.isOpen()) {
    const uint32_t bpf = audioTrackBytesPerFrame(t);
    uint32_t curFrame = startFrame;
    memset(chunk, 0, sizeof(chunk));
    while (curFrame < delEnd) {
      uint32_t n = min((uint32_t)CHUNK_FRAMES, delEnd - curFrame);
      uint64_t bytePos = trackWavByteOffset(t, curFrame);
      if (!tr.file.seekSet(bytePos) || tr.file.write(chunk, n * bpf) != (size_t)(n * bpf)) {
        break;
      }
      curFrame += n;
    }
    tr.file.sync();
  }

  rebuildTrackOverviewFromFile(t);
  prefillTrackStreams(transport.tapeFrame);
  songDirty = true;
  return true;
}

FLASHMEM bool storageCropAudioRegion(int t, uint32_t startFrame, uint32_t endFrame) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  Track &tr = tracks[t];
  if (tr.recordedFrames == 0) {
    return true;
  }
  if (storageCanUndoTapePass(t)) {
    storageClearTapeUndoState();
  }
  if (startFrame >= tr.recordedFrames) {
    clearAudioTrack(t);
    return true;
  }

  const uint32_t newEnd = min(endFrame, tr.recordedFrames);
  bool ok = true;

  if (startFrame > 0 && tr.file.isOpen()) {
    const uint32_t bpf = audioTrackBytesPerFrame(t);
    const uint32_t batchCap = (uint32_t)(sizeof(chunk) / bpf);
    uint32_t curFrame = 0;
    memset(chunk, 0, sizeof(chunk));
    while (curFrame < startFrame) {
      uint32_t n = min(batchCap, startFrame - curFrame);
      uint64_t bytePos = trackWavByteOffset(t, curFrame);
      size_t wrBytes = (size_t)n * bpf;
      if (!tr.file.seekSet(bytePos) || tr.file.write(chunk, wrBytes) != wrBytes) {
        ok = false;
        break;
      }
      curFrame += n;
    }
  }

  tr.recordedFrames = newEnd;
  if (tr.file.isOpen()) {
    finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
  }

  rebuildTrackOverviewFromFile(t);
  prefillTrackStreams(transport.tapeFrame);
  songDirty = true;
  return ok;
}

FLASHMEM bool storageTrimAudioRegion(int t, uint32_t startFrame, uint32_t endFrame) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS || startFrame >= endFrame) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  Track &tr = tracks[t];
  if (tr.recordedFrames == 0 || startFrame >= tr.recordedFrames) {
    return true;
  }

  if (startFrame == 0 && endFrame >= tr.recordedFrames) {
    clearAudioTrack(t);
    return true;
  }
  if (storageCanUndoTapePass(t)) {
    storageClearTapeUndoState();
  }

  bool ok = true;
  if (endFrame >= tr.recordedFrames) {
    tr.recordedFrames = startFrame;
    if (tr.file.isOpen()) {
      finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
    }
  } else {
    const uint32_t tailFrames = tr.recordedFrames - endFrame;
    if (tr.file.isOpen()) {
      const uint32_t bpf = audioTrackBytesPerFrame(t);
      const uint32_t batchCap = (uint32_t)(sizeof(chunk) / bpf);
      const uint64_t dstStartBytePos = trackWavByteOffset(t, startFrame);
      if (tr.file.fileSize() < dstStartBytePos) {
        ok = padTrackFileToBytePos(tr.file, dstStartBytePos, false, t);
      }
      uint32_t copied = 0;
      while (ok && copied < tailFrames) {
        uint32_t n = min(batchCap, tailFrames - copied);
        uint64_t rdPos = trackWavByteOffset(t, endFrame + copied);
        uint32_t gotFrames = 0;
        if (tr.file.seekSet(rdPos)) {
          int rd = tr.file.read(chunk, (size_t)n * bpf);
          gotFrames = (rd > 0) ? ((uint32_t)rd / bpf) : 0u;
        }
        if (gotFrames < n) {
          memset((uint8_t *)chunk + (size_t)gotFrames * bpf, 0, (size_t)(n - gotFrames) * bpf);
        }
        uint64_t wrPos = trackWavByteOffset(t, startFrame + copied);
        size_t wrBytes = (size_t)n * bpf;
        if (!tr.file.seekSet(wrPos) || tr.file.write(chunk, wrBytes) != wrBytes) {
          ok = false;
          break;
        }
        copied += n;
      }
      tr.recordedFrames = startFrame + tailFrames;
      finalizeTrackWavFile(tr.file, tr.recordedFrames, t);
    } else {
      tr.recordedFrames = startFrame + tailFrames;
    }
  }

  rebuildTrackOverviewFromFile(t);
  prefillTrackStreams(transport.tapeFrame);
  songDirty = true;
  return ok;
}

// Apply a 16-sample linear edge ramp to `chunk` to prevent clicks between scrub grains
FLASHMEM static void taperScrubChunk(uint32_t n, bool isMono) {
  constexpr uint32_t TAPER = 16;
  if (n < 2 * TAPER) return;
  if (isMono) {
    int16_t *s16 = reinterpret_cast<int16_t *>(chunk);
    for (uint32_t i = 0; i < TAPER; i++) {
      int32_t g = (int32_t)i;
      s16[i] = (int16_t)(((int32_t)s16[i] * g) >> 4);
      uint32_t j = n - 1u - i;
      s16[j] = (int16_t)(((int32_t)s16[j] * g) >> 4);
    }
  } else {
    for (uint32_t i = 0; i < TAPER; i++) {
      int32_t g = (int32_t)i;
      uint32_t f0 = chunk[i];
      int16_t l0 = (int16_t)(((int32_t)(int16_t)(f0 & 0xFFFFu) * g) >> 4);
      int16_t r0 = (int16_t)(((int32_t)(int16_t)(f0 >> 16) * g) >> 4);
      chunk[i] = (uint16_t)l0 | ((uint32_t)(uint16_t)r0 << 16);

      uint32_t j = n - 1u - i;
      uint32_t f1 = chunk[j];
      int16_t l1 = (int16_t)(((int32_t)(int16_t)(f1 & 0xFFFFu) * g) >> 4);
      int16_t r1 = (int16_t)(((int32_t)(int16_t)(f1 >> 16) * g) >> 4);
      chunk[j] = (uint16_t)l1 | ((uint32_t)(uint16_t)r1 << 16);
    }
  }
}

// Fill up to `maxChunks` (4096 frames each; or 1024-frame scrub grains when |speed| > 2.00x)
// into track t's ring buffer from tr.fileFrame
FLASHMEM static void fillTrackRing(int t, int maxChunks) {
  Track &tr = tracks[t];
  const uint32_t bpf = audioTrackBytesPerFrame(t);
  const bool isMono = isAudioTrackMono(t);
  const int32_t spFp = transport.targetSpeedFp;
  const bool rev = (spFp < 0);
  const uint32_t absFp = (uint32_t)(rev ? -spFp : spFp);
  const bool scrubMode = (absFp > (uint32_t)SPEED_FP_DOUBLE);
  constexpr uint32_t SCRUB_GRAIN_FRAMES = 1024;
  const uint32_t maxBlock = scrubMode ? SCRUB_GRAIN_FRAMES : CHUNK_FRAMES;
  const int maxIters = scrubMode ? (maxChunks * 4) : maxChunks;
  const bool loopOn = transport.loopEnabled && (transport.punchOutFrame > transport.punchInFrame);
  for (int c = 0; c < maxIters; c++) {
    uint32_t queued = tr.head - tr.tail;
    if (queued + maxBlock > STREAM_FRAMES) break;

    if (!rev) {
      uint32_t n = maxBlock;
      if (loopOn && tr.fileFrame < transport.punchOutFrame) {
        uint32_t toLoopEnd = transport.punchOutFrame - tr.fileFrame;
        if (toLoopEnd < n) n = toLoopEnd;
      }
      const bool skipReplaceRead =
          (t == recording.track && recording.activeInWindow && !recording.overdub &&
           (!transport.punchEnabled || (tr.fileFrame >= transport.punchInFrame && tr.fileFrame + n <= transport.punchOutFrame)));
      if (!skipReplaceRead && tr.file.isOpen() && tr.fileFrame < tr.recordedFrames) {
        uint32_t availFile = tr.recordedFrames - tr.fileFrame;
        uint32_t toRead = min(n, availFile);
        uint64_t bytePos = trackWavByteOffset(t, tr.fileFrame);
        if (tr.file.curPosition() == bytePos || tr.file.seekSet(bytePos)) {
          int rd = tr.file.read(chunk, toRead * bpf);
          uint32_t gotFrames = (rd > 0) ? ((uint32_t)rd / bpf) : 0;
          if (gotFrames < n) {
            memset((uint8_t *)chunk + gotFrames * bpf, 0, (n - gotFrames) * bpf);
          }
        } else {
          memset(chunk, 0, n * bpf);
        }
      } else {
        memset(chunk, 0, n * bpf);
      }

      if (scrubMode) {
        taperScrubChunk(n, isMono);
      }

      uint32_t h = tr.head;
      uint32_t rIdx = h % RING_FRAMES;
      if (isMono) {
        int16_t *dstRing = reinterpret_cast<int16_t *>(tr.ring);
        const int16_t *srcChunk = reinterpret_cast<const int16_t *>(chunk);
        for (uint32_t i = 0; i < n; i++) {
          dstRing[rIdx] = srcChunk[i];
          if (++rIdx >= RING_FRAMES) rIdx = 0;
        }
      } else {
        for (uint32_t i = 0; i < n; i++) {
          tr.ring[rIdx] = chunk[i];
          if (++rIdx >= RING_FRAMES) rIdx = 0;
        }
      }
      __asm__ volatile("" ::: "memory");
      tr.head = h + n;

      const uint32_t stepFile = scrubMode ? max(n, (uint32_t)(((uint64_t)n * absFp) >> 17)) : n;
      if (loopOn && tr.fileFrame < transport.punchOutFrame &&
          tr.fileFrame + stepFile >= transport.punchOutFrame) {
        tr.fileFrame = transport.punchInFrame;
      } else {
        tr.fileFrame += stepFile;
      }
    } else {
      // Reverse playback ring filling (reads contiguous block [firstFrame..tr.fileFrame] and reverses into ring)
      if (tr.fileFrame == 0xFFFFFFFFu) {
        uint32_t n = maxBlock;
        memset(chunk, 0, n * bpf);
        uint32_t h = tr.head;
        uint32_t rIdx = h % RING_FRAMES;
        if (isMono) {
          int16_t *dstRing = reinterpret_cast<int16_t *>(tr.ring);
          for (uint32_t i = 0; i < n; i++) {
            dstRing[rIdx] = 0;
            if (++rIdx >= RING_FRAMES) rIdx = 0;
          }
        } else {
          for (uint32_t i = 0; i < n; i++) {
            tr.ring[rIdx] = 0;
            if (++rIdx >= RING_FRAMES) rIdx = 0;
          }
        }
        __asm__ volatile("" ::: "memory");
        tr.head = h + n;
        continue;
      }

      uint32_t n = min(maxBlock, tr.fileFrame + 1u);
      if (loopOn && tr.fileFrame >= transport.punchInFrame) {
        uint32_t toLoopStart = (tr.fileFrame - transport.punchInFrame) + 1u;
        if (toLoopStart < n) n = toLoopStart;
      }
      uint32_t firstFrame = tr.fileFrame + 1u - n;
      const bool skipReplaceRead =
          (t == recording.track && recording.activeInWindow && !recording.overdub &&
           (!transport.punchEnabled || (firstFrame >= transport.punchInFrame && tr.fileFrame < transport.punchOutFrame)));

      if (!skipReplaceRead && tr.file.isOpen() && firstFrame < tr.recordedFrames) {
        uint32_t availFile = min(n, tr.recordedFrames - firstFrame);
        uint64_t bytePos = trackWavByteOffset(t, firstFrame);
        if (tr.file.curPosition() == bytePos || tr.file.seekSet(bytePos)) {
          int rd = tr.file.read(chunk, availFile * bpf);
          uint32_t gotFrames = (rd > 0) ? ((uint32_t)rd / bpf) : 0;
          if (gotFrames < n) {
            memset((uint8_t *)chunk + gotFrames * bpf, 0, (n - gotFrames) * bpf);
          }
        } else {
          memset(chunk, 0, n * bpf);
        }
      } else {
        memset(chunk, 0, n * bpf);
      }

      if (scrubMode) {
        taperScrubChunk(n, isMono);
      }

      uint32_t h = tr.head;
      uint32_t rIdx = h % RING_FRAMES;
      if (isMono) {
        int16_t *dstRing = reinterpret_cast<int16_t *>(tr.ring);
        const int16_t *srcChunk = reinterpret_cast<const int16_t *>(chunk);
        for (uint32_t i = 0; i < n; i++) {
          dstRing[rIdx] = srcChunk[n - 1u - i];
          if (++rIdx >= RING_FRAMES) rIdx = 0;
        }
      } else {
        for (uint32_t i = 0; i < n; i++) {
          tr.ring[rIdx] = chunk[n - 1u - i];
          if (++rIdx >= RING_FRAMES) rIdx = 0;
        }
      }
      __asm__ volatile("" ::: "memory");
      tr.head = h + n;

      const uint32_t stepFile = scrubMode ? max(n, (uint32_t)(((uint64_t)n * absFp) >> 17)) : n;
      if (loopOn && tr.fileFrame >= transport.punchInFrame &&
          (tr.fileFrame - transport.punchInFrame) < stepFile) {
        tr.fileFrame = (transport.punchOutFrame > 0) ? (transport.punchOutFrame - 1u) : 0u;
      } else if (tr.fileFrame >= stepFile) {
        tr.fileFrame -= stepFile;
      } else {
        tr.fileFrame = 0xFFFFFFFFu;
      }
    }
  }
}

static uint32_t lastAudioScrubWrapCount = 0;

FLASHMEM void prefillTrackStreams(uint32_t fromTapeFrame) {
  lastAudioScrubWrapCount = transport.loopWrapCount;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    Track &tr = tracks[t];
    noInterrupts();
    tr.live = false;
    tr.head = 0;
    tr.tail = 0;
    memset(tr.curMix, 0, sizeof(tr.curMix));
    tr.prevRingL[0] = tr.prevRingL[1] = 0;
    tr.prevRingR[0] = tr.prevRingR[1] = 0;
    tr.lastPlayL = 0.0f;
    tr.lastPlayR = 0.0f;
    tr.spliceDeltaL = 0.0f;
    tr.spliceDeltaR = 0.0f;
    tr.spliceRem = 0;
    interrupts();
    tr.fileFrame = fromTapeFrame;
    if (tr.recordedFrames > 0 || tr.armMode != ArmMode::Off) {
      fillTrackRing(t, 2); // pre-fill 8,192 frames (~186 ms)
      noInterrupts();
      tr.live = true;
      interrupts();
    }
  }
}

// Extend `f` with zeroed audio frames from `f.fileSize()` up to `targetBytePos`.
// Required because SdFat's `seekSet(pos)` returns false whenever `pos > f.fileSize()`,
// which otherwise prevents writing at `punchInFrame > tr.recordedFrames`.
FLASHMEM static bool padTrackFileToBytePos(FsFile &f, uint64_t targetBytePos, bool keepStreamsAlive, int trackIdx = 0) {
  if (!f.isOpen()) return false;
  uint64_t curSize = f.fileSize();
  if (curSize >= targetBytePos) return true;

  if (curSize < WAV_DATA_OFFSET) {
    if (!writeWavHeader(f, 0, trackIdx)) return false;
    curSize = f.fileSize();
    if (curSize >= targetBytePos) return true;
  }

  while (curSize < targetBytePos) {
    if (f.curPosition() != curSize && !f.seekSet(curSize)) return false;
    uint64_t rem = targetBytePos - curSize;
    size_t toWrite = (size_t)min(rem, (uint64_t)sizeof(chunk));
    memset(chunk, 0, toWrite);
    size_t wr = f.write(chunk, toWrite);
    if (wr == 0) return false;
    curSize += (uint64_t)wr;
    if (keepStreamsAlive) {
      keepStreaming();
    }
  }
  return true;
}

FLASHMEM void storageSeekTape(uint32_t tapeFrame) {
  appResetShiftPlayCycle();
  tapeFrame = min(tapeFrame, MAX_REC_FRAMES);
  bool wasRunning = (transport.mode == TransportMode::Running);
  bool wasRecWindow = false;
  if (wasRunning) {
    uint32_t stopNow = transport.now;
    noInterrupts();
    transport.mode = TransportMode::Stopped;
    transport.running = false;
    if (recording.activeInWindow) {
      recording.activeInWindow = false;
      recording.mode = Recording::Finishing;
      recording.endNow = stopNow;
      recording.windowExited = true;
      wasRecWindow = true;
    }
    interrupts();
  }
  if (wasRecWindow || recording.windowExited) {
    drainRecordingBuffer(true);
    finalizeTapeUndoPass();
    int recTrk = recording.track;
    if (recTrk >= 0 && tracks[recTrk].file.isOpen() && tracks[recTrk].recordedFrames > 0) {
      writeWavHeader(tracks[recTrk].file, tracks[recTrk].recordedFrames, recTrk);
      tracks[recTrk].file.sync();
    }
    recording.windowExited = false;
  }

  uint32_t safeSpb = max(1u, spbForBpm(bpm));
  const int32_t spFp = transport.targetSpeedFp;
  const uint32_t absFp = (uint32_t)(spFp < 0 ? -spFp : spFp);
  noInterrupts();
  transport.tapeFrame = tapeFrame;
  transport.subFrame = 0;
  transport.subFrameFp = 0;
  transport.spb = safeSpb;
  transport.beat = (int32_t)(tapeFrame / safeSpb);
  transport.sampleInBeat = computeSampleInBeat(tapeFrame, safeSpb, spFp < 0);
  transport.clockGridDirty = true;
  if (recording.track >= 0 && recording.mode != Recording::Idle) {
    recording.reverse = (spFp < 0);
    recording.speedRateMode = (absFp == (uint32_t)SPEED_FP_HALF) ? 1u
                            : ((absFp == (uint32_t)SPEED_FP_DOUBLE) ? 2u : 0u);
    recording.hasPrevPackedSample = false;
    recording.startTapeFrame = tapeFrame;
    recording.writeTapeFrame = tapeFrame;
    recording.readNow = transport.now;
    recording.firstOverviewCol = 32767;
    recording.lastOverviewCol = -1;
    recording.mode = Recording::Armed;
  }
  interrupts();

  midiSeqOnSeek(tapeFrame, bpm);
  prefillTrackStreams(tapeFrame);

  if (wasRunning) {
    noInterrupts();
    transport.mode = TransportMode::Running;
    transport.running = true;
    interrupts();
  }
}

FLASHMEM void storageSetPlaybackSpeedFp(int32_t speedFp) {
  if (speedFp < -SPEED_FP_MAX) speedFp = -SPEED_FP_MAX;
  if (speedFp > SPEED_FP_MAX) speedFp = SPEED_FP_MAX;
  const int32_t oldFp = transport.targetSpeedFp;
  const int8_t newQ = speedFpToNearestQuarter(speedFp);
  if (speedFp == oldFp && transport.speedQuarter == newQ) return;

  if (transport.mode != TransportMode::Running) {
    noInterrupts();
    transport.targetSpeedFp = speedFp;
    transport.curSpeedFp = speedFp;
    transport.speedQuarter = newQ;
    transport.subFrameFp = 0;
    transport.subFrame = 0;
    interrupts();
    return;
  }

  if ((oldFp > 0 && speedFp > 0) || (oldFp < 0 && speedFp < 0)) {
    const uint32_t oldAbs = (uint32_t)(oldFp < 0 ? -oldFp : oldFp);
    const uint32_t newAbs = (uint32_t)(speedFp < 0 ? -speedFp : speedFp);
    const bool wasScrub = (oldAbs > (uint32_t)SPEED_FP_DOUBLE);
    const bool nowScrub = (newAbs > (uint32_t)SPEED_FP_DOUBLE);
    noInterrupts();
    transport.targetSpeedFp = speedFp;
    transport.speedQuarter = newQ;
    if (wasScrub != nowScrub ||
        transport.motorMode == TapeMotorMode::Instant ||
        recording.mode != Recording::Idle || masterExportActive) {
      transport.curSpeedFp = speedFp;
    }
    interrupts();
    if (wasScrub != nowScrub) {
      prefillTrackStreams(transport.tapeFrame);
    }
  } else if (speedFp == 0) {
    noInterrupts();
    transport.targetSpeedFp = 0;
    transport.speedQuarter = 0;
    if (transport.motorMode == TapeMotorMode::Instant ||
        recording.mode != Recording::Idle || masterExportActive) {
      transport.curSpeedFp = 0;
    }
    transport.subFrameFp = 0;
    transport.subFrame = 0;
    interrupts();
    midiSeqAllNotesOff();
  } else {
    noInterrupts();
    transport.targetSpeedFp = speedFp;
    transport.curSpeedFp = speedFp;
    transport.speedQuarter = newQ;
    transport.subFrameFp = 0;
    transport.subFrame = 0;
    interrupts();
    storageSeekTape(transport.tapeFrame);
  }
}

FLASHMEM void storageSetPlaybackSpeedQuarter(int8_t speedQuarter) {
  if (speedQuarter < MIN_SPEED_QUARTER) speedQuarter = MIN_SPEED_QUARTER;
  if (speedQuarter > MAX_SPEED_QUARTER) speedQuarter = MAX_SPEED_QUARTER;
  storageSetPlaybackSpeedFp(speedQuarterToFp(speedQuarter));
}

FLASHMEM static void ensureTrackWavOpen(int recTrk) {
  Track &tr = tracks[recTrk];
  if (!tr.file.isOpen()) {
    char wPath[64];
    ensureSongAudioDir(activeSongName);
    trackWavByName(activeSongName, recTrk, wPath, sizeof(wPath));
    const oflag_t openFlags = (tr.recordedFrames == 0) ? (O_RDWR | O_CREAT | O_TRUNC) : (O_RDWR | O_CREAT);
    tr.file = SD.sdfs.open(wPath, openFlags);
    if (tr.file.isOpen() && tr.recordedFrames == 0) {
      writeWavHeader(tr.file, 0, recTrk);
      tr.file.truncate();
      tr.file.sync();
    }
  }
  if (tr.file.isOpen()) {
    const uint64_t validBytes = trackWavByteOffset(recTrk, tr.recordedFrames);
    if (tr.file.fileSize() > validBytes && tr.file.seekSet(validBytes)) {
      tr.file.truncate();
      writeWavHeader(tr.file, tr.recordedFrames, recTrk);
      tr.file.sync();
    }
  }
}

FLASHMEM static void armRecordingStateForTrack(int recTrk, uint32_t tf) {
  noInterrupts();
  if (recTrk >= 0) {
    AudioRecSrc src = tracks[recTrk].recSrc;
    bool autoMute = isAutoMuteRecSrc(src);
    recording.track = recTrk;
    recording.overdub = (tracks[recTrk].armMode == ArmMode::Overdub);
    recording.src = src;
    recording.autoMute = autoMute;
    recording.prevWasMuted = (tracks[recTrk].state == TrackState::Muted);
    recording.monoInput = tracks[recTrk].monoInput;
    const int32_t spFp = transport.targetSpeedFp;
    const uint32_t absFp = (uint32_t)(spFp < 0 ? -spFp : spFp);
    recording.reverse = (spFp < 0);
    recording.speedRateMode = (absFp == (uint32_t)SPEED_FP_HALF) ? 1u
                            : ((absFp == (uint32_t)SPEED_FP_DOUBLE) ? 2u : 0u);
    recording.prevPackedSample = 0;
    recording.hasPrevPackedSample = false;
    if (autoMute) {
      tracks[recTrk].state = TrackState::Muted;
    }
    recording.activeInWindow = false;
    recording.windowEntered = false;
    recording.windowExited = false;
    recording.readNow = transport.now;
    recording.startTapeFrame = tf;
    recording.writeTapeFrame = tf;
    recording.writtenFrames = 0;
    recording.firstOverviewCol = 32767;
    recording.lastOverviewCol = -1;
    recording.mode = Recording::Armed;
  } else {
    recording.track = -1;
    recording.src = AudioRecSrc::Off;
    recording.autoMute = false;
    recording.prevWasMuted = false;
    recording.reverse = false;
    recording.mode = Recording::Idle;
    recording.activeInWindow = false;
  }
  interrupts();
}

FLASHMEM void storageSyncArmedAudioTrack() {
  if (transport.mode == TransportMode::Stopped) return;

  int newRecTrk = -1;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].armMode != ArmMode::Off && tracks[t].recSrc != AudioRecSrc::Off) {
      newRecTrk = t;
      break;
    }
  }

  int oldRecTrk = recording.track;
  if (newRecTrk == oldRecTrk && newRecTrk >= 0) {
    AudioRecSrc newSrc = tracks[newRecTrk].recSrc;
    bool newAutoMute = isAutoMuteRecSrc(newSrc);
    noInterrupts();
    if (recording.autoMute && !newAutoMute) {
      tracks[newRecTrk].state = (recording.prevWasMuted && tracks[newRecTrk].recordedFrames > 0)
                                    ? TrackState::Muted
                                    : ((tracks[newRecTrk].recordedFrames > 0) ? TrackState::Playing : TrackState::Empty);
      recording.prevWasMuted = false;
    } else if (!recording.autoMute && newAutoMute) {
      recording.prevWasMuted = (tracks[newRecTrk].state == TrackState::Muted);
      tracks[newRecTrk].state = TrackState::Muted;
    }
    recording.overdub = (tracks[newRecTrk].armMode == ArmMode::Overdub);
    recording.src = newSrc;
    recording.autoMute = newAutoMute;
    recording.monoInput = tracks[newRecTrk].monoInput;
    const int32_t spFp = transport.targetSpeedFp;
    const uint32_t absFp = (uint32_t)(spFp < 0 ? -spFp : spFp);
    recording.reverse = (spFp < 0);
    recording.speedRateMode = (absFp == (uint32_t)SPEED_FP_HALF) ? 1u
                            : ((absFp == (uint32_t)SPEED_FP_DOUBLE) ? 2u : 0u);
    recording.hasPrevPackedSample = false;
    if (recording.mode == Recording::Idle) {
      recording.startTapeFrame = transport.tapeFrame;
      recording.writeTapeFrame = transport.tapeFrame;
      recording.readNow = transport.now;
      recording.firstOverviewCol = 32767;
      recording.lastOverviewCol = -1;
      recording.mode = Recording::Armed;
    }
    interrupts();
    return;
  }

  if (oldRecTrk >= 0 && (recording.activeInWindow || recording.windowExited)) {
    uint32_t stopNow = transport.now;
    noInterrupts();
    if (recording.activeInWindow) {
      recording.activeInWindow = false;
      recording.mode = Recording::Finishing;
      recording.endNow = stopNow;
      recording.windowExited = true;
    }
    interrupts();
    drainRecordingBuffer(true);
    finalizeTapeUndoPass();
    if (tracks[oldRecTrk].file.isOpen()) {
      if (tracks[oldRecTrk].recordedFrames > 0) {
        finalizeTrackWavFile(tracks[oldRecTrk].file, tracks[oldRecTrk].recordedFrames, oldRecTrk);
      } else {
        tracks[oldRecTrk].file.close();
        char wPath[64];
        trackWavByName(activeSongName, oldRecTrk, wPath, sizeof(wPath));
        if (SD.sdfs.exists(wPath)) {
          SD.sdfs.remove(wPath);
        }
      }
    }
    recording.windowExited = false;
  }
  if (oldRecTrk >= 0 && oldRecTrk < NUM_AUDIO_TRACKS && recording.autoMute) {
    tracks[oldRecTrk].state = (recording.prevWasMuted && tracks[oldRecTrk].recordedFrames > 0)
                                  ? TrackState::Muted
                                  : ((tracks[oldRecTrk].recordedFrames > 0) ? TrackState::Playing : TrackState::Empty);
    recording.autoMute = false;
    recording.prevWasMuted = false;
  }

  if (newRecTrk >= 0) {
    Track &tr = tracks[newRecTrk];
    ensureTrackWavOpen(newRecTrk);
    if (!tr.live) {
      uint32_t curTf = transport.tapeFrame;
      tr.fileFrame = curTf;
      tr.prevRingL[0] = tr.prevRingL[1] = 0;
      tr.prevRingR[0] = tr.prevRingR[1] = 0;
      fillTrackRing(newRecTrk, 2);
      noInterrupts();
      tr.live = true;
      interrupts();
    }
    armRecordingStateForTrack(newRecTrk, transport.tapeFrame);
  } else {
    armRecordingStateForTrack(-1, 0);
  }

  if (transport.mode == TransportMode::WaitThreshold && transport.waitAudioThresh) {
    if (newRecTrk < 0 || tracks[newRecTrk].trigMode != TrigMode::Threshold) {
      uint32_t safeSpb = max(1u, spbForBpm(bpm));
      noInterrupts();
      transport.waitAudioThresh = false;
      if (!transport.waitMidiThresh && transport.mode == TransportMode::WaitThreshold) {
        uint32_t curTf = transport.tapeFrame;
        transport.spb = safeSpb;
        transport.beat = (int32_t)(curTf / safeSpb);
        transport.sampleInBeat = computeSampleInBeat(curTf, safeSpb, transport.targetSpeedFp < 0);
        transport.clockGridDirty = true;
        transport.mode = TransportMode::Running;
        transport.running = true;
        midiSendNow((curTf == 0) ? 0xFA : 0xFB);
      }
      interrupts();
    }
  }
}

FLASHMEM void storageSyncLoopState() {
  const SongSettings &ps = songSettings();
  transport.punchEnabled = ps.punchEnabled;
  transport.loopEnabled = ps.loopEnabled;
  transport.punchInFrame = ps.punchInFrame;
  transport.punchOutFrame = ps.punchOutFrame;
  if (transport.mode == TransportMode::Running) {
    if (ps.loopEnabled && ps.punchOutFrame > ps.punchInFrame) {
      if (transport.targetSpeedFp < 0) {
        if (transport.tapeFrame < ps.punchInFrame || transport.tapeFrame >= ps.punchOutFrame) {
          storageSeekTape(ps.punchOutFrame > 0 ? (ps.punchOutFrame - 1u) : 0u);
          return;
        }
      } else if (transport.tapeFrame >= ps.punchOutFrame) {
        storageSeekTape(ps.punchInFrame);
        return;
      }
    }
    prefillTrackStreams(transport.tapeFrame);
  }
}

static bool liveStutterActive = false;
static bool liveStutterOrigLoop = false;
static bool liveStutterOrigPunch = false;
static uint32_t liveStutterOrigIn = 0;
static uint32_t liveStutterOrigOut = 0;

FLASHMEM bool storageEngageLiveStutter(uint32_t stutterFrames) {
  if (transport.mode != TransportMode::Running ||
      recording.mode != Recording::Idle ||
      ::anyTrackArmed()) {
    return false;
  }
  const uint32_t len = max(256u, min(stutterFrames, (uint32_t)STREAM_FRAMES));
  const bool rev = (transport.targetSpeedFp < 0);
  uint32_t tf = transport.tapeFrame;
  uint32_t sIn = 0, sOut = len;
  if (!rev) {
    sIn = min(tf, (uint32_t)MAX_REC_FRAMES - 256u);
    sOut = min((uint32_t)MAX_REC_FRAMES, sIn + len);
    if (sOut <= sIn) return false;
  } else {
    sOut = max(256u, min((uint32_t)MAX_REC_FRAMES, tf + 1u));
    sIn = (sOut > len) ? (sOut - len) : 0u;
    if (sOut <= sIn) return false;
  }

  if (!liveStutterActive) {
    liveStutterOrigLoop = transport.loopEnabled;
    liveStutterOrigPunch = transport.punchEnabled;
    liveStutterOrigIn = transport.punchInFrame;
    liveStutterOrigOut = transport.punchOutFrame;
    liveStutterActive = true;
  }

  const uint32_t span = sOut - sIn;
  noInterrupts();
  transport.loopEnabled = true;
  transport.punchEnabled = false;
  transport.punchInFrame = sIn;
  transport.punchOutFrame = sOut;
  // Trim any already pre-buffered ring frames beyond `span` so the loop wraps immediately with zero dropout
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    Track &tr = tracks[t];
    if (!tr.live) continue;
    uint32_t queued = tr.head - tr.tail;
    if (queued > span) {
      tr.head = tr.tail + span;
      tr.fileFrame = rev ? (sOut - 1u) : sIn;
    }
  }
  interrupts();
  return true;
}

FLASHMEM void storageReleaseLiveStutter() {
  if (!liveStutterActive) return;
  liveStutterActive = false;
  noInterrupts();
  transport.loopEnabled = liveStutterOrigLoop;
  transport.punchEnabled = liveStutterOrigPunch;
  transport.punchInFrame = liveStutterOrigIn;
  transport.punchOutFrame = liveStutterOrigOut;
  interrupts();
  if (transport.mode == TransportMode::Running) {
    prefillTrackStreams(transport.tapeFrame);
  }
}

FLASHMEM void storageStartTransport(bool countIn, bool waitAudio, bool waitMidi) {
  int recTrk = -1;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (tracks[t].armMode != ArmMode::Off && tracks[t].recSrc != AudioRecSrc::Off) {
      recTrk = t;
      break;
    }
  }
  bool midiArmed = false;
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    if (midiTracks[t].armMode != ArmMode::Off) {
      midiArmed = true;
      break;
    }
  }
  bool anyArmed = (recTrk >= 0) || midiArmed;
  if (anyArmed && !isValidRecordingSpeedFp(transport.targetSpeedFp)) {
    ::appEnsureValidRecordingSpeed();
  }

  uint32_t tf = transport.tapeFrame;
  const bool loopOn = transport.loopEnabled && (transport.punchOutFrame > transport.punchInFrame);
  const bool rev = (transport.targetSpeedFp < 0);

  if (rev) {
    if (tf >= MAX_REC_FRAMES) {
      tf = loopOn ? (transport.punchOutFrame > 0 ? (uint32_t)transport.punchOutFrame - 1u : 0u) : (MAX_REC_FRAMES - 1u);
    } else if (loopOn && (tf <= transport.punchInFrame || tf >= transport.punchOutFrame)) {
      tf = (transport.punchOutFrame > 0) ? ((uint32_t)transport.punchOutFrame - 1u) : 0u;
    } else if (!loopOn && tf == 0) {
      uint32_t maxContent = 0;
      for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
        if (tracks[t].recordedFrames > maxContent) maxContent = tracks[t].recordedFrames;
      }
      for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
        uint32_t cnt = 0;
        const MidiEvent *evs = midiSeqEvents(t, cnt);
        if (cnt > 0 && evs) {
          uint32_t endF = midiTicksToFrames(evs[cnt - 1].tick, bpm);
          if (endF > maxContent) maxContent = endF;
        }
      }
      if (maxContent > 0) {
        tf = min(maxContent, MAX_REC_FRAMES - 1u);
      } else if (anyArmed && transport.punchEnabled && transport.punchOutFrame > 0) {
        tf = (uint32_t)transport.punchOutFrame - 1u;
      }
    }
  } else {
    if (tf >= MAX_REC_FRAMES) {
      tf = loopOn ? (uint32_t)transport.punchInFrame : 0;
    } else if (loopOn && tf >= transport.punchOutFrame) {
      tf = transport.punchInFrame;
    }
  }
  transport.tapeFrame = tf;
  transport.subFrame = 0;
  transport.subFrameFp = 0;
  transport.spinDownStopping = false;
  transport.spinDownDone = false;
  if (transport.motorMode != TapeMotorMode::Instant && !anyArmed && !masterExportActive &&
      transport.targetSpeedFp != 0) {
    transport.curSpeedFp = (transport.targetSpeedFp < 0) ? -1024 : 1024;
  } else {
    transport.curSpeedFp = transport.targetSpeedFp;
  }

  if (recTrk >= 0) {
    Track &tr = tracks[recTrk];
    ensureTrackWavOpen(recTrk);
    // Pre-pad WAV file with silence up to the frame where recording will start
    uint32_t firstRecFrame = tf;
    if (transport.punchEnabled) {
      firstRecFrame = rev ? min(tf, (uint32_t)transport.punchOutFrame) : max(tf, (uint32_t)transport.punchInFrame);
    }
    uint64_t neededBytes = trackWavByteOffset(recTrk, firstRecFrame);
    if (tr.file.isOpen() && tr.file.fileSize() < neededBytes) {
      padTrackFileToBytePos(tr.file, neededBytes, false, recTrk);
      tr.file.sync();
    }
  }
  armRecordingStateForTrack(recTrk, tf);

  prefillTrackStreams(tf);
  midiSeqOnTransportStart(tf, bpm);

  float threshLin = 0.003162278f;
  if (recTrk >= 0) {
    threshLin = expf((float)tracks[recTrk].threshDb * 0.115129255f);
  }

  uint32_t safeSpb = max(1u, spbForBpm(bpm));
  noInterrupts();
  transport.spb = safeSpb;
  transport.beat = (int32_t)(tf / safeSpb);
  transport.sampleInBeat = 0;
  transport.waitAudioThresh = waitAudio;
  transport.waitMidiThresh = waitMidi;
  transport.audioThreshLinear = threshLin;

  if (waitAudio || waitMidi) {
    transport.mode = TransportMode::WaitThreshold;
    transport.running = false;
  } else if (countIn && songSettings().countInBeats > 0) {
    int countInBars = constrain(((int)songSettings().countInBeats + 3) / 4, 1, 4);
    int totalPulses = countInBars * (int)songTimeSigPulsesPerBar();
    transport.countInTotalBeats = totalPulses;
    transport.countInRemainingBeats = totalPulses;
    transport.mode = TransportMode::CountIn;
    transport.running = false;
  } else {
    transport.sampleInBeat = computeSampleInBeat(tf, safeSpb, rev);
    transport.clockGridDirty = true;
    transport.mode = TransportMode::Running;
    transport.running = true;
    midiSendNow((tf == 0) ? 0xFA : 0xFB);
  }
  interrupts();
}

FLASHMEM static void stageRecordedChunkFromInput(
    uint32_t rNow, uint32_t nTape, uint8_t rateMode, bool rev, bool isMono) {
  int16_t *monoChunk = reinterpret_cast<int16_t *>(chunk);
  if (rateMode == 0u) {
    if (isMono) {
      for (uint32_t i = 0; i < nTape; i++) {
        uint32_t srcIdx = rev ? (rNow + (nTape - 1u - i)) : (rNow + i);
        monoChunk[i] = (int16_t)(inputRing[srcIdx % INPUT_FRAMES] & 0xFFFFu);
      }
    } else {
      for (uint32_t i = 0; i < nTape; i++) {
        uint32_t srcIdx = rev ? (rNow + (nTape - 1u - i)) : (rNow + i);
        chunk[i] = inputRing[srcIdx % INPUT_FRAMES];
      }
    }
  } else if (rateMode == 1u) {
    // +/-0.50x: 2 real-time input samples -> 1 tape frame (boxcar anti-alias average)
    for (uint32_t k = 0; k < nTape; k++) {
      uint32_t p0 = inputRing[(rNow + (k * 2u)) % INPUT_FRAMES];
      uint32_t p1 = inputRing[(rNow + (k * 2u) + 1u) % INPUT_FRAMES];
      int16_t avgL = (int16_t)(((int32_t)(int16_t)(p0 & 0xFFFFu) + (int32_t)(int16_t)(p1 & 0xFFFFu)) >> 1);
      int16_t avgR = (int16_t)(((int32_t)(int16_t)(p0 >> 16) + (int32_t)(int16_t)(p1 >> 16)) >> 1);
      uint32_t dst = rev ? (nTape - 1u - k) : k;
      if (isMono) {
        monoChunk[dst] = avgL;
      } else {
        chunk[dst] = (uint32_t)(uint16_t)avgL | ((uint32_t)(uint16_t)avgR << 16);
      }
    }
  } else {
    // +/-2.00x: 1 real-time input sample -> 2 tape frames (linear midpoint expansion)
    uint32_t prev = recording.prevPackedSample;
    bool hasPrev = recording.hasPrevPackedSample;
    uint32_t outCount = 0u;
    for (uint32_t k = 0; outCount < nTape; k++) {
      uint32_t cur = inputRing[(rNow + k) % INPUT_FRAMES];
      if (!hasPrev) {
        prev = cur;
        hasPrev = true;
      }
      int16_t mL = (int16_t)(((int32_t)(int16_t)(prev & 0xFFFFu) + (int32_t)(int16_t)(cur & 0xFFFFu)) >> 1);
      int16_t mR = (int16_t)(((int32_t)(int16_t)(prev >> 16) + (int32_t)(int16_t)(cur >> 16)) >> 1);
      uint32_t mid = (uint32_t)(uint16_t)mL | ((uint32_t)(uint16_t)mR << 16);
      uint32_t d0 = rev ? (nTape - 1u - outCount) : outCount;
      if (isMono) monoChunk[d0] = mL; else chunk[d0] = mid;
      outCount++;
      if (outCount < nTape) {
        uint32_t d1 = rev ? (nTape - 1u - outCount) : outCount;
        if (isMono) monoChunk[d1] = (int16_t)(cur & 0xFFFFu); else chunk[d1] = cur;
        outCount++;
      }
      prev = cur;
    }
    recording.prevPackedSample = prev;
    recording.hasPrevPackedSample = hasPrev;
  }
}

// ============================================================================
// Single-Level Audio Tape Pass Undo (_UNDO.TMP) & 32-Sample Disk Punch Crossfade
// ============================================================================
struct TapePassUndoState {
  bool valid = false;
  bool capturing = false;
  bool isRedo = false;
  bool reverseCapture = false;
  int8_t track = -1;
  uint32_t anchorFrame = 0;
  uint32_t minFrame = 0;
  uint32_t maxFrame = 0;
  uint32_t prevRecordedFrames = 0;
  uint32_t postRecordedFrames = 0;
  FsFile undoFile;
};
static TapePassUndoState tapeUndo;

FLASHMEM static void undoTmpPathByName(const char *songName, char *out, size_t sz) {
  snprintf(out, sz, "%s/%s/AUDIO/_UNDO.TMP", SONGS_DIR, songName);
}

FLASHMEM void storageClearTapeUndoState() {
  if (tapeUndo.undoFile.isOpen()) {
    tapeUndo.undoFile.close();
  }
  if (activeSongName[0] != '\0') {
    char uPath[80];
    undoTmpPathByName(activeSongName, uPath, sizeof(uPath));
    if (SD.sdfs.exists(uPath)) {
      SD.sdfs.remove(uPath);
    }
  }
  tapeUndo.valid = false;
  tapeUndo.capturing = false;
  tapeUndo.isRedo = false;
  tapeUndo.reverseCapture = false;
  tapeUndo.track = -1;
  tapeUndo.anchorFrame = 0;
  tapeUndo.minFrame = 0;
  tapeUndo.maxFrame = 0;
  tapeUndo.prevRecordedFrames = 0;
  tapeUndo.postRecordedFrames = 0;
}

FLASHMEM bool storageCanUndoTapePass(int track) {
  return tapeUndo.valid && !tapeUndo.capturing && tapeUndo.track == track &&
         tapeUndo.maxFrame > tapeUndo.minFrame;
}

FLASHMEM bool storageIsTapePassRedo(int track) {
  return storageCanUndoTapePass(track) && tapeUndo.isRedo;
}

FLASHMEM static void beginTapeUndoPass(int recTrk, uint32_t startTapeFrame, bool rev) {
  if (recTrk < 0 || recTrk >= NUM_AUDIO_TRACKS || activeSongName[0] == '\0') return;
  storageClearTapeUndoState();
  ensureSongAudioDir(activeSongName);
  char uPath[80];
  undoTmpPathByName(activeSongName, uPath, sizeof(uPath));
  tapeUndo.undoFile = SD.sdfs.open(uPath, O_RDWR | O_CREAT | O_TRUNC);
  tapeUndo.track = (int8_t)recTrk;
  tapeUndo.capturing = tapeUndo.undoFile.isOpen();
  tapeUndo.valid = false;
  tapeUndo.isRedo = false;
  tapeUndo.reverseCapture = rev;
  tapeUndo.anchorFrame = startTapeFrame;
  const uint32_t initEdge = rev ? (startTapeFrame + 1u) : startTapeFrame;
  tapeUndo.minFrame = initEdge;
  tapeUndo.maxFrame = initEdge;
  tapeUndo.prevRecordedFrames = tracks[recTrk].recordedFrames;
  tapeUndo.postRecordedFrames = tracks[recTrk].recordedFrames;
}

FLASHMEM static void finalizeTapeUndoPass() {
  if (!tapeUndo.capturing) return;
  tapeUndo.capturing = false;
  if (tapeUndo.undoFile.isOpen()) {
    tapeUndo.undoFile.sync();
    tapeUndo.undoFile.close();
  }
  if (tapeUndo.track >= 0 && tapeUndo.track < NUM_AUDIO_TRACKS && tapeUndo.maxFrame > tapeUndo.minFrame) {
    tapeUndo.postRecordedFrames = tracks[tapeUndo.track].recordedFrames;
    tapeUndo.valid = true;
    tapeUndo.isRedo = false;
  } else {
    storageClearTapeUndoState();
  }
}

FLASHMEM static inline void blendFrameQ5(void *dstBuf, const void *oldBuf, uint32_t idx, int32_t wNew, bool isMono) {
  if (isMono) {
    int16_t *dst = reinterpret_cast<int16_t *>(dstBuf);
    const int16_t *src = reinterpret_cast<const int16_t *>(oldBuf);
    int32_t o = (int32_t)src[idx];
    int32_t n = (int32_t)dst[idx];
    dst[idx] = (int16_t)(o + (((n - o) * wNew) >> 5));
  } else {
    uint32_t *dst = reinterpret_cast<uint32_t *>(dstBuf);
    const uint32_t *src = reinterpret_cast<const uint32_t *>(oldBuf);
    uint32_t ov = src[idx], nv = dst[idx];
    int32_t oL = (int16_t)(ov & 0xFFFFu), oR = (int16_t)(ov >> 16);
    int32_t nL = (int16_t)(nv & 0xFFFFu), nR = (int16_t)(nv >> 16);
    int16_t mL = (int16_t)(oL + (((nL - oL) * wNew) >> 5));
    int16_t mR = (int16_t)(oR + (((nR - oR) * wNew) >> 5));
    dst[idx] = (uint32_t)(uint16_t)mL | ((uint32_t)(uint16_t)mR << 16);
  }
}

FLASHMEM static void captureUndoAndCrossfadeChunk(
    int recTrk, uint32_t firstTapeFrame, uint32_t nTape, uint64_t bytePos,
    uint32_t bpf, bool isMono, bool rev, bool isFinalExitChunk) {
  Track &tr = tracks[recTrk];
  uint8_t *oldBuf = reinterpret_cast<uint8_t *>(chunk) + 8192u; // Upper 8 KB of RAM1 chunk[]
  const size_t bytes = (size_t)nTape * bpf;

  if (firstTapeFrame < tapeUndo.prevRecordedFrames) {
    uint32_t availOld = min(nTape, tapeUndo.prevRecordedFrames - firstTapeFrame);
    uint32_t gotOld = 0u;
    if (tr.file.curPosition() == bytePos || tr.file.seekSet(bytePos)) {
      int rd = tr.file.read(oldBuf, (size_t)availOld * bpf);
      gotOld = (rd > 0) ? ((uint32_t)rd / bpf) : 0u;
    }
    if (gotOld < nTape) {
      memset(oldBuf + (size_t)gotOld * bpf, 0, (size_t)(nTape - gotOld) * bpf);
    }
  } else {
    memset(oldBuf, 0, bytes);
  }

  // 32-sample (0.73 ms) linear disk punch-in & punch-out crossfade against pre-existing tape audio
  if (tapeUndo.track == recTrk && tapeUndo.prevRecordedFrames > 0) {
    constexpr uint32_t XFADE_LEN = 32u;
    for (uint32_t i = 0; i < nTape; i++) {
      uint32_t f = firstTapeFrame + i;
      uint32_t distIn = !rev ? ((f >= tapeUndo.anchorFrame) ? (f - tapeUndo.anchorFrame) : XFADE_LEN)
                             : ((tapeUndo.anchorFrame >= f) ? (tapeUndo.anchorFrame - f) : XFADE_LEN);
      if (distIn < XFADE_LEN) {
        blendFrameQ5(chunk, oldBuf, i, (int32_t)(distIn + 1u), isMono);
      }
    }
    if (isFinalExitChunk && nTape > 0) {
      uint32_t fadeLen = min(XFADE_LEN, nTape);
      for (uint32_t j = 0; j < fadeLen; j++) {
        uint32_t idx = !rev ? (nTape - fadeLen + j) : j;
        int32_t wNew = !rev ? (int32_t)(((fadeLen - 1u - j) * XFADE_LEN) / fadeLen)
                            : (int32_t)((j * XFADE_LEN) / fadeLen);
        blendFrameQ5(chunk, oldBuf, idx, wNew, isMono);
      }
    }
  }

  // Append untouched pre-overwrite frames sequentially to _UNDO.TMP
  if (tapeUndo.capturing && tapeUndo.track == recTrk && tapeUndo.undoFile.isOpen()) {
    const bool contig = !rev ? (firstTapeFrame == tapeUndo.maxFrame)
                             : (firstTapeFrame + nTape == tapeUndo.minFrame);
    if (contig) {
      if (rev) {
        reverseAudioFramesInBuf(oldBuf, nTape, isMono);
      }
      if (tapeUndo.undoFile.write(oldBuf, bytes) == bytes) {
        if (firstTapeFrame < tapeUndo.minFrame) tapeUndo.minFrame = firstTapeFrame;
        if (firstTapeFrame + nTape > tapeUndo.maxFrame) tapeUndo.maxFrame = firstTapeFrame + nTape;
      } else {
        tapeUndo.capturing = false;
      }
    } else {
      tapeUndo.capturing = false;
    }
  }
}

FLASHMEM bool storageToggleUndoLastTapePass(int track) {
  if (!storageCanUndoTapePass(track) || recording.mode != Recording::Idle) return false;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  if (activeSongName[0] == '\0') return false;

  char uPath[80];
  undoTmpPathByName(activeSongName, uPath, sizeof(uPath));
  FsFile uf = SD.sdfs.open(uPath, O_RDWR);
  if (!uf.isOpen()) {
    storageClearTapeUndoState();
    return false;
  }

  ensureTrackWavOpen(track);
  Track &tr = tracks[track];
  if (!tr.file.isOpen()) {
    uf.close();
    return false;
  }

  const uint32_t bpf = audioTrackBytesPerFrame(track);
  const bool isMono = isAudioTrackMono(track);
  const uint64_t endByte = trackWavByteOffset(track, tapeUndo.maxFrame);
  if (tr.file.fileSize() < endByte) {
    if (!padTrackFileToBytePos(tr.file, endByte, false, track)) {
      uf.close();
      return false;
    }
  }

  uint8_t *bufA = reinterpret_cast<uint8_t *>(chunk);
  uint8_t *bufB = reinterpret_cast<uint8_t *>(chunk) + 8192u;
  const uint32_t halfCap = 8192u / bpf;
  bool ok = true;

  if (!tapeUndo.reverseCapture) {
    uint32_t cur = tapeUndo.minFrame;
    while (cur < tapeUndo.maxFrame) {
      uint32_t n = min(halfCap, tapeUndo.maxFrame - cur);
      size_t bytes = (size_t)n * bpf;
      uint64_t trPos = trackWavByteOffset(track, cur);
      uint64_t uPos = (uint64_t)(cur - tapeUndo.minFrame) * bpf;

      int rdA = tr.file.seekSet(trPos) ? tr.file.read(bufA, bytes) : 0;
      uint32_t gotA = (rdA > 0) ? ((uint32_t)rdA / bpf) : 0u;
      if (gotA < n) memset(bufA + (size_t)gotA * bpf, 0, (size_t)(n - gotA) * bpf);

      int rdB = uf.seekSet(uPos) ? uf.read(bufB, bytes) : 0;
      uint32_t gotB = (rdB > 0) ? ((uint32_t)rdB / bpf) : 0u;
      if (gotB < n) memset(bufB + (size_t)gotB * bpf, 0, (size_t)(n - gotB) * bpf);

      if (!tr.file.seekSet(trPos) || tr.file.write(bufB, bytes) != bytes ||
          !uf.seekSet(uPos) || uf.write(bufA, bytes) != bytes) {
        ok = false;
        break;
      }
      cur += n;
    }
  } else {
    uint32_t hi = tapeUndo.maxFrame;
    while (hi > tapeUndo.minFrame) {
      uint32_t n = min(halfCap, hi - tapeUndo.minFrame);
      size_t bytes = (size_t)n * bpf;
      uint32_t lo = hi - n;
      uint64_t trPos = trackWavByteOffset(track, lo);
      uint64_t uPos = (uint64_t)(tapeUndo.maxFrame - hi) * bpf;

      int rdA = tr.file.seekSet(trPos) ? tr.file.read(bufA, bytes) : 0;
      uint32_t gotA = (rdA > 0) ? ((uint32_t)rdA / bpf) : 0u;
      if (gotA < n) memset(bufA + (size_t)gotA * bpf, 0, (size_t)(n - gotA) * bpf);

      int rdB = uf.seekSet(uPos) ? uf.read(bufB, bytes) : 0;
      uint32_t gotB = (rdB > 0) ? ((uint32_t)rdB / bpf) : 0u;
      if (gotB < n) memset(bufB + (size_t)gotB * bpf, 0, (size_t)(n - gotB) * bpf);

      reverseAudioFramesInBuf(bufA, n, isMono);
      reverseAudioFramesInBuf(bufB, n, isMono);

      if (!tr.file.seekSet(trPos) || tr.file.write(bufB, bytes) != bytes ||
          !uf.seekSet(uPos) || uf.write(bufA, bytes) != bytes) {
        ok = false;
        break;
      }
      hi = lo;
    }
  }

  uf.sync();
  uf.close();
  if (!ok) return false;

  tapeUndo.isRedo = !tapeUndo.isRedo;
  tr.recordedFrames = tapeUndo.isRedo ? tapeUndo.prevRecordedFrames : tapeUndo.postRecordedFrames;
  if (tr.recordedFrames == 0) {
    if (tr.file.isOpen()) {
      tr.file.close();
    }
    char wPath[64];
    trackWavByName(activeSongName, track, wPath, sizeof(wPath));
    if (SD.sdfs.exists(wPath)) {
      SD.sdfs.remove(wPath);
    }
    if (tr.state != TrackState::Muted) {
      tr.state = TrackState::Empty;
    }
  } else {
    if (tr.state == TrackState::Empty) {
      tr.state = TrackState::Playing;
    }
    finalizeTrackWavFile(tr.file, tr.recordedFrames, track);
  }
  rebuildTrackOverviewFromFile(track);
  prefillTrackStreams(transport.tapeFrame);
  songDirty = true;
  syncSdCard();
  return true;
}

FLASHMEM static bool computeDrainBatchCounts(uint32_t limitNow, bool flushAll, bool rev,
                                             uint8_t rateMode, uint32_t batchCap,
                                             uint32_t &outNIn, uint32_t &outNTape) {
  int32_t avail = (int32_t)(limitNow - recording.readNow);
  if (avail <= 0) return false;
  if (rev && recording.writeTapeFrame == 0xFFFFFFFFu) {
    recording.readNow = limitNow;
    return false;
  }
  if (avail > (int32_t)INPUT_FRAMES) {
    uint32_t dropIn = (uint32_t)avail - INPUT_FRAMES;
    if (rateMode == 1u) dropIn = (dropIn + 1u) & ~1u;
    uint32_t dropTape = (rateMode == 1u) ? (dropIn >> 1) : ((rateMode == 2u) ? (dropIn << 1) : dropIn);
    recording.readNow += dropIn;
    recording.hasPrevPackedSample = false;
    if (rev) {
      if (recording.writeTapeFrame == 0xFFFFFFFFu || recording.writeTapeFrame < dropTape) {
        recording.writeTapeFrame = 0xFFFFFFFFu;
        recording.readNow = limitNow;
        return false;
      }
      recording.writeTapeFrame -= dropTape;
    } else {
      recording.writeTapeFrame += dropTape;
    }
    avail = (int32_t)(limitNow - recording.readNow);
    if (avail <= 0) return false;
  }

  uint32_t nIn = 0u, nTape = 0u;
  if (rateMode == 1u) {
    uint32_t maxTape = min(batchCap, (uint32_t)(INPUT_FRAMES / 4u));
    if (!flushAll && (uint32_t)avail < maxTape * 2u) return false;
    nTape = min((uint32_t)avail >> 1, maxTape);
    if (nTape == 0u) {
      if (flushAll) recording.readNow = limitNow;
      return false;
    }
    if (rev && nTape > recording.writeTapeFrame + 1u) nTape = recording.writeTapeFrame + 1u;
    nIn = nTape * 2u;
  } else if (rateMode == 2u) {
    uint32_t maxIn = batchCap >> 1;
    if (!flushAll && (uint32_t)avail < maxIn) return false;
    nIn = min((uint32_t)avail, maxIn);
    nTape = nIn * 2u;
    if (rev && nTape > recording.writeTapeFrame + 1u) {
      nTape = recording.writeTapeFrame + 1u;
      nIn = (nTape + 1u) >> 1;
    }
  } else {
    if (!flushAll && (uint32_t)avail < batchCap) return false;
    nTape = min((uint32_t)avail, batchCap);
    if (rev && nTape > recording.writeTapeFrame + 1u) nTape = recording.writeTapeFrame + 1u;
    nIn = nTape;
  }
  if (nTape == 0u) {
    recording.readNow += (uint32_t)avail;
    return false;
  }
  outNIn = nIn;
  outNTape = nTape;
  return true;
}

FLASHMEM static void drainRecordingBuffer(bool flushAll) {
  int recTrk = recording.track;
  if (recTrk < 0 || recTrk >= NUM_AUDIO_TRACKS) return;
  Track &tr = tracks[recTrk];
  if (!tr.file.isOpen()) return;

  // Latch `windowEntered` first so `readNow` / `writeTapeFrame` are never stale.
  if (recording.windowEntered) {
    noInterrupts();
    recording.windowEntered = false;
    uint32_t sNow = recording.startNow;
    uint32_t sTape = recording.startTapeFrame;
    interrupts();
    recording.readNow = sNow;
    recording.writeTapeFrame = sTape;
    recording.hasPrevPackedSample = false;
    recording.firstOverviewCol = 32767;
    recording.lastOverviewCol = -1;
    if (!tapeUndo.capturing) {
      beginTapeUndoPass(recTrk, sTape, recording.reverse);
    }
  }

  const bool rev = recording.reverse;
  const uint8_t rateMode = recording.speedRateMode;
  const uint32_t batchCap = CHUNK_FRAMES / 2u; // 2048 frames = 8 KB so upper half of chunk[] is free for undo/crossfade staging
  for (;;) {
    uint32_t limitNow = recording.activeInWindow ? transport.now : recording.endNow;
    uint32_t nIn = 0u, nTape = 0u;
    if (!computeDrainBatchCounts(limitNow, flushAll, rev, rateMode, batchCap, nIn, nTape)) break;

    const uint32_t bpf = audioTrackBytesPerFrame(recTrk);
    const bool isMono = isAudioTrackMono(recTrk);
    uint32_t firstTapeFrame = rev ? (recording.writeTapeFrame + 1u - nTape) : recording.writeTapeFrame;
    uint64_t bytePos = trackWavByteOffset(recTrk, firstTapeFrame);

    if (tr.file.fileSize() < bytePos) {
      if (!padTrackFileToBytePos(tr.file, bytePos, !flushAll, recTrk)) break;
      continue;
    }

    stageRecordedChunkFromInput(recording.readNow, nTape, rateMode, rev, isMono);

    const uint32_t minStepIn = (rateMode == 1u) ? 2u : 1u;
    const bool isFinalExitChunk =
        flushAll && !recording.activeInWindow &&
        (((int32_t)(limitNow - (recording.readNow + nIn)) < (int32_t)minStepIn) ||
         (rev && recording.writeTapeFrame + 1u == nTape));
    captureUndoAndCrossfadeChunk(recTrk, firstTapeFrame, nTape, bytePos, bpf, isMono, rev, isFinalExitChunk);

    bool wroteOk = false;
    if (tr.file.curPosition() == bytePos || tr.file.seekSet(bytePos)) {
      wroteOk = (tr.file.write(chunk, nTape * bpf) == (size_t)(nTape * bpf));
    }

    updateTrackOverviewChunk(recTrk, firstTapeFrame, chunk, nTape);

    recording.readNow += nIn;
    if (rev) {
      recording.writeTapeFrame = (recording.writeTapeFrame >= nTape) ? (recording.writeTapeFrame - nTape) : 0xFFFFFFFFu;
    } else {
      recording.writeTapeFrame += nTape;
    }
    if (wroteOk) {
      recording.writtenFrames += nTape;
      uint32_t endFrame = firstTapeFrame + nTape;
      if (endFrame > tr.recordedFrames) {
        tr.recordedFrames = endFrame;
      }
      if (tr.state == TrackState::Empty) {
        tr.state = TrackState::Playing;
      }
      songDirty = true;
    }
    if (!flushAll) {
      midiSeqFastService();
      samplerServiceActiveStreams(true);
      sf2ServiceStreams(true);
      break;
    }
    if (transport.mode == TransportMode::Running) {
      midiSeqFastService();
      samplerServiceActiveStreams(true);
      sf2ServiceStreams(true);
    }
  }
}

FLASHMEM void storageStopTransport() {
  // Manual save only: stopping transport flushes active WAV stream but never auto-saves SONG.DAT / MIDI.DAT
  bool wasRunning = (transport.mode != TransportMode::Stopped);
  bool wasActive = recording.activeInWindow;
  uint32_t stopNow = transport.now;
  noInterrupts();
  if (liveStutterActive) {
    liveStutterActive = false;
    transport.loopEnabled = liveStutterOrigLoop;
    transport.punchEnabled = liveStutterOrigPunch;
    transport.punchInFrame = liveStutterOrigIn;
    transport.punchOutFrame = liveStutterOrigOut;
  }
  transport.mode = TransportMode::Stopped;
  transport.running = false;
  transport.spinDownStopping = false;
  transport.spinDownDone = false;
  transport.tapeBrakeHeld = false;
  transport.tapeBrakeFastOverride = false;
  transport.curSpeedFp = transport.targetSpeedFp;
  if (recording.activeInWindow) {
    recording.activeInWindow = false;
    recording.mode = Recording::Finishing;
    recording.endNow = stopNow;
    recording.windowExited = true;
  }
  interrupts();

  if (wasRunning) {
    midiSendNow(0xFC);
  }
  midiSeqOnTransportStop();

  int recTrk = recording.track;
  if (wasActive || recording.windowExited || recording.mode == Recording::Finishing) {
    drainRecordingBuffer(true);
    finalizeTapeUndoPass();
    if (recTrk >= 0 && tracks[recTrk].file.isOpen() && tracks[recTrk].recordedFrames > 0) {
      finalizeTrackWavFile(tracks[recTrk].file, tracks[recTrk].recordedFrames, recTrk);
      songDirty = true;
    }
    recording.windowExited = false;
  }

  if (recTrk >= 0 && recTrk < NUM_AUDIO_TRACKS) {
    Track &tr = tracks[recTrk];
    if (recording.writtenFrames > 0) {
      tr.armMode = ArmMode::Off;
    }
    if (tr.recordedFrames == 0) {
      if (tr.file.isOpen()) {
        tr.file.close();
      }
      char wPath[64];
      trackWavByName(activeSongName, recTrk, wPath, sizeof(wPath));
      if (SD.sdfs.exists(wPath)) {
        SD.sdfs.remove(wPath);
      }
    } else if (tr.file.isOpen()) {
      uint64_t validBytes = trackWavByteOffset(recTrk, tr.recordedFrames);
      if (tr.file.fileSize() > validBytes && tr.file.seekSet(validBytes)) {
        tr.file.truncate();
        writeWavHeader(tr.file, tr.recordedFrames, recTrk);
        tr.file.sync();
      }
    }
    if (recording.autoMute) {
      tr.state = (recording.prevWasMuted && tr.recordedFrames > 0)
                     ? TrackState::Muted
                     : ((tr.recordedFrames > 0) ? TrackState::Playing : TrackState::Empty);
      recording.autoMute = false;
      recording.prevWasMuted = false;
    }
  }

  recording.src = AudioRecSrc::Off;
  recording.autoMute = false;
  recording.prevWasMuted = false;
  recording.reverse = false;
  recording.mode = Recording::Idle;
  recording.track = -1;
}

static bool inKeepStreaming = false;
static bool smpRecOpen = false;

FLASHMEM void storageKeepTracksStreaming() {
  if (transport.mode == TransportMode::Running) {
    int chunks = (abs(transport.targetSpeedFp) > SPEED_FP_ONE) ? 2 : 1;
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      if (tracks[t].live) fillTrackRing(t, chunks);
    }
  }
  if (!smpRecOpen) {
    samplerServiceActiveStreams();
  }
}

FLASHMEM void keepStreaming(bool topUp) {
  if (inKeepStreaming) return;
  inKeepStreaming = true;
  midiSeqFastService();
  if (transport.mode == TransportMode::Running) {
    int chunks = (abs(transport.targetSpeedFp) > SPEED_FP_ONE) ? 2 : 1;
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      if (tracks[t].live) fillTrackRing(t, chunks);
    }
  }
  if (!smpRecOpen) {
    samplerServiceActiveStreams(topUp);
    sf2ServiceStreams(true);
    samplerServiceActiveStreams(topUp);
  }
  inKeepStreaming = false;
}

// ============================================================================
// Sampler Piano Key Threshold-Gated Audio-In Recording (<Song>/SAMPLES/)
// ============================================================================
static FsFile smpRecFile;
static char smpRecDir[80] = {};
static char smpRecDefaultStem[MAX_SAMPLE_REC_NAME_LEN + 1] = {};
static char smpRecTempPath[96] = {};
static int smpRecInst = 0;
static int smpRecKey = 0;
static bool smpRecTriggered = false;
static bool smpRecPendingName = false;
static SamplerRecMode smpRecMode = SamplerRecMode::ThreshAutoStartStop;
static int16_t smpRecThreshAmp = 1000;
static uint32_t smpRecReadNow = 0;
static uint32_t smpRecWrittenFrames = 0;
static uint32_t smpRecBelowFrames = 0;
static uint32_t smpRecLastAboveFrame = 0;

FLASHMEM bool storageIsSamplerKeyRecordingOpen() {
  return smpRecOpen;
}

FLASHMEM bool storageIsSamplerKeyRecordTriggered() {
  return smpRecOpen && smpRecTriggered;
}

FLASHMEM SamplerRecMode storageSamplerKeyRecMode() {
  return smpRecMode;
}

FLASHMEM void storageCancelSamplerKeyRecord() {
  if (!smpRecOpen && !smpRecFile.isOpen()) return;
  noInterrupts();
  samplerRecActive = false;
  interrupts();
  if (smpRecFile.isOpen()) {
    smpRecFile.close();
  }
  if (smpRecTempPath[0] != '\0' && SD.sdfs.exists(smpRecTempPath)) {
    SD.sdfs.remove(smpRecTempPath);
  }
  smpRecOpen = false;
  smpRecTriggered = false;
  smpRecMode = SamplerRecMode::ThreshAutoStartStop;
}

FLASHMEM void storageDiscardPendingSamplerKeyRecord() {
  if (!smpRecPendingName) return;
  smpRecPendingName = false;
  if (smpRecTempPath[0] != '\0' && SD.sdfs.exists(smpRecTempPath)) {
    SD.sdfs.remove(smpRecTempPath);
    syncSdCard();
  }
}

FLASHMEM static void resolvePendingSamplerRecStem(const char *sampleName, char *outStem, size_t stemSz) {
  if (!outStem || stemSz == 0) return;
  outStem[0] = '\0';
  sanitizeSampleRecName(sampleName, outStem, stemSz);
  if (outStem[0] == '\0') {
    sanitizeSampleRecName(smpRecDefaultStem, outStem, stemSz);
  }
  if (outStem[0] == '\0') {
    snprintf(outStem, stemSz, "SMP_%02d - %s", smpRecInst + 1, samplerKeyNoteName(smpRecKey));
  }
}

FLASHMEM bool storagePendingSamplerRecTargetExists(const char *sampleName, char *outLabel, size_t labelSz) {
  if (!smpRecPendingName) return false;
  char stem[MAX_SAMPLE_REC_NAME_LEN + 1] = {};
  resolvePendingSamplerRecStem(sampleName, stem, sizeof(stem));
  char finalPath[SAMPLER_PATH_MAX];
  snprintf(finalPath, sizeof(finalPath), "%s/%s.wav", smpRecDir, stem);
  if (!SD.sdfs.exists(finalPath)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s.WAV", stem);
  }
  return true;
}

FLASHMEM bool storageCommitPendingSamplerKeyRecord(const char *sampleName) {
  if (!smpRecPendingName) return false;
  smpRecPendingName = false;

  char stem[MAX_SAMPLE_REC_NAME_LEN + 1] = {};
  resolvePendingSamplerRecStem(sampleName, stem, sizeof(stem));

  char finalPath[SAMPLER_PATH_MAX];
  snprintf(finalPath, sizeof(finalPath), "%s/%s.wav", smpRecDir, stem);

  const bool keepRand = samplerIsKeyRandomize(smpRecInst, smpRecKey);
  samplerStopAllStreams();
  samplerClearKey(smpRecInst, smpRecKey);
  if (SD.sdfs.exists(finalPath)) {
    SD.sdfs.remove(finalPath);
  }
  bool ok = SD.sdfs.rename(smpRecTempPath, finalPath);
  if (!ok && smpRecTempPath[0] != '\0' && SD.sdfs.exists(smpRecTempPath)) {
    SD.sdfs.remove(smpRecTempPath);
  }
  syncSdCard();

  if (ok) {
    samplerAssignSample(smpRecInst, smpRecKey, finalPath);
    if (keepRand) {
      samplerSetKeyRandomize(smpRecInst, smpRecKey, true);
    }
    samplerRefreshDirRandomVariants(smpRecDir);
    if (!isPresetEditSessionActive()) {
      markSongDirty();
    }
  } else {
    uiShowToast("REC WRITE ERR");
  }
  noteUserActivity();
  uiForceRedraw();
  return ok;
}

FLASHMEM void storageTriggerSamplerKeyRecordNow() {
  if (!smpRecOpen || smpRecTriggered) return;
  uint32_t curNow = transport.now;
  int32_t avail = (int32_t)(curNow - smpRecReadNow);
  if (avail > 32) {
    smpRecReadNow = curNow - 32u;
  } else if (avail < 0) {
    smpRecReadNow = curNow;
  }
  smpRecTriggered = true;
  smpRecWrittenFrames = 0;
  smpRecBelowFrames = 0;
  smpRecLastAboveFrame = 0;
  noteUserActivity();
  drawSamplerKeyModal(false);
  uiForceRedraw();
}

FLASHMEM static bool finalizeSamplerKeyRecord() {
  if (!smpRecOpen) return false;
  noInterrupts();
  samplerRecActive = false;
  interrupts();

  constexpr uint32_t SMP_TAIL_PAD_FRAMES = 512u;
  uint32_t keepFrames = smpRecWrittenFrames;
  if (smpRecMode == SamplerRecMode::ThreshAutoStartStop && smpRecLastAboveFrame > 0) {
    keepFrames = min(smpRecWrittenFrames, smpRecLastAboveFrame + SMP_TAIL_PAD_FRAMES);
  }
  keepFrames = max(keepFrames, 1u);

  bool ok = false;
  if (smpRecFile.isOpen()) {
    uint64_t validBytes = (uint64_t)WAV_DATA_OFFSET + (uint64_t)keepFrames * sizeof(uint32_t);
    if (smpRecFile.fileSize() > validBytes && smpRecFile.seekSet(validBytes)) {
      smpRecFile.truncate();
    }
    ok = writeWavHeader(smpRecFile, keepFrames, 0);
    smpRecFile.sync();
    smpRecFile.close();
  }

  if (!ok && smpRecTempPath[0] != '\0' && SD.sdfs.exists(smpRecTempPath)) {
    SD.sdfs.remove(smpRecTempPath);
  }
  syncSdCard();

  smpRecOpen = false;
  smpRecTriggered = false;
  smpRecMode = SamplerRecMode::ThreshAutoStartStop;
  smpRecPendingName = ok;

  closeSamplerKeyModal();
  if (ok) {
    openSamplerRecKeyboard(smpRecDefaultStem, false);
  } else {
    uiShowToast("REC WRITE ERR");
  }
  noteUserActivity();
  uiForceRedraw();
  return ok;
}

FLASHMEM bool storageFinishSamplerKeyRecordNow() {
  if (!smpRecOpen || !smpRecTriggered) return false;
  uint32_t curNow = transport.now;
  int32_t avail = (int32_t)(curNow - smpRecReadNow);
  if (avail > (int32_t)INPUT_FRAMES) {
    smpRecReadNow = curNow - INPUT_FRAMES;
    avail = (int32_t)INPUT_FRAMES;
  }
  while (avail > 0 && smpRecFile.isOpen()) {
    uint32_t n = min((uint32_t)avail, (uint32_t)CHUNK_FRAMES);
    for (uint32_t k = 0; k < n; k++) {
      chunk[k] = inputRing[(smpRecReadNow + k) % INPUT_FRAMES];
    }
    if (smpRecFile.write(chunk, n * sizeof(uint32_t)) != (size_t)(n * sizeof(uint32_t))) {
      break;
    }
    smpRecReadNow += n;
    smpRecWrittenFrames += n;
    avail -= (int32_t)n;
  }
  if (smpRecWrittenFrames == 0 && smpRecFile.isOpen()) {
    chunk[0] = 0;
    if (smpRecFile.write(chunk, sizeof(uint32_t)) == sizeof(uint32_t)) {
      smpRecWrittenFrames = 1;
    }
  }
  smpRecLastAboveFrame = smpRecWrittenFrames;
  return finalizeSamplerKeyRecord();
}

FLASHMEM bool storageStartSamplerKeyRecord(int instIdx, int keyIdx, SamplerRecMode mode) {
  storageCancelSamplerKeyRecord();
  storageDiscardPendingSamplerKeyRecord();
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;

  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  fmSynthAllNotesOff();
  samplerStopAllStreams();
  sf2StopAllStreams();

  ensureSongsRootDir();
  if (isPresetEditSessionActive()) {
    if (!fmSynthResolvePresetRecordSampleDir(instIdx, smpRecDir, sizeof(smpRecDir))) {
      return false;
    }
  } else {
    const char *songName = (activeSongName[0] != '\0') ? activeSongName : "SONG_001";
    char sDir[64];
    songDirByName(songName, sDir, sizeof(sDir));
    if (!SD.sdfs.exists(sDir)) SD.sdfs.mkdir(sDir);
    snprintf(smpRecDir, sizeof(smpRecDir), "%s/SAMPLES", sDir);
    if (!SD.sdfs.exists(smpRecDir)) SD.sdfs.mkdir(smpRecDir);
  }

  const FmPatch &p = fmSynthPatch(instIdx);
  char instName[16];
  if (p.name[0] != '\0') {
    snprintf(instName, sizeof(instName), "%s", p.name);
  } else {
    snprintf(instName, sizeof(instName), "SMP_%02d", instIdx + 1);
  }
  const char *keyName = samplerKeyNoteName(keyIdx);
  snprintf(smpRecDefaultStem, sizeof(smpRecDefaultStem), "%s - %s", instName, keyName);
  snprintf(smpRecTempPath, sizeof(smpRecTempPath), "%s/_SMPREC.TMP", smpRecDir);

  smpRecFile = SD.sdfs.open(smpRecTempPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!smpRecFile.isOpen() || !writeWavHeader(smpRecFile, 0, 0)) {
    if (smpRecFile.isOpen()) smpRecFile.close();
    if (SD.sdfs.exists(smpRecTempPath)) SD.sdfs.remove(smpRecTempPath);
    return false;
  }
  smpRecFile.sync();

  float threshLin = expf((float)songSettings().defaultThreshDb * 0.115129255f);
  smpRecThreshAmp = (int16_t)constrain((int32_t)(threshLin * 32768.0f + 0.5f), 1, 32767);
  smpRecInst = instIdx;
  smpRecKey = keyIdx;
  smpRecTriggered = false;
  smpRecMode = mode;
  smpRecWrittenFrames = 0;
  smpRecBelowFrames = 0;
  smpRecLastAboveFrame = 0;

  noInterrupts();
  samplerRecActive = true;
  smpRecReadNow = transport.now;
  interrupts();
  smpRecOpen = true;
  return true;
}

FLASHMEM static void serviceSamplerKeyRecord() {
  if (!smpRecOpen) return;

  uint32_t curNow = transport.now;
  int32_t avail = (int32_t)(curNow - smpRecReadNow);
  if (avail <= 0) return;
  if (avail > (int32_t)INPUT_FRAMES) {
    smpRecReadNow = curNow - INPUT_FRAMES;
    avail = (int32_t)INPUT_FRAMES;
  }

  if (!smpRecTriggered) {
    if (smpRecMode == SamplerRecMode::ManualStartStop) {
      if (avail > 32) {
        smpRecReadNow = curNow - 32u;
      }
      return;
    }
    for (int32_t i = 0; i < avail; i++) {
      uint32_t v = inputRing[(smpRecReadNow + (uint32_t)i) % INPUT_FRAMES];
      int16_t sL = (int16_t)(v & 0xFFFF);
      int16_t sR = (int16_t)(v >> 16);
      int32_t pk = max(abs((int32_t)sL), abs((int32_t)sR));
      if (pk >= (int32_t)smpRecThreshAmp) {
        uint32_t preRoll = min((uint32_t)i, 32u);
        smpRecReadNow += ((uint32_t)i - preRoll);
        avail = (int32_t)(curNow - smpRecReadNow);
        smpRecTriggered = true;
        smpRecWrittenFrames = 0;
        smpRecBelowFrames = 0;
        smpRecLastAboveFrame = 0;
        noteUserActivity();
        drawSamplerKeyModal(false);
        uiForceRedraw();
        break;
      }
    }
    if (!smpRecTriggered) {
      if (avail > 32) {
        smpRecReadNow = curNow - 32u;
      }
      return;
    }
  }

  constexpr uint32_t SMP_MIN_REC_FRAMES = SAMPLE_RATE_HZ / 20u;        // 50 ms minimum recording
  constexpr uint32_t SMP_BELOW_HOLD_FRAMES = (SAMPLE_RATE_HZ * 3u) / 20u; // 150 ms release hold below threshold

  while (avail >= 1024) {
    uint32_t n = min((uint32_t)avail, (uint32_t)CHUNK_FRAMES);
    bool stopHere = false;
    for (uint32_t k = 0; k < n; k++) {
      uint32_t v = inputRing[(smpRecReadNow + k) % INPUT_FRAMES];
      chunk[k] = v;
      int16_t sL = (int16_t)(v & 0xFFFF);
      int16_t sR = (int16_t)(v >> 16);
      int32_t pk = max(abs((int32_t)sL), abs((int32_t)sR));
      uint32_t frameIdx = smpRecWrittenFrames + k + 1u;
      if (pk >= (int32_t)smpRecThreshAmp) {
        smpRecBelowFrames = 0;
        smpRecLastAboveFrame = frameIdx;
      } else if (smpRecMode == SamplerRecMode::ThreshAutoStartStop) {
        smpRecBelowFrames++;
        if (smpRecBelowFrames >= SMP_BELOW_HOLD_FRAMES && frameIdx >= SMP_MIN_REC_FRAMES) {
          n = k + 1u;
          stopHere = true;
          break;
        }
      }
    }

    if (!smpRecFile.isOpen() ||
        smpRecFile.write(chunk, n * sizeof(uint32_t)) != (size_t)(n * sizeof(uint32_t))) {
      storageCancelSamplerKeyRecord();
      closeSamplerKeyModal();
      uiShowToast("REC WRITE ERR");
      uiForceRedraw();
      return;
    }

    smpRecReadNow += n;
    smpRecWrittenFrames += n;
    avail = (int32_t)(transport.now - smpRecReadNow);

    if (stopHere || smpRecWrittenFrames >= MAX_REC_FRAMES) {
      finalizeSamplerKeyRecord();
      return;
    }
  }
}

FLASHMEM void serviceStorage() {
  if (smpRecOpen) {
    serviceSamplerKeyRecord();
    return;
  }

  // 0. Finish non-blocking motor spin-down stop cleanly once capstan reaches 0.00x
  if (transport.spinDownDone) {
    noInterrupts();
    transport.spinDownDone = false;
    transport.spinDownStopping = false;
    interrupts();
    storageStopTransport();
    uiForceRedraw();
    return;
  }

  // 1. Handle entry into active audio recording window (start or punch-in)
  if (recording.windowEntered) {
    noInterrupts();
    recording.windowEntered = false;
    uint32_t sNow = recording.startNow;
    uint32_t sTape = recording.startTapeFrame;
    interrupts();
    recording.readNow = sNow;
    recording.writeTapeFrame = sTape;
    recording.hasPrevPackedSample = false;
    recording.firstOverviewCol = 32767;
    recording.lastOverviewCol = -1;
    if (!tapeUndo.capturing) {
      beginTapeUndoPass(recording.track, sTape, recording.reverse);
    }
  }

  // 2. Top up all playing audio track and sampler ring buffers
  const bool recBusy = (recording.mode == Recording::Active ||
                        recording.mode == Recording::Finishing ||
                        recording.windowExited);
  samplerServiceActiveStreams(recBusy);
  if (recBusy) sf2ServiceStreams(true); else sf2ServiceStreams();
  samplerServiceStreams();
  if (transport.mode == TransportMode::Running) {
    int chunks = (abs(transport.targetSpeedFp) > SPEED_FP_ONE) ? 2 : 1;
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      if (tracks[t].live) {
        fillTrackRing(t, chunks);
      }
    }
    if (transport.loopEnabled) {
      uint32_t wrapCnt = transport.loopWrapCount;
      if (wrapCnt != lastAudioScrubWrapCount) {
        lastAudioScrubWrapCount = wrapCnt;
        if (abs(transport.targetSpeedFp) > SPEED_FP_DOUBLE &&
            recording.mode != Recording::Active &&
            recording.mode != Recording::Finishing &&
            !recording.windowExited) {
          prefillTrackStreams(transport.tapeFrame);
        }
      }
    }
  }

  // 2b. If armed and approaching punch window, incrementally pre-pad WAV file with silence
  if (transport.mode == TransportMode::Running && recording.mode == Recording::Armed &&
      !recording.activeInWindow && transport.punchEnabled && recording.track >= 0) {
    int recTrk = recording.track;
    Track &tr = tracks[recTrk];
    uint32_t targetFrame = (transport.targetSpeedFp < 0) ? transport.punchOutFrame : transport.punchInFrame;
    uint64_t targetPos = trackWavByteOffset(recTrk, targetFrame);
    if (tr.file.isOpen() && tr.file.fileSize() < targetPos) {
      uint64_t curSz = tr.file.fileSize();
      uint64_t stepPos = min(targetPos, curSz + (uint64_t)sizeof(chunk));
      padTrackFileToBytePos(tr.file, stepPos, false, recTrk);
    }
  }

  // 3. Write captured audio chunks to SD card
  if (recording.mode == Recording::Active || recording.mode == Recording::Finishing || recording.windowExited) {
    bool exited = recording.windowExited && !recording.activeInWindow;
    drainRecordingBuffer(exited);
    if (exited && (int32_t)(recording.endNow - recording.readNow) <= 0) {
      recording.windowExited = false;
      finalizeTapeUndoPass();
      int recTrk = recording.track;
      if (recTrk >= 0 && tracks[recTrk].file.isOpen()) {
        finalizeTrackWavFile(tracks[recTrk].file, tracks[recTrk].recordedFrames, recTrk);
      }
      if (recTrk >= 0 && recTrk < NUM_AUDIO_TRACKS) {
        tracks[recTrk].armMode = ArmMode::Off;
        if (recording.autoMute) {
          tracks[recTrk].state = (recording.prevWasMuted && tracks[recTrk].recordedFrames > 0)
                                     ? TrackState::Muted
                                     : ((tracks[recTrk].recordedFrames > 0) ? TrackState::Playing : TrackState::Empty);
          recording.autoMute = false;
          recording.prevWasMuted = false;
        }
        if (transport.mode == TransportMode::Running && transport.loopEnabled) {
          Track &tr = tracks[recTrk];
          noInterrupts();
          tr.live = false;
          tr.head = 0;
          tr.tail = 0;
          uint32_t curTf = transport.tapeFrame;
          interrupts();
          tr.fileFrame = curTf;
          fillTrackRing(recTrk, 2);
          noInterrupts();
          tr.live = true;
          interrupts();
        }
      }
      recording.src = AudioRecSrc::Off;
      recording.autoMute = false;
      recording.prevWasMuted = false;
      recording.mode = Recording::Idle;
      recording.track = -1;
      songDirty = true;
      uiForceRedraw();
    }
  }

  if (recording.mode == Recording::Idle) {
    flushSystemSettingsIfDirty(false);
  }
}

FLASHMEM static void drawMasterExportOverlay(const char *titleLine = nullptr) {
  using namespace m8;
  const int ovX = SX(32), ovW = SX(256);
  const int r0Y = SY(80), rH = SY(24), r1Y = r0Y + rH;
  {
    Surface s(ovW, rH);
    s.fillRect(0, 0, ovW, rH, DARK);
    s.fillRect(0, 0, ovW, PX, ACCENT);
    s.fillRect(0, 0, PX, rH, ACCENT);
    s.fillRect(ovW - PX, 0, PX, rH, ACCENT);
    s.fillRect(PX, rH - 1, ovW - 2 * PX, 1, MID);
    const char *t1 = (titleLine && titleLine[0]) ? titleLine : "EXPORTING MASTER AUDIO";
    s.drawText(max(SX(6), (ovW - textWidth(t1)) / 2), TY(rH), t1, ACCENT);
    s.blit(ovX, r0Y);
  }
  {
    Surface s(ovW, rH);
    s.fillRect(0, 0, ovW, rH, PANEL);
    s.fillRect(0, 0, PX, rH, ACCENT);
    s.fillRect(ovW - PX, 0, PX, rH, ACCENT);
    s.fillRect(0, rH - PX, ovW, PX, ACCENT);
    const char *t2 = "PRESS ANY KEY TO CANCEL";
    s.drawText(max(SX(6), (ovW - textWidth(t2)) / 2), TY(rH) - (PX / 2), t2, INK);
    s.blit(ovX, r1Y);
  }
}

FLASHMEM uint32_t storageSongMaxAudibleFrame() {
  uint32_t maxDataFrame = 0;
  const bool anySolo = anyTrackSolo();
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    bool audible = (tracks[t].state == TrackState::Playing) && (!anySolo || tracks[t].solo);
    if (audible && tracks[t].recordedFrames > maxDataFrame) {
      maxDataFrame = tracks[t].recordedFrames;
    }
  }
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    bool audible = !midiTracks[t].muted && (!anySolo || midiTracks[t].solo);
    if (!audible) continue;
    uint32_t cnt = 0;
    const MidiEvent *evs = midiSeqEvents(t, cnt);
    if (cnt > 0 && evs) {
      uint32_t endF = midiTicksToFrames(evs[cnt - 1].tick, bpm);
      if (endF > maxDataFrame) maxDataFrame = endF;
    }
  }
  return min(maxDataFrame, (uint32_t)MAX_REC_FRAMES);
}

FLASHMEM bool storageAnyTailFxActive() {
  const SongSettings &ps = songSettings();
  return ps.masterDelay > 0 || ps.masterReverb > 0 ||
         anyAudioTrackDelayOrReverbActive() || fmSynthHasActiveOutput();
}

static int lastExportStemCount = 0;

FLASHMEM int storageLastExportedStemCount() {
  return lastExportStemCount;
}

FLASHMEM static MasterExportResult runRealtimeWavBounce(const char *wavPath,
                                                        const char *overlayTitle,
                                                        uint32_t targetMaxFrame,
                                                        int32_t exportSpeedFp,
                                                        bool masterFxBypassed) {
  if (!wavPath || !wavPath[0] || targetMaxFrame == 0) {
    return MasterExportResult::Empty;
  }
  if (exportSpeedFp == 0) {
    exportSpeedFp = SPEED_FP_ONE;
  } else {
    exportSpeedFp = constrain(exportSpeedFp, -SPEED_FP_MAX, SPEED_FP_MAX);
  }

  FsFile outFile = SD.sdfs.open(wavPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!outFile.isOpen() || !writeWavHeader(outFile, 0, 0)) {
    if (outFile.isOpen()) outFile.close();
    return MasterExportResult::Error;
  }

  drawMasterExportOverlay(overlayTitle);

  fmSynthSetExportTailPhase(false);
  fmSynthAllNotesOff();
  resetMasterFxState();
  resetInstFxState();
  resetAllAudioTrackFxState();
  resetAudioInputFxState();
  resetPostFxLimiter();

  const bool revExport = (exportSpeedFp < 0);
  const uint32_t startTf = revExport ? ((targetMaxFrame > 0u) ? (targetMaxFrame - 1u) : 0u) : 0u;
  transport.targetSpeedFp = exportSpeedFp;
  transport.curSpeedFp = exportSpeedFp;
  transport.speedQuarter = speedFpToNearestQuarter(exportSpeedFp);
  transport.loopEnabled = false;
  transport.punchEnabled = false;
  metronomeOn = false;
  storageSeekTape(startTf);

  // Snap audible track mix gains to target immediately so frame 0 has no 1.5 ms GLIDE fade-in
  {
    const bool anySoloSnap = anyTrackSolo();
    noInterrupts();
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      Track &tr = tracks[t];
      bool audible = (tr.state == TrackState::Playing) && (!anySoloSnap || tr.solo);
      if (audible) {
        tr.curMix[0] = tr.mixLL;
        tr.curMix[1] = tr.mixLR;
        tr.curMix[2] = tr.mixRL;
        tr.curMix[3] = tr.mixRR;
      } else {
        tr.curMix[0] = tr.curMix[1] = tr.curMix[2] = tr.curMix[3] = 0.0f;
      }
    }
    metronomeOn = false;
    masterExportActive = true;
    interrupts();
  }

  storageStartTransport(false, false, false);
  noInterrupts();
  metronomeOn = false;
  uint32_t startNow = transport.now;
  interrupts();
  // Pre-dispatch initial tick events (including uncached SD Sampler/SF2) before draining
  midiSeqFastService();
  // Trim postFxLimiter's 32-sample lookahead pre-roll so Audio Track frame 0 lands at WAV sample 0
  uint32_t exportReadNow = startNow + LookaheadMonitorLimiter::LOOKAHEAD;

  uint8_t prevKeys = board.keys();
  uint32_t writtenFrames = 0;
  uint32_t silentRunFrames = 0;
  uint32_t tailStartWrittenFrame = 0xFFFFFFFFu;
  bool tailPhaseEntered = false;
  bool cancelled = false;
  bool writeErr = false;
  bool dropoutErr = false;

  for (;;) {
    if (usbDriveTick) usbDriveTick();

    uint8_t curKeys = board.keys();
    if ((curKeys & ~prevKeys) != 0) {
      cancelled = true;
      break;
    }
    prevKeys = curKeys;

    keepStreaming();
    midiSeqService(bpm, -1, false);

    uint32_t curNow = transport.now;
    int32_t availSigned = (int32_t)(curNow - exportReadNow);
    if (availSigned > (int32_t)INPUT_FRAMES) {
      dropoutErr = true;
      break;
    }
    uint32_t avail = (availSigned > 0) ? (uint32_t)availSigned : 0u;

    if (!tailPhaseEntered) {
      bool reachedEnd = revExport
                            ? (transport.mode != TransportMode::Running)
                            : (transport.tapeFrame >= targetMaxFrame || transport.mode != TransportMode::Running);
      if (reachedEnd) {
        tailPhaseEntered = true;
        tailStartWrittenFrame = writtenFrames + avail;
        fmSynthSetExportTailPhase(true);
      }
    }

    uint32_t minBatch = tailPhaseEntered ? 512u : 1024u;
    if (avail >= minBatch) {
      uint32_t n = min(avail, (uint32_t)CHUNK_FRAMES);
      for (uint32_t i = 0; i < n; i++) {
        chunk[i] = inputRing[(exportReadNow + i) % INPUT_FRAMES];
      }
      exportReadNow += n;

      const bool anyTailFx = masterFxBypassed
                                 ? (anyAudioTrackDelayOrReverbActive() || fmSynthHasActiveOutput())
                                 : storageAnyTailFxActive();
      const uint32_t reqSilent = anyTailFx ? 16384u : 2048u;
      uint32_t framesToKeep = n;
      bool doneNow = false;

      if (tailPhaseEntered) {
        for (uint32_t i = 0; i < n; i++) {
          uint32_t frameIdx = writtenFrames + i;
          if (frameIdx >= tailStartWrittenFrame) {
            uint32_t packed = chunk[i];
            int16_t sL = (int16_t)(packed & 0xFFFF);
            int16_t sR = (int16_t)(packed >> 16);
            if (abs((int)sL) <= 4 && abs((int)sR) <= 4) {
              silentRunFrames++;
              if (silentRunFrames >= reqSilent && !fmSynthHasActiveOutput()) {
                framesToKeep = i + 1;
                doneNow = true;
                break;
              }
            } else {
              silentRunFrames = 0;
            }
          }
        }
      }

      if (outFile.write(chunk, framesToKeep * sizeof(uint32_t)) != (size_t)(framesToKeep * sizeof(uint32_t))) {
        writeErr = true;
        break;
      }
      writtenFrames += framesToKeep;

      if (doneNow || writtenFrames >= MAX_REC_FRAMES ||
          (tailPhaseEntered && writtenFrames > tailStartWrittenFrame &&
           (writtenFrames - tailStartWrittenFrame) >= 15u * SAMPLE_RATE_HZ)) {
        break;
      }
    }
  }

  fmSynthSetExportTailPhase(false);
  storageStopTransport();
  noInterrupts();
  masterExportActive = false;
  interrupts();
  fmSynthAllNotesOff();
  resetMasterFxState();
  resetInstFxState();
  resetAllAudioTrackFxState();
  resetAudioInputFxState();
  resetPostFxLimiter();

  if (cancelled || writeErr || dropoutErr) {
    outFile.close();
    if (SD.sdfs.exists(wavPath)) {
      SD.sdfs.remove(wavPath);
    }
  } else {
    outFile.truncate();
    writeWavHeader(outFile, writtenFrames, 0);
    outFile.sync();
    outFile.close();
  }

  if (cancelled) return MasterExportResult::Cancelled;
  if (dropoutErr) return MasterExportResult::Dropout;
  if (writeErr) return MasterExportResult::Error;
  return MasterExportResult::Ok;
}

FLASHMEM MasterExportResult storageExportMasterAudioWav(int32_t exportSpeedFp) {
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  uint32_t maxDataFrame = storageSongMaxAudibleFrame();
  if (maxDataFrame == 0) {
    return MasterExportResult::Empty;
  }

  const char *songName = (activeSongName[0] != '\0') ? activeSongName : "SONG_001";
  char dirPath[64], wavPath[96];
  songDirByName(songName, dirPath, sizeof(dirPath));
  if (!SD.sdfs.exists(ROOT_DIR)) SD.sdfs.mkdir(ROOT_DIR);
  if (!SD.sdfs.exists(SONGS_DIR)) SD.sdfs.mkdir(SONGS_DIR);
  if (!SD.sdfs.exists(dirPath)) SD.sdfs.mkdir(dirPath);
  snprintf(wavPath, sizeof(wavPath), "%s/%s.wav", dirPath, songName);

  // Save pre-export transport & arm state
  const uint32_t prevTapeFrame = transport.tapeFrame;
  const int32_t prevTargetSpeedFp = transport.targetSpeedFp;
  const int8_t prevSpeedQuarter = transport.speedQuarter;
  const bool prevLoop = transport.loopEnabled;
  const bool prevPunch = transport.punchEnabled;
  ArmMode prevAudioArm[NUM_AUDIO_TRACKS];
  ArmMode prevMidiArm[NUM_MIDI_TRACKS];
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    prevAudioArm[t] = tracks[t].armMode;
    tracks[t].armMode = ArmMode::Off;
  }
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    prevMidiArm[t] = midiTracks[t].armMode;
    midiTracks[t].armMode = ArmMode::Off;
  }

  midiInSuspend(true);
  midiInResetClockState();

  MasterExportResult res = runRealtimeWavBounce(wavPath, "EXPORTING MASTER AUDIO",
                                                maxDataFrame, exportSpeedFp, false);

  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    tracks[t].armMode = prevAudioArm[t];
  }
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    midiTracks[t].armMode = prevMidiArm[t];
  }
  transport.loopEnabled = prevLoop;
  transport.punchEnabled = prevPunch;
  transport.targetSpeedFp = prevTargetSpeedFp;
  transport.curSpeedFp = prevTargetSpeedFp;
  transport.speedQuarter = prevSpeedQuarter;
  storageSeekTape(prevTapeFrame);
  updateMetronomeState();
  midiInResetClockState();
  midiInSuspend(false);
  syncSdCard();

  noteUserActivity();
  inputSwallowModalKeys();
  inputClearRepeat();
  board.tft().fillRect(SX(32), SY(80), SX(256), SY(48), BG);
  invalidateAllPagesCache();
  uiForceRedraw();
  return res;
}

FLASHMEM MasterExportResult storageExportSongStemsWav(int32_t exportSpeedFp) {
  lastExportStemCount = 0;
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }

  struct StemJob {
    bool isMidi;
    uint8_t trackIdx;
    uint32_t maxFrame;
  };
  StemJob jobs[NUM_AUDIO_TRACKS + NUM_MIDI_TRACKS];
  int numJobs = 0;

  const bool origAnySolo = anyTrackSolo();
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    bool audible = (tracks[t].state == TrackState::Playing) && (!origAnySolo || tracks[t].solo);
    if (audible && tracks[t].recordedFrames > 0) {
      jobs[numJobs++] = {false, (uint8_t)t, min(tracks[t].recordedFrames, (uint32_t)MAX_REC_FRAMES)};
    }
  }
  for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
    bool audible = !midiTracks[m].muted && (!origAnySolo || midiTracks[m].solo);
    if (!audible) continue;
    uint8_t outCh = midiTracks[m].outChannel;
    if (outCh < 17u || outCh >= (uint8_t)(17 + NUM_INSTRUMENTS)) continue;
    if (fmSynthIsSlotEmpty((int)outCh - 17)) continue;
    uint32_t cnt = 0;
    const MidiEvent *evs = midiSeqEvents(m, cnt);
    if (cnt > 0 && evs) {
      uint32_t endF = min((uint32_t)MAX_REC_FRAMES, max(1u, midiTicksToFrames(evs[cnt - 1].tick, bpm)));
      jobs[numJobs++] = {true, (uint8_t)m, endF};
    }
  }
  if (numJobs == 0) {
    return MasterExportResult::Empty;
  }

  const char *songName = (activeSongName[0] != '\0') ? activeSongName : "SONG_001";
  char dirPath[64], stemsDir[80];
  songDirByName(songName, dirPath, sizeof(dirPath));
  if (!SD.sdfs.exists(ROOT_DIR)) SD.sdfs.mkdir(ROOT_DIR);
  if (!SD.sdfs.exists(SONGS_DIR)) SD.sdfs.mkdir(SONGS_DIR);
  if (!SD.sdfs.exists(dirPath)) SD.sdfs.mkdir(dirPath);
  snprintf(stemsDir, sizeof(stemsDir), "%s/STEMS", dirPath);
  if (!SD.sdfs.exists(stemsDir) && !SD.sdfs.mkdir(stemsDir)) {
    return MasterExportResult::Error;
  }

  // Snapshot full song mixer, transport, arm, and Master Bus FX/EQ state
  const uint32_t prevTapeFrame = transport.tapeFrame;
  const int32_t prevTargetSpeedFp = transport.targetSpeedFp;
  const int8_t prevSpeedQuarter = transport.speedQuarter;
  const bool prevLoop = transport.loopEnabled;
  const bool prevPunch = transport.punchEnabled;
  TrackState prevAudioState[NUM_AUDIO_TRACKS];
  bool prevAudioSolo[NUM_AUDIO_TRACKS];
  ArmMode prevAudioArm[NUM_AUDIO_TRACKS];
  bool prevMidiMuted[NUM_MIDI_TRACKS];
  bool prevMidiSolo[NUM_MIDI_TRACKS];
  ArmMode prevMidiArm[NUM_MIDI_TRACKS];
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    prevAudioState[t] = tracks[t].state;
    prevAudioSolo[t]  = tracks[t].solo;
    prevAudioArm[t]   = tracks[t].armMode;
    tracks[t].armMode = ArmMode::Off;
  }
  for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
    prevMidiMuted[m] = midiTracks[m].muted;
    prevMidiSolo[m]  = midiTracks[m].solo;
    prevMidiArm[m]   = midiTracks[m].armMode;
    midiTracks[m].armMode = ArmMode::Off;
  }
  const SongSettings &ps = songSettings();
  const MasterEqParams origEq = masterEqParams();

  midiInSuspend(true);
  midiInResetClockState();

  // Bypass Master Bus FX/Comp/EQ so each stem renders wet with its own Track/Instrument FX only
  setMasterChorus(0);
  setMasterDelay(0);
  setMasterDelayFeedback(0);
  setMasterReverb(0);
  setMasterTape(0);
  setMasterComp(0);
  setMasterEqParams(MasterEqParams{}, true);

  MasterExportResult finalRes = MasterExportResult::Ok;
  for (int k = 0; k < numJobs; k++) {
    const StemJob &job = jobs[k];
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      tracks[t].solo = false;
      tracks[t].state = (tracks[t].recordedFrames > 0) ? TrackState::Muted : TrackState::Empty;
    }
    for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
      midiTracks[m].solo = false;
      midiTracks[m].muted = true;
    }
    if (!job.isMidi) {
      tracks[job.trackIdx].state = TrackState::Playing;
    } else {
      midiTracks[job.trackIdx].muted = false;
    }

    char wavPath[128], title[32];
    snprintf(wavPath, sizeof(wavPath), "%s/%s - %c%u.wav",
             stemsDir, songName, job.isMidi ? 'M' : 'A', (unsigned)(job.trackIdx + 1u));
    snprintf(title, sizeof(title), "STEM %d/%d: %c%u",
             k + 1, numJobs, job.isMidi ? 'M' : 'A', (unsigned)(job.trackIdx + 1u));

    MasterExportResult r = runRealtimeWavBounce(wavPath, title, job.maxFrame, exportSpeedFp, true);
    if (r != MasterExportResult::Ok) {
      finalRes = r;
      break;
    }
    lastExportStemCount++;
  }

  // Restore mixer, solo/mute, arm, Master FX/EQ, and transport state
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    tracks[t].state   = prevAudioState[t];
    tracks[t].solo    = prevAudioSolo[t];
    tracks[t].armMode = prevAudioArm[t];
  }
  for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
    midiTracks[m].muted   = prevMidiMuted[m];
    midiTracks[m].solo    = prevMidiSolo[m];
    midiTracks[m].armMode = prevMidiArm[m];
  }
  setMasterChorus(ps.masterChorus);
  setMasterDelay(ps.masterDelay);
  setMasterDelayFeedback(ps.masterDelayFeedback);
  setMasterReverb(ps.masterReverb);
  setMasterTape(ps.masterTape);
  setMasterComp(ps.masterComp);
  setMasterEqParams(origEq, true);
  resetMasterFxState();
  resetInstFxState();
  resetAllAudioTrackFxState();
  resetAudioInputFxState();
  resetPostFxLimiter();

  transport.loopEnabled = prevLoop;
  transport.punchEnabled = prevPunch;
  transport.targetSpeedFp = prevTargetSpeedFp;
  transport.curSpeedFp = prevTargetSpeedFp;
  transport.speedQuarter = prevSpeedQuarter;
  storageSeekTape(prevTapeFrame);
  updateMetronomeState();
  midiInResetClockState();
  midiInSuspend(false);
  syncSdCard();

  noteUserActivity();
  inputSwallowModalKeys();
  inputClearRepeat();
  board.tft().fillRect(SX(32), SY(80), SX(256), SY(48), BG);
  invalidateAllPagesCache();
  uiForceRedraw();
  return finalRes;
}

// ============================================================================
// Direct "Bounce Loop to Sampler Key" & 4/8/16 Auto-Chopper (P4.3)
// ============================================================================
FLASHMEM static MasterExportResult runRealtimeRegionWavBounce(
    const char *wavPath, const char *overlayTitle,
    uint32_t startFrame, uint32_t endFrame) {
  if (!wavPath || !wavPath[0] || endFrame <= startFrame) {
    return MasterExportResult::Empty;
  }
  const uint32_t regionFrames = min(endFrame - startFrame, (uint32_t)MAX_REC_FRAMES);
  FsFile outFile = SD.sdfs.open(wavPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!outFile.isOpen() || !writeWavHeader(outFile, 0, 0)) {
    if (outFile.isOpen()) outFile.close();
    return MasterExportResult::Error;
  }

  drawMasterExportOverlay(overlayTitle);

  fmSynthSetExportTailPhase(false);
  fmSynthAllNotesOff();
  resetMasterFxState();
  resetInstFxState();
  resetAllAudioTrackFxState();
  resetAudioInputFxState();
  resetPostFxLimiter();

  transport.targetSpeedFp = SPEED_FP_ONE;
  transport.curSpeedFp = SPEED_FP_ONE;
  transport.speedQuarter = DEFAULT_SPEED_QUARTER;
  transport.loopEnabled = false;
  transport.punchEnabled = false;
  metronomeOn = false;
  storageSeekTape(startFrame);

  {
    const bool anySoloSnap = anyTrackSolo();
    noInterrupts();
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      Track &tr = tracks[t];
      bool audible = (tr.state == TrackState::Playing) && (!anySoloSnap || tr.solo);
      if (audible) {
        tr.curMix[0] = tr.mixLL;
        tr.curMix[1] = tr.mixLR;
        tr.curMix[2] = tr.mixRL;
        tr.curMix[3] = tr.mixRR;
      } else {
        tr.curMix[0] = tr.curMix[1] = tr.curMix[2] = tr.curMix[3] = 0.0f;
      }
    }
    metronomeOn = false;
    masterExportActive = true;
    interrupts();
  }

  storageStartTransport(false, false, false);
  noInterrupts();
  metronomeOn = false;
  uint32_t startNow = transport.now;
  interrupts();
  midiSeqFastService();
  uint32_t exportReadNow = startNow + LookaheadMonitorLimiter::LOOKAHEAD;

  uint8_t prevKeys = board.keys();
  uint32_t writtenFrames = 0;
  bool cancelled = false;
  bool writeErr = false;
  bool dropoutErr = false;

  while (writtenFrames < regionFrames) {
    if (usbDriveTick) usbDriveTick();
    uint8_t curKeys = board.keys();
    if ((curKeys & ~prevKeys) != 0) {
      cancelled = true;
      break;
    }
    prevKeys = curKeys;

    keepStreaming();
    midiSeqService(bpm, -1, false);

    uint32_t curNow = transport.now;
    int32_t availSigned = (int32_t)(curNow - exportReadNow);
    if (availSigned > (int32_t)INPUT_FRAMES) {
      dropoutErr = true;
      break;
    }
    uint32_t avail = (availSigned > 0) ? (uint32_t)availSigned : 0u;
    uint32_t rem = regionFrames - writtenFrames;
    if (avail >= 512u || avail >= rem) {
      uint32_t n = min(avail, min((uint32_t)CHUNK_FRAMES, rem));
      for (uint32_t i = 0; i < n; i++) {
        chunk[i] = inputRing[(exportReadNow + i) % INPUT_FRAMES];
      }
      exportReadNow += n;
      size_t wrBytes = (size_t)n * sizeof(uint32_t);
      if (outFile.write(chunk, wrBytes) != wrBytes) {
        writeErr = true;
        break;
      }
      writtenFrames += n;
    }
  }

  fmSynthSetExportTailPhase(false);
  storageStopTransport();
  noInterrupts();
  masterExportActive = false;
  interrupts();
  fmSynthAllNotesOff();
  resetMasterFxState();
  resetInstFxState();
  resetAllAudioTrackFxState();
  resetAudioInputFxState();
  resetPostFxLimiter();

  if (cancelled || writeErr || dropoutErr) {
    outFile.close();
    if (SD.sdfs.exists(wavPath)) SD.sdfs.remove(wavPath);
  } else {
    outFile.truncate();
    writeWavHeader(outFile, writtenFrames, 0);
    outFile.sync();
    outFile.close();
  }

  if (cancelled) return MasterExportResult::Cancelled;
  if (dropoutErr) return MasterExportResult::Dropout;
  if (writeErr) return MasterExportResult::Error;
  return MasterExportResult::Ok;
}

FLASHMEM static bool copyDryAudioRegionToBounceWav(int srcTrack, uint32_t startFrame,
                                                   uint32_t endFrame, const char *wavPath) {
  Track &tr = tracks[srcTrack];
  if (tr.recordedFrames == 0) return false;
  ensureTrackWavOpen(srcTrack);
  if (!tr.file.isOpen()) return false;

  FsFile outFile = SD.sdfs.open(wavPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!outFile.isOpen() || !writeWavHeader(outFile, 0, 0)) {
    if (outFile.isOpen()) outFile.close();
    return false;
  }

  const uint32_t bpf = audioTrackBytesPerFrame(srcTrack);
  const bool isMono = isAudioTrackMono(srcTrack);
  const uint32_t regionFrames = endFrame - startFrame;
  uint32_t cur = startFrame;
  bool ok = true;
  while (cur < endFrame) {
    uint32_t n = min((uint32_t)CHUNK_FRAMES, endFrame - cur);
    if (cur < tr.recordedFrames) {
      uint32_t availFile = min(n, tr.recordedFrames - cur);
      uint64_t bytePos = trackWavByteOffset(srcTrack, cur);
      uint32_t got = 0u;
      if (tr.file.seekSet(bytePos)) {
        int rd = tr.file.read(chunk, (size_t)availFile * bpf);
        got = (rd > 0) ? ((uint32_t)rd / bpf) : 0u;
      }
      if (got < n) {
        memset(reinterpret_cast<uint8_t *>(chunk) + (size_t)got * bpf, 0, (size_t)(n - got) * bpf);
      }
      if (isMono) {
        const int16_t *mono = reinterpret_cast<const int16_t *>(chunk);
        for (int i = (int)n - 1; i >= 0; i--) {
          uint16_t s = (uint16_t)mono[i];
          chunk[i] = (uint32_t)s | ((uint32_t)s << 16);
        }
      }
    } else {
      memset(chunk, 0, (size_t)n * sizeof(uint32_t));
    }
    size_t wrBytes = (size_t)n * sizeof(uint32_t);
    if (outFile.write(chunk, wrBytes) != wrBytes) {
      ok = false;
      break;
    }
    cur += n;
  }

  if (ok) {
    outFile.truncate();
    ok = writeWavHeader(outFile, regionFrames, 0);
    outFile.sync();
  }
  outFile.close();
  if (!ok && SD.sdfs.exists(wavPath)) SD.sdfs.remove(wavPath);
  return ok;
}

FLASHMEM static bool sliceBounceWavToSampler(const char *tempPath, const char *samplesDir,
                                             const char *prefix, uint32_t regionFrames,
                                             int destInstIdx, int sliceCount, int startKeyIdx) {
  FsFile src = SD.sdfs.open(tempPath, O_RDONLY);
  if (!src.isOpen()) return false;

  // Pick next free bounce index B01..B99 so repeated bounces never overwrite earlier slices
  int bIdx = 1;
  char testPath[SAMPLER_PATH_MAX];
  for (; bIdx <= 99; bIdx++) {
    if (sliceCount == 1) {
      snprintf(testPath, sizeof(testPath), "%s/%s_B%02d.wav", samplesDir, prefix, bIdx);
    } else {
      snprintf(testPath, sizeof(testPath), "%s/%s_B%02d_S01.wav", samplesDir, prefix, bIdx);
    }
    if (!SD.sdfs.exists(testPath)) break;
  }
  if (bIdx > 99) bIdx = 99;

  uint32_t bounds[17];
  bounds[0] = 0u;
  bounds[sliceCount] = regionFrames;
  for (int s = 1; s < sliceCount; s++) {
    uint32_t nom = (uint32_t)(((uint64_t)regionFrames * (uint64_t)s) / (uint64_t)sliceCount);
    uint32_t lo = (nom > 64u) ? (nom - 64u) : 0u;
    uint32_t hi = min(regionFrames - 1u, nom + 64u);
    uint32_t minBound = bounds[s - 1] + 64u;
    uint32_t maxBound = (regionFrames > 64u) ? (regionFrames - 64u) : (regionFrames - 1u);
    if (lo < minBound) lo = minBound;
    if (hi > maxBound) hi = maxBound;
    if (hi > lo) {
      uint32_t cnt = min(129u, hi - lo + 1u);
      uint64_t seekPos = (uint64_t)WAV_DATA_OFFSET + (uint64_t)lo * sizeof(uint32_t);
      int rd = src.seekSet(seekPos) ? src.read(chunk, (size_t)cnt * sizeof(uint32_t)) : 0;
      uint32_t got = (rd > 0) ? ((uint32_t)rd / sizeof(uint32_t)) : 0u;
      if (got > 1u) {
        uint32_t bestIdx = min(got - 1u, nom - lo);
        int32_t bestScore = 0x7FFFFFFF;
        int16_t prevL = (int16_t)(chunk[0] & 0xFFFFu);
        int16_t prevR = (int16_t)(chunk[0] >> 16);
        for (uint32_t k = 0; k < got; k++) {
          int16_t sL = (int16_t)(chunk[k] & 0xFFFFu);
          int16_t sR = (int16_t)(chunk[k] >> 16);
          int32_t energy = abs((int32_t)sL) + abs((int32_t)sR);
          bool zc = (k > 0u) && (((prevL < 0) != (sL < 0)) || ((prevR < 0) != (sR < 0)));
          int32_t score = zc ? (energy >> 1) : energy;
          if (score < bestScore) {
            bestScore = score;
            bestIdx = k;
          }
          prevL = sL;
          prevR = sR;
        }
        bounds[s] = lo + bestIdx;
      } else {
        bounds[s] = nom;
      }
    } else {
      bounds[s] = nom;
    }
  }

  samplerStopAllStreams();
  bool allOk = true;
  for (int s = 0; s < sliceCount; s++) {
    uint32_t sStart = bounds[s];
    uint32_t sEnd = bounds[s + 1];
    uint32_t sLen = (sEnd > sStart) ? (sEnd - sStart) : 1u;

    char slicePath[SAMPLER_PATH_MAX];
    if (sliceCount == 1) {
      snprintf(slicePath, sizeof(slicePath), "%s/%s_B%02d.wav", samplesDir, prefix, bIdx);
    } else {
      snprintf(slicePath, sizeof(slicePath), "%s/%s_B%02d_S%02d.wav", samplesDir, prefix, bIdx, s + 1);
    }

    FsFile dst = SD.sdfs.open(slicePath, O_RDWR | O_CREAT | O_TRUNC);
    if (!dst.isOpen() || !writeWavHeader(dst, 0, 0)) {
      if (dst.isOpen()) dst.close();
      allOk = false;
      break;
    }

    uint32_t pos = 0u;
    bool ok = true;
    while (pos < sLen) {
      uint32_t n = min((uint32_t)CHUNK_FRAMES, sLen - pos);
      uint64_t rPos = (uint64_t)WAV_DATA_OFFSET + (uint64_t)(sStart + pos) * sizeof(uint32_t);
      int rd = src.seekSet(rPos) ? src.read(chunk, (size_t)n * sizeof(uint32_t)) : 0;
      uint32_t got = (rd > 0) ? ((uint32_t)rd / sizeof(uint32_t)) : 0u;
      if (got < n) memset(chunk + got, 0, (size_t)(n - got) * sizeof(uint32_t));

      // Apply 32-sample (0.73 ms) linear edge micro-fades to eliminate slice start/end clicks
      constexpr uint32_t EDGE_FADE = 32u;
      for (uint32_t i = 0; i < n; i++) {
        uint32_t gIdx = pos + i;
        uint32_t distStart = gIdx;
        uint32_t distEnd = (sLen - 1u) - gIdx;
        if (distStart < EDGE_FADE || distEnd < EDGE_FADE) {
          uint32_t g = min(distStart, distEnd);
          uint32_t pk = chunk[i];
          int16_t sL = (int16_t)(((int32_t)(int16_t)(pk & 0xFFFFu) * (int32_t)g) >> 5);
          int16_t sR = (int16_t)(((int32_t)(int16_t)(pk >> 16) * (int32_t)g) >> 5);
          chunk[i] = (uint32_t)(uint16_t)sL | ((uint32_t)(uint16_t)sR << 16);
        }
      }

      size_t wrBytes = (size_t)n * sizeof(uint32_t);
      if (dst.write(chunk, wrBytes) != wrBytes) {
        ok = false;
        break;
      }
      pos += n;
    }

    if (ok) {
      dst.truncate();
      ok = writeWavHeader(dst, sLen, 0);
      dst.sync();
    }
    dst.close();
    if (!ok) {
      if (SD.sdfs.exists(slicePath)) SD.sdfs.remove(slicePath);
      allOk = false;
      break;
    }
    samplerAssignSample(destInstIdx, startKeyIdx + s, slicePath);
  }

  src.close();
  return allOk;
}

FLASHMEM MasterExportResult storageBounceRegionToSampler(
    bool srcIsMidi, int srcTrack, uint32_t startFrame, uint32_t endFrame,
    int destInstIdx, int sliceCount, int startKeyIdx, SamplerBounceSrc srcMode) {
  if (transport.mode != TransportMode::Stopped) {
    storageStopTransport();
  }
  if (srcTrack < 0 || srcTrack >= NUM_AUDIO_TRACKS ||
      destInstIdx < 0 || destInstIdx >= NUM_INSTRUMENTS ||
      endFrame <= startFrame) {
    return MasterExportResult::Empty;
  }
  endFrame = min(endFrame, (uint32_t)MAX_REC_FRAMES);
  if (endFrame <= startFrame) return MasterExportResult::Empty;
  if (sliceCount != 1 && sliceCount != 4 && sliceCount != 8 && sliceCount != 16) {
    sliceCount = 1;
  }
  startKeyIdx = constrain(startKeyIdx, 0, SAMPLER_NUM_KEYS - sliceCount);
  if (srcIsMidi && srcMode == SamplerBounceSrc::TrackDry) {
    srcMode = SamplerBounceSrc::TrackWet;
  }
  const uint32_t regionFrames = endFrame - startFrame;

  const char *songName = (activeSongName[0] != '\0') ? activeSongName : "SONG_001";
  char dirPath[64], samplesDir[80], tempPath[96];
  songDirByName(songName, dirPath, sizeof(dirPath));
  ensureSongsRootDir();
  if (!SD.sdfs.exists(dirPath)) SD.sdfs.mkdir(dirPath);
  snprintf(samplesDir, sizeof(samplesDir), "%s/SAMPLES", dirPath);
  if (!SD.sdfs.exists(samplesDir) && !SD.sdfs.mkdir(samplesDir)) {
    return MasterExportResult::Error;
  }
  snprintf(tempPath, sizeof(tempPath), "%s/_BNC.TMP", samplesDir);

  MasterExportResult bounceRes = MasterExportResult::Ok;
  bool usedRealtime = false;

  if (!srcIsMidi && srcMode == SamplerBounceSrc::TrackDry) {
    if (tracks[srcTrack].recordedFrames == 0) {
      return MasterExportResult::Empty;
    }
    drawMasterExportOverlay("BOUNCING TO SAMPLER");
    if (!copyDryAudioRegionToBounceWav(srcTrack, startFrame, endFrame, tempPath)) {
      bounceRes = MasterExportResult::Error;
    }
  } else {
    usedRealtime = true;
    const uint32_t prevTapeFrame = transport.tapeFrame;
    const int32_t prevTargetSpeedFp = transport.targetSpeedFp;
    const int8_t prevSpeedQuarter = transport.speedQuarter;
    const bool prevLoop = transport.loopEnabled;
    const bool prevPunch = transport.punchEnabled;
    TrackState prevAudioState[NUM_AUDIO_TRACKS];
    bool prevAudioSolo[NUM_AUDIO_TRACKS];
    ArmMode prevAudioArm[NUM_AUDIO_TRACKS];
    bool prevMidiMuted[NUM_MIDI_TRACKS];
    bool prevMidiSolo[NUM_MIDI_TRACKS];
    ArmMode prevMidiArm[NUM_MIDI_TRACKS];
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      prevAudioState[t] = tracks[t].state;
      prevAudioSolo[t]  = tracks[t].solo;
      prevAudioArm[t]   = tracks[t].armMode;
      tracks[t].armMode = ArmMode::Off;
    }
    for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
      prevMidiMuted[m] = midiTracks[m].muted;
      prevMidiSolo[m]  = midiTracks[m].solo;
      prevMidiArm[m]   = midiTracks[m].armMode;
      midiTracks[m].armMode = ArmMode::Off;
    }
    const SongSettings &ps = songSettings();
    const MasterEqParams origEq = masterEqParams();

    midiInSuspend(true);
    midiInResetClockState();

    if (srcMode == SamplerBounceSrc::TrackWet) {
      for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
        tracks[t].solo = false;
        tracks[t].state = (tracks[t].recordedFrames > 0) ? TrackState::Muted : TrackState::Empty;
      }
      for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
        midiTracks[m].solo = false;
        midiTracks[m].muted = true;
      }
      if (!srcIsMidi) {
        if (tracks[srcTrack].recordedFrames == 0) {
          bounceRes = MasterExportResult::Empty;
        } else {
          tracks[srcTrack].state = TrackState::Playing;
        }
      } else {
        midiTracks[srcTrack].muted = false;
      }
      setMasterChorus(0);
      setMasterDelay(0);
      setMasterDelayFeedback(0);
      setMasterReverb(0);
      setMasterTape(0);
      setMasterComp(0);
      setMasterEqParams(MasterEqParams{}, true);
    }

    if (bounceRes == MasterExportResult::Ok) {
      bounceRes = runRealtimeRegionWavBounce(tempPath, "BOUNCING TO SAMPLER", startFrame, endFrame);
    }

    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      tracks[t].state   = prevAudioState[t];
      tracks[t].solo    = prevAudioSolo[t];
      tracks[t].armMode = prevAudioArm[t];
    }
    for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
      midiTracks[m].muted   = prevMidiMuted[m];
      midiTracks[m].solo    = prevMidiSolo[m];
      midiTracks[m].armMode = prevMidiArm[m];
    }
    if (srcMode == SamplerBounceSrc::TrackWet) {
      setMasterChorus(ps.masterChorus);
      setMasterDelay(ps.masterDelay);
      setMasterDelayFeedback(ps.masterDelayFeedback);
      setMasterReverb(ps.masterReverb);
      setMasterTape(ps.masterTape);
      setMasterComp(ps.masterComp);
      setMasterEqParams(origEq, true);
    }
    resetMasterFxState();
    resetInstFxState();
    resetAllAudioTrackFxState();
    resetAudioInputFxState();
    resetPostFxLimiter();

    transport.loopEnabled = prevLoop;
    transport.punchEnabled = prevPunch;
    transport.targetSpeedFp = prevTargetSpeedFp;
    transport.curSpeedFp = prevTargetSpeedFp;
    transport.speedQuarter = prevSpeedQuarter;
    storageSeekTape(prevTapeFrame);
    updateMetronomeState();
    midiInResetClockState();
    midiInSuspend(false);
  }

  if (bounceRes == MasterExportResult::Ok) {
    if (fmSynthIsSlotEmpty(destInstIdx) ||
        (InstType)fmSynthPatch(destInstIdx).type != InstType::Sampler) {
      fmSynthCreateInSlot(destInstIdx, InstType::Sampler);
    }
    char prefix[8];
    if (srcMode == SamplerBounceSrc::FullMix) {
      snprintf(prefix, sizeof(prefix), "MIX");
    } else {
      snprintf(prefix, sizeof(prefix), "%c%d", srcIsMidi ? 'M' : 'A', srcTrack + 1);
    }
    if (!sliceBounceWavToSampler(tempPath, samplesDir, prefix, regionFrames,
                                 destInstIdx, sliceCount, startKeyIdx)) {
      bounceRes = MasterExportResult::Error;
    } else {
      samplerRefreshDirRandomVariants(samplesDir);
      markSongDirty();
    }
  }

  if (SD.sdfs.exists(tempPath)) {
    SD.sdfs.remove(tempPath);
  }
  syncSdCard();
  (void)usedRealtime;

  noteUserActivity();
  inputSwallowModalKeys();
  inputClearRepeat();
  board.tft().fillRect(SX(32), SY(80), SX(256), SY(48), BG);
  invalidateAllPagesCache();
  uiForceRedraw();
  return bounceRes;
}

static bool lastSessionWasSaved = true;

FLASHMEM void flushHeaders() {
  // Manual save only: stop transport and close open files cleanly without overwriting SONG.DAT / MIDI.DAT
  wavPreviewStop();
  closeSf2Browser();
  instPreviewCancelAndRestore();
  instPreviewRemoveTempFile();
  endPresetEditSession();
  presetEditRemoveTempFile();
  storageCancelSamplerKeyRecord();
  storageDiscardPendingSamplerKeyRecord();
  storageStopTransport();
  storageClearTapeUndoState();
  trackEditReset(false);
  samplerStopAllStreams();
  samplerRemoveClipboardFile();
  sf2StopAllStreams();
  sf2RemoveClipboardFile();
  lastSessionWasSaved = songSaved;
  discardUnsavedSessionChanges(nullptr);
  saveSystemSettings();
  syncSdCard();
}

FLASHMEM bool storageBegin(void (*progress)(const char *)) {
  engineInitRings();
  if (progress) progress("Mounting SD card...");
  if (!SD.sdfs.begin(SdioConfig(DMA_SDIO)) || !cardResponds()) {
    return false;
  }
  ensureSongsRootDir();
  if (!SD.sdfs.exists(INST_PRESETS_DIR)) {
    SD.sdfs.mkdir(INST_PRESETS_DIR);
  }
  if (!SD.sdfs.exists(SOUNDFONTS_DIR)) {
    SD.sdfs.mkdir(SOUNDFONTS_DIR);
  }
  if (!SD.sdfs.exists(SAMPLES_DIR)) {
    SD.sdfs.mkdir(SAMPLES_DIR);
  }
  if (!SD.sdfs.exists(PRESET_SAMPLES_DIR)) {
    SD.sdfs.mkdir(PRESET_SAMPLES_DIR);
  }
  midiSeqInit();
  midiMapInit();
  fmSynthInit();
  samplerRemovePresetSampleDir("/Capstan/SAMPLES/PRESETS/_STAGE");
  storageRemoveClipboardFiles();
  instPreviewRemoveTempFile();
  presetEditRemoveTempFile();
  songSaved = true; // allow boot scan to clean up any orphaned unsaved folders
  loadSystemSettingsFromDisk();
  scanSongFolders();
  scanPlaylistFiles();

  if (progress) progress("Loading song...");
  if (lastSessionWasSaved && activeSongName[0] != '\0' && findSongIndex(activeSongName) >= 0) {
    loadSongByName(activeSongName);
  } else if (lastSessionWasSaved && lastActiveSongName[0] != '\0' && findSongIndex(lastActiveSongName) >= 0) {
    loadSongByName(lastActiveSongName);
  } else if (lastSessionWasSaved && numSavedSongs > 0) {
    loadSong(0);
  } else {
    createNewSong();
  }
  return true;
}

}  // namespace looper
