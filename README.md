# Capstan: audio & MIDI tape recorder firmware for M8

**Capstan** is a tape-style 8-track audio recorder, 8-track MIDI sequencer & recorder, and multi-engine synthesizer & sampler firmware for the M8 Model:01 and M8 Model:02 [^1].

### Get the latest release here: https://github.com/rolkinn/capstan/releases

> [!TIP]
> On-device help:  
> Press `UP+DOWN+LEFT+RIGHT` anywhere to show context specific help page and controls
>   
> Video tutorials coming soon

## 1. Installing Firmware

Release builds provide two firmware images:
- `M8_Capstan_vX.Y_Model01.hex` — for M8 Model:01
- `M8_Capstan_vX.Y_Model02.hex` — for M8 Model:02

To flash onto your M8:
> 1. Install [TyUploader](https://github.com/Koromix/tytools/releases) if not already installed.
> 2. Connect your M8 to your computer over USB.
> 3. Open **TyUploader**, and ensure your device is selected in the dropdown.
> 4. Click Upload and choose the Capstan .hex file matching your hardware model (`Model01` or `Model02`).
>  
> Notes:
> - On first boot, Capstan automatically creates the `/Capstan` directory structure on the SD card without modifying any other folders/files on the card.
> - If coming from a different firmware, you may need to press the M8's reset button on the back. If TyUploader doesn't upload the Capstan .hex, use the reset button first then try again.
> - To revert back to a different firmware, simply use TyUploader again and choose the firmware you want to install.

## 2. Main Features

### 8-Track Audio linear tape recorder
- 4 Stereo (`A1`–`A4`) + 4 Mono (`A5`–`A8`) Audio Tracks: Up to **666 seconds** (11 minutes, 6 seconds) per track of uncompressed 44.1 kHz 16-bit audio streamed directly to and from the SD card.
- Record, Overdub, per-track & Master Resampling
- Track Editing
- Variable Tape Speed & Reverse Playback
- Punch-In/Out recording & Looping

### 8-Track MIDI player and linear recorder
- 8 MIDI Tracks (`M1`–`M8`): `480 PPQN` `Note On/Off`, `Velocity`, `Control Change (CC)`, and `Pitch Bend`.
- MIDI Routing
- Piano Roll Editor
- On-device chord input: music theory helpers for scale degrees, chord progressions, voicings, inversions, and parallel key borrowed chords
- Track Editing & Standard `.mid` MIDI File support

### 8-Slot Multi-Engine Synthesizer & Sampler
- 32-voice shared global polyphony (up to 8 voices per instrument) with per-instrument controls and FX.
- Current instruments include:
  - 2-op FM synth
  - Phase Distortion synth
  - Noise Texture Drone synth
  - Sampler: 48 sample keys (`C3`–`B6`) per sampler instance, with live audio-input sample recording.
  - Soundfont sf2 player

### Master Mixing, Effects, MIDI Mapping, & USB Connectivity
- Master Page Track Control
- Master Page FX & EQ chain: `Chorus -> Delay -> Reverb -> Tape Saturator -> Compressor -> 3-Band Parametric EQ` (`LOW` `20–250 Hz`, `MID` `250 Hz–4.0 kHz`, `HIGH` `4.0–20.0 kHz`, `-24.0..+12.0 dB`).
- MIDI CC mapping with learn assignment for transport control, audio/midi/master track mixing, navigation, & per-instrument controls.
- Composite USB Device: USB Audio, USB MIDI, USB Serial, and USB Mass Storage Drive mode.
  - 2-channel stereo output: Master L/R
  - 2-channel stereo input

## 3. Navigation & Core Controls

Global controls:
```
- SHIFT+U/D/L/R   - navigate through pages
- EDIT+U/D/L/R    - change value
- tap EDIT        - when on a toggle button toggles on/off
- OPT+EDIT        - resets value to default or off
- PLAY            - start/stop playback
- SHIFT+PLAY      - cycle playhead: zero, punch/loop start, end
- OPT+U/D         - navigate and snap playhead by beat
- OPT+L/R         - navigate playhead by milliseconds
- (SHIFT+)OPT     - cancel action, exit page
- SHIFT+L         - cancel action, exit page
```

> [!TIP]
> On-device help:  
> Press `UP+DOWN+LEFT+RIGHT` anywhere to show context specific help page and controls  
> these are also available to read here: [`docs/on-device-help.md`](docs/on-device-help.md)

## 4. SD Card Directory Structure

Capstan stores all system settings, songs, playlists, and presets inside `/Capstan`:

```text
/Capstan/
├── SYSTEM.DAT                        # Brightness, Metronome Vol, Last Song, Global MIDI CC Map
├── MIDI_MAPS/
│   └── <PRESET>.mmap                 # Saved Global MIDI CC mapping presets
├── PLAYLISTS/
│   └── <PLAYLIST>.plst               # Ordered song setlists for album-style playback
├── INSTRUMENT_PRESETS/
│   └── <PRESET>.FMI                  # Global instrument patches
├── SAMPLES/
│   └── *.wav                         # User WAV samples & audio clips
├── SOUNDFONTS/
│   └── *.sf2                         # SoundFont .sf2 files
└── SONGS/
    └── <SONG_NAME>/
        ├── SONG.DAT                  # Tempo, Punch/Loop window, Master FX, 8-track mixer settings
        ├── MIDI.DAT                  # 8-track MIDI sequence events & routing
        ├── INST.DAT                  # Instrument settings, sampler key maps, & per-inst MIDI maps
        ├── <SONG_NAME>.wav           # Exported Master stereo mixdown (from Song Settings -> EXPORT)
        ├── AUDIO/
        │   ├── TRACK1.WAV-TRACK4.WAV  # 44.1 kHz 16-bit Stereo track recordings
        │   └── TRACK5.WAV-TRACK8.WAV  # 44.1 kHz 16-bit Mono track recordings
        ├── MIDI_MSGS/
        │   └── *.mmsg                # MIDI Message Sender presets
        ├── MIDI/
        │   └── *.mid                 # Exported Standard MIDI Files
        ├── INSTRUMENTS/
        │   └── *.FMI                 # Song-local instrument presets
        └── SAMPLES/
            └── *.WAV                 # Recorded sampler audio files
```

## 5. Building from Source

### Prerequisites
```
- Python 3.9+
- Arduino CLI (arduino-cli in PATH, ARDUINO_CLI environment variable, or installed via Arduino IDE 2.x)
- Teensyduino 1.62.0 board package (teensy:avr) installed in Arduino CLI
```

### Build Commands
The [`build_all.py`](build_all.py) script automatically applies the composite USB Teensy core patch from [`tools/teensy_msc/patch.py`](tools/teensy_msc/patch.py), compiles both hardware targets, and runs the automated verification suite ([`tools/recorder_sim/verify_firmware.py`](tools/recorder_sim/verify_firmware.py)):

```bash
# Build and verify both Model:01 and Model:02 (.hex files written to build/)
python build_all.py

# Build a single target
python build_all.py model01
python build_all.py model02

# Package a versioned release bundle (.hex files and SHA256SUMS.txt in dist/)
python build_all.py --release

# Build with runtime Serial diagnostics and freeze watchdog enabled (CAPSTAN_DEBUG=1)
python build_all.py --debug
```

See [`docs/architecture.md`](docs/architecture.md) and [`docs/HARDWARE.md`](docs/HARDWARE.md) for detailed software architecture and hardware reference documentation.

---

## Shoutouts:
- [minusro's](https://github.com/minusro ) work done with their [L7 looping firmware](https://github.com/minusro/L7).
- Silen Audio's [Infinite Flow](https://www.silen.software/products/infinite-flow) software synth.

[^1]: This project is not supported by or endorsed in any way by [Dirtywave](https://dirtywave.com/).  
There is no warranty or guarantees of support of any kind.  
There is always some risk of unforeseen bugs or unintended results (however unlikely), so please use caution and understanding when installing this and other custom firmware projects.
