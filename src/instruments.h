// instruments.h — Modular Multi-Engine Instrument Host & Voice Manager
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <SD.h>
#include "config.h"
#include "sin_lut.h"
#include "dsp_math.h"

namespace looper {

extern volatile float instVarispeedPitchRatio;

struct InstAuxCascadeSums;

constexpr int NUM_INST_TYPES = 5;  // 0: 2-Op FM, 1: Phase Dist, 2: Sampler, 3: Noise Texture Drone, 4: SoundFont (.sf2)

enum class InstType : uint8_t {
  None = 0,        // Empty / unallocated instrument slot
  Fm2Op = 1,       // 2-Operator FM Synthesizer (src/inst_fm2op.*)
  PhaseDist = 2,   // Phase Distortion Synthesizer (src/inst_phasedist.*)
  Sampler = 3,     // SD Card WAV Sampler (src/inst_sampler.*)
  NoiseDrone = 4,  // Noise Texture Drone Synthesizer (src/inst_noisedrone.*)
  SoundFont = 5    // SoundFont 2.x (.sf2) Sample Instrument (src/inst_sf2.*)
};

// Per-operator / per-section specific parameter block (8 bytes)
struct FmOpParams {
  uint8_t wave;          // Waveform selector
  uint8_t level;         // 0..100
  uint16_t ratioX100;    // Ratio or Tuning parameter (engine-specific range)
  uint8_t feedback;      // Feedback / Mod mode / Line 2 level
  uint8_t reserved[3];   // Pad to 8 bytes
};
static_assert(sizeof(FmOpParams) == 8, "FmOpParams must be 8 bytes");

constexpr uint8_t INST_ENV_MAX = 127;
constexpr uint8_t INST_FX_MAX  = 100;

enum class InstFilterType : uint8_t {
  LowPass  = 0,
  HighPass = 1
};
constexpr int NUM_INST_FILTER_TYPES   = 2;
constexpr uint8_t INST_FILTER_CUT_MAX = 100;
constexpr uint8_t INST_FILTER_RES_MAX = 100;
constexpr uint8_t INST_FILTER_DEF_CUT = 100;
constexpr uint8_t INST_FILTER_DEF_RES = 0;

enum InstFilterCol : int {
  INST_FLT_COL_TYPE  = 0,
  INST_FLT_COL_CUT   = 1,
  INST_FLT_COL_RES   = 2,
  INST_FLT_COL_COUNT = 3
};

struct InstFilterParams {
  uint8_t type;
  uint8_t cutoff;
  uint8_t res;
};
static_assert(sizeof(InstFilterParams) == 3, "InstFilterParams must be 3 bytes");

constexpr InstFilterParams defaultInstFilterParams() {
  return { (uint8_t)InstFilterType::LowPass, INST_FILTER_DEF_CUT, INST_FILTER_DEF_RES };
}

constexpr InstFilterParams defaultInstFilterForType(InstType type) {
  switch (type) {
    case InstType::Fm2Op:      return { (uint8_t)InstFilterType::LowPass,  84, 0 }; // ~5.9 kHz silky LP, flat Butterworth
    case InstType::PhaseDist:  return { (uint8_t)InstFilterType::LowPass,  80, 8 }; // ~4.5 kHz warm analog LP, Q ~ 0.83
    case InstType::NoiseDrone: return { (uint8_t)InstFilterType::LowPass,  74, 6 }; // ~3.0 kHz mellow pad LP, Q ~ 0.79
    case InstType::Sampler:
    case InstType::SoundFont:
    default:                   return { (uint8_t)InstFilterType::LowPass, INST_FILTER_DEF_CUT, INST_FILTER_DEF_RES };
  }
}

enum InstEnvCol : int {
  INST_ENV_AMT   = 0,
  INST_ENV_ATK   = 1,
  INST_ENV_DEC   = 2,
  INST_ENV_SUS   = 3,
  INST_ENV_REL   = 4,
  INST_ENV_COUNT = 5
};

enum InstFxCol : int {
  INST_FX_DRIVE  = 0,
  INST_FX_CHORUS = 1,
  INST_FX_DELAY  = 2,
  INST_FX_DFB    = 3,
  INST_FX_REVERB = 4,
  INST_FX_TAPE   = 5,
  INST_FX_COMP   = 6,
  INST_FX_COUNT  = 7
};

// General Instrument View Envelope parameter block (5 bytes, all 0..127)
struct InstEnvParams {
  uint8_t amt;      // 0..127 (Envelope depth / amount)
  uint8_t attack;   // 0..127 (Envelope Attack)
  uint8_t decay;    // 0..127 (Envelope Decay)
  uint8_t sustain;  // 0..127 (Envelope Sustain)
  uint8_t release;  // 0..127 (Envelope Release)
};
static_assert(sizeof(InstEnvParams) == 5, "InstEnvParams must be 5 bytes");

// General Instrument View Effects parameter block (5 bytes, all 0..100%)
struct InstFxParams {
  uint8_t drive;          // 0..100 (Warm oversaturated distortion)
  uint8_t chorus;         // 0..100 (Stereo quadrature chorus, same as Master page)
  uint8_t delay;          // 0..100 (Stereo analog/tape delay, same as Master page)
  uint8_t delayFeedback;  // 0..100 (Delay feedback, same as Master page)
  uint8_t reverb;         // 0..127/100 (Stereo Schroeder reverb, same as Master page)
};
static_assert(sizeof(InstFxParams) == 5, "InstFxParams must be 5 bytes");

// 48-byte Patch stored per Instrument slot (I01..I08)
struct FmPatch {
  char name[MAX_SONG_NAME_LEN + 1];     // 13 bytes (null-terminated uppercase A-Z, 0-9, '_', '-')
  uint8_t type;                         // InstType (0 = None, 1 = Fm2Op, 2 = PhaseDist)
  uint8_t preset;                       // 0 .. NUM_FM_PRESETS - 1
  uint8_t algorithm;                    // Engine algorithm selector (Fm2Op: 0 = [A][B] parallel, 1 = [B]>[A] FM)
  FmOpParams op[2];                     // 16 bytes: Two 8-byte specific section parameter blocks
  InstEnvParams amp;                    // 5 bytes: General AMP envelope (AMT, Attack, Decay, Sustain, Release 0..127)
  InstEnvParams flt;                    // 5 bytes: General FLT envelope (AMT, Attack, Decay, Sustain, Release 0..127)
  InstFxParams fx;                      // 5 bytes: General FX row (DRIVE, CHORUS, DELAY, DELAY.FEEDBACK, REVERB 0..100)
  uint8_t levelEnc;                     // 1 byte: 0 = default/legacy 80 (0.0 dB unity), 1..101 = LEVEL 0..100 (lvl + 1)
};
static_assert(sizeof(FmPatch) == 48, "FmPatch must be 48 bytes");

inline uint8_t instPatchLevel(const FmPatch &p) {
  if (p.levelEnc == 0) return (uint8_t)VOLUME_UNITY;
  int v = (int)p.levelEnc - 1;
  return (uint8_t)(v < 0 ? 0 : (v > VOLUME_MAX ? VOLUME_MAX : v));
}

inline void setInstPatchLevel(FmPatch &p, int lvl) {
  int c = lvl < 0 ? 0 : (lvl > VOLUME_MAX ? VOLUME_MAX : lvl);
  p.levelEnc = (uint8_t)(c + 1);
}

// Shared voice & runtime state passed to modular instrument engines
enum class EnvStage : uint8_t { Idle = 0, Attack = 1, Decay = 2, Sustain = 3, Release = 4 };

struct FmInstRuntime {
  float pitchBendRatio = 1.0f;       // +/- 2 semitones
  float modWheelBoost = 0.0f;        // CC 1 (0..1)
  bool sustainPedal = false;         // CC 64
};

struct FmVoice {
  bool active = false;
  uint8_t instIdx = 0;
  uint8_t midiTrack = 0xFF;
  uint8_t note = 60;
  uint8_t velocity = 100;
  bool gate = false;
  bool sustained = false;
  uint8_t startSampleOffset = 0;
  uint32_t age = 0;

  uint32_t baseStep = 0;
  uint32_t opPhase[2] = {0, 0};
  uint32_t pdCycleParity = 0;
  float opPrev[2] = {0.0f, 0.0f};
  EnvStage ampStage = EnvStage::Idle;
  EnvStage fltStage = EnvStage::Idle;
  float ampEnv = 0.0f;
  float fltEnv = 0.0f;
  float velScale = 1.0f;
  float fltLp1 = 0.0f;       // TPT SVF state s1 (Left / Mono)
  float fltLp2 = 0.0f;       // TPT SVF state s2 (Left / Mono)
  float svfA1 = 0.0f;        // 1 / (1 + g * (g + k))
  float svfA2 = 0.0f;        // g * a1
  float svfA3 = 0.0f;        // g * a2
  uint8_t svfSubPhase = 0;   // 0..7 control-rate counter
  uint8_t svfMode = 0;       // 0 = Bypass, 1 = LP, 2 = HP, 3 = Closed (0 output)
  uint8_t svfTaperQ8 = 255;  // 0..255 closure taper across effOpen in (0, 0.02)
};
static_assert(sizeof(FmVoice) == 76, "FmVoice must be 76 bytes");

// Shared DSP utilities available to all modular instrument engines
// (INST_LUT_BITS / INST_LUT_SIZE / INST_LUT_MASK are defined in sin_lut.h)

struct FmInstEnvRates {
  InstEnvParams lastAmp;
  InstEnvParams lastFlt;
  InstFilterParams lastFilter;
  uint8_t fltType;           // 0 = LP, 1 = HP
  uint8_t fltEnvModActive;   // 1 if FLT: ENVELOPE dynamically modulates openness
  uint8_t svfStaticBypass;   // 1 if CUT==100 && RES==0 && flt.amt==0
  float ampAmt;
  float ampAtkInc;
  float ampDecMul;
  float ampSusLvl;
  float ampRelMul;
  float fltAmt;
  float fltAtkInc;
  float fltDecMul;
  float fltSusLvl;
  float fltRelMul;
  float svfCutNorm;          // 0.0f .. 1.0f (cutoff / 100.0f)
  float svfK;                // damping 1/Q from RES 0..100
  float svfQComp;            // high-Q passband headroom compensation
};

extern const SinLutTable sinLut;
extern uint32_t instNoiseRng;
extern FmInstEnvRates instEnvRates[NUM_INSTRUMENTS];
extern uint32_t chokedVoiceMask; // Bitmask of voices[0..31] currently in 64-sample linear choke fadeout

static inline const FmInstEnvRates &instCachedEnvRates(int instIdx) {
  uint32_t u = (uint32_t)instIdx;
  return instEnvRates[(u < (uint32_t)NUM_INSTRUMENTS) ? u : 0u];
}

static inline float instSinLutAt(uint32_t idx) {
  return sinLut.v[idx & INST_LUT_MASK];
}

static inline float instSinLutPhase32(uint32_t phase) {
  return instSinLutPhase32FromTable(sinLut, phase);
}

static inline float instNextWhiteNoise() {
  uint32_t x = instNoiseRng;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  instNoiseRng = x;
  return ((float)(int32_t)x) * (1.0f / 2147483648.0f);
}

float softLimitVoiceSvfSlow(float x);

static inline float softLimitVoiceSvf(float x) {
  return __builtin_expect(__builtin_fabsf(x) <= 1.8f, 1) ? x : softLimitVoiceSvfSlow(x);
}

static inline void instAdvanceEnvelope(EnvStage &stage, float &env, float atkInc, float decMul, float susLvl, float relMul) {
  switch (stage) {
    case EnvStage::Attack:
      env += atkInc;
      if (env >= 1.0f) {
        env = 1.0f;
        stage = EnvStage::Decay;
      }
      break;
    case EnvStage::Decay:
      env = susLvl + (env - susLvl) * decMul;
      if (__builtin_fabsf(env - susLvl) < 0.0005f) {
        env = susLvl;
        stage = EnvStage::Sustain;
      }
      break;
    case EnvStage::Sustain:
      env = susLvl;
      break;
    case EnvStage::Release:
      env *= relMul;
      if (env < 0.0008f) {
        env = 0.0f;
        stage = EnvStage::Idle;
      }
      break;
    default:
      env = 0.0f;
      break;
  }
}

static inline bool instAdvanceVoiceEnvelopesWithRates(FmVoice &v, const FmInstEnvRates &er) {
  instAdvanceEnvelope(v.fltStage, v.fltEnv,
                      er.fltAtkInc, er.fltDecMul, er.fltSusLvl, er.fltRelMul);
  instAdvanceEnvelope(v.ampStage, v.ampEnv,
                      er.ampAtkInc, er.ampDecMul, er.ampSusLvl, er.ampRelMul);
  if (v.ampStage == EnvStage::Idle ||
      er.ampAmt <= 0.0001f ||
      (v.ampStage == EnvStage::Sustain && v.ampEnv <= 0.0005f && (!v.gate || er.ampSusLvl <= 0.0005f))) {
    v.active = false;
    return false;
  }
  return true;
}

void instUpdateVoiceSvfCoeffsSlow(FmVoice &v, const FmInstEnvRates &er);
float instApplyVoiceFilterActive(FmVoice &v, const FmInstEnvRates &er, float rawSample);
void instApplyVoiceStereoFilterActive(FmVoice &v, const FmInstEnvRates &er,
                                      float rawL, float rawR,
                                      float &filtL, float &filtR);

static inline float instApplyVoiceFilterOnly(FmVoice &v, const FmInstEnvRates &er, float rawSample) {
  if (__builtin_expect((er.svfStaticBypass != 0u) && (v.svfMode == 0u), 1)) {
    return rawSample;
  }
  return instApplyVoiceFilterActive(v, er, rawSample);
}

static inline void instApplyVoiceStereoFilterOnly(FmVoice &v, const FmInstEnvRates &er,
                                                  float rawL, float rawR,
                                                  float &filtL, float &filtR) {
  if (__builtin_expect((er.svfStaticBypass != 0u) && (v.svfMode == 0u), 1)) {
    filtL = rawL;
    filtR = rawR;
    return;
  }
  instApplyVoiceStereoFilterActive(v, er, rawL, rawR, filtL, filtR);
}

static inline float instApplyVoiceFilterAndAmpWithRates(FmVoice &v, const FmInstEnvRates &er,
                                                        float rawSample, float voiceGain) {
  const float filtered = instApplyVoiceFilterOnly(v, er, rawSample);
  return filtered * (er.ampAmt * v.ampEnv) * voiceGain;
}

static inline void instApplyVoiceStereoFilterAndAmpWithRates(FmVoice &v, const FmInstEnvRates &er,
                                                             float rawL, float rawR, float voiceGain,
                                                             float &outL, float &outR) {
  float filtL = 0.0f, filtR = 0.0f;
  instApplyVoiceStereoFilterOnly(v, er, rawL, rawR, filtL, filtR);
  const float g = (er.ampAmt * v.ampEnv) * voiceGain;
  outL = filtL * g;
  outR = filtR * g;
}

static inline bool instAdvanceVoiceEnvelopes(FmVoice &v) {
  return instAdvanceVoiceEnvelopesWithRates(v, instCachedEnvRates((int)v.instIdx));
}

static inline float instApplyVoiceFilterAndAmp(FmVoice &v, float rawSample, float voiceGain) {
  return instApplyVoiceFilterAndAmpWithRates(v, instCachedEnvRates((int)v.instIdx), rawSample, voiceGain);
}

static inline void instApplyVoiceStereoFilterAndAmp(FmVoice &v, float rawL, float rawR, float voiceGain,
                                                    float &outL, float &outR) {
  instApplyVoiceStereoFilterAndAmpWithRates(v, instCachedEnvRates((int)v.instIdx), rawL, rawR, voiceGain, outL, outR);
}

uint16_t instEnvAttackMs(uint8_t param);
uint16_t instEnvDecayReleaseMs(uint8_t param);
const FmVoice *fmSynthVoiceAt(int voiceIdx);
bool fmSynthIsNoteActive(int instIdx, uint8_t note);

// Modular Instrument Engine Interface — each instrument (.h/.cpp) exports one InstEngineOps descriptor
struct InstEngineOps {
  InstType type;
  const char *typeName;      // Shown on Page::Instruments and Page::InstrumentType (e.g. "2-OP FM", "PHASE DIST")
  const char *shortBadge;    // Shown in Header Bar on Page::InstrumentEdit (e.g. "2OP", "PD")
  const char *defaultPrefix; // Prefix for default slot names (e.g. "FM", "PD")
  const char *sec0Title;     // Section 0 heading on Specific Instrument View
  const char *sec1Title;     // Section 1 heading on Specific Instrument View
  const char *sec2Title;     // Optional Section 2 heading on Specific Instrument View (nullptr if 2 sections)

  const FmPatch &(*defaultPatch)();
  void (*validatePatch)(FmPatch &p);

  // UI formatting & input editing hooks for the 4 main cells of each section (opIdx = 0..1, col = 0..3)
  void (*formatMainCell)(const FmPatch &p, int opIdx, int col,
                         const char *&outLabel, char *outVal, size_t valSz,
                         int &outBarVal, int &outBarMax);
  void (*adjustMainCell)(FmPatch &p, int opIdx, int col, int dx, int dy, int delta, int step);
  void (*resetMainCell)(FmPatch &p, const FmPatch &defPatch, int opIdx, int col);

  // Audio ISR per-voice block renderer (44.1 kHz, 128 frames)
  void (*renderVoice)(FmVoice &v, const FmPatch &p, const FmInstRuntime &rt,
                      int32_t *outL, int32_t *outR, int numFrames);
};

// Engine Registry Lookups
const InstEngineOps *instEngineForType(InstType type);
const InstEngineOps *instEngineAt(int typeIdx);
InstType instTypeAt(int typeIdx);
const char *instTypeName(InstType type);

// Lifecycle & Slot / Default Patch management
void fmSynthInit();
void fmSynthResetAll();
bool fmSynthIsSlotEmpty(int instIdx);
void fmSynthCreateInSlot(int instIdx, InstType type = InstType::Fm2Op);
void fmSynthDeleteSlot(int instIdx);
bool fmSynthCopySlot(int instIdx);
bool fmSynthPasteSlot(int instIdx);
bool fmSynthHasClipboard();

void fmSynthResetToDefault(int instIdx, bool keepName = true);

// Patch accessors
FmPatch &fmSynthPatch(int instIdx);
const FmPatch &fmSynthDefaultPatch(InstType type);
uint8_t instGetTape(int instIdx);
void instSetTape(int instIdx, int pct);
uint8_t instGetComp(int instIdx);
void instSetComp(int instIdx, int pct);
InstFilterParams instGetFilter(int instIdx);
uint8_t instGetFilterType(int instIdx);
void instSetFilterType(int instIdx, int type);
uint8_t instGetFilterCutoff(int instIdx);
void instSetFilterCutoff(int instIdx, int cutoff);
uint8_t instGetFilterRes(int instIdx);
void instSetFilterRes(int instIdx, int res);

// Real-time MIDI / Note control (ISR-safe & loop-safe via lock-free SynthEvent queue)
bool fmSynthNoteOn(int instIdx, uint8_t note, uint8_t velocity, uint8_t sampleOffset = 0,
                   bool allowSdIo = true, uint8_t midiTrack = 0xFF);
void fmSynthNoteOff(int instIdx, uint8_t note, uint8_t sampleOffset = 0, uint8_t midiTrack = 0xFF);
void fmSynthPitchBend(int instIdx, uint8_t lsb, uint8_t msb, uint8_t midiTrack = 0xFF);
void fmSynthCC(int instIdx, uint8_t cc, uint8_t val, uint8_t midiTrack = 0xFF);
void fmSynthSilenceInst(int instIdx);
void fmSynthReleaseDirectVoices(int instIdx);
void fmSynthSilenceMidiTrack(int midiTrack);
void fmSynthAllNotesOff();

// Audition helpers (trigger preview note/chord and schedule automatic release)
void fmSynthAudition(int instIdx, uint8_t note = 60, uint8_t velocity = 104, uint32_t durationMs = 360);
void fmSynthAuditionNotes(int instIdx, const uint8_t *notes, int count, uint8_t velocity = 104, uint32_t durationMs = 360);
void fmSynthService();
void fmSynthRefreshEnvelopeRates(int instIdx);
void fmSynthSetExportTailPhase(bool inTail);
bool fmSynthHasActiveOutput();

// Audio ISR block renderer (called from LooperEngine::update() at 44.1 kHz, 128 samples)
bool fmSynthRenderBlock(int32_t *outL, int32_t *outR, int numFrames,
                        int captureMidiTrack = -1, int32_t *capOutL = nullptr, int32_t *capOutR = nullptr,
                        float *auxChorL = nullptr, float *auxChorR = nullptr,
                        float *auxDlyL = nullptr,  float *auxDlyR = nullptr,
                        float *auxVerbL = nullptr, float *auxVerbR = nullptr,
                        uint8_t *outInstDeferMask = nullptr,
                        InstAuxCascadeSums *outInstDeferSums = nullptr);

// SD Card Persistence: Song instruments (`INST.DAT`) and individual `.FMI` files
bool fmSynthSaveSong(FsFile &f);
bool fmSynthLoadSong(FsFile &f);
bool fmSynthSaveInstrumentToSong(int instIdx);
bool fmSynthSaveInstrumentPreset(int instIdx);
bool fmSynthInstrumentSaveTargetExists(int instIdx, bool toSong, char *outLabel = nullptr, size_t labelSz = 0);
bool fmSynthLoadInstrumentFile(int instIdx, const char *fullPath);

// On-demand `.FMI` / `.sf2` / `.wav` browser preview control
uint8_t instPreviewModalMode(); // 0 = none, 1 = FMI/SF2 preset modal, 2 = Sampler WAV browser
void instPreviewSetSf2PresetModal(bool active);
void instPreviewSetSamplerBrowserModal(bool active);
void instPreviewClearPlayHold();
bool instPreviewGetReadySlot(int &outSlot, InstType &outType);
bool instPreviewEnsureLoaded();
void instPreviewPlayPress();
void instPreviewPlayRelease();
void instPreviewCancelAndRestore();
void instPreviewRemoveTempFile();

// SD Card Instrument File Browser Modal (`.FMI` files)
constexpr int INST_BROWSER_VISIBLE_ROWS = 7;
constexpr int INST_BROWSER_DIR_MAX = 96;

struct InstBrowserEntry {
  char name[43];
  uint8_t isDir;
  char instName[MAX_SONG_NAME_LEN + 1];
  uint8_t instType;
};

bool isInstBrowserOpen();
int instBrowserTargetSlot();
const char *instBrowserCurrentDir();
int instBrowserEntryCount();
int instBrowserCursor();
int instBrowserScroll();
const InstBrowserEntry *instBrowserEntryAt(int idx);

void openInstBrowser(int instIdx);
void closeInstBrowser();
void instBrowserMove(int dy, int pageDelta = 0);
bool instBrowserConfirm(); // returns true if an instrument file was loaded and browser closed

// System Settings Global Instrument Presets (`/Capstan/INSTRUMENT_PRESETS`) & Song Instrument Presets (`/Capstan/SONGS/<Song>/INSTRUMENTS`) Viewer, Editor & Delete Modal
enum SysPresetAction : int {
  SYS_PRESET_ACT_EDIT   = 0,
  SYS_PRESET_ACT_DELETE = 1,
  SYS_PRESET_ACT_COUNT  = 2
};

bool isSysPresetsModalOpen();
uint8_t sysPresetsModalState();
bool isSysPresetsSongMode();
bool isSysPresetsHeaderSelected();
int sysPresetsActionCol();
void setSysPresetsActionCol(int col);
bool isSysPresetDeleteConfirmActive(int idx = -1);
void openSysPresetsModal(bool songMode = false, const char *focusInstName = nullptr);
void closeSysPresetsModal();
void sysPresetsMoveCursor(int dx, int dy, bool pageJump = false);
void armSysPresetDeleteConfirm(int idx);
void cancelSysPresetDeleteConfirm();
bool sysPresetDeleteConfirmed(); // returns true if non-Sampler preset was deleted

// Sampler Preset Delete Overlay (independent .fmi & sample folder selection + DELETE / CANCEL)
bool isSysPresetSamplerDelOpen();
const char *sysPresetSamplerDelStem();
bool sysPresetSamplerDelFmiSelected();
bool sysPresetSamplerDelWavSelected();
int sysPresetSamplerDelRow(); // 0 = .fmi box, 1 = sample folder box, 2 = DELETE / CANCEL buttons
int sysPresetSamplerDelCol(); // 0 = DELETE, 1 = CANCEL
bool openSysPresetSamplerDelModal(int idx);
void closeSysPresetSamplerDelModal();
void sysPresetSamplerDelMove(int dx, int dy);
void sysPresetSamplerDelToggleCurrentBox();
int sysPresetSamplerDelExecute(); // bit 0 = deleted .fmi, bit 1 = deleted sample folder, 0 = none, <0 = error

// Standalone Preset Edit / Create Session (entered via EDIT or NEW in Global / Song Instrument Presets)
bool isPresetEditSessionActive();
bool isPresetEditSongMode();
const char *presetEditFocusName();
void setPresetEditFocusName(const char *name);
void assignUniquePresetDefaultName(int instIdx, InstType type, bool songMode);
bool fmSynthResolvePresetRecordSampleDir(int instIdx, char *outDir, size_t outCap);
bool beginSysPresetEditSession(int &outSlot);
bool beginSysPresetNewSession(int &outSlot);
void endPresetEditSession();
void presetEditRemoveTempFile();

// Instrument Type Page Preset Selection Modal (`Load song preset...` / `Load global preset...`)
bool isTypePresetModalOpen();
bool isTypePresetGlobal();
void openTypePresetModal(bool globalPresets);
void closeTypePresetModal();
void typePresetModalMove(int dy, int pageDelta = 0);
bool typePresetModalConfirm(int targetSlot); // returns true if preset was loaded into targetSlot

// Shared modal browser pool (2,048 B in DMAMEM)
extern uint8_t sharedBrowserPool[];
void *sharedBrowserPoolBuf();

}  // namespace looper
