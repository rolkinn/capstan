// instruments.cpp — Modular Multi-Engine Instrument Host & Voice Manager
#include "instruments.h"
#include "inst_fm2op.h"
#include "inst_phasedist.h"
#include "inst_sampler.h"
#include "inst_noisedrone.h"
#include "inst_sf2.h"
#include "midi_seq.h"
#include "midi_map.h"
#include "master_fx.h"
#include "storage.h"
#include "paged_dir_scanner.h"
#include "tuner.h"
#include "ui.h"
#include <Arduino.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

namespace looper {

// 1024-point sine lookup table in compile-time PROGMEM Flash (saves 4,096 B RAM2)
PROGMEM extern constexpr SinLutTable sinLut{};

// 129-point prewarped TPT SVF integrator gain LUT (18 Hz .. 18 kHz) in PROGMEM Flash
PROGMEM static constexpr SvfGLutTable svfGLut{};

// Post-Drive Instrument Output Level table (0..100, unity 80, 0.3 dB/step, +6.0 dB at 100) in PROGMEM
PROGMEM static const float INST_LEVEL_LUT[VOLUME_MAX + 1] = {
  0.0f, 0.0653131f, 0.0676083f, 0.0699842f, 0.0724436f, 0.0749894f, 0.0776247f, 0.0803526f,
  0.0831764f, 0.0860994f, 0.0891251f, 0.0922571f, 0.0954993f, 0.0988553f, 0.1023293f, 0.1059254f,
  0.1096478f, 0.1135011f, 0.1174898f, 0.1216186f, 0.1258925f, 0.1303167f, 0.1348963f, 0.1396368f,
  0.1445440f, 0.1496236f, 0.1548817f, 0.1603245f, 0.1659587f, 0.1717908f, 0.1778279f, 0.1840772f,
  0.1905461f, 0.1972423f, 0.2041738f, 0.2113489f, 0.2187762f, 0.2264644f, 0.2344229f, 0.2426610f,
  0.2511886f, 0.2600160f, 0.2691535f, 0.2786121f, 0.2884032f, 0.2985383f, 0.3090295f, 0.3198895f,
  0.3311311f, 0.3427678f, 0.3548134f, 0.3672823f, 0.3801894f, 0.3935501f, 0.4073803f, 0.4216965f,
  0.4365158f, 0.4518559f, 0.4677351f, 0.4841724f, 0.5011872f, 0.5188000f, 0.5370318f, 0.5559043f,
  0.5754399f, 0.5956621f, 0.6165950f, 0.6382635f, 0.6606934f, 0.6839116f, 0.7079458f, 0.7328245f,
  0.7585776f, 0.7852356f, 0.8128305f, 0.8413951f, 0.8709636f, 0.9015711f, 0.9332543f, 0.9660509f,
  1.0f, 1.0351422f, 1.0715193f, 1.1091748f, 1.1481536f, 1.1885022f, 1.2302688f, 1.2735031f,
  1.3182567f, 1.3645831f, 1.4125375f, 1.4621772f, 1.5135612f, 1.5667511f, 1.6218101f, 1.6788040f,
  1.7378008f, 1.7988709f, 1.8620871f, 1.9275249f, 1.9952623f
};

// Exact 32-bit phase steps at 44.1 kHz for Octave 9 (MIDI notes 108..119 = C8..B8);
// all other octaves are derived in O(1) via exact power-of-2 bit shifts in noteToBaseStep().
PROGMEM static const uint32_t semitoneStepOct9[12] = {
  407680855u, // C8  (108)
  431922813u, // C#8 (109)
  457606307u, // D8  (110)
  484816982u, // D#8 (111)
  513645694u, // E8  (112)
  544188687u, // F8  (113)
  576547803u, // F#8 (114)
  610830693u, // G8  (115)
  647151059u, // G#8 (116)
  685630106u, // A8  (117, 7040 Hz)
  726395894u, // A#8 (118)
  769584355u  // B8  (119)
};

// Lock-free SynthEvent ring buffer in RAM1 consumed inside fmSynthRenderBlock() (Audio ISR)
enum class SynthEvType : uint8_t {
  NoteOn        = 0,
  NoteOff       = 1,
  ControlChange = 2,
  PitchBend     = 3
};

struct SynthEvent {
  uint8_t type;         // SynthEvType
  uint8_t instIdx;      // 0..7
  uint8_t d1;           // note / cc / pb_lsb
  uint8_t d2;           // velocity / cc_val / pb_msb
  uint8_t sampleOffset; // 0..127 sub-block sample offset within the 128-sample block
  uint8_t streamIdx;    // 0..7 Sampler stream slot (or 0xFF)
  uint16_t streamGen;   // Sampler stream generation (1..65535)
};
static_assert(sizeof(SynthEvent) == 8, "SynthEvent must be 8 bytes");

static constexpr uint32_t SYNTH_EV_RING_SIZE = 64;
static constexpr uint32_t SYNTH_EV_RING_MASK = SYNTH_EV_RING_SIZE - 1;
static SynthEvent synthEvRing[SYNTH_EV_RING_SIZE];
static volatile uint32_t synthEvHead = 0;
static volatile uint32_t synthEvTail = 0;

// Active song's 8 instrument slots (all start blank with InstType::None)
static FmPatch patches[NUM_INSTRUMENTS];
static uint8_t instTapePct[NUM_INSTRUMENTS] = {};
static uint8_t instCompPct[NUM_INSTRUMENTS] = {};
static InstFilterParams instFilter[NUM_INSTRUMENTS];

// Copy/Paste clipboard for Instruments page
DMAMEM static FmPatch clipboardPatch;
static uint8_t clipboardTapePct = 0;
static uint8_t clipboardCompPct = 0;
static InstFilterParams clipboardFilter;
static bool clipboardValid = false;

// Per-instrument runtime state (pitch bend, CC, telemetry) and cached envelope rates
static FmInstRuntime instRt[NUM_INSTRUMENTS];
static float instCurLevel[NUM_INSTRUMENTS];
static uint8_t instInsertTailBlocks[NUM_INSTRUMENTS] = {};
FmInstEnvRates instEnvRates[NUM_INSTRUMENTS];

// 32-voice polyphonic pool: 8 voices max per instrument slot (I01..I08)
static FmVoice voices[NUM_FM_VOICES];
uint32_t chokedVoiceMask = 0;
static uint32_t voiceCounter = 0;
uint32_t instNoiseRng = 0x9E3779B9u;
static int32_t instFxTailFrames = 0;
static int32_t instFxSilentBlocks = 0;
static int32_t instLimTailFrames = 0;
static uint8_t tailFxInstMask = 0;
static int8_t lastFxMidiTrack = -1;
static int8_t lastCapMidiTrack = -1;
static int8_t lastExclusiveCapTrack = -1;
static LookaheadMonitorLimiter instBusLimiter(28500.0f, 30800.0f, 32200.0f);
static LookaheadMonitorLimiter instCapLimiter(28500.0f, 30800.0f, 32200.0f);

// Audition auto-note-off & Noise Drone Latch/Auto state
static constexpr int MAX_AUDITION_NOTES = 8;
static int auditionInst = -1;
static uint8_t auditionNotes[MAX_AUDITION_NOTES] = {};
static uint8_t auditionCount = 0;
static uint32_t auditionOffMs = 0;
static uint8_t latchedDroneMask = 0;
static uint8_t autoDroneMask = 0;

// SD Card Instrument File Browser Modal state (.FMI files) & shared modal browser pool (32-Entry Sliding Window)
static constexpr int MAX_INST_BROWSER_ENTRIES = 32;
static constexpr size_t SHARED_BROWSER_POOL_BYTES = 32 * 64; // 2,048 B shared across FMI, MIDI, & WAV browsers
DMAMEM uint8_t sharedBrowserPool[SHARED_BROWSER_POOL_BYTES] __attribute__((aligned(4)));
static InstBrowserEntry *const instBrowserEntries = reinterpret_cast<InstBrowserEntry *>(sharedBrowserPool);
static int instBrowserCount = 0;
static int instBrowserWinStart = 0;
static int instBrowserWinCount = 0;
static int instBrowserCur = 0;
static int instBrowserScr = 0;
static int instBrowserSlot = 0;
static bool instBrowserPresetMode = false;
static bool instBrowserModalOpen = false;
static bool sysPresetsModalOpen = false;
static bool sysPresetsSongMode = false;
static bool sysPresetsInHeader = false;
static uint8_t sysPresetsCol = SYS_PRESET_ACT_EDIT;
static int sysPresetDelConfirmIdx = -1;
static uint32_t sysPresetDelConfirmUntilMs = 0;
static bool sysPrstSmpDelOpen = false;
static bool sysPrstSmpDelFmiSel = true;
static bool sysPrstSmpDelWavSel = false;
static uint8_t sysPrstSmpDelRow = 0; // 0 = .fmi box, 1 = sample folder box, 2 = DELETE / CANCEL
static uint8_t sysPrstSmpDelCol = 0; // 0 = DELETE, 1 = CANCEL
static int sysPrstSmpDelTargetIdx = -1;
static char sysPrstSmpDelFile[43] = "";
static char sysPrstSmpDelStemBuf[39] = "";
static bool typePresetModalOpen = false;
static bool typePresetIsGlobal = false;
static char instBrowserDir[INST_BROWSER_DIR_MAX] = "";

// Standalone Preset Edit / Create Session backup state (small RAM1 + SD temp file, zero DMAMEM)
PROGMEM static const char PRESET_EDIT_TMP_PATH[] = "/Capstan/_PRSTED.TMP";
static bool presetEditActive = false;
static bool presetEditSongMode = false;
static bool presetEditOrigWasEmpty = true;
static int8_t presetEditSlot = -1;
static int8_t presetEditOrigInstCursor = 0;
static char presetEditFocusInstName[MAX_SONG_NAME_LEN + 1] = "";
static char presetEditDiskStem[MAX_SONG_NAME_LEN + 1] = "";
static char presetEditStagedRecStem[MAX_SONG_NAME_LEN + 1] = "";

// On-demand `.FMI` preset browser preview state (small RAM1 only, zero DMAMEM)
PROGMEM static const char PREV_INST_TMP_PATH[] = "/Capstan/_PREVINST.TMP";
static volatile uint8_t previewModalFlags = 0; // bit 0 = FMI modal, bit 1 = SF2 Preset modal, bit 2 = Sampler browser
static bool instPreviewBackupActive = false;
static bool instPreviewBackupOnSd = false;
static int8_t instPreviewBackupSlot = -1;
static int8_t instPreviewSysSlot = -1;
static FmPatch instPreviewBackupPatch = {};
static uint8_t instPreviewBackupTape = 0;
static uint8_t instPreviewBackupComp = 0;
static InstFilterParams instPreviewBackupFilter = {};
static MidiCcMapEntry instPreviewBackupMap[INST_MIDI_MAP_TOTAL_SLOTS] = {};
static char instPreviewLoadedPath[144] = "";
static volatile bool instPreviewCursorReady = false;
static volatile int8_t instPreviewSlot = -1;
static bool instPreviewPlayHeld = false;
static bool instPreviewPlayReleasePending = false;
static uint32_t instPreviewPlayMinOffMs = 0;
static int8_t instPreviewPlaySlot = -1;
static uint8_t instPreviewPlayNote = 60;

FLASHMEM void *sharedBrowserPoolBuf() {
  return sharedBrowserPool;
}

// ============================================================================
// Modular Instrument Engine Registry
// To add a new instrument in the future:
//   1. Create src/inst_<name>.h and src/inst_<name>.cpp exporting an InstEngineOps
//   2. Add its enum value to InstType, increment NUM_INST_TYPES, and list it here.
// ============================================================================
FLASHMEM const InstEngineOps *instEngineAt(int typeIdx) {
  switch (constrain(typeIdx, 0, NUM_INST_TYPES - 1)) {
    case 0:
    default:
      return &instFm2OpEngine();
    case 1:
      return &instPhaseDistEngine();
    case 2:
      return &instSamplerEngine();
    case 3:
      return &instNoiseDroneEngine();
    case 4:
      return &instSoundFontEngine();
  }
}

FLASHMEM InstType instTypeAt(int typeIdx) {
  const InstEngineOps *ops = instEngineAt(typeIdx);
  return ops ? ops->type : InstType::Fm2Op;
}

static const InstEngineOps *instEngineLut[NUM_INST_TYPES + 1] = {};

const InstEngineOps *instEngineForType(InstType type) {
  const uint8_t idx = (uint8_t)type;
  return (idx <= (uint8_t)NUM_INST_TYPES) ? instEngineLut[idx] : nullptr;
}

FLASHMEM const char *instTypeName(InstType type) {
  const InstEngineOps *ops = instEngineForType(type);
  return ops ? ops->typeName : "---";
}

// ============================================================================
// Shared DSP Utilities for Instrument Engines
// ============================================================================
// Out-of-line slow knee for softLimitVoiceSvf(x) (inlined in instruments.h)
__attribute__((noinline)) float softLimitVoiceSvfSlow(float x) {
  float ax = fabsf(x);
  constexpr float W = 0.7f;
  float u = ax - 1.8f;
  float y = 1.8f + (W * u) / (W + u);
  return (x >= 0.0f) ? y : -y;
}

// Shared control-rate TPT SVF coefficient update (runs every 8 samples = 5.51 kHz per active voice)
__attribute__((noinline, optimize("Os"))) void instUpdateVoiceSvfCoeffsSlow(FmVoice &v, const FmInstEnvRates &er) {
  float fltMod = instEffectiveFltMod(er.fltAmt, v.fltEnv);
  if (fltMod < 0.0f) fltMod = 0.0f;
  else if (fltMod > 1.0f) fltMod = 1.0f;
  const float effOpen = er.svfCutNorm * fltMod;

  if (effOpen <= 0.0001f) {
    v.svfMode = 3u;
    v.svfTaperQ8 = 0u;
    return;
  }
  if (er.lastFilter.res == 0u && effOpen >= 0.995f) {
    v.svfMode = 0u;
    v.svfTaperQ8 = 255u;
    return;
  }

  if (effOpen < 0.02f) {
    int q = (int)(effOpen * (255.0f / 0.02f) + 0.5f);
    v.svfTaperQ8 = (uint8_t)constrain(q, 1, 254);
  } else {
    v.svfTaperQ8 = 255u;
  }

  // Option A: effOpen == 1.0 is completely open for both LP (high Hz) and HP (low Hz)
  const float freqNorm = (er.fltType == (uint8_t)InstFilterType::HighPass)
                             ? (1.0f - effOpen)
                             : effOpen;
  const float pos = freqNorm * (float)SVF_G_LUT_STEPS;
  const uint32_t idx = min((uint32_t)pos, SVF_G_LUT_STEPS - 1u);
  const float frac = pos - (float)idx;
  const float g0 = svfGLut.v[idx];
  const float g = g0 + frac * (svfGLut.v[idx + 1u] - g0);

  const float a1 = 1.0f / (1.0f + g * (g + er.svfK));
  const float a2 = g * a1;
  v.svfA1 = a1;
  v.svfA2 = a2;
  v.svfA3 = g * a2;
  v.svfMode = (er.fltType == (uint8_t)InstFilterType::HighPass) ? 2u : 1u;
}

static inline void instUpdateVoiceSvfCoeffsFast(FmVoice &v, const FmInstEnvRates &er) {
  if (er.svfStaticBypass) {
    v.svfMode = 0u;
    return;
  }
  if ((v.svfSubPhase++ & 7u) == 0u) {
    instUpdateVoiceSvfCoeffsSlow(v, er);
  }
}

static __attribute__((noinline)) float instStepVoiceTptSvfChan(float x, float a1, float a2, float a3,
                                                               float k, uint8_t mode,
                                                               float &s1, float &s2) {
  const float v3 = x - s2;
  const float v1 = softLimitVoiceSvf(a1 * s1 + a2 * v3);
  const float v2 = s2 + a2 * s1 + a3 * v3;
  s1 = (v1 + v1) - s1;
  s2 = (v2 + v2) - s2;
  return (mode == 2u) ? (x - k * v1 - v2) : v2;
}

__attribute__((noinline)) float instApplyVoiceFilterActive(FmVoice &v, const FmInstEnvRates &er, float rawSample) {
  instUpdateVoiceSvfCoeffsFast(v, er);
  const uint8_t mode = v.svfMode;
  if (mode == 0u) {
    v.fltLp1 = 0.0f;
    v.fltLp2 = 0.0f;
    return rawSample;
  }
  if (mode == 3u) {
    v.fltLp1 *= 0.95f;
    v.fltLp2 *= 0.95f;
    return 0.0f;
  }
  float out = instStepVoiceTptSvfChan(rawSample, v.svfA1, v.svfA2, v.svfA3,
                                      er.svfK, mode, v.fltLp1, v.fltLp2) * er.svfQComp;
  if (__builtin_expect(v.svfTaperQ8 < 255u, 0)) {
    out *= (float)v.svfTaperQ8 * (1.0f / 255.0f);
  }
  return out;
}

__attribute__((noinline)) void instApplyVoiceStereoFilterActive(FmVoice &v, const FmInstEnvRates &er,
                                                                float rawL, float rawR,
                                                                float &filtL, float &filtR) {
  instUpdateVoiceSvfCoeffsFast(v, er);
  const uint8_t mode = v.svfMode;
  if (mode == 0u) {
    v.fltLp1 = 0.0f;
    v.fltLp2 = 0.0f;
    v.opPrev[0] = 0.0f;
    v.opPrev[1] = 0.0f;
    filtL = rawL;
    filtR = rawR;
    return;
  }
  if (mode == 3u) {
    v.fltLp1 *= 0.95f;
    v.fltLp2 *= 0.95f;
    v.opPrev[0] *= 0.95f;
    v.opPrev[1] *= 0.95f;
    filtL = 0.0f;
    filtR = 0.0f;
    return;
  }
  const float a1 = v.svfA1;
  const float a2 = v.svfA2;
  const float a3 = v.svfA3;
  const float k  = er.svfK;
  float gComp = er.svfQComp;
  if (__builtin_expect(v.svfTaperQ8 < 255u, 0)) {
    gComp *= (float)v.svfTaperQ8 * (1.0f / 255.0f);
  }
  filtL = instStepVoiceTptSvfChan(rawL, a1, a2, a3, k, mode, v.fltLp1, v.fltLp2) * gComp;
  if (rawR == rawL) {
    v.opPrev[0] = v.fltLp1;
    v.opPrev[1] = v.fltLp2;
    filtR = filtL;
  } else {
    filtR = instStepVoiceTptSvfChan(rawR, a1, a2, a3, k, mode, v.opPrev[0], v.opPrev[1]) * gComp;
  }
}

const FmVoice *fmSynthVoiceAt(int voiceIdx) {
  if (voiceIdx < 0 || voiceIdx >= NUM_FM_VOICES) return nullptr;
  return &voices[voiceIdx];
}

FLASHMEM bool fmSynthIsNoteActive(int instIdx, uint8_t note) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx && voices[i].note == note) return true;
  }
  return false;
}

// ============================================================================
// Slot, Preset & Lifecycle Management
// ============================================================================
FLASHMEM static void sanitizeInstName(const char *in, char *out, size_t outSz, int fallbackSlot = 0, InstType t = InstType::Fm2Op) {
  if (outSz == 0) return;
  sanitizeIdentifierName(in, out, outSz, false);
  if (out[0] == '\0') {
    const InstEngineOps *ops = instEngineForType(t);
    const char *pfx = ops ? ops->defaultPrefix : "FM";
    snprintf(out, outSz, "%s_%02d", pfx, constrain(fallbackSlot + 1, 1, 99));
  }
}

FLASHMEM const FmPatch &fmSynthDefaultPatch(InstType type) {
  const InstEngineOps *ops = instEngineForType(type);
  if (!ops) ops = &instFm2OpEngine();
  return ops->defaultPatch();
}

FmPatch &fmSynthPatch(int instIdx) {
  return patches[constrain(instIdx, 0, NUM_INSTRUMENTS - 1)];
}

uint8_t instGetTape(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return 0;
  return instTapePct[instIdx];
}

FLASHMEM void instSetTape(int instIdx, int pct) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instTapePct[instIdx] = (uint8_t)constrain(pct, 0, (int)INST_FX_MAX);
  syncInstSlotInsertParams(instIdx, instTapePct[instIdx], instCompPct[instIdx]);
}

uint8_t instGetComp(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return 0;
  return instCompPct[instIdx];
}

FLASHMEM void instSetComp(int instIdx, int pct) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instCompPct[instIdx] = (uint8_t)constrain(pct, 0, (int)INST_FX_MAX);
  syncInstSlotInsertParams(instIdx, instTapePct[instIdx], instCompPct[instIdx]);
}

FLASHMEM bool fmSynthIsSlotEmpty(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return true;
  return instEngineForType((InstType)patches[instIdx].type) == nullptr;
}

static void refreshInstEnvelopeRates(int instIdx, const FmPatch &p);

FLASHMEM InstFilterParams instGetFilter(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return defaultInstFilterParams();
  return instFilter[instIdx];
}

FLASHMEM uint8_t instGetFilterType(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return (uint8_t)InstFilterType::LowPass;
  return instFilter[instIdx].type;
}

FLASHMEM void instSetFilterType(int instIdx, int type) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instFilter[instIdx].type = (uint8_t)constrain(type, 0, NUM_INST_FILTER_TYPES - 1);
  refreshInstEnvelopeRates(instIdx, patches[instIdx]);
}

FLASHMEM uint8_t instGetFilterCutoff(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return INST_FILTER_DEF_CUT;
  return instFilter[instIdx].cutoff;
}

FLASHMEM void instSetFilterCutoff(int instIdx, int cutoff) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instFilter[instIdx].cutoff = (uint8_t)constrain(cutoff, 0, (int)INST_FILTER_CUT_MAX);
  refreshInstEnvelopeRates(instIdx, patches[instIdx]);
}

FLASHMEM uint8_t instGetFilterRes(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return INST_FILTER_DEF_RES;
  return instFilter[instIdx].res;
}

FLASHMEM void instSetFilterRes(int instIdx, int res) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instFilter[instIdx].res = (uint8_t)constrain(res, 0, (int)INST_FILTER_RES_MAX);
  refreshInstEnvelopeRates(instIdx, patches[instIdx]);
}

static inline void syncInstCurLevel(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  int lvl = constrain(instPatchLevel(patches[instIdx]), 0, (int)VOLUME_MAX);
  instCurLevel[instIdx] = INST_LEVEL_LUT[lvl];
  refreshInstEnvelopeRates(instIdx, patches[instIdx]);
}

FLASHMEM void fmSynthResetToDefault(int instIdx, bool keepName) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  InstType curType = (InstType)patches[instIdx].type;
  const InstEngineOps *ops = instEngineForType(curType);
  if (!ops) {
    ops = &instFm2OpEngine();
    curType = ops->type;
  }

  char savedName[MAX_SONG_NAME_LEN + 1] = {};
  if (keepName && patches[instIdx].name[0] != '\0') {
    memcpy(savedName, patches[instIdx].name, sizeof(savedName));
  }
  const FmPatch &src = ops->defaultPatch();
  memcpy(&patches[instIdx], &src, sizeof(FmPatch));
  patches[instIdx].type = (uint8_t)curType;
  if (keepName && savedName[0] != '\0') {
    memcpy(patches[instIdx].name, savedName, sizeof(savedName));
  } else {
    snprintf(patches[instIdx].name, sizeof(patches[instIdx].name), "%s_%02d", ops->defaultPrefix, instIdx + 1);
  }
  if (curType == InstType::Sampler) {
    samplerClearSlot(instIdx);
  }
  if (curType == InstType::SoundFont) {
    sf2UnloadFile(instIdx);
  }
  instTapePct[instIdx] = 0;
  instCompPct[instIdx] = 0;
  instFilter[instIdx] = defaultInstFilterForType(curType);
  instInsertTailBlocks[instIdx] = 0;
  tailFxInstMask &= (uint8_t)~(1u << instIdx);
  resetInstDriveState(instIdx);
  syncInstCurLevel(instIdx);
}

FLASHMEM void fmSynthCreateInSlot(int instIdx, InstType type) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  fmSynthSilenceInst(instIdx);
  instInsertTailBlocks[instIdx] = 0;
  tailFxInstMask &= (uint8_t)~(1u << instIdx);
  resetInstDriveState(instIdx);
  samplerClearSlot(instIdx);
  sf2ClearSlot(instIdx);
  instMidiMapClearInst(instIdx);
  instTapePct[instIdx] = 0;
  instCompPct[instIdx] = 0;
  const InstEngineOps *ops = instEngineForType(type);
  instFilter[instIdx] = ops ? defaultInstFilterForType(ops->type) : defaultInstFilterParams();
  if (ops) {
    const FmPatch &src = ops->defaultPatch();
    memcpy(&patches[instIdx], &src, sizeof(FmPatch));
    patches[instIdx].type = (uint8_t)ops->type;
    snprintf(patches[instIdx].name, sizeof(patches[instIdx].name), "%s_%02d", ops->defaultPrefix, instIdx + 1);
  } else {
    memset(&patches[instIdx], 0, sizeof(FmPatch));
    patches[instIdx].type = (uint8_t)InstType::None;
  }
  syncInstCurLevel(instIdx);
  instMidiMapRebuildMask();
}

FLASHMEM void fmSynthDeleteSlot(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  fmSynthSilenceInst(instIdx);
  instInsertTailBlocks[instIdx] = 0;
  tailFxInstMask &= (uint8_t)~(1u << instIdx);
  resetInstDriveState(instIdx);
  samplerClearSlot(instIdx);
  sf2ClearSlot(instIdx);
  instMidiMapClearInst(instIdx);
  instTapePct[instIdx] = 0;
  instCompPct[instIdx] = 0;
  instFilter[instIdx] = defaultInstFilterParams();
  memset(&patches[instIdx], 0, sizeof(FmPatch));
  patches[instIdx].type = (uint8_t)InstType::None;
  instCurLevel[instIdx] = 1.0f;
  instMidiMapRebuildMask();
}

FLASHMEM bool fmSynthCopySlot(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (fmSynthIsSlotEmpty(instIdx)) return false;
  clipboardPatch = patches[instIdx];
  clipboardTapePct = instTapePct[instIdx];
  clipboardCompPct = instCompPct[instIdx];
  clipboardFilter = instFilter[instIdx];
  samplerCopySlot(instIdx);
  sf2CopySlot(instIdx);
  instMidiMapCopyInst(instIdx);
  clipboardValid = true;
  return true;
}

FLASHMEM bool fmSynthPasteSlot(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || !clipboardValid) return false;
  fmSynthSilenceInst(instIdx);
  instInsertTailBlocks[instIdx] = 0;
  resetInstDriveState(instIdx);
  patches[instIdx] = clipboardPatch;
  instTapePct[instIdx] = clipboardTapePct;
  instCompPct[instIdx] = clipboardCompPct;
  instFilter[instIdx] = clipboardFilter;
  syncInstSlotInsertParams(instIdx, instTapePct[instIdx], instCompPct[instIdx]);
  syncInstCurLevel(instIdx);
  samplerPasteSlot(instIdx);
  sf2PasteSlot(instIdx);
  instMidiMapPasteInst(instIdx);
  return true;
}

FLASHMEM bool fmSynthHasClipboard() {
  return clipboardValid;
}

FLASHMEM void fmSynthResetAll() {
  instBrowserModalOpen = false;
  sysPresetsModalOpen = false;
  sysPresetsInHeader = false;
  sysPresetsCol = SYS_PRESET_ACT_EDIT;
  sysPresetDelConfirmIdx = -1;
  typePresetModalOpen = false;
  presetEditActive = false;
  presetEditSongMode = false;
  presetEditOrigWasEmpty = true;
  presetEditSlot = -1;
  presetEditFocusInstName[0] = '\0';
  presetEditRemoveTempFile();
  previewModalFlags = 0;
  instPreviewPlayHeld = false;
  instPreviewPlayReleasePending = false;
  instPreviewPlaySlot = -1;
  noInterrupts();
  instPreviewCursorReady = false;
  instPreviewSlot = -1;
  interrupts();
  instPreviewLoadedPath[0] = '\0';
  instPreviewBackupActive = false;
  instPreviewBackupOnSd = false;
  instPreviewBackupSlot = -1;
  instPreviewSysSlot = -1;
  instPreviewRemoveTempFile();
  fmSynthAllNotesOff();
  samplerResetAll();
  sf2ResetAll();
  instMidiMapResetAll();
  ndSynthResetAllVoices();
  resetInstFxState();
  instFxTailFrames = 0;
  instFxSilentBlocks = 0;
  instLimTailFrames = 0;
  tailFxInstMask = 0;
  lastFxMidiTrack = -1;
  lastCapMidiTrack = -1;
  lastExclusiveCapTrack = -1;
  memset(instInsertTailBlocks, 0, sizeof(instInsertTailBlocks));
  instBusLimiter.reset();
  instCapLimiter.reset();
  latchedDroneMask = 0;
  autoDroneMask = 0;
  memset(instTapePct, 0, sizeof(instTapePct));
  memset(instCompPct, 0, sizeof(instCompPct));
  memset(&clipboardPatch, 0, sizeof(clipboardPatch));
  chokedVoiceMask = 0;
  clipboardTapePct = 0;
  clipboardCompPct = 0;
  clipboardFilter = defaultInstFilterParams();
  clipboardValid = false;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    memset(&patches[i], 0, sizeof(FmPatch));
    patches[i].type = (uint8_t)InstType::None;
    instFilter[i] = defaultInstFilterParams();
    instRt[i].pitchBendRatio = 1.0f;
    instRt[i].modWheelBoost = 0.0f;
    instRt[i].sustainPedal = false;
    instCurLevel[i] = 1.0f;
    memset(&instEnvRates[i].lastAmp, 0xFF, sizeof(InstEnvParams));
    memset(&instEnvRates[i].lastFlt, 0xFF, sizeof(InstEnvParams));
    instEnvRates[i].lastFilter = { 0xFFu, 0xFFu, 0xFFu };
  }
}

FLASHMEM void fmSynthInit() {
  instEngineLut[0] = nullptr;
  for (int i = 0; i < NUM_INST_TYPES; i++) {
    const InstEngineOps *ops = instEngineAt(i);
    if (ops && (uint8_t)ops->type <= (uint8_t)NUM_INST_TYPES) {
      instEngineLut[(uint8_t)ops->type] = ops;
    }
  }
  sf2Init();
  fmSynthResetAll();
}

// ============================================================================
// Voice Allocation, Envelope Rates (0..127) & Real-Time MIDI Control
// ============================================================================
FLASHMEM uint16_t instEnvAttackMs(uint8_t param) {
  float norm = constrain((int)param, 0, (int)INST_ENV_MAX) * (1.0f / (float)INST_ENV_MAX);
  float ms = 0.8f + 4999.2f * (norm * norm);
  return (uint16_t)(ms + 0.5f);
}

FLASHMEM uint16_t instEnvDecayReleaseMs(uint8_t param) {
  float norm = constrain((int)param, 0, (int)INST_ENV_MAX) * (1.0f / (float)INST_ENV_MAX);
  float ms = 4.0f + 9996.0f * (norm * norm);
  return (uint16_t)(ms + 0.5f);
}

FLASHMEM static float attackIncrementForParam127(uint8_t param) {
  float norm = constrain((int)param, 0, (int)INST_ENV_MAX) * (1.0f / (float)INST_ENV_MAX);
  // Quadratic control law for strong early response (max 5000 ms):
  // 0 -> 0.8 ms, 16 -> 80 ms, 32 -> 318 ms, 64 -> 1.27 s, 100 -> 3.10 s, 127 -> 5.00 s
  float sec = 0.0008f + 4.9992f * (norm * norm);
  return 1.0f / max(1.0f, sec * (float)SAMPLE_RATE_HZ);
}

FLASHMEM static float decayMultiplierForParam127(uint8_t param) {
  float norm = constrain((int)param, 0, (int)INST_ENV_MAX) * (1.0f / (float)INST_ENV_MAX);
  // Quadratic control law for strong early response (max 10000 ms to -60 dB = exp(-6.9)):
  // 0 -> 4.0 ms, 16 -> 163 ms, 32 -> 639 ms, 64 -> 2.54 s, 100 -> 6.20 s, 127 -> 10.00 s
  float sec = 0.004f + 9.996f * (norm * norm);
  return expf(-6.907755f / max(1.0f, sec * (float)SAMPLE_RATE_HZ));
}

FLASHMEM __attribute__((noinline)) static void refreshInstEnvelopeRates(int instIdx, const FmPatch &p) {
  const int slot = constrain(instIdx, 0, NUM_INSTRUMENTS - 1);
  FmInstEnvRates &er = instEnvRates[slot];
  constexpr float invMax = 1.0f / (float)INST_ENV_MAX;
  if (memcmp(&er.lastAmp, &p.amp, sizeof(InstEnvParams)) != 0) {
    er.lastAmp   = p.amp;
    er.ampAmt    = constrain((int)p.amp.amt, 0, (int)INST_ENV_MAX) * invMax;
    er.ampAtkInc = attackIncrementForParam127(p.amp.attack);
    er.ampDecMul = decayMultiplierForParam127(p.amp.decay);
    er.ampSusLvl = constrain((int)p.amp.sustain, 0, (int)INST_ENV_MAX) * invMax;
    er.ampRelMul = decayMultiplierForParam127(p.amp.release);
  }
  const bool fltEnvChanged = (memcmp(&er.lastFlt, &p.flt, sizeof(InstEnvParams)) != 0);
  if (fltEnvChanged) {
    er.lastFlt   = p.flt;
    er.fltAmt    = constrain((int)p.flt.amt, 0, (int)INST_ENV_MAX) * invMax;
    er.fltAtkInc = attackIncrementForParam127(p.flt.attack);
    er.fltDecMul = decayMultiplierForParam127(p.flt.decay);
    er.fltSusLvl = constrain((int)p.flt.sustain, 0, (int)INST_ENV_MAX) * invMax;
    er.fltRelMul = decayMultiplierForParam127(p.flt.release);
  }
  const InstFilterParams &fltCfg = instFilter[slot];
  if (fltEnvChanged || memcmp(&er.lastFilter, &fltCfg, sizeof(InstFilterParams)) != 0) {
    er.lastFilter = fltCfg;
    er.fltType    = (fltCfg.type == (uint8_t)InstFilterType::HighPass) ? 1u : 0u;
    er.svfCutNorm = constrain((int)fltCfg.cutoff, 0, (int)INST_FILTER_CUT_MAX) * 0.01f;
    er.svfK       = instFilterDampingK(fltCfg.res);
    er.svfQComp   = instFilterQComp(fltCfg.res);
    er.fltEnvModActive = ((p.flt.amt > 0u) &&
                          (p.flt.attack > 0u || p.flt.sustain < INST_ENV_MAX || p.flt.release < INST_ENV_MAX))
                             ? 1u
                             : 0u;
    er.svfStaticBypass = (fltCfg.cutoff >= INST_FILTER_CUT_MAX && fltCfg.res == 0u && p.flt.amt == 0u) ? 1u : 0u;
  }
}

FLASHMEM void fmSynthRefreshEnvelopeRates(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  refreshInstEnvelopeRates(instIdx, patches[instIdx]);
}

static inline uint32_t noteToBaseStep(uint8_t note) {
  uint32_t n = note & 0x7Fu;
  uint32_t oct = n / 12u;
  uint32_t semi = n - oct * 12u;
  uint32_t step9 = semitoneStepOct9[semi];
  if (oct < 9u) {
    uint32_t sh = 9u - oct;
    return (step9 + (1u << (sh - 1u))) >> sh;
  }
  if (oct > 9u) {
    return step9 << 1;
  }
  return step9;
}

static inline float fastExp2Small(float x) {
  return 1.0f + x * (0.6931472f + x * (0.2402265f + x * 0.0555041f));
}

static inline uint8_t packSynthInstTrack(int instIdx, uint8_t midiTrack) {
  uint8_t mNib = (midiTrack < NUM_MIDI_TRACKS) ? midiTrack : 0x0Fu;
  return (uint8_t)(((uint8_t)instIdx & 0x07u) | (mNib << 4));
}

static inline int unpackSynthInst(uint8_t packed) {
  return (int)(packed & 0x07u);
}

static inline uint8_t unpackSynthMidiTrack(uint8_t packed) {
  uint8_t mNib = (packed >> 4) & 0x0Fu;
  return (mNib < NUM_MIDI_TRACKS) ? mNib : 0xFFu;
}

static inline bool enqueueSynthEvent(SynthEvType type, uint8_t packedInstTrack, uint8_t d1, uint8_t d2,
                                     uint8_t sampleOffset = 0, uint8_t streamIdx = 0xFFu, uint16_t streamGen = 0) {
  uint32_t irq = saveIrq();
  uint32_t h = synthEvHead;
  if (h - synthEvTail >= SYNTH_EV_RING_SIZE) {
    restoreIrq(irq);
    return false;
  }
  SynthEvent &ev = synthEvRing[h & SYNTH_EV_RING_MASK];
  ev.type = (uint8_t)type;
  ev.instIdx = packedInstTrack;
  ev.d1 = d1;
  ev.d2 = d2;
  ev.sampleOffset = sampleOffset;
  ev.streamIdx = streamIdx;
  ev.streamGen = streamGen;
  __asm__ volatile("" ::: "memory");
  synthEvHead = h + 1;
  restoreIrq(irq);
  return true;
}

FLASHMEM static void applySilenceInstInIsr(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  latchedDroneMask &= ~(uint8_t)(1u << instIdx);
  autoDroneMask &= ~(uint8_t)(1u << instIdx);
  instRt[instIdx].sustainPedal = false;
  instRt[instIdx].pitchBendRatio = 1.0f;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx) {
      voices[i].gate = false;
      voices[i].sustained = false;
      voices[i].ampStage = EnvStage::Release;
      voices[i].fltStage = EnvStage::Release;
      chokedVoiceMask &= ~(1u << i);
    }
  }
  samplerSilenceInst(instIdx);
  if ((InstType)patches[instIdx].type == InstType::SoundFont) {
    sf2ResetPerformanceControllersInIsr(instIdx);
  }
  sf2SilenceInst(instIdx);
}

FLASHMEM static void applySilenceMidiTrackInIsr(int midiTrack) {
  if (midiTrack < 0 || midiTrack >= NUM_MIDI_TRACKS) return;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active && voices[i].midiTrack == (uint8_t)midiTrack) {
      voices[i].gate = false;
      voices[i].sustained = false;
      voices[i].ampStage = EnvStage::Release;
      voices[i].fltStage = EnvStage::Release;
    }
  }
}

FLASHMEM __attribute__((noinline)) static bool handleNoiseDroneLatchOrAutoNoteOnSlow(
    int instIdx, uint8_t note, uint8_t velocity, uint32_t bStep, float vScale,
    bool isDroneLatch, uint8_t midiTrack) {
  int gatedIdx = -1;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx && voices[i].gate) {
      gatedIdx = i;
      break;
    }
  }
  if (gatedIdx >= 0) {
    FmVoice &gv = voices[gatedIdx];
    if (isDroneLatch && gv.note == note) {
      gv.gate = false;
      gv.sustained = false;
      gv.ampStage = EnvStage::Release;
      gv.fltStage = EnvStage::Release;
      latchedDroneMask &= ~(uint8_t)(1u << instIdx);
      return true;
    }
    gv.note = note;
    gv.velocity = velocity;
    gv.baseStep = bStep;
    gv.velScale = vScale;
    if (midiTrack < NUM_MIDI_TRACKS) {
      gv.midiTrack = midiTrack;
    }
    if (isDroneLatch) {
      latchedDroneMask |= (uint8_t)(1u << instIdx);
    }
    return true;
  }
  if (isDroneLatch) {
    latchedDroneMask |= (uint8_t)(1u << instIdx);
  }
  return false;
}

static void applyNoteOnInIsr(int instIdx, uint8_t note, uint8_t velocity,
                                      uint8_t sampleOffset, uint32_t samplerStreamIdx, uint32_t samplerStreamGen,
                                      uint8_t midiTrack = 0xFFu) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  const FmPatch &p = patches[instIdx];
  const InstType iType = (InstType)p.type;
  if (iType == InstType::None) return;

  const FmInstEnvRates &erCheck = instEnvRates[instIdx];
  if (memcmp(&erCheck.lastAmp, &p.amp, sizeof(InstEnvParams)) != 0 ||
      memcmp(&erCheck.lastFlt, &p.flt, sizeof(InstEnvParams)) != 0 ||
      memcmp(&erCheck.lastFilter, &instFilter[instIdx], sizeof(InstFilterParams)) != 0) {
    refreshInstEnvelopeRates(instIdx, p);
  }

  uint32_t bStep = noteToBaseStep(note);
  float velNorm = constrain((int)velocity, 1, 127) * (1.0f / 127.0f);
  float vScale = 0.35f + 0.65f * velNorm;
  const bool isNoiseDrone = (iType == InstType::NoiseDrone);
  const bool isDroneLatch = isNoiseDrone && (p.algorithm == (uint8_t)NdTrigMode::Latch);
  const bool isDroneAuto  = isNoiseDrone && (p.algorithm == (uint8_t)NdTrigMode::Auto);

  // In Noise Drone LATCH or AUTO mode, manage the continuous drone voice cleanly:
  //   - LATCH: pressing the same active gated note toggles the drone off; pressing a new note retunes it.
  //   - AUTO:  incoming MIDI notes retune an already-gated transport drone without retriggering envelopes.
  if (__builtin_expect(isDroneLatch || isDroneAuto, 0)) {
    if (handleNoiseDroneLatchOrAutoNoteOnSlow(instIdx, note, velocity, bStep, vScale, isDroneLatch, midiTrack)) {
      return;
    }
  }

  int chosen = -1;
  int instActiveCount = 0;

  // 1. Retrigger if the same note is already active on this instrument/track, and count active voices
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx) {
      instActiveCount++;
      if (chosen < 0 && voices[i].note == note &&
          (iType != InstType::SoundFont || sf2VoiceMatchesZone(i, (uint8_t)samplerStreamIdx)) &&
          (midiTrack >= NUM_MIDI_TRACKS || voices[i].midiTrack == midiTrack || voices[i].midiTrack >= NUM_MIDI_TRACKS)) {
        chosen = i;
      }
    }
  }

  // 1b. WAV Sampler Choke Groups: mute peer voices on the same instrument sharing the triggered key's choke group (1..4)
  if (iType == InstType::Sampler) {
    int trigKey = (int)note - (int)SAMPLER_BASE_NOTE;
    uint8_t trigChoke = (trigKey >= 0 && trigKey < SAMPLER_NUM_KEYS)
                            ? samplerGetKeyChokeGroup(instIdx, trigKey)
                            : 0u;
    if (trigChoke > 0u) {
      for (int i = 0; i < NUM_FM_VOICES; i++) {
        if (i == chosen) continue;
        if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx && voices[i].note != note) {
          int peerKey = (int)voices[i].note - (int)SAMPLER_BASE_NOTE;
          if (peerKey >= 0 && peerKey < SAMPLER_NUM_KEYS &&
              samplerGetKeyChokeGroup(instIdx, peerKey) == trigChoke) {
            voices[i].gate = false;
            voices[i].sustained = false;
            voices[i].ampStage = EnvStage::Release;
            voices[i].fltStage = EnvStage::Release;
            chokedVoiceMask |= (1u << i);
          }
        }
      }
    }
  }

  // 2. If below per-instrument polyphony cap (8), pick any idle voice in the 32-voice global pool
  if (chosen < 0 && instActiveCount < VOICES_PER_INSTRUMENT) {
    for (int i = 0; i < NUM_FM_VOICES; i++) {
      if (!voices[i].active) {
        chosen = i;
        break;
      }
    }
  }

  const int recMidiTrk = midiSeqAudioRecTargetTrack();
  const bool protectRecTrk = (recMidiTrk >= 0 && recMidiTrk < NUM_MIDI_TRACKS &&
                              midiTrack != (uint8_t)recMidiTrk);
  auto voiceStealScore = [&](const FmVoice &cand) -> float {
    const float recPenalty = (protectRecTrk && cand.midiTrack == (uint8_t)recMidiTrk) ? 500.0f : 0.0f;
    if (!cand.gate && !cand.sustained) {
      return recPenalty + cand.ampEnv; // 0.0..1.0: quietest releasing tail first
    }
    if (!cand.gate && cand.sustained) {
      return recPenalty + 2.0f + cand.ampEnv; // 2.0..3.0: pedal-sustained tail next
    }
    uint32_t ageTicks = voiceCounter - cand.age;
    if (ageTicks <= 1u) {
      // Protect voices triggered on this exact multi-zone Note-On or immediate microsecond
      return 1000.0f + recPenalty;
    }
    // Among gated voices, steal the OLDEST voice (largest ageTicks -> smallest score)
    return recPenalty + 10.0f - min(5.0f, (float)ageTicks * 0.01f);
  };

  // 3. If this instrument already has 8 active voices, steal the best candidate on THIS instrument
  if (chosen < 0 && instActiveCount >= VOICES_PER_INSTRUMENT) {
    float bestScore = 1e9f;
    for (int i = 0; i < NUM_FM_VOICES; i++) {
      if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx) {
        float score = voiceStealScore(voices[i]);
        if (score < bestScore) {
          bestScore = score;
          chosen = i;
        }
      }
    }
  }

  // 4. Otherwise all 32 global voices are busy; steal the best candidate across the pool
  if (chosen < 0) {
    float bestScore = 1e9f;
    chosen = 0;
    for (int i = 0; i < NUM_FM_VOICES; i++) {
      float score = voiceStealScore(voices[i]);
      if (score < bestScore) {
        bestScore = score;
        chosen = i;
      }
    }
  }

  FmVoice &v = voices[chosen];
  chokedVoiceMask &= ~(1u << chosen);
  const bool wasActive = v.active;
  const InstType prevVoiceType = wasActive ? (InstType)patches[v.instIdx].type : InstType::None;
  const bool wasActiveSf2 = wasActive && (prevVoiceType == InstType::SoundFont);
  int16_t stolenSmpPrevL = 0;
  int16_t stolenSmpPrevR = 0;
  // Release any active shared stream owned by a stolen Sampler voice before repurposing
  if (wasActive && prevVoiceType == InstType::Sampler && v.opPhase[0] < SHARED_NUM_STREAMS) {
    SamplerStream *oldSt = samplerStreamSlot(v.opPhase[0]);
    if (oldSt && oldSt->generation == v.opPhase[1]) {
      if (v.opPhase[0] != samplerStreamIdx) {
        stolenSmpPrevL = oldSt->prevOutL;
        stolenSmpPrevR = oldSt->prevOutR;
        oldSt->prevOutL = 0;
        oldSt->prevOutR = 0;
        oldSt->declickRem = 0;
      }
      oldSt->active = false;
      oldSt->pendingVoice = false;
      oldSt->loopLockedInRing = false;
    }
  }
  const bool wasQuiet = (!wasActive || v.ampEnv < 0.02f);
  const bool changedInst = (wasActive && v.instIdx != (uint8_t)instIdx);
  const bool sameNoteRetrig = (wasActive && !changedInst && v.note == note);
  v.active = true;
  v.instIdx = (uint8_t)instIdx;
  v.midiTrack = (midiTrack < NUM_MIDI_TRACKS) ? midiTrack : 0xFFu;
  v.note = note;
  v.velocity = velocity;
  v.gate = true;
  v.sustained = false;
  v.startSampleOffset = (wasQuiet || changedInst || iType == InstType::Sampler || iType == InstType::SoundFont)
                            ? ((sampleOffset < AUDIO_BLOCK_SAMPLES) ? sampleOffset : 0)
                            : 0;
  v.age = ++voiceCounter;
  v.baseStep = bStep;
  v.velScale = vScale;
  v.svfSubPhase = 0;
  v.svfMode = 0;
  v.svfTaperQ8 = 255;

  v.ampStage = EnvStage::Attack;
  v.fltStage = EnvStage::Attack;
  if (iType == InstType::Sampler) {
    v.ampEnv = 0.0f;
    v.fltEnv = 0.0f;
    v.opPhase[0] = samplerStreamIdx;
    v.opPhase[1] = samplerStreamGen;
    v.pdCycleParity = 0;
    v.opPrev[0] = 0.0f;
    v.opPrev[1] = 0.0f;
    v.fltLp1 = 0.0f;
    v.fltLp2 = 0.0f;
    samplerActivateStream(samplerStreamIdx, samplerStreamGen, chosen, stolenSmpPrevL, stolenSmpPrevR);
  } else if (iType == InstType::SoundFont) {
    v.ampEnv = 0.0f;
    v.fltEnv = 0.0f;
    v.pdCycleParity = 0;
    v.opPrev[0] = 0.0f;
    v.opPrev[1] = 0.0f;
    v.fltLp1 = 0.0f;
    v.fltLp2 = 0.0f;
    sf2InitVoiceInIsr(chosen, v, p, (uint8_t)samplerStreamIdx, (uint16_t)samplerStreamGen, wasActiveSf2);
  } else if (wasQuiet || changedInst) {
    v.ampEnv = 0.0f;
    v.fltEnv = 0.0f;
    v.opPhase[0] = 0;
    v.opPhase[1] = 0;
    v.pdCycleParity = 0;
    v.opPrev[0] = 0.0f;
    v.opPrev[1] = 0.0f;
    v.fltLp1 = 0.0f;
    v.fltLp2 = 0.0f;
    if (isNoiseDrone) {
      ndSynthResetVoice(chosen);
    }
  } else {
    (void)sameNoteRetrig;
    // Same-instrument polyphonic voice steal / retrigger: keep oscillator phase,
    // SVF state, and instantaneous ampEnv continuous (zero step click).
  }
}

static void applyNoteOffInIsr(int instIdx, uint8_t note, uint8_t midiTrack = 0xFFu) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  const FmPatch &p = patches[instIdx];
  const InstType iType = (InstType)p.type;
  if (iType == InstType::NoiseDrone &&
      (p.algorithm == (uint8_t)NdTrigMode::Latch || p.algorithm == (uint8_t)NdTrigMode::Auto)) {
    return;
  }
  const bool isSampler = (iType == InstType::Sampler);
  const bool playToEndOnRelease = isSampler &&
      (p.algorithm == (uint8_t)SamplerPressMode::Once ||
       p.algorithm == (uint8_t)SamplerPressMode::RepThru);

  bool pedal = instRt[instIdx].sustainPedal;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    FmVoice &v = voices[i];
    if (v.active && v.instIdx == (uint8_t)instIdx && v.note == note && v.gate &&
        (midiTrack >= NUM_MIDI_TRACKS || v.midiTrack == midiTrack || v.midiTrack >= NUM_MIDI_TRACKS)) {
      v.gate = false;
      const bool playToEnd = playToEndOnRelease ||
                             (iType == InstType::SoundFont && sf2PlayToEndOnRelease(instIdx, i, p));
      if (pedal) {
        v.sustained = true;
      } else if (!playToEnd) {
        v.ampStage = EnvStage::Release;
        v.fltStage = EnvStage::Release;
      }
    }
  }
}

static void applyCcInIsr(int instIdx, uint8_t cc, uint8_t val) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  val &= 0x7F;
  if (cc == 120 || cc == 123) {
    applySilenceInstInIsr(instIdx);
    if (cc == 120) {
      for (int i = 0; i < NUM_FM_VOICES; i++) {
        if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx) {
          voices[i].active = false;
          voices[i].ampStage = EnvStage::Idle;
          voices[i].fltStage = EnvStage::Idle;
        }
      }
    }
    return;
  }
  if (instMidiMapHasRoutedCc(instIdx, cc)) {
    return;
  }
  if (cc == 1) {
    instRt[instIdx].modWheelBoost = (float)val * (1.0f / 127.0f);
  } else if (cc == 64) {
    bool down = (val >= 64);
    const FmPatch &p = patches[instIdx];
    const InstType iType = (InstType)p.type;
    const bool isSampler = (iType == InstType::Sampler);
    const bool playToEndOnRelease = isSampler &&
        (p.algorithm == (uint8_t)SamplerPressMode::Once ||
         p.algorithm == (uint8_t)SamplerPressMode::RepThru);
    instRt[instIdx].sustainPedal = down;
    if (!down) {
      for (int i = 0; i < NUM_FM_VOICES; i++) {
        FmVoice &v = voices[i];
        if (v.active && v.instIdx == (uint8_t)instIdx && v.sustained) {
          v.sustained = false;
          const bool playToEnd = playToEndOnRelease ||
                                 (iType == InstType::SoundFont && sf2PlayToEndOnRelease(instIdx, i, p));
          if (!v.gate && !playToEnd) {
            v.ampStage = EnvStage::Release;
            v.fltStage = EnvStage::Release;
          }
        }
      }
    }
  }
  if ((InstType)patches[instIdx].type == InstType::SoundFont) {
    sf2HandleCcInIsr(instIdx, cc, val);
  }
}

static void applyPitchBendInIsr(int instIdx, uint8_t lsb, uint8_t msb) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  int bend = ((int)(msb & 0x7F) << 7) | (int)(lsb & 0x7F);
  float norm = (float)(bend - 8192) * (1.0f / 8192.0f); // -1.0 .. +1.0 (+/- 2 semitones)
  instRt[instIdx].pitchBendRatio = fastExp2Small(norm * (2.0f / 12.0f));
  if ((InstType)patches[instIdx].type == InstType::SoundFont) {
    sf2HandlePitchBendInIsr(instIdx, lsb, msb);
  }
}

static void fmSynthProcessQueuedEvents() {
  while (synthEvTail != synthEvHead) {
    uint32_t t = synthEvTail;
    SynthEvent ev = synthEvRing[t & SYNTH_EV_RING_MASK];
    __asm__ volatile("" ::: "memory");
    synthEvTail = t + 1;

    int instIdx = unpackSynthInst(ev.instIdx);
    uint8_t midiTrack = unpackSynthMidiTrack(ev.instIdx);
    switch ((SynthEvType)ev.type) {
      case SynthEvType::NoteOn:
        applyNoteOnInIsr(instIdx, ev.d1, ev.d2, ev.sampleOffset, ev.streamIdx, ev.streamGen, midiTrack);
        break;
      case SynthEvType::NoteOff:
        applyNoteOffInIsr(instIdx, ev.d1, midiTrack);
        break;
      case SynthEvType::ControlChange:
        applyCcInIsr(instIdx, ev.d1, ev.d2);
        break;
      case SynthEvType::PitchBend:
        applyPitchBendInIsr(instIdx, ev.d1, ev.d2);
        break;
    }
  }
}

__attribute__((noinline)) static bool fmSynthNoteOnSoundFontSlow(
    int instIdx, const FmPatch &p, uint8_t note, uint8_t velocity,
    uint8_t sampleOffset, bool allowSdIo, uint8_t midiTrack) {
  uint8_t zoneIds[2] = {};
  int nZones = sf2MatchNoteZones(instIdx, note & 0x7Fu, velocity & 0x7Fu, zoneIds);
  if (nZones <= 0) {
    return true;
  }
  uint8_t evTags[2] = {};
  uint16_t evGens[2] = {};
  int readyCount = 0;
  for (int k = 0; k < nZones; k++) {
    if (!sf2PrepareZoneVoiceOn(instIdx, zoneIds[k], allowSdIo, evTags[readyCount], evGens[readyCount])) {
      if (!allowSdIo) {
        return false; // ISR uncached 41st+ drum zone: defer cleanly to loop()
      }
      continue;
    }
    readyCount++;
  }
  if (readyCount <= 0) {
    return true;
  }
  if (allowSdIo) {
    refreshInstEnvelopeRates(instIdx, p);
  }
  const uint8_t packedDest = packSynthInstTrack(instIdx, midiTrack);
  for (int k = 0; k < readyCount; k++) {
    enqueueSynthEvent(SynthEvType::NoteOn, packedDest,
                      note & 0x7Fu, velocity & 0x7Fu,
                      sampleOffset, evTags[k], evGens[k]);
  }
  return true;
}

bool fmSynthNoteOn(int instIdx, uint8_t note, uint8_t velocity, uint8_t sampleOffset,
                            bool allowSdIo, uint8_t midiTrack) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return true;
  const FmPatch &p = patches[instIdx];
  const InstType iType = (InstType)p.type;
  if (iType == InstType::None) return true;
  if (velocity == 0) {
    fmSynthNoteOff(instIdx, note, sampleOffset, midiTrack);
    return true;
  }
  if (synthEvHead - synthEvTail >= SYNTH_EV_RING_SIZE - 8) {
    return true;
  }

  if (iType == InstType::SoundFont) {
    return fmSynthNoteOnSoundFontSlow(instIdx, p, note, velocity, sampleOffset, allowSdIo, midiTrack);
  }

  uint32_t samplerStreamIdx = 0xFFu;
  uint32_t samplerStreamGen = 0;
  if (iType == InstType::Sampler) {
    int keyIdx = samplerNoteToKeyForInst(instIdx, note);
    if (keyIdx < 0 || !samplerHasSample(instIdx, keyIdx)) {
      return true;
    }
    if (!samplerPrepareVoiceOn(instIdx, note, samplerStreamIdx, samplerStreamGen, allowSdIo)) {
      return allowSdIo; // false when allowSdIo == false (ISR cache miss -> defer to main thread)
    }
  }
  if (allowSdIo) {
    refreshInstEnvelopeRates(instIdx, p);
  }

  enqueueSynthEvent(SynthEvType::NoteOn, packSynthInstTrack(instIdx, midiTrack),
                    note & 0x7Fu, velocity & 0x7Fu,
                    sampleOffset, (uint8_t)samplerStreamIdx, (uint16_t)samplerStreamGen);
  return true;
}

void fmSynthNoteOff(int instIdx, uint8_t note, uint8_t sampleOffset, uint8_t midiTrack) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  const FmPatch &p = patches[instIdx];
  const InstType iType = (InstType)p.type;
  if (iType == InstType::None) return;
  if (iType == InstType::NoiseDrone &&
      (p.algorithm == (uint8_t)NdTrigMode::Latch || p.algorithm == (uint8_t)NdTrigMode::Auto)) {
    return;
  }
  if (!enqueueSynthEvent(SynthEvType::NoteOff, packSynthInstTrack(instIdx, midiTrack),
                         note & 0x7Fu, 0, sampleOffset)) {
    uint32_t irq = saveIrq();
    applyNoteOffInIsr(instIdx, note & 0x7Fu, midiTrack);
    restoreIrq(irq);
  }
}

void fmSynthPitchBend(int instIdx, uint8_t lsb, uint8_t msb, uint8_t midiTrack) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  enqueueSynthEvent(SynthEvType::PitchBend, packSynthInstTrack(instIdx, midiTrack), lsb & 0x7Fu, msb & 0x7Fu);
}

void fmSynthCC(int instIdx, uint8_t cc, uint8_t val, uint8_t midiTrack) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instMidiMapApplyRoutedCc(instIdx, cc & 0x7Fu, val & 0x7Fu);
  enqueueSynthEvent(SynthEvType::ControlChange, packSynthInstTrack(instIdx, midiTrack), cc & 0x7Fu, val & 0x7Fu);
}

FLASHMEM void fmSynthSilenceInst(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  noInterrupts();
  fmSynthProcessQueuedEvents();
  applySilenceInstInIsr(instIdx);
  interrupts();
}

FLASHMEM void fmSynthReleaseDirectVoices(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  if (transport.mode != TransportMode::Running) {
    fmSynthSilenceInst(instIdx);
    return;
  }
  noInterrupts();
  fmSynthProcessQueuedEvents();
  latchedDroneMask &= ~(uint8_t)(1u << instIdx);
  instRt[instIdx].sustainPedal = false;
  instRt[instIdx].pitchBendRatio = 1.0f;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active && voices[i].instIdx == (uint8_t)instIdx && voices[i].midiTrack >= NUM_MIDI_TRACKS) {
      voices[i].gate = false;
      voices[i].sustained = false;
      voices[i].ampStage = EnvStage::Release;
      voices[i].fltStage = EnvStage::Release;
    }
  }
  interrupts();
}

FLASHMEM void fmSynthSilenceMidiTrack(int midiTrack) {
  if (midiTrack < 0 || midiTrack >= NUM_MIDI_TRACKS) return;
  noInterrupts();
  fmSynthProcessQueuedEvents();
  applySilenceMidiTrackInIsr(midiTrack);
  interrupts();
}

FLASHMEM void fmSynthAllNotesOff() {
  const bool keepAutoDrones = (transport.mode == TransportMode::Running);
  noInterrupts();
  fmSynthProcessQueuedEvents();
  latchedDroneMask = 0;
  if (!keepAutoDrones) {
    autoDroneMask = 0;
  }
  for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
    instRt[inst].sustainPedal = false;
    instRt[inst].pitchBendRatio = 1.0f;
    instRt[inst].modWheelBoost = 0.0f;
    if ((InstType)patches[inst].type == InstType::SoundFont) {
      sf2ResetPerformanceControllersInIsr(inst);
    }
  }
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    uint8_t inst = voices[i].instIdx;
    if (keepAutoDrones && inst < NUM_INSTRUMENTS && (autoDroneMask & (uint8_t)(1u << inst)) != 0) {
      continue;
    }
    voices[i].gate = false;
    voices[i].sustained = false;
    voices[i].ampStage = EnvStage::Release;
    voices[i].fltStage = EnvStage::Release;
  }
  chokedVoiceMask = 0;
  samplerStopAllStreams();
  sf2StopAllStreams();
  interrupts();
  auditionInst = -1;
  auditionCount = 0;
}

FLASHMEM static void releaseActiveAuditionNotes() {
  if (auditionInst < 0) return;
  int aInst = auditionInst;
  uint8_t aCnt = auditionCount;
  auditionInst = -1;
  auditionCount = 0;
  const FmPatch &ap = patches[constrain(aInst, 0, NUM_INSTRUMENTS - 1)];
  if ((InstType)ap.type == InstType::NoiseDrone &&
      ap.algorithm == (uint8_t)NdTrigMode::Auto &&
      transport.mode != TransportMode::Running) {
    fmSynthSilenceInst(aInst);
  } else {
    for (uint8_t i = 0; i < aCnt && i < MAX_AUDITION_NOTES; i++) {
      fmSynthNoteOff(aInst, auditionNotes[i]);
    }
  }
}

FLASHMEM void fmSynthAuditionNotes(int instIdx, const uint8_t *notes, int count,
                                   uint8_t velocity, uint32_t durationMs) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || !notes || count <= 0) return;
  if (fmSynthIsSlotEmpty(instIdx)) return;
  const FmPatch &p = patches[instIdx];
  const bool isDrone = ((InstType)p.type == InstType::NoiseDrone);
  if (isDrone && p.algorithm == (uint8_t)NdTrigMode::Latch) {
    // In Latch mode, pressing EDIT toggles the latched drone ON or OFF without auto-note-off
    fmSynthNoteOn(instIdx, notes[0] & 0x7Fu, velocity);
    return;
  }

  releaseActiveAuditionNotes();

  int nCnt = (isDrone && p.algorithm == (uint8_t)NdTrigMode::Auto)
                 ? 1
                 : min(count, MAX_AUDITION_NOTES);
  auditionInst = instIdx;
  auditionCount = (uint8_t)nCnt;
  auditionOffMs = millis() + durationMs;
  for (int i = 0; i < nCnt; i++) {
    auditionNotes[i] = notes[i] & 0x7Fu;
    fmSynthNoteOn(instIdx, auditionNotes[i], velocity);
  }
}

FLASHMEM void fmSynthAudition(int instIdx, uint8_t note, uint8_t velocity, uint32_t durationMs) {
  fmSynthAuditionNotes(instIdx, &note, 1, velocity, durationMs);
}

FLASHMEM static bool isInstAudibleOnMidiTracks(int instIdx) {
  const uint8_t dest = (uint8_t)(17 + instIdx);
  bool anyRouted = false;
  const bool anySolo = anyTrackSolo();
  for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
    if (midiTracks[t].outChannel == dest) {
      anyRouted = true;
      if (!midiTracks[t].muted && (!anySolo || midiTracks[t].solo)) {
        return true;
      }
    }
  }
  return !anyRouted && !anySolo;
}

static bool exportTailPhase = false;

FLASHMEM void fmSynthSetExportTailPhase(bool inTail) {
  exportTailPhase = inTail;
  if (inTail) {
    noInterrupts();
    fmSynthProcessQueuedEvents();
    uint8_t droneMask = latchedDroneMask | autoDroneMask;
    latchedDroneMask = 0;
    autoDroneMask = 0;
    for (int i = 0; i < NUM_FM_VOICES; i++) {
      uint8_t inst = voices[i].instIdx;
      if (voices[i].active && inst < NUM_INSTRUMENTS && (droneMask & (uint8_t)(1u << inst)) != 0) {
        voices[i].gate = false;
        voices[i].sustained = false;
        voices[i].ampStage = EnvStage::Release;
        voices[i].fltStage = EnvStage::Release;
      }
    }
    interrupts();
  }
}

FLASHMEM bool fmSynthHasActiveOutput() {
  if (synthEvHead != synthEvTail) return true;
  for (int i = 0; i < NUM_FM_VOICES; i++) {
    if (voices[i].active) return true;
  }
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if (instInsertTailBlocks[i] > 0) return true;
  }
  return instFxTailFrames > 0 || instLimTailFrames > 0;
}

FLASHMEM void fmSynthService() {
  instMidiMapFlushRoutedCc();

  if (auditionInst >= 0 && (int32_t)(millis() - auditionOffMs) >= 0) {
    releaseActiveAuditionNotes();
  }

  if (instPreviewPlayReleasePending && !instPreviewPlayHeld &&
      (int32_t)(millis() - instPreviewPlayMinOffMs) >= 0) {
    if (instPreviewPlaySlot >= 0 && instPreviewPlaySlot < NUM_INSTRUMENTS) {
      int pSlot = instPreviewPlaySlot;
      const FmPatch &pp = patches[pSlot];
      if ((InstType)pp.type == InstType::NoiseDrone &&
          pp.algorithm == (uint8_t)NdTrigMode::Auto &&
          transport.mode != TransportMode::Running) {
        fmSynthSilenceInst(pSlot);
      } else {
        fmSynthNoteOff(pSlot, instPreviewPlayNote);
      }
    }
    instPreviewPlaySlot = -1;
    instPreviewPlayReleasePending = false;
  }

  const bool running = (transport.mode == TransportMode::Running);
  for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
    const uint8_t bit = (uint8_t)(1u << inst);
    const FmPatch &p = patches[inst];
    refreshInstEnvelopeRates(inst, p);
    const bool isNd = ((InstType)p.type == InstType::NoiseDrone);

    if ((latchedDroneMask & bit) != 0 && (!isNd || p.algorithm != (uint8_t)NdTrigMode::Latch)) {
      fmSynthSilenceInst(inst);
    }

    const bool wantAuto = running && !exportTailPhase && isNd &&
                          (p.algorithm == (uint8_t)NdTrigMode::Auto) && isInstAudibleOnMidiTracks(inst);
    if (wantAuto) {
      const uint8_t dest = (uint8_t)(17 + inst);
      const bool anySolo = anyTrackSolo();
      const int prefTrk = midiSeqAudioRecTargetTrack();
      uint8_t autoMidiTrk = 0xFFu;
      if (prefTrk >= 0 && prefTrk < NUM_MIDI_TRACKS &&
          midiTracks[prefTrk].outChannel == dest &&
          !midiTracks[prefTrk].muted && (!anySolo || midiTracks[prefTrk].solo)) {
        autoMidiTrk = (uint8_t)prefTrk;
      } else {
        for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
          if (midiTracks[t].outChannel == dest &&
              !midiTracks[t].muted && (!anySolo || midiTracks[t].solo)) {
            autoMidiTrk = (uint8_t)t;
            break;
          }
        }
      }
      bool hasGated = ((autoDroneMask & bit) != 0);
      for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
        if (voices[vIdx].active && voices[vIdx].instIdx == (uint8_t)inst && voices[vIdx].gate) {
          hasGated = true;
          if (autoMidiTrk < NUM_MIDI_TRACKS) {
            voices[vIdx].midiTrack = autoMidiTrk;
          }
          break;
        }
      }
      if (!hasGated) {
        autoDroneMask |= bit;
        fmSynthNoteOn(inst, 60, 104, 0, true, autoMidiTrk);
      }
    } else if ((autoDroneMask & bit) != 0 && !exportTailPhase) {
      fmSynthSilenceInst(inst);
    }
  }

  samplerServiceActiveStreams();
  sf2ServiceStreams();
  samplerServiceStreams();
}

__attribute__((noinline)) static void runInstLimiterBlock(
    LookaheadMonitorLimiter &lim, int32_t *bufL, int32_t *bufR, int numFrames) {
  const float limKnee = lim.knee;
  const float limCeil = lim.ceil;
  for (int i = 0; i < numFrames; i++) {
    const uint32_t p = lim.pos;
    const float inL = (float)bufL[i];
    const float inR = (float)bufR[i];
    float dL = lim.delayL[p];
    float dR = lim.delayR[p];
    lim.delayL[p] = inL;
    lim.delayR[p] = inR;

    const float pk = max(fabsf(inL), fabsf(inR));
    const float g = lim.stepGain(pk);
    if (g < 1.0f) {
      dL *= g;
      dR *= g;
    }
    if (fabsf(dL) > limKnee) dL = softKneeClip(dL, limKnee, limCeil);
    if (fabsf(dR) > limKnee) dR = softKneeClip(dR, limKnee, limCeil);
    bufL[i] = (int32_t)dL;
    bufR[i] = (int32_t)dR;
  }
}

static inline void applyInstDriveBlock(int drvSlot, uint8_t drive,
                                       int32_t *bufL, int32_t *bufR, int numFrames) {
  processInstDriveBlock(drvSlot, drive, bufL, bufR, numFrames);
}

__attribute__((noinline)) static void scaleInstLevelBlock(int32_t *bufL, int32_t *bufR, int numFrames,
                                                          float startLvl, float gStep) {
  float g = startLvl;
  for (int i = 0; i < numFrames; i++) {
    g += gStep;
    bufL[i] = (int32_t)((float)bufL[i] * g);
    bufR[i] = (int32_t)((float)bufR[i] * g);
  }
}

__attribute__((noinline)) static void noteInstAuxTailSend(int inst, const InstFxParams &fx, int numFrames) {
  if (inst >= 0 && inst < NUM_INSTRUMENTS) {
    tailFxInstMask |= (uint8_t)(1u << inst);
  }
  if (fx.delay > 0 || fx.reverb > 0) {
    int32_t dlyTail = (fx.delay > 0)
                          ? (int32_t)(SAMPLE_RATE_HZ * (0.6f + 0.044f * (float)fx.delayFeedback))
                          : 0;
    int32_t revTail = (fx.reverb > 0)
                          ? (int32_t)(SAMPLE_RATE_HZ * (0.8f + 0.25f * (float)fx.reverb))
                          : 0;
    int32_t reqTail = max(dlyTail, revTail);
    if (reqTail > instFxTailFrames) instFxTailFrames = reqTail;
  } else if (fx.chorus > 0) {
    int32_t minTail = max((int32_t)numFrames, (int32_t)CHORUS_BUF_LEN);
    if (instFxTailFrames < minTail) {
      instFxTailFrames = minTail;
    }
  }
  instFxSilentBlocks = 0;
}

__attribute__((noinline)) static void routeInstToAuxAndMix(
    int inst, const int32_t *bufL, const int32_t *bufR, int numFrames,
    const InstAuxBlockCtx &ictx,
    float *auxChorL, float *auxChorR, bool &wroteChor,
    float *auxDlyL,  float *auxDlyR,  bool &wroteDly,
    float *auxVerbL, float *auxVerbR, bool &wroteVerb,
    int32_t *outL, int32_t *outR,
    int32_t *capOutL, int32_t *capOutR) {
  constexpr float INV_I16 = 1.0f / 32768.0f;
  constexpr float MASTER_NORM_INV_I16 = 0.70794578f / 32768.0f;

  if (ictx.chorSend[inst] > 0.0f && (ictx.inlineChor || ictx.deferChor) && auxChorL && auxChorR) {
    const float sc = ictx.chorSend[inst] * (ictx.deferChor ? MASTER_NORM_INV_I16 : INV_I16);
    if (!wroteChor) {
      for (int i = 0; i < numFrames; i++) {
        auxChorL[i] = (float)bufL[i] * sc;
        auxChorR[i] = (float)bufR[i] * sc;
      }
      wroteChor = true;
    } else {
      for (int i = 0; i < numFrames; i++) {
        auxChorL[i] += (float)bufL[i] * sc;
        auxChorR[i] += (float)bufR[i] * sc;
      }
    }
  }
  if (ictx.dlySend[inst] > 0.0f && (ictx.inlineDly || ictx.deferDly) && auxDlyL && auxDlyR) {
    const float sc = ictx.dlySend[inst] * (ictx.deferDly ? MASTER_NORM_INV_I16 : INV_I16);
    if (!wroteDly) {
      for (int i = 0; i < numFrames; i++) {
        auxDlyL[i] = (float)bufL[i] * sc;
        auxDlyR[i] = (float)bufR[i] * sc;
      }
      wroteDly = true;
    } else {
      for (int i = 0; i < numFrames; i++) {
        auxDlyL[i] += (float)bufL[i] * sc;
        auxDlyR[i] += (float)bufR[i] * sc;
      }
    }
  }
  if (ictx.verbSend[inst] > 0.0f && (ictx.inlineVerb || ictx.deferVerb) && auxVerbL && auxVerbR) {
    const float sc = ictx.verbSend[inst] * (ictx.deferVerb ? MASTER_NORM_INV_I16 : INV_I16);
    if (!wroteVerb) {
      for (int i = 0; i < numFrames; i++) {
        auxVerbL[i] = (float)bufL[i] * sc;
        auxVerbR[i] = (float)bufR[i] * sc;
      }
      wroteVerb = true;
    } else {
      for (int i = 0; i < numFrames; i++) {
        auxVerbL[i] += (float)bufL[i] * sc;
        auxVerbR[i] += (float)bufR[i] * sc;
      }
    }
  }

  const float dTrim = ictx.dryTrim[inst];
  if (fabsf(dTrim - 1.0f) > 1e-4f) {
    for (int i = 0; i < numFrames; i++) {
      int32_t dL = (int32_t)((float)bufL[i] * dTrim);
      int32_t dR = (int32_t)((float)bufR[i] * dTrim);
      outL[i] += dL;
      outR[i] += dR;
      if (capOutL && capOutR) {
        capOutL[i] += dL;
        capOutR[i] += dR;
      }
    }
  } else {
    for (int i = 0; i < numFrames; i++) {
      outL[i] += bufL[i];
      outR[i] += bufR[i];
      if (capOutL && capOutR) {
        capOutL[i] += bufL[i];
        capOutR[i] += bufR[i];
      }
    }
  }
}

FLASHMEM __attribute__((noinline)) static void renderSharedCapInstBlock(
    int inst, int captureMidiTrack, int numFrames,
    const FmPatch &p, const FmInstRuntime &rt, const InstEngineOps *ops,
    int tunerInst, bool tunerMuteInst, uint8_t iTape, uint8_t iComp,
    bool hasDrive, bool hasAuxFx, bool silentInst,
    bool hasLevelScale, float startLvl, float targetLvl, bool rampingLvl,
    float invFrames, const InstAuxBlockCtx &ictx,
    bool &anyAuxSend, bool &capUsedAuxSend,
    float *auxChorL, float *auxChorR, bool &wroteChor,
    float *auxDlyL,  float *auxDlyR,  bool &wroteDly,
    float *auxVerbL, float *auxVerbR, bool &wroteVerb,
    int32_t *outL, int32_t *outR, int32_t *capOutL, int32_t *capOutR) {
  int32_t otherL[AUDIO_BLOCK_SAMPLES] = {};
  int32_t otherR[AUDIO_BLOCK_SAMPLES] = {};
  int32_t capInstL[AUDIO_BLOCK_SAMPLES] = {};
  int32_t capInstR[AUDIO_BLOCK_SAMPLES] = {};
  for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
    FmVoice &v = voices[vIdx];
    if (v.active && v.instIdx == (uint8_t)inst) {
      if (v.midiTrack == (uint8_t)captureMidiTrack) {
        ops->renderVoice(v, p, rt, capInstL, capInstR, numFrames);
      } else {
        ops->renderVoice(v, p, rt, otherL, otherR, numFrames);
      }
    }
  }

  if (inst == tunerInst) {
    int32_t tunL[AUDIO_BLOCK_SAMPLES];
    int32_t tunR[AUDIO_BLOCK_SAMPLES];
    for (int i = 0; i < numFrames; i++) {
      tunL[i] = otherL[i] + capInstL[i];
      tunR[i] = otherR[i] + capInstR[i];
    }
    tunerPushStereo32(tunL, tunR, numFrames);
    tunerInstPushedThisBlock = true;
  }

  if (hasDrive) {
    applyInstDriveBlock(NUM_INSTRUMENTS + inst, p.fx.drive, capInstL, capInstR, numFrames);
    applyInstDriveBlock(inst, p.fx.drive, otherL, otherR, numFrames);
  }
  if (iTape > 0 || iComp > 0) {
    processInstSlotInsertBlock(inst, iTape, iComp, capInstL, capInstR, numFrames);
  }

  const float lvlStep = rampingLvl ? ((targetLvl - startLvl) * invFrames) : 0.0f;
  if (hasLevelScale) {
    scaleInstLevelBlock(capInstL, capInstR, numFrames, startLvl, lvlStep);
  }
  if (inst == tunerInst && tunerMuteInst) {
    instCurLevel[inst] = targetLvl;
    for (int i = 0; i < numFrames; i++) {
      capOutL[i] += capInstL[i];
      capOutR[i] += capInstR[i];
    }
    return;
  }

  // Route non-captured voices directly to monitor bus (isolated from capture stem & exclusive Aux bus)
  if (hasLevelScale) {
    scaleInstLevelBlock(otherL, otherR, numFrames, startLvl, lvlStep);
  }
  instCurLevel[inst] = targetLvl;
  for (int i = 0; i < numFrames; i++) {
    outL[i] += otherL[i];
    outR[i] += otherR[i];
  }

  if (hasAuxFx && !silentInst) {
    anyAuxSend = true;
    capUsedAuxSend = true;
    noteInstAuxTailSend(inst, p.fx, numFrames);
    routeInstToAuxAndMix(inst, capInstL, capInstR, numFrames, ictx,
                         auxChorL, auxChorR, wroteChor,
                         auxDlyL,  auxDlyR,  wroteDly,
                         auxVerbL, auxVerbR, wroteVerb,
                         outL, outR, capOutL, capOutR);
  } else {
    for (int i = 0; i < numFrames; i++) {
      outL[i] += capInstL[i];
      outR[i] += capInstR[i];
      capOutL[i] += capInstL[i];
      capOutR[i] += capInstR[i];
    }
  }
}

__attribute__((noinline)) static void finishInstFxTailBlock(int numFrames, float tailPeak,
                                                            uint8_t maxDly, uint8_t maxDfb, uint8_t maxVerb,
                                                            bool measuredPeak) {
  instFxTailFrames = max((int32_t)0, instFxTailFrames - (int32_t)numFrames);
  if (measuredPeak) {
    if (tailPeak < 1.5e-4f) {
      int32_t gateBlocks = 8;
      if (maxDly > 0 || maxVerb > 0) {
        int32_t dlyGate = (maxDly > 0) ? ((int32_t)delayMinGateBlocks() + (int32_t)maxDfb * 6) : 0;
        int32_t verbGate = (maxVerb > 0) ? (132 + (int32_t)maxVerb * 9) : 0;
        gateBlocks = max(dlyGate, verbGate);
      }
      if (++instFxSilentBlocks >= gateBlocks) {
        instFxTailFrames = 0;
      }
    } else {
      instFxSilentBlocks = 0;
    }
  }
  if (instFxTailFrames == 0) {
    instFxSilentBlocks = 0;
    tailFxInstMask = 0;
    lastFxMidiTrack = -1;
    setInstFxParams(0, 0, 0, 0);
  }
}

FLASHMEM __attribute__((noinline)) static bool prepareCapInstMaskSlow(
    int captureMidiTrack, bool anyActive, int tunerInst, bool tunerMuteInst, uint8_t &outCapInstMask) {
  if (lastCapMidiTrack != (int8_t)captureMidiTrack) {
    instCapLimiter.reset();
    lastCapMidiTrack = (int8_t)captureMidiTrack;
  }
  uint8_t mask = 0;
  uint8_t outCh = midiTracks[captureMidiTrack].outChannel;
  if (outCh >= 17u && outCh < (uint8_t)(17 + NUM_INSTRUMENTS)) {
    mask |= (uint8_t)(1u << (outCh - 17u));
  }
  if (anyActive) {
    for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
      if (voices[vIdx].active && voices[vIdx].midiTrack == (uint8_t)captureMidiTrack &&
          voices[vIdx].instIdx < NUM_INSTRUMENTS) {
        mask |= (uint8_t)(1u << voices[vIdx].instIdx);
      }
    }
  }
  outCapInstMask = mask;
  for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
    if ((mask & (uint8_t)(1u << inst)) == 0u) continue;
    if (inst == tunerInst && tunerMuteInst) continue;
    const FmPatch &p = patches[inst];
    if (p.type == (uint8_t)InstType::None) continue;
    if (p.fx.chorus > 0 || p.fx.delay > 0 || p.fx.reverb > 0) {
      return true;
    }
  }
  return false;
}

bool fmSynthRenderBlock(int32_t *outL, int32_t *outR, int numFrames,
                        int captureMidiTrack, int32_t *capOutL, int32_t *capOutR,
                        float *auxChorL, float *auxChorR,
                        float *auxDlyL,  float *auxDlyR,
                        float *auxVerbL, float *auxVerbR,
                        uint8_t *outInstDeferMask,
                        InstAuxCascadeSums *outInstDeferSums) {
  if (outInstDeferMask) *outInstDeferMask = 0u;
  if (outInstDeferSums) *outInstDeferSums = InstAuxCascadeSums{};
  if (synthEvTail != synthEvHead) {
    fmSynthProcessQueuedEvents();
  }
  tunerInstPushedThisBlock = false;
  const TunerSource tSrc = tunerActiveSource;
  const int tunerInst = (tSrc >= TunerSource::Inst1 && tSrc <= TunerSource::Inst8)
                            ? ((int)tSrc - (int)TunerSource::Inst1)
                            : -1;
  const bool tunerMuteInst = (tunerInst >= 0) && tunerMuteActive;

  const bool wantCap = (captureMidiTrack >= 0 && captureMidiTrack < NUM_MIDI_TRACKS &&
                        capOutL != nullptr && capOutR != nullptr);
  if (wantCap) {
    memset(capOutL, 0, numFrames * sizeof(int32_t));
    memset(capOutR, 0, numFrames * sizeof(int32_t));
  }

  bool anyActive = false;
  uint8_t activeCapMask = 0;
  uint8_t activeOtherMask = 0;
  for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
    if (voices[vIdx].active && voices[vIdx].instIdx < NUM_INSTRUMENTS) {
      anyActive = true;
      const uint8_t bit = (uint8_t)(1u << voices[vIdx].instIdx);
      if (wantCap && voices[vIdx].midiTrack == (uint8_t)captureMidiTrack) {
        activeCapMask |= bit;
      } else {
        activeOtherMask |= bit;
      }
    }
  }
  uint8_t insertTailMask = 0;
  for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
    if (instInsertTailBlocks[inst] > 0) {
      insertTailMask |= (uint8_t)(1u << inst);
    }
  }
  const bool hasWavPreview = samplerHasActivePreview();
  if (!anyActive && insertTailMask == 0u && !hasWavPreview &&
      instFxTailFrames <= 0 && instLimTailFrames <= 0 && !isInstFxChainEnabled()) {
    if (!wantCap) {
      lastCapMidiTrack = -1;
      lastExclusiveCapTrack = -1;
    }
    return false;
  }

  uint8_t capInstMask = 0;
  bool exclusiveCapFx = false;
  if (__builtin_expect(wantCap, 0)) {
    exclusiveCapFx = prepareCapInstMaskSlow(captureMidiTrack, anyActive, tunerInst, tunerMuteInst, capInstMask);
  } else {
    lastCapMidiTrack = -1;
  }

  const int8_t nextExclTrack = exclusiveCapFx ? (int8_t)captureMidiTrack : (int8_t)-1;
  if (__builtin_expect(nextExclTrack != lastExclusiveCapTrack, 0)) {
    if (nextExclTrack >= 0) {
      if (lastFxMidiTrack != nextExclTrack) {
        resetInstBusFxTanks();
        tailFxInstMask &= capInstMask;
        if (tailFxInstMask == 0u) {
          instFxTailFrames = 0;
          instFxSilentBlocks = 0;
        }
      }
      lastFxMidiTrack = nextExclTrack;
    }
    lastExclusiveCapTrack = nextExclTrack;
  }

  memset(outL, 0, numFrames * sizeof(int32_t));
  memset(outR, 0, numFrames * sizeof(int32_t));

  const uint8_t allowedFxMask = exclusiveCapFx ? capInstMask : (uint8_t)0xFFu;
  uint8_t sendAuxMask = 0u;
  uint8_t chorPct[NUM_INSTRUMENTS] = {};
  uint8_t dlyPct[NUM_INSTRUMENTS] = {};
  uint8_t verbPct[NUM_INSTRUMENTS] = {};
  uint8_t maxChor = 0, maxDly = 0, maxDfb = 0, maxVerb = 0;

  const uint8_t soundingMask = activeCapMask | activeOtherMask | insertTailMask;
  const uint8_t effTailMask = (instFxTailFrames > 0) ? (tailFxInstMask & allowedFxMask) : 0u;
  for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
    const uint8_t bit = (uint8_t)(1u << inst);
    const FmPatch &p = patches[inst];
    if (p.type == (uint8_t)InstType::None) continue;
    const bool hasAux = (p.fx.chorus > 0 || p.fx.delay > 0 || p.fx.reverb > 0);
    if (!hasAux) continue;
    const bool mutedByTuner = (inst == tunerInst && tunerMuteInst);
    const bool allowedHere = ((activeCapMask & bit) != 0u) || ((allowedFxMask & bit) != 0u);
    if (!mutedByTuner && allowedHere && (soundingMask & bit) != 0u) {
      const int instLvl = constrain(instPatchLevel(p), 0, (int)VOLUME_MAX);
      const float targetLvl = INST_LEVEL_LUT[instLvl];
      const bool silentInst = (fabsf(targetLvl - instCurLevel[inst]) <= 1e-4f) && (instLvl <= 0);
      if (!silentInst) {
        sendAuxMask |= bit;
        chorPct[inst] = p.fx.chorus;
        dlyPct[inst]  = p.fx.delay;
        verbPct[inst] = p.fx.reverb;
        if (p.fx.chorus > maxChor) maxChor = p.fx.chorus;
        if (p.fx.delay  > maxDly)  maxDly  = p.fx.delay;
        if (p.fx.delay > 0 && p.fx.delayFeedback > maxDfb) maxDfb = p.fx.delayFeedback;
        if (p.fx.reverb > maxVerb) maxVerb = p.fx.reverb;
      }
    }
    if ((effTailMask & bit) != 0u) {
      if (p.fx.chorus > maxChor) maxChor = p.fx.chorus;
      if (p.fx.delay  > maxDly)  maxDly  = p.fx.delay;
      if (p.fx.delay > 0 && p.fx.delayFeedback > maxDfb) maxDfb = p.fx.delayFeedback;
      if (p.fx.reverb > maxVerb) maxVerb = p.fx.reverb;
    }
  }

  setInstFxParams(maxChor, maxDly, maxDfb, maxVerb);
  InstAuxBlockCtx ictx;
  prepareInstAuxBlock(ictx, sendAuxMask, chorPct, dlyPct, verbPct);

  bool anyAuxSend = false;
  bool capUsedAuxSend = false;
  bool otherUsedAuxSend = false;
  bool wroteChor = false;
  bool wroteDly = false;
  bool wroteVerb = false;
  const float invFrames = 1.0f / (float)max(1, numFrames);

  if (anyActive || insertTailMask != 0u) {
    for (int inst = 0; inst < NUM_INSTRUMENTS; inst++) {
      const uint8_t bit = (uint8_t)(1u << inst);
      const bool hasCapVoice = (activeCapMask & bit) != 0u;
      const bool hasOtherVoice = (activeOtherMask & bit) != 0u;
      const bool hasVoice = hasCapVoice || hasOtherVoice;
      const bool drainInsertTail = (!hasVoice && instInsertTailBlocks[inst] > 0);
      if (!hasVoice && !drainInsertTail) continue;

      const FmPatch &p = patches[inst];
      const InstEngineOps *ops = instEngineForType((InstType)p.type);
      if (!ops || !ops->renderVoice) {
        instInsertTailBlocks[inst] = 0;
        for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
          if (voices[vIdx].instIdx == (uint8_t)inst) {
            voices[vIdx].active = false;
          }
        }
        continue;
      }

      const uint8_t iTape = instTapePct[inst];
      const uint8_t iComp = instCompPct[inst];
      const bool hasDrive = (p.fx.drive > 0);
      const bool hasInsert = (iTape > 0 || iComp > 0);
      const bool hasAuxFx = (p.fx.chorus > 0 || p.fx.delay > 0 || p.fx.reverb > 0);
      const bool otherUsesAuxFx = hasAuxFx && !exclusiveCapFx;
      const int instLvl = constrain(instPatchLevel(p), 0, (int)VOLUME_MAX);
      const float targetLvl = INST_LEVEL_LUT[instLvl];
      const float startLvl = instCurLevel[inst];
      const bool rampingLvl = (fabsf(targetLvl - startLvl) > 1e-4f);
      const bool hasLevelScale = rampingLvl || (instLvl != (int)VOLUME_UNITY);
      const bool silentInst = (!rampingLvl && instLvl <= 0);
      const FmInstRuntime &rt = instRt[inst];

      if (drainInsertTail) {
        instInsertTailBlocks[inst]--;
        if (iTape == 0 || silentInst || (inst == tunerInst && tunerMuteInst)) continue;
        int32_t instL[AUDIO_BLOCK_SAMPLES] = {};
        int32_t instR[AUDIO_BLOCK_SAMPLES] = {};
        processInstSlotInsertBlock(inst, iTape, iComp, instL, instR, numFrames);
        if (hasLevelScale) {
          const float gStep = rampingLvl ? ((targetLvl - startLvl) * invFrames) : 0.0f;
          scaleInstLevelBlock(instL, instR, numFrames, startLvl, gStep);
          instCurLevel[inst] = targetLvl;
        }
        if ((sendAuxMask & bit) != 0u) {
          anyAuxSend = true;
          otherUsedAuxSend = true;
          noteInstAuxTailSend(inst, p.fx, numFrames);
          routeInstToAuxAndMix(inst, instL, instR, numFrames, ictx,
                               auxChorL, auxChorR, wroteChor,
                               auxDlyL,  auxDlyR,  wroteDly,
                               auxVerbL, auxVerbR, wroteVerb,
                               outL, outR, nullptr, nullptr);
        } else {
          for (int i = 0; i < numFrames; i++) {
            outL[i] += instL[i];
            outR[i] += instR[i];
          }
        }
        continue;
      }

      if (iTape > 0) {
        instInsertTailBlocks[inst] = 2u;
      } else {
        instInsertTailBlocks[inst] = 0u;
      }

      if (inst != tunerInst && !hasCapVoice && !hasDrive && !hasInsert && !otherUsesAuxFx && !hasLevelScale) {
        for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
          FmVoice &v = voices[vIdx];
          if (v.active && v.instIdx == (uint8_t)inst) {
            ops->renderVoice(v, p, rt, outL, outR, numFrames);
          }
        }
        continue;
      }

      if (__builtin_expect(hasCapVoice && hasOtherVoice, 0)) {
        renderSharedCapInstBlock(inst, captureMidiTrack, numFrames, p, rt, ops,
                                 tunerInst, tunerMuteInst, iTape, iComp,
                                 hasDrive, hasAuxFx, silentInst,
                                 hasLevelScale, startLvl, targetLvl, rampingLvl,
                                 invFrames, ictx,
                                 anyAuxSend, capUsedAuxSend,
                                 auxChorL, auxChorR, wroteChor,
                                 auxDlyL,  auxDlyR,  wroteDly,
                                 auxVerbL, auxVerbR, wroteVerb,
                                 outL, outR, capOutL, capOutR);
        continue;
      }

      int32_t instL[AUDIO_BLOCK_SAMPLES] = {};
      int32_t instR[AUDIO_BLOCK_SAMPLES] = {};
      for (int vIdx = 0; vIdx < NUM_FM_VOICES; vIdx++) {
        FmVoice &v = voices[vIdx];
        if (v.active && v.instIdx == (uint8_t)inst) {
          ops->renderVoice(v, p, rt, instL, instR, numFrames);
        }
      }

      // Tap internal instrument pre-Drive (and pre-Level / pre-FX) for the Chromatic Tuner
      if (inst == tunerInst) {
        tunerPushStereo32(instL, instR, numFrames);
        tunerInstPushedThisBlock = true;
      }

      if (hasDrive) {
        if (hasCapVoice) {
          applyInstDriveBlock(NUM_INSTRUMENTS + inst, p.fx.drive, instL, instR, numFrames);
        } else {
          applyInstDriveBlock(inst, p.fx.drive, instL, instR, numFrames);
        }
      }
      if (hasInsert) {
        processInstSlotInsertBlock(inst, iTape, iComp, instL, instR, numFrames);
      }

      if (hasLevelScale) {
        const float gStep = rampingLvl ? ((targetLvl - startLvl) * invFrames) : 0.0f;
        scaleInstLevelBlock(instL, instR, numFrames, startLvl, gStep);
        instCurLevel[inst] = targetLvl;
      }

      if (inst == tunerInst && tunerMuteInst) {
        if (hasCapVoice) {
          for (int i = 0; i < numFrames; i++) {
            capOutL[i] += instL[i];
            capOutR[i] += instR[i];
          }
        }
        continue;
      }

      const bool sendToAux = !silentInst && (hasCapVoice ? hasAuxFx : otherUsesAuxFx);
      if (sendToAux) {
        anyAuxSend = true;
        if (hasCapVoice) {
          capUsedAuxSend = true;
        } else {
          otherUsedAuxSend = true;
        }
        noteInstAuxTailSend(inst, p.fx, numFrames);
        routeInstToAuxAndMix(inst, instL, instR, numFrames, ictx,
                             auxChorL, auxChorR, wroteChor,
                             auxDlyL,  auxDlyR,  wroteDly,
                             auxVerbL, auxVerbR, wroteVerb,
                             outL, outR,
                             hasCapVoice ? capOutL : nullptr,
                             hasCapVoice ? capOutR : nullptr);
      } else {
        for (int i = 0; i < numFrames; i++) {
          outL[i] += instL[i];
          outR[i] += instR[i];
        }
        if (hasCapVoice) {
          for (int i = 0; i < numFrames; i++) {
            capOutL[i] += instL[i];
            capOutR[i] += instR[i];
          }
        }
      }
    }
  }

  if (anyAuxSend) {
    lastFxMidiTrack = (capUsedAuxSend && !otherUsedAuxSend) ? (int8_t)captureMidiTrack : (int8_t)-1;
  }
  const bool routeFxToCap = wantCap && exclusiveCapFx &&
                            ((capUsedAuxSend && !otherUsedAuxSend) ||
                             (!anyAuxSend && lastFxMidiTrack == (int8_t)captureMidiTrack));

  const bool anyInlineAux = ictx.inlineChor || ictx.inlineDly || ictx.inlineVerb;
  float tailPeak = 0.0f;
  if (anyInlineAux) {
    if (ictx.inlineChor && !wroteChor && auxChorL && auxChorR) {
      memset(auxChorL, 0, (size_t)numFrames * sizeof(float));
      memset(auxChorR, 0, (size_t)numFrames * sizeof(float));
    }
    if ((ictx.inlineDly || (ictx.inlineChor && ictx.deferDly && ictx.chorToDly > 0.0f)) &&
        !wroteDly && auxDlyL && auxDlyR) {
      memset(auxDlyL, 0, (size_t)numFrames * sizeof(float));
      memset(auxDlyR, 0, (size_t)numFrames * sizeof(float));
      if (ictx.deferDly && ictx.chorToDly > 0.0f) wroteDly = true;
    }
    if ((ictx.inlineVerb ||
         (ictx.inlineChor && ictx.deferVerb && ictx.chorToVerb > 0.0f) ||
         (ictx.inlineDly  && ictx.deferVerb && ictx.dlyToVerb  > 0.0f)) &&
        !wroteVerb && auxVerbL && auxVerbR) {
      memset(auxVerbL, 0, (size_t)numFrames * sizeof(float));
      memset(auxVerbR, 0, (size_t)numFrames * sizeof(float));
      if (ictx.deferVerb && (ictx.chorToVerb > 0.0f || ictx.dlyToVerb > 0.0f)) wroteVerb = true;
    }
    runInstInlineAuxBlock(ictx, auxChorL, auxChorR, auxDlyL, auxDlyR, auxVerbL, auxVerbR,
                          numFrames, outL, outR,
                          routeFxToCap ? capOutL : nullptr,
                          routeFxToCap ? capOutR : nullptr,
                          tailPeak);
  }
  if (!anyAuxSend && instFxTailFrames > 0) {
    finishInstFxTailBlock(numFrames, tailPeak, maxDly, maxDfb, maxVerb, anyInlineAux);
  }

  if (outInstDeferMask) {
    uint8_t dm = 0u;
    if (ictx.deferChor && wroteChor) dm |= 1u;
    if (ictx.deferDly  && wroteDly)  dm |= 2u;
    if (ictx.deferVerb && wroteVerb) dm |= 4u;
    *outInstDeferMask = dm;
  }
  if (outInstDeferSums) {
    *outInstDeferSums = ictx.deferSums;
  }

  if (hasWavPreview) {
    samplerRenderPreviewBlock(outL, outR, numFrames);
  }

  // Zero-overshoot 32-sample (0.73 ms) lookahead linear peak guards:
  // `instBusLimiter` guards the summed master synth bus while `instCapLimiter` independently
  // guards the isolated M01..M08 stem capture bus so other unmuted MIDI tracks never pump it.
  if (anyActive || insertTailMask != 0u || hasWavPreview || anyAuxSend || instFxTailFrames > 0 || anyInlineAux) {
    instLimTailFrames = (int32_t)LookaheadMonitorLimiter::LOOKAHEAD;
  } else {
    instLimTailFrames = max((int32_t)0, instLimTailFrames - (int32_t)numFrames);
  }

  runInstLimiterBlock(instBusLimiter, outL, outR, numFrames);
  if (__builtin_expect(wantCap, 0)) {
    runInstLimiterBlock(instCapLimiter, capOutL, capOutR, numFrames);
  }

  if (!anyActive && insertTailMask == 0u && !hasWavPreview && instFxTailFrames <= 0 && instLimTailFrames <= 0) {
    instBusLimiter.reset();
    instCapLimiter.reset();
  }

  return true;
}

// ============================================================================
// SD Card Persistence (`INST.DAT` v3 in song folder + `/Capstan/INSTRUMENTS/<NAME>.FMI`)
// ============================================================================
struct DiskInstFile {
  char magic[4];        // "M8FM"
  uint16_t version;     // 3
  uint16_t count;       // NUM_INSTRUMENTS (8)
  FmPatch patches[NUM_INSTRUMENTS];
};
static_assert(sizeof(DiskInstFile) <= 512, "DiskInstFile must fit in one 512-byte sector");

// Legacy v2 structures for seamless upgrade of existing saved songs
struct LegacyFmOpParamsV2 {
  uint8_t wave;
  uint8_t level;
  uint16_t ratioX100;
  uint8_t feedback;
  uint8_t attack;
  uint8_t decay;
  uint8_t sustain;
  uint8_t release;
  uint8_t velocity;
  uint8_t reserved[2];
};
struct LegacyFmPatchV2 {
  char name[MAX_SONG_NAME_LEN + 1];
  uint8_t type;
  uint8_t preset;
  uint8_t reserved;
  LegacyFmOpParamsV2 op[2];
};
struct LegacyDiskInstFileV2 {
  char magic[4];
  uint16_t version;
  uint16_t count;
  LegacyFmPatchV2 patches[NUM_INSTRUMENTS];
};

FLASHMEM static uint8_t scalePctTo127(uint8_t pct) {
  return (uint8_t)constrain(((int)constrain((int)pct, 0, 100) * 127 + 50) / 100, 0, 127);
}

FLASHMEM static void validateAndClampPatch(FmPatch &p, int slotIdx) {
  InstType iType = (InstType)p.type;
  const InstEngineOps *ops = instEngineForType(iType);
  if (!ops) {
    memset(&p, 0, sizeof(FmPatch));
    p.type = (uint8_t)InstType::None;
    return;
  }

  char clean[MAX_SONG_NAME_LEN + 1];
  sanitizeInstName(p.name, clean, sizeof(clean), slotIdx, iType);
  snprintf(p.name, sizeof(p.name), "%s", clean);
  p.preset = 0;

  if (ops->validatePatch) {
    ops->validatePatch(p);
  }

  p.amp.amt     = (uint8_t)constrain((int)p.amp.amt,     0, (int)INST_ENV_MAX);
  p.amp.attack  = (uint8_t)constrain((int)p.amp.attack,  0, (int)INST_ENV_MAX);
  p.amp.decay   = (uint8_t)constrain((int)p.amp.decay,   0, (int)INST_ENV_MAX);
  p.amp.sustain = (uint8_t)constrain((int)p.amp.sustain, 0, (int)INST_ENV_MAX);
  p.amp.release = (uint8_t)constrain((int)p.amp.release, 0, (int)INST_ENV_MAX);

  p.flt.amt     = (uint8_t)constrain((int)p.flt.amt,     0, (int)INST_ENV_MAX);
  p.flt.attack  = (uint8_t)constrain((int)p.flt.attack,  0, (int)INST_ENV_MAX);
  p.flt.decay   = (uint8_t)constrain((int)p.flt.decay,   0, (int)INST_ENV_MAX);
  p.flt.sustain = (uint8_t)constrain((int)p.flt.sustain, 0, (int)INST_ENV_MAX);
  p.flt.release = (uint8_t)constrain((int)p.flt.release, 0, (int)INST_ENV_MAX);

  p.fx.drive         = (uint8_t)constrain((int)p.fx.drive,         0, (int)INST_FX_MAX);
  p.fx.chorus        = (uint8_t)constrain((int)p.fx.chorus,        0, (int)INST_FX_MAX);
  p.fx.delay         = (uint8_t)constrain((int)p.fx.delay,         0, (int)INST_FX_MAX);
  p.fx.delayFeedback = (uint8_t)constrain((int)p.fx.delayFeedback, 0, (int)INST_FX_MAX);
  p.fx.reverb        = (uint8_t)constrain((int)p.fx.reverb,        0, (int)INST_FX_MAX);
  setInstPatchLevel(p, instPatchLevel(p));
}

struct DiskInstFxExtChunk {
  char magic[4];      // "IFX1"
  uint16_t version;   // 1
  uint16_t count;     // NUM_INSTRUMENTS (8)
  uint8_t tape[NUM_INSTRUMENTS];
  uint8_t comp[NUM_INSTRUMENTS];
};

struct DiskSingleInstFxExtChunk {
  char magic[4];      // "IF1X"
  uint16_t version;   // 1
  uint8_t tape;
  uint8_t comp;
};

struct DiskInstFilterExtChunk {
  char magic[4];      // "IFL1"
  uint16_t version;   // 1
  uint16_t count;     // NUM_INSTRUMENTS (8)
  uint8_t type[NUM_INSTRUMENTS];
  uint8_t cutoff[NUM_INSTRUMENTS];
  uint8_t res[NUM_INSTRUMENTS];
};

struct DiskSingleInstFilterExtChunk {
  char magic[4];      // "IF1L"
  uint16_t version;   // 1
  uint8_t type;
  uint8_t cutoff;
  uint8_t res;
  uint8_t reserved;
};

FLASHMEM bool fmSynthSaveSong(FsFile &f) {
  if (!f.isOpen()) return false;
  // Stage in RAM1 stack struct for DMA_SDIO cache safety
  DiskInstFile df{};
  memcpy(df.magic, "M8FM", 4);
  df.version = 3;
  df.count = NUM_INSTRUMENTS;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    df.patches[i] = patches[i];
  }
  if (!f.seekSet(0)) return false;
  if (f.write(&df, sizeof(df)) != (int)sizeof(df)) return false;
  if (!samplerSaveSongData(f)) return false;
  if (!instMidiMapSaveSongData(f)) return false;
  if (!sf2SaveSongData(f)) return false;
  DiskInstFxExtChunk fxExt{};
  memcpy(fxExt.magic, "IFX1", 4);
  fxExt.version = 1;
  fxExt.count = NUM_INSTRUMENTS;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    fxExt.tape[i] = instTapePct[i];
    fxExt.comp[i] = instCompPct[i];
  }
  if (f.write(&fxExt, sizeof(fxExt)) != (int)sizeof(fxExt)) return false;
  if (!samplerSave6PadSongData(f)) return false;
  if (!samplerSaveRandomSongData(f)) return false;
  if (!samplerSaveChokeSongData(f)) return false;
  DiskInstFilterExtChunk fltExt{};
  memcpy(fltExt.magic, "IFL1", 4);
  fltExt.version = 1;
  fltExt.count = NUM_INSTRUMENTS;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    fltExt.type[i]   = instFilter[i].type;
    fltExt.cutoff[i] = instFilter[i].cutoff;
    fltExt.res[i]    = instFilter[i].res;
  }
  if (f.write(&fltExt, sizeof(fltExt)) != (int)sizeof(fltExt)) return false;
  f.truncate();
  f.sync();
  return true;
}

FLASHMEM bool fmSynthLoadSong(FsFile &f) {
  instMidiMapResetAll();
  memset(instTapePct, 0, sizeof(instTapePct));
  memset(instCompPct, 0, sizeof(instCompPct));
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    instFilter[i] = defaultInstFilterParams();
  }
  if (!f.isOpen() || !f.seekSet(0)) return false;
  DiskInstFile df{};
  int rd = f.read(&df, sizeof(df));
  if (rd < 8 || memcmp(df.magic, "M8FM", 4) != 0) {
    return false;
  }
  if (df.version == 3) {
    int n = min((int)df.count, NUM_INSTRUMENTS);
    for (int i = 0; i < n; i++) {
      patches[i] = df.patches[i];
      validateAndClampPatch(patches[i], i);
      syncInstCurLevel(i);
    }
    samplerLoadSongData(f);
    instMidiMapLoadSongData(f);
    sf2LoadSongData(f);
    uint64_t posBeforeFx = f.curPosition();
    DiskInstFxExtChunk fxExt{};
    int fxRd = f.read(&fxExt, sizeof(fxExt));
    if (fxRd == (int)sizeof(fxExt) && memcmp(fxExt.magic, "IFX1", 4) == 0 && fxExt.version == 1) {
      int fn = min((int)fxExt.count, NUM_INSTRUMENTS);
      for (int i = 0; i < fn; i++) {
        instTapePct[i] = (uint8_t)constrain((int)fxExt.tape[i], 0, (int)INST_FX_MAX);
        instCompPct[i] = (uint8_t)constrain((int)fxExt.comp[i], 0, (int)INST_FX_MAX);
        syncInstSlotInsertParams(i, instTapePct[i], instCompPct[i]);
      }
    } else if (fxRd > 0) {
      f.seekSet(posBeforeFx);
    }
    samplerLoad6PadSongData(f);
    samplerLoadRandomSongData(f);
    samplerLoadChokeSongData(f);
    uint64_t posBeforeFlt = f.curPosition();
    DiskInstFilterExtChunk fltExt{};
    int fltRd = f.read(&fltExt, sizeof(fltExt));
    if (fltRd == (int)sizeof(fltExt) && memcmp(fltExt.magic, "IFL1", 4) == 0 && fltExt.version == 1) {
      int fn = min((int)fltExt.count, NUM_INSTRUMENTS);
      for (int i = 0; i < fn; i++) {
        instFilter[i].type   = (uint8_t)constrain((int)fltExt.type[i],   0, NUM_INST_FILTER_TYPES - 1);
        instFilter[i].cutoff = (uint8_t)constrain((int)fltExt.cutoff[i], 0, (int)INST_FILTER_CUT_MAX);
        instFilter[i].res    = (uint8_t)constrain((int)fltExt.res[i],    0, (int)INST_FILTER_RES_MAX);
        refreshInstEnvelopeRates(i, patches[i]);
      }
    } else if (fltRd > 0) {
      f.seekSet(posBeforeFlt);
    }
    return true;
  }
  if (df.version == 2) {
    LegacyDiskInstFileV2 v2{};
    memcpy(&v2, &df, min(sizeof(v2), sizeof(df)));
    int n = min((int)v2.count, NUM_INSTRUMENTS);
    for (int i = 0; i < n; i++) {
      const LegacyFmPatchV2 &src = v2.patches[i];
      FmPatch dst{};
      memcpy(dst.name, src.name, sizeof(dst.name));
      dst.type = src.type;
      dst.preset = src.preset;
      dst.algorithm = (src.type == (uint8_t)InstType::Fm2Op) ? (uint8_t)FmAlgo::Fm : 0;
      for (int k = 0; k < 2; k++) {
        dst.op[k].wave = src.op[k].wave;
        dst.op[k].level = src.op[k].level;
        dst.op[k].ratioX100 = src.op[k].ratioX100;
        dst.op[k].feedback = src.op[k].feedback;
      }
      int ampIdx = (src.type == (uint8_t)InstType::PhaseDist) ? 1 : 0;
      int fltIdx = 1 - ampIdx;
      dst.amp = { 127,
                  scalePctTo127(src.op[ampIdx].attack),
                  scalePctTo127(src.op[ampIdx].decay),
                  scalePctTo127(src.op[ampIdx].sustain),
                  scalePctTo127(src.op[ampIdx].release) };
      dst.flt = { 127,
                  scalePctTo127(src.op[fltIdx].attack),
                  scalePctTo127(src.op[fltIdx].decay),
                  scalePctTo127(src.op[fltIdx].sustain),
                  scalePctTo127(src.op[fltIdx].release) };
      dst.fx = { 0, 0, 0, 0, 0 };
      patches[i] = dst;
      validateAndClampPatch(patches[i], i);
      syncInstCurLevel(i);
    }
    return true;
  }
  return false;
}

struct SingleInstDisk {
  char magic[4];
  uint16_t version;
  uint16_t reserved;
  FmPatch patch;
};

FLASHMEM static bool saveInstrumentFileToPath(int instIdx, const char *fullPath, bool syncCard) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || !fullPath || !fullPath[0]) return false;
  FsFile f = SD.sdfs.open(fullPath, O_RDWR | O_CREAT | O_TRUNC);
  if (!f.isOpen()) return false;

  // Stage in RAM1 stack struct for DMA_SDIO cache safety
  SingleInstDisk sid{};
  memcpy(sid.magic, "M8FI", 4);
  sid.version = 3;
  sid.patch = patches[instIdx];

  bool ok = (f.write(&sid, sizeof(sid)) == (int)sizeof(sid));
  if (ok) {
    ok = samplerSaveSingleInstData(f, instIdx);
  }
  if (ok) {
    ok = instMidiMapSaveSingleInstData(f, instIdx);
  }
  if (ok) {
    ok = sf2SaveSingleInstData(f, instIdx);
  }
  if (ok) {
    DiskSingleInstFxExtChunk fxExt{};
    memcpy(fxExt.magic, "IF1X", 4);
    fxExt.version = 1;
    fxExt.tape = instTapePct[instIdx];
    fxExt.comp = instCompPct[instIdx];
    ok = (f.write(&fxExt, sizeof(fxExt)) == (int)sizeof(fxExt));
  }
  if (ok) {
    ok = samplerSave6PadSingleInstData(f, instIdx);
  }
  if (ok) {
    ok = samplerSaveRandomSingleInstData(f, instIdx);
  }
  if (ok) {
    ok = samplerSaveChokeSingleInstData(f, instIdx);
  }
  if (ok) {
    DiskSingleInstFilterExtChunk fltExt{};
    memcpy(fltExt.magic, "IF1L", 4);
    fltExt.version  = 1;
    fltExt.type     = instFilter[instIdx].type;
    fltExt.cutoff   = instFilter[instIdx].cutoff;
    fltExt.res      = instFilter[instIdx].res;
    fltExt.reserved = 0;
    ok = (f.write(&fltExt, sizeof(fltExt)) == (int)sizeof(fltExt));
  }
  f.truncate();
  f.sync();
  f.close();
  if (syncCard && SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }
  return ok;
}

FLASHMEM static void extractFmiStem(const char *fName, char *outStem, size_t stemCap) {
  if (!outStem || stemCap == 0) return;
  outStem[0] = '\0';
  if (!fName || !fName[0]) return;
  size_t len = strlen(fName);
  if (len >= 5 && strcasecmp(fName + len - 4, ".fmi") == 0) {
    len -= 4;
  }
  size_t copyLen = min(len, stemCap - 1);
  memcpy(outStem, fName, copyLen);
  outStem[copyLen] = '\0';
}

FLASHMEM static bool saveInstrumentPresetWithSamples(int instIdx, bool toSong) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (fmSynthIsSlotEmpty(instIdx)) return false;

  InstType iType = (InstType)patches[instIdx].type;
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeInstName(patches[instIdx].name, clean, sizeof(clean), instIdx, iType);
  snprintf(patches[instIdx].name, sizeof(patches[instIdx].name), "%s", clean);

  if (!SD.sdfs.exists(ROOT_DIR)) {
    SD.sdfs.mkdir(ROOT_DIR);
  }

  char fmiDir[80];
  char smpBaseDir[80];
  if (toSong) {
    const char *song = currentSongName();
    if (!song || !song[0]) song = "INIT";
    char songDir[64];
    snprintf(songDir, sizeof(songDir), "%s/%s", SONGS_DIR, song);
    if (!SD.sdfs.exists(SONGS_DIR)) SD.sdfs.mkdir(SONGS_DIR);
    if (!SD.sdfs.exists(songDir)) SD.sdfs.mkdir(songDir);
    snprintf(fmiDir, sizeof(fmiDir), "%s/INSTRUMENTS", songDir);
    snprintf(smpBaseDir, sizeof(smpBaseDir), "%s/SAMPLES", songDir);
  } else {
    snprintf(fmiDir, sizeof(fmiDir), "%s", INST_PRESETS_DIR);
    snprintf(smpBaseDir, sizeof(smpBaseDir), "%s", PRESET_SAMPLES_DIR);
  }
  if (!SD.sdfs.exists(fmiDir)) {
    SD.sdfs.mkdir(fmiDir);
  }

  char targetSampleDir[96];
  snprintf(targetSampleDir, sizeof(targetSampleDir), "%s/%s", smpBaseDir, clean);

  const bool sameScopeEdit = presetEditActive && (presetEditSongMode == toSong);
  const bool renamedDisk = sameScopeEdit &&
                           (presetEditDiskStem[0] != '\0') &&
                           (strcasecmp(presetEditDiskStem, clean) != 0);
  const bool hasStagedRec = sameScopeEdit &&
                            (presetEditStagedRecStem[0] != '\0') &&
                            (strcasecmp(presetEditStagedRecStem, clean) != 0);

  char oldDiskSampleDir[96] = {};
  if (renamedDisk) {
    snprintf(oldDiskSampleDir, sizeof(oldDiskSampleDir), "%s/%s", smpBaseDir, presetEditDiskStem);
  }
  char stagedSampleDir[96] = {};
  if (hasStagedRec) {
    snprintf(stagedSampleDir, sizeof(stagedSampleDir), "%s/%s", smpBaseDir, presetEditStagedRecStem);
  }

  if (iType == InstType::Sampler) {
    if (renamedDisk && !hasStagedRec) {
      samplerMigratePresetSampleDir(instIdx, oldDiskSampleDir, targetSampleDir);
    } else if (hasStagedRec && !renamedDisk) {
      samplerMigratePresetSampleDir(instIdx, stagedSampleDir, targetSampleDir);
    }
  }

  if (!samplerCollectAndPrunePresetSamples(instIdx, targetSampleDir)) {
    return false;
  }

  char path[128];
  snprintf(path, sizeof(path), "%s/%s.FMI", fmiDir, clean);
  if (!saveInstrumentFileToPath(instIdx, path, false)) {
    return false;
  }

  if (sameScopeEdit) {
    if (renamedDisk) {
      char oldFmiPath[128];
      snprintf(oldFmiPath, sizeof(oldFmiPath), "%s/%s.FMI", fmiDir, presetEditDiskStem);
      if (SD.sdfs.exists(oldFmiPath)) {
        SD.sdfs.remove(oldFmiPath);
      }
      samplerRemovePresetSampleDir(oldDiskSampleDir);
    }
    if (hasStagedRec) {
      samplerRemovePresetSampleDir(stagedSampleDir);
    }
    snprintf(presetEditDiskStem, sizeof(presetEditDiskStem), "%s", clean);
    presetEditStagedRecStem[0] = '\0';
    setPresetEditFocusName(clean);
  }

  if (SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }
  return true;
}

FLASHMEM bool fmSynthSaveInstrumentToSong(int instIdx) {
  return saveInstrumentPresetWithSamples(instIdx, true);
}

FLASHMEM bool fmSynthSaveInstrumentPreset(int instIdx) {
  return saveInstrumentPresetWithSamples(instIdx, false);
}

FLASHMEM bool fmSynthInstrumentSaveTargetExists(int instIdx, bool toSong, char *outLabel, size_t labelSz) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;
  if (fmSynthIsSlotEmpty(instIdx)) return false;

  InstType iType = (InstType)patches[instIdx].type;
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeInstName(patches[instIdx].name, clean, sizeof(clean), instIdx, iType);

  char path[128];
  if (toSong) {
    const char *song = currentSongName();
    if (!song || !song[0]) song = "INIT";
    snprintf(path, sizeof(path), "%s/%s/INSTRUMENTS/%s.FMI", SONGS_DIR, song, clean);
  } else {
    snprintf(path, sizeof(path), "%s/%s.FMI", INST_PRESETS_DIR, clean);
  }
  if (!SD.sdfs.exists(path)) return false;
  if (outLabel && labelSz > 0) {
    snprintf(outLabel, labelSz, "%s.FMI", clean);
  }
  return true;
}

FLASHMEM bool fmSynthLoadInstrumentFile(int instIdx, const char *fullPath) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS || !fullPath || !fullPath[0]) return false;
  FsFile f = SD.sdfs.open(fullPath, O_RDONLY);
  if (!f.isOpen()) return false;

  // Stage in RAM1 stack struct for DMA_SDIO cache safety
  SingleInstDisk sid{};
  int rd = f.read(&sid, sizeof(sid));
  if (rd != (int)sizeof(sid) || memcmp(sid.magic, "M8FI", 4) != 0 || sid.version != 3) {
    f.close();
    return false;
  }
  if (instEngineForType((InstType)sid.patch.type) == nullptr) {
    f.close();
    return false;
  }

  fmSynthSilenceInst(instIdx);
  instInsertTailBlocks[instIdx] = 0;
  resetInstDriveState(instIdx);
  instTapePct[instIdx] = 0;
  instCompPct[instIdx] = 0;
  instFilter[instIdx] = defaultInstFilterParams();
  patches[instIdx] = sid.patch;
  validateAndClampPatch(patches[instIdx], instIdx);
  syncInstCurLevel(instIdx);
  if ((InstType)patches[instIdx].type == InstType::Sampler) {
    samplerLoadSingleInstData(f, instIdx, fullPath);
  } else {
    samplerClearSlot(instIdx);
  }
  instMidiMapLoadSingleInstData(f, instIdx);
  if ((InstType)patches[instIdx].type == InstType::SoundFont) {
    sf2LoadSingleInstData(f, instIdx);
  } else {
    sf2ClearSlot(instIdx);
  }
  uint64_t posBeforeFx = f.curPosition();
  DiskSingleInstFxExtChunk fxExt{};
  int fxRd = f.read(&fxExt, sizeof(fxExt));
  if (fxRd == (int)sizeof(fxExt) && memcmp(fxExt.magic, "IF1X", 4) == 0 && fxExt.version == 1) {
    instTapePct[instIdx] = (uint8_t)constrain((int)fxExt.tape, 0, (int)INST_FX_MAX);
    instCompPct[instIdx] = (uint8_t)constrain((int)fxExt.comp, 0, (int)INST_FX_MAX);
    syncInstSlotInsertParams(instIdx, instTapePct[instIdx], instCompPct[instIdx]);
  } else if (fxRd > 0) {
    f.seekSet(posBeforeFx);
  }
  if ((InstType)patches[instIdx].type == InstType::Sampler) {
    samplerLoad6PadSingleInstData(f, instIdx);
    samplerLoadRandomSingleInstData(f, instIdx);
    samplerLoadChokeSingleInstData(f, instIdx);
  }
  uint64_t posBeforeFlt = f.curPosition();
  DiskSingleInstFilterExtChunk fltExt{};
  int fltRd = f.read(&fltExt, sizeof(fltExt));
  if (fltRd == (int)sizeof(fltExt) && memcmp(fltExt.magic, "IF1L", 4) == 0 && fltExt.version == 1) {
    instFilter[instIdx].type   = (uint8_t)constrain((int)fltExt.type,   0, NUM_INST_FILTER_TYPES - 1);
    instFilter[instIdx].cutoff = (uint8_t)constrain((int)fltExt.cutoff, 0, (int)INST_FILTER_CUT_MAX);
    instFilter[instIdx].res    = (uint8_t)constrain((int)fltExt.res,    0, (int)INST_FILTER_RES_MAX);
    refreshInstEnvelopeRates(instIdx, patches[instIdx]);
  } else if (fltRd > 0) {
    f.seekSet(posBeforeFlt);
  }
  f.close();
  return true;
}

// ============================================================================
// SD Card Instrument File Browser Modal (`.FMI` files, 32-Entry Sliding Window)
// ============================================================================
FLASHMEM static bool hasFmiExtension(const char *name) {
  if (!name) return false;
  size_t len = strlen(name);
  if (len < 5) return false;
  return strcasecmp(name + len - 4, ".fmi") == 0;
}

FLASHMEM static bool acceptFmiBrowserFile(const char *name, uint64_t fSize) {
  return hasFmiExtension(name) && fSize >= sizeof(SingleInstDisk);
}

FLASHMEM static bool instPresetEntryComesBefore(const InstBrowserEntry &a, const InstBrowserEntry &b) {
  int cmp = strcasecmp(a.instName, b.instName);
  if (cmp != 0) return cmp < 0;
  cmp = strcasecmp(a.name, b.name);
  if (cmp != 0) return cmp < 0;
  return strcmp(a.name, b.name) < 0;
}

FLASHMEM static void scanInstBrowserDirectoryWindow(const InstBrowserEntry *pivot, int pivotIdx, int wantStart,
                                                    const char *matchFile = nullptr, int *outMatchIdx = nullptr,
                                                    InstBrowserEntry *outMatchEntry = nullptr) {
  instBrowserPresetMode = false;
  if (!SD.sdfs.exists(ROOT_DIR)) {
    SD.sdfs.mkdir(ROOT_DIR);
  }
  if (!SD.sdfs.exists(INST_PRESETS_DIR)) {
    SD.sdfs.mkdir(INST_PRESETS_DIR);
  }
  if (!SD.sdfs.exists(instBrowserDir)) {
    snprintf(instBrowserDir, sizeof(instBrowserDir), "%s", INST_PRESETS_DIR);
  }
  pagedScanDirWindow<InstBrowserEntry>(
      instBrowserDir, instBrowserEntries, MAX_INST_BROWSER_ENTRIES,
      instBrowserCount, instBrowserWinStart, instBrowserWinCount,
      acceptFmiBrowserFile, pivot, pivotIdx, wantStart,
      matchFile, outMatchIdx, outMatchEntry);
}

FLASHMEM static void scanInstBrowserDirectory() {
  instBrowserCur = 0;
  instBrowserScr = 0;
  scanInstBrowserDirectoryWindow(nullptr, 0, 0);
}

FLASHMEM static void getSongInstrumentsDir(char *outDir, size_t outCap) {
  const char *song = currentSongName();
  if (!song || !song[0]) song = "INIT";
  snprintf(outDir, outCap, "%s/%s/INSTRUMENTS", SONGS_DIR, song);
}

// ============================================================================
// On-Demand `.FMI` / `.sf2` / `.wav` Browser Preview Engine
// ============================================================================
uint8_t instPreviewModalMode() {
  uint8_t f = previewModalFlags;
  if (f & 0x03u) return 1u;
  if (f & 0x04u) return 2u;
  return 0u;
}

FLASHMEM static void syncFmiPreviewModalFlag() {
  bool fmi = instBrowserModalOpen || typePresetModalOpen || sysPresetsModalOpen;
  noInterrupts();
  if (fmi) previewModalFlags |= 0x01u;
  else previewModalFlags &= (uint8_t)~0x01u;
  interrupts();
}

FLASHMEM void instPreviewSetSf2PresetModal(bool active) {
  noInterrupts();
  if (active) previewModalFlags |= 0x02u;
  else previewModalFlags &= (uint8_t)~0x02u;
  interrupts();
}

FLASHMEM void instPreviewSetSamplerBrowserModal(bool active) {
  noInterrupts();
  if (active) previewModalFlags |= 0x04u;
  else previewModalFlags &= (uint8_t)~0x04u;
  interrupts();
}

FLASHMEM void instPreviewClearPlayHold() {
  instPreviewPlayHeld = false;
  instPreviewPlayReleasePending = false;
  instPreviewPlaySlot = -1;
}

FLASHMEM bool instPreviewGetReadySlot(int &outSlot, InstType &outType) {
  if ((previewModalFlags & 0x02u) != 0) {
    if (!sf2PreviewGetReadySlot(outSlot)) return false;
    outType = InstType::SoundFont;
    return true;
  }
  if (!instPreviewCursorReady || instPreviewSlot < 0 || instPreviewSlot >= NUM_INSTRUMENTS) {
    return false;
  }
  outSlot = (int)instPreviewSlot;
  outType = (InstType)patches[outSlot].type;
  return true;
}

FLASHMEM void instPreviewRemoveTempFile() {
  if (SD.sdfs.exists(PREV_INST_TMP_PATH)) {
    SD.sdfs.remove(PREV_INST_TMP_PATH);
  }
}

FLASHMEM static void instPreviewStopActiveNotes() {
  instPreviewPlayHeld = false;
  instPreviewPlayReleasePending = false;
  instPreviewPlaySlot = -1;
  int8_t s = instPreviewSlot;
  if (s >= 0 && s < NUM_INSTRUMENTS) {
    fmSynthSilenceInst(s);
  }
}

FLASHMEM static void instPreviewOnCursorChanged() {
  instPreviewStopActiveNotes();
  noInterrupts();
  instPreviewCursorReady = false;
  interrupts();
  instPreviewLoadedPath[0] = '\0';
}

FLASHMEM static int instPreviewResolveTargetSlot() {
  if (instBrowserModalOpen) {
    return constrain(instBrowserSlot, 0, NUM_INSTRUMENTS - 1);
  }
  if (typePresetModalOpen) {
    return constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  }
  if (sysPresetsModalOpen) {
    if (instPreviewSysSlot < 0 || instPreviewSysSlot >= NUM_INSTRUMENTS) {
      int chosen = 0;
      for (int i = 0; i < NUM_INSTRUMENTS; i++) {
        if (fmSynthIsSlotEmpty(i)) {
          chosen = i;
          break;
        }
      }
      instPreviewSysSlot = (int8_t)chosen;
    }
    return (int)instPreviewSysSlot;
  }
  return -1;
}

FLASHMEM static bool instPreviewCurrentCursorPath(char *out, size_t sz) {
  if ((previewModalFlags & 0x01u) == 0 || instBrowserCount <= 0 || !out || sz == 0) return false;
  const int idx = constrain(instBrowserCur, 0, instBrowserCount - 1);
  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (!ent || ent->isDir != 0) return false;

  if (instBrowserModalOpen) {
    if (strcmp(instBrowserDir, "/") == 0) {
      snprintf(out, sz, "/%.42s", ent->name);
    } else {
      snprintf(out, sz, "%.95s/%.42s", instBrowserDir, ent->name);
    }
  } else if (typePresetModalOpen) {
    if (typePresetIsGlobal) {
      snprintf(out, sz, "%s/%.42s", INST_PRESETS_DIR, ent->name);
    } else {
      char songInstDir[80];
      getSongInstrumentsDir(songInstDir, sizeof(songInstDir));
      snprintf(out, sz, "%s/%.42s", songInstDir, ent->name);
    }
  } else {
    if (sysPresetsModalOpen && sysPresetsInHeader) return false;
    if (sysPresetsSongMode) {
      char songInstDir[80];
      getSongInstrumentsDir(songInstDir, sizeof(songInstDir));
      snprintf(out, sz, "%s/%.42s", songInstDir, ent->name);
    } else {
      snprintf(out, sz, "%s/%.42s", INST_PRESETS_DIR, ent->name);
    }
  }
  return out[0] != '\0';
}

FLASHMEM static bool instPreviewCaptureBackup(int slot) {
  if (instPreviewBackupActive) return true;
  if (slot < 0 || slot >= NUM_INSTRUMENTS) return false;
  InstType origType = (InstType)patches[slot].type;
  if (origType == InstType::Sampler || origType == InstType::SoundFont) {
    if (!saveInstrumentFileToPath(slot, PREV_INST_TMP_PATH, false)) {
      return false;
    }
    instPreviewBackupOnSd = true;
  } else {
    instPreviewBackupPatch = patches[slot];
    instPreviewBackupTape = instTapePct[slot];
    instPreviewBackupComp = instCompPct[slot];
    instPreviewBackupFilter = instFilter[slot];
    instMidiMapSnapshotInst(slot, instPreviewBackupMap);
    instPreviewBackupOnSd = false;
  }
  instPreviewBackupSlot = (int8_t)slot;
  instPreviewBackupActive = true;
  return true;
}

FLASHMEM bool instPreviewEnsureLoaded() {
  if ((previewModalFlags & 0x02u) != 0) {
    return sf2PreviewEnsureLoaded();
  }
  int slot = instPreviewResolveTargetSlot();
  char path[144];
  if (slot < 0 || !instPreviewCurrentCursorPath(path, sizeof(path))) return false;
  if (instPreviewCursorReady && instPreviewSlot == slot && strcasecmp(instPreviewLoadedPath, path) == 0) {
    return true;
  }

  instPreviewStopActiveNotes();
  noInterrupts();
  instPreviewCursorReady = false;
  interrupts();

  if (!instPreviewCaptureBackup(slot)) return false;
  if (!fmSynthLoadInstrumentFile(slot, path)) {
    instPreviewLoadedPath[0] = '\0';
    return false;
  }
  fmSynthRefreshEnvelopeRates(slot);
  snprintf(instPreviewLoadedPath, sizeof(instPreviewLoadedPath), "%s", path);
  noInterrupts();
  instPreviewSlot = (int8_t)slot;
  instPreviewCursorReady = true;
  interrupts();
  return true;
}

FLASHMEM void instPreviewCancelAndRestore() {
  instPreviewStopActiveNotes();
  noInterrupts();
  instPreviewCursorReady = false;
  instPreviewSlot = -1;
  interrupts();
  instPreviewLoadedPath[0] = '\0';

  if (instPreviewBackupActive) {
    int slot = instPreviewBackupSlot;
    instPreviewBackupActive = false;
    instPreviewBackupSlot = -1;
    if (slot >= 0 && slot < NUM_INSTRUMENTS) {
      fmSynthSilenceInst(slot);
      if (instPreviewBackupOnSd) {
        fmSynthLoadInstrumentFile(slot, PREV_INST_TMP_PATH);
        fmSynthRefreshEnvelopeRates(slot);
        instPreviewRemoveTempFile();
      } else {
        samplerClearSlot(slot);
        sf2ClearSlot(slot);
        instInsertTailBlocks[slot] = 0;
        resetInstDriveState(slot);
        patches[slot] = instPreviewBackupPatch;
        syncInstCurLevel(slot);
        instTapePct[slot] = instPreviewBackupTape;
        instCompPct[slot] = instPreviewBackupComp;
        instFilter[slot] = instPreviewBackupFilter;
        syncInstSlotInsertParams(slot, instTapePct[slot], instCompPct[slot]);
        instMidiMapRestoreInst(slot, instPreviewBackupMap);
        fmSynthRefreshEnvelopeRates(slot);
      }
    }
    instPreviewBackupOnSd = false;
  }
  instPreviewSysSlot = -1;
}

FLASHMEM static void instPreviewCommit() {
  instPreviewStopActiveNotes();
  noInterrupts();
  instPreviewCursorReady = false;
  instPreviewSlot = -1;
  interrupts();
  instPreviewLoadedPath[0] = '\0';
  if (instPreviewBackupOnSd) {
    instPreviewRemoveTempFile();
  }
  instPreviewBackupActive = false;
  instPreviewBackupOnSd = false;
  instPreviewBackupSlot = -1;
  instPreviewSysSlot = -1;
}

FLASHMEM static uint8_t instPreviewPickNote(int slot) {
  if ((InstType)patches[slot].type == InstType::Sampler) {
    if (samplerHasSample(slot, 24)) return (uint8_t)(SAMPLER_BASE_NOTE + 24); // "C4" (MIDI 60) on Capstan Sampler
    if (samplerHasSample(slot, 12)) return (uint8_t)(SAMPLER_BASE_NOTE + 12); // "C3" (MIDI 48) fallback
    uint64_t mask = samplerKeyMask(slot);
    if (mask == 0) return 0xFFu;
    return (uint8_t)(SAMPLER_BASE_NOTE + __builtin_ctzll(mask));
  }
  return 60u;
}

FLASHMEM void instPreviewPlayPress() {
  if (!instPreviewEnsureLoaded()) return;
  int slot = -1;
  InstType iType = InstType::None;
  if (!instPreviewGetReadySlot(slot, iType)) return;

  if (instPreviewPlayHeld || instPreviewPlayReleasePending) {
    if (instPreviewPlaySlot >= 0 && instPreviewPlaySlot < NUM_INSTRUMENTS) {
      fmSynthNoteOff(instPreviewPlaySlot, instPreviewPlayNote);
    }
    instPreviewPlayHeld = false;
    instPreviewPlayReleasePending = false;
    instPreviewPlaySlot = -1;
  }

  const FmPatch &p = patches[slot];
  if ((InstType)p.type == InstType::NoiseDrone && p.algorithm == (uint8_t)NdTrigMode::Latch) {
    fmSynthNoteOn(slot, 60, 104, 0, true);
    return;
  }

  uint8_t note = instPreviewPickNote(slot);
  if (note == 0xFFu) return;
  uint8_t prevVel = (iType == InstType::Sampler) ? 127u : 104u;
  if (!fmSynthNoteOn(slot, note, prevVel, 0, true)) return;
  instPreviewPlaySlot = (int8_t)slot;
  instPreviewPlayNote = note;
  instPreviewPlayHeld = true;
  instPreviewPlayReleasePending = false;
  instPreviewPlayMinOffMs = millis() + 350u;
}

FLASHMEM void instPreviewPlayRelease() {
  if (!instPreviewPlayHeld) return;
  instPreviewPlayHeld = false;
  if ((int32_t)(millis() - instPreviewPlayMinOffMs) >= 0) {
    if (instPreviewPlaySlot >= 0 && instPreviewPlaySlot < NUM_INSTRUMENTS) {
      int s = instPreviewPlaySlot;
      const FmPatch &p = patches[s];
      if ((InstType)p.type == InstType::NoiseDrone &&
          p.algorithm == (uint8_t)NdTrigMode::Auto &&
          transport.mode != TransportMode::Running) {
        fmSynthSilenceInst(s);
      } else {
        fmSynthNoteOff(s, instPreviewPlayNote);
      }
    }
    instPreviewPlaySlot = -1;
    instPreviewPlayReleasePending = false;
  } else {
    instPreviewPlayReleasePending = true;
  }
}

FLASHMEM static void scanPresetsDirectoryWindow(const char *dirPath, bool createIfMissing,
                                                const InstBrowserEntry *pivot, int pivotIdx, int wantStart,
                                                const char *matchInstName = nullptr, int *outMatchIdx = nullptr,
                                                InstBrowserEntry *outMatchEntry = nullptr) {
  if (outMatchIdx) *outMatchIdx = -1;
  instBrowserPresetMode = true;
  if (!dirPath || !dirPath[0]) {
    instBrowserCount = 0;
    instBrowserWinStart = 0;
    instBrowserWinCount = 0;
    return;
  }
  if (createIfMissing) {
    if (!SD.sdfs.exists(ROOT_DIR)) {
      SD.sdfs.mkdir(ROOT_DIR);
    }
    if (!SD.sdfs.exists(dirPath)) {
      SD.sdfs.mkdir(dirPath);
    }
  } else if (!SD.sdfs.exists(dirPath)) {
    instBrowserCount = 0;
    instBrowserWinStart = 0;
    instBrowserWinCount = 0;
    return;
  }

  FsFile dir = SD.sdfs.open(dirPath, O_RDONLY);
  if (!dir.isOpen() || !dir.isDir()) {
    if (dir.isOpen()) dir.close();
    instBrowserCount = 0;
    instBrowserWinStart = 0;
    instBrowserWinCount = 0;
    return;
  }

  InstBrowserEntry pivotCopy{};
  const bool usePivot = (pivot != nullptr);
  const bool wantMatch = (matchInstName != nullptr && matchInstName[0] != '\0');
  bool hasMatched = false;
  int beforeMatchCount = 0;
  InstBrowserEntry bestMatch{};
  int pOff = 0;
  int leftCap = 0;
  int rightCap = MAX_INST_BROWSER_ENTRIES;
  int leftCount = 0;
  int rightCount = 0;
  int totalCount = 0;

  if (usePivot) {
    pivotCopy = *pivot;
    pOff = constrain(pivotIdx - wantStart, 0, MAX_INST_BROWSER_ENTRIES - 1);
    leftCap = pOff;
    rightCap = (MAX_INST_BROWSER_ENTRIES - 1) - pOff;
  }

  FsFile entry;
  while (entry.openNext(&dir, O_RDONLY)) {
    char nameBuf[64] = {};
    entry.getName(nameBuf, sizeof(nameBuf));
    bool isSubDir = entry.isDir();
    uint64_t fSize = isSubDir ? 0 : entry.fileSize();
    bool isHidden = entry.isHidden() || (nameBuf[0] == '.');

    SingleInstDisk sid{};
    bool validFmi = false;
    if (!isSubDir && !isHidden && hasFmiExtension(nameBuf) &&
        fSize >= sizeof(SingleInstDisk) && strlen(nameBuf) < sizeof(instBrowserEntries[0].name)) {
      if (entry.read(&sid, sizeof(sid)) == (int)sizeof(sid) &&
          memcmp(sid.magic, "M8FI", 4) == 0 && sid.version == 3 &&
          instEngineForType((InstType)sid.patch.type) != nullptr) {
        validFmi = true;
      }
    }
    entry.close();

    if (!validFmi) continue;

    InstBrowserEntry item{};
    snprintf(item.name, sizeof(item.name), "%s", nameBuf);
    item.isDir = 0;
    item.instType = sid.patch.type;
    sanitizeInstName(sid.patch.name, item.instName, sizeof(item.instName), 0, (InstType)sid.patch.type);

    if (wantMatch) {
      int mcmp = strcasecmp(item.instName, matchInstName);
      if (mcmp < 0) {
        beforeMatchCount++;
      } else if (mcmp == 0) {
        if (!hasMatched || instPresetEntryComesBefore(item, bestMatch)) {
          bestMatch = item;
          hasMatched = true;
        }
      }
    }

    totalCount++;
    if (!usePivot) {
      pagedInsertSmallest(instBrowserEntries, rightCount, rightCap, item, instPresetEntryComesBefore);
    } else if (instPresetEntryComesBefore(item, pivotCopy)) {
      pagedInsertLargest(instBrowserEntries, leftCount, leftCap, item, instPresetEntryComesBefore);
    } else if (instPresetEntryComesBefore(pivotCopy, item)) {
      pagedInsertSmallest(&instBrowserEntries[pOff + 1], rightCount, rightCap, item, instPresetEntryComesBefore);
    }
    keepStreaming();
  }
  dir.close();

  if (hasMatched) {
    if (outMatchIdx) *outMatchIdx = beforeMatchCount;
    if (outMatchEntry) *outMatchEntry = bestMatch;
  }

  pagedFinalizeWindow(instBrowserEntries, usePivot, pivotCopy, pivotIdx, pOff, leftCount, rightCount,
                      totalCount, instBrowserCount, instBrowserWinStart, instBrowserWinCount);
}

FLASHMEM static void rescanInstBrowserWindow(const InstBrowserEntry *pivot, int pivotIdx, int wantStart) {
  if (instBrowserPresetMode) {
    bool useGlobal = sysPresetsModalOpen ? !sysPresetsSongMode : typePresetIsGlobal;
    if (useGlobal) {
      scanPresetsDirectoryWindow(INST_PRESETS_DIR, false, pivot, pivotIdx, wantStart);
    } else {
      char songDir[80];
      getSongInstrumentsDir(songDir, sizeof(songDir));
      scanPresetsDirectoryWindow(songDir, false, pivot, pivotIdx, wantStart);
    }
  } else {
    scanInstBrowserDirectoryWindow(pivot, pivotIdx, wantStart);
  }
}

FLASHMEM static void syncInstBrowserScroll() {
  pagedSyncWindowScroll(instBrowserCount, INST_BROWSER_VISIBLE_ROWS, MAX_INST_BROWSER_ENTRIES,
                        instBrowserCur, instBrowserScr, instBrowserWinStart, instBrowserWinCount,
                        instBrowserEntries, rescanInstBrowserWindow);
}

FLASHMEM bool isInstBrowserOpen() {
  return instBrowserModalOpen;
}

FLASHMEM int instBrowserTargetSlot() {
  return instBrowserSlot;
}

FLASHMEM const char *instBrowserCurrentDir() {
  return instBrowserDir;
}

FLASHMEM int instBrowserEntryCount() {
  return instBrowserCount;
}

FLASHMEM int instBrowserCursor() {
  return instBrowserCur;
}

FLASHMEM int instBrowserScroll() {
  return instBrowserScr;
}

FLASHMEM const InstBrowserEntry *instBrowserEntryAt(int idx) {
  if (idx < instBrowserWinStart || idx >= instBrowserWinStart + instBrowserWinCount) return nullptr;
  return &instBrowserEntries[idx - instBrowserWinStart];
}

FLASHMEM void openInstBrowser(int instIdx) {
  instPreviewCancelAndRestore();
  closeSf2Browser();
  instBrowserSlot = constrain(instIdx, 0, NUM_INSTRUMENTS - 1);

  if (!SD.sdfs.exists(ROOT_DIR)) {
    SD.sdfs.mkdir(ROOT_DIR);
  }
  if (!SD.sdfs.exists(INST_PRESETS_DIR)) {
    SD.sdfs.mkdir(INST_PRESETS_DIR);
  }

  const char *song = currentSongName();
  if (!song || !song[0]) song = "INIT";
  char songInstDir[80];
  snprintf(songInstDir, sizeof(songInstDir), "%s/%s/INSTRUMENTS", SONGS_DIR, song);

  if (instBrowserDir[0] == '\0' || !SD.sdfs.exists(instBrowserDir)) {
    if (SD.sdfs.exists(songInstDir)) {
      snprintf(instBrowserDir, sizeof(instBrowserDir), "%s", songInstDir);
    } else {
      snprintf(instBrowserDir, sizeof(instBrowserDir), "%s", INST_PRESETS_DIR);
    }
  }

  char targetFile[24] = {};
  if (!fmSynthIsSlotEmpty(instBrowserSlot) && patches[instBrowserSlot].name[0] != '\0') {
    snprintf(targetFile, sizeof(targetFile), "%s.FMI", patches[instBrowserSlot].name);
  }

  int matchedIdx = -1;
  InstBrowserEntry matchedEntry{};
  instBrowserCur = 0;
  instBrowserScr = 0;
  scanInstBrowserDirectoryWindow(nullptr, 0, 0, targetFile[0] ? targetFile : nullptr, &matchedIdx, &matchedEntry);

  // If the current song's INSTRUMENTS folder is empty, automatically check INSTRUMENT_PRESETS
  if (instBrowserCount <= 1 && strcasecmp(instBrowserDir, songInstDir) == 0 &&
      SD.sdfs.exists(INST_PRESETS_DIR)) {
    snprintf(instBrowserDir, sizeof(instBrowserDir), "%s", INST_PRESETS_DIR);
    scanInstBrowserDirectoryWindow(nullptr, 0, 0, targetFile[0] ? targetFile : nullptr, &matchedIdx, &matchedEntry);
  } else if (instBrowserCount <= 1 && strcasecmp(instBrowserDir, INST_PRESETS_DIR) == 0 &&
             SD.sdfs.exists(songInstDir)) {
    snprintf(instBrowserDir, sizeof(instBrowserDir), "%s", songInstDir);
    scanInstBrowserDirectoryWindow(nullptr, 0, 0, targetFile[0] ? targetFile : nullptr, &matchedIdx, &matchedEntry);
    if (instBrowserCount <= 1) {
      snprintf(instBrowserDir, sizeof(instBrowserDir), "%s", INST_PRESETS_DIR);
      scanInstBrowserDirectoryWindow(nullptr, 0, 0, targetFile[0] ? targetFile : nullptr, &matchedIdx, &matchedEntry);
    }
  }

  // Highlight the current slot's instrument file if present in the directory
  if (matchedIdx >= 0) {
    instBrowserCur = matchedIdx;
    if (matchedIdx >= instBrowserWinCount) {
      int maxScroll = max(0, instBrowserCount - INST_BROWSER_VISIBLE_ROWS);
      instBrowserScr = constrain(instBrowserCur - INST_BROWSER_VISIBLE_ROWS + 1, 0, maxScroll);
      int maxWinStart = max(0, instBrowserCount - MAX_INST_BROWSER_ENTRIES);
      int wantStart = constrain(instBrowserScr - 12, 0, maxWinStart);
      scanInstBrowserDirectoryWindow(&matchedEntry, matchedIdx, wantStart);
    }
  } else if (instBrowserCount > 1 && instBrowserWinCount > 0 && strcmp(instBrowserEntries[0].name, "..") == 0) {
    instBrowserCur = 1;
  }
  syncInstBrowserScroll();
  instBrowserModalOpen = true;
  syncFmiPreviewModalFlag();
}

FLASHMEM void closeInstBrowser() {
  instPreviewCancelAndRestore();
  instBrowserModalOpen = false;
  syncFmiPreviewModalFlag();
}

FLASHMEM void instBrowserMove(int dy, int pageDelta) {
  if (!instBrowserModalOpen || instBrowserCount <= 0) return;
  int step = dy + pageDelta * INST_BROWSER_VISIBLE_ROWS;
  if (step == 0) return;
  instPreviewOnCursorChanged();
  instBrowserCur = constrain(instBrowserCur + step, 0, instBrowserCount - 1);
  syncInstBrowserScroll();
}

FLASHMEM bool instBrowserConfirm() {
  if (!instBrowserModalOpen || instBrowserCount <= 0) return false;
  const int idx = constrain(instBrowserCur, 0, instBrowserCount - 1);
  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (!ent) return false;
  char entName[sizeof(instBrowserEntries[0].name)];
  const bool isDir = (ent->isDir != 0);
  memcpy(entName, ent->name, sizeof(entName));
  entName[sizeof(entName) - 1] = '\0';

  if (isDir) {
    instPreviewOnCursorChanged();
    if (!pagedStepBrowserDir(instBrowserDir, sizeof(instBrowserDir), entName)) return false;
    scanInstBrowserDirectory();
    if (instBrowserCount > 1 && instBrowserWinCount > 0 && strcmp(instBrowserEntries[0].name, "..") == 0) {
      instBrowserCur = 1;
    }
    syncInstBrowserScroll();
    return false;
  }

  // Selected an .FMI instrument file: load it into the target instrument slot
  char fullPath[144];
  if (strcmp(instBrowserDir, "/") == 0) {
    snprintf(fullPath, sizeof(fullPath), "/%.42s", entName);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%.95s/%.42s", instBrowserDir, entName);
  }
  if (instPreviewCursorReady && instPreviewSlot == instBrowserSlot &&
      strcasecmp(instPreviewLoadedPath, fullPath) == 0) {
    instPreviewCommit();
    instBrowserModalOpen = false;
    syncFmiPreviewModalFlag();
    return true;
  }
  instPreviewOnCursorChanged();
  if (!fmSynthLoadInstrumentFile(instBrowserSlot, fullPath)) {
    return false;
  }
  instPreviewCommit();
  instBrowserModalOpen = false;
  syncFmiPreviewModalFlag();
  return true;
}

// ============================================================================
// System Settings & Instrument Type Preset Scanners & Modals
// ============================================================================
FLASHMEM static void scanPresetsInDirectory(const char *dirPath, bool createIfMissing,
                                            const InstBrowserEntry *delPrevPivot = nullptr, int delPrevIdx = -1) {
  scanPresetsDirectoryWindow(dirPath, createIfMissing, nullptr, 0, 0);
  if (delPrevPivot != nullptr && delPrevIdx >= 0 && instBrowserCount > MAX_INST_BROWSER_ENTRIES) {
    instBrowserCur = constrain(instBrowserCur, 0, instBrowserCount - 1);
    int maxScroll = max(0, instBrowserCount - INST_BROWSER_VISIBLE_ROWS);
    instBrowserScr = constrain(instBrowserScr, 0, maxScroll);
    if (instBrowserCur < instBrowserScr) {
      instBrowserScr = instBrowserCur;
    } else if (instBrowserCur >= instBrowserScr + INST_BROWSER_VISIBLE_ROWS) {
      instBrowserScr = instBrowserCur - INST_BROWSER_VISIBLE_ROWS + 1;
    }
    int visEnd = min(instBrowserCount - 1, instBrowserScr + INST_BROWSER_VISIBLE_ROWS - 1);
    if (visEnd >= instBrowserWinCount) {
      int maxWinStart = max(0, instBrowserCount - MAX_INST_BROWSER_ENTRIES);
      int wantStart = constrain(instBrowserScr - 12, 0, maxWinStart);
      if (delPrevIdx >= wantStart && delPrevIdx < wantStart + MAX_INST_BROWSER_ENTRIES) {
        scanPresetsDirectoryWindow(dirPath, false, delPrevPivot, delPrevIdx, wantStart);
      }
    }
  }
  syncInstBrowserScroll();
}

FLASHMEM bool isSysPresetsModalOpen() {
  return sysPresetsModalOpen;
}

FLASHMEM uint8_t sysPresetsModalState() {
  if (!sysPresetsModalOpen) return 0;
  return (uint8_t)(1u | (sysPrstSmpDelOpen ? 2u : 0u));
}

FLASHMEM bool isSysPresetsSongMode() {
  return sysPresetsSongMode;
}

FLASHMEM bool isSysPresetsHeaderSelected() {
  return sysPresetsInHeader;
}

FLASHMEM int sysPresetsActionCol() {
  return (int)sysPresetsCol;
}

FLASHMEM void setSysPresetsActionCol(int col) {
  sysPresetsCol = (uint8_t)constrain(col, 0, SYS_PRESET_ACT_COUNT - 1);
}

FLASHMEM bool isSysPresetDeleteConfirmActive(int idx) {
  if (!sysPresetsModalOpen || sysPresetsInHeader || sysPresetDelConfirmIdx < 0) return false;
  if ((int32_t)(sysPresetDelConfirmUntilMs - millis()) <= 0) {
    sysPresetDelConfirmIdx = -1;
    return false;
  }
  return (idx < 0) || (sysPresetDelConfirmIdx == idx);
}

FLASHMEM void openSysPresetsModal(bool songMode, const char *focusInstName) {
  instPreviewCancelAndRestore();
  closeSf2Browser();
  instBrowserModalOpen = false;
  typePresetModalOpen = false;
  sysPresetsSongMode = songMode;
  sysPresetDelConfirmIdx = -1;
  closeSysPresetSamplerDelModal();
  sysPresetsCol = SYS_PRESET_ACT_EDIT;
  instBrowserCur = 0;
  instBrowserScr = 0;

  int matchedIdx = -1;
  InstBrowserEntry matchedEntry{};
  char songDir[80] = {};
  const char *dirPath = INST_PRESETS_DIR;
  bool createDir = true;
  if (songMode) {
    getSongInstrumentsDir(songDir, sizeof(songDir));
    dirPath = songDir;
    createDir = false;
  }
  scanPresetsDirectoryWindow(dirPath, createDir, nullptr, 0, 0,
                             (focusInstName && focusInstName[0]) ? focusInstName : nullptr,
                             &matchedIdx, &matchedEntry);
  if (matchedIdx >= 0 && instBrowserCount > 0) {
    instBrowserCur = constrain(matchedIdx, 0, instBrowserCount - 1);
    if (instBrowserCur >= instBrowserWinCount) {
      int maxScroll = max(0, instBrowserCount - INST_BROWSER_VISIBLE_ROWS);
      instBrowserScr = constrain(instBrowserCur - INST_BROWSER_VISIBLE_ROWS + 1, 0, maxScroll);
      int maxWinStart = max(0, instBrowserCount - MAX_INST_BROWSER_ENTRIES);
      int wantStart = constrain(instBrowserScr - 12, 0, maxWinStart);
      scanPresetsDirectoryWindow(dirPath, false, &matchedEntry, instBrowserCur, wantStart);
    }
  }
  syncInstBrowserScroll();
  sysPresetsInHeader = (instBrowserCount <= 0);
  sysPresetsModalOpen = true;
  syncFmiPreviewModalFlag();
}

FLASHMEM void closeSysPresetsModal() {
  instPreviewCancelAndRestore();
  sysPresetsModalOpen = false;
  sysPresetsSongMode = false;
  sysPresetsInHeader = false;
  sysPresetsCol = SYS_PRESET_ACT_EDIT;
  sysPresetDelConfirmIdx = -1;
  closeSysPresetSamplerDelModal();
  syncFmiPreviewModalFlag();
}

FLASHMEM void sysPresetsMoveCursor(int dx, int dy, bool pageJump) {
  if (!sysPresetsModalOpen) return;
  sysPresetDelConfirmIdx = -1;

  if (dy != 0) {
    if (sysPresetsInHeader) {
      if (dy > 0 && instBrowserCount > 0) {
        instPreviewOnCursorChanged();
        sysPresetsInHeader = false;
        sysPresetsCol = SYS_PRESET_ACT_EDIT;
        instBrowserCur = 0;
        instBrowserScr = 0;
        syncInstBrowserScroll();
      }
    } else if (!pageJump && dy < 0 && instBrowserCur <= 0) {
      instPreviewCancelAndRestore();
      sysPresetsInHeader = true;
    } else if (instBrowserCount > 0) {
      int step = pageJump ? (dy * INST_BROWSER_VISIBLE_ROWS) : dy;
      int nextCur = constrain(instBrowserCur + step, 0, instBrowserCount - 1);
      if (nextCur != instBrowserCur) {
        instPreviewOnCursorChanged();
        instBrowserCur = nextCur;
        syncInstBrowserScroll();
      }
    }
  }

  if (dx != 0 && !sysPresetsInHeader && instBrowserCount > 0) {
    if (pageJump) {
      int nextCur = constrain(instBrowserCur + dx * INST_BROWSER_VISIBLE_ROWS, 0, instBrowserCount - 1);
      if (nextCur != instBrowserCur) {
        instPreviewOnCursorChanged();
        instBrowserCur = nextCur;
        syncInstBrowserScroll();
      }
    } else {
      sysPresetsCol = (uint8_t)constrain((int)sysPresetsCol + dx, 0, SYS_PRESET_ACT_COUNT - 1);
    }
  }
}

FLASHMEM void armSysPresetDeleteConfirm(int idx) {
  if (!sysPresetsModalOpen || idx < 0 || idx >= instBrowserCount) return;
  instPreviewCancelAndRestore();
  sysPresetDelConfirmIdx = idx;
  sysPresetDelConfirmUntilMs = millis() + 3000u;
}

FLASHMEM void cancelSysPresetDeleteConfirm() {
  sysPresetDelConfirmIdx = -1;
}

FLASHMEM static bool buildSysPresetSampleDir(bool songMode, const char *stem, char *outDir, size_t outCap) {
  if (!outDir || outCap == 0) return false;
  outDir[0] = '\0';
  if (!stem || !stem[0]) return false;
  if (songMode) {
    const char *song = currentSongName();
    if (!song || !song[0]) song = "INIT";
    snprintf(outDir, outCap, "%s/%s/SAMPLES/%s", SONGS_DIR, song, stem);
  } else {
    snprintf(outDir, outCap, "%s/%s", PRESET_SAMPLES_DIR, stem);
  }
  return true;
}

FLASHMEM bool sysPresetDeleteConfirmed() {
  if (!isSysPresetDeleteConfirmActive() || instBrowserCount <= 0) {
    sysPresetDelConfirmIdx = -1;
    return false;
  }

  int idx = constrain(instBrowserCur, 0, instBrowserCount - 1);
  if (sysPresetDelConfirmIdx != idx) {
    sysPresetDelConfirmIdx = -1;
    return false;
  }
  sysPresetDelConfirmIdx = -1;
  instPreviewCancelAndRestore();

  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (!ent) return false;
  char fName[sizeof(instBrowserEntries[0].name)];
  memcpy(fName, ent->name, sizeof(fName));
  fName[sizeof(fName) - 1] = '\0';

  InstBrowserEntry prevPivot{};
  const InstBrowserEntry *prevEnt = (idx > 0) ? instBrowserEntryAt(idx - 1) : nullptr;
  if (prevEnt) {
    prevPivot = *prevEnt;
  }

  char fullPath[128];
  bool ok = false;
  if (sysPresetsSongMode) {
    char songDir[80];
    getSongInstrumentsDir(songDir, sizeof(songDir));
    snprintf(fullPath, sizeof(fullPath), "%s/%s", songDir, fName);
    ok = SD.sdfs.remove(fullPath);
    if (SD.sdfs.card()) {
      SD.sdfs.card()->syncDevice();
    }
    scanPresetsInDirectory(songDir, false, prevEnt ? &prevPivot : nullptr, idx - 1);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%s/%s", INST_PRESETS_DIR, fName);
    ok = SD.sdfs.remove(fullPath);
    if (SD.sdfs.card()) {
      SD.sdfs.card()->syncDevice();
    }
    scanPresetsInDirectory(INST_PRESETS_DIR, true, prevEnt ? &prevPivot : nullptr, idx - 1);
  }

  if (instBrowserCount <= 0) {
    sysPresetsInHeader = true;
    sysPresetsCol = SYS_PRESET_ACT_EDIT;
  }
  return ok;
}

FLASHMEM bool isSysPresetSamplerDelOpen() {
  return sysPresetsModalOpen && sysPrstSmpDelOpen;
}

FLASHMEM const char *sysPresetSamplerDelStem() {
  return sysPrstSmpDelStemBuf;
}

FLASHMEM bool sysPresetSamplerDelFmiSelected() {
  return sysPrstSmpDelFmiSel;
}

FLASHMEM bool sysPresetSamplerDelWavSelected() {
  return sysPrstSmpDelWavSel;
}

FLASHMEM int sysPresetSamplerDelRow() {
  return (int)sysPrstSmpDelRow;
}

FLASHMEM int sysPresetSamplerDelCol() {
  return (int)sysPrstSmpDelCol;
}

FLASHMEM void closeSysPresetSamplerDelModal() {
  sysPrstSmpDelOpen = false;
  sysPrstSmpDelTargetIdx = -1;
  sysPrstSmpDelFile[0] = '\0';
  sysPrstSmpDelStemBuf[0] = '\0';
}

FLASHMEM bool openSysPresetSamplerDelModal(int idx) {
  if (!sysPresetsModalOpen || idx < 0 || idx >= instBrowserCount) return false;
  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (!ent || (InstType)ent->instType != InstType::Sampler) return false;
  instPreviewCancelAndRestore();
  sysPresetDelConfirmIdx = -1;
  sysPrstSmpDelTargetIdx = idx;
  memcpy(sysPrstSmpDelFile, ent->name, sizeof(sysPrstSmpDelFile));
  sysPrstSmpDelFile[sizeof(sysPrstSmpDelFile) - 1] = '\0';
  extractFmiStem(sysPrstSmpDelFile, sysPrstSmpDelStemBuf, sizeof(sysPrstSmpDelStemBuf));
  if (sysPrstSmpDelStemBuf[0] == '\0' && ent->instName[0] != '\0') {
    snprintf(sysPrstSmpDelStemBuf, sizeof(sysPrstSmpDelStemBuf), "%s", ent->instName);
  }
  sysPrstSmpDelFmiSel = true;
  sysPrstSmpDelWavSel = false;
  sysPrstSmpDelRow = 0;
  sysPrstSmpDelCol = 0;
  sysPrstSmpDelOpen = true;
  return true;
}

FLASHMEM void sysPresetSamplerDelMove(int dx, int dy) {
  if (!sysPrstSmpDelOpen) return;
  if (dy != 0) {
    sysPrstSmpDelRow = (uint8_t)constrain((int)sysPrstSmpDelRow + dy, 0, 2);
  }
  if (dx != 0 && sysPrstSmpDelRow == 2) {
    sysPrstSmpDelCol = (uint8_t)constrain((int)sysPrstSmpDelCol + dx, 0, 1);
  }
}

FLASHMEM void sysPresetSamplerDelToggleCurrentBox() {
  if (!sysPrstSmpDelOpen) return;
  if (sysPrstSmpDelRow == 0) {
    sysPrstSmpDelFmiSel = !sysPrstSmpDelFmiSel;
  } else if (sysPrstSmpDelRow == 1) {
    sysPrstSmpDelWavSel = !sysPrstSmpDelWavSel;
  }
}

FLASHMEM int sysPresetSamplerDelExecute() {
  if (!sysPrstSmpDelOpen || !sysPresetsModalOpen) {
    closeSysPresetSamplerDelModal();
    return 0;
  }
  const bool wantFmi = sysPrstSmpDelFmiSel;
  const bool wantWav = sysPrstSmpDelWavSel;
  const int idx = constrain(sysPrstSmpDelTargetIdx >= 0 ? sysPrstSmpDelTargetIdx : instBrowserCur,
                            0, max(0, instBrowserCount - 1));
  char fName[sizeof(sysPrstSmpDelFile)];
  memcpy(fName, sysPrstSmpDelFile, sizeof(fName));
  fName[sizeof(fName) - 1] = '\0';
  char stem[sizeof(sysPrstSmpDelStemBuf)];
  memcpy(stem, sysPrstSmpDelStemBuf, sizeof(stem));
  stem[sizeof(stem) - 1] = '\0';

  closeSysPresetSamplerDelModal();
  if (!wantFmi && !wantWav) {
    return 0;
  }

  instPreviewCancelAndRestore();

  int resultMask = 0;
  bool anyError = false;

  if (wantWav && stem[0] != '\0') {
    char smpDir[112];
    if (buildSysPresetSampleDir(sysPresetsSongMode, stem, smpDir, sizeof(smpDir))) {
      samplerRemovePresetSampleDir(smpDir);
      resultMask |= 2;
    } else {
      anyError = true;
    }
  }

  if (wantFmi && fName[0] != '\0') {
    InstBrowserEntry prevPivot{};
    const InstBrowserEntry *prevEnt = (idx > 0) ? instBrowserEntryAt(idx - 1) : nullptr;
    if (prevEnt) {
      prevPivot = *prevEnt;
    }
    char fullPath[128];
    bool ok = false;
    if (sysPresetsSongMode) {
      char songDir[80];
      getSongInstrumentsDir(songDir, sizeof(songDir));
      snprintf(fullPath, sizeof(fullPath), "%s/%s", songDir, fName);
      ok = SD.sdfs.remove(fullPath);
      if (SD.sdfs.card()) {
        SD.sdfs.card()->syncDevice();
      }
      scanPresetsInDirectory(songDir, false, prevEnt ? &prevPivot : nullptr, idx - 1);
    } else {
      snprintf(fullPath, sizeof(fullPath), "%s/%s", INST_PRESETS_DIR, fName);
      ok = SD.sdfs.remove(fullPath);
      if (SD.sdfs.card()) {
        SD.sdfs.card()->syncDevice();
      }
      scanPresetsInDirectory(INST_PRESETS_DIR, true, prevEnt ? &prevPivot : nullptr, idx - 1);
    }
    if (instBrowserCount <= 0) {
      sysPresetsInHeader = true;
      sysPresetsCol = SYS_PRESET_ACT_EDIT;
    }
    if (ok) {
      resultMask |= 1;
    } else {
      anyError = true;
    }
  } else if (resultMask != 0 && SD.sdfs.card()) {
    SD.sdfs.card()->syncDevice();
  }

  return (anyError && resultMask == 0) ? -1 : resultMask;
}

// ============================================================================
// Standalone Preset Edit / Create Session (Global & Song Instrument Presets)
// ============================================================================
FLASHMEM void presetEditRemoveTempFile() {
  if (SD.sdfs.exists(PRESET_EDIT_TMP_PATH)) {
    SD.sdfs.remove(PRESET_EDIT_TMP_PATH);
  }
}

FLASHMEM bool isPresetEditSessionActive() {
  return presetEditActive;
}

FLASHMEM bool isPresetEditSongMode() {
  return presetEditSongMode;
}

FLASHMEM const char *presetEditFocusName() {
  return presetEditFocusInstName;
}

FLASHMEM void setPresetEditFocusName(const char *name) {
  if (!name || !name[0]) {
    presetEditFocusInstName[0] = '\0';
    return;
  }
  snprintf(presetEditFocusInstName, sizeof(presetEditFocusInstName), "%s", name);
}

FLASHMEM void assignUniquePresetDefaultName(int instIdx, InstType type, bool songMode) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  const InstEngineOps *ops = instEngineForType(type);
  const char *pfx = ops ? ops->defaultPrefix : "FM";

  char dirPath[80];
  char smpBaseDir[80];
  if (songMode) {
    getSongInstrumentsDir(dirPath, sizeof(dirPath));
    const char *song = currentSongName();
    if (!song || !song[0]) song = "INIT";
    snprintf(smpBaseDir, sizeof(smpBaseDir), "%s/%s/SAMPLES", SONGS_DIR, song);
  } else {
    snprintf(dirPath, sizeof(dirPath), "%s", INST_PRESETS_DIR);
    snprintf(smpBaseDir, sizeof(smpBaseDir), "%s", PRESET_SAMPLES_DIR);
  }

  for (int n = 1; n <= 99; n++) {
    char cand[MAX_SONG_NAME_LEN + 1];
    snprintf(cand, sizeof(cand), "%s_%02d", pfx, n);
    char fullPath[128];
    char smpPath[96];
    snprintf(fullPath, sizeof(fullPath), "%s/%s.FMI", dirPath, cand);
    snprintf(smpPath, sizeof(smpPath), "%s/%s", smpBaseDir, cand);
    if (!SD.sdfs.exists(fullPath) && !SD.sdfs.exists(smpPath)) {
      snprintf(patches[instIdx].name, sizeof(patches[instIdx].name), "%s", cand);
      setPresetEditFocusName(cand);
      return;
    }
  }
  snprintf(patches[instIdx].name, sizeof(patches[instIdx].name), "%s_01", pfx);
  setPresetEditFocusName(patches[instIdx].name);
}

FLASHMEM bool fmSynthResolvePresetRecordSampleDir(int instIdx, char *outDir, size_t outCap) {
  if (!outDir || outCap == 0) return false;
  outDir[0] = '\0';
  if (!presetEditActive || instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return false;

  InstType iType = (InstType)patches[instIdx].type;
  char clean[MAX_SONG_NAME_LEN + 1] = {};
  sanitizeInstName(patches[instIdx].name, clean, sizeof(clean), instIdx, iType);
  snprintf(patches[instIdx].name, sizeof(patches[instIdx].name), "%s", clean);

  if (!SD.sdfs.exists(ROOT_DIR)) SD.sdfs.mkdir(ROOT_DIR);

  char fmiDir[80];
  char smpBaseDir[80];
  if (presetEditSongMode) {
    const char *song = currentSongName();
    if (!song || !song[0]) song = "INIT";
    char songDir[64];
    snprintf(songDir, sizeof(songDir), "%s/%s", SONGS_DIR, song);
    if (!SD.sdfs.exists(SONGS_DIR)) SD.sdfs.mkdir(SONGS_DIR);
    if (!SD.sdfs.exists(songDir)) SD.sdfs.mkdir(songDir);
    snprintf(fmiDir, sizeof(fmiDir), "%s/INSTRUMENTS", songDir);
    snprintf(smpBaseDir, sizeof(smpBaseDir), "%s/SAMPLES", songDir);
  } else {
    if (!SD.sdfs.exists(SAMPLES_DIR)) SD.sdfs.mkdir(SAMPLES_DIR);
    snprintf(fmiDir, sizeof(fmiDir), "%s", INST_PRESETS_DIR);
    snprintf(smpBaseDir, sizeof(smpBaseDir), "%s", PRESET_SAMPLES_DIR);
  }
  if (!SD.sdfs.exists(smpBaseDir)) SD.sdfs.mkdir(smpBaseDir);

  const char *useStem = clean;
  if (presetEditDiskStem[0] == '\0' || strcasecmp(clean, presetEditDiskStem) != 0) {
    char candFmi[128];
    snprintf(candFmi, sizeof(candFmi), "%s/%s.FMI", fmiDir, clean);
    if (SD.sdfs.exists(candFmi)) {
      useStem = "_STAGE";
    }
    if (presetEditStagedRecStem[0] != '\0' && strcasecmp(presetEditStagedRecStem, useStem) != 0) {
      char prevStagedDir[96];
      char nextStagedDir[96];
      snprintf(prevStagedDir, sizeof(prevStagedDir), "%s/%s", smpBaseDir, presetEditStagedRecStem);
      snprintf(nextStagedDir, sizeof(nextStagedDir), "%s/%s", smpBaseDir, useStem);
      samplerMigratePresetSampleDir(instIdx, prevStagedDir, nextStagedDir);
    }
    snprintf(presetEditStagedRecStem, sizeof(presetEditStagedRecStem), "%s", useStem);
  }

  snprintf(outDir, outCap, "%s/%s", smpBaseDir, useStem);
  if (!SD.sdfs.exists(outDir)) {
    SD.sdfs.mkdir(outDir);
  }
  return SD.sdfs.exists(outDir);
}

FLASHMEM static int pickPresetEditScratchSlot() {
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if (fmSynthIsSlotEmpty(i)) return i;
  }
  for (int i = NUM_INSTRUMENTS - 1; i >= 0; i--) {
    const uint8_t dest = (uint8_t)(17 + i);
    bool routed = false;
    for (int t = 0; t < NUM_MIDI_TRACKS; t++) {
      if (midiTracks[t].outChannel == dest && !midiTracks[t].muted) {
        routed = true;
        break;
      }
    }
    if (!routed) return i;
  }
  return NUM_INSTRUMENTS - 1;
}

FLASHMEM static bool backupSlotForPresetEdit(int slot, bool &outWasEmpty) {
  if (slot < 0 || slot >= NUM_INSTRUMENTS) return false;
  if (fmSynthIsSlotEmpty(slot)) {
    outWasEmpty = true;
    presetEditRemoveTempFile();
    return true;
  }
  if (!saveInstrumentFileToPath(slot, PRESET_EDIT_TMP_PATH, false)) {
    return false;
  }
  outWasEmpty = false;
  return true;
}

FLASHMEM void endPresetEditSession() {
  if (!presetEditActive) return;
  instPreviewCancelAndRestore();

  const int slot = presetEditSlot;
  const bool wasEmpty = presetEditOrigWasEmpty;
  const int origCur = presetEditOrigInstCursor;
  const bool wasSongMode = presetEditSongMode;
  char stagedStem[MAX_SONG_NAME_LEN + 1] = {};
  snprintf(stagedStem, sizeof(stagedStem), "%s", presetEditStagedRecStem);

  presetEditActive = false;
  presetEditSlot = -1;
  presetEditDiskStem[0] = '\0';
  presetEditStagedRecStem[0] = '\0';

  if (slot >= 0 && slot < NUM_INSTRUMENTS) {
    fmSynthSilenceInst(slot);
    if (wasEmpty) {
      fmSynthDeleteSlot(slot);
    } else {
      if (!fmSynthLoadInstrumentFile(slot, PRESET_EDIT_TMP_PATH)) {
        fmSynthDeleteSlot(slot);
      } else {
        fmSynthRefreshEnvelopeRates(slot);
      }
      presetEditRemoveTempFile();
    }
  } else {
    presetEditRemoveTempFile();
  }

  if (stagedStem[0] != '\0') {
    char fmiPath[128];
    char smpDir[96];
    if (wasSongMode) {
      const char *song = currentSongName();
      if (!song || !song[0]) song = "INIT";
      snprintf(fmiPath, sizeof(fmiPath), "%s/%s/INSTRUMENTS/%s.FMI", SONGS_DIR, song, stagedStem);
      snprintf(smpDir, sizeof(smpDir), "%s/%s/SAMPLES/%s", SONGS_DIR, song, stagedStem);
    } else {
      snprintf(fmiPath, sizeof(fmiPath), "%s/%s.FMI", INST_PRESETS_DIR, stagedStem);
      snprintf(smpDir, sizeof(smpDir), "%s/%s", PRESET_SAMPLES_DIR, stagedStem);
    }
    if (strcasecmp(stagedStem, "_STAGE") == 0 || !SD.sdfs.exists(fmiPath)) {
      samplerRemovePresetSampleDir(smpDir);
      if (SD.sdfs.card()) {
        SD.sdfs.card()->syncDevice();
      }
    }
  }

  instListCursor = constrain(origCur, 0, NUM_INSTRUMENTS - 1);
}

FLASHMEM bool beginSysPresetEditSession(int &outSlot) {
  if (!sysPresetsModalOpen || sysPresetsInHeader || instBrowserCount <= 0) return false;
  const int idx = constrain(instBrowserCur, 0, instBrowserCount - 1);
  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (!ent || ent->isDir != 0) return false;

  const bool songMode = sysPresetsSongMode;
  char fName[sizeof(instBrowserEntries[0].name)];
  char focusName[MAX_SONG_NAME_LEN + 1];
  memcpy(fName, ent->name, sizeof(fName));
  fName[sizeof(fName) - 1] = '\0';
  snprintf(focusName, sizeof(focusName), "%s", ent->instName);

  char fullPath[128];
  if (songMode) {
    char songDir[80];
    getSongInstrumentsDir(songDir, sizeof(songDir));
    snprintf(fullPath, sizeof(fullPath), "%s/%s", songDir, fName);
  } else {
    snprintf(fullPath, sizeof(fullPath), "%s/%s", INST_PRESETS_DIR, fName);
  }

  // Restore any previewed slot back to the song's true slot state before snapshotting
  instPreviewCancelAndRestore();
  if (presetEditActive) {
    endPresetEditSession();
  }

  const int slot = pickPresetEditScratchSlot();
  bool wasEmpty = true;
  if (!backupSlotForPresetEdit(slot, wasEmpty)) {
    return false;
  }

  if (!fmSynthLoadInstrumentFile(slot, fullPath)) {
    if (wasEmpty) {
      fmSynthDeleteSlot(slot);
    } else {
      fmSynthLoadInstrumentFile(slot, PRESET_EDIT_TMP_PATH);
      fmSynthRefreshEnvelopeRates(slot);
      presetEditRemoveTempFile();
    }
    return false;
  }
  fmSynthRefreshEnvelopeRates(slot);

  presetEditActive = true;
  presetEditSongMode = songMode;
  presetEditOrigWasEmpty = wasEmpty;
  presetEditSlot = (int8_t)slot;
  presetEditOrigInstCursor = (int8_t)constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  extractFmiStem(fName, presetEditDiskStem, sizeof(presetEditDiskStem));
  presetEditStagedRecStem[0] = '\0';
  setPresetEditFocusName(patches[slot].name[0] ? patches[slot].name : focusName);
  outSlot = slot;
  return true;
}

FLASHMEM bool beginSysPresetNewSession(int &outSlot) {
  if (!sysPresetsModalOpen) return false;
  const bool songMode = sysPresetsSongMode;

  instPreviewCancelAndRestore();
  if (presetEditActive) {
    endPresetEditSession();
  }

  const int slot = pickPresetEditScratchSlot();
  bool wasEmpty = true;
  if (!backupSlotForPresetEdit(slot, wasEmpty)) {
    return false;
  }

  fmSynthDeleteSlot(slot);

  presetEditActive = true;
  presetEditSongMode = songMode;
  presetEditOrigWasEmpty = wasEmpty;
  presetEditSlot = (int8_t)slot;
  presetEditOrigInstCursor = (int8_t)constrain(instListCursor, 0, NUM_INSTRUMENTS - 1);
  presetEditFocusInstName[0] = '\0';
  presetEditDiskStem[0] = '\0';
  presetEditStagedRecStem[0] = '\0';
  outSlot = slot;
  return true;
}

FLASHMEM bool isTypePresetModalOpen() {
  return typePresetModalOpen;
}

FLASHMEM bool isTypePresetGlobal() {
  return typePresetIsGlobal;
}

FLASHMEM void openTypePresetModal(bool globalPresets) {
  instPreviewCancelAndRestore();
  closeSf2Browser();
  instBrowserModalOpen = false;
  sysPresetsModalOpen = false;
  sysPresetDelConfirmIdx = -1;
  typePresetIsGlobal = globalPresets;
  instBrowserCur = 0;
  instBrowserScr = 0;
  if (globalPresets) {
    scanPresetsInDirectory(INST_PRESETS_DIR, true);
  } else {
    char songInstDir[64];
    getSongInstrumentsDir(songInstDir, sizeof(songInstDir));
    scanPresetsInDirectory(songInstDir, false);
  }
  typePresetModalOpen = true;
  syncFmiPreviewModalFlag();
}

FLASHMEM void closeTypePresetModal() {
  instPreviewCancelAndRestore();
  typePresetModalOpen = false;
  syncFmiPreviewModalFlag();
}

FLASHMEM void typePresetModalMove(int dy, int pageDelta) {
  if (!typePresetModalOpen || instBrowserCount <= 0) return;
  int step = dy + pageDelta * INST_BROWSER_VISIBLE_ROWS;
  if (step == 0) return;
  instPreviewOnCursorChanged();
  instBrowserCur = constrain(instBrowserCur + step, 0, instBrowserCount - 1);
  syncInstBrowserScroll();
}

FLASHMEM bool typePresetModalConfirm(int targetSlot) {
  if (!typePresetModalOpen || instBrowserCount <= 0) return false;
  int idx = constrain(instBrowserCur, 0, instBrowserCount - 1);
  const InstBrowserEntry *ent = instBrowserEntryAt(idx);
  if (!ent) return false;
  char fName[sizeof(instBrowserEntries[0].name)];
  memcpy(fName, ent->name, sizeof(fName));
  fName[sizeof(fName) - 1] = '\0';

  char fullPath[128];
  if (typePresetIsGlobal) {
    snprintf(fullPath, sizeof(fullPath), "%s/%s", INST_PRESETS_DIR, fName);
  } else {
    char songInstDir[64];
    getSongInstrumentsDir(songInstDir, sizeof(songInstDir));
    snprintf(fullPath, sizeof(fullPath), "%s/%s", songInstDir, fName);
  }
  if (instPreviewCursorReady && instPreviewSlot == targetSlot &&
      strcasecmp(instPreviewLoadedPath, fullPath) == 0) {
    instPreviewCommit();
    typePresetModalOpen = false;
    syncFmiPreviewModalFlag();
    return true;
  }
  instPreviewOnCursorChanged();
  if (!fmSynthLoadInstrumentFile(targetSlot, fullPath)) {
    return false;
  }
  instPreviewCommit();
  typePresetModalOpen = false;
  syncFmiPreviewModalFlag();
  return true;
}

}  // namespace looper
