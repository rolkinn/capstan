// master_fx.h — Modular Master Effects Bus Architecture (Chorus -> Delay -> Reverb -> Tape -> Comp -> 3-Band EQ)
#pragma once
#include <Arduino.h>
#include "config.h"

namespace looper {

enum MasterFxCol : int {
  MASTER_FX_CHOR  = 0,
  MASTER_FX_DLAY  = 1,
  MASTER_FX_DFB   = 2,
  MASTER_FX_RVRB  = 3,
  MASTER_FX_TAPE  = 4,
  MASTER_FX_COMP  = 5,
  MASTER_FX_COUNT = 6
};

enum MasterEqCol : int {
  MASTER_EQ_LOW   = 0, // Low-shelf gain (-24.0 .. +12.0 dB in 0.5 dB steps: -48..+24)
  MASTER_EQ_LFRQ  = 1, // Low-shelf frequency (20 .. 250 Hz in 1 Hz steps: idx 0..230)
  MASTER_EQ_MID   = 2, // Mid bell gain (-24.0 .. +12.0 dB in 0.5 dB steps: -48..+24)
  MASTER_EQ_MFRQ  = 3, // Mid bell frequency (250 Hz .. 4.00 kHz: idx 0..135)
  MASTER_EQ_HIGH  = 4, // High-shelf gain (-24.0 .. +12.0 dB in 0.5 dB steps: -48..+24)
  MASTER_EQ_HFRQ  = 5, // High-shelf frequency (4.00 kHz .. 20.0 kHz: idx 0..220)
  MASTER_EQ_COUNT = 6
};

static constexpr int8_t  MASTER_EQ_MIN_HALF_DB       = -48; // -24.0 dB in 0.5 dB steps
static constexpr int8_t  MASTER_EQ_MAX_HALF_DB       = 24;  // +12.0 dB in 0.5 dB steps
static constexpr uint8_t MASTER_EQ_LOW_FREQ_MAX_IDX  = 230; // 0..230 -> 20..250 Hz (1 Hz step)
static constexpr uint8_t MASTER_EQ_LOW_FREQ_DEF_IDX  = 80;  // 100 Hz default
static constexpr uint8_t MASTER_EQ_MID_FREQ_MAX_IDX  = 135; // 0..75 -> 250..1000 Hz (10 Hz), 75..135 -> 1.00..4.00 kHz (50 Hz)
static constexpr uint8_t MASTER_EQ_MID_FREQ_DEF_IDX  = 75;  // 1.00 kHz default
static constexpr uint8_t MASTER_EQ_HIGH_FREQ_MAX_IDX = 220; // 0..120 -> 4.00..10.00 kHz (50 Hz), 120..220 -> 10.0..20.0 kHz (100 Hz)
static constexpr uint8_t MASTER_EQ_HIGH_FREQ_DEF_IDX = 80;  // 8.00 kHz default

struct MasterEqParams {
  int8_t  lowHalfDb   = 0;
  uint8_t lowFreqIdx  = MASTER_EQ_LOW_FREQ_DEF_IDX;
  int8_t  midHalfDb   = 0;
  uint8_t midFreqIdx  = MASTER_EQ_MID_FREQ_DEF_IDX;
  int8_t  highHalfDb  = 0;
  uint8_t highFreqIdx = MASTER_EQ_HIGH_FREQ_DEF_IDX;
};

enum AudioTrackFxSlot : uint8_t {
  AUD_FX_DRIVE = 0,
  AUD_FX_CHOR  = 1,
  AUD_FX_DLAY  = 2,
  AUD_FX_DFB   = 3,
  AUD_FX_RVRB  = 4,
  AUD_FX_TAPE  = 5,
  AUD_FX_COMP  = 6,
  AUD_FX_COUNT = 7
};

struct AudioTrackFxParams {
  uint8_t drive = 0;         // 0..100%
  uint8_t chorus = 0;        // 0..100%
  uint8_t delay = 0;         // 0..100%
  uint8_t delayFeedback = 0; // 0..100%
  uint8_t reverb = 0;        // 0..100%
  uint8_t tape = 0;          // 0..100%
  uint8_t comp = 0;          // 0..100%
};

// Modular Stereo Effect Unit Descriptor
struct MasterFxOps {
  MasterFxCol id;
  const char *shortLabel;                      // 4-char UI badge ("CHOR", "DLAY", "D.FB", "RVRB", "TAPE", "COMP")
  void (*setAmount)(uint8_t pct);              // Configure DSP parameters for 0..100% control
  void (*resetState)();                        // Clear delay lines, filters, and envelopes
  bool (*isEnabled)();                         // True when control/effect is active (pct > 0)
  void (*processSample)(float &xL, float &xR); // Process normalized [-1..+1] stereo frame in-place
};

const MasterFxOps &masterFxOpsFor(int slot);
const char *masterFxLabel(int slot);
void setMasterFxSlot(int slot, uint8_t pct);

// Per-effect parameter setters (0..100%) and master bus entry points
enum DelaySubdiv : uint8_t {
  DLY_SUBDIV_FREE  = 0, // Classic ~325 ms free-running analog/tape delay
  DLY_SUBDIV_1_16  = 1, // 1/16 note (0.25 quarter beats)
  DLY_SUBDIV_1_8T  = 2, // 1/8 triplet (1/3 quarter beats)
  DLY_SUBDIV_1_8   = 3, // 1/8 note (0.50 quarter beats)
  DLY_SUBDIV_1_8D  = 4, // Dotted 1/8 note (0.75 quarter beats)
  DLY_SUBDIV_1_4   = 5, // 1/4 note (1.00 quarter beat)
  DLY_SUBDIV_COUNT = 6
};

void setMasterChorus(uint8_t pct);
void setMasterDelay(uint8_t pct);
void setMasterDelayFeedback(uint8_t pct);
void setMasterDubDelayThrow(bool active, uint8_t wetPct, uint8_t fbPct);
void setMasterDubReverbThrow(bool active, uint8_t wetPct);
void serviceMasterDubFxTails();
DelaySubdiv getDelaySubdiv();
void setDelaySubdiv(uint8_t subdiv, float bpmVal, bool snap = false);
DelaySubdiv cycleDelaySubdiv(float bpmVal);
void syncDelayTempoBpm(float bpmVal);
const char *delayFbBoxLabel(bool compact = false);
const char *delaySubdivToastLabel();
uint16_t delayMinGateBlocks();
enum TapeOxideMode : uint8_t {
  TAPE_OXIDE_CHROME = 0, // Balanced Type II Chrome cassette (v2.3 default)
  TAPE_OXIDE_WORN   = 1, // Worn 4-Track cassette (heavier wow/flutter, warmth, dropouts)
  TAPE_OXIDE_STUDIO = 2, // Clean 15-ips Studio Reel (open highs, tight transport, gentle sat)
  TAPE_OXIDE_COUNT  = 3
};

void setMasterReverb(uint8_t pct);
void setMasterTape(uint8_t pct);
TapeOxideMode getTapeOxideMode();
void setTapeOxideMode(uint8_t mode);
TapeOxideMode cycleTapeOxideMode();
const char *tapeBoxLabel(bool compact = false);
const char *tapeOxideToastLabel();
void setMasterComp(uint8_t pct);
const MasterEqParams &masterEqParams();
void setMasterEqParams(const MasterEqParams &eq, bool snap = false);
const char *masterEqLabel(int col);
uint16_t masterEqColFreqHz(int col, uint8_t idx);
void formatMasterEqValue(int col, char *out, size_t outSz);
bool isMasterEqColActive(int col);
void stepMasterEqCol(int col, int dx, int dy);
void cycleMasterEqCol(int col);
void resetMasterEqCol(int col);
void bypassMasterEqGains();
void resetMasterFxState();
void processMasterFx(float &mixL, float &mixR);
void processMasterFxBlock(float *mixL, float *mixR, int numFrames,
                          const float *chorAuxL = nullptr, const float *chorAuxR = nullptr,
                          const float *dlyAuxL = nullptr,  const float *dlyAuxR = nullptr,
                          const float *verbAuxL = nullptr, const float *verbAuxR = nullptr);

// Shared rational C1 soft-knee ceiling & 32-sample (0.73 ms) zero-overshoot lookahead linear limiter
float softKneeClip(float x, float knee, float ceiling);

struct LookaheadMonitorLimiter {
  static constexpr uint32_t LOOKAHEAD = 32;            // 0.725 ms at 44.1 kHz
  static constexpr uint32_t MIN_WIN   = LOOKAHEAD + 1; // 33 samples -> zero overshoot at tap 32
  static constexpr uint32_t DQ_MASK   = 63;            // power-of-2 monotonic deque capacity
  static constexpr uint32_t ONE_Q24   = 1u << 24;
  static constexpr uint32_t FULL_BOX  = LOOKAHEAD * ONE_Q24; // 0x20000000u
  static constexpr float INV_BOX_Q24  = 1.0f / (float)FULL_BOX;

  float thresh = 30500.0f;
  float knee   = 31600.0f;
  float ceil   = 32766.0f;

  float delayL[LOOKAHEAD] = {};
  float delayR[LOOKAHEAD] = {};
  uint32_t boxBuf[LOOKAHEAD] = {
    ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24,
    ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24,
    ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24,
    ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24, ONE_Q24
  };
  uint32_t boxSum = FULL_BOX;
  uint16_t dqIdx[DQ_MASK + 1] = {};
  float dqVal[DQ_MASK + 1] = {};
  uint32_t dqHead = 0;
  uint32_t dqTail = 0;
  uint16_t sampleTick = 0;
  uint32_t pos = 0;
  float relGain = 1.0f;
  float slowGain = 1.0f;

  constexpr LookaheadMonitorLimiter(float t = 30500.0f, float k = 31600.0f, float c = 32766.0f)
      : thresh(t), knee(k), ceil(c) {}

  void reset();
  float stepGain(float pk);
  float run(float inL, float inR, float &outL, float &outR);
};

// Per-Instrument FX Chain (Per-Slot Drive -> Tape -> Comp + Weighted Chorus -> Delay -> Reverb Aux Sends)
// Uses the exact same Chorus, Delay, Delay Feedback, Reverb, Tape, and Comp implementations as Master FX,
// with independent Drive, Tape, and Comp insert state per slot (I01..I08) and weighted pure-wet Aux sends.
constexpr int CHORUS_BUF_LEN = 688; // ~15.6 ms max delay capacity at 44.1 kHz

struct InstAuxCascadeSums {
  float sumC = 0.0f;
  float sumD = 0.0f;
  float sumCD = 0.0f;
  float sumCV = 0.0f;
  float sumDV = 0.0f;
};

struct InstAuxBlockCtx {
  bool inlineChor = false;
  bool inlineDly = false;
  bool inlineVerb = false;
  bool deferChor = false;
  bool deferDly = false;
  bool deferVerb = false;
  float dryTrim[NUM_INSTRUMENTS] = {};
  float chorSend[NUM_INSTRUMENTS] = {};
  float dlySend[NUM_INSTRUMENTS] = {};
  float verbSend[NUM_INSTRUMENTS] = {};
  float chorToDly = 0.0f;
  float chorToVerb = 0.0f;
  float dlyToVerb = 0.0f;
  InstAuxCascadeSums deferSums;
};

void resetInstFxState();
void resetInstBusFxTanks();
void resetInstDriveState(int instIdx);
void resetInstSlotInsertState(int instIdx);
void syncInstSlotInsertParams(int instIdx, uint8_t tapePct, uint8_t compPct);
void processInstSlotInsertBlock(int instIdx, uint8_t tapePct, uint8_t compPct,
                                int32_t *bufL, int32_t *bufR, int numFrames);
float processInstDriveSample(int instIdx, uint8_t drivePct, float x);
float processInstDriveChannelSample(int instIdx, int ch, uint8_t drivePct, float x);
void processInstDriveBlock(int instIdx, uint8_t drivePct, int32_t *bufL, int32_t *bufR, int numFrames);
void setInstFxParams(uint8_t chorusPct, uint8_t delayPct, uint8_t delayFbPct, uint8_t reverbPct,
                     uint8_t tapePct = 0, uint8_t compPct = 0);
bool isInstFxChainEnabled();
bool instNeedsSharedAuxSend();
void prepareInstAuxBlock(InstAuxBlockCtx &ictx, uint8_t sendInstMask,
                         const uint8_t chorPct[NUM_INSTRUMENTS],
                         const uint8_t dlyPct[NUM_INSTRUMENTS],
                         const uint8_t verbPct[NUM_INSTRUMENTS]);
void runInstInlineAuxBlock(const InstAuxBlockCtx &ictx,
                           float *chorBufL, float *chorBufR,
                           float *dlyBufL,  float *dlyBufR,
                           float *verbBufL, float *verbBufR,
                           int numFrames,
                           int32_t *outL, int32_t *outR,
                           int32_t *capOutL, int32_t *capOutR,
                           float &outTailPeak);
void processInstFxSample(float &xL, float &xR,
                         float *outPureAuxWetL = nullptr,
                         float *outPureAuxWetR = nullptr,
                         float *outAuxDryTrim = nullptr);
void processInstFxBlock(float *xL, float *xR, int numFrames,
                        float *outPureAuxWetL = nullptr,
                        float *outPureAuxWetR = nullptr,
                        float *outAuxDryTrim = nullptr);

// Per-Audio-Track FX Chain (Drive -> Chorus -> Delay -> Reverb -> Tape -> Comp):
// - Independent per-track Drive, Tape, and Comp inserts (Stereo on A1..A4, Mono on A5..A8)
// - Pure-wet Aux Send/Return routing into Chorus -> Delay -> Reverb
struct AudioTrackFxBlockCtx {
  uint8_t insertMask;
  uint8_t auxSendMask;
  bool runChorAux;
  bool runDlyAux;
  bool runVerbAux;
  bool hasInstAux;
  float dryTrim[NUM_AUDIO_TRACKS];
  float chorSend[NUM_AUDIO_TRACKS];
  float dlySend[NUM_AUDIO_TRACKS];
  float verbSend[NUM_AUDIO_TRACKS];
  float chorToDly;
  float chorToVerb;
  float dlyToVerb;
};

struct AudioInputFxBlockCtx {
  bool inlineChor;
  bool inlineDly;
  bool inlineVerb;
  bool hasAuxSend;
  bool usbTailActive;
  float dryTrim;
  float chorSend;
  float dlySend;
  float verbSend;
};

void resetAudioInputFxState();
void syncAudioInputFxParams(const AudioTrackFxParams &fx);
void setAudioInputOutGain(uint8_t volStep, float targetGain, bool snap = false);
void updateAudioInputFxTargets(bool inputBusEnabled, bool smpRecActive = false);
bool isAudioInputAuxMonitorOnly();
void processAudioInputFxBlock(AudioInputFxBlockCtx &inCtx,
                              bool inputBusEnabled,
                              bool lineActive, int16_t *lineBufL, int16_t *lineBufR,
                              bool usbStreamActive, bool usbWanted, uint32_t *usbFrames,
                              bool preferLineInline, bool preferUsbInline);

void resetAudioTrackFxState(int trackIdx);
void resetAllAudioTrackFxState();
void syncAudioTrackFxParams(int trackIdx, const AudioTrackFxParams &fx);
bool anyAudioTrackDelayOrReverbActive();
void syncAudioTrackAuxTargets(uint8_t audibleTrackMask);
void prepareAudioTrackFxBlock(AudioTrackFxBlockCtx &ctx, uint8_t processTrackMask, uint8_t audibleTrackMask,
                              uint8_t instDeferMask, const InstAuxCascadeSums *instDeferSums = nullptr,
                              AudioInputFxBlockCtx *inCtx = nullptr);
void processAudioTrackInsertBlock(int trackIdx, bool stereo, float *sl, float *sr, int numFrames);
void processAudioTrackAuxSample(const AudioTrackFxBlockCtx &ctx,
                                float chorInL, float chorInR,
                                float dlyInL, float dlyInR,
                                float verbInL, float verbInR,
                                float &wetOutL, float &wetOutR);

} // namespace looper
