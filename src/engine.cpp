// engine.cpp — 8-Track Audio Tape Engine (4 Stereo + 4 Mono) + Transport & Metronome Clock
#include "engine.h"
#include "dsp_math.h"
#include "instruments.h"
#include "app.h"
#include "midi_in.h"
#include "tuner.h"
#include <math.h>

namespace looper {

// 4 stereo tracks (4 x RING_FRAMES words) + 4 mono tracks (4 x RING_FRAMES/2 words) = 252 KB in RAM2 (DMAMEM)
constexpr uint32_t TOTAL_RING_WORDS =
    (NUM_STEREO_AUDIO_TRACKS * RING_FRAMES) + (NUM_MONO_AUDIO_TRACKS * (RING_FRAMES / 2));
DMAMEM static uint32_t rings[TOTAL_RING_WORDS];
DMAMEM static uint8_t wavePeakPool[NUM_AUDIO_TRACKS][WAVE_PEAK_BYTES];
uint32_t inputRing[INPUT_FRAMES];

Track tracks[NUM_AUDIO_TRACKS];
Transport transport;
Recording recording;

volatile MonitorMode lineMonitorMode = MonitorMode::On;
volatile MonitorMode usbMonitorMode = MonitorMode::On;
volatile bool recLineInEnabled = true;
volatile bool recUsbInEnabled = true;
volatile bool recInstrEnabled = true;
volatile AudioInputSource audioInputSource = AudioInputSource::All;
volatile bool metronomeOn = false;
volatile bool masterExportActive = false;
volatile bool samplerRecActive = false;
volatile float instVarispeedPitchRatio = 1.0f;
volatile float inputMeterL = 0.0f, inputMeterR = 0.0f;
volatile float outputMeterL = 0.0f, outputMeterR = 0.0f;

int (*usbAudioRead)(uint32_t *frames) = nullptr;
int16_t *(*usbAudioWrite)() = nullptr;
void (*usbAudioWritten)() = nullptr;

FLASHMEM void engineInitRings() {
  memset(wavePeakPool, 0, sizeof(wavePeakPool));
  uint32_t *ptr = rings;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    tracks[t].ring = ptr;
    ptr += isAudioTrackMono(t) ? (RING_FRAMES / 2) : RING_FRAMES;
    tracks[t].wavePeaks = wavePeakPool[t];
  }
}

FLASHMEM uint32_t spbForBpm(float bpm) {
  float b = constrain(bpm, MIN_BPM, MAX_BPM);
  return (uint32_t)(AUDIO_SAMPLE_RATE_EXACT * 60.0f / b + 0.5f);
}

FLASHMEM double framesToBeats(uint32_t frames, float bpm) {
  double sec = (double)frames / (double)SAMPLE_RATE_HZ;
  return sec * (bpm / 60.0);
}

FLASHMEM uint32_t beatsToFrames(double beats, float bpm) {
  if (beats <= 0.0) return 0;
  double sec = beats * (60.0 / max(1.0f, bpm));
  uint64_t f = (uint64_t)(sec * SAMPLE_RATE_HZ + 0.5);
  return (uint32_t)min(f, (uint64_t)MAX_REC_FRAMES);
}

uint32_t framesToMidiTicks(uint32_t frames, float bpm) {
  uint32_t bpmTenths = (uint32_t)constrain((int)(bpm * 10.0f + 0.5f), (int)(MIN_BPM * 10.0f), (int)(MAX_BPM * 10.0f));
  // ticks = round(frames * (bpmTenths / 10) * 480 / (44100 * 60)) = round(frames * bpmTenths * 4 / 220500)
  uint64_t num = (uint64_t)frames * (uint64_t)bpmTenths * 4ULL + 110250ULL;
  return (uint32_t)(num / 220500ULL);
}

FLASHMEM uint32_t midiTicksToFrames(uint32_t ticks, float bpm) {
  uint32_t bpmTenths = (uint32_t)constrain((int)(bpm * 10.0f + 0.5f), (int)(MIN_BPM * 10.0f), (int)(MAX_BPM * 10.0f));
  uint64_t den = (uint64_t)bpmTenths * 4ULL;
  uint64_t f = ((uint64_t)ticks * 220500ULL + (den >> 1)) / den;
  return (uint32_t)min(f, (uint64_t)MAX_REC_FRAMES);
}

static inline float dbToLinearGain(float db) {
  return expf(db * 0.115129255f); // 10^(db / 20)
}

// ---- Track Volume and Panning (Balance)
FLASHMEM static float trackVolumeGain(int volStep) {
  if (volStep <= 0) return 0.0f;
  if (volStep == VOLUME_UNITY) return 1.0f;
  float db = (volStep - VOLUME_UNITY) * VOLUME_STEP_DB;
  return dbToLinearGain(db);
}

FLASHMEM void setTrackMix(int t, int volume, int balance) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  Track &tr = tracks[t];
  volume = constrain(volume, 0, VOLUME_MAX);
  balance = constrain(balance, -PAN_MAX, PAN_MAX);
  float g = trackVolumeGain(volume);
  float ll = g, lr = 0.0f, rl = 0.0f, rr = g;
  constexpr float PAN_HALF_PI = 1.57079632679f;
  constexpr float PAN_SQRT2   = 1.41421356237f;
  if (balance != 0) {
    if (isAudioTrackMono(t)) {
      // Unity-centered constant-power sin/cos pan (L=R=g at 0, +3.01 dB hard L/R)
      float theta = ((float)(balance + PAN_MAX) * (0.5f / (float)PAN_MAX)) * PAN_HALF_PI;
      ll = g * PAN_SQRT2 * cosf(theta);
      rr = g * PAN_SQRT2 * sinf(theta);
    } else if (balance > 0) {
      // Non-folding cosine stereo balance (eliminates +6 dB L+R fold-in clipping)
      ll = g * cosf(((float)balance / (float)PAN_MAX) * PAN_HALF_PI);
    } else {
      rr = g * cosf(((float)(-balance) / (float)PAN_MAX) * PAN_HALF_PI);
    }
  }
  noInterrupts();
  tr.volume = (int8_t)volume;
  tr.balance = (int8_t)balance;
  tr.mixLL = ll;
  tr.mixLR = lr;
  tr.mixRL = rl;
  tr.mixRR = rr;
  interrupts();
}

FLASHMEM uint8_t getAudioTrackFx(int t, AudioTrackFxSlot slot) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return 0;
  const AudioTrackFxParams &fx = tracks[t].fx;
  switch (slot) {
    case AUD_FX_DRIVE: return fx.drive;
    case AUD_FX_CHOR:  return fx.chorus;
    case AUD_FX_DLAY:  return fx.delay;
    case AUD_FX_DFB:   return fx.delayFeedback;
    case AUD_FX_RVRB:  return fx.reverb;
    case AUD_FX_TAPE:  return fx.tape;
    case AUD_FX_COMP:  return fx.comp;
    default:           return 0;
  }
}

FLASHMEM void setAudioTrackFx(int t, AudioTrackFxSlot slot, int pct) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) return;
  uint8_t clamped = (uint8_t)constrain(pct, 0, 100);
  AudioTrackFxParams &fx = tracks[t].fx;
  switch (slot) {
    case AUD_FX_DRIVE: if (fx.drive == clamped) return; fx.drive = clamped; break;
    case AUD_FX_CHOR:  if (fx.chorus == clamped) return; fx.chorus = clamped; break;
    case AUD_FX_DLAY:  if (fx.delay == clamped) return; fx.delay = clamped; break;
    case AUD_FX_DFB:   if (fx.delayFeedback == clamped) return; fx.delayFeedback = clamped; break;
    case AUD_FX_RVRB:  if (fx.reverb == clamped) return; fx.reverb = clamped; break;
    case AUD_FX_TAPE:  if (fx.tape == clamped) return; fx.tape = clamped; break;
    case AUD_FX_COMP:  if (fx.comp == clamped) return; fx.comp = clamped; break;
    default:           return;
  }
  syncAudioTrackFxParams(t, fx);
}

static AudioTrackFxParams audioInputFx;
static uint8_t audioInputVol = VOLUME_UNITY;

FLASHMEM uint8_t getAudioInputFx(AudioTrackFxSlot slot) {
  switch (slot) {
    case AUD_FX_DRIVE: return audioInputFx.drive;
    case AUD_FX_CHOR:  return audioInputFx.chorus;
    case AUD_FX_DLAY:  return audioInputFx.delay;
    case AUD_FX_DFB:   return audioInputFx.delayFeedback;
    case AUD_FX_RVRB:  return audioInputFx.reverb;
    case AUD_FX_TAPE:  return audioInputFx.tape;
    case AUD_FX_COMP:  return audioInputFx.comp;
    default:           return 0;
  }
}

FLASHMEM void setAudioInputFx(AudioTrackFxSlot slot, int pct) {
  uint8_t clamped = (uint8_t)constrain(pct, 0, 100);
  switch (slot) {
    case AUD_FX_DRIVE: if (audioInputFx.drive == clamped) return; audioInputFx.drive = clamped; break;
    case AUD_FX_CHOR:  if (audioInputFx.chorus == clamped) return; audioInputFx.chorus = clamped; break;
    case AUD_FX_DLAY:  if (audioInputFx.delay == clamped) return; audioInputFx.delay = clamped; break;
    case AUD_FX_DFB:   if (audioInputFx.delayFeedback == clamped) return; audioInputFx.delayFeedback = clamped; break;
    case AUD_FX_RVRB:  if (audioInputFx.reverb == clamped) return; audioInputFx.reverb = clamped; break;
    case AUD_FX_TAPE:  if (audioInputFx.tape == clamped) return; audioInputFx.tape = clamped; break;
    case AUD_FX_COMP:  if (audioInputFx.comp == clamped) return; audioInputFx.comp = clamped; break;
    default:           return;
  }
  syncAudioInputFxParams(audioInputFx);
}

FLASHMEM uint8_t getAudioInputVolume() {
  return audioInputVol;
}

FLASHMEM void setAudioInputVolume(int vol) {
  uint8_t clamped = (uint8_t)constrain(vol, 0, VOLUME_MAX);
  if (audioInputVol == clamped) return;
  audioInputVol = clamped;
  setAudioInputOutGain(clamped, trackVolumeGain(clamped), false);
}

FLASHMEM const AudioTrackFxParams &audioInputFxParams() {
  return audioInputFx;
}

FLASHMEM void setAllAudioInputFx(const AudioTrackFxParams &fx, int volume) {
  audioInputFx.drive         = (uint8_t)constrain((int)fx.drive, 0, 100);
  audioInputFx.chorus        = (uint8_t)constrain((int)fx.chorus, 0, 100);
  audioInputFx.delay         = (uint8_t)constrain((int)fx.delay, 0, 100);
  audioInputFx.delayFeedback = (uint8_t)constrain((int)fx.delayFeedback, 0, 100);
  audioInputFx.reverb        = (uint8_t)constrain((int)fx.reverb, 0, 100);
  audioInputFx.tape          = (uint8_t)constrain((int)fx.tape, 0, 100);
  audioInputFx.comp          = (uint8_t)constrain((int)fx.comp, 0, 100);
  audioInputVol              = (uint8_t)constrain(volume, 0, VOLUME_MAX);
  syncAudioInputFxParams(audioInputFx);
  setAudioInputOutGain(audioInputVol, trackVolumeGain(audioInputVol), true);
}

FLASHMEM void takeTrackPeaks(int t, float &left, float &right) {
  if (t < 0 || t >= NUM_AUDIO_TRACKS) { left = right = 0.0f; return; }
  Track &tr = tracks[t];
  noInterrupts();
  left = tr.peakL;
  right = tr.peakR;
  tr.peakL = 0.0f;
  tr.peakR = 0.0f;
  interrupts();
}

FLASHMEM void takeInputPeaks(float &left, float &right) {
  noInterrupts();
  left = inputMeterL;
  right = inputMeterR;
  inputMeterL = 0.0f;
  inputMeterR = 0.0f;
  interrupts();
}

FLASHMEM void takeOutputPeaks(float &left, float &right) {
  noInterrupts();
  left = outputMeterL;
  right = outputMeterR;
  outputMeterL = 0.0f;
  outputMeterR = 0.0f;
  interrupts();
}

// ---- Master Volume, Analog-First Headphone PGA (Option A) & Metronome Volume
// SGTL5000 volumeInteger step n in 0..128:
//   n = 0   -> CHIP_ANA_HP_CTRL = 0x7F7F + hardware MUTE_HP
//   n >= 1  -> reg = 128 - n, analog dB = (n - 104) * 0.5 dB
//              (n = 1 -> -51.5 dB [0x7F], n = 65 -> -19.5 dB [0x3F], n = 104 -> 0.0 dB [0x18], n = 116 -> +6.0 dB [0x0C])
static constexpr int SGTL_HP_UNITY_VOL_INT = 104; // 0.0 dB analog unity (reg 0x18)
static constexpr int SGTL_HP_MAX_VOL_INT   = 116; // +6.0 dB clean analog PGA ceiling (reg 0x0C)
static int masterStep = MASTER_VOLUME_DEFAULT;
static bool hpConnectedState = false;
static int targetHpStep = 0;
static volatile float outputGain = 0.0f;
static volatile float outputMeterScale = 1.0f;
static volatile float lineInDigitalTrim = 1.0f;
static volatile float metroGain = 1.0f;

FLASHMEM static void recomputeHybridMasterGain() {
  int hpVolInt = 0;
  float g = 0.0f;
  float mScale = 1.0f;

  if (hpConnectedState) {
    if (masterStep > 0) {
      // Option A Headphone Curve:
      //   VOL 1..80  = -51.5..0.0 dB pure SGTL5000 analog PGA (+ fine <= 0 dB sub-step digital trim)
      //   VOL 81..88 = +0.7..+5.6 dB pure SGTL5000 analog PGA (+ fine <= 0 dB sub-step digital trim)
      //   VOL 89..100 = +6.0 dB clean analog PGA ceiling + up to +8.0 dB limiter-guarded digital makeup (+14.0 dB total)
      const float totalDb = masterHeadphoneStepDb(masterStep);
      const int halfDbFromUnity = (int)ceilf(totalDb * 2.0f - 1e-5f);
      hpVolInt = constrain(SGTL_HP_UNITY_VOL_INT + halfDbFromUnity, 1, SGTL_HP_MAX_VOL_INT);
      const float anaDb = 0.5f * (float)(hpVolInt - SGTL_HP_UNITY_VOL_INT);
      const float remDb = totalDb - anaDb;
      g = (fabsf(remDb) <= 0.0005f) ? 1.0f : dbToLinearGain(remDb);
      mScale = (anaDb == 0.0f) ? 1.0f : dbToLinearGain(anaDb);
    } else {
      mScale = 0.0f;
    }
  } else {
    // Speaker unplugged mode: keep headphone amp muted (hpVolInt = 0) and apply digital speaker taper
    if (masterStep > 0) {
      if (masterStep <= MASTER_VOLUME_UNITY) {
        g = (masterStep == MASTER_VOLUME_UNITY)
                ? 1.0f
                : dbToLinearGain(masterStepDb(masterStep));
      } else {
        g = (masterStep >= MASTER_VOLUME_MAX)
                ? MASTER_TOP_GAIN
                : dbToLinearGain(masterStepDb(masterStep));
      }
    }
  }

  uint32_t irq = saveIrq();
  targetHpStep = hpVolInt;
  outputGain = g;
  outputMeterScale = mScale;
  restoreIrq(irq);
}

FLASHMEM void setMasterVolume(int step) {
  masterStep = constrain(step, 0, MASTER_VOLUME_MAX);
  recomputeHybridMasterGain();
}

FLASHMEM void setHeadphonesConnectedState(bool connected) {
  if (hpConnectedState == connected) return;
  hpConnectedState = connected;
  recomputeHybridMasterGain();
}

FLASHMEM int targetHeadphoneVolumeStep() {
  return targetHpStep;
}

FLASHMEM void setLineInDigitalTrim(float gain) {
  lineInDigitalTrim = gain;
}

FLASHMEM void setMetronomeVolume(int step) {
  step = constrain(step, 0, VOLUME_MAX);
  float g = trackVolumeGain(step);
  noInterrupts();
  metroGain = g;
  interrupts();
}

// ---- Metronome Woodblock Synthesis
static constexpr float CLICK_BAR_HZ = 1600.0f, CLICK_BEAT_HZ = 1150.0f;
static constexpr float REF_FALL_DB = 6.0f;
static constexpr float REF_FALL = __builtin_powf(10.0f, -REF_FALL_DB / 20.0f * AUDIO_BLOCK_SAMPLES / AUDIO_SAMPLE_RATE_EXACT);
static constexpr float CLICK_OVER_DB = 2.0f, CLICK_FLOOR_DB = -14.0f;
static constexpr float CLICK_OVER = __builtin_powf(10.0f, CLICK_OVER_DB / 20.0f);
static constexpr float CLICK_FLOOR = __builtin_powf(10.0f, CLICK_FLOOR_DB / 20.0f);
static float refPeak = 0.0f;

static float clickLevel() {
  float m = max(CLICK_FLOOR * 32767.0f, refPeak * CLICK_OVER);
  return min(m, 32767.0f) / 1.4f;
}

static constexpr float CLICK_DECAY = __builtin_expf(-1.0f / (0.012f * AUDIO_SAMPLE_RATE_EXACT));
static constexpr float CLICK_DECAY_HI = __builtin_expf(-1.0f / (0.004f * AUDIO_SAMPLE_RATE_EXACT));
static constexpr float CLICK_PITCH_UP_3ST = __builtin_powf(2.0f, 3.0f / 12.0f);
static constexpr float CLICK_PITCH_UP_5ST = __builtin_powf(2.0f, 5.0f / 12.0f);
static float clickAmp = 0.0f, clickAmpHi = 0.0f;
static uint32_t clickPhase32 = 0, clickPhaseHi32 = 0, clickStep32 = 0, clickStepHi32 = 0;

FLASHMEM __attribute__((noinline)) PunchLoopCue evaluatePunchLoopCue(bool armed) {
  PunchLoopCue cue = {false, false, 0, 0};
  if (transport.mode != TransportMode::Running) return cue;

  const bool punchOn = transport.punchEnabled;
  const bool loopOn  = transport.loopEnabled;
  if (!punchOn && !loopOn) return cue;

  const uint32_t inF  = transport.punchInFrame;
  const uint32_t outF = transport.punchOutFrame;
  if (outF <= inF) return cue;

  const uint32_t tf       = transport.tapeFrame;
  const bool rev          = (transport.speedQuarter < 0);
  const uint32_t beatF    = max(1u, (uint32_t)transport.spb);
  const uint32_t tol      = beatF >> 4; // ~1/16 beat tolerance for integer spb rounding across BPMs
  const uint32_t minExtra = beatF >> 2; // 1/4 beat margin so exact 1B/2B loops keep reference pitch
  const uint32_t oneBar   = 4u * beatF;
  const uint32_t twoBars  = 8u * beatF;

  // 1. Inside [punchInFrame, punchOutFrame): progress toward punch-out / loop turnaround
  if (tf >= inF && tf < outF) {
    const uint32_t winLen  = outF - inF;
    const uint32_t elapsed = !rev ? (tf - inF) : ((outF - 1u) - tf);
    const uint32_t rem     = !rev ? (outF - tf) : ((tf - inF) + 1u);

    cue.active    = true;
    cue.isPreRoll = false;
    cue.permille  = (uint16_t)min((uint64_t)1000u, ((uint64_t)elapsed * 1000ULL) / (uint64_t)winLen);

    if (rem > tol) {
      if (winLen > twoBars + minExtra) {
        if (rem <= oneBar + tol)       cue.tier = 2;
        else if (rem <= twoBars + tol) cue.tier = 1;
      } else if (winLen > oneBar + minExtra) {
        if (rem <= oneBar + tol)       cue.tier = 2;
      } else if (winLen > beatF + minExtra) {
        if (rem <= beatF + tol)        cue.tier = 2;
      }
    }
    return cue;
  }

  // 2. Armed pre-roll approaching punch-in boundary (forward: tf < inF; reverse: tf >= outF)
  if (punchOn && armed) {
    if (!rev && tf < inF) {
      const uint32_t rem = inF - tf;
      if (rem <= tol) {
        cue.active    = true;
        cue.isPreRoll = false;
        cue.tier      = 0;
        cue.permille  = 0;
        return cue;
      }
      if (rem <= twoBars + tol) {
        const uint32_t span       = max(1u, min(inF, twoBars));
        const uint32_t clampedRem = min(rem, span);
        cue.active    = true;
        cue.isPreRoll = true;
        cue.tier      = (rem <= oneBar + tol) ? 2 : 1;
        cue.permille  = (uint16_t)(((uint64_t)(span - clampedRem) * 1000ULL) / (uint64_t)span);
        return cue;
      }
    } else if (rev && tf >= outF) {
      const uint32_t rem = (tf - outF) + 1u;
      if (rem <= tol) {
        cue.active    = true;
        cue.isPreRoll = false;
        cue.tier      = 0;
        cue.permille  = 0;
        return cue;
      }
      if (rem <= twoBars + tol) {
        const uint32_t maxPre     = (MAX_REC_FRAMES > outF) ? (MAX_REC_FRAMES - outF) : 1u;
        const uint32_t span       = max(1u, min(maxPre, twoBars));
        const uint32_t clampedRem = min(rem, span);
        cue.active    = true;
        cue.isPreRoll = true;
        cue.tier      = (rem <= oneBar + tol) ? 2 : 1;
        cue.permille  = (uint16_t)(((uint64_t)(span - clampedRem) * 1000ULL) / (uint64_t)span);
        return cue;
      }
    }
  }

  return cue;
}

FLASHMEM static void startClick(bool bar) {
  const PunchLoopCue cue = evaluatePunchLoopCue(anyTrackArmed());
  const float pitchMul = (cue.tier == 2) ? CLICK_PITCH_UP_5ST
                       : (cue.tier == 1) ? CLICK_PITCH_UP_3ST
                                         : 1.0f;
  const float hz = (bar ? CLICK_BAR_HZ : CLICK_BEAT_HZ) * pitchMul;
  constexpr float phaseScale = 4294967296.0f / AUDIO_SAMPLE_RATE_EXACT;
  clickStep32 = (uint32_t)(hz * phaseScale + 0.5f);
  clickStepHi32 = (uint32_t)(hz * 2.76f * phaseScale + 0.5f);
  clickPhase32 = 0;
  clickPhaseHi32 = 0;
  clickAmp = clickLevel() * (bar ? 1.0f : 0.75f);
  clickAmpHi = clickAmp * 0.5f;
}

static float clickSample() {
  if (clickAmp < 1.0f) return 0.0f;
  float s = clickAmp * instSinLutPhase32(clickPhase32)
          + clickAmpHi * instSinLutPhase32(clickPhaseHi32);
  clickPhase32 += clickStep32;
  clickPhaseHi32 += clickStepHi32;
  clickAmp *= CLICK_DECAY;
  clickAmpHi *= CLICK_DECAY_HI;
  return s;
}

// ---- CPU Load Measurement
static volatile uint32_t loadCycles = 0, loadMost = 0, loadBlocks = 0;
#if CAPSTAN_DEBUG
FLASHMEM void takeEngineLoad(float &avg, float &most) {
#if defined(ARM_DWT_CYCCNT)
  noInterrupts();
  uint32_t c = loadCycles, m = loadMost, n = loadBlocks;
  loadCycles = loadMost = loadBlocks = 0;
  interrupts();
  const float blockCycles = (float)F_CPU_ACTUAL * AUDIO_BLOCK_SAMPLES / AUDIO_SAMPLE_RATE_EXACT;
  avg = n ? c / (float)n / blockCycles : 0.0f;
  most = m / blockCycles;
#else
  avg = most = 0.0f;
#endif
}
#endif

// ---- MIDI Out Queues (Dedicated TRS Byte Queue + Lock-Free USB Packet Queue)
static HardwareSerial *midiPort = nullptr;
#if !defined(MIDI_INTERFACE)
static IntervalTimer midiTimer;
#endif

static constexpr uint32_t TICK_QUEUE = 64;
static volatile uint32_t trsTickDue[TICK_QUEUE];
static volatile uint32_t trsTickHead = 0, trsTickTail = 0;
static volatile uint32_t usbTickDue[TICK_QUEUE];
static volatile uint32_t usbTickHead = 0, usbTickTail = 0;

static constexpr uint32_t TRS_PKT_QUEUE = 128;
static volatile MidiPacket trsPktQueue[TRS_PKT_QUEUE];
static volatile uint32_t trsPktHead = 0, trsPktTail = 0;
static uint8_t trsActiveBytes[3] = {};
static uint8_t trsActivePos = 0, trsActiveLen = 0;

static constexpr uint32_t USB_PKT_QUEUE = 128;
static volatile MidiPacket usbPktQueue[USB_PKT_QUEUE];
static volatile uint32_t usbPktHead = 0, usbPktTail = 0;
static volatile bool usbOut = false;

// Dedicated low-priority outgoing rings for Piano Roll MIDI MSG packages (strictly yield to track notes/Thru)
struct LowMidiPkt {
  uint8_t status;
  uint8_t d1;
  uint8_t d2;
  uint8_t len;
};
static_assert(sizeof(LowMidiPkt) == 4, "LowMidiPkt must be 4 bytes");
static constexpr uint32_t LOW_PKT_QUEUE = 32;
static volatile LowMidiPkt trsLowPktQueue[LOW_PKT_QUEUE];
static volatile uint32_t trsLowPktHead = 0, trsLowPktTail = 0;
static volatile LowMidiPkt usbLowPktQueue[LOW_PKT_QUEUE];
static volatile uint32_t usbLowPktHead = 0, usbLowPktTail = 0;

FLASHMEM __attribute__((noinline)) static void serviceTrsLowPrioSlow(uint32_t now) {
  while (trsLowPktTail != trsLowPktHead && trsPktTail == trsPktHead) {
    if (trsTickTail != trsTickHead && (int32_t)(now - trsTickDue[trsTickTail % TICK_QUEUE]) >= 0) {
      break;
    }
    if (midiPort->availableForWrite() <= 0) return;
    LowMidiPkt pkt{};
    uint32_t irq = saveIrq();
    bool got = false;
    if (trsLowPktTail != trsLowPktHead && trsPktTail == trsPktHead) {
      uint32_t idx = trsLowPktTail % LOW_PKT_QUEUE;
      pkt.status = trsLowPktQueue[idx].status;
      pkt.d1     = trsLowPktQueue[idx].d1;
      pkt.d2     = trsLowPktQueue[idx].d2;
      pkt.len    = trsLowPktQueue[idx].len;
      trsLowPktTail++;
      got = true;
    }
    restoreIrq(irq);
    if (!got) break;
    uint8_t n = (pkt.len > 3u) ? 3u : pkt.len;
    if (n == 0u) continue;
    trsActiveBytes[0] = pkt.status;
    if (n >= 2u) trsActiveBytes[1] = pkt.d1;
    if (n >= 3u) trsActiveBytes[2] = pkt.d2;
    trsActivePos = 0;
    trsActiveLen = n;
    while (trsActivePos < trsActiveLen) {
      if (midiPort->availableForWrite() <= 0) return;
      midiPort->write(trsActiveBytes[trsActivePos++]);
    }
  }
}

static inline bool isMidiPacketDue(uint32_t dueUs, uint32_t nowUs) {
  return dueUs == 0u || (int32_t)(nowUs - dueUs) >= 0;
}

static bool popDueMidiPacket(volatile MidiPacket *ring, uint32_t cap,
                             volatile uint32_t &head, volatile uint32_t &tail,
                             uint32_t nowUs, bool forceAll, MidiPacket &out) {
  uint32_t count = head - tail;
  if (count == 0u) return false;
  uint32_t scanMax = (count < 16u) ? count : 16u;
  uint16_t blockedChMask = 0u;
  bool blockedSys = false;
  for (uint32_t off = 0u; off < scanMax; off++) {
    uint32_t idx = (tail + off) % cap;
    uint8_t st = ring[idx].status;
    uint32_t due = ring[idx].dueUs;
    bool isChan = (st >= 0x80u && st < 0xF0u);
    uint16_t chBit = isChan ? (uint16_t)(1u << (st & 0x0Fu)) : 0u;
    bool dueNow = forceAll || isMidiPacketDue(due, nowUs);
    bool blocked = isChan ? ((blockedChMask & chBit) != 0u) : blockedSys;
    if (dueNow && !blocked) {
      out.dueUs  = due;
      out.status = st;
      out.d1     = ring[idx].d1;
      out.d2     = ring[idx].d2;
      out.len    = ring[idx].len;
      for (uint32_t k = off; k > 0u; k--) {
        uint32_t dst = (tail + k) % cap;
        uint32_t src = (tail + k - 1u) % cap;
        ring[dst].dueUs  = ring[src].dueUs;
        ring[dst].status = ring[src].status;
        ring[dst].d1     = ring[src].d1;
        ring[dst].d2     = ring[src].d2;
        ring[dst].len    = ring[src].len;
      }
      tail = tail + 1u;
      return true;
    }
    if (isChan) blockedChMask |= chBit;
    else        blockedSys = true;
  }
  return false;
}

void (*midiInPollHook)() = nullptr;

uint8_t midiActiveClockOutPorts() {
  uint8_t mask = 0;
  switch (songSettings().midiClockOut) {
    case MidiClockOut::Off:  mask = MIDI_PORT_NONE; break;
    case MidiClockOut::Usb:  mask = MIDI_PORT_USB;  break;
    case MidiClockOut::Trs:  mask = MIDI_PORT_TRS;  break;
    case MidiClockOut::Both: mask = MIDI_PORT_BOTH; break;
  }
  ClockSource cs = songSettings().clockSource;
  if (cs == ClockSource::ExternalUsb) {
    mask &= ~MIDI_PORT_USB;
  } else if (cs == ClockSource::ExternalTrs) {
    mask &= ~MIDI_PORT_TRS;
  } else if (cs == ClockSource::ExternalAuto) {
    if (midiClockFollowing()) {
      if (midiFollowSource() == MIDI_USB) mask &= ~MIDI_PORT_USB;
      else                                mask &= ~MIDI_PORT_TRS;
    } else {
      mask = MIDI_PORT_NONE;
    }
  }
  return mask;
}

void midiServiceTrsInOut() {
  if (midiInPollHook) midiInPollHook();
  if (!midiPort) return;
  uint32_t now = micros();
  // Real-time 0xF8 ticks take precedence and may interleave cleanly between non-realtime bytes
  while (trsTickTail != trsTickHead && (int32_t)(now - trsTickDue[trsTickTail % TICK_QUEUE]) >= 0) {
    if (midiPort->availableForWrite() <= 0) return;
    midiPort->write(0xF8);
    trsTickTail++;
  }
  while (trsActivePos < trsActiveLen) {
    if (midiPort->availableForWrite() <= 0) return;
    midiPort->write(trsActiveBytes[trsActivePos++]);
  }
  while (trsPktTail != trsPktHead) {
    if (midiPort->availableForWrite() <= 0) return;
    MidiPacket pkt{};
    uint32_t irq = saveIrq();
    bool got = popDueMidiPacket(trsPktQueue, TRS_PKT_QUEUE, trsPktHead, trsPktTail, now, false, pkt);
    restoreIrq(irq);
    if (!got) break;
    uint8_t n = (pkt.len > 3u) ? 3u : pkt.len;
    if (n == 0u) continue;
    trsActiveBytes[0] = pkt.status;
    if (n >= 2u) trsActiveBytes[1] = pkt.d1;
    if (n >= 3u) trsActiveBytes[2] = pkt.d2;
    trsActivePos = 0;
    trsActiveLen = n;
    while (trsActivePos < trsActiveLen) {
      if (midiPort->availableForWrite() <= 0) return;
      midiPort->write(trsActiveBytes[trsActivePos++]);
    }
  }
  if (__builtin_expect(trsLowPktTail != trsLowPktHead && trsPktTail == trsPktHead && trsActivePos >= trsActiveLen, 0)) {
    serviceTrsLowPrioSlow(now);
  }
}

FLASHMEM void midiBegin(HardwareSerial *port) {
  if (!MIDI_OUT_ENABLED || port == &Serial1) return;
  midiPort = port;
#if !defined(MIDI_INTERFACE)
  midiTimer.begin(midiServiceTrsInOut, 250);
#endif
}

FLASHMEM void midiEnd() {
#if !defined(MIDI_INTERFACE)
  midiTimer.end();
#endif
  midiPort = nullptr;
  midiInPollHook = nullptr;
}

void midiSendNow(uint8_t status, uint8_t portMask) {
  if (masterExportActive) return;
  if (status >= 0xF8) {
    portMask &= midiActiveClockOutPorts();
    if (__builtin_expect(status >= 0xFA && status <= 0xFC, 0)) {
      portMask = midiInFilterOutgoingTransport(status, portMask);
    }
  }
  if (!portMask) return;
  uint32_t irq = saveIrq();
  if ((portMask & MIDI_PORT_TRS) && midiPort && (trsPktHead - trsPktTail < TRS_PKT_QUEUE)) {
    uint32_t idx = trsPktHead % TRS_PKT_QUEUE;
    trsPktQueue[idx].dueUs  = 0u;
    trsPktQueue[idx].status = status;
    trsPktQueue[idx].d1     = 0;
    trsPktQueue[idx].d2     = 0;
    trsPktQueue[idx].len    = 1;
    trsPktHead++;
  }
  if ((portMask & MIDI_PORT_USB) && usbOut && (usbPktHead - usbPktTail < USB_PKT_QUEUE)) {
    uint32_t idx = usbPktHead % USB_PKT_QUEUE;
    usbPktQueue[idx].dueUs  = 0u;
    usbPktQueue[idx].status = status;
    usbPktQueue[idx].d1 = 0;
    usbPktQueue[idx].d2 = 0;
    usbPktQueue[idx].len = 1;
    usbPktHead++;
  }
  restoreIrq(irq);
}

void midiSendClockNow(uint8_t status) {
  midiSendNow(status, midiActiveClockOutPorts());
}

void midiSendMsg(uint8_t status, uint8_t d1, uint8_t d2, int len, uint8_t portMask, uint32_t dueUs) {
  if (masterExportActive || !portMask || len <= 0) return;
  uint8_t n = (len > 3) ? 3u : (uint8_t)len;
  uint8_t b1 = d1 & 0x7Fu;
  uint8_t b2 = d2 & 0x7Fu;
  uint32_t irq = saveIrq();
  if ((portMask & MIDI_PORT_TRS) && midiPort && (trsPktHead - trsPktTail < TRS_PKT_QUEUE)) {
    uint32_t idx = trsPktHead % TRS_PKT_QUEUE;
    trsPktQueue[idx].dueUs  = dueUs;
    trsPktQueue[idx].status = status;
    trsPktQueue[idx].d1     = b1;
    trsPktQueue[idx].d2     = b2;
    trsPktQueue[idx].len    = n;
    trsPktHead++;
  }
  if ((portMask & MIDI_PORT_USB) && usbOut && (usbPktHead - usbPktTail < USB_PKT_QUEUE)) {
    uint32_t idx = usbPktHead % USB_PKT_QUEUE;
    usbPktQueue[idx].dueUs  = dueUs;
    usbPktQueue[idx].status = status;
    usbPktQueue[idx].d1     = b1;
    usbPktQueue[idx].d2     = b2;
    usbPktQueue[idx].len    = n;
    usbPktHead++;
  }
  restoreIrq(irq);
}

FLASHMEM void midiSendMsgLowPrio(uint8_t status, uint8_t d1, uint8_t d2, int len, uint8_t portMask) {
  if (masterExportActive || !portMask || len <= 0) return;
  if (status >= 0xFAu && status <= 0xFCu) {
    portMask = midiInFilterOutgoingTransport(status, portMask);
    if (!portMask) return;
  }
  uint8_t n = (len > 3) ? 3u : (uint8_t)len;
  uint8_t b1 = d1 & 0x7Fu;
  uint8_t b2 = d2 & 0x7Fu;
  uint32_t irq = saveIrq();
  if ((portMask & MIDI_PORT_TRS) && midiPort && (trsLowPktHead - trsLowPktTail < LOW_PKT_QUEUE)) {
    uint32_t idx = trsLowPktHead % LOW_PKT_QUEUE;
    trsLowPktQueue[idx].status = status;
    trsLowPktQueue[idx].d1     = b1;
    trsLowPktQueue[idx].d2     = b2;
    trsLowPktQueue[idx].len    = n;
    trsLowPktHead++;
  }
  if ((portMask & MIDI_PORT_USB) && usbOut && (usbLowPktHead - usbLowPktTail < LOW_PKT_QUEUE)) {
    uint32_t idx = usbLowPktHead % LOW_PKT_QUEUE;
    usbLowPktQueue[idx].status = status;
    usbLowPktQueue[idx].d1     = b1;
    usbLowPktQueue[idx].d2     = b2;
    usbLowPktQueue[idx].len    = n;
    usbLowPktHead++;
  }
  restoreIrq(irq);
}

static void queueTick(uint32_t due) {
  if (masterExportActive) return;
  uint8_t clkMask = midiActiveClockOutPorts();
  if (!clkMask) return;
  uint32_t irq = saveIrq();
  if ((clkMask & MIDI_PORT_TRS) && midiPort && (trsTickHead - trsTickTail < TICK_QUEUE)) {
    trsTickDue[trsTickHead++ % TICK_QUEUE] = due;
  }
  if ((clkMask & MIDI_PORT_USB) && usbOut && (usbTickHead - usbTickTail < TICK_QUEUE)) {
    usbTickDue[usbTickHead++ % TICK_QUEUE] = due;
  }
  restoreIrq(irq);
}

FLASHMEM void midiOutAttachUsb() {
  uint32_t irq = saveIrq();
  usbTickTail = usbTickHead;
  usbPktTail = usbPktHead;
  usbLowPktTail = usbLowPktHead;
  usbOut = true;
  restoreIrq(irq);
}

bool midiOutHasUsbPending(uint32_t now) {
  if (usbTickTail == usbTickHead && usbPktTail == usbPktHead && usbLowPktTail == usbLowPktHead) return false;
  uint32_t irq = saveIrq();
  if (usbTickTail != usbTickHead && (int32_t)(now - usbTickDue[usbTickTail % TICK_QUEUE]) >= 0) {
    restoreIrq(irq);
    return true;
  }
  uint32_t count = usbPktHead - usbPktTail;
  uint32_t scanMax = (count < 16u) ? count : 16u;
  uint16_t blockedChMask = 0u;
  bool blockedSys = false;
  bool anyDue = false;
  for (uint32_t off = 0u; off < scanMax; off++) {
    uint32_t idx = (usbPktTail + off) % USB_PKT_QUEUE;
    uint8_t st = usbPktQueue[idx].status;
    bool isChan = (st >= 0x80u && st < 0xF0u);
    uint16_t chBit = isChan ? (uint16_t)(1u << (st & 0x0Fu)) : 0u;
    bool blocked = isChan ? ((blockedChMask & chBit) != 0u) : blockedSys;
    if (!blocked && isMidiPacketDue(usbPktQueue[idx].dueUs, now)) {
      anyDue = true;
      break;
    }
    if (isChan) blockedChMask |= chBit;
    else        blockedSys = true;
  }
  if (!anyDue && count == 0u && usbLowPktTail != usbLowPktHead) {
    anyDue = true;
  }
  restoreIrq(irq);
  return anyDue;
}

int midiOutTakeUsbPackets(MidiPacket *out, int max, uint32_t nowUs, bool forceAll) {
  int n = 0;
  uint32_t irq = saveIrq();
  while (n < max && popDueMidiPacket(usbPktQueue, USB_PKT_QUEUE, usbPktHead, usbPktTail, nowUs, forceAll, out[n])) {
    n++;
  }
  restoreIrq(irq);
  return n;
}

FLASHMEM __attribute__((noinline)) int midiOutTakeUsbLowPrioPackets(MidiPacket *out, int max, bool forceAll) {
  if (usbLowPktTail == usbLowPktHead) return 0;
  int n = 0;
  uint32_t irq = saveIrq();
  if (forceAll || usbPktTail == usbPktHead) {
    while (n < max && usbLowPktTail != usbLowPktHead) {
      uint32_t idx = usbLowPktTail % LOW_PKT_QUEUE;
      out[n].dueUs  = 0u;
      out[n].status = usbLowPktQueue[idx].status;
      out[n].d1     = usbLowPktQueue[idx].d1;
      out[n].d2     = usbLowPktQueue[idx].d2;
      out[n].len    = usbLowPktQueue[idx].len;
      usbLowPktTail++;
      n++;
    }
  }
  restoreIrq(irq);
  return n;
}

int midiOutTakeUsbTicks(uint32_t now, int max) {
  int n = 0;
  uint32_t irq = saveIrq();
  while (n < max && usbTickTail != usbTickHead && (int32_t)(now - usbTickDue[usbTickTail % TICK_QUEUE]) >= 0) {
    usbTickTail++;
    n++;
  }
  restoreIrq(irq);
  return n;
}

// ---- Master Bus & Lookahead Monitor Limiters + Smoothing Constants
static constexpr float GLIDE = 1.0f - __builtin_expf(-1000.0f / (GAIN_GLIDE_MS * AUDIO_SAMPLE_RATE_EXACT));
static constexpr float MASTER_GLIDE = 1.0f - __builtin_expf(-1000.0f / (MASTER_GLIDE_MS * AUDIO_SAMPLE_RATE_EXACT));

__attribute__((noinline)) static int16_t softClipToInt16Slow(int32_t x) {
  float y = softKneeClip((float)x, 30000.0f, 32766.0f);
  return (int16_t)((y >= 0.0f) ? (y + 0.5f) : (y - 0.5f));
}

static inline int16_t softClipToInt16(int32_t x) {
  return __builtin_expect((uint32_t)(x + 30000) <= 60000u, 1) ? (int16_t)x : softClipToInt16Slow(x);
}

// 32-sample (0.73 ms) zero-overshoot lookahead linear limiters:
//   - postFxLimiter: guards fixed-level 16-bit outputs (USB Out, PST Resample, Master WAV Export)
//                    with KNEE (30,800) > THRESH (29,000) so steady-state chords are never waveshaped
//   - monLimiter:    guards post-Master-Volume Headphones / Speaker I2S DAC output
using PostFxLimiter = LookaheadMonitorLimiter;
static PostFxLimiter postFxLimiter(29000.0f, 30800.0f, LIMIT_CEILING);
static LookaheadMonitorLimiter monLimiter(30500.0f, 31600.0f, 32766.0f);

FLASHMEM void resetPostFxLimiter() {
  uint32_t irq = saveIrq();
  postFxLimiter.reset();
  monLimiter.reset();
  restoreIrq(irq);
}

FLASHMEM __attribute__((noinline)) static void pushTunerInputBlock(
    TunerSource tSrc, const int16_t *lineBufL, const int16_t *lineBufR,
    bool usbIn, const uint32_t *usbFrames) {
  if (tSrc == TunerSource::LineIn) {
    tunerPushStereo16(lineBufL, lineBufR, AUDIO_BLOCK_SAMPLES);
  } else if (tSrc == TunerSource::UsbIn) {
    if (usbIn) {
      tunerPushPackedStereo16(usbFrames, AUDIO_BLOCK_SAMPLES);
    } else {
      tunerPushSilenceBlock(AUDIO_BLOCK_SAMPLES);
    }
  } else if (tSrc >= TunerSource::Inst1 && tSrc <= TunerSource::Inst8) {
    if (!tunerInstPushedThisBlock) {
      tunerPushSilenceBlock(AUDIO_BLOCK_SAMPLES);
    }
  }
}

FLASHMEM __attribute__((noinline)) static void stepCountInSample(
    uint32_t spb, TransportMode &tMode, int &tickInBeat, uint32_t &nextTickAt) {
  const uint32_t pE = max((uint32_t)1u, (uint32_t)transport.metroPulseEighths);
  const uint32_t bE = max(pE, (uint32_t)transport.barEighths);
  const int32_t pulsesPerBar = max((int32_t)1, (int32_t)(bE / pE));
  const uint32_t pulseSamples = max(1u, (uint32_t)(((uint64_t)max(1u, spb) * pE) / 2ULL));
  if (transport.sampleInBeat == 0) {
    if (transport.countInRemainingBeats <= 0) {
      uint32_t curTf = transport.tapeFrame;
      uint32_t safeSpb = max(1u, spb);
      tMode = TransportMode::Running;
      transport.mode = TransportMode::Running;
      transport.running = true;
      transport.beat = (int32_t)(curTf / safeSpb);
      transport.sampleInBeat = computeSampleInBeat(curTf, safeSpb, transport.speedQuarter < 0);
      tickInBeat = (int)((uint32_t)transport.sampleInBeat * 24u / safeSpb);
      nextTickAt = (uint32_t)tickInBeat * safeSpb / 24u;
      midiSendNow((curTf == 0) ? 0xFA : 0xFB);
    } else {
      startClick(((transport.countInTotalBeats - transport.countInRemainingBeats) % pulsesPerBar) == 0);
      transport.countInRemainingBeats = transport.countInRemainingBeats - 1;
    }
  }
  if (tMode == TransportMode::CountIn) {
    if (++transport.sampleInBeat >= pulseSamples) {
      transport.sampleInBeat = 0;
    }
  }
}

FLASHMEM __attribute__((noinline)) static void checkResampleWaitThresholdSample(
    AudioRecSrc targetSrc, bool recTrackIsMono, MonoInput recMonoIn,
    float preFxL, float preFxR, float postFxL, float postFxR,
    uint32_t spb, TransportMode &tMode, int &tickInBeat, uint32_t &nextTickAt) {
  float rL = (targetSrc == AudioRecSrc::ResamplePost) ? postFxL : preFxL;
  float rR = (targetSrc == AudioRecSrc::ResamplePost) ? postFxR : preFxR;
  float rPk = recTrackIsMono
                  ? ((recMonoIn == MonoInput::Left)  ? fabsf(rL)
                   : (recMonoIn == MonoInput::Right) ? fabsf(rR)
                                                     : fabsf(0.5f * (rL + rR)))
                  : max(fabsf(rL), fabsf(rR));
  if (rPk >= transport.audioThreshLinear * 32768.0f) {
    uint32_t curTf = transport.tapeFrame;
    uint32_t safeSpb = max(1u, spb);
    tMode = TransportMode::Running;
    transport.mode = TransportMode::Running;
    transport.running = true;
    transport.beat = (int32_t)(curTf / safeSpb);
    transport.sampleInBeat = computeSampleInBeat(curTf, safeSpb, transport.speedQuarter < 0);
    tickInBeat = (int)((uint32_t)transport.sampleInBeat * 24u / safeSpb);
    nextTickAt = (uint32_t)tickInBeat * safeSpb / 24u;
    midiSendNow((curTf == 0) ? 0xFA : 0xFB);
  }
}

FLASHMEM __attribute__((noinline)) static void checkWaitThresholdInputBlock(
    int targetTrk, AudioRecSrc targetSrc, MonoInput targetMonoIn, int capMidiTrk,
    bool allowRecLine, bool allowRecUsb,
    const int16_t *lineBufL, const int16_t *lineBufR,
    bool usbIn, const uint32_t *usbFrames,
    const int32_t *midiCapL, const int32_t *midiCapR,
    TransportMode &tMode) {
  float trigPeak = 0.0f;
  const bool tgtMono = isAudioTrackMono(targetTrk);
  int16_t pkL = 0, pkR = 0, pkSum = 0;
  if ((targetSrc == AudioRecSrc::Line && allowRecLine) ||
      (targetSrc == AudioRecSrc::Usb && allowRecUsb) ||
      capMidiTrk >= 0) {
    for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
      int32_t sL = 0, sR = 0;
      if (targetSrc == AudioRecSrc::Line) {
        sL = lineBufL[i];
        sR = lineBufR[i];
      } else if (targetSrc == AudioRecSrc::Usb) {
        sL = usbIn ? (int16_t)(usbFrames[i] & 0xFFFF) : 0;
        sR = usbIn ? (int16_t)(usbFrames[i] >> 16) : 0;
      } else {
        sL = constrain(midiCapL[i], -32768, 32767);
        sR = constrain(midiCapR[i], -32768, 32767);
      }
      int16_t a = (int16_t)min((int32_t)32767, abs(sL));
      int16_t b = (int16_t)min((int32_t)32767, abs(sR));
      int16_t cSum = (int16_t)((sL + sR) >> 1);
      int16_t sAbs = (int16_t)min((int32_t)32767, abs((int32_t)cSum));
      if (a > pkL) pkL = a;
      if (b > pkR) pkR = b;
      if (sAbs > pkSum) pkSum = sAbs;
    }
    if (tgtMono) {
      int16_t mPk = (targetMonoIn == MonoInput::Left)  ? pkL
                  : (targetMonoIn == MonoInput::Right) ? pkR
                                                       : pkSum;
      trigPeak = mPk / 32768.0f;
    } else {
      trigPeak = max(pkL, pkR) / 32768.0f;
    }
  }
  if (trigPeak >= transport.audioThreshLinear) {
    tMode = TransportMode::Running;
    transport.mode = TransportMode::Running;
    transport.running = true;
    uint32_t safeSpb = max(1u, (uint32_t)transport.spb);
    transport.sampleInBeat = computeSampleInBeat(transport.tapeFrame, safeSpb, transport.speedQuarter < 0);
    midiSendNow((transport.tapeFrame == 0) ? 0xFA : 0xFB);
  }
}

FLASHMEM __attribute__((noinline)) static void syncEngineTempoAndClockGridSlow(
    int &tickInBeat, uint32_t &nextTickAt) {
  if (transport.pendingSpb) {
    uint32_t newSpb = transport.pendingSpb;
    transport.sampleInBeat = (uint64_t)transport.sampleInBeat * newSpb / max(1u, transport.spb);
    transport.spb = newSpb;
    transport.pendingSpb = 0;
    nextTickAt = (uint32_t)tickInBeat * newSpb / 24u;
  }
  if (transport.clockGridDirty) {
    transport.clockGridDirty = false;
    uint32_t safeSpb = max(1u, (uint32_t)transport.spb);
    tickInBeat = (int)((uint32_t)transport.sampleInBeat * 24u / safeSpb);
    nextTickAt = (uint32_t)tickInBeat * safeSpb / 24u;
  }
}

FLASHMEM __attribute__((noinline)) static void handleForwardLoopWrapSlow(
    uint32_t at, uint32_t spb, int &tickInBeat, uint32_t &nextTickAt) {
  if (recording.activeInWindow) {
    recording.activeInWindow = false;
    recording.mode = Recording::Finishing;
    recording.endNow = at + 1;
    recording.windowExited = true;
  } else if (recording.mode == Recording::Armed) {
    recording.mode = Recording::Finishing;
    recording.endNow = at + 1;
    recording.windowExited = true;
  }
  uint32_t nextTf = transport.punchInFrame;
  transport.tapeFrame = nextTf;
  transport.loopWrapCount = transport.loopWrapCount + 1;
  uint32_t safeSpb = max(1u, spb);
  transport.beat = (int32_t)(nextTf / safeSpb);
  transport.sampleInBeat = nextTf % safeSpb;
  tickInBeat = (int)((uint32_t)transport.sampleInBeat * 24u / safeSpb);
  nextTickAt = (uint32_t)tickInBeat * safeSpb / 24u;
}

FLASHMEM __attribute__((noinline)) static void handleReverseWrapOrStopSlow(
    bool wrapLoop, uint32_t at, uint32_t spb, TransportMode &tMode,
    int &tickInBeat, uint32_t &nextTickAt) {
  if (wrapLoop) {
    if (recording.activeInWindow) {
      recording.activeInWindow = false;
      recording.mode = Recording::Finishing;
      recording.endNow = at + 1;
      recording.windowExited = true;
    } else if (recording.mode == Recording::Armed) {
      recording.mode = Recording::Finishing;
      recording.endNow = at + 1;
      recording.windowExited = true;
    }
    uint32_t nextTf = (transport.punchOutFrame > 0) ? (transport.punchOutFrame - 1u) : 0u;
    transport.tapeFrame = nextTf;
    transport.loopWrapCount = transport.loopWrapCount + 1;
    uint32_t safeSpb = max(1u, spb);
    transport.beat = (int32_t)(nextTf / safeSpb);
    transport.sampleInBeat = computeSampleInBeat(nextTf, safeSpb, true);
    tickInBeat = (int)((uint32_t)transport.sampleInBeat * 24u / safeSpb);
    nextTickAt = (uint32_t)tickInBeat * safeSpb / 24u;
  } else {
    transport.tapeFrame = 0;
    tMode = TransportMode::Stopped;
    transport.mode = TransportMode::Stopped;
    transport.running = false;
    if (recording.activeInWindow) {
      recording.activeInWindow = false;
      recording.mode = Recording::Finishing;
      recording.endNow = at + 1;
      recording.windowExited = true;
    }
    midiSendNow(0xFC);
  }
}

FLASHMEM __attribute__((noinline)) static void handleForwardTapeLimitStopSlow(
    uint32_t at, TransportMode &tMode) {
  tMode = TransportMode::Stopped;
  transport.mode = TransportMode::Stopped;
  transport.running = false;
  if (recording.activeInWindow) {
    recording.activeInWindow = false;
    recording.mode = Recording::Finishing;
    recording.endNow = at;
    recording.windowExited = true;
  }
  midiSendNow(0xFC);
}

__attribute__((noinline)) static uint32_t packRecordingInputSample(
    bool smpRec, int16_t recSmpL, int16_t recSmpR,
    AudioRecSrc targetSrc, bool allowRecLine, bool allowRecUsb,
    int32_t lineL, int32_t lineR, int32_t uL, int32_t uR,
    int32_t midiL, int32_t midiR, float srcAudioL, float srcAudioR,
    float preFxL, float preFxR, float postFxL, float postFxR,
    bool recTrackIsMono, MonoInput recMonoIn,
    bool addOverdub, float recTrackSl, float recTrackSr) {
  int16_t capL = 0, capR = 0;
  if (smpRec) {
    capL = recSmpL;
    capR = recSmpR;
  } else {
    int32_t rawSrcL = 0, rawSrcR = 0;
    switch (targetSrc) {
      case AudioRecSrc::Off:
      default:
        break;
      case AudioRecSrc::Line:
        if (allowRecLine) {
          rawSrcL = lineL;
          rawSrcR = lineR;
        }
        break;
      case AudioRecSrc::Usb:
        if (allowRecUsb) {
          rawSrcL = uL;
          rawSrcR = uR;
        }
        break;
      case AudioRecSrc::Midi1:
      case AudioRecSrc::Midi2:
      case AudioRecSrc::Midi3:
      case AudioRecSrc::Midi4:
      case AudioRecSrc::Midi5:
      case AudioRecSrc::Midi6:
      case AudioRecSrc::Midi7:
      case AudioRecSrc::Midi8:
        rawSrcL = midiL;
        rawSrcR = midiR;
        break;
      case AudioRecSrc::Audio1:
      case AudioRecSrc::Audio2:
      case AudioRecSrc::Audio3:
      case AudioRecSrc::Audio4:
      case AudioRecSrc::Audio5:
      case AudioRecSrc::Audio6:
      case AudioRecSrc::Audio7:
      case AudioRecSrc::Audio8:
        rawSrcL = (int32_t)srcAudioL;
        rawSrcR = (int32_t)srcAudioR;
        break;
      case AudioRecSrc::ResamplePre:
        rawSrcL = (int32_t)preFxL;
        rawSrcR = (int32_t)preFxR;
        break;
      case AudioRecSrc::ResamplePost:
        rawSrcL = (int32_t)postFxL;
        rawSrcR = (int32_t)postFxR;
        break;
    }
    int16_t sL = softClipToInt16(rawSrcL);
    int16_t sR = softClipToInt16(rawSrcR);
    if (recTrackIsMono) {
      int16_t mIn = (recMonoIn == MonoInput::Left)  ? sL
                  : (recMonoIn == MonoInput::Right) ? sR
                                                    : (int16_t)(((int32_t)sL + (int32_t)sR) >> 1);
      capL = mIn;
      capR = mIn;
    } else {
      capL = sL;
      capR = sR;
    }
  }
  if (addOverdub) {
    int32_t sumL = (int32_t)capL + (int32_t)recTrackSl;
    int32_t sumR = (int32_t)capR + (int32_t)recTrackSr;
    capL = softClipToInt16(sumL);
    capR = softClipToInt16(sumR);
  }
  return (uint16_t)capL | ((uint32_t)(uint16_t)capR << 16);
}

__attribute__((noinline)) static bool evaluateRecordingWindowSample(
    int recTrk, int32_t spFp, bool rev, bool loopOn, uint32_t tf, uint32_t at) {
  bool wantRecHere = false;
  if (recTrk >= 0 && recTrk < NUM_AUDIO_TRACKS &&
      isValidRecordingSpeedFp(spFp) &&
      (recording.mode == Recording::Armed || recording.mode == Recording::Active)) {
    if (transport.punchEnabled) {
      wantRecHere = (tf >= transport.punchInFrame && tf < transport.punchOutFrame);
    } else if (loopOn) {
      wantRecHere = !rev ? (tf >= recording.startTapeFrame && tf < transport.punchOutFrame)
                         : (tf <= recording.startTapeFrame && tf >= transport.punchInFrame);
    } else {
      wantRecHere = !rev ? (tf >= recording.startTapeFrame)
                         : (tf <= recording.startTapeFrame);
    }
  }
  if (wantRecHere && !recording.activeInWindow) {
    uint32_t absFp = (uint32_t)(spFp < 0 ? -spFp : spFp);
    recording.activeInWindow = true;
    recording.mode = Recording::Active;
    recording.reverse = rev;
    recording.speedRateMode = (absFp == (uint32_t)SPEED_FP_HALF) ? 1u
                            : ((absFp == (uint32_t)SPEED_FP_DOUBLE) ? 2u : 0u);
    recording.startNow = at;
    recording.startTapeFrame = tf;
    recording.windowEntered = true;
  } else if (!wantRecHere && recording.activeInWindow) {
    recording.activeInWindow = false;
    recording.mode = Recording::Finishing;
    recording.endNow = at;
    recording.windowExited = true;
  }
  return (recTrk >= 0 && recording.activeInWindow);
}

void LooperEngine::fireMetroHalfBeat(int half, bool rev) {
  const int32_t bE = max((int32_t)1, (int32_t)transport.barEighths);
  const int32_t pE = max((int32_t)1, (int32_t)transport.metroPulseEighths);
  const int32_t beat = transport.beat;
  const int32_t eIdx = rev ? (beat * 2 + 2 - half) : (beat * 2 + half);
  const int32_t eInBar = ((eIdx % bE) + bE) % bE;
  if ((eInBar % pE) == 0) {
    startClick(eInBar == 0);
  }
}

void LooperEngine::onBeat() {
  tickInBeat_ = 0;
  nextTickAt_ = 0;
  if (metronomeOn) {
    fireMetroHalfBeat(0, transport.speedQuarter < 0);
  }
}

__attribute__((noinline)) static void evalVarispeedTrackSample(
    bool trMono, const uint32_t *ring32, const int16_t *ring16,
    uint32_t rIdx, uint32_t avail, uint32_t tf, uint32_t recFrames,
    bool revNow, bool loopOn, uint16_t fracFp, float decimW,
    int16_t pL0, int16_t pL1, int16_t pR0, int16_t pR1,
    float &outL, float &outR) {
  float sL[6], sR[6];
  sL[0] = (float)pL1; sR[0] = (float)pR1;
  sL[1] = (float)pL0; sR[1] = (float)pR0;

  const uint32_t maxOff = (decimW > 0.0f) ? 3u : 2u;
  uint32_t curIdx = rIdx;
  for (uint32_t k = 0; k <= maxOff; k++) {
    bool oob = (!loopOn) && ((!revNow && (tf + k >= recFrames)) || (revNow && (tf < k)));
    if (oob || k >= avail) {
      sL[2 + k] = 0.0f;
      sR[2 + k] = 0.0f;
    } else if (trMono) {
      float m = (float)ring16[curIdx];
      sL[2 + k] = m;
      sR[2 + k] = m;
    } else {
      uint32_t pk = ring32[curIdx];
      sL[2 + k] = (float)(int16_t)(pk & 0xFFFFu);
      sR[2 + k] = (float)(int16_t)(pk >> 16);
    }
    if (++curIdx >= RING_FRAMES) curIdx = 0;
  }

  float fL[4], fR[4];
  if (decimW > 0.0f) {
    fL[0] = preDecim3Tap(sL[0], sL[1], sL[2], decimW);
    fL[1] = preDecim3Tap(sL[1], sL[2], sL[3], decimW);
    fL[2] = preDecim3Tap(sL[2], sL[3], sL[4], decimW);
    fL[3] = preDecim3Tap(sL[3], sL[4], sL[5], decimW);
    if (trMono) {
      fR[0] = fL[0]; fR[1] = fL[1]; fR[2] = fL[2]; fR[3] = fL[3];
    } else {
      fR[0] = preDecim3Tap(sR[0], sR[1], sR[2], decimW);
      fR[1] = preDecim3Tap(sR[1], sR[2], sR[3], decimW);
      fR[2] = preDecim3Tap(sR[2], sR[3], sR[4], decimW);
      fR[3] = preDecim3Tap(sR[3], sR[4], sR[5], decimW);
    }
  } else {
    fL[0] = sL[1]; fL[1] = sL[2]; fL[2] = sL[3]; fL[3] = sL[4];
    fR[0] = sR[1]; fR[1] = sR[2]; fR[2] = sR[3]; fR[3] = sR[4];
  }

  if (fracFp == 0u) {
    outL = fL[1];
    outR = fR[1];
  } else {
    const float t = (float)fracFp * (1.0f / 65536.0f);
    outL = hermite4(fL[0], fL[1], fL[2], fL[3], t);
    outR = trMono ? outL : hermite4(fR[0], fR[1], fR[2], fR[3], t);
  }
}

static bool pendingLoopSplice = false;

void LooperEngine::update() {
#if defined(ARM_DWT_CYCCNT)
  const uint32_t cyclesAt = ARM_DWT_CYCCNT;
#endif
  // Guarantee FPU Flush-to-Zero (FZ) & Default-NaN (DN) inside the 44.1 kHz Audio ISR
  {
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    if ((fpscr & 0x03000000u) != 0x03000000u) {
      fpscr |= 0x03000000u;
      __asm__ volatile("vmsr fpscr, %0" : : "r"(fpscr));
    }
  }
  audio_block_t *inL = receiveReadOnly(0), *inR = receiveReadOnly(1);
  audio_block_t *outL = allocate(), *outR = allocate();
  if (!outL || !outR) {
    if (outL) release(outL);
    if (outR) release(outR);
    if (inL) release(inL);
    if (inR) release(inR);
    return;
  }

  transport.lastBlockMicros = micros();

  uint32_t usbFrames[AUDIO_BLOCK_SAMPLES];
  const bool usbIn = usbAudioRead && (usbAudioRead(usbFrames) != 0);
  int16_t *usbOutBuf = usbAudioWrite ? usbAudioWrite() : nullptr;

  int targetTrk = recording.track;
  AudioRecSrc targetSrc = (targetTrk >= 0 && targetTrk < NUM_AUDIO_TRACKS)
                              ? recording.src
                              : AudioRecSrc::Off;
  MonoInput targetMonoIn = recording.monoInput;
  if (targetTrk < 0 || targetTrk >= NUM_AUDIO_TRACKS) {
    targetTrk = -1;
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      if (tracks[t].armMode != ArmMode::Off && tracks[t].recSrc != AudioRecSrc::Off) {
        targetTrk = t;
        targetSrc = tracks[t].recSrc;
        targetMonoIn = tracks[t].monoInput;
        break;
      }
    }
  }
  const int capMidiTrk = (targetSrc >= AudioRecSrc::Midi1 && targetSrc <= AudioRecSrc::Midi8)
                             ? ((int)targetSrc - (int)AudioRecSrc::Midi1)
                             : -1;

  const AudioInputSource src = audioInputSource;
  const bool smpRec   = samplerRecActive;
  const bool micMode  = (src == AudioInputSource::MicAndSynth || src == AudioInputSource::MicOnly);
  const bool useLine  = micMode ? true : (recLineInEnabled || (smpRec && !recUsbInEnabled));
  const bool useUsb   = micMode ? false : recUsbInEnabled;
  const bool useSynth = (src == AudioInputSource::MicOnly || smpRec) ? false : recInstrEnabled;
  bool audioArmed = (recording.track >= 0) || smpRec;
  if (!audioArmed) {
    for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
      if (tracks[t].armMode != ArmMode::Off) {
        audioArmed = true;
        break;
      }
    }
  }
  const TunerSource tSrc = tunerActiveSource;
  const bool tMute = (tSrc != TunerSource::Off) && tunerMuteActive && !masterExportActive;
  const int tunerAudioTrk = (tSrc >= TunerSource::Audio1 && tSrc <= TunerSource::Audio8)
                                ? ((int)tSrc - (int)TunerSource::Audio1)
                                : -1;

  const MonitorMode lMon = lineMonitorMode;
  const MonitorMode uMon = usbMonitorMode;
  const bool allowRecLine = micMode || recLineInEnabled;
  const bool allowRecUsb  = !micMode && recUsbInEnabled;
  const bool monLine     = ((lMon == MonitorMode::On) || (lMon == MonitorMode::Arm && audioArmed)) &&
                           !(tMute && tSrc == TunerSource::LineIn);
  const bool monUsbWant  = ((uMon == MonitorMode::On) || (uMon == MonitorMode::Arm && audioArmed)) &&
                           !(tMute && tSrc == TunerSource::UsbIn);
  const bool lineWanted  = useLine || monLine || (allowRecLine && targetSrc == AudioRecSrc::Line);
  const bool usbWanted   = !micMode && (useUsb || monUsbWant || (allowRecUsb && targetSrc == AudioRecSrc::Usb));
  const bool inputBusOn  = !masterExportActive && (lineWanted || usbWanted);

  // Apply pending tempo changes and seek/start clock-grid realignment before transport/Aux arbitration
  if (__builtin_expect(transport.pendingSpb != 0 || transport.clockGridDirty, 0)) {
    syncEngineTempoAndClockGridSlow(tickInBeat_, nextTickAt_);
  }
  uint32_t spb = transport.spb;

  TransportMode tMode = transport.mode;
  const bool anyAudioSolo = anyTrackSolo();

  float mix[NUM_AUDIO_TRACKS][4];
  float peakL[NUM_AUDIO_TRACKS] = {}, peakR[NUM_AUDIO_TRACKS] = {};
  uint8_t activeTracks[NUM_AUDIO_TRACKS];
  int numActiveTracks = 0;
  const int recTrkBlock = recording.track;
  const int srcAudioTrkBlock = (targetSrc >= AudioRecSrc::Audio1 && targetSrc <= AudioRecSrc::Audio8)
                                   ? ((int)targetSrc - (int)AudioRecSrc::Audio1)
                                   : -1;
  uint8_t processTrackMask = 0;
  uint8_t audibleTrackMask = 0;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    const Track &tr = tracks[t];
    bool audible = (tr.state == TrackState::Playing) && (!anyAudioSolo || tr.solo) &&
                   !(tMute && t == tunerAudioTrk);
    float g = audible ? 1.0f : 0.0f;
    mix[t][0] = g * tr.mixLL;
    mix[t][1] = g * tr.mixLR;
    mix[t][2] = g * tr.mixRL;
    mix[t][3] = g * tr.mixRR;
    const bool mixNonZero = (mix[t][0] + mix[t][1] + mix[t][2] + mix[t][3] +
                             tr.curMix[0] + tr.curMix[1] + tr.curMix[2] + tr.curMix[3]) > 1e-6f;
    if (audible) {
      audibleTrackMask |= (uint8_t)(1u << t);
    }
    if (audible || mixNonZero || t == srcAudioTrkBlock) {
      processTrackMask |= (uint8_t)(1u << t);
    }
    if (tr.live || t == recTrkBlock || t == srcAudioTrkBlock || t == tunerAudioTrk || mixNonZero) {
      activeTracks[numActiveTracks++] = (uint8_t)t;
    }
  }

  uint32_t ringReadIdx[NUM_AUDIO_TRACKS];
  for (int aIdx = 0; aIdx < numActiveTracks; aIdx++) {
    const int t = activeTracks[aIdx];
    ringReadIdx[t] = tracks[t].tail % RING_FRAMES;
  }

  // Sync Input FX, Audio Track Aux, & TAPE+SYNTH varispeed pitch-link BEFORE fmSynthRenderBlock
  const bool bypassMotorBlock = masterExportActive || (recording.mode != Recording::Idle);
  if (bypassMotorBlock && tMode == TransportMode::Running) {
    transport.curSpeedFp = transport.targetSpeedFp;
  }
  if (!transport.varispeedPitchLink) {
    instVarispeedPitchRatio = 1.0f;
  } else {
    int32_t refFp = (tMode == TransportMode::Running) ? transport.curSpeedFp : transport.targetSpeedFp;
    uint32_t absRef = (uint32_t)(refFp < 0 ? -refFp : refFp);
    instVarispeedPitchRatio = (absRef == 0u) ? 0.001f
                                             : constrain((float)absRef * (1.0f / 65536.0f), 0.001f, 5.0f);
  }
  const uint32_t countInPulseSpb = max(1u, (uint32_t)(((uint64_t)max(1u, spb) * max((uint8_t)1u, (uint8_t)transport.metroPulseEighths)) / 2ULL));
  const bool willRunThisBlock =
      (tMode == TransportMode::Running) ||
      (tMode == TransportMode::CountIn && transport.countInRemainingBeats <= 0 &&
       (transport.sampleInBeat == 0 ||
        transport.sampleInBeat + (uint32_t)AUDIO_BLOCK_SAMPLES > countInPulseSpb));
  updateAudioInputFxTargets(inputBusOn, smpRec);
  syncAudioTrackAuxTargets(willRunThisBlock ? audibleTrackMask : 0u);

  int32_t fmL[AUDIO_BLOCK_SAMPLES];
  int32_t fmR[AUDIO_BLOCK_SAMPLES];
  int32_t midiCapL[AUDIO_BLOCK_SAMPLES];
  int32_t midiCapR[AUDIO_BLOCK_SAMPLES];
  float auxChorBufL[AUDIO_BLOCK_SAMPLES];
  float auxChorBufR[AUDIO_BLOCK_SAMPLES];
  float auxDlyBufL[AUDIO_BLOCK_SAMPLES];
  float auxDlyBufR[AUDIO_BLOCK_SAMPLES];
  float auxVerbBufL[AUDIO_BLOCK_SAMPLES];
  float auxVerbBufR[AUDIO_BLOCK_SAMPLES];
  uint8_t instDeferMask = 0u;
  InstAuxCascadeSums instDeferSums{};
  const bool hasFm = fmSynthRenderBlock(fmL, fmR, AUDIO_BLOCK_SAMPLES,
                                        capMidiTrk,
                                        (capMidiTrk >= 0) ? midiCapL : nullptr,
                                        (capMidiTrk >= 0) ? midiCapR : nullptr,
                                        auxChorBufL, auxChorBufR,
                                        auxDlyBufL,  auxDlyBufR,
                                        auxVerbBufL, auxVerbBufR,
                                        &instDeferMask, &instDeferSums);

  const float liTrim = micMode ? 1.0f : lineInDigitalTrim;
  int16_t lineBufL[AUDIO_BLOCK_SAMPLES];
  int16_t lineBufR[AUDIO_BLOCK_SAMPLES];
  for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
    int32_t rawL = inL ? inL->data[i] : 0;
    int32_t rawR = inR ? inR->data[i] : 0;
    if (liTrim != 1.0f) {
      rawL = constrain((int32_t)((float)rawL * liTrim), -32768, 32767);
      rawR = constrain((int32_t)((float)rawR * liTrim), -32768, 32767);
    }
    lineBufL[i] = (int16_t)rawL;
    lineBufR[i] = (int16_t)rawR;
  }

  // Tap Chromatic Tuner pre-Input-FX (clean dry Line In / USB In pitch detection)
  if (tSrc != TunerSource::Off) {
    pushTunerInputBlock(tSrc, lineBufL, lineBufR, usbIn, usbFrames);
  }

  uint32_t blockMicros = micros();
  const float usPerSample = 1e6f / AUDIO_SAMPLE_RATE_EXACT;

  AudioTrackFxBlockCtx fxCtx;
  AudioInputFxBlockCtx inFxCtx;
  prepareAudioTrackFxBlock(fxCtx,
                           willRunThisBlock ? processTrackMask : 0u,
                           willRunThisBlock ? audibleTrackMask : 0u,
                           instDeferMask, &instDeferSums, &inFxCtx);

  // Process Audio Input FX chain (DRIVE -> CHORUS -> DELAY -> REVERB -> TAPE -> COMP) pre-monitor & pre-record
  const bool preferLineInline = smpRec ? (useLine && !useUsb)
                                       : (allowRecLine && targetSrc == AudioRecSrc::Line);
  const bool preferUsbInline  = smpRec ? (useUsb && !useLine)
                                       : (allowRecUsb && targetSrc == AudioRecSrc::Usb);
  processAudioInputFxBlock(inFxCtx, inputBusOn,
                           lineWanted, lineBufL, lineBufR,
                           usbIn, usbWanted, usbFrames,
                           preferLineInline, preferUsbInline);
  const bool usbEffective = usbIn || inFxCtx.usbTailActive;
  const bool monUsb = monUsbWant && usbEffective;

  int16_t recSampleL[AUDIO_BLOCK_SAMPLES];
  int16_t recSampleR[AUDIO_BLOCK_SAMPLES];
  int16_t inPeakL = 0, inPeakR = 0, inPeakSum = 0;
  for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
    int32_t recL = (useLine ? (int32_t)lineBufL[i] : 0)
                 + ((useUsb && usbEffective) ? (int32_t)(int16_t)(usbFrames[i] & 0xFFFF) : 0)
                 + ((useSynth && hasFm) ? fmL[i] : 0);
    int32_t recR = (useLine ? (int32_t)lineBufR[i] : 0)
                 + ((useUsb && usbEffective) ? (int32_t)(int16_t)(usbFrames[i] >> 16) : 0)
                 + ((useSynth && hasFm) ? fmR[i] : 0);
    int16_t clL = softClipToInt16(recL);
    int16_t clR = softClipToInt16(recR);
    recSampleL[i] = clL;
    recSampleR[i] = clR;
    int16_t a = (int16_t)min((int32_t)32767, abs(recL));
    int16_t b = (int16_t)min((int32_t)32767, abs(recR));
    int16_t cSum = (int16_t)(((int32_t)clL + (int32_t)clR) >> 1);
    int16_t sAbs = (int16_t)min((int32_t)32767, abs((int32_t)cSum));
    if (a > inPeakL) inPeakL = a;
    if (b > inPeakR) inPeakR = b;
    if (sAbs > inPeakSum) inPeakSum = sAbs;
  }
  if (inPeakL / 32768.0f > inputMeterL) inputMeterL = inPeakL / 32768.0f;
  if (inPeakR / 32768.0f > inputMeterR) inputMeterR = inPeakR / 32768.0f;

  // Check per-track recording source threshold trigger when waiting (sees post-Input-FX signal)
  if (tMode == TransportMode::WaitThreshold && transport.waitAudioThresh && targetTrk >= 0) {
    checkWaitThresholdInputBlock(targetTrk, targetSrc, targetMonoIn, capMidiTrk,
                                 allowRecLine, allowRecUsb,
                                 lineBufL, lineBufR, usbEffective, usbFrames, midiCapL, midiCapR, tMode);
    if (tMode == TransportMode::Running) {
      uint32_t curTf = transport.tapeFrame;
      uint32_t safeSpb = max(1u, spb);
      transport.beat = (int32_t)(curTf / safeSpb);
      transport.sampleInBeat = computeSampleInBeat(curTf, safeSpb, transport.speedQuarter < 0);
      tickInBeat_ = (int)((uint32_t)transport.sampleInBeat * 24u / safeSpb);
      nextTickAt_ = (uint32_t)tickInBeat_ * safeSpb / 24u;
    }
  }

  const bool runTrackOrInAux = fxCtx.runChorAux || fxCtx.runDlyAux || fxCtx.runVerbAux ||
                               fxCtx.auxSendMask != 0 || inFxCtx.hasAuxSend;
  const bool batchMasterFx = (targetSrc != AudioRecSrc::ResamplePost) &&
                             !(tMode == TransportMode::WaitThreshold && transport.waitAudioThresh &&
                               targetSrc == AudioRecSrc::ResamplePre) &&
                             !runTrackOrInAux;
  const bool runAnyTrackAux = runTrackOrInAux || (!batchMasterFx && fxCtx.hasInstAux);
  const bool srcAudioGetsAuxWet = (srcAudioTrkBlock >= 0) &&
                                  !fxCtx.hasInstAux && !inFxCtx.hasAuxSend &&
                                  (fxCtx.auxSendMask == (uint8_t)(1u << srcAudioTrkBlock));

  int16_t tunerAudioMono[AUDIO_BLOCK_SAMPLES];
  float mixBufL[AUDIO_BLOCK_SAMPLES];
  float mixBufR[AUDIO_BLOCK_SAMPLES];
  float limBufL[AUDIO_BLOCK_SAMPLES];
  float limBufR[AUDIO_BLOCK_SAMPLES];
  float clickBuf[AUDIO_BLOCK_SAMPLES];
  const uint32_t blockStartNow = transport.now;
  const bool expOutBlock = masterExportActive;

  const float outGain = outputGain;
  const float mtrScale = outputMeterScale;
  const float mGain = metroGain;
  const bool recTrackIsMono = (targetTrk >= 0 && isAudioTrackMono(targetTrk));
  const MonoInput recMonoIn = targetMonoIn;
  static float outGainNow = 0.0f;
  static float meterScaleNow = 1.0f;
  float blockPeak = 0.0f;
  float outPeakL = 0.0f, outPeakR = 0.0f;

  // Unified 3-stage block pipeline:
  //   Stage 1: Monitor/Input-FX seed + Count-In / Transport / Recording window (0..127)
  //   Stage 2: Active audio track ring decode + optional block insert FX + glide mix/sends (when anySampleRan)
  //   Stage 3: Shared aux return + optional non-batched Master FX / Resample threshold + inputRing capture (0..127)
  {
    uint32_t tfSeq[AUDIO_BLOCK_SAMPLES];
    uint8_t stepSeq[AUDIO_BLOCK_SAMPLES];
    uint16_t fracSeq[AUDIO_BLOCK_SAMPLES];
    uint8_t recActSeq[AUDIO_BLOCK_SAMPLES];
    uint8_t spliceSeq[AUDIO_BLOCK_SAMPLES];
    float recTrackBufL[AUDIO_BLOCK_SAMPLES];
    float recTrackBufR[AUDIO_BLOCK_SAMPLES];
    float srcAudioBufL[AUDIO_BLOCK_SAMPLES];
    float srcAudioBufR[AUDIO_BLOCK_SAMPLES];

    const bool autoMuteRec = recording.autoMute;
    const bool expOut = expOutBlock;
    const int recTrkNow = recording.track;
    const bool overdubNow = recording.overdub;
    const int32_t targetFpNow = transport.targetSpeedFp;
    const bool revNow = (targetFpNow < 0);
    const bool motorBypass = bypassMotorBlock || (recTrkNow >= 0);
    const bool brakeNow = !motorBypass && transport.tapeBrakeHeld;
    const bool spinStopNow = !motorBypass && transport.spinDownStopping;
    const int32_t goalFpNow = (brakeNow || spinStopNow) ? 0 : targetFpNow;
    uint8_t effMotorMode = (uint8_t)transport.motorMode;
    if (motorBypass) {
      effMotorMode = (uint8_t)TapeMotorMode::Instant;
    } else if (brakeNow && transport.tapeBrakeFastOverride) {
      effMotorMode = (uint8_t)TapeMotorMode::Cassette65ms;
    } else if (brakeNow && effMotorMode == (uint8_t)TapeMotorMode::Instant) {
      effMotorMode = (uint8_t)TapeMotorMode::Brake450ms;
    }
    const int32_t motorStepFp = motorSlewStepPerSample(effMotorMode);
    int32_t curFp = motorBypass ? targetFpNow : transport.curSpeedFp;
    uint32_t minAbsFpBlock = 0xFFFFFFFFu;
    uint32_t maxAbsFpBlock = 0u;
    bool anySampleRan = false;

    for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
      const uint32_t at = blockStartNow + (uint32_t)i;
      const int32_t lineL = lineBufL[i];
      const int32_t lineR = lineBufR[i];
      const int32_t synL = hasFm ? fmL[i] : 0;
      const int32_t synR = hasFm ? fmR[i] : 0;

      // Monitor bus for Master Out in floating-point with -3.0 dB mix-bus headroom matching Audio Tracks 1..8
      // (no pre-FX int16 hard clamp; excludes USB In to prevent DAW feedback)
      float aChorL = 0.0f, aChorR = 0.0f;
      float aDlyL = 0.0f, aDlyR = 0.0f;
      float aVerbL = 0.0f, aVerbR = 0.0f;
      float lineMonL = (monLine && !expOut) ? (float)lineL : 0.0f;
      float lineMonR = (monLine && !expOut) ? (float)lineR : 0.0f;
      if (inFxCtx.hasAuxSend && monLine && !expOut) {
        const float inNorm = masterGain * (1.0f / 32768.0f);
        const float sL = lineMonL * inNorm;
        const float sR = lineMonR * inNorm;
        aChorL = inFxCtx.chorSend * sL;
        aChorR = inFxCtx.chorSend * sR;
        aDlyL  = inFxCtx.dlySend  * sL;
        aDlyR  = inFxCtx.dlySend  * sR;
        aVerbL = inFxCtx.verbSend * sL;
        aVerbR = inFxCtx.verbSend * sR;
        lineMonL *= inFxCtx.dryTrim;
        lineMonR *= inFxCtx.dryTrim;
      }
      if (runAnyTrackAux) {
        if (instDeferMask & 1u) {
          auxChorBufL[i] += aChorL;
          auxChorBufR[i] += aChorR;
        } else {
          auxChorBufL[i] = aChorL;
          auxChorBufR[i] = aChorR;
        }
        if (instDeferMask & 2u) {
          auxDlyBufL[i]  += aDlyL;
          auxDlyBufR[i]  += aDlyR;
        } else {
          auxDlyBufL[i]  = aDlyL;
          auxDlyBufR[i]  = aDlyR;
        }
        if (instDeferMask & 4u) {
          auxVerbBufL[i] += aVerbL;
          auxVerbBufR[i] += aVerbR;
        } else {
          auxVerbBufL[i] = aVerbL;
          auxVerbBufR[i] = aVerbR;
        }
      }
      mixBufL[i] = (lineMonL + (float)synL) * masterGain;
      mixBufR[i] = (lineMonR + (float)synR) * masterGain;
      if (recTrkNow >= 0) {
        recTrackBufL[i] = 0.0f;
        recTrackBufR[i] = 0.0f;
      }
      if (srcAudioTrkBlock >= 0) {
        srcAudioBufL[i] = 0.0f;
        srcAudioBufR[i] = 0.0f;
      }
      if (tunerAudioTrk >= 0) {
        tunerAudioMono[i] = 0;
      }
      spliceSeq[i] = 0u;

      // Handle Count-In mode: click metronome for countInRemainingBeats before starting tape
      if (tMode == TransportMode::CountIn) {
        stepCountInSample(spb, tMode, tickInBeat_, nextTickAt_);
      }

      if (tMode != TransportMode::Running) {
        tfSeq[i] = transport.tapeFrame;
        stepSeq[i] = 0xFFu;
        fracSeq[i] = 0u;
        recActSeq[i] = 0u;
      } else {
        const int32_t prevFp = curFp;
        curFp = stepMotorSpeedFp(curFp, goalFpNow, motorStepFp);
        if (spinStopNow && curFp == 0) {
          transport.spinDownDone = true;
        }
        const uint32_t absFpNow = (uint32_t)(curFp < 0 ? -curFp : curFp);
        if (absFpNow < minAbsFpBlock) minAbsFpBlock = absFpNow;
        if (absFpNow > maxAbsFpBlock) maxAbsFpBlock = absFpNow;
        if ((prevFp != 0 && curFp == 0) || pendingLoopSplice) {
          spliceSeq[i] |= 1u;
          pendingLoopSplice = false;
        }

        uint32_t tf = transport.tapeFrame;
        const bool loopOn = transport.loopEnabled && (transport.punchOutFrame > transport.punchInFrame);
        if (loopOn) {
          if (!revNow && tf >= transport.punchOutFrame) {
            tf = transport.punchInFrame;
            transport.tapeFrame = tf;
            spliceSeq[i] |= 1u;
          } else if (revNow && (tf < transport.punchInFrame || tf >= transport.punchOutFrame)) {
            tf = (transport.punchOutFrame > 0) ? (transport.punchOutFrame - 1u) : 0u;
            transport.tapeFrame = tf;
            spliceSeq[i] |= 1u;
          }
        }
        if (__builtin_expect(!revNow && tf >= MAX_REC_FRAMES, 0)) {
          // End of 666-second tape reached
          handleForwardTapeLimitStopSlow(at, tMode);
          tfSeq[i] = tf;
          stepSeq[i] = 0xFFu;
          fracSeq[i] = 0u;
          recActSeq[i] = 0u;
        } else {
          uint32_t stepFrames = 0;
          uint16_t curFrac = 0u;
          if (absFpNow > 0u) {
            curFrac = (absFpNow <= (uint32_t)SPEED_FP_DOUBLE) ? (uint16_t)transport.subFrameFp : 0u;
            uint32_t sub = transport.subFrameFp + absFpNow;
            stepFrames = sub >> 16;
            transport.subFrameFp = sub & 0xFFFFu;
            transport.subFrame = (uint8_t)(transport.subFrameFp >> 14);
            if (!revNow) {
              uint32_t maxStep = (loopOn && tf < transport.punchOutFrame)
                                     ? (transport.punchOutFrame - tf)
                                     : (MAX_REC_FRAMES - tf);
              if (stepFrames > maxStep) stepFrames = maxStep;
            } else {
              uint32_t maxStep = (loopOn && tf >= transport.punchInFrame)
                                     ? ((tf - transport.punchInFrame) + 1u)
                                     : (tf + 1u);
              if (stepFrames > maxStep) stepFrames = maxStep;
            }
          } else {
            transport.subFrameFp = 0u;
            transport.subFrame = 0u;
          }

          if (stepFrames > 0) {
            if (transport.sampleInBeat == 0) {
              onBeat();
            }
            while (tickInBeat_ < 24 && transport.sampleInBeat >= nextTickAt_) {
              if (tickInBeat_ == 12 && metronomeOn && transport.metroPulseEighths != 2) {
                fireMetroHalfBeat(1, revNow);
              }
              queueTick(blockMicros + (uint32_t)((i + AUDIO_BLOCK_SAMPLES) * usPerSample));
              tickInBeat_++;
              nextTickAt_ = (uint32_t)tickInBeat_ * spb / 24u;
            }
          }

          // Determine whether audio recording is active at this exact tapeFrame (+/-0.50x, +/-1.00x, +/-2.00x)
          const bool prevRecHere = (recTrkNow >= 0 && recording.activeInWindow);
          const bool recHere = evaluateRecordingWindowSample(recTrkNow, curFp, revNow, loopOn, tf, at);
          if (!overdubNow && recHere != prevRecHere) {
            spliceSeq[i] |= 2u;
          }
          tfSeq[i] = tf;
          stepSeq[i] = (absFpNow == 0u) ? 0xFEu : (uint8_t)stepFrames;
          fracSeq[i] = curFrac;
          recActSeq[i] = recHere ? 1u : 0u;
          anySampleRan = true;

          if (absFpNow > 0u && stepFrames > 0u) {
            if (!revNow) {
              uint32_t nextTf = tf + stepFrames;
              if (__builtin_expect(loopOn && nextTf >= transport.punchOutFrame, 0)) {
                handleForwardLoopWrapSlow(at, spb, tickInBeat_, nextTickAt_);
                pendingLoopSplice = true;
              } else {
                transport.tapeFrame = nextTf;
                uint32_t nextSib = transport.sampleInBeat + stepFrames;
                if (nextSib >= spb) {
                  uint32_t safeSpb = max(1u, spb);
                  transport.beat = transport.beat + (int32_t)(nextSib / safeSpb);
                  transport.sampleInBeat = nextSib % safeSpb;
                  if (transport.sampleInBeat > 0) {
                    onBeat();
                  }
                } else {
                  transport.sampleInBeat = nextSib;
                }
              }
            } else {
              bool wrapLoop = loopOn && (tf >= transport.punchInFrame) &&
                              (tf - transport.punchInFrame < stepFrames);
              bool hitZero = !loopOn && (tf < stepFrames);
              if (__builtin_expect(wrapLoop || hitZero, 0)) {
                handleReverseWrapOrStopSlow(wrapLoop, at, spb, tMode, tickInBeat_, nextTickAt_);
                if (wrapLoop) pendingLoopSplice = true;
              } else {
                uint32_t nextTf = tf - stepFrames;
                transport.tapeFrame = nextTf;
                uint32_t nextSib = transport.sampleInBeat + stepFrames;
                if (nextSib >= spb) {
                  uint32_t safeSpb = max(1u, spb);
                  transport.beat = max((int32_t)0, transport.beat - (int32_t)(nextSib / safeSpb));
                  transport.sampleInBeat = nextSib % safeSpb;
                  if (transport.sampleInBeat > 0) {
                    onBeat();
                  }
                } else {
                  transport.sampleInBeat = nextSib;
                }
              }
            }
          }
        }
      }
      clickBuf[i] = clickSample();
      transport.now = at + 1;
    }
    transport.curSpeedFp = curFp;

    if (anySampleRan) {
      float trL[AUDIO_BLOCK_SAMPLES];
      float trR[AUDIO_BLOCK_SAMPLES];
      const bool continuousVarispeed =
          (maxAbsFpBlock > 0u && maxAbsFpBlock <= (uint32_t)SPEED_FP_DOUBLE &&
           (minAbsFpBlock != (uint32_t)SPEED_FP_ONE || maxAbsFpBlock != (uint32_t)SPEED_FP_ONE));
      const bool scrubCap = (maxAbsFpBlock > (uint32_t)SPEED_FP_DOUBLE);
      const float decimW = varispeedDecimWeightFp(maxAbsFpBlock);
      const bool loopOnBlock = transport.loopEnabled && (transport.punchOutFrame > transport.punchInFrame);
      for (int aIdx = 0; aIdx < numActiveTracks; aIdx++) {
        const int t = activeTracks[aIdx];
        Track &tr = tracks[t];
        const bool trMono = isAudioTrackMono(t);
        const bool trLive = tr.live;
        const uint32_t recFrames = tr.recordedFrames;
        const uint32_t head = tr.head;
        uint32_t tail = tr.tail;
        uint32_t rIdx = ringReadIdx[t];
        int16_t pL0 = tr.prevRingL[0], pL1 = tr.prevRingL[1];
        int16_t pR0 = tr.prevRingR[0], pR1 = tr.prevRingR[1];
        int16_t lastPL = tr.lastPlayL, lastPR = tr.lastPlayR;
        int16_t spDL = tr.spliceDeltaL, spDR = tr.spliceDeltaR;
        uint8_t spRem = tr.spliceRem;
        const uint32_t *ring32 = tr.ring;
        const int16_t *ring16 = reinterpret_cast<const int16_t *>(ring32);

        for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
          const uint8_t stp = stepSeq[i];
          if (stp == 0xFFu) {
            trL[i] = 0.0f;
            trR[i] = 0.0f;
            lastPL = lastPR = 0;
            spRem = 0u;
            continue;
          }
          float sl = 0.0f, sr = 0.0f;
          const uint32_t tf = tfSeq[i];
          if (stp != 0xFEu && trLive && tf < recFrames) {
            int32_t avail = (int32_t)(head - tail);
            if (avail >= 1) {
              int16_t raw0L = 0, raw0R = 0;
              if (trMono) {
                raw0L = raw0R = ring16[rIdx];
              } else {
                uint32_t packed = ring32[rIdx];
                raw0L = (int16_t)(packed & 0xFFFFu);
                raw0R = (int16_t)(packed >> 16);
              }
              if (__builtin_expect(!continuousVarispeed, 1)) {
                sl = (float)raw0L;
                sr = (float)raw0R;
              } else {
                evalVarispeedTrackSample(trMono, ring32, ring16, rIdx, (uint32_t)avail,
                                         tf, recFrames, revNow, loopOnBlock, fracSeq[i], decimW,
                                         pL0, pL1, pR0, pR1, sl, sr);
              }
              if (stp > 0) {
                uint32_t ringStep = scrubCap ? min((uint32_t)stp, 2u) : (uint32_t)stp;
                uint32_t adv = min((uint32_t)avail, ringStep);
                if (adv == 1u) {
                  pL1 = pL0; pR1 = pR0;
                  pL0 = raw0L; pR0 = raw0R;
                } else if (adv >= 2u) {
                  uint32_t idxM2 = rIdx + adv - 2u;
                  if (idxM2 >= RING_FRAMES) idxM2 -= RING_FRAMES;
                  uint32_t idxM1 = idxM2 + 1u;
                  if (idxM1 >= RING_FRAMES) idxM1 = 0u;
                  if (trMono) {
                    pL1 = pR1 = ring16[idxM2];
                    pL0 = pR0 = ring16[idxM1];
                  } else {
                    uint32_t pk2 = ring32[idxM2];
                    uint32_t pk1 = ring32[idxM1];
                    pL1 = (int16_t)(pk2 & 0xFFFFu); pR1 = (int16_t)(pk2 >> 16);
                    pL0 = (int16_t)(pk1 & 0xFFFFu); pR0 = (int16_t)(pk1 >> 16);
                  }
                }
                tail += adv;
                rIdx += adv;
                if (rIdx >= RING_FRAMES) rIdx -= RING_FRAMES;
              }
            }
          } else if (stp != 0xFEu && trLive && stp > 0) {
            int32_t avail = (int32_t)(head - tail);
            if (avail >= 1) {
              uint32_t ringStep = scrubCap ? min((uint32_t)stp, 2u) : (uint32_t)stp;
              uint32_t adv = min((uint32_t)avail, ringStep);
              if (adv == 1u) {
                pL1 = pL0; pR1 = pR0;
                pL0 = 0; pR0 = 0;
              } else if (adv >= 2u) {
                pL1 = pR1 = pL0 = pR0 = 0;
              }
              tail += adv;
              rIdx += adv;
              if (rIdx >= RING_FRAMES) rIdx -= RING_FRAMES;
            }
          }

          if (t == tunerAudioTrk) {
            int32_t mSum = ((int32_t)sl + (int32_t)sr) >> 1;
            tunerAudioMono[i] = (int16_t)constrain(mSum, -32768, 32767);
          }
          if (t == recTrkNow && recActSeq[i] != 0u) {
            recTrackBufL[i] = sl;
            recTrackBufR[i] = sr;
            if (!overdubNow || autoMuteRec) {
              // Replace mode or auto-muted source (M01..PST): silence recording track audio from master mix
              sl = 0.0f;
              sr = 0.0f;
            }
          } else if (t == recTrkNow && autoMuteRec) {
            // Keep auto-muted track silent while armed/recording
            sl = 0.0f;
            sr = 0.0f;
          }

          // 32-sample (0.73 ms) micro-splice step-residual declicker on loop wraps, brake stalls, & Replace boundaries
          const uint8_t sTrig = spliceSeq[i];
          if (__builtin_expect(sTrig != 0u, 0)) {
            if ((sTrig & 1u) != 0u || ((sTrig & 2u) != 0u && t == recTrkNow)) {
              spDL = (int16_t)constrain((int32_t)lastPL - (int32_t)sl, -32767, 32767);
              spDR = (int16_t)constrain((int32_t)lastPR - (int32_t)sr, -32767, 32767);
              spRem = 32u;
            }
          }
          if (__builtin_expect(spRem > 0u, 0)) {
            sl += (float)applySpliceDeclickResidual((int32_t)spDL, spRem);
            sr += (float)applySpliceDeclickResidual((int32_t)spDR, spRem);
            spRem--;
          }
          lastPL = (int16_t)constrain((int32_t)sl, -32768, 32767);
          lastPR = (int16_t)constrain((int32_t)sr, -32768, 32767);

          trL[i] = sl;
          trR[i] = sr;
        }
        tr.tail = tail;
        tr.prevRingL[0] = pL0; tr.prevRingL[1] = pL1;
        tr.prevRingR[0] = pR0; tr.prevRingR[1] = pR1;
        tr.lastPlayL = lastPL; tr.lastPlayR = lastPR;
        tr.spliceDeltaL = spDL; tr.spliceDeltaR = spDR;
        tr.spliceRem = spRem;
        ringReadIdx[t] = rIdx;

        const uint8_t trBit = (uint8_t)(1u << t);
        if (fxCtx.insertMask & trBit) {
          processAudioTrackInsertBlock(t, !trMono, trL, trR, AUDIO_BLOCK_SAMPLES);
        }

        const float m0 = mix[t][0], m1 = mix[t][1], m2 = mix[t][2], m3 = mix[t][3];
        float c0 = tr.curMix[0], c1 = tr.curMix[1], c2 = tr.curMix[2], c3 = tr.curMix[3];
        float pkL = peakL[t], pkR = peakR[t];
        const bool hasTrAux = (fxCtx.auxSendMask & trBit) != 0u;
        const float cSend = fxCtx.chorSend[t];
        const float dSend = fxCtx.dlySend[t];
        const float vSend = fxCtx.verbSend[t];
        const float dTrim = fxCtx.dryTrim[t];
        const float normScale = masterGain * (1.0f / 32768.0f);

        for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
          if (stepSeq[i] == 0xFFu) continue;
          c0 += (m0 - c0) * GLIDE;
          c1 += (m1 - c1) * GLIDE;
          c2 += (m2 - c2) * GLIDE;
          c3 += (m3 - c3) * GLIDE;
          const float sl = trL[i];
          const float sr = trR[i];
          float ol = c0 * sl + c1 * sr;
          float orr = c2 * sl + c3 * sr;
          const float aL = fabsf(ol);
          const float aR = fabsf(orr);
          if (aL > pkL) pkL = aL;
          if (aR > pkR) pkR = aR;
          if (hasTrAux) {
            const float sL = ol * normScale;
            const float sR = orr * normScale;
            auxChorBufL[i] += cSend * sL;
            auxChorBufR[i] += cSend * sR;
            auxDlyBufL[i]  += dSend * sL;
            auxDlyBufR[i]  += dSend * sR;
            auxVerbBufL[i] += vSend * sL;
            auxVerbBufR[i] += vSend * sR;
            ol *= dTrim;
            orr *= dTrim;
          }
          if (t == srcAudioTrkBlock) {
            srcAudioBufL[i] = ol;
            srcAudioBufR[i] = orr;
          }
          mixBufL[i] += ol * masterGain;
          mixBufR[i] += orr * masterGain;
        }
        tr.curMix[0] = c0;
        tr.curMix[1] = c1;
        tr.curMix[2] = c2;
        tr.curMix[3] = c3;
        peakL[t] = pkL;
        peakR[t] = pkR;
      }
    }

    for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
      const uint32_t at = blockStartNow + (uint32_t)i;
      const int32_t lineL = lineBufL[i];
      const int32_t lineR = lineBufR[i];
      const int32_t uL = usbEffective ? (int16_t)(usbFrames[i] & 0xFFFF) : 0;
      const int32_t uR = usbEffective ? (int16_t)(usbFrames[i] >> 16) : 0;
      float mixL = mixBufL[i];
      float mixR = mixBufR[i];
      float srcAudioL = (srcAudioTrkBlock >= 0) ? srcAudioBufL[i] : 0.0f;
      float srcAudioR = (srcAudioTrkBlock >= 0) ? srcAudioBufR[i] : 0.0f;

      if (runAnyTrackAux) {
        float auxWetL = 0.0f, auxWetR = 0.0f;
        processAudioTrackAuxSample(fxCtx,
                                   auxChorBufL[i], auxChorBufR[i],
                                   auxDlyBufL[i], auxDlyBufR[i],
                                   auxVerbBufL[i], auxVerbBufR[i],
                                   auxWetL, auxWetR);
        mixL += auxWetL;
        mixR += auxWetR;
        if (srcAudioGetsAuxWet) {
          const float invMg = 1.0f / masterGain;
          srcAudioL += auxWetL * invMg;
          srcAudioR += auxWetR * invMg;
        }
      }

      const float preFxL = mixL;
      const float preFxR = mixR;
      float postFxL = 0.0f, postFxR = 0.0f;
      if (batchMasterFx) {
        mixBufL[i] = mixL;
        mixBufR[i] = mixR;
      } else {
        processMasterFx(mixL, mixR);
        mixBufL[i] = mixL;
        mixBufR[i] = mixR;
        postFxLimiter.run(mixL, mixR, postFxL, postFxR);
        limBufL[i] = postFxL;
        limBufR[i] = postFxR;

        if (tMode == TransportMode::WaitThreshold && transport.waitAudioThresh &&
            (targetSrc == AudioRecSrc::ResamplePre || targetSrc == AudioRecSrc::ResamplePost)) {
          checkResampleWaitThresholdSample(targetSrc, recTrackIsMono, recMonoIn,
                                           preFxL, preFxR, postFxL, postFxR,
                                           spb, tMode, tickInBeat_, nextTickAt_);
        }
      }

      // Capture per-track selected audio recording source (or Sampler audio-in) into inputRing
      const bool recActiveHere = (recActSeq[i] != 0u);
      const bool overdubHere = recActiveHere && overdubNow;
      if (!smpRec && targetSrc == AudioRecSrc::Off && !overdubHere) {
        inputRing[at % INPUT_FRAMES] = 0u;
      } else {
        inputRing[at % INPUT_FRAMES] = packRecordingInputSample(
            smpRec, recSampleL[i], recSampleR[i],
            targetSrc, allowRecLine, allowRecUsb,
            lineL, lineR, uL, uR,
            (capMidiTrk >= 0) ? midiCapL[i] : 0, (capMidiTrk >= 0) ? midiCapR[i] : 0,
            srcAudioL, srcAudioR, preFxL, preFxR, postFxL, postFxR,
            recTrackIsMono, recMonoIn,
            overdubHere,
            recActiveHere ? recTrackBufL[i] : 0.0f,
            recActiveHere ? recTrackBufR[i] : 0.0f);
      }
    }
  }

  if (batchMasterFx) {
    processMasterFxBlock(mixBufL, mixBufR, AUDIO_BLOCK_SAMPLES,
                         (instDeferMask & 1u) ? auxChorBufL : nullptr,
                         (instDeferMask & 1u) ? auxChorBufR : nullptr,
                         (instDeferMask & 2u) ? auxDlyBufL  : nullptr,
                         (instDeferMask & 2u) ? auxDlyBufR  : nullptr,
                         (instDeferMask & 4u) ? auxVerbBufL : nullptr,
                         (instDeferMask & 4u) ? auxVerbBufR : nullptr);
  }
  for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
    const float rawPostFxL = mixBufL[i];
    const float rawPostFxR = mixBufR[i];
    float postFxL = 0.0f, postFxR = 0.0f;
    if (batchMasterFx) {
      postFxLimiter.run(rawPostFxL, rawPostFxR, postFxL, postFxR);
    } else {
      postFxL = limBufL[i];
      postFxR = limBufR[i];
    }

    outGainNow += (outGain - outGainNow) * MASTER_GLIDE;
    meterScaleNow += (mtrScale - meterScaleNow) * MASTER_GLIDE;
    const float click = clickBuf[i] * (outGainNow * mGain);
    blockPeak = max(blockPeak, max(fabsf(postFxL), fabsf(postFxR)));
    if (expOutBlock) {
      int16_t expL = (int16_t)constrain((int32_t)postFxL, -32768, 32767);
      int16_t expR = (int16_t)constrain((int32_t)postFxR, -32768, 32767);
      inputRing[(blockStartNow + (uint32_t)i) % INPUT_FRAMES] = (uint16_t)expL | ((uint32_t)(uint16_t)expR << 16);
    }
    if (usbOutBuf) {
      int16_t *usbFrame = usbOutBuf + i * USB_OUT_CHANNELS;
      usbFrame[0] = (int16_t)constrain(postFxL, -32767.0f, 32767.0f);
      usbFrame[1] = (int16_t)constrain(postFxR, -32767.0f, 32767.0f);
    }

    float progMonL = rawPostFxL * outGainNow;
    float progMonR = rawPostFxR * outGainNow;
    if (monUsb) {
      const uint32_t upk = usbFrames[i];
      progMonL += (float)(int16_t)(upk & 0xFFFF) * outGainNow;
      progMonR += (float)(int16_t)(upk >> 16) * outGainNow;
    }
    float limOutL = 0.0f, limOutR = 0.0f;
    float limG = monLimiter.run(progMonL, progMonR, limOutL, limOutR);
    float outAbsL = min(32767.0f, fabsf(progMonL) * limG * meterScaleNow);
    float outAbsR = min(32767.0f, fabsf(progMonR) * limG * meterScaleNow);
    if (outAbsL > outPeakL) outPeakL = outAbsL;
    if (outAbsR > outPeakR) outPeakR = outAbsR;

    float dacL = limOutL + click;
    float dacR = limOutR + click;
    if (__builtin_expect(fabsf(dacL) > 30500.0f, 0)) dacL = softKneeClip(dacL, 30500.0f, 32766.0f);
    if (__builtin_expect(fabsf(dacR) > 30500.0f, 0)) dacR = softKneeClip(dacR, 30500.0f, 32766.0f);
    outL->data[i] = (int16_t)constrain(dacL, -32767.0f, 32767.0f);
    outR->data[i] = (int16_t)constrain(dacR, -32767.0f, 32767.0f);
  }

  if (tunerAudioTrk >= 0) {
    tunerPushMono16(tunerAudioMono, AUDIO_BLOCK_SAMPLES);
  }

  refPeak = max(blockPeak, refPeak * REF_FALL);
  if (outPeakL / 32768.0f > outputMeterL) outputMeterL = outPeakL / 32768.0f;
  if (outPeakR / 32768.0f > outputMeterR) outputMeterR = outPeakR / 32768.0f;

  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    Track &tr = tracks[t];
    if (peakL[t] > tr.peakL * 32768.0f) tr.peakL = peakL[t] / 32768.0f;
    if (peakR[t] > tr.peakR * 32768.0f) tr.peakR = peakR[t] / 32768.0f;
  }

  transmit(outL, 0);
  transmit(outR, 1);
  release(outL);
  release(outR);
  if (usbOutBuf) usbAudioWritten();
  if (inL) release(inL);
  if (inR) release(inR);

#if defined(ARM_DWT_CYCCNT)
  uint32_t used = ARM_DWT_CYCCNT - cyclesAt;
  loadCycles = loadCycles + used;
  loadBlocks = loadBlocks + 1;
  if (used > loadMost) loadMost = used;
#endif
}

}  // namespace looper
