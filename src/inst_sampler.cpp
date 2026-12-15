// inst_sampler.cpp — SD Card WAV Sampler Instrument Engine (4-Octave Keyboard C2..B5)
#include "inst_sampler.h"
#include "sampler_file_pool.h"
#include "midi_seq.h"
#include "storage.h"
#include "paged_dir_scanner.h"
#include "ui.h"
#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

namespace looper {

static constexpr size_t SAMPLES_DIR_PREFIX_LEN = 17; // strlen("/Capstan/SAMPLES/")
static constexpr int NUM_SAMPLER_DIRS = 12;

PROGMEM static const char SAMPLER_PRESS_NAMES[NUM_SAMPLER_PRESS_MODES][8] = {
  "STOP", "ONCE", "REP", "REPTHRU"
};

PROGMEM static const char SAMPLER_KEY_NAMES[SAMPLER_NUM_KEYS][4] = {
  "C2",  "C#2", "D2",  "D#2", "E2",  "F2",  "F#2", "G2",  "G#2", "A2",  "A#2", "B2",
  "C3",  "C#3", "D3",  "D#3", "E3",  "F3",  "F#3", "G3",  "G#3", "A3",  "A#3", "B3",
  "C4",  "C#4", "D4",  "D#4", "E4",  "F4",  "F#4", "G4",  "G#4", "A4",  "A#4", "B4",
  "C5",  "C#5", "D5",  "D#5", "E5",  "F5",  "F#5", "G5",  "G#5", "A5",  "A#5", "B5"
};

PROGMEM static const char SAMPLER_KEY_SHORT[SAMPLER_NUM_KEYS][3] = {
  "C2", "C#", "D2", "D#", "E2", "F2", "F#", "G2", "G#", "A2", "A#", "B2",
  "C3", "C#", "D3", "D#", "E3", "F3", "F#", "G3", "G#", "A3", "A#", "B3",
  "C4", "C#", "D4", "D#", "E4", "F4", "F#", "G4", "G#", "A4", "A#", "B4",
  "C5", "C#", "D5", "D#", "E5", "F5", "F#", "G5", "G#", "A5", "A#", "B5"
};

PROGMEM static const uint8_t SAMPLER_BLACK_KEY[12] = {
  0, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0
};

PROGMEM static const char SAMPLER_6PAD_SHORT_CHARS[SAMPLER_NUM_6PAD_BTNS][2] = {
  "L", "U", "R", "D", "O", "E",
  "L", "U", "R", "D", "O", "E"
};

PROGMEM static const FmPatch SAMPLER_DEFAULT_PATCH = {
  "SMP_01", (uint8_t)InstType::Sampler, 0, (uint8_t)SamplerPressMode::Once,
  { { 0, 100, 100, 0, {0, 0, 0} },
    { 0, 100, 100, 0, {0, 0, 0} } },
  { 127,  0,   0, 127,  0 },  // AMP: wide-open instant attack/sustain, 4ms de-click release
  { 127,  0,   0, 127, 127 }, // FLT: wide-open bypass unless shaped in General View
  {   0,  0,   0,   0,  0 },  // FX: dry by default
  0
};

static_assert(SAMPLER_FILE_MAX == SAMPLER_POOL_KEY_MAX &&
                  SAMPLER_NUM_KEYS == SAMPLER_POOL_NUM_KEYS,
              "SamplerFilePool dimensions must match inst_sampler.h");

// Shared directory pool, deduplicated 128-slot filename pool, and per-key indices
// (0xFF = "/Capstan/SAMPLES", 0..NUM_SAMPLER_DIRS-1 = custom directory path in samplerDirs[])
static char samplerDirs[NUM_SAMPLER_DIRS][SAMPLER_DIR_MAX];
static uint8_t samplerKeyDirIdx[NUM_INSTRUMENTS][SAMPLER_NUM_KEYS];
static SamplerFilePool samplerFiles;

static inline const char *getKeyFileStr(int instIdx, int keyIdx) {
  return samplerFiles.get(instIdx, keyIdx);
}

FLASHMEM __attribute__((noinline)) static bool setKeyFileStr(int instIdx, int keyIdx, const char *name) {
  return samplerFiles.set(instIdx, keyIdx, name);
}
static uint64_t samplerPopulatedMask[NUM_INSTRUMENTS] = {};
static uint64_t samplerFailedMask[NUM_INSTRUMENTS] = {};
static uint64_t samplerRandomMask[NUM_INSTRUMENTS] = {};
static uint64_t samplerMultiRandMask[NUM_INSTRUMENTS] = {};
static int8_t samplerPadKey[NUM_INSTRUMENTS][SAMPLER_NUM_6PAD_BTNS];
static uint8_t samplerChokeNib[NUM_INSTRUMENTS][SAMPLER_NUM_KEYS / 2] = {}; // nibble-packed 0..4 per key (192 B DTCM)

// Pre-indexed per-key "<stem>*.wav" randomize pool (zero trigger-time directory scans or header parses)
static constexpr int SAMPLER_MAX_RAND_GROUPS   = 24;
static constexpr int SAMPLER_MAX_RAND_VARIANTS = 48;
static constexpr int SAMPLER_MAX_KEY_VARIANTS  = 16;

struct SamplerRandGroup {
  uint16_t slotKey;    // instIdx * SAMPLER_NUM_KEYS + keyIdx (0..383), or 0xFFFFu if unused
  uint8_t  startIdx;   // 0..SAMPLER_MAX_RAND_VARIANTS-1
  uint8_t  count;      // 1..SAMPLER_MAX_KEY_VARIANTS
  uint8_t  lastPicked; // 0..count-1 (0xFFu = none yet)
  uint8_t  reserved;
};

struct SamplerRandMeta {
  uint32_t baseStepFp;
  uint16_t dirIndex;
  uint8_t  fmtPacked;     // bits 0..1: ch-1, bits 2..4: bitsPerSample>>3, bit 5: audioFmt==3
  uint8_t  bytesPerFrame;
};

struct SamplerRandSpan {
  uint32_t dataOffset;
  uint32_t totalFrames;
};

static SamplerRandGroup randGroups[SAMPLER_MAX_RAND_GROUPS];
static SamplerRandMeta randMeta[SAMPLER_MAX_RAND_VARIANTS];
DMAMEM static SamplerRandSpan randSpan[SAMPLER_MAX_RAND_VARIANTS];
static uint8_t randVariantUsed = 0;
static uint32_t randPrngState = 0x9E3779B9u;

PROGMEM static const char CLIP_SAMPLER_PATH[] = "/Capstan/_CLIPSMP.TMP";
static int8_t clipboardSamplerSrcSlot = -1; // -1 = none, 0..7 = live slot, -2 = spilled to CLIP_SAMPLER_PATH

// ============================================================================
// Lock-Free SD WAV & SF2 Streaming Pool (8 concurrent streams, 32 KB total ring)
// ============================================================================
static constexpr int NUM_SAMPLER_STREAMS = 8;
static constexpr uint32_t SAMPLER_RING_FRAMES = 1024;
static constexpr uint32_t SAMPLER_RING_MASK = SAMPLER_RING_FRAMES - 1;

static SamplerStream samplerStreams[NUM_SAMPLER_STREAMS];
static uint32_t streamGenCounter = 1;
static volatile int8_t fillingStreamIdx = -1;

// Dry WAV file browser preview state (reuses samplerStreams[] and storageSharedChunkBuf())
static volatile int8_t wavPreviewStreamIdx = -1;
static volatile int16_t wavPreviewDeclickL = 0;
static volatile int16_t wavPreviewDeclickR = 0;
static volatile uint8_t wavPreviewDeclickRem = 0;
static char wavPreviewPath[SAMPLER_PATH_MAX] = "";

SamplerStream *samplerStreamSlot(uint32_t streamIdx) {
  return (streamIdx < (uint32_t)NUM_SAMPLER_STREAMS) ? &samplerStreams[streamIdx] : nullptr;
}

// ============================================================================
// Sample Browser Modal State (32-Entry Sliding Window)
// ============================================================================
static constexpr int MAX_BROWSER_ENTRIES = 32;
static SamplerBrowserEntry *const browserEntries = reinterpret_cast<SamplerBrowserEntry *>(sharedBrowserPool);
static int browserEntryCount = 0;
static int browserWindowStart = 0;
static int browserWindowCount = 0;
static int browserCursor = 0;
static int browserScroll = 0;
static int browserInstIdx = 0;
static int browserKeyIdx = 0;
static bool browserOpen = false;
static char browserDir[SAMPLER_DIR_MAX] = "/Capstan";

// ============================================================================
// Basic Queries & Path Helpers
// ============================================================================
FLASHMEM const char *samplerPressModeName(uint8_t mode) {
  return SAMPLER_PRESS_NAMES[constrain((int)mode, 0, NUM_SAMPLER_PRESS_MODES - 1)];
}

FLASHMEM const char *samplerKeyNoteName(int keyIdx) {
  return SAMPLER_KEY_NAMES[constrain(keyIdx, 0, SAMPLER_NUM_KEYS - 1)];
}

FLASHMEM const char *samplerKeyShortLabel(int keyIdx) {
  return SAMPLER_KEY_SHORT[constrain(keyIdx, 0, SAMPLER_NUM_KEYS - 1)];
}

FLASHMEM bool samplerIsBlackKey(int keyIdx) {
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  return SAMPLER_BLACK_KEY[keyIdx % 12] != 0;
}

FLASHMEM int samplerNoteToKey(uint8_t midiNote) {
  int k = (int)midiNote - (int)SAMPLER_BASE_NOTE;
  if (k >= 0 && k < SAMPLER_NUM_KEYS) return k;
  return -1;
}

FLASHMEM bool samplerHasSample(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  return (samplerPopulatedMask[instIdx] & (1ULL << keyIdx)) != 0;
}

FLASHMEM uint64_t samplerKeyMask(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return 0;
  return samplerPopulatedMask[instIdx];
}

FLASHMEM static void rebuildSamplerSlotMask(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  uint64_t m = 0;
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    if (getKeyFileStr(instIdx, k)[0] != '\0') {
      m |= (1ULL << k);
    }
  }
  samplerPopulatedMask[instIdx] = m;
  samplerFailedMask[instIdx] = 0;
}

FLASHMEM int samplerNoteToKeyForInst(int instIdx, uint8_t midiNote) {
  (void)instIdx;
  return samplerNoteToKey(midiNote);
}

FLASHMEM static bool isDirSlotReferenced(uint8_t dirSlot) {
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    uint64_t m = samplerPopulatedMask[i];
    if (!m) continue;
    for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
      if ((m & (1ULL << k)) && samplerKeyDirIdx[i][k] == dirSlot) {
        return true;
      }
    }
  }
  return false;
}

static constexpr uint8_t SAMPLER_DIR_POOL_FULL = 0xFEu;

FLASHMEM static uint8_t allocOrFindSamplerDir(const char *dirPath) {
  if (!dirPath || !dirPath[0] || strcasecmp(dirPath, SAMPLES_DIR) == 0) {
    return 0xFFu;
  }
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (samplerDirs[d][0] != '\0' && strcasecmp(samplerDirs[d], dirPath) == 0) {
      return (uint8_t)d;
    }
  }
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (samplerDirs[d][0] == '\0') {
      snprintf(samplerDirs[d], SAMPLER_DIR_MAX, "%s", dirPath);
      return (uint8_t)d;
    }
  }
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (!isDirSlotReferenced((uint8_t)d)) {
      snprintf(samplerDirs[d], SAMPLER_DIR_MAX, "%s", dirPath);
      return (uint8_t)d;
    }
  }
  return SAMPLER_DIR_POOL_FULL;
}

FLASHMEM static void resolveKeyDirPath(int instIdx, int keyIdx, char *outDir, size_t outSz) {
  if (!outDir || outSz == 0) return;
  outDir[0] = '\0';
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return;
  const char *fName = getKeyFileStr(instIdx, keyIdx);
  if (fName[0] == '/') {
    const char *slash = strrchr(fName, '/');
    if (!slash || slash == fName) {
      snprintf(outDir, outSz, "/");
    } else {
      size_t dLen = min((size_t)(slash - fName), outSz - 1u);
      memcpy(outDir, fName, dLen);
      outDir[dLen] = '\0';
    }
    return;
  }
  uint8_t dIdx = samplerKeyDirIdx[instIdx][keyIdx];
  const char *dir = (dIdx < NUM_SAMPLER_DIRS && samplerDirs[dIdx][0] != '\0')
                        ? samplerDirs[dIdx]
                        : SAMPLES_DIR;
  snprintf(outDir, outSz, "%s", dir);
}

FLASHMEM static void resolveKeyFullPath(int instIdx, int keyIdx, char *outFull, size_t outSz) {
  if (!outFull || outSz == 0) return;
  if (!samplerHasSample(instIdx, keyIdx)) {
    outFull[0] = '\0';
    return;
  }
  const char *fName = getKeyFileStr(instIdx, keyIdx);
  if (fName[0] == '/') {
    snprintf(outFull, outSz, "%s", fName);
    return;
  }
  uint8_t dIdx = samplerKeyDirIdx[instIdx][keyIdx];
  const char *dir = (dIdx < NUM_SAMPLER_DIRS && samplerDirs[dIdx][0] != '\0')
                        ? samplerDirs[dIdx]
                        : SAMPLES_DIR;
  if (strcmp(dir, "/") == 0) {
    snprintf(outFull, outSz, "/%s", fName);
  } else {
    snprintf(outFull, outSz, "%s/%s", dir, fName);
  }
}

FLASHMEM const char *samplerSampleDisplayName(int instIdx, int keyIdx) {
  if (!samplerHasSample(instIdx, keyIdx)) return "---";
  const char *p = getKeyFileStr(instIdx, keyIdx);
  const char *slash = strrchr(p, '/');
  return slash ? (slash + 1) : p;
}

FLASHMEM bool samplerIsKeyPlaying(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (samplerStreams[s].streamKind == (uint8_t)SharedStreamKind::WavSampler &&
        (samplerStreams[s].active || samplerStreams[s].pendingVoice) &&
        (int)samplerStreams[s].instIdx == instIdx &&
        (int)samplerStreams[s].keyIdx == keyIdx) {
      return true;
    }
  }
  return fmSynthIsNoteActive(instIdx, (uint8_t)(SAMPLER_BASE_NOTE + keyIdx));
}

FLASHMEM uint64_t samplerPlayingKeyMask(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return 0;
  uint64_t mask = 0;
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (samplerStreams[s].streamKind == (uint8_t)SharedStreamKind::WavSampler &&
        (samplerStreams[s].active || samplerStreams[s].pendingVoice) &&
        (int)samplerStreams[s].instIdx == instIdx) {
      uint8_t k = samplerStreams[s].keyIdx;
      if (k < SAMPLER_NUM_KEYS) mask |= (1ULL << k);
    }
  }
  for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
    const FmVoice *v = fmSynthVoiceAt(vIdx);
    if (v && v->active && (int)v->instIdx == instIdx) {
      int k = (int)v->note - (int)SAMPLER_BASE_NOTE;
      if (k >= 0 && k < SAMPLER_NUM_KEYS) mask |= (1ULL << k);
    }
  }
  return mask;
}

FLASHMEM static void invalidateCachedStreamsForKey(int instIdx, int keyIdx) {
  if (instIdx < 0) {
    memset(samplerFailedMask, 0, sizeof(samplerFailedMask));
  } else if (instIdx < NUM_INSTRUMENTS) {
    if (keyIdx < 0) {
      samplerFailedMask[instIdx] = 0;
    } else if (keyIdx < SAMPLER_NUM_KEYS) {
      samplerFailedMask[instIdx] &= ~(1ULL << keyIdx);
    }
  }
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    SamplerStream &st = samplerStreams[s];
    if ((instIdx < 0 || st.cachedInstIdx == instIdx) &&
        (keyIdx < 0 || st.cachedKeyIdx == keyIdx)) {
      noInterrupts();
      st.active = false;
      st.pendingVoice = false;
      st.prewarmed = false;
      st.eofReached = true;
      st.loopLockedInRing = false;
      st.prevOutL = 0;
      st.prevOutR = 0;
      st.declickRem = 0;
      interrupts();
      if (st.file.isOpen()) {
        st.file.close();
      }
      st.cachedInstIdx = -1;
      st.cachedKeyIdx = -1;
      st.cachedVarIdx = 0xFFu;
      if (instIdx < 0) {
        st.cachedSf2Tag = 0;
        st.streamKind = 0;
      }
      st.totalFrames = 0;
    }
  }
}

FLASHMEM void samplerInvalidateSf2Tag(uint16_t sf2FileTag) {
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    SamplerStream &st = samplerStreams[s];
    if (st.streamKind == (uint8_t)SharedStreamKind::WavPreview) continue;
    if (st.streamKind == (uint8_t)SharedStreamKind::WavSampler && st.cachedSf2Tag == 0) continue;
    if (sf2FileTag != 0 && st.cachedSf2Tag != sf2FileTag) continue;
    noInterrupts();
    st.active = false;
    st.pendingVoice = false;
    st.prewarmed = false;
    st.eofReached = true;
    st.loopLockedInRing = false;
    st.prevOutL = 0;
    st.prevOutR = 0;
    st.declickRem = 0;
    interrupts();
    if (st.file.isOpen()) {
      st.file.close();
    }
    st.cachedSf2Tag = 0;
    st.cachedInstIdx = -1;
    st.cachedKeyIdx = -1;
    st.cachedVarIdx = 0xFFu;
    st.streamKind = 0;
    st.totalFrames = 0;
  }
}

// ============================================================================
// WAV Header Parser & Chunk Reader (RAM1 Stack Staged for DMA_SDIO Safety)
// ============================================================================
static inline uint16_t rdLe16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rdLe32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct ParsedWavHeader {
  uint32_t dataOffset;
  uint32_t totalFrames;
  uint32_t sampleRate;
  uint32_t baseStepFp;
  uint8_t  channels;
  uint8_t  bitsPerSample;
  uint8_t  audioFormat;
  uint8_t  bytesPerFrame;
};

FLASHMEM static bool parseWavFileHeader(FsFile &f, ParsedWavHeader &out) {
  if (!f.isOpen()) return false;
  uint64_t fSize = f.fileSize();
  if (fSize < 44) return false;

  alignas(4) uint8_t hdr[44];
  if (!f.seekSet(0) || f.read(hdr, 12) != 12) return false;
  if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) return false;

  bool gotFmt = false;
  uint16_t audioFmt = 1;
  uint16_t numCh = 1;
  uint32_t sRate = SAMPLE_RATE_HZ;
  uint16_t blockAlign = 0;
  uint16_t bits = 16;

  uint64_t pos = 12;
  while (pos + 8 <= fSize) {
    if (!f.seekSet(pos)) return false;
    alignas(4) uint8_t chdr[8];
    if (f.read(chdr, 8) != 8) return false;
    uint32_t cSize = rdLe32(chdr + 4);
    uint64_t dataPos = pos + 8;

    if (memcmp(chdr, "fmt ", 4) == 0 && cSize >= 16) {
      size_t toRead = (size_t)min((uint32_t)sizeof(hdr), cSize);
      if (f.read(hdr, toRead) != (int)toRead) return false;
      audioFmt   = rdLe16(hdr + 0);
      numCh      = rdLe16(hdr + 2);
      sRate      = rdLe32(hdr + 4);
      blockAlign = rdLe16(hdr + 12);
      bits       = rdLe16(hdr + 14);
      if (audioFmt == 0xFFFEu && toRead >= 26) {
        audioFmt = rdLe16(hdr + 24);
      }
      gotFmt = true;
    } else if (memcmp(chdr, "data", 4) == 0 && gotFmt) {
      if (audioFmt != 1 && audioFmt != 3) return false;
      if (numCh < 1 || numCh > 4) return false;
      if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return false;
      if (audioFmt == 3 && bits != 32) return false;
      if (sRate < 4000 || sRate > 192000) return false;

      uint8_t bytesPerCh = (uint8_t)((bits + 7u) / 8u);
      uint8_t bpf = (uint8_t)(numCh * bytesPerCh);
      if (blockAlign >= bpf && blockAlign <= 16 && (blockAlign % numCh) == 0) {
        bpf = (uint8_t)blockAlign;
      }
      uint64_t remBytes = (fSize > dataPos) ? (fSize - dataPos) : 0;
      uint64_t availBytes = (cSize == 0 || cSize > remBytes) ? remBytes : (uint64_t)cSize;
      uint32_t frames = (bpf > 0) ? (uint32_t)(availBytes / bpf) : 0;
      if (frames == 0) return false;

      out.dataOffset = (uint32_t)dataPos;
      out.totalFrames = frames;
      out.sampleRate = sRate;
      out.baseStepFp = (uint32_t)(((uint64_t)sRate * 65536ULL + (SAMPLE_RATE_HZ / 2)) / SAMPLE_RATE_HZ);
      if (out.baseStepFp == 0) out.baseStepFp = 1;
      out.channels = (uint8_t)numCh;
      out.bitsPerSample = (uint8_t)bits;
      out.audioFormat = (uint8_t)audioFmt;
      out.bytesPerFrame = bpf;
      return true;
    }

    uint64_t nextPos = dataPos + (uint64_t)cSize + (cSize & 1u);
    if ((cSize & 1u) && (dataPos + cSize + 8 <= fSize)) {
      // Handle non-compliant WAV writers that omit the 1-byte RIFF pad on odd-sized chunks
      alignas(4) uint8_t peek[4];
      if (f.seekSet(dataPos + cSize) && f.read(peek, 4) == 4) {
        if (memcmp(peek, "data", 4) == 0 || memcmp(peek, "fmt ", 4) == 0) {
          nextPos = dataPos + cSize;
        }
      }
    }
    if (nextPos <= pos) break;
    pos = nextPos;
  }
  return false;
}

FLASHMEM static bool parseStreamWavHeader(SamplerStream &st) {
  ParsedWavHeader info{};
  if (!parseWavFileHeader(st.file, info)) return false;
  st.dataOffset    = info.dataOffset;
  st.totalFrames   = info.totalFrames;
  st.sampleRate    = info.sampleRate;
  st.baseStepFp    = info.baseStepFp;
  st.channels      = info.channels;
  st.bitsPerSample = info.bitsPerSample;
  st.audioFormat   = info.audioFormat;
  st.bytesPerFrame = info.bytesPerFrame;
  return true;
}

FLASHMEM static bool hasWavExtension(const char *name) {
  if (!name) return false;
  size_t len = strlen(name);
  if (len < 5) return false;
  return strcasecmp(name + len - 4, ".wav") == 0;
}

FLASHMEM static bool matchesStrictRandomWavStem(const char *assignedFile, const char *candFile) {
  if (!assignedFile || !candFile) return false;
  const char *slash = strrchr(assignedFile, '/');
  const char *base = slash ? (slash + 1) : assignedFile;
  if (!hasWavExtension(base) || !hasWavExtension(candFile)) return false;
  size_t stemLen = strlen(base) - 4u;
  if (stemLen == 0) return false;
  return strncasecmp(candFile, base, stemLen) == 0;
}

FLASHMEM static void resetAllRandGroups() {
  memset(samplerRandomMask, 0, sizeof(samplerRandomMask));
  memset(samplerMultiRandMask, 0, sizeof(samplerMultiRandMask));
  memset(randMeta, 0, sizeof(randMeta));
  memset(randSpan, 0, sizeof(randSpan));
  for (int g = 0; g < SAMPLER_MAX_RAND_GROUPS; g++) {
    randGroups[g].slotKey = 0xFFFFu;
    randGroups[g].startIdx = 0;
    randGroups[g].count = 0;
    randGroups[g].lastPicked = 0xFFu;
    randGroups[g].reserved = 0;
  }
  randVariantUsed = 0;
}

FLASHMEM static SamplerRandGroup *findKeyRandGroup(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return nullptr;
  const uint16_t want = (uint16_t)(instIdx * SAMPLER_NUM_KEYS + keyIdx);
  for (int g = 0; g < SAMPLER_MAX_RAND_GROUPS; g++) {
    if (randGroups[g].slotKey == want && randGroups[g].count > 0) {
      return &randGroups[g];
    }
  }
  return nullptr;
}

FLASHMEM static void freeKeyRandGroup(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return;
  samplerMultiRandMask[instIdx] &= ~(1ULL << keyIdx);
  const uint16_t want = (uint16_t)(instIdx * SAMPLER_NUM_KEYS + keyIdx);
  for (int g = 0; g < SAMPLER_MAX_RAND_GROUPS; g++) {
    if (randGroups[g].slotKey != want) continue;
    const uint8_t start = randGroups[g].startIdx;
    const uint8_t cnt   = randGroups[g].count;
    randGroups[g].slotKey = 0xFFFFu;
    randGroups[g].startIdx = 0;
    randGroups[g].count = 0;
    randGroups[g].lastPicked = 0xFFu;
    if (cnt > 0 && start + cnt <= randVariantUsed) {
      const uint8_t tailCnt = (uint8_t)(randVariantUsed - (start + cnt));
      if (tailCnt > 0) {
        memmove(&randMeta[start], &randMeta[start + cnt], (size_t)tailCnt * sizeof(SamplerRandMeta));
        memmove(&randSpan[start], &randSpan[start + cnt], (size_t)tailCnt * sizeof(SamplerRandSpan));
      }
      randVariantUsed = (uint8_t)(randVariantUsed - cnt);
      for (int j = 0; j < SAMPLER_MAX_RAND_GROUPS; j++) {
        if (randGroups[j].slotKey != 0xFFFFu && randGroups[j].startIdx > start) {
          randGroups[j].startIdx = (uint8_t)(randGroups[j].startIdx - cnt);
        }
      }
      for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
        SamplerStream &st = samplerStreams[s];
        if (st.cachedVarIdx == 0xFFu) continue;
        if (st.cachedVarIdx >= start && st.cachedVarIdx < start + cnt) {
          st.cachedVarIdx = 0xFFu;
        } else if (st.cachedVarIdx >= start + cnt) {
          st.cachedVarIdx = (uint8_t)(st.cachedVarIdx - cnt);
        }
      }
    }
    break;
  }
}

FLASHMEM static void freeSlotRandGroups(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    freeKeyRandGroup(instIdx, k);
  }
  samplerMultiRandMask[instIdx] = 0;
}

FLASHMEM static void buildKeyRandGroup(int instIdx, int keyIdx) {
  freeKeyRandGroup(instIdx, keyIdx);
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return;
  if ((samplerRandomMask[instIdx] & (1ULL << keyIdx)) == 0) return;
  if (!samplerHasSample(instIdx, keyIdx)) return;

  const char *rawFile = getKeyFileStr(instIdx, keyIdx);
  const char *slash = strrchr(rawFile, '/');
  const char *baseFile = slash ? (slash + 1) : rawFile;
  if (!hasWavExtension(baseFile)) return;
  const size_t stemLen = strlen(baseFile) - 4u;
  if (stemLen == 0) return;

  int grpIdx = -1;
  for (int g = 0; g < SAMPLER_MAX_RAND_GROUPS; g++) {
    if (randGroups[g].slotKey == 0xFFFFu) {
      grpIdx = g;
      break;
    }
  }
  if (grpIdx < 0 || randVariantUsed >= SAMPLER_MAX_RAND_VARIANTS) return;

  char dirPath[SAMPLER_DIR_MAX];
  resolveKeyDirPath(instIdx, keyIdx, dirPath, sizeof(dirPath));
  if (dirPath[0] == '\0') return;

  FsFile dir = SD.sdfs.open(dirPath, O_RDONLY);
  if (!dir.isOpen() || !dir.isDir()) {
    if (dir.isOpen()) dir.close();
    return;
  }

  const uint8_t startIdx = randVariantUsed;
  const uint8_t maxAdd = min((uint8_t)SAMPLER_MAX_KEY_VARIANTS,
                             (uint8_t)(SAMPLER_MAX_RAND_VARIANTS - startIdx));
  uint8_t added = 0;

  FsFile ent;
  while (added < maxAdd && ent.openNext(&dir, O_RDONLY)) {
    const bool isSub = ent.isDir();
    const bool isHid = ent.isHidden();
    const uint32_t dIdx = ent.dirIndex();
    char nameBuf[64] = {};
    if (!isSub && !isHid && dIdx <= 0xFFFEu) {
      ent.getName(nameBuf, sizeof(nameBuf));
      if (nameBuf[0] != '\0' && nameBuf[0] != '.' &&
          hasWavExtension(nameBuf) &&
          strncasecmp(nameBuf, baseFile, stemLen) == 0) {
        ParsedWavHeader wh{};
        if (parseWavFileHeader(ent, wh)) {
          uint8_t slot = (uint8_t)(startIdx + added);
          uint8_t fmtP = (uint8_t)((wh.channels - 1u) & 0x03u) |
                         (uint8_t)(((wh.bitsPerSample >> 3) & 0x07u) << 2) |
                         ((wh.audioFormat == 3u) ? 0x20u : 0u);
          randMeta[slot].baseStepFp    = wh.baseStepFp;
          randMeta[slot].dirIndex      = (uint16_t)dIdx;
          randMeta[slot].fmtPacked     = fmtP;
          randMeta[slot].bytesPerFrame = wh.bytesPerFrame;
          randSpan[slot].dataOffset    = wh.dataOffset;
          randSpan[slot].totalFrames   = wh.totalFrames;
          added++;
        }
      }
    }
    ent.close();
    keepStreaming();
  }
  dir.close();

  if (added > 0) {
    randGroups[grpIdx].slotKey    = (uint16_t)(instIdx * SAMPLER_NUM_KEYS + keyIdx);
    randGroups[grpIdx].startIdx   = startIdx;
    randGroups[grpIdx].count      = added;
    randGroups[grpIdx].lastPicked = 0xFFu;
    randGroups[grpIdx].reserved   = 0;
    randVariantUsed = (uint8_t)(startIdx + added);
    if (added >= 2u) {
      samplerMultiRandMask[instIdx] |= (1ULL << keyIdx);
    }
  }
}

FLASHMEM static void rebuildSlotRandGroups(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  freeSlotRandGroups(instIdx);
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return;
  uint64_t m = samplerRandomMask[instIdx] & samplerPopulatedMask[instIdx];
  if (!m) return;
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    if (m & (1ULL << k)) {
      buildKeyRandGroup(instIdx, k);
    }
  }
}

FLASHMEM static uint8_t pickNextGroupVariantIdx(SamplerRandGroup &grp) {
  uint32_t x = randPrngState ^ micros();
  if (x == 0) x = 0x9E3779B9u;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  randPrngState = x;

  if (grp.count <= 1u) {
    grp.lastPicked = 0;
    return grp.startIdx;
  }
  uint8_t pick = 0;
  if (grp.lastPicked < grp.count) {
    uint8_t step = (uint8_t)(x % (uint32_t)(grp.count - 1u));
    pick = (uint8_t)((grp.lastPicked + 1u + step) % grp.count);
  } else {
    pick = (uint8_t)(x % (uint32_t)grp.count);
  }
  grp.lastPicked = pick;
  return (uint8_t)(grp.startIdx + pick);
}

FLASHMEM static bool openSamplerKeyStreamFile(SamplerStream &st, int instIdx, int keyIdx) {
  if (st.file.isOpen()) {
    st.file.close();
  }
  st.cachedInstIdx = -1;
  st.cachedKeyIdx = -1;
  st.cachedSf2Tag = 0;
  st.cachedVarIdx = 0xFFu;
  st.streamKind = (uint8_t)SharedStreamKind::WavSampler;
  st.totalFrames = 0;

  SamplerRandGroup *grp = findKeyRandGroup(instIdx, keyIdx);
  if (grp != nullptr && grp->count >= 2u) {
    const uint8_t varIdx = pickNextGroupVariantIdx(*grp);
    if (varIdx < randVariantUsed) {
      char dirPath[SAMPLER_DIR_MAX];
      resolveKeyDirPath(instIdx, keyIdx, dirPath, sizeof(dirPath));
      if (dirPath[0] != '\0') {
        FsFile dir = SD.sdfs.open(dirPath, O_RDONLY);
        if (dir.isOpen() && dir.isDir()) {
          bool opened = st.file.open(&dir, (uint32_t)randMeta[varIdx].dirIndex, O_RDONLY);
          dir.close();
          if (opened) {
            const SamplerRandMeta &rm = randMeta[varIdx];
            const SamplerRandSpan &rs = randSpan[varIdx];
            st.dataOffset    = rs.dataOffset;
            st.totalFrames   = rs.totalFrames;
            st.baseStepFp    = rm.baseStepFp;
            st.sampleRate    = (uint32_t)(((uint64_t)rm.baseStepFp * SAMPLE_RATE_HZ + 32768ULL) >> 16);
            st.channels      = (uint8_t)((rm.fmtPacked & 0x03u) + 1u);
            st.bitsPerSample = (uint8_t)(((rm.fmtPacked >> 2) & 0x07u) << 3);
            st.audioFormat   = ((rm.fmtPacked & 0x20u) != 0) ? 3u : 1u;
            st.bytesPerFrame = rm.bytesPerFrame;
            st.cachedVarIdx  = varIdx;
            st.cachedInstIdx = (int8_t)instIdx;
            st.cachedKeyIdx  = (int8_t)keyIdx;
            return true;
          }
        } else if (dir.isOpen()) {
          dir.close();
        }
      }
    }
  }

  char fullPath[SAMPLER_PATH_MAX];
  resolveKeyFullPath(instIdx, keyIdx, fullPath, sizeof(fullPath));
  st.file = SD.sdfs.open(fullPath, O_RDONLY);
  if (!st.file.isOpen() || !parseStreamWavHeader(st)) {
    if (st.file.isOpen()) st.file.close();
    return false;
  }
  st.cachedInstIdx = (int8_t)instIdx;
  st.cachedKeyIdx = (int8_t)keyIdx;
  return true;
}

FLASHMEM bool samplerIsKeyRandomize(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  return (samplerRandomMask[instIdx] & (1ULL << keyIdx)) != 0;
}

FLASHMEM uint64_t samplerRandomizeMask(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return 0;
  return samplerRandomMask[instIdx];
}

FLASHMEM int samplerKeyRandomVariantCount(int instIdx, int keyIdx) {
  const SamplerRandGroup *grp = findKeyRandGroup(instIdx, keyIdx);
  if (grp != nullptr) return (int)grp->count;
  return (samplerIsKeyRandomize(instIdx, keyIdx) && samplerHasSample(instIdx, keyIdx)) ? 1 : 0;
}

static void spillClipboardIfSlot(int instIdx);

FLASHMEM void samplerSetKeyRandomize(int instIdx, int keyIdx, bool enabled) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return;
  const uint64_t bit = (1ULL << keyIdx);
  const bool wasOn = (samplerRandomMask[instIdx] & bit) != 0;
  if (wasOn == enabled) return;
  spillClipboardIfSlot(instIdx);
  if (enabled) {
    samplerRandomMask[instIdx] |= bit;
  } else {
    samplerRandomMask[instIdx] &= ~bit;
  }
  invalidateCachedStreamsForKey(instIdx, keyIdx);
  if (enabled && samplerHasSample(instIdx, keyIdx)) {
    buildKeyRandGroup(instIdx, keyIdx);
  } else {
    freeKeyRandGroup(instIdx, keyIdx);
  }
}

FLASHMEM void samplerToggleKeyRandomize(int instIdx, int keyIdx) {
  samplerSetKeyRandomize(instIdx, keyIdx, !samplerIsKeyRandomize(instIdx, keyIdx));
}

FLASHMEM void samplerRefreshDirRandomVariants(const char *dirPath) {
  if (!dirPath || !dirPath[0]) return;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((InstType)fmSynthPatch(i).type != InstType::Sampler) continue;
    uint64_t m = samplerRandomMask[i] & samplerPopulatedMask[i];
    if (!m) continue;
    for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
      if ((m & (1ULL << k)) == 0) continue;
      char kDir[SAMPLER_DIR_MAX];
      resolveKeyDirPath(i, k, kDir, sizeof(kDir));
      if (strcasecmp(kDir, dirPath) == 0) {
        invalidateCachedStreamsForKey(i, k);
        buildKeyRandGroup(i, k);
      }
    }
  }
}

static inline int16_t decodeSampleChannel(const uint8_t *p, uint8_t bits, uint8_t audioFmt) {
  if (bits == 16) {
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
  }
  if (bits == 24) {
    return (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8));
  }
  if (bits == 8) {
    return (int16_t)(((int)p[0] - 128) << 8);
  }
  if (bits == 32) {
    if (audioFmt == 3) {
      float fv = 0.0f;
      memcpy(&fv, p, sizeof(float));
      if (!(fv >= -4.0f && fv <= 4.0f)) return 0; // Guard against NaN/Inf
      int32_t iv = (int32_t)(fv * 32767.0f);
      return (int16_t)constrain(iv, -32768, 32767);
    }
    return (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
  }
  return 0;
}

static inline void packStereoSpan(uint32_t *dst, const int16_t *srcL, const int16_t *srcR, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    dst[i] = (uint32_t)(uint16_t)srcL[i] | ((uint32_t)(uint16_t)srcR[i] << 16);
  }
}

FLASHMEM static bool readSf2FramesToRing(SamplerStream &st, uint8_t *rawBuf, uint32_t srcFrame,
                                         uint32_t count, uint32_t dstHead, bool isStereo, uint32_t ringMask) {
  if (count == 0) return true;
  const size_t wantBytes = (size_t)count * 2u;
  const uint64_t posL = (uint64_t)st.dataOffset + (uint64_t)srcFrame * 2ULL;
  if (st.file.curPosition() != posL && !st.file.seekSet(posL)) return false;
  if (st.file.read(rawBuf, wantBytes) != (int)wantBytes) return false;

  const uint32_t ringCap = ringMask + 1u;
  const uint32_t idx0 = dstHead & ringMask;
  const uint32_t first = min(count, ringCap - idx0);

  if (!isStereo) {
    // Native little-endian 16-bit PCM in 4-byte-aligned RAM1 chunk -> zero-shift span memcpy
    int16_t *mRing = reinterpret_cast<int16_t *>(st.ring);
    memcpy(&mRing[idx0], rawBuf, (size_t)first * 2u);
    if (count > first) {
      memcpy(&mRing[0], rawBuf + (size_t)first * 2u, (size_t)(count - first) * 2u);
    }
    return true;
  }

  // Stage Right channel in upper slice [4096..8191] of 16 KB RAM1 chunk (supports up to 2,048 stereo frames)
  uint8_t *rawR = rawBuf + 4096;
  const uint64_t posR = (uint64_t)st.dataOffsetR + (uint64_t)srcFrame * 2ULL;
  if (st.file.curPosition() != posR && !st.file.seekSet(posR)) return false;
  if (st.file.read(rawR, wantBytes) != (int)wantBytes) return false;

  const int16_t *srcL = reinterpret_cast<const int16_t *>(rawBuf);
  const int16_t *srcR = reinterpret_cast<const int16_t *>(rawR);
  packStereoSpan(&st.ring[idx0], srcL, srcR, first);
  if (count > first) {
    packStereoSpan(&st.ring[0], srcL + first, srcR + first, count - first);
  }
  return true;
}

FLASHMEM static void fillSf2Stream(SamplerStream &st, int maxPasses, bool forceHeld, bool topUp = false) {
  if (!st.file.isOpen() || st.totalFrames == 0) {
    st.eofReached = true;
    return;
  }
  if (st.loopLockedInRing) return;

  const bool isStereo = (st.streamKind == (uint8_t)SharedStreamKind::Sf2StereoLink);
  const uint32_t ringCap = isStereo ? SHARED_STEREO_RING_FRAMES : SHARED_MONO_RING_FRAMES;
  const uint32_t ringMask = ringCap - 1u;
  // Coalesce steady-state refills into one larger contiguous SDIO transfer (up to 768 stereo = 1.5 KB/ch
  // or 1,536 mono = 3 KB) to halve non-interleaved stereo L/R seek overhead.
  const uint32_t maxFramesPerRead = forceHeld ? 512u : (isStereo ? 768u : 1536u);
  uint8_t *rawBuf = reinterpret_cast<uint8_t *>(storageSharedChunkBuf());
  const uint32_t minFree = forceHeld ? 128u : (topUp ? (isStereo ? 256u : 512u) : (isStereo ? 384u : 768u));
  const uint32_t startHead = st.head;
  int effPasses = forceHeld ? maxPasses : 1;

  for (int pass = 0; pass < effPasses; pass++) {
    if (st.loopLockedInRing) break;

    const FmVoice *v = fmSynthVoiceAt(st.voiceIdx);
    const bool held = forceHeld || (st.sf2LoopMode == 1) ||
                      ((v != nullptr) && v->active && (v->gate || v->sustained));
    const bool hasLoop = (st.sf2LoopMode != 0) &&
                         !(st.sf2LoopMode == 3u && st.loopEndFrame <= 640u && st.fileFrame >= 640u) &&
                         (st.loopEndFrame > st.loopStartFrame) &&
                         (st.loopEndFrame <= st.totalFrames);
    const uint32_t loopLen = hasLoop ? (st.loopEndFrame - st.loopStartFrame) : 0u;
    const uint32_t maxLockLen = ringCap >> 1; // <= 1024 mono frames or <= 512 stereo frames
    const bool canLockInRing = hasLoop && held && (loopLen > 0u) && (loopLen <= maxLockLen);

    uint32_t queued = st.head - st.tail;

    // Lock short/single-cycle sustain loops directly inside st.ring (0 SD reads/sec during sustain)
    if (canLockInRing && st.fileFrame == st.loopStartFrame) {
      if (queued + loopLen + 4u > ringCap) {
        break;
      }
      uint32_t remLoop = loopLen;
      uint32_t curF = st.loopStartFrame;
      uint32_t writeH = st.head;
      bool ok = true;
      while (remLoop > 0u) {
        uint32_t n = min(remLoop, maxFramesPerRead);
        if (!readSf2FramesToRing(st, rawBuf, curF, n, writeH, isStereo, ringMask)) {
          ok = false;
          break;
        }
        curF += n;
        writeH += n;
        remLoop -= n;
      }
      if (!ok) {
        st.eofReached = true;
        break;
      }
      const uint32_t g1Idx = (loopLen > 1u) ? (st.head + 1u) : st.head;
      if (isStereo) {
        st.ring[writeH & ringMask]        = st.ring[st.head & ringMask];
        st.ring[(writeH + 1u) & ringMask] = st.ring[g1Idx & ringMask];
      } else {
        int16_t *mRing = reinterpret_cast<int16_t *>(st.ring);
        mRing[writeH & ringMask]        = mRing[st.head & ringMask];
        mRing[(writeH + 1u) & ringMask] = mRing[g1Idx & ringMask];
      }
      __asm__ volatile("" ::: "memory");
      uint32_t irq = saveIrq();
      if ((st.active || st.pendingVoice) && st.generation != 0) {
        st.ringLoopStart = st.head;
        st.ringLoopLen = (uint16_t)loopLen;
        st.head = writeH;
        st.fileFrame = st.loopEndFrame;
        st.loopLockedInRing = true;
      }
      restoreIrq(irq);
      break;
    }

    if (queued + minFree > ringCap && !(pass > 0 && (st.head - startHead) < 256u)) break;

    uint32_t limitFrame = st.totalFrames;
    if (hasLoop && held) {
      if (canLockInRing && st.fileFrame < st.loopStartFrame) {
        limitFrame = st.loopStartFrame;
      } else if (st.fileFrame < st.loopEndFrame) {
        limitFrame = st.loopEndFrame;
      } else {
        st.fileFrame = st.loopStartFrame;
        if (canLockInRing) continue;
        limitFrame = st.loopEndFrame;
      }
    } else if (st.fileFrame >= st.totalFrames) {
      st.eofReached = true;
      break;
    }

    uint32_t room = (ringCap > queued + 4u) ? (ringCap - 4u - queued) : 0u;
    uint32_t rem = (limitFrame > st.fileFrame) ? (limitFrame - st.fileFrame) : 0u;
    uint32_t toRead = min(min(room, maxFramesPerRead), rem);
    if (toRead == 0u) {
      if (!hasLoop || !held) st.eofReached = true;
      break;
    }

    if (!readSf2FramesToRing(st, rawBuf, st.fileFrame, toRead, st.head, isStereo, ringMask)) {
      st.eofReached = true;
      break;
    }

    const uint32_t nextHead = st.head + toRead;
    if (!hasLoop || !held) {
      // Pad 2 trailing guard samples with the final sample for clean Hermite EOF clamping
      if (st.fileFrame + toRead >= st.totalFrames) {
        if (isStereo) {
          uint32_t lastVal = st.ring[(nextHead - 1u) & ringMask];
          st.ring[nextHead & ringMask]        = lastVal;
          st.ring[(nextHead + 1u) & ringMask] = lastVal;
        } else {
          int16_t *mRing = reinterpret_cast<int16_t *>(st.ring);
          int16_t lastVal = mRing[(nextHead - 1u) & ringMask];
          mRing[nextHead & ringMask]        = lastVal;
          mRing[(nextHead + 1u) & ringMask] = lastVal;
        }
      }
    }

    __asm__ volatile("" ::: "memory");
    st.head = nextHead;
    st.fileFrame += toRead;
    if (hasLoop && held && st.fileFrame >= st.loopEndFrame && !canLockInRing) {
      st.fileFrame = st.loopStartFrame;
      // If we hit loopEndFrame with only a short tail (< 256 frames), immediately wrap and read loopStartFrame
      if ((st.head - startHead) < 256u && effPasses < 3) {
        effPasses++;
      }
    } else if ((!hasLoop || !held) && st.fileFrame >= st.totalFrames) {
      st.eofReached = true;
      break;
    }
  }
}

FLASHMEM static void fillSamplerStream(SamplerStream &st, int maxPasses, bool forceHeld = false, bool topUp = false) {
  if (st.streamKind != (uint8_t)SharedStreamKind::WavSampler &&
      st.streamKind != (uint8_t)SharedStreamKind::WavPreview) {
    fillSf2Stream(st, maxPasses, forceHeld, topUp);
    return;
  }
  if (!st.file.isOpen() || st.totalFrames == 0 || st.bytesPerFrame == 0) {
    st.eofReached = true;
    return;
  }

  // Stage multi-sector SD reads (up to 2,048 bytes = 4 sectors) through the shared RAM1 chunk buffer
  // for DMA_SDIO cache safety and low SDIO command overhead across up to 8 concurrent streams.
  static constexpr size_t SAMPLER_READ_BUF_BYTES = 2048;
  uint8_t *rawBuf = reinterpret_cast<uint8_t *>(storageSharedChunkBuf());
  const uint32_t maxFramesPerRead = max(1u, (uint32_t)(SAMPLER_READ_BUF_BYTES / st.bytesPerFrame));

  const uint32_t minFree = forceHeld ? 64u : (topUp ? 192u : 256u);
  for (int pass = 0; pass < maxPasses; pass++) {
    uint32_t queued = st.head - st.tail;
    if (queued + minFree > SAMPLER_RING_FRAMES) break;

    if (st.fileFrame >= st.totalFrames) {
      if (st.streamKind == (uint8_t)SharedStreamKind::WavPreview) {
        st.eofReached = true;
        break;
      }
      const FmPatch &p = fmSynthPatch(st.instIdx);
      SamplerPressMode mode = (SamplerPressMode)constrain((int)p.algorithm, 0, NUM_SAMPLER_PRESS_MODES - 1);
      const FmVoice *v = fmSynthVoiceAt(st.voiceIdx);
      bool held = forceHeld || ((v != nullptr) && v->active && (v->gate || v->sustained));

      if (mode == SamplerPressMode::Rep && held) {
        st.fileFrame = 0;
      } else if (mode == SamplerPressMode::RepThru && held) {
        // Wait until ring buffer holds <= ~2.5 audio blocks at current pitch before wrapping so
        // releasing the key exits the loop cleanly without starving pitched-up playback
        const uint32_t wrapMargin = constrain(
            (uint32_t)(((uint64_t)st.baseStepFp * (uint64_t)AUDIO_BLOCK_SAMPLES * 5ULL) >> 17),
            192u, (uint32_t)(SAMPLER_RING_FRAMES >> 1));
        if (queued > wrapMargin && st.totalFrames > wrapMargin) {
          break;
        }
        st.fileFrame = 0;
      } else {
        st.eofReached = true;
        break;
      }
    }

    uint32_t room = SAMPLER_RING_FRAMES - queued;
    uint32_t remFile = st.totalFrames - st.fileFrame;
    uint32_t toRead = min(min(room, maxFramesPerRead), remFile);
    if (toRead == 0) break;

    uint64_t bytePos = (uint64_t)st.dataOffset + (uint64_t)st.fileFrame * st.bytesPerFrame;
    size_t wantBytes = (size_t)toRead * st.bytesPerFrame;
    int rd = 0;
    if (st.file.curPosition() == bytePos || st.file.seekSet(bytePos)) {
      rd = st.file.read(rawBuf, wantBytes);
    }
    uint32_t gotFrames = (rd > 0) ? ((uint32_t)rd / st.bytesPerFrame) : 0;
    if (gotFrames == 0) {
      st.eofReached = true;
      break;
    }

    const uint8_t bpf = st.bytesPerFrame;
    const uint8_t ch = st.channels;
    const uint8_t bits = st.bitsPerSample;
    const uint8_t fmt = st.audioFormat;
    const uint8_t chStride = (ch > 0) ? (bpf / ch) : (bits / 8);
    uint32_t h = st.head;

    for (uint32_t i = 0; i < gotFrames; i++) {
      const uint8_t *fp = rawBuf + i * bpf;
      int16_t sL = decodeSampleChannel(fp, bits, fmt);
      int16_t sR = (ch >= 2) ? decodeSampleChannel(fp + chStride, bits, fmt) : sL;
      st.ring[(h + i) & SAMPLER_RING_MASK] = (uint32_t)(uint16_t)sL | ((uint32_t)(uint16_t)sR << 16);
    }

    __asm__ volatile("" ::: "memory");
    st.head = h + gotFrames;
    st.fileFrame += gotFrames;
  }
}

static inline uint32_t nextSharedStreamGen() {
  streamGenCounter = (streamGenCounter >= 0x1FFEu) ? 1u : (streamGenCounter + 1u);
  return streamGenCounter;
}

static inline uint32_t sharedStreamAge(uint32_t curGen, uint32_t slotGen) {
  if (slotGen == 0) return 0xFFFFFFFFu;
  return (curGen >= slotGen) ? (curGen - slotGen) : (curGen + 0x1FFEu - slotGen);
}

FLASHMEM static void reapOrphanedActiveStreams() {
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    SamplerStream &st = samplerStreams[s];
    if (!st.active) continue;
    if (st.streamKind == (uint8_t)SharedStreamKind::WavPreview) continue;
    const FmVoice *v = fmSynthVoiceAt(st.voiceIdx);
    if (!v || !v->active || v->opPhase[0] != (uint32_t)s || v->opPhase[1] != st.generation) {
      st.active = false;
      st.loopLockedInRing = false;
    }
  }
}

FLASHMEM static int pickOldestStreamSlot(int reqInstIdx = -1) {
  const int recMidiTrk = midiSeqAudioRecTargetTrack();
  uint8_t recInstMask = 0;
  if (recMidiTrk >= 0 && recMidiTrk < NUM_MIDI_TRACKS) {
    uint8_t outCh = midiTracks[recMidiTrk].outChannel;
    if (outCh >= 17u && outCh < (uint8_t)(17 + NUM_INSTRUMENTS)) {
      recInstMask |= (uint8_t)(1u << (outCh - 17u));
    }
  }
  const bool reqIsForRec = (reqInstIdx >= 0 && reqInstIdx < NUM_INSTRUMENTS) &&
                           ((recInstMask & (uint8_t)(1u << reqInstIdx)) != 0u);
  int chosenNonRec = -1;
  uint32_t bestAgeNonRec = 0;
  int chosenAny = 0;
  uint32_t bestAgeAny = 0;
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    const SamplerStream &st = samplerStreams[s];
    uint32_t age = sharedStreamAge(streamGenCounter, st.generation);
    if (s == 0 || age > bestAgeAny) {
      bestAgeAny = age;
      chosenAny = s;
    }
    if (!reqIsForRec && recMidiTrk >= 0 && recMidiTrk < NUM_MIDI_TRACKS) {
      bool belongsToRec = (st.instIdx < NUM_INSTRUMENTS &&
                           (recInstMask & (uint8_t)(1u << st.instIdx)) != 0u);
      if (!belongsToRec && st.active) {
        const FmVoice *v = fmSynthVoiceAt(st.voiceIdx);
        if (v && v->active && v->midiTrack == (uint8_t)recMidiTrk) {
          belongsToRec = true;
        }
      }
      if (belongsToRec) continue;
    }
    if (chosenNonRec < 0 || age > bestAgeNonRec) {
      bestAgeNonRec = age;
      chosenNonRec = s;
    }
  }
  return (chosenNonRec >= 0) ? chosenNonRec : chosenAny;
}

FLASHMEM __attribute__((noinline)) static bool prepareSamplerStreamSlow(int instIdx, int keyIdx, uint32_t &outStreamIdx, uint32_t &outStreamGen) {
  reapOrphanedActiveStreams();
  int chosen = -1;
  // 1. Prefer an idle stream slot that already has this exact (instIdx, keyIdx) cached
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice &&
        samplerStreams[s].cachedInstIdx == instIdx &&
        samplerStreams[s].cachedKeyIdx == keyIdx &&
        samplerStreams[s].file.isOpen()) {
      chosen = s;
      break;
    }
  }

  // 2. Otherwise pick any idle stream slot
  if (chosen < 0) {
    for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
      if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice) {
        chosen = s;
        break;
      }
    }
  }

  // 3. Otherwise steal the oldest stream slot (protecting active M01..M08 capture streams)
  if (chosen < 0) {
    chosen = pickOldestStreamSlot(instIdx);
  }

  SamplerStream &st = samplerStreams[chosen];
  fillingStreamIdx = (int8_t)chosen;
  int16_t savedPrevL = 0, savedPrevR = 0;
  bool wasActiveStream = false;
  noInterrupts();
  wasActiveStream = st.active;
  savedPrevL = st.prevOutL;
  savedPrevR = st.prevOutR;
  st.active = false;
  st.pendingVoice = false;
  st.prewarmed = false;
  st.prevOutL = 0;
  st.prevOutR = 0;
  interrupts();

  const bool needFreshRand = (samplerMultiRandMask[instIdx] & (1ULL << keyIdx)) != 0;
  if (needFreshRand || !st.file.isOpen() || st.streamKind != (uint8_t)SharedStreamKind::WavSampler ||
      st.cachedInstIdx != instIdx || st.cachedKeyIdx != keyIdx || st.totalFrames == 0) {
    if (!openSamplerKeyStreamFile(st, instIdx, keyIdx)) {
      samplerFailedMask[instIdx] |= (1ULL << keyIdx);
      fillingStreamIdx = -1;
      return false;
    }
  }

  noInterrupts();
  uint32_t gen = nextSharedStreamGen();
  st.streamKind = (uint8_t)SharedStreamKind::WavSampler;
  st.loopLockedInRing = false;
  st.instIdx = (uint8_t)instIdx;
  st.keyIdx = (uint8_t)keyIdx;
  st.generation = gen;
  st.head = 0;
  st.tail = 0;
  st.fileFrame = 0;
  st.fracFp = 0;
  st.lastL = 0;
  st.lastR = 0;
  st.declickL = wasActiveStream ? savedPrevL : 0;
  st.declickR = wasActiveStream ? savedPrevR : 0;
  st.declickRem = (wasActiveStream && (savedPrevL != 0 || savedPrevR != 0)) ? 32 : 0;
  st.eofReached = false;
  interrupts();

  // Pre-fill initial chunks before voice activation so the very first ISR tick has audio ready
  fillSamplerStream(st, 4, true);
  if (st.head == 0) {
    fillingStreamIdx = -1;
    return false;
  }

  noInterrupts();
  st.pendingVoice = true;
  interrupts();
  fillingStreamIdx = -1;

  outStreamIdx = (uint32_t)chosen;
  outStreamGen = gen;
  return true;
}

FLASHMEM void samplerPrewarmSf2File(const char *sf2Path, uint16_t sf2FileTag) {
  if (!sf2Path || !sf2Path[0] || sf2FileTag == 0) return;
  reapOrphanedActiveStreams();
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    SamplerStream &st = samplerStreams[s];
    if (st.active || st.pendingVoice) continue;
    if (st.file.isOpen() && st.cachedSf2Tag == sf2FileTag) continue;
    // Keep primary cached WAV Sampler keys intact if that Sampler slot is still populated,
    // while allowing duplicate standby randomize slots to yield when SF2 needs a stream handle.
    if (st.file.isOpen() && st.streamKind == (uint8_t)SharedStreamKind::WavSampler &&
        st.cachedInstIdx >= 0 && st.cachedInstIdx < NUM_INSTRUMENTS &&
        (InstType)fmSynthPatch(st.cachedInstIdx).type == InstType::Sampler) {
      bool isDuplicateStandby = false;
      for (int j = 0; j < s; j++) {
        if (samplerStreams[j].file.isOpen() &&
            samplerStreams[j].streamKind == (uint8_t)SharedStreamKind::WavSampler &&
            samplerStreams[j].cachedInstIdx == st.cachedInstIdx &&
            samplerStreams[j].cachedKeyIdx == st.cachedKeyIdx) {
          isDuplicateStandby = true;
          break;
        }
      }
      if (!isDuplicateStandby) continue;
    }
    if (st.file.isOpen()) {
      st.file.close();
    }
    st.cachedInstIdx = -1;
    st.cachedKeyIdx = -1;
    st.cachedVarIdx = 0xFFu;
    st.cachedSf2Tag = 0;
    st.prewarmed = false;
    st.file = SD.sdfs.open(sf2Path, O_RDONLY);
    if (st.file.isOpen()) {
      st.cachedSf2Tag = sf2FileTag;
    }
  }
}

FLASHMEM bool samplerOpenSf2Stream(const SharedSf2StreamReq &req, uint32_t &outStreamIdx, uint32_t &outStreamGen, int initialPasses) {
  if (!req.sf2Path || !req.sf2Path[0] || req.totalFrames == 0 || req.sf2FileTag == 0) {
    return false;
  }

  reapOrphanedActiveStreams();

  int chosen = -1;
  // 1. Prefer an idle stream slot that already has this exact .sf2 file open!
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice &&
        samplerStreams[s].cachedSf2Tag == req.sf2FileTag &&
        samplerStreams[s].file.isOpen()) {
      chosen = s;
      break;
    }
  }
  // 2. Prefer any completely idle stream slot without an open WAV cache
  if (chosen < 0) {
    for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
      if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice &&
          !samplerStreams[s].file.isOpen()) {
        chosen = s;
        break;
      }
    }
  }
  // 3. Otherwise pick any idle stream slot
  if (chosen < 0) {
    for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
      if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice) {
        chosen = s;
        break;
      }
    }
  }
  // 4. Otherwise steal the truly oldest stream slot (wraparound-safe, protecting active M01..M08 capture streams)
  if (chosen < 0) {
    chosen = pickOldestStreamSlot(req.instIdx);
  }

  SamplerStream &st = samplerStreams[chosen];
  fillingStreamIdx = (int8_t)chosen;
  noInterrupts();
  st.active = false;
  st.pendingVoice = false;
  st.prewarmed = false;
  st.loopLockedInRing = false;
  st.prevOutL = 0;
  st.prevOutR = 0;
  st.declickRem = 0;
  interrupts();

  if (!st.file.isOpen() || st.cachedSf2Tag != req.sf2FileTag) {
    if (st.file.isOpen()) {
      st.file.close();
    }
    st.cachedInstIdx = -1;
    st.cachedKeyIdx = -1;
    st.cachedVarIdx = 0xFFu;
    st.cachedSf2Tag = 0;
    st.file = SD.sdfs.open(req.sf2Path, O_RDONLY);
    if (!st.file.isOpen()) {
      fillingStreamIdx = -1;
      return false;
    }
    st.cachedSf2Tag = req.sf2FileTag;
  }

  uint32_t gen = 0;
  noInterrupts();
  gen = nextSharedStreamGen();
  st.cachedInstIdx = -1;
  st.cachedKeyIdx = -1;
  st.cachedVarIdx = 0xFFu;
  st.streamKind = (uint8_t)req.kind;
  st.sf2LoopMode = req.sf2LoopMode;
  st.dataOffset = req.dataOffsetL;
  st.dataOffsetR = req.dataOffsetR;
  st.totalFrames = req.totalFrames;
  st.loopStartFrame = req.loopStartFrame;
  st.loopEndFrame = req.loopEndFrame;
  st.bytesPerFrame = (req.kind == SharedStreamKind::Sf2StereoLink) ? 4u : 2u;
  st.instIdx = (uint8_t)req.instIdx;
  st.keyIdx = 0;
  st.voiceIdx = (req.voiceIdx >= 0) ? (uint8_t)req.voiceIdx : 0u;
  st.generation = gen;
  st.head = 0;
  st.tail = 0;
  st.ringLoopStart = 0;
  st.ringLoopLen = 0;
  st.fileFrame = min(req.startFrame, req.totalFrames);
  st.fracFp = 0;
  st.lastL = 0;
  st.lastR = 0;
  st.eofReached = false;
  st.loopLockedInRing = false;
  interrupts();

  fillSf2Stream(st, constrain(initialPasses, 1, 4), true);
  if (st.head == 0 && !st.eofReached) {
    fillingStreamIdx = -1;
    return false;
  }

  noInterrupts();
  if (req.voiceIdx >= 0) {
    st.voiceIdx = (uint8_t)req.voiceIdx;
    st.active = true;
    st.pendingVoice = false;
  } else {
    st.pendingVoice = true;
  }
  interrupts();
  fillingStreamIdx = -1;

  outStreamIdx = (uint32_t)chosen;
  outStreamGen = gen;
  return true;
}

bool samplerPrepareVoiceOn(int instIdx, uint8_t note, uint32_t &outStreamIdx, uint32_t &outStreamGen, bool allowSdIo) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  int keyIdx = (int)note - (int)SAMPLER_BASE_NOTE;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  if ((samplerPopulatedMask[instIdx] & (1ULL << keyIdx)) == 0) {
    return false;
  }

  // Fast Path (Zero SD I/O — safe from ISR or loop()):
  // Prefer an unplayed pre-warmed stream first (essential for multi-variant RANDOMIZE ping-pong standby slots);
  // for single-file keys, also allow rewinding an active/played stream whose initial frames [0..head) are intact.
  const bool isMultiRand = (samplerMultiRandMask[instIdx] & (1ULL << keyIdx)) != 0;
  uint32_t irq = saveIrq();
  int chosenFast = -1;
#pragma GCC unroll 1
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (s == (int)fillingStreamIdx) continue;
    const SamplerStream &st = samplerStreams[s];
    if (st.streamKind == (uint8_t)SharedStreamKind::WavSampler &&
        st.cachedInstIdx == instIdx &&
        st.cachedKeyIdx == keyIdx &&
        st.totalFrames > 0 &&
        st.head > 0 &&
        st.head <= SAMPLER_RING_FRAMES &&
        st.fileFrame == st.head) {
      if (!st.active && !st.pendingVoice && st.prewarmed) {
        chosenFast = s;
        break;
      }
      if (!isMultiRand && chosenFast < 0) {
        chosenFast = s;
      }
    }
  }
  if (chosenFast >= 0) {
    SamplerStream &st = samplerStreams[chosenFast];
    uint32_t gen = nextSharedStreamGen();
    const bool wasActive = st.active;
    const int16_t prevL = st.prevOutL;
    const int16_t prevR = st.prevOutR;
    st.active = false;
    st.pendingVoice = true;
    st.prewarmed = false;
    st.instIdx = (uint8_t)instIdx;
    st.keyIdx = (uint8_t)keyIdx;
    st.generation = gen;
    st.tail = 0;
    st.fracFp = 0;
    st.lastL = 0;
    st.lastR = 0;
    st.prevOutL = 0;
    st.prevOutR = 0;
    st.declickL = wasActive ? prevL : 0;
    st.declickR = wasActive ? prevR : 0;
    st.declickRem = (wasActive && (prevL != 0 || prevR != 0)) ? 32 : 0;
    st.eofReached = (st.fileFrame >= st.totalFrames);
    restoreIrq(irq);
    outStreamIdx = (uint32_t)chosenFast;
    outStreamGen = gen;
    return true;
  }
  restoreIrq(irq);

  if (!allowSdIo) {
    return false;
  }
  return prepareSamplerStreamSlow(instIdx, keyIdx, outStreamIdx, outStreamGen);
}

void samplerActivateStream(uint32_t streamIdx, uint32_t streamGen, int voiceIdx,
                           int16_t prevDeclickL, int16_t prevDeclickR) {
  if (streamIdx >= (uint32_t)NUM_SAMPLER_STREAMS) return;
  SamplerStream &st = samplerStreams[streamIdx];
  if (st.generation == streamGen) {
    if (st.declickRem == 0 && (prevDeclickL != 0 || prevDeclickR != 0)) {
      st.declickL = prevDeclickL;
      st.declickR = prevDeclickR;
      st.declickRem = 32;
    }
    st.voiceIdx = (uint8_t)voiceIdx;
    st.active = true;
    st.pendingVoice = false;
  }
}

FLASHMEM void samplerServiceActiveStreams(bool topUp) {
  if (fillingStreamIdx >= 0) return;
  uint8_t servicedMask = 0;

  // Two-tier urgency scheduling: Pass 0 refills nearly-empty (< ~6 ms) streams first so
  // high-pitched voices never starve behind half-full voices during 16 KB audio track writes.
  for (int tier = 0; tier < 2; tier++) {
    for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
      if (servicedMask & (uint8_t)(1u << s)) continue;
      SamplerStream &st = samplerStreams[s];
      const bool isMonoSf2 = (st.streamKind == (uint8_t)SharedStreamKind::Sf2Mono16);
      const uint32_t ringCap = isMonoSf2 ? SHARED_MONO_RING_FRAMES : SHARED_STEREO_RING_FRAMES;
      const uint32_t urgentThresh = isMonoSf2 ? 512u : 256u;

      if (st.pendingVoice) {
        if (st.eofReached || st.loopLockedInRing) {
          servicedMask |= (uint8_t)(1u << s);
          continue;
        }
        uint32_t queued = st.head - st.tail;
        if (tier == 0 && queued >= urgentThresh) continue;
        servicedMask |= (uint8_t)(1u << s);
        if (queued < (ringCap - 128u)) {
          fillingStreamIdx = (int8_t)s;
          fillSamplerStream(st, 2, true);
          fillingStreamIdx = -1;
        }
        continue;
      }

      if (st.streamKind == (uint8_t)SharedStreamKind::WavPreview) {
        if (!st.active) {
          if (st.file.isOpen()) {
            st.file.close();
          }
          st.streamKind = (uint8_t)SharedStreamKind::WavSampler;
          st.cachedInstIdx = -1;
          st.cachedKeyIdx = -1;
          st.cachedSf2Tag = 0;
          if (wavPreviewStreamIdx < 0) {
            wavPreviewPath[0] = '\0';
          }
          servicedMask |= (uint8_t)(1u << s);
          continue;
        }
        if (st.eofReached) {
          servicedMask |= (uint8_t)(1u << s);
          continue;
        }
        uint32_t queued = st.head - st.tail;
        if (tier == 0 && queued >= urgentThresh) continue;
        servicedMask |= (uint8_t)(1u << s);
        fillingStreamIdx = (int8_t)s;
        fillSamplerStream(st, 2, false, topUp);
        fillingStreamIdx = -1;
        continue;
      }

      if (!st.active) {
        servicedMask |= (uint8_t)(1u << s);
        continue;
      }
      const FmVoice *v = fmSynthVoiceAt(st.voiceIdx);
      if (!v || !v->active || v->opPhase[0] != (uint32_t)s || v->opPhase[1] != st.generation) {
        st.active = false;
        st.loopLockedInRing = false;
        servicedMask |= (uint8_t)(1u << s);
        continue;
      }
      if (st.eofReached || st.loopLockedInRing) {
        servicedMask |= (uint8_t)(1u << s);
        continue;
      }
      uint32_t queued = st.head - st.tail;
      if (tier == 0 && queued >= urgentThresh) continue;
      servicedMask |= (uint8_t)(1u << s);
      fillingStreamIdx = (int8_t)s;
      fillSamplerStream(st, 2, false, topUp);
      fillingStreamIdx = -1;
    }
  }
}

FLASHMEM static bool prewarmOpenKeyIntoSlot(int slotIdx, int inst, int k) {
  SamplerStream &st = samplerStreams[slotIdx];
  fillingStreamIdx = (int8_t)slotIdx;
  if (!openSamplerKeyStreamFile(st, inst, k)) {
    samplerFailedMask[inst] |= (1ULL << k);
    fillingStreamIdx = -1;
    return false;
  }
  st.loopLockedInRing = false;
  st.instIdx = (uint8_t)inst;
  st.keyIdx = (uint8_t)k;
  st.head = 0;
  st.tail = 0;
  st.fileFrame = 0;
  st.fracFp = 0;
  st.lastL = 0;
  st.lastR = 0;
  st.eofReached = false;
  fillSamplerStream(st, 4, true);
  noInterrupts();
  if (!st.active && !st.pendingVoice && st.head > 0) {
    st.prewarmed = true;
  }
  interrupts();
  fillingStreamIdx = -1;
  return true;
}

FLASHMEM void samplerServiceStreams() {
  if (fillingStreamIdx >= 0) return;
  samplerServiceActiveStreams();

  // Pass 0: Re-warm at most 1 already-cached idle WAV stream slot (rolling a fresh non-repeating
  // variant when RANDOMIZE is active with >= 2 matched files).
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    SamplerStream &st = samplerStreams[s];
    if (st.active || st.pendingVoice || st.prewarmed) continue;
    if (!st.file.isOpen() || st.streamKind != (uint8_t)SharedStreamKind::WavSampler ||
        st.cachedInstIdx < 0 || st.cachedKeyIdx < 0 || st.totalFrames == 0) {
      continue;
    }
    const int cInst = (int)st.cachedInstIdx;
    const int cKey  = (int)st.cachedKeyIdx;
    if (cInst < NUM_INSTRUMENTS && cKey < SAMPLER_NUM_KEYS &&
        (samplerMultiRandMask[cInst] & (1ULL << cKey)) != 0) {
      prewarmOpenKeyIntoSlot(s, cInst, cKey);
      return;
    }

    fillingStreamIdx = (int8_t)s;
    if (st.head > 0 && st.head <= SAMPLER_RING_FRAMES && st.fileFrame == st.head) {
      if (!st.eofReached && st.head < SAMPLER_RING_FRAMES) {
        fillSamplerStream(st, 2, true);
      }
      noInterrupts();
      if (!st.active && !st.pendingVoice) {
        st.tail = 0;
        st.fracFp = 0;
        st.lastL = 0;
        st.lastR = 0;
        st.eofReached = (st.fileFrame >= st.totalFrames);
        st.prewarmed = true;
      }
      interrupts();
    } else {
      noInterrupts();
      if (!st.active && !st.pendingVoice) {
        st.head = 0;
        st.tail = 0;
        st.fileFrame = 0;
        st.fracFp = 0;
        st.lastL = 0;
        st.lastR = 0;
        st.eofReached = false;
      }
      interrupts();
      fillSamplerStream(st, 4, true);
      noInterrupts();
      if (!st.active && !st.pendingVoice && st.head > 0) {
        st.prewarmed = true;
      }
      interrupts();
    }
    fillingStreamIdx = -1;
    return;
  }

  // Find first idle stream slot not currently holding a valid WAV Sampler cache
  int freeSlot = -1;
  int emptySlot = -1;
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    const SamplerStream &st = samplerStreams[s];
    if (st.active || st.pendingVoice || st.prewarmed) continue;
    if (st.file.isOpen() && st.streamKind == (uint8_t)SharedStreamKind::WavSampler &&
        st.cachedInstIdx >= 0 && st.cachedKeyIdx >= 0 && st.totalFrames > 0) {
      continue;
    }
    if (freeSlot < 0) freeSlot = s;
    if (emptySlot < 0 && !st.file.isOpen() && st.cachedSf2Tag == 0) emptySlot = s;
  }
  if (freeSlot < 0) return;

  // Pass 1: Primary coverage — ensure every populated Sampler key has at least 1 pre-warmed stream
  for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
    if ((InstType)fmSynthPatch(inst).type != InstType::Sampler) continue;
    uint64_t availMask = samplerPopulatedMask[inst] & ~samplerFailedMask[inst];
    if (!availMask) continue;
    for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
      if ((availMask & (1ULL << k)) == 0) continue;
      bool alreadyCached = false;
      for (int j = 0; j < NUM_SAMPLER_STREAMS; j++) {
        if (samplerStreams[j].streamKind == (uint8_t)SharedStreamKind::WavSampler &&
            samplerStreams[j].cachedInstIdx == inst &&
            samplerStreams[j].cachedKeyIdx == k &&
            samplerStreams[j].file.isOpen()) {
          alreadyCached = true;
          break;
        }
      }
      if (alreadyCached) continue;
      prewarmOpenKeyIntoSlot((emptySlot >= 0) ? emptySlot : freeSlot, inst, k);
      return;
    }
  }

  // Pass 2: Ping-pong standby lookahead — if a completely empty stream slot is still unused,
  // pre-warm a 2nd non-repeating random variant for multi-variant RANDOMIZE keys so rapid
  // back-to-back retriggers fire in < 1 us from the ISR without waiting for the previous tail.
  if (emptySlot < 0) return;
  for (int activeFirst = 1; activeFirst >= 0; activeFirst--) {
    for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
      if ((InstType)fmSynthPatch(inst).type != InstType::Sampler) continue;
      uint64_t multiMask = samplerMultiRandMask[inst] & samplerPopulatedMask[inst] & ~samplerFailedMask[inst];
      if (!multiMask) continue;
      for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
        if ((multiMask & (1ULL << k)) == 0) continue;
        int totalCached = 0;
        int idlePrewarmed = 0;
        bool hasActive = false;
        for (int j = 0; j < NUM_SAMPLER_STREAMS; j++) {
          const SamplerStream &js = samplerStreams[j];
          if (js.streamKind == (uint8_t)SharedStreamKind::WavSampler &&
              js.cachedInstIdx == inst && js.cachedKeyIdx == k && js.file.isOpen()) {
            totalCached++;
            if (js.active || js.pendingVoice) hasActive = true;
            else if (js.prewarmed) idlePrewarmed++;
          }
        }
        if (activeFirst == 1 && !hasActive) continue;
        if (idlePrewarmed >= 2 || totalCached >= 2) continue;
        prewarmOpenKeyIntoSlot(emptySlot, inst, k);
        return;
      }
    }
  }
}

FLASHMEM void samplerSilenceInst(int instIdx) {
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (samplerStreams[s].streamKind == (uint8_t)SharedStreamKind::WavPreview) continue;
    if ((int)samplerStreams[s].instIdx == instIdx &&
        (samplerStreams[s].active || samplerStreams[s].pendingVoice)) {
      samplerStreams[s].active = false;
      samplerStreams[s].pendingVoice = false;
      samplerStreams[s].loopLockedInRing = false;
      samplerStreams[s].prevOutL = 0;
      samplerStreams[s].prevOutR = 0;
      samplerStreams[s].declickRem = 0;
    }
  }
}

FLASHMEM void samplerStopAllStreams() {
  noInterrupts();
  wavPreviewStreamIdx = -1;
  wavPreviewDeclickL = 0;
  wavPreviewDeclickR = 0;
  wavPreviewDeclickRem = 0;
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    samplerStreams[s].active = false;
    samplerStreams[s].pendingVoice = false;
    samplerStreams[s].loopLockedInRing = false;
    samplerStreams[s].prevOutL = 0;
    samplerStreams[s].prevOutR = 0;
    samplerStreams[s].declickRem = 0;
    if (samplerStreams[s].streamKind == (uint8_t)SharedStreamKind::WavPreview) {
      samplerStreams[s].eofReached = true;
      samplerStreams[s].head = 0;
      samplerStreams[s].tail = 0;
      samplerStreams[s].streamKind = (uint8_t)SharedStreamKind::WavSampler;
      samplerStreams[s].cachedInstIdx = -1;
      samplerStreams[s].cachedKeyIdx = -1;
      samplerStreams[s].cachedSf2Tag = 0;
    }
  }
  interrupts();
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (!samplerStreams[s].active && samplerStreams[s].cachedInstIdx < 0 &&
        samplerStreams[s].cachedSf2Tag == 0 && samplerStreams[s].file.isOpen()) {
      samplerStreams[s].file.close();
    }
  }
  wavPreviewPath[0] = '\0';
}

FLASHMEM void samplerInvalidateAllStreams() {
  wavPreviewStop();
  samplerStopAllStreams();
  invalidateCachedStreamsForKey(-1, -1);
}

// ============================================================================
// Slot Lifecycle & Sample Assignment Helpers
// ============================================================================
FLASHMEM static void spillClipboardIfSlot(int instIdx) {
  if (clipboardSamplerSrcSlot != instIdx || instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  FsFile f = SD.sdfs.open(CLIP_SAMPLER_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (f.isOpen()) {
    bool ok = (f.write(samplerKeyDirIdx[instIdx], SAMPLER_NUM_KEYS) == SAMPLER_NUM_KEYS);
    for (int k = 0; k < SAMPLER_NUM_KEYS && ok; k += 4) {
      char stage[4][SAMPLER_FILE_MAX] = {};
      for (int sub = 0; sub < 4 && (k + sub) < SAMPLER_NUM_KEYS; sub++) {
        snprintf(stage[sub], SAMPLER_FILE_MAX, "%s", getKeyFileStr(instIdx, k + sub));
      }
      ok = (f.write(stage, sizeof(stage)) == (int)sizeof(stage));
    }
    if (ok) {
      int8_t padStage[SAMPLER_NUM_6PAD_BTNS];
      memcpy(padStage, samplerPadKey[instIdx], sizeof(padStage));
      ok = (f.write(padStage, sizeof(padStage)) == (int)sizeof(padStage));
    }
    if (ok) {
      uint64_t randStage = samplerRandomMask[instIdx];
      ok = (f.write(&randStage, sizeof(randStage)) == (int)sizeof(randStage));
    }
    if (ok) {
      uint8_t chokeStage[SAMPLER_NUM_KEYS / 2];
      memcpy(chokeStage, samplerChokeNib[instIdx], sizeof(chokeStage));
      ok = (f.write(chokeStage, sizeof(chokeStage)) == (int)sizeof(chokeStage));
    }
    f.close();
    clipboardSamplerSrcSlot = ok ? -2 : -1;
  } else {
    clipboardSamplerSrcSlot = -1;
  }
}

FLASHMEM bool samplerAssignSample(int instIdx, int keyIdx, const char *fullOrRelPath) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  spillClipboardIfSlot(instIdx);
  invalidateCachedStreamsForKey(instIdx, keyIdx);
  if (!fullOrRelPath || !fullOrRelPath[0]) {
    samplerKeyDirIdx[instIdx][keyIdx] = 0xFFu;
    samplerFiles.clearKey(instIdx, keyIdx);
    samplerPopulatedMask[instIdx] &= ~(1ULL << keyIdx);
    samplerRandomMask[instIdx] &= ~(1ULL << keyIdx);
    uint8_t &cb = samplerChokeNib[instIdx][keyIdx >> 1];
    cb = (keyIdx & 1) ? (uint8_t)(cb & 0x0Fu) : (uint8_t)(cb & 0xF0u);
    freeKeyRandGroup(instIdx, keyIdx);
    return true;
  }

  const char *p = fullOrRelPath;
  if (strncasecmp(p, "/Capstan/SAMPLES/", SAMPLES_DIR_PREFIX_LEN) == 0 &&
      p[SAMPLES_DIR_PREFIX_LEN] != '\0') {
    p += SAMPLES_DIR_PREFIX_LEN;
  }

  uint8_t newDirIdx = 0xFFu;
  const char *baseName = p;
  const char *lastSlash = strrchr(p, '/');
  if (lastSlash) {
    char dirPart[SAMPLER_DIR_MAX];
    if (lastSlash == p) {
      snprintf(dirPart, sizeof(dirPart), "/");
    } else if (p[0] == '/') {
      size_t dLen = min((size_t)(lastSlash - p), sizeof(dirPart) - 1);
      memcpy(dirPart, p, dLen);
      dirPart[dLen] = '\0';
    } else {
      // Relative subfolder inside /Capstan/SAMPLES (e.g. "Drums/Kick.wav")
      size_t subLen = (size_t)(lastSlash - p);
      snprintf(dirPart, sizeof(dirPart), "%s/%.*s", SAMPLES_DIR, (int)subLen, p);
    }
    uint8_t dIdx = allocOrFindSamplerDir(dirPart);
    if (dIdx == SAMPLER_DIR_POOL_FULL) {
      uiShowToast("DIR POOL FULL");
      uiForceRedraw();
      return false;
    }
    newDirIdx = dIdx;
    baseName = lastSlash + 1;
  }
  if (!setKeyFileStr(instIdx, keyIdx, baseName)) {
    uiShowToast("FILE POOL FULL");
    uiForceRedraw();
    return false;
  }
  samplerKeyDirIdx[instIdx][keyIdx] = newDirIdx;
  if (getKeyFileStr(instIdx, keyIdx)[0] != '\0') {
    samplerPopulatedMask[instIdx] |= (1ULL << keyIdx);
    if ((samplerRandomMask[instIdx] & (1ULL << keyIdx)) != 0) {
      buildKeyRandGroup(instIdx, keyIdx);
    } else {
      freeKeyRandGroup(instIdx, keyIdx);
    }
  } else {
    samplerPopulatedMask[instIdx] &= ~(1ULL << keyIdx);
    freeKeyRandGroup(instIdx, keyIdx);
  }
  return true;
}

FLASHMEM void samplerClearKey(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return;
  spillClipboardIfSlot(instIdx);
  fmSynthNoteOff(instIdx, (uint8_t)(SAMPLER_BASE_NOTE + keyIdx));
  invalidateCachedStreamsForKey(instIdx, keyIdx);
  samplerKeyDirIdx[instIdx][keyIdx] = 0xFFu;
  samplerFiles.clearKey(instIdx, keyIdx);
  samplerPopulatedMask[instIdx] &= ~(1ULL << keyIdx);
  samplerRandomMask[instIdx] &= ~(1ULL << keyIdx);
  uint8_t &cb = samplerChokeNib[instIdx][keyIdx >> 1];
  cb = (keyIdx & 1) ? (uint8_t)(cb & 0x0Fu) : (uint8_t)(cb & 0xF0u);
  freeKeyRandGroup(instIdx, keyIdx);
}

FLASHMEM bool samplerCanDeleteKeySampleFile(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  if (!samplerHasSample(instIdx, keyIdx)) return false;
  if (isPresetEditSessionActive() && !isPresetEditSongMode()) return false;

  const char *song = currentSongName();
  if (!song || !song[0]) return false;

  char fullPath[SAMPLER_PATH_MAX] = {};
  resolveKeyFullPath(instIdx, keyIdx, fullPath, sizeof(fullPath));
  if (fullPath[0] == '\0') return false;

  char songPrefix[64];
  snprintf(songPrefix, sizeof(songPrefix), "%s/%s/", SONGS_DIR, song);
  return strncasecmp(fullPath, songPrefix, strlen(songPrefix)) == 0;
}

// Unassigns the key's sample (and any other key referencing the same file) and deletes the WAV file from SD.
// Only permitted for WAV files residing inside the active song folder (/Capstan/SONGS/<ActiveSong>/...).
// Returns: 1 = WAV file deleted from SD, 0 = file was already absent (key cleared), -1 = disallowed or SD delete error.
FLASHMEM int samplerDeleteKeySampleFile(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return -1;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return -1;
  if (!samplerHasSample(instIdx, keyIdx)) return 0;
  if (!samplerCanDeleteKeySampleFile(instIdx, keyIdx)) return -1;

  char fullPath[SAMPLER_PATH_MAX] = {};
  resolveKeyFullPath(instIdx, keyIdx, fullPath, sizeof(fullPath));
  if (fullPath[0] == '\0') {
    samplerClearKey(instIdx, keyIdx);
    samplerClearKey6Pad(instIdx, keyIdx);
    return 0;
  }

  char delDir[SAMPLER_DIR_MAX] = {};
  resolveKeyDirPath(instIdx, keyIdx, delDir, sizeof(delDir));

  wavPreviewStop();
  samplerStopAllStreams();

  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if (!samplerKeyMask(i)) continue;
    for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
      if (!samplerHasSample(i, k)) continue;
      char candPath[SAMPLER_PATH_MAX] = {};
      resolveKeyFullPath(i, k, candPath, sizeof(candPath));
      if (strcasecmp(candPath, fullPath) == 0) {
        samplerClearKey(i, k);
        if (i == instIdx && k == keyIdx) {
          samplerClearKey6Pad(i, k);
        }
      }
    }
  }

  if (!SD.sdfs.exists(fullPath)) {
    samplerRefreshDirRandomVariants(delDir);
    return 0;
  }
  bool removed = SD.sdfs.remove(fullPath);
  if (removed && SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }
  if (removed) {
    samplerRefreshDirRandomVariants(delDir);
  }
  return removed ? 1 : -1;
}

FLASHMEM const char *sampler6PadShortChar(int btnIdx) {
  if (btnIdx < 0 || btnIdx >= SAMPLER_NUM_6PAD_BTNS) return "";
  return SAMPLER_6PAD_SHORT_CHARS[btnIdx];
}

FLASHMEM bool sampler6PadIsShift(int btnIdx) {
  return btnIdx >= 6 && btnIdx < SAMPLER_NUM_6PAD_BTNS;
}

FLASHMEM int samplerGet6PadKey(int instIdx, int btnIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return -1;
  if (btnIdx < 0 || btnIdx >= SAMPLER_NUM_6PAD_BTNS) return -1;
  int k = (int)samplerPadKey[instIdx][btnIdx];
  return (k >= 0 && k < SAMPLER_NUM_KEYS) ? k : -1;
}

FLASHMEM int samplerGetKey6PadBtn(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return -1;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return -1;
  for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
    if ((int)samplerPadKey[instIdx][b] == keyIdx) return b;
  }
  return -1;
}

FLASHMEM void samplerSet6PadKey(int instIdx, int btnIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  if (btnIdx < 0 || btnIdx >= SAMPLER_NUM_6PAD_BTNS) return;
  spillClipboardIfSlot(instIdx);
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) {
    samplerPadKey[instIdx][btnIdx] = -1;
    return;
  }
  for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
    if ((int)samplerPadKey[instIdx][b] == keyIdx) {
      samplerPadKey[instIdx][b] = -1;
    }
  }
  samplerPadKey[instIdx][btnIdx] = (int8_t)keyIdx;
}

FLASHMEM bool samplerClearKey6Pad(int instIdx, int keyIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return false;
  bool cleared = false;
  for (int b = 0; b < SAMPLER_NUM_6PAD_BTNS; b++) {
    if ((int)samplerPadKey[instIdx][b] == keyIdx) {
      if (!cleared) {
        spillClipboardIfSlot(instIdx);
        cleared = true;
      }
      samplerPadKey[instIdx][b] = -1;
    }
  }
  return cleared;
}

uint8_t samplerGetKeyChokeGroup(int instIdx, int keyIdx) {
  if ((unsigned)instIdx >= (unsigned)NUM_INSTRUMENTS || (unsigned)keyIdx >= (unsigned)SAMPLER_NUM_KEYS) {
    return 0u;
  }
  uint8_t b = samplerChokeNib[instIdx][keyIdx >> 1];
  uint8_t g = (keyIdx & 1) ? (uint8_t)((b >> 4) & 0x0Fu) : (uint8_t)(b & 0x0Fu);
  return (g <= SAMPLER_MAX_CHOKE_GROUP) ? g : 0u;
}

FLASHMEM void samplerSetKeyChokeGroup(int instIdx, int keyIdx, uint8_t group) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  if (keyIdx < 0 || keyIdx >= SAMPLER_NUM_KEYS) return;
  spillClipboardIfSlot(instIdx);
  uint8_t g = (group <= SAMPLER_MAX_CHOKE_GROUP) ? group : 0u;
  uint8_t &b = samplerChokeNib[instIdx][keyIdx >> 1];
  if (keyIdx & 1) {
    b = (uint8_t)((b & 0x0Fu) | (g << 4));
  } else {
    b = (uint8_t)((b & 0xF0u) | g);
  }
}

FLASHMEM void samplerRemoveClipboardFile() {
  if (clipboardSamplerSrcSlot == -2) {
    clipboardSamplerSrcSlot = -1;
  }
  if (SD.sdfs.card() && SD.sdfs.exists(CLIP_SAMPLER_PATH)) {
    SD.sdfs.remove(CLIP_SAMPLER_PATH);
  }
}

FLASHMEM void samplerResetAll() {
  instPreviewSetSamplerBrowserModal(false);
  browserOpen = false;
  invalidateCachedStreamsForKey(-1, -1);
  memset(samplerDirs, 0, sizeof(samplerDirs));
  memset(samplerKeyDirIdx, 0xFF, sizeof(samplerKeyDirIdx));
  samplerFiles.clearAll();
  memset(samplerPopulatedMask, 0, sizeof(samplerPopulatedMask));
  memset(samplerPadKey, 0xFF, sizeof(samplerPadKey));
  memset(samplerChokeNib, 0, sizeof(samplerChokeNib));
  resetAllRandGroups();
  clipboardSamplerSrcSlot = -1;
  samplerRemoveClipboardFile();
}

FLASHMEM void samplerClearSlot(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  spillClipboardIfSlot(instIdx);
  invalidateCachedStreamsForKey(instIdx, -1);
  freeSlotRandGroups(instIdx);
  memset(samplerKeyDirIdx[instIdx], 0xFF, sizeof(samplerKeyDirIdx[instIdx]));
  samplerFiles.clearSlot(instIdx);
  samplerPopulatedMask[instIdx] = 0;
  samplerRandomMask[instIdx] = 0;
  memset(samplerPadKey[instIdx], 0xFF, sizeof(samplerPadKey[instIdx]));
  memset(samplerChokeNib[instIdx], 0, sizeof(samplerChokeNib[instIdx]));
}

FLASHMEM void samplerCopySlot(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  samplerRemoveClipboardFile();
  clipboardSamplerSrcSlot = ((InstType)fmSynthPatch(instIdx).type == InstType::Sampler)
      ? (int8_t)instIdx
      : (int8_t)-1;
}

FLASHMEM void samplerPasteSlot(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  invalidateCachedStreamsForKey(instIdx, -1);
  freeSlotRandGroups(instIdx);
  if (clipboardSamplerSrcSlot >= 0 && clipboardSamplerSrcSlot < NUM_INSTRUMENTS) {
    if (clipboardSamplerSrcSlot != instIdx) {
      memcpy(samplerKeyDirIdx[instIdx], samplerKeyDirIdx[clipboardSamplerSrcSlot], sizeof(samplerKeyDirIdx[instIdx]));
      samplerFiles.copySlot(instIdx, clipboardSamplerSrcSlot);
      samplerPopulatedMask[instIdx] = samplerPopulatedMask[clipboardSamplerSrcSlot];
      samplerRandomMask[instIdx] = samplerRandomMask[clipboardSamplerSrcSlot];
      memcpy(samplerPadKey[instIdx], samplerPadKey[clipboardSamplerSrcSlot], sizeof(samplerPadKey[instIdx]));
      memcpy(samplerChokeNib[instIdx], samplerChokeNib[clipboardSamplerSrcSlot], sizeof(samplerChokeNib[instIdx]));
    }
    rebuildSlotRandGroups(instIdx);
  } else if (clipboardSamplerSrcSlot == -2) {
    memset(samplerKeyDirIdx[instIdx], 0xFF, sizeof(samplerKeyDirIdx[instIdx]));
    samplerFiles.clearSlot(instIdx);
    memset(samplerPadKey[instIdx], 0xFF, sizeof(samplerPadKey[instIdx]));
    memset(samplerChokeNib[instIdx], 0, sizeof(samplerChokeNib[instIdx]));
    samplerRandomMask[instIdx] = 0;
    bool filePoolOverflow = false;
    FsFile f = SD.sdfs.open(CLIP_SAMPLER_PATH, O_RDONLY);
    if (f.isOpen()) {
      f.read(samplerKeyDirIdx[instIdx], SAMPLER_NUM_KEYS);
      for (int k = 0; k < SAMPLER_NUM_KEYS; k += 4) {
        char stage[4][SAMPLER_FILE_MAX] = {};
        if (f.read(stage, sizeof(stage)) == (int)sizeof(stage)) {
          for (int sub = 0; sub < 4 && (k + sub) < SAMPLER_NUM_KEYS; sub++) {
            stage[sub][SAMPLER_FILE_MAX - 1] = '\0';
            if (stage[sub][0] == '\0') {
              samplerKeyDirIdx[instIdx][k + sub] = 0xFFu;
              samplerFiles.clearKey(instIdx, k + sub);
            } else if (!setKeyFileStr(instIdx, k + sub, stage[sub])) {
              filePoolOverflow = true;
              samplerKeyDirIdx[instIdx][k + sub] = 0xFFu;
              samplerFiles.clearKey(instIdx, k + sub);
            }
          }
        }
      }
      int8_t padStage[SAMPLER_NUM_6PAD_BTNS];
      if (f.read(padStage, sizeof(padStage)) == (int)sizeof(padStage)) {
        memcpy(samplerPadKey[instIdx], padStage, sizeof(padStage));
      }
      uint64_t randStage = 0;
      if (f.read(&randStage, sizeof(randStage)) == (int)sizeof(randStage)) {
        samplerRandomMask[instIdx] = randStage;
      }
      uint8_t chokeStage[SAMPLER_NUM_KEYS / 2];
      if (f.read(chokeStage, sizeof(chokeStage)) == (int)sizeof(chokeStage)) {
        memcpy(samplerChokeNib[instIdx], chokeStage, sizeof(chokeStage));
      }
      f.close();
    }
    rebuildSamplerSlotMask(instIdx);
    samplerRandomMask[instIdx] &= samplerPopulatedMask[instIdx];
    rebuildSlotRandGroups(instIdx);
    if (filePoolOverflow) {
      uiShowToast("FILE POOL FULL");
      uiForceRedraw();
    }
  } else {
    memset(samplerKeyDirIdx[instIdx], 0xFF, sizeof(samplerKeyDirIdx[instIdx]));
    samplerFiles.clearSlot(instIdx);
    samplerPopulatedMask[instIdx] = 0;
    samplerRandomMask[instIdx] = 0;
    memset(samplerPadKey[instIdx], 0xFF, sizeof(samplerPadKey[instIdx]));
    memset(samplerChokeNib[instIdx], 0, sizeof(samplerChokeNib[instIdx]));
  }
}

FLASHMEM void samplerRemapSongFolder(const char *oldSongName, const char *newSongName) {
  if (!oldSongName || !oldSongName[0] || !newSongName || !newSongName[0]) return;
  if (strcasecmp(oldSongName, newSongName) == 0) return;
  char oldPrefix[64], newPrefix[64];
  snprintf(oldPrefix, sizeof(oldPrefix), "%s/%s/", SONGS_DIR, oldSongName);
  snprintf(newPrefix, sizeof(newPrefix), "%s/%s/", SONGS_DIR, newSongName);
  size_t oldLen = strlen(oldPrefix);
  size_t newLen = strlen(newPrefix);
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (strncasecmp(samplerDirs[d], oldPrefix, oldLen) == 0) {
      char tail[SAMPLER_DIR_MAX];
      snprintf(tail, sizeof(tail), "%s", samplerDirs[d] + oldLen);
      size_t maxTail = (newLen < (size_t)(SAMPLER_DIR_MAX - 1)) ? ((size_t)(SAMPLER_DIR_MAX - 1) - newLen) : 0;
      snprintf(samplerDirs[d], SAMPLER_DIR_MAX, "%.*s%.*s", (int)newLen, newPrefix, (int)maxTail, tail);
    }
  }
  invalidateCachedStreamsForKey(-1, -1);
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    rebuildSlotRandGroups(i);
  }
}

FLASHMEM static bool ensureDirectoryTree(const char *dirPath) {
  if (!dirPath || dirPath[0] != '/') return false;
  if (SD.sdfs.exists(dirPath)) return true;
  char partial[SAMPLER_DIR_MAX];
  size_t len = strlen(dirPath);
  if (len >= sizeof(partial)) return false;
  for (size_t i = 1; i <= len; i++) {
    if (dirPath[i] == '/' || dirPath[i] == '\0') {
      memcpy(partial, dirPath, i);
      partial[i] = '\0';
      if (partial[0] != '\0' && strcmp(partial, "/") != 0 && !SD.sdfs.exists(partial)) {
        if (!SD.sdfs.mkdir(partial)) return false;
      }
    }
  }
  return SD.sdfs.exists(dirPath);
}

FLASHMEM static bool copySampleFileChunked(const char *srcPath, const char *dstPath) {
  if (!srcPath || !dstPath || !srcPath[0] || !dstPath[0]) return false;
  if (strcasecmp(srcPath, dstPath) == 0) return true;
  FsFile src = SD.sdfs.open(srcPath, O_RDONLY);
  if (!src.isOpen()) return false;
  FsFile dst = SD.sdfs.open(dstPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!dst.isOpen()) {
    src.close();
    return false;
  }
  uint8_t *buf = reinterpret_cast<uint8_t *>(storageSharedChunkBuf());
  constexpr size_t COPY_BUF_BYTES = CHUNK_FRAMES * sizeof(uint32_t);
  uint64_t rem = src.fileSize();
  bool ok = true;
  while (rem > 0) {
    size_t want = (size_t)min(rem, (uint64_t)COPY_BUF_BYTES);
    int rd = src.read(buf, want);
    if (rd <= 0) {
      ok = false;
      break;
    }
    if (dst.write(buf, (size_t)rd) != (size_t)rd) {
      ok = false;
      break;
    }
    rem -= (uint64_t)rd;
    keepStreaming();
  }
  if (ok) {
    dst.truncate();
    dst.sync();
  }
  dst.close();
  src.close();
  if (!ok && SD.sdfs.exists(dstPath)) {
    SD.sdfs.remove(dstPath);
  }
  return ok;
}

FLASHMEM static bool isPresetWavNameClaimed(int instIdx, uint64_t claimedMask, const char *cand) {
  for (int m = 0; m < SAMPLER_NUM_KEYS; m++) {
    if ((claimedMask & (1ULL << m)) && strcasecmp(getKeyFileStr(instIdx, m), cand) == 0) {
      return true;
    }
  }
  return false;
}

FLASHMEM static void pickUniquePresetWavName(int instIdx, uint64_t claimedMask,
                                             const char *srcBase, int keyIdx, char *outName) {
  snprintf(outName, SAMPLER_FILE_MAX, "%s", srcBase);
  if (!isPresetWavNameClaimed(instIdx, claimedMask, outName)) return;

  const char *dot = strrchr(srcBase, '.');
  char ext[8] = ".wav";
  size_t stemLen = strlen(srcBase);
  if (dot && dot != srcBase && strlen(dot) < sizeof(ext)) {
    snprintf(ext, sizeof(ext), "%s", dot);
    stemLen = (size_t)(dot - srcBase);
  }
  char stem[SAMPLER_FILE_MAX] = {};
  size_t copyStem = min(stemLen, sizeof(stem) - 1);
  memcpy(stem, srcBase, copyStem);
  stem[copyStem] = '\0';

  const char *note = samplerKeyNoteName(keyIdx);
  size_t extLen = strlen(ext);
  size_t noteLen = strlen(note);
  size_t maxStemNote = (1 + noteLen + extLen < (size_t)(SAMPLER_FILE_MAX - 1))
                           ? ((size_t)(SAMPLER_FILE_MAX - 1) - 1 - noteLen - extLen)
                           : 1;
  snprintf(outName, SAMPLER_FILE_MAX, "%.*s_%s%s", (int)maxStemNote, stem, note, ext);
  if (!isPresetWavNameClaimed(instIdx, claimedMask, outName)) return;

  for (int n = 2; n <= 99; n++) {
    char suf[8];
    snprintf(suf, sizeof(suf), "_%d", n);
    size_t sufLen = strlen(suf);
    size_t maxStemN = (sufLen + extLen < (size_t)(SAMPLER_FILE_MAX - 1))
                          ? ((size_t)(SAMPLER_FILE_MAX - 1) - sufLen - extLen)
                          : 1;
    snprintf(outName, SAMPLER_FILE_MAX, "%.*s%s%s", (int)maxStemN, stem, suf, ext);
    if (!isPresetWavNameClaimed(instIdx, claimedMask, outName)) return;
  }
}

FLASHMEM void samplerRemovePresetSampleDir(const char *sampleDir) {
  if (!sampleDir || !sampleDir[0]) return;
  samplerInvalidateAllStreams();
  if (!SD.sdfs.exists(sampleDir)) return;
  FsFile dir = SD.sdfs.open(sampleDir, O_RDONLY);
  if (dir.isOpen()) {
    if (dir.isDir()) {
      FsFile ent;
      while (ent.openNext(&dir, O_RDONLY)) {
        bool isSub = ent.isDir();
        char fName[96] = {};
        ent.getName(fName, sizeof(fName));
        ent.close();
        if (!isSub && fName[0] != '\0' && strcmp(fName, ".") != 0 && strcmp(fName, "..") != 0) {
          char fPath[192];
          snprintf(fPath, sizeof(fPath), "%s/%s", sampleDir, fName);
          SD.sdfs.remove(fPath);
        }
        keepStreaming();
      }
    }
    dir.close();
  }
  SD.sdfs.rmdir(sampleDir);
}

FLASHMEM void samplerMigratePresetSampleDir(int instIdx, const char *oldSampleDir, const char *newSampleDir) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  if (!oldSampleDir || !oldSampleDir[0] || !newSampleDir || !newSampleDir[0]) return;
  if (strcasecmp(oldSampleDir, newSampleDir) == 0) return;

  samplerInvalidateAllStreams();
  if (!SD.sdfs.exists(oldSampleDir) || SD.sdfs.exists(newSampleDir)) {
    return;
  }

  char parentDir[SAMPLER_DIR_MAX];
  snprintf(parentDir, sizeof(parentDir), "%s", newSampleDir);
  char *lastSlash = strrchr(parentDir, '/');
  if (lastSlash && lastSlash != parentDir) {
    *lastSlash = '\0';
    ensureDirectoryTree(parentDir);
  }

  if (!SD.sdfs.rename(oldSampleDir, newSampleDir)) {
    return;
  }

  spillClipboardIfSlot(instIdx);
  int oldSlot = -1;
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (samplerDirs[d][0] != '\0' && strcasecmp(samplerDirs[d], oldSampleDir) == 0) {
      oldSlot = d;
      break;
    }
  }

  if (oldSlot >= 0) {
    bool sharedWithOtherSlot = false;
    for (int i = 0; i < NUM_INSTRUMENTS && !sharedWithOtherSlot; i++) {
      if (i == instIdx) continue;
      uint64_t m = samplerPopulatedMask[i];
      if (!m) continue;
      for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
        if ((m & (1ULL << k)) && samplerKeyDirIdx[i][k] == (uint8_t)oldSlot) {
          sharedWithOtherSlot = true;
          break;
        }
      }
    }
    if (!sharedWithOtherSlot) {
      snprintf(samplerDirs[oldSlot], SAMPLER_DIR_MAX, "%s", newSampleDir);
    } else {
      uint8_t newSlot = allocOrFindSamplerDir(newSampleDir);
      if (newSlot < NUM_SAMPLER_DIRS) {
        uint64_t m = samplerPopulatedMask[instIdx];
        for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
          if ((m & (1ULL << k)) && samplerKeyDirIdx[instIdx][k] == (uint8_t)oldSlot) {
            samplerKeyDirIdx[instIdx][k] = newSlot;
          }
        }
      }
    }
  }
  rebuildSlotRandGroups(instIdx);
}

FLASHMEM bool samplerCollectAndPrunePresetSamples(int instIdx, const char *targetSampleDir) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || !targetSampleDir || !targetSampleDir[0]) {
    return false;
  }
  samplerInvalidateAllStreams();

  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler ||
      samplerPopulatedMask[instIdx] == 0) {
    samplerRemovePresetSampleDir(targetSampleDir);
    return true;
  }

  if (!ensureDirectoryTree(targetSampleDir)) {
    return false;
  }
  spillClipboardIfSlot(instIdx);

  const uint64_t popMask = samplerPopulatedMask[instIdx];
  const size_t targetDirLen = strlen(targetSampleDir);
  uint64_t doneMask = 0;

  // Pass 1: Claim keys already pointing directly inside targetSampleDir
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    if (!(popMask & (1ULL << k))) continue;
    char srcPath[SAMPLER_PATH_MAX];
    resolveKeyFullPath(instIdx, k, srcPath, sizeof(srcPath));
    if (strncasecmp(srcPath, targetSampleDir, targetDirLen) == 0 &&
        srcPath[targetDirLen] == '/' &&
        srcPath[targetDirLen + 1] != '\0' &&
        strchr(srcPath + targetDirLen + 1, '/') == nullptr) {
      char baseCopy[SAMPLER_FILE_MAX];
      snprintf(baseCopy, sizeof(baseCopy), "%s", srcPath + targetDirLen + 1);
      if (!setKeyFileStr(instIdx, k, baseCopy)) {
        uiShowToast("FILE POOL FULL");
        uiForceRedraw();
        return false;
      }
      doneMask |= (1ULL << k);
    }
  }

  // Pass 2: Copy external keys into targetSampleDir, deduplicating identical source files
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    if (!(popMask & (1ULL << k)) || (doneMask & (1ULL << k))) continue;
    char srcPath[SAMPLER_PATH_MAX];
    resolveKeyFullPath(instIdx, k, srcPath, sizeof(srcPath));
    const char *slash = strrchr(srcPath, '/');
    const char *srcBase = slash ? (slash + 1) : srcPath;
    if (!srcBase[0]) continue;

    char dstName[SAMPLER_FILE_MAX];
    pickUniquePresetWavName(instIdx, doneMask, srcBase, k, dstName);

    char dstPath[SAMPLER_PATH_MAX];
    snprintf(dstPath, sizeof(dstPath), "%s/%s", targetSampleDir, dstName);

    if (SD.sdfs.exists(srcPath)) {
      if (!copySampleFileChunked(srcPath, dstPath)) {
        return false;
      }
      // Also collect matching "<stem>*.wav" sibling takes when RANDOMIZE is enabled on this key
      if ((samplerRandomMask[instIdx] & (1ULL << k)) != 0 &&
          slash != nullptr && strcasecmp(srcBase, dstName) == 0 && hasWavExtension(srcBase)) {
        char srcDirPath[SAMPLER_DIR_MAX];
        size_t sDirLen = (slash == srcPath) ? 1u : min((size_t)(slash - srcPath), sizeof(srcDirPath) - 1u);
        memcpy(srcDirPath, srcPath, sDirLen);
        srcDirPath[sDirLen] = '\0';
        if (strcasecmp(srcDirPath, targetSampleDir) != 0) {
          FsFile sDir = SD.sdfs.open(srcDirPath, O_RDONLY);
          if (sDir.isOpen() && sDir.isDir()) {
            int sibCopied = 0;
            FsFile sibEnt;
            while (sibCopied < SAMPLER_MAX_KEY_VARIANTS && sibEnt.openNext(&sDir, O_RDONLY)) {
              bool isSub = sibEnt.isDir();
              bool isHid = sibEnt.isHidden();
              char sibName[SAMPLER_FILE_MAX] = {};
              if (!isSub && !isHid) {
                sibEnt.getName(sibName, sizeof(sibName));
              }
              sibEnt.close();
              if (!isSub && !isHid && sibName[0] != '\0' && sibName[0] != '.' &&
                  strcasecmp(sibName, srcBase) != 0 &&
                  matchesStrictRandomWavStem(srcBase, sibName) &&
                  !isPresetWavNameClaimed(instIdx, doneMask, sibName)) {
                char sibSrc[SAMPLER_PATH_MAX];
                char sibDst[SAMPLER_PATH_MAX];
                if (strcmp(srcDirPath, "/") == 0) {
                  snprintf(sibSrc, sizeof(sibSrc), "/%s", sibName);
                } else {
                  snprintf(sibSrc, sizeof(sibSrc), "%s/%s", srcDirPath, sibName);
                }
                snprintf(sibDst, sizeof(sibDst), "%s/%s", targetSampleDir, sibName);
                if (copySampleFileChunked(sibSrc, sibDst)) {
                  sibCopied++;
                }
              }
              keepStreaming();
            }
          }
          if (sDir.isOpen()) sDir.close();
        }
      }
    } else if (SD.sdfs.exists(dstPath)) {
      SD.sdfs.remove(dstPath);
    }

    for (int j = k + 1; j < SAMPLER_NUM_KEYS; j++) {
      if (!(popMask & (1ULL << j)) || (doneMask & (1ULL << j))) continue;
      char otherSrc[SAMPLER_PATH_MAX];
      resolveKeyFullPath(instIdx, j, otherSrc, sizeof(otherSrc));
      if (strcasecmp(otherSrc, srcPath) == 0) {
        if (!setKeyFileStr(instIdx, j, dstName)) {
          uiShowToast("FILE POOL FULL");
          uiForceRedraw();
          return false;
        }
        doneMask |= (1ULL << j);
      }
    }
    if (!setKeyFileStr(instIdx, k, dstName)) {
      uiShowToast("FILE POOL FULL");
      uiForceRedraw();
      return false;
    }
    doneMask |= (1ULL << k);
  }

  // Reclaim any samplerDirs[] slots exclusively owned by instIdx before binding targetSampleDir
  memset(samplerKeyDirIdx[instIdx], 0xFF, sizeof(samplerKeyDirIdx[instIdx]));
  uint8_t dSlot = allocOrFindSamplerDir(targetSampleDir);
  if (dSlot == SAMPLER_DIR_POOL_FULL) {
    uiShowToast("DIR POOL FULL");
    uiForceRedraw();
    return false;
  }
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    if (popMask & (1ULL << k)) {
      samplerKeyDirIdx[instIdx][k] = dSlot;
    }
  }
  rebuildSamplerSlotMask(instIdx);

  // Prune any WAV files in targetSampleDir no longer referenced by any key of this preset
  FsFile dir = SD.sdfs.open(targetSampleDir, O_RDONLY);
  if (dir.isOpen()) {
    if (dir.isDir()) {
      FsFile ent;
      while (ent.openNext(&dir, O_RDONLY)) {
        bool isSub = ent.isDir();
        char fName[96] = {};
        ent.getName(fName, sizeof(fName));
        ent.close();
        if (!isSub && fName[0] != '\0' && strcmp(fName, ".") != 0 && strcmp(fName, "..") != 0) {
          bool referenced = false;
          for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
            if (!(popMask & (1ULL << k))) continue;
            const char *kf = getKeyFileStr(instIdx, k);
            if (strcasecmp(kf, fName) == 0) {
              referenced = true;
              break;
            }
            if ((samplerRandomMask[instIdx] & (1ULL << k)) != 0 &&
                matchesStrictRandomWavStem(kf, fName)) {
              referenced = true;
              break;
            }
          }
          if (!referenced) {
            char fPath[192];
            snprintf(fPath, sizeof(fPath), "%s/%s", targetSampleDir, fName);
            SD.sdfs.remove(fPath);
          }
        }
        keepStreaming();
      }
    }
    dir.close();
  }
  rebuildSlotRandGroups(instIdx);
  return true;
}

// ============================================================================
// SD Card Persistence (Appended to INST.DAT and .FMI via RAM1 Buffers)
// ============================================================================
struct DiskSamplerHeader {
  char magic[4];    // "SMP2" (or legacy "SMP1")
  uint16_t version; // 2 (or 1)
  uint16_t slotMask;
};

struct DiskSamplerSlotV2 {
  uint8_t slotIdx;
  uint8_t numKeys;
  uint8_t dirIdx[SAMPLER_NUM_KEYS];
  char files[SAMPLER_NUM_KEYS][SAMPLER_FILE_MAX];
};

struct LegacyDiskSamplerSlotV1 {
  uint8_t slotIdx;
  uint8_t numKeys;
  uint16_t reserved;
  char paths[18][24];
};

FLASHMEM bool samplerSaveSongData(FsFile &f) {
  if (!f.isOpen()) return false;
  uint16_t mask = 0;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((InstType)fmSynthPatch(i).type == InstType::Sampler) {
      mask |= (uint16_t)(1u << i);
    }
  }
  if (mask == 0) return true;

  DiskSamplerHeader hdr{};
  memcpy(hdr.magic, "SMP2", 4);
  hdr.version = 2;
  hdr.slotMask = mask;
  if (f.write(&hdr, sizeof(hdr)) != (int)sizeof(hdr)) return false;

  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (f.write(samplerDirs[d], SAMPLER_DIR_MAX) != SAMPLER_DIR_MAX) return false;
  }

  char (*stageFiles)[SAMPLER_FILE_MAX] = reinterpret_cast<char (*)[SAMPLER_FILE_MAX]>(storageSharedChunkBuf());
  constexpr int SLOT_FILES_BYTES = SAMPLER_NUM_KEYS * SAMPLER_FILE_MAX;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if (!(mask & (1u << i))) continue;
    uint8_t slotHdr[2] = { (uint8_t)i, (uint8_t)SAMPLER_NUM_KEYS };
    if (f.write(slotHdr, 2) != 2) return false;
    if (f.write(samplerKeyDirIdx[i], SAMPLER_NUM_KEYS) != SAMPLER_NUM_KEYS) return false;
    memset(stageFiles, 0, SLOT_FILES_BYTES);
    for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
      snprintf(stageFiles[k], SAMPLER_FILE_MAX, "%s", getKeyFileStr(i, k));
    }
    if (f.write(stageFiles, SLOT_FILES_BYTES) != SLOT_FILES_BYTES) return false;
  }
  return true;
}

FLASHMEM bool samplerLoadSongData(FsFile &f) {
  invalidateCachedStreamsForKey(-1, -1);
  memset(samplerDirs, 0, sizeof(samplerDirs));
  memset(samplerKeyDirIdx, 0xFF, sizeof(samplerKeyDirIdx));
  samplerFiles.clearAll();
  memset(samplerPopulatedMask, 0, sizeof(samplerPopulatedMask));
  memset(samplerPadKey, 0xFF, sizeof(samplerPadKey));
  resetAllRandGroups();
  if (!f.isOpen()) return false;

  uint64_t startPos = f.curPosition();
  DiskSamplerHeader hdr{};
  int rd = f.read(&hdr, sizeof(hdr));
  if (rd != (int)sizeof(hdr)) {
    return true; // Songs without sampler extension are valid
  }

  if (memcmp(hdr.magic, "SMP2", 4) == 0 && hdr.version == 2) {
    for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
      if (f.read(samplerDirs[d], SAMPLER_DIR_MAX) != SAMPLER_DIR_MAX) return true;
      samplerDirs[d][SAMPLER_DIR_MAX - 1] = '\0';
    }
    bool filePoolOverflow = false;
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      if (!(hdr.slotMask & (1u << i))) continue;
      uint8_t slotHdr[2] = {};
      if (f.read(slotHdr, 2) != 2) break;
      int dstIdx = (int)slotHdr[0];
      int fileKeys = (int)slotHdr[1];
      if (fileKeys <= 0 || fileKeys > SAMPLER_NUM_KEYS) break;

      uint8_t tmpDir[SAMPLER_NUM_KEYS];
      if (f.read(tmpDir, fileKeys) != fileKeys) break;

      char (*tmpFiles)[SAMPLER_FILE_MAX] = reinterpret_cast<char (*)[SAMPLER_FILE_MAX]>(storageSharedChunkBuf());
      int filesBytes = fileKeys * SAMPLER_FILE_MAX;
      if (f.read(tmpFiles, filesBytes) != filesBytes) break;

      if (dstIdx >= 0 && dstIdx < NUM_INSTRUMENTS) {
        int keyBase = (fileKeys == 18) ? 12 : 0; // Map legacy 18-key (C4..F5) slots to C4..F5
        for (int k = 0; k < fileKeys && (keyBase + k) < SAMPLER_NUM_KEYS; k++) {
          tmpFiles[k][SAMPLER_FILE_MAX - 1] = '\0';
          int dstK = keyBase + k;
          if (tmpFiles[k][0] == '\0') {
            samplerKeyDirIdx[dstIdx][dstK] = 0xFFu;
            samplerFiles.clearKey(dstIdx, dstK);
          } else if (!setKeyFileStr(dstIdx, dstK, tmpFiles[k])) {
            filePoolOverflow = true;
            samplerKeyDirIdx[dstIdx][dstK] = 0xFFu;
            samplerFiles.clearKey(dstIdx, dstK);
          } else {
            samplerKeyDirIdx[dstIdx][dstK] = tmpDir[k];
          }
        }
        rebuildSamplerSlotMask(dstIdx);
      }
    }
    if (filePoolOverflow) {
      uiShowToast("FILE POOL FULL");
      uiForceRedraw();
    }
    return true;
  }

  if (memcmp(hdr.magic, "SMP1", 4) == 0 && hdr.version == 1) {
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      if (!(hdr.slotMask & (1u << i))) continue;
      LegacyDiskSamplerSlotV1 slotBuf{};
      if (f.read(&slotBuf, sizeof(slotBuf)) != (int)sizeof(slotBuf)) break;
      int dstIdx = (int)slotBuf.slotIdx;
      if (dstIdx >= 0 && dstIdx < NUM_INSTRUMENTS) {
        int nKeys = min((int)slotBuf.numKeys, 18);
        for (int k = 0; k < nKeys; k++) {
          slotBuf.paths[k][23] = '\0';
          samplerAssignSample(dstIdx, 12 + k, slotBuf.paths[k]);
        }
      }
    }
    return true;
  }

  f.seekSet(startPos);
  return true;
}

FLASHMEM bool samplerSaveSingleInstData(FsFile &f, int instIdx) {
  if (!f.isOpen() || instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  uint8_t slotHdr[2] = { (uint8_t)instIdx, (uint8_t)SAMPLER_NUM_KEYS };
  if (f.write(slotHdr, 2) != 2) return false;
  if (f.write(samplerKeyDirIdx[instIdx], SAMPLER_NUM_KEYS) != SAMPLER_NUM_KEYS) return false;
  char (*stageFiles)[SAMPLER_FILE_MAX] = reinterpret_cast<char (*)[SAMPLER_FILE_MAX]>(storageSharedChunkBuf());
  constexpr int SLOT_FILES_BYTES = SAMPLER_NUM_KEYS * SAMPLER_FILE_MAX;
  memset(stageFiles, 0, SLOT_FILES_BYTES);
  for (int k = 0; k < SAMPLER_NUM_KEYS; k++) {
    snprintf(stageFiles[k], SAMPLER_FILE_MAX, "%s", getKeyFileStr(instIdx, k));
  }
  if (f.write(stageFiles, SLOT_FILES_BYTES) != SLOT_FILES_BYTES) return false;

  char dirMagic[4] = { 'S', 'M', 'D', '2' };
  if (f.write(dirMagic, sizeof(dirMagic)) != (int)sizeof(dirMagic)) return false;
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    if (f.write(samplerDirs[d], SAMPLER_DIR_MAX) != SAMPLER_DIR_MAX) return false;
  }
  return true;
}

FLASHMEM bool samplerLoadSingleInstData(FsFile &f, int instIdx, const char *fmiPath) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  samplerClearSlot(instIdx);
  if (!f.isOpen()) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  char fmiSongName[MAX_SONG_NAME_LEN + 1] = {};
  const size_t songsPfxLen = strlen(SONGS_DIR);
  if (fmiPath && strncasecmp(fmiPath, SONGS_DIR, songsPfxLen) == 0 && fmiPath[songsPfxLen] == '/') {
    const char *songStart = fmiPath + songsPfxLen + 1;
    const char *songSlash = strchr(songStart, '/');
    if (songSlash && strncasecmp(songSlash, "/INSTRUMENTS/", 13) == 0) {
      size_t sLen = (size_t)(songSlash - songStart);
      if (sLen > 0 && sLen <= MAX_SONG_NAME_LEN) {
        memcpy(fmiSongName, songStart, sLen);
        fmiSongName[sLen] = '\0';
      }
    }
  }

  uint8_t slotHdr[2] = {};
  if (f.read(slotHdr, 2) != 2) return true;
  int fileKeys = (int)slotHdr[1];
  if (fileKeys <= 0 || fileKeys > SAMPLER_NUM_KEYS) return true;

  uint8_t tmpDir[SAMPLER_NUM_KEYS];
  if (f.read(tmpDir, fileKeys) != fileKeys) return true;

  char (*tmpFiles)[SAMPLER_FILE_MAX] = reinterpret_cast<char (*)[SAMPLER_FILE_MAX]>(storageSharedChunkBuf());
  int filesBytes = fileKeys * SAMPLER_FILE_MAX;
  if (f.read(tmpFiles, filesBytes) != filesBytes) return true;

  uint8_t dirRemap[NUM_SAMPLER_DIRS];
  for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
    dirRemap[d] = (uint8_t)d;
  }
  uint64_t dirMagicPos = f.curPosition();
  char dirMagic[4] = {};
  int rdMagic = f.read(dirMagic, sizeof(dirMagic));
  if (rdMagic == (int)sizeof(dirMagic) && memcmp(dirMagic, "SMD2", 4) == 0) {
    for (int d = 0; d < NUM_SAMPLER_DIRS; d++) {
      char dirBuf[SAMPLER_DIR_MAX] = {};
      if (f.read(dirBuf, sizeof(dirBuf)) != (int)sizeof(dirBuf)) break;
      dirBuf[SAMPLER_DIR_MAX - 1] = '\0';
      bool usedDir = false;
      for (int k = 0; k < fileKeys; k++) {
        if (tmpFiles[k][0] != '\0' && tmpDir[k] == (uint8_t)d) {
          usedDir = true;
          break;
        }
      }
      if (usedDir && fmiSongName[0] != '\0' &&
          strncasecmp(dirBuf, SONGS_DIR, songsPfxLen) == 0 && dirBuf[songsPfxLen] == '/') {
        const char *tail = strchr(dirBuf + songsPfxLen + 1, '/');
        if (tail) {
          char candDir[SAMPLER_DIR_MAX];
          snprintf(candDir, sizeof(candDir), "%s/%s%s", SONGS_DIR, fmiSongName, tail);
          if (strcasecmp(dirBuf, candDir) != 0 && SD.sdfs.exists(candDir)) {
            snprintf(dirBuf, sizeof(dirBuf), "%s", candDir);
          }
        }
      }
      dirRemap[d] = (usedDir && dirBuf[0] != '\0') ? allocOrFindSamplerDir(dirBuf) : 0xFFu;
    }
  } else if (rdMagic > 0) {
    f.seekSet(dirMagicPos);
  }

  int keyBase = (fileKeys == 18) ? 12 : 0; // Map legacy 18-key (C4..F5) presets to C4..F5
  bool dirPoolOverflow = false;
  bool filePoolOverflow = false;
  for (int k = 0; k < fileKeys && (keyBase + k) < SAMPLER_NUM_KEYS; k++) {
    tmpFiles[k][SAMPLER_FILE_MAX - 1] = '\0';
    int dstK = keyBase + k;
    if (tmpFiles[k][0] == '\0') {
      samplerKeyDirIdx[instIdx][dstK] = 0xFFu;
      samplerFiles.clearKey(instIdx, dstK);
      continue;
    }
    uint8_t rawDir = tmpDir[k];
    if (rawDir < NUM_SAMPLER_DIRS && dirRemap[rawDir] == SAMPLER_DIR_POOL_FULL) {
      dirPoolOverflow = true;
      samplerKeyDirIdx[instIdx][dstK] = 0xFFu;
      samplerFiles.clearKey(instIdx, dstK);
      continue;
    }
    if (!setKeyFileStr(instIdx, dstK, tmpFiles[k])) {
      filePoolOverflow = true;
      samplerKeyDirIdx[instIdx][dstK] = 0xFFu;
      samplerFiles.clearKey(instIdx, dstK);
      continue;
    }
    samplerKeyDirIdx[instIdx][dstK] = (rawDir < NUM_SAMPLER_DIRS) ? dirRemap[rawDir] : 0xFFu;
  }
  rebuildSamplerSlotMask(instIdx);
  if (dirPoolOverflow) {
    uiShowToast("DIR POOL FULL");
    uiForceRedraw();
  } else if (filePoolOverflow) {
    uiShowToast("FILE POOL FULL");
    uiForceRedraw();
  }
  return true;
}

struct DiskSampler6PadSongChunk {
  char magic[4];       // "SPA1"
  uint16_t version;    // 1
  uint8_t numInst;     // NUM_INSTRUMENTS (8)
  uint8_t numBtns;     // SAMPLER_NUM_6PAD_BTNS (12)
  int8_t padKey[NUM_INSTRUMENTS][SAMPLER_NUM_6PAD_BTNS];
};

struct DiskSampler6PadSingleChunk {
  char magic[4];       // "SP1A"
  uint16_t version;    // 1
  uint8_t numBtns;     // SAMPLER_NUM_6PAD_BTNS (12)
  uint8_t reserved;
  int8_t padKey[SAMPLER_NUM_6PAD_BTNS];
};

FLASHMEM bool samplerSave6PadSongData(FsFile &f) {
  if (!f.isOpen()) return false;
  bool anySampler = false;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((InstType)fmSynthPatch(i).type == InstType::Sampler) {
      anySampler = true;
      break;
    }
  }
  if (!anySampler) return true;

  DiskSampler6PadSongChunk chunk{};
  memcpy(chunk.magic, "SPA1", 4);
  chunk.version = 1;
  chunk.numInst = (uint8_t)NUM_INSTRUMENTS;
  chunk.numBtns = (uint8_t)SAMPLER_NUM_6PAD_BTNS;
  memcpy(chunk.padKey, samplerPadKey, sizeof(chunk.padKey));
  return f.write(&chunk, sizeof(chunk)) == (int)sizeof(chunk);
}

FLASHMEM bool samplerLoad6PadSongData(FsFile &f) {
  memset(samplerPadKey, 0xFF, sizeof(samplerPadKey));
  if (!f.isOpen()) return false;

  uint64_t startPos = f.curPosition();
  DiskSampler6PadSongChunk chunk{};
  int hdrRd = f.read(&chunk, 8);
  if (hdrRd < 8 || memcmp(chunk.magic, "SPA1", 4) != 0 || chunk.version != 1) {
    if (hdrRd > 0) f.seekSet(startPos);
    return true;
  }

  int instCnt = min((int)chunk.numInst, NUM_INSTRUMENTS);
  int btnCnt = min((int)chunk.numBtns, SAMPLER_NUM_6PAD_BTNS);
  for (int i = 0; i < (int)chunk.numInst; i++) {
    int8_t rowBuf[32];
    memset(rowBuf, 0xFF, sizeof(rowBuf));
    int toRead = (int)chunk.numBtns;
    int readPos = 0;
    while (readPos < toRead) {
      int step = min((int)sizeof(rowBuf), toRead - readPos);
      if (f.read(rowBuf, step) != step) return true;
      if (i < instCnt && readPos == 0) {
        uint64_t usedKeys = 0;
        bool isSmp = ((InstType)fmSynthPatch(i).type == InstType::Sampler);
        for (int b = 0; b < min(step, btnCnt); b++) {
          int k = (int)rowBuf[b];
          if (isSmp && k >= 0 && k < SAMPLER_NUM_KEYS && !(usedKeys & (1ULL << k))) {
            samplerPadKey[i][b] = (int8_t)k;
            usedKeys |= (1ULL << k);
          }
        }
      }
      readPos += step;
    }
  }
  return true;
}

FLASHMEM bool samplerSave6PadSingleInstData(FsFile &f, int instIdx) {
  if (!f.isOpen() || instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  DiskSampler6PadSingleChunk chunk{};
  memcpy(chunk.magic, "SP1A", 4);
  chunk.version = 1;
  chunk.numBtns = (uint8_t)SAMPLER_NUM_6PAD_BTNS;
  chunk.reserved = 0;
  memcpy(chunk.padKey, samplerPadKey[instIdx], sizeof(chunk.padKey));
  return f.write(&chunk, sizeof(chunk)) == (int)sizeof(chunk);
}

FLASHMEM bool samplerLoad6PadSingleInstData(FsFile &f, int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  memset(samplerPadKey[instIdx], 0xFF, sizeof(samplerPadKey[instIdx]));
  if (!f.isOpen()) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  uint64_t startPos = f.curPosition();
  DiskSampler6PadSingleChunk chunk{};
  int rd = f.read(&chunk, sizeof(chunk));
  if (rd != (int)sizeof(chunk) || memcmp(chunk.magic, "SP1A", 4) != 0 || chunk.version != 1) {
    if (rd > 0) f.seekSet(startPos);
    return true;
  }

  uint64_t usedKeys = 0;
  int btnCnt = min((int)chunk.numBtns, SAMPLER_NUM_6PAD_BTNS);
  for (int b = 0; b < btnCnt; b++) {
    int k = (int)chunk.padKey[b];
    if (k >= 0 && k < SAMPLER_NUM_KEYS && !(usedKeys & (1ULL << k))) {
      samplerPadKey[instIdx][b] = (int8_t)k;
      usedKeys |= (1ULL << k);
    }
  }
  return true;
}

struct DiskSamplerRandomSongChunk {
  char magic[4];       // "SRN1"
  uint16_t version;    // 1
  uint16_t numInst;    // NUM_INSTRUMENTS (8)
  uint64_t randomMask[NUM_INSTRUMENTS];
};

struct DiskSamplerRandomSingleChunk {
  char magic[4];       // "SR1N"
  uint16_t version;    // 1
  uint16_t reserved;
  uint64_t randomMask;
};

FLASHMEM bool samplerSaveRandomSongData(FsFile &f) {
  if (!f.isOpen()) return false;
  bool anySampler = false;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((InstType)fmSynthPatch(i).type == InstType::Sampler) {
      anySampler = true;
      break;
    }
  }
  if (!anySampler) return true;

  DiskSamplerRandomSongChunk rec{};
  memcpy(rec.magic, "SRN1", 4);
  rec.version = 1;
  rec.numInst = (uint16_t)NUM_INSTRUMENTS;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    rec.randomMask[i] = ((InstType)fmSynthPatch(i).type == InstType::Sampler)
                            ? (samplerRandomMask[i] & ((1ULL << SAMPLER_NUM_KEYS) - 1ULL))
                            : 0ULL;
  }
  return f.write(&rec, sizeof(rec)) == (int)sizeof(rec);
}

FLASHMEM bool samplerLoadRandomSongData(FsFile &f) {
  resetAllRandGroups();
  if (!f.isOpen()) return false;

  uint64_t startPos = f.curPosition();
  DiskSamplerRandomSongChunk rec{};
  int hdrRd = f.read(&rec, 8);
  if (hdrRd < 8 || memcmp(rec.magic, "SRN1", 4) != 0 || rec.version != 1) {
    if (hdrRd > 0) f.seekSet(startPos);
    return true;
  }

  int instCnt = min((int)rec.numInst, NUM_INSTRUMENTS);
  for (int i = 0; i < (int)rec.numInst; i++) {
    uint64_t m = 0;
    if (f.read(&m, sizeof(m)) != (int)sizeof(m)) return true;
    if (i < instCnt && (InstType)fmSynthPatch(i).type == InstType::Sampler) {
      samplerRandomMask[i] = m & samplerPopulatedMask[i] & ((1ULL << SAMPLER_NUM_KEYS) - 1ULL);
    }
  }
  for (int i = 0; i < instCnt; i++) {
    if (samplerRandomMask[i] != 0) {
      rebuildSlotRandGroups(i);
    }
  }
  return true;
}

FLASHMEM bool samplerSaveRandomSingleInstData(FsFile &f, int instIdx) {
  if (!f.isOpen() || instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  DiskSamplerRandomSingleChunk rec{};
  memcpy(rec.magic, "SR1N", 4);
  rec.version = 1;
  rec.reserved = 0;
  rec.randomMask = samplerRandomMask[instIdx] & ((1ULL << SAMPLER_NUM_KEYS) - 1ULL);
  return f.write(&rec, sizeof(rec)) == (int)sizeof(rec);
}

FLASHMEM bool samplerLoadRandomSingleInstData(FsFile &f, int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  samplerRandomMask[instIdx] = 0;
  freeSlotRandGroups(instIdx);
  if (!f.isOpen()) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  uint64_t startPos = f.curPosition();
  DiskSamplerRandomSingleChunk rec{};
  int rd = f.read(&rec, sizeof(rec));
  if (rd != (int)sizeof(rec) || memcmp(rec.magic, "SR1N", 4) != 0 || rec.version != 1) {
    if (rd > 0) f.seekSet(startPos);
    return true;
  }

  samplerRandomMask[instIdx] = rec.randomMask & samplerPopulatedMask[instIdx] & ((1ULL << SAMPLER_NUM_KEYS) - 1ULL);
  if (samplerRandomMask[instIdx] != 0) {
    rebuildSlotRandGroups(instIdx);
  }
  return true;
}

struct DiskSamplerChokeSongChunk {
  char magic[4];       // "SCH1"
  uint16_t version;    // 1
  uint8_t numInst;     // NUM_INSTRUMENTS (8)
  uint8_t bytesPerInst; // SAMPLER_NUM_KEYS / 2 (24)
  uint8_t chokeNib[NUM_INSTRUMENTS][SAMPLER_NUM_KEYS / 2];
};

struct DiskSamplerChokeSingleChunk {
  char magic[4];       // "SC1H"
  uint16_t version;    // 1
  uint8_t bytesPerInst; // SAMPLER_NUM_KEYS / 2 (24)
  uint8_t reserved;
  uint8_t chokeNib[SAMPLER_NUM_KEYS / 2];
};

FLASHMEM static uint8_t clampChokePairByte(uint8_t raw) {
  uint8_t lo = raw & 0x0Fu;
  uint8_t hi = (raw >> 4) & 0x0Fu;
  if (lo > SAMPLER_MAX_CHOKE_GROUP) lo = 0u;
  if (hi > SAMPLER_MAX_CHOKE_GROUP) hi = 0u;
  return (uint8_t)(lo | (hi << 4));
}

FLASHMEM bool samplerSaveChokeSongData(FsFile &f) {
  if (!f.isOpen()) return false;
  bool anyChoke = false;
  for (int i = 0; i < NUM_INSTRUMENTS && !anyChoke; i++) {
    if ((InstType)fmSynthPatch(i).type != InstType::Sampler) continue;
    for (int b = 0; b < SAMPLER_NUM_KEYS / 2; b++) {
      if (samplerChokeNib[i][b] != 0u) {
        anyChoke = true;
        break;
      }
    }
  }
  if (!anyChoke) return true;

  DiskSamplerChokeSongChunk rec{};
  memcpy(rec.magic, "SCH1", 4);
  rec.version = 1;
  rec.numInst = (uint8_t)NUM_INSTRUMENTS;
  rec.bytesPerInst = (uint8_t)(SAMPLER_NUM_KEYS / 2);
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((InstType)fmSynthPatch(i).type == InstType::Sampler) {
      for (int b = 0; b < SAMPLER_NUM_KEYS / 2; b++) {
        rec.chokeNib[i][b] = clampChokePairByte(samplerChokeNib[i][b]);
      }
    }
  }
  return f.write(&rec, sizeof(rec)) == (int)sizeof(rec);
}

FLASHMEM bool samplerLoadChokeSongData(FsFile &f) {
  memset(samplerChokeNib, 0, sizeof(samplerChokeNib));
  if (!f.isOpen()) return false;

  uint64_t startPos = f.curPosition();
  DiskSamplerChokeSongChunk rec{};
  int hdrRd = f.read(&rec, 8);
  if (hdrRd < 8 || memcmp(rec.magic, "SCH1", 4) != 0 || rec.version != 1) {
    if (hdrRd > 0) f.seekSet(startPos);
    return true;
  }

  const int instCnt = min((int)rec.numInst, NUM_INSTRUMENTS);
  const int bpi = (int)rec.bytesPerInst;
  const int copyBytes = min(bpi, SAMPLER_NUM_KEYS / 2);
  for (int i = 0; i < (int)rec.numInst; i++) {
    uint8_t rowBuf[32] = {};
    int readPos = 0;
    while (readPos < bpi) {
      int step = min((int)sizeof(rowBuf), bpi - readPos);
      if (f.read(rowBuf, step) != step) return true;
      if (i < instCnt && readPos == 0 && (InstType)fmSynthPatch(i).type == InstType::Sampler) {
        for (int b = 0; b < min(step, copyBytes); b++) {
          samplerChokeNib[i][b] = clampChokePairByte(rowBuf[b]);
        }
      }
      readPos += step;
    }
  }
  return true;
}

FLASHMEM bool samplerSaveChokeSingleInstData(FsFile &f, int instIdx) {
  if (!f.isOpen() || instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;
  bool anyChoke = false;
  for (int b = 0; b < SAMPLER_NUM_KEYS / 2; b++) {
    if (samplerChokeNib[instIdx][b] != 0u) {
      anyChoke = true;
      break;
    }
  }
  if (!anyChoke) return true;

  DiskSamplerChokeSingleChunk rec{};
  memcpy(rec.magic, "SC1H", 4);
  rec.version = 1;
  rec.bytesPerInst = (uint8_t)(SAMPLER_NUM_KEYS / 2);
  rec.reserved = 0;
  for (int b = 0; b < SAMPLER_NUM_KEYS / 2; b++) {
    rec.chokeNib[b] = clampChokePairByte(samplerChokeNib[instIdx][b]);
  }
  return f.write(&rec, sizeof(rec)) == (int)sizeof(rec);
}

FLASHMEM bool samplerLoadChokeSingleInstData(FsFile &f, int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  memset(samplerChokeNib[instIdx], 0, sizeof(samplerChokeNib[instIdx]));
  if (!f.isOpen()) return false;
  if ((InstType)fmSynthPatch(instIdx).type != InstType::Sampler) return true;

  uint64_t startPos = f.curPosition();
  DiskSamplerChokeSingleChunk rec{};
  int rd = f.read(&rec, sizeof(rec));
  if (rd != (int)sizeof(rec) || memcmp(rec.magic, "SC1H", 4) != 0 || rec.version != 1) {
    if (rd > 0) f.seekSet(startPos);
    return true;
  }
  int copyBytes = min((int)rec.bytesPerInst, SAMPLER_NUM_KEYS / 2);
  for (int b = 0; b < copyBytes; b++) {
    samplerChokeNib[instIdx][b] = clampChokePairByte(rec.chokeNib[b]);
  }
  return true;
}

// ============================================================================
// SD Card Sample Browser Modal Implementation (32-Entry Sliding Window)
// ============================================================================
FLASHMEM static bool acceptSamplerWavFile(const char *name, uint64_t) {
  return hasWavExtension(name);
}

FLASHMEM static void scanBrowserDirectoryWindow(const SamplerBrowserEntry *pivot, int pivotIdx, int wantStart,
                                                const char *matchFile = nullptr, int *outMatchIdx = nullptr,
                                                SamplerBrowserEntry *outMatchEntry = nullptr) {
  if (!SD.sdfs.exists(ROOT_DIR)) {
    SD.sdfs.mkdir(ROOT_DIR);
  }
  if (!SD.sdfs.exists(browserDir)) {
    snprintf(browserDir, sizeof(browserDir), "%s", ROOT_DIR);
  }
  pagedScanDirWindow<SamplerBrowserEntry>(
      browserDir, browserEntries, MAX_BROWSER_ENTRIES,
      browserEntryCount, browserWindowStart, browserWindowCount,
      acceptSamplerWavFile, pivot, pivotIdx, wantStart,
      matchFile, outMatchIdx, outMatchEntry);
}

FLASHMEM static void rescanSamplerBrowserWindow(const SamplerBrowserEntry *pivot, int pivotIdx, int wantStart) {
  scanBrowserDirectoryWindow(pivot, pivotIdx, wantStart);
}

FLASHMEM static void scanBrowserDirectory() {
  browserCursor = 0;
  browserScroll = 0;
  scanBrowserDirectoryWindow(nullptr, 0, 0);
}

FLASHMEM bool isSamplerBrowserOpen() {
  return browserOpen;
}

FLASHMEM int samplerBrowserTargetKey() {
  return browserKeyIdx;
}

FLASHMEM const char *samplerBrowserCurrentDir() {
  return browserDir;
}

FLASHMEM int samplerBrowserEntryCount() {
  return browserEntryCount;
}

FLASHMEM int samplerBrowserCursor() {
  return browserCursor;
}

FLASHMEM int samplerBrowserScroll() {
  return browserScroll;
}

FLASHMEM const SamplerBrowserEntry *samplerBrowserEntryAt(int idx) {
  if (idx < browserWindowStart || idx >= browserWindowStart + browserWindowCount) return nullptr;
  return &browserEntries[idx - browserWindowStart];
}

FLASHMEM static void syncBrowserScroll() {
  pagedSyncWindowScroll(browserEntryCount, SAMPLER_BROWSER_VISIBLE_ROWS, MAX_BROWSER_ENTRIES,
                        browserCursor, browserScroll, browserWindowStart, browserWindowCount,
                        browserEntries, rescanSamplerBrowserWindow);
}

FLASHMEM void openSamplerBrowser(int instIdx, int keyIdx) {
  wavPreviewStop();
  browserInstIdx = constrain(instIdx, 0, NUM_INSTRUMENTS - 1);
  browserKeyIdx = constrain(keyIdx, 0, SAMPLER_NUM_KEYS - 1);
  fmSynthNoteOff(browserInstIdx, (uint8_t)(SAMPLER_BASE_NOTE + browserKeyIdx));

  if (!SD.sdfs.exists(ROOT_DIR)) {
    SD.sdfs.mkdir(ROOT_DIR);
  }

  // If the key already has an assigned sample, start in its directory and highlight it
  const char *selectedFile = nullptr;
  char fullAssigned[SAMPLER_PATH_MAX] = {};
  if (samplerHasSample(browserInstIdx, browserKeyIdx)) {
    resolveKeyFullPath(browserInstIdx, browserKeyIdx, fullAssigned, sizeof(fullAssigned));
    char *lastSlash = strrchr(fullAssigned, '/');
    if (lastSlash) {
      selectedFile = lastSlash + 1;
      if (lastSlash == fullAssigned) {
        snprintf(browserDir, sizeof(browserDir), "/");
      } else {
        *lastSlash = '\0';
        if (SD.sdfs.exists(fullAssigned)) {
          snprintf(browserDir, sizeof(browserDir), "%s", fullAssigned);
        }
      }
    }
  } else if (browserDir[0] == '\0' || !SD.sdfs.exists(browserDir)) {
    snprintf(browserDir, sizeof(browserDir), "%s", ROOT_DIR);
  }

  int matchedIdx = -1;
  SamplerBrowserEntry matchedEntry{};
  browserCursor = 0;
  browserScroll = 0;
  scanBrowserDirectoryWindow(nullptr, 0, 0, selectedFile, &matchedIdx, &matchedEntry);

  if (matchedIdx >= 0) {
    browserCursor = matchedIdx;
    if (matchedIdx >= browserWindowCount) {
      int maxScroll = max(0, browserEntryCount - SAMPLER_BROWSER_VISIBLE_ROWS);
      browserScroll = constrain(browserCursor - SAMPLER_BROWSER_VISIBLE_ROWS + 1, 0, maxScroll);
      int maxWinStart = max(0, browserEntryCount - MAX_BROWSER_ENTRIES);
      int wantStart = constrain(browserScroll - 12, 0, maxWinStart);
      scanBrowserDirectoryWindow(&matchedEntry, matchedIdx, wantStart);
    }
  } else {
    // Default cursor to first .WAV file or first folder after ".."
    if (browserEntryCount > 1 && browserWindowCount > 0 && strcmp(browserEntries[0].name, "..") == 0) {
      browserCursor = 1;
    }
  }
  syncBrowserScroll();
  browserOpen = true;
  instPreviewSetSamplerBrowserModal(true);
}

FLASHMEM void closeSamplerBrowser() {
  wavPreviewStop();
  browserOpen = false;
  instPreviewSetSamplerBrowserModal(false);
}

FLASHMEM void samplerBrowserMove(int dy, int pageDelta) {
  if (!browserOpen || browserEntryCount <= 0) return;
  int step = dy + pageDelta * SAMPLER_BROWSER_VISIBLE_ROWS;
  if (step == 0) return;
  wavPreviewStop();
  browserCursor = constrain(browserCursor + step, 0, browserEntryCount - 1);
  syncBrowserScroll();
}

FLASHMEM static void samplerBrowserPreviewImpl(bool toggleIfSame) {
  if (!browserOpen || browserEntryCount <= 0) {
    wavPreviewStop();
    return;
  }
  const int idx = constrain(browserCursor, 0, browserEntryCount - 1);
  const SamplerBrowserEntry *ent = samplerBrowserEntryAt(idx);
  if (!ent || ent->isDir != 0) {
    wavPreviewStop();
    return;
  }
  char fullPath[SAMPLER_PATH_MAX];
  if (strcmp(browserDir, "/") == 0) {
    snprintf(fullPath, sizeof(fullPath), "/%.42s", ent->name);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%.95s/%.42s", browserDir, ent->name);
  }
  wavPreviewToggle(fullPath, toggleIfSame);
}

FLASHMEM void samplerBrowserTogglePreview() {
  samplerBrowserPreviewImpl(true);
}

FLASHMEM void samplerBrowserStartPreview() {
  samplerBrowserPreviewImpl(false);
}

FLASHMEM bool samplerBrowserMatchesMidiNote(uint8_t midiNote) {
  return browserOpen && (samplerNoteToKeyForInst(browserInstIdx, midiNote) == browserKeyIdx);
}

FLASHMEM bool samplerBrowserConfirm() {
  if (!browserOpen || browserEntryCount <= 0) return false;
  wavPreviewStop();
  const int idx = constrain(browserCursor, 0, browserEntryCount - 1);
  const SamplerBrowserEntry *ent = samplerBrowserEntryAt(idx);
  if (!ent) return false;
  char entName[sizeof(browserEntries[0].name)];
  const bool isDir = (ent->isDir != 0);
  memcpy(entName, ent->name, sizeof(entName));
  entName[sizeof(entName) - 1] = '\0';

  if (isDir) {
    if (!pagedStepBrowserDir(browserDir, sizeof(browserDir), entName)) return false;
    scanBrowserDirectory();
    if (browserEntryCount > 1 && browserWindowCount > 0 && strcmp(browserEntries[0].name, "..") == 0) {
      browserCursor = 1;
    }
    syncBrowserScroll();
    return false;
  }

  // Selected a .WAV file: connect it to the target note
  char fullPath[SAMPLER_PATH_MAX];
  if (strcmp(browserDir, "/") == 0) {
    snprintf(fullPath, sizeof(fullPath), "/%.42s", entName);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%.95s/%.42s", browserDir, entName);
  }
  if (!samplerAssignSample(browserInstIdx, browserKeyIdx, fullPath)) {
    return false;
  }
  browserOpen = false;
  instPreviewSetSamplerBrowserModal(false);
  return true;
}

// ============================================================================
// Dry WAV File Browser Preview (Audio Clip & Sampler Browsers)
// ============================================================================
FLASHMEM bool wavPreviewIsActive() {
  return wavPreviewStreamIdx >= 0;
}

bool samplerHasActivePreview() {
  return (wavPreviewStreamIdx >= 0) || (wavPreviewDeclickRem > 0);
}

FLASHMEM void wavPreviewStop() {
  noInterrupts();
  int8_t idx = wavPreviewStreamIdx;
  if (idx >= 0 && idx < NUM_SAMPLER_STREAMS) {
    SamplerStream &st = samplerStreams[idx];
    if (st.streamKind == (uint8_t)SharedStreamKind::WavPreview) {
      wavPreviewDeclickL = st.prevOutL;
      wavPreviewDeclickR = st.prevOutR;
      wavPreviewDeclickRem = (st.prevOutL != 0 || st.prevOutR != 0) ? 32u : 0u;
    }
    st.active = false;
    st.pendingVoice = false;
    st.prewarmed = false;
    st.eofReached = true;
    st.loopLockedInRing = false;
    st.generation = nextSharedStreamGen();
    st.head = 0;
    st.tail = 0;
    st.prevOutL = 0;
    st.prevOutR = 0;
    st.declickRem = 0;
    st.streamKind = (uint8_t)SharedStreamKind::WavSampler;
    st.cachedInstIdx = -1;
    st.cachedKeyIdx = -1;
    st.cachedSf2Tag = 0;
  }
  wavPreviewStreamIdx = -1;
  interrupts();

  if (idx >= 0 && idx < NUM_SAMPLER_STREAMS && samplerStreams[idx].file.isOpen()) {
    samplerStreams[idx].file.close();
  }
  wavPreviewPath[0] = '\0';
}

FLASHMEM bool wavPreviewToggle(const char *fullPath, bool toggleIfSame) {
  if (!fullPath || !fullPath[0]) {
    wavPreviewStop();
    return false;
  }
  if (toggleIfSame && wavPreviewStreamIdx >= 0 && strcasecmp(wavPreviewPath, fullPath) == 0) {
    wavPreviewStop();
    return false;
  }

  wavPreviewStop();
  reapOrphanedActiveStreams();

  int chosen = -1;
  for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
    if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice &&
        !samplerStreams[s].file.isOpen()) {
      chosen = s;
      break;
    }
  }
  if (chosen < 0) {
    for (int s = 0; s < NUM_SAMPLER_STREAMS; s++) {
      if (!samplerStreams[s].active && !samplerStreams[s].pendingVoice) {
        chosen = s;
        break;
      }
    }
  }
  if (chosen < 0) {
    chosen = pickOldestStreamSlot();
  }

  SamplerStream &st = samplerStreams[chosen];
  fillingStreamIdx = (int8_t)chosen;
  noInterrupts();
  st.active = false;
  st.pendingVoice = false;
  st.prewarmed = false;
  st.loopLockedInRing = false;
  st.prevOutL = 0;
  st.prevOutR = 0;
  st.declickRem = 0;
  interrupts();

  if (st.file.isOpen()) {
    st.file.close();
  }
  st.cachedInstIdx = -1;
  st.cachedKeyIdx = -1;
  st.cachedSf2Tag = 0;
  st.file = SD.sdfs.open(fullPath, O_RDONLY);
  if (!st.file.isOpen() || !parseStreamWavHeader(st)) {
    if (st.file.isOpen()) st.file.close();
    st.streamKind = (uint8_t)SharedStreamKind::WavSampler;
    fillingStreamIdx = -1;
    return false;
  }

  noInterrupts();
  st.streamKind = (uint8_t)SharedStreamKind::WavPreview;
  st.sf2LoopMode = 0;
  st.instIdx = 0;
  st.keyIdx = 0;
  st.voiceIdx = 0;
  st.generation = nextSharedStreamGen();
  st.head = 0;
  st.tail = 0;
  st.ringLoopStart = 0;
  st.ringLoopLen = 0;
  st.fileFrame = 0;
  st.fracFp = 0;
  st.lastL = 0;
  st.lastR = 0;
  st.prevOutL = 0;
  st.prevOutR = 0;
  st.eofReached = false;
  st.loopLockedInRing = false;
  interrupts();

  fillSamplerStream(st, 4, true);
  if (st.head == 0 && !st.eofReached) {
    if (st.file.isOpen()) st.file.close();
    st.streamKind = (uint8_t)SharedStreamKind::WavSampler;
    fillingStreamIdx = -1;
    return false;
  }

  noInterrupts();
  st.active = true;
  wavPreviewStreamIdx = (int8_t)chosen;
  interrupts();

  snprintf(wavPreviewPath, sizeof(wavPreviewPath), "%s", fullPath);
  fillingStreamIdx = -1;
  return true;
}

FLASHMEM __attribute__((noinline)) void samplerRenderPreviewBlock(int32_t *outL, int32_t *outR, int numFrames) {
  const int8_t idx = wavPreviewStreamIdx;
  SamplerStream *st = (idx >= 0 && idx < NUM_SAMPLER_STREAMS) ? &samplerStreams[idx] : nullptr;
  bool streamOn = (st != nullptr && st->active &&
                   st->streamKind == (uint8_t)SharedStreamKind::WavPreview);
  if (!streamOn && wavPreviewDeclickRem == 0) {
    return;
  }

  for (int i = 0; i < numFrames; i++) {
    int32_t sampleL = 0;
    int32_t sampleR = 0;

    if (streamOn) {
      uint32_t t = st->tail;
      uint32_t h = st->head;
      uint32_t avail = h - t;

      if (avail == 0) {
        if (st->eofReached) {
          st->active = false;
          st->prevOutL = 0;
          st->prevOutR = 0;
          wavPreviewStreamIdx = -1;
          streamOn = false;
        } else {
          sampleL = (int32_t)st->lastL;
          sampleR = (int32_t)st->lastR;
        }
      } else {
        uint32_t pk0 = st->ring[t & SAMPLER_RING_MASK];
        int32_t s0L = (int16_t)(pk0 & 0xFFFFu);
        int32_t s0R = (int16_t)(pk0 >> 16);
        int32_t s1L = s0L;
        int32_t s1R = s0R;
        if (avail >= 2) {
          uint32_t pk1 = st->ring[(t + 1u) & SAMPLER_RING_MASK];
          s1L = (int16_t)(pk1 & 0xFFFFu);
          s1R = (int16_t)(pk1 >> 16);
        }
        int32_t frac = (int32_t)(st->fracFp & 0xFFFFu);
        int32_t interpL = s0L + (((s1L - s0L) * frac) >> 16);
        int32_t interpR = s0R + (((s1R - s0R) * frac) >> 16);
        st->lastL = (int16_t)interpL;
        st->lastR = (int16_t)interpR;
        sampleL = interpL;
        sampleR = interpR;

        st->fracFp += st->baseStepFp;
        uint32_t adv = st->fracFp >> 16;
        st->fracFp &= 0xFFFFu;
        if (adv > avail) adv = avail;
        st->tail = t + adv;
      }

      if (streamOn) {
        st->prevOutL = (int16_t)constrain(sampleL, -32768, 32767);
        st->prevOutR = (int16_t)constrain(sampleR, -32768, 32767);
      }
    }

    if (wavPreviewDeclickRem > 0) {
      int32_t w = (int32_t)wavPreviewDeclickRem;
      sampleL += ((int32_t)wavPreviewDeclickL * w) >> 5;
      sampleR += ((int32_t)wavPreviewDeclickR * w) >> 5;
      wavPreviewDeclickRem = (uint8_t)(w - 1);
    }

    outL[i] += sampleL;
    outR[i] += sampleR;
    if (!streamOn && wavPreviewDeclickRem == 0) {
      break;
    }
  }
}

// ============================================================================
// InstEngineOps Callbacks & Audio ISR Voice Renderer
// ============================================================================
FLASHMEM static const FmPatch &samplerDefaultPatch() {
  return SAMPLER_DEFAULT_PATCH;
}

FLASHMEM static void samplerValidatePatch(FmPatch &p) {
  p.type = (uint8_t)InstType::Sampler;
  p.algorithm = (uint8_t)constrain((int)p.algorithm, 0, NUM_SAMPLER_PRESS_MODES - 1);
}

static void samplerRenderVoice(FmVoice &v, const FmPatch &p, const FmInstRuntime &rt,
                               int32_t *__restrict__ outL, int32_t *__restrict__ outR, int numFrames) {
  (void)p;
  uint32_t sIdx = v.opPhase[0];
  uint32_t sGen = v.opPhase[1];
  if (sIdx >= (uint32_t)NUM_SAMPLER_STREAMS) {
    v.active = false;
    v.ampStage = EnvStage::Idle;
    return;
  }

  SamplerStream &st = samplerStreams[sIdx];
  const uint32_t vBit = 1u << (st.voiceIdx & 31u);
  if (!st.active || st.generation != sGen) {
    v.active = false;
    v.ampStage = EnvStage::Idle;
    chokedVoiceMask &= ~vBit;
    return;
  }

  const FmInstEnvRates &er = instCachedEnvRates((int)v.instIdx);
  uint32_t stepFp = st.baseStepFp;
  const float effPitch = rt.pitchBendRatio * instVarispeedPitchRatio;
  if (effPitch != 1.0f) {
    stepFp = (uint32_t)constrain((int64_t)((float)stepFp * effPitch + 0.5f), (int64_t)1, (int64_t)(8 * 65536));
  }
  static constexpr float SAMPLER_VOICE_BASE_GAIN = 1.0f;
  const float voiceGain = v.velScale * SAMPLER_VOICE_BASE_GAIN;

  int startIdx = (v.startSampleOffset < (uint8_t)numFrames) ? (int)v.startSampleOffset : 0;
  v.startSampleOffset = 0;
  for (int i = startIdx; i < numFrames; i++) {
    if (__builtin_expect((chokedVoiceMask & vBit) != 0u, 0)) {
      v.fltAmt = er.fltAmt;
      instAdvanceEnvelope(v.fltStage, v.fltEnv,
                          er.fltAtkInc, er.fltDecMul, er.fltSusLvl, er.fltRelMul);
      v.ampEnv -= (1.0f / 64.0f); // Click-free 64-sample (~1.45 ms) linear choke fadeout
      if (v.ampEnv <= 0.0f || er.ampAmt <= 0.0001f) {
        v.ampEnv = 0.0f;
        v.ampStage = EnvStage::Idle;
        v.active = false;
        chokedVoiceMask &= ~vBit;
        st.active = false;
        st.prevOutL = 0;
        st.prevOutR = 0;
        st.declickRem = 0;
        break;
      }
    } else if (!instAdvanceVoiceEnvelopesWithRates(v, er)) {
      st.active = false;
      st.prevOutL = 0;
      st.prevOutR = 0;
      st.declickRem = 0;
      break;
    }

    uint32_t t = st.tail;
    uint32_t h = st.head;
    uint32_t avail = h - t;
    float rawL = 0.0f;
    float rawR = 0.0f;

    if (avail == 0) {
      if (st.eofReached) {
        v.active = false;
        v.ampStage = EnvStage::Idle;
        chokedVoiceMask &= ~vBit;
        st.active = false;
        st.prevOutL = 0;
        st.prevOutR = 0;
        st.declickRem = 0;
        break;
      }
      rawL = (float)st.lastL * (1.0f / 32768.0f);
      rawR = (float)st.lastR * (1.0f / 32768.0f);
    } else {
      uint32_t pk0 = st.ring[t & SAMPLER_RING_MASK];
      int16_t s0L = (int16_t)(pk0 & 0xFFFFu);
      int16_t s0R = (int16_t)(pk0 >> 16);
      int16_t s1L = s0L;
      int16_t s1R = s0R;
      if (avail >= 2) {
        uint32_t pk1 = st.ring[(t + 1) & SAMPLER_RING_MASK];
        s1L = (int16_t)(pk1 & 0xFFFFu);
        s1R = (int16_t)(pk1 >> 16);
      }
      float frac = (float)(st.fracFp & 0xFFFFu) * (1.0f / 65536.0f);
      float interpL = (float)s0L + frac * (float)(s1L - s0L);
      float interpR = (float)s0R + frac * (float)(s1R - s0R);
      st.lastL = (int16_t)interpL;
      st.lastR = (int16_t)interpR;
      rawL = interpL * (1.0f / 32768.0f);
      rawR = interpR * (1.0f / 32768.0f);

      st.fracFp += stepFp;
      uint32_t adv = st.fracFp >> 16;
      st.fracFp &= 0xFFFFu;
      if (adv > avail) adv = avail;
      st.tail = t + adv;
    }

    float outSampleL = 0.0f, outSampleR = 0.0f;
    instApplyVoiceStereoFilterAndAmpWithRates(v, er, rawL, rawR, voiceGain, outSampleL, outSampleR);
    int32_t outSL = (int32_t)(outSampleL * 32768.0f);
    int32_t outSR = (int32_t)(outSampleR * 32768.0f);
    if (st.declickRem > 0) {
      int32_t w = (int32_t)st.declickRem;
      outSL += ((int32_t)st.declickL * w) >> 5;
      outSR += ((int32_t)st.declickR * w) >> 5;
      st.declickRem--;
    }
    st.prevOutL = (int16_t)constrain(outSL, -32768, 32767);
    st.prevOutR = (int16_t)constrain(outSR, -32768, 32767);
    outL[i] += outSL;
    outR[i] += outSR;
  }
}

PROGMEM static const InstEngineOps SAMPLER_ENGINE_OPS = {
  InstType::Sampler,
  "SAMPLER",
  "SMP",
  "SMP",
  "PRESS",
  "KEYS",
  nullptr,
  samplerDefaultPatch,
  samplerValidatePatch,
  nullptr,
  nullptr,
  nullptr,
  samplerRenderVoice
};

const InstEngineOps &instSamplerEngine() {
  return SAMPLER_ENGINE_OPS;
}

}  // namespace looper
