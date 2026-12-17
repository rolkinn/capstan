GLOBAL | TUNER | TRANSPORT | AUDIO | MIDI | INSTRUMENT | CHORD/NOTE INPUT | PIANO ROLL EDITOR | MASTER

GLOBAL
- SHIFT+U/D/L/R - navigate through pages
- EDIT+U/D/L/R - change value
- tap EDIT - when on a toggle button toggles on/off
- OPT+EDIT - resets value to default or off
- PLAY - start/stop playback
- SHIFT+PLAY - cycle playhead: zero, punch/loop start, punch/loop end, song end
- OPT+U/D - navigate and snap playhead by beat
- OPT+L/R - navigate playhead by milliseconds
- (SHIFT+)OPT - cancel action, exit page
- SHIFT+L - cancel action, exit page
- U+D+L+R - opens context help

TUNER
- [see also pg1 GLOBAL help]
- SOURCE box: select LINE IN, USB IN, TRACK 1..8, or MASTER OUT
- A4 REF box (400..480 Hz, C4 = 60): tunes Tuner and all internal instruments for the song
  - EDIT+L/R - adjust by 0.1 Hz (EDIT+U/D by 1.0 Hz)
  - OPT+EDIT - reset back to 440.0 Hz
- SHIFT+EDIT - match A4 REF to locked SOURCE audio pitch
- LIVE/MUTE box: tap EDIT to mute output for silent tuning

TRANSPORT
- [see also pg1 GLOBAL help]
- SHIFT+U/D - on AUDIO and MIDI pages moves between top transport area and tracks before changing pages (U/D moves within top area)
- top time/bar row: EDIT+U/D/L/R steps field, SHIFT+EDIT seeks IN/OUT, OPT+EDIT zeroes/snaps field
- tap EDIT - 4+ taps on BPM sets tap tempo
- 2xOPT - on IN/OUT or BPM/MET/CIN row toggles between punch/loop IN/OUT and BPM/MET/CIN
  - tap OPT - on IN/OUT toggles Time vs Bar.Beat display (Bar.Beat windows rescale with BPM)
  - OPT+U/D/L/R - scrubs playhead, then SHIFT+EDIT sets IN or OUT to playhead
- on record button: EDIT arms last track, SHIFT+EDIT toggles punch, OPT+EDIT disarms all
- on << and >> buttons: hold EDIT scrubs ms, tap OPT steps 1/32 bar, SHIFT+EDIT seeks IN/OUT
- on play button:
  - SHIFT+EDIT - cycle speed mode (RATIO 0.25x, SEMI +/-12st, FINE +/-50c)
  - EDIT+U/D - set forward (U) or reverse (D) direction
  - EDIT+L/R - change speed/pitch (armed rec supports +/-0.5x, +/-1.0x, +/-2.0x)
  - OPT+EDIT - reset to 1.00x forward RATIO playback

AUDIO
- [see also pg1 GLOBAL help]
- SHIFT+U/D - navigates cursor between tracks and top transport area (or down to MASTER)
- 2xOPT - change timeline zoom (except on VOL/BAL and info strip)
- 2xOPT - on VOL/BAL cycles track FX (DRV/CHR, DLY/DFB, RVB/TAP, COMP)
  - tap EDIT - on DFB (subdiv) cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)
  - tap EDIT - on TAP (WRN/STD) cycles tape oxide mode (CHROME, WORN 4-TRK, STUDIO)
  - OPT+EDIT - on DFB or TAP resets % to OFF, then resets FREE or CHROME
- 2xSHIFT - invoke CHORD/NOTE input tool (defaults to 6-DUB tape dub macros)
- on track header (01..08): EDIT cycles arm/overdub (and mono L/R/LR on 05..08), SHIFT+EDIT toggles punch
- on SRC / TRG boxes: select input/stem/bus source and threshold auto-start
- on VOL / BAL(PAN) boxes:
  - EDIT on VOL - toggle SOLO (SHIFT+EDIT toggles MUTED)
  - EDIT on BAL/PAN - center balance/pan
- on track waveform box:
  - EDIT - cycle arm/overdub (and mono L/R/LR on 05..08); SHIFT+EDIT cycles with punch on
  - OPT+EDIT - UNDO/REDO last recording pass, CLEAR track, or quick seek/punch/loop
  - SHIFT+OPT - start track editor selection, then:
    - OPT - toggle start/end point (use top bar, OPT+U/D/L/R, or SHIFT+EDIT to match punch/loop)
    - SHIFT+OPT - confirm region and open edit menu (OPT cancels)
    - REV / CLR / CROP / TRIM and EXPORT / LOAD AUDIO CLIP (PLAY previews WAV)
    - BOUNCE TO SAMPLER - bounces/chops region (1, 4, 8, 16 keys, DRY/WET/MIX) to Sampler
    - if COPY/CUT chosen: EDIT picks destination track, set start point, EDIT opens PASTE / PASTE REV

MIDI
- [see also pg1 GLOBAL help]
- SHIFT+U/D - navigates cursor between tracks and top transport area (or down to MASTER)
- 2xOPT - change timeline zoom (except on info strip)
- 2xEDIT - on track waveform to open piano roll editor
- 2xSHIFT - invoke CHORD/NOTE input tool
- on track header (01..08): EDIT cycles arm/overdub, SHIFT+EDIT toggles punch
- on TRG box: EDIT toggles MIDI note-triggered recording start
- on IN / OUT boxes:
  - EDIT on IN - toggle SOLO (SHIFT+EDIT toggles MUTED)
  - EDIT on OUT - cycle OFF, C01..C16, I01..I08 (SHIFT+EDIT on I01..I08 jumps to Instrument)
- on track waveform box:
  - EDIT - cycle arm/overdub; SHIFT+EDIT cycles with punch on
  - OPT+EDIT - CLEAR (ALL, NOTES, CC/PB) or quick seek/punch/loop
  - SHIFT+OPT - start track editor selection, then:
    - OPT - toggle start/end point (use top bar, OPT+U/D/L/R, or SHIFT+EDIT to match punch/loop)
    - SHIFT+OPT - confirm region and open edit menu (OPT cancels)
    - QUANTIZE - live-audition modal (GRID w/ 1/8T & 1/16T, STRENGTH, SWING)
    - GENERATE / MUTATE / HUMANIZE - live loop audition (PLAY), SEED/REROLL/APPLY (OPT restores)
    - CROP / TRIM, CLR (NOTES, CC/PB, ALL), EXPORT / LOAD MIDI CLIP (.mid)
    - BOUNCE TO SAMPLER - renders/chops MIDI region (1, 4, 8, 16 keys) directly to Sampler
    - if COPY/CUT chosen: EDIT picks destination track, set start point, EDIT confirms PASTE

INSTRUMENT
- [see also pg1 GLOBAL help]
- SHIFT+R/L - flip between instrument MIDI learn assignments and edit views
- 2xSHIFT - invoke CHORD/NOTE input tool
- on LOAD button: hold OPT (INIT?), then OPT+EDIT resets instrument
- Currently available instruments:
  - 2-OP FM
  - PHASE DIST
  - SAMPLER
    - keys C2..B5 (C4 = 60), SHIFT+EDIT on key for CHOKE groups (OFF, 1..4)
  - NOISE TEXTURE DRONE
  - SOUNDFONT
- FILTER section: LP/HP type, CUT (0 closed..100 open), and RES (0..100)
- tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)

CHORD/NOTE INPUT
- [see also pg1 GLOBAL help]
- 2xSHIFT - toggle between PLAY and SETUP views
- COMPASS mode: maps keys combo to all 7 chord degrees
- 6-CHORD mode: maps keys to chord degrees
- 6-NOTE mode: maps keys to scale notes
- 6-SMPLR mode: maps keys to sampler instr
- 6-DUB mode: tape dub macros (L:stutter, U:delay, R:wash, D:distort, OPT:radio, EDT:brake, SHIFT:intense)
- COMPASS, 6-CHORD play modes:
  - hold SHIFT - common borrowed chords from parallel keys
  - PLAY+U/D - changes chord voicings
  - PLAY+L/R - changes chord inversions and turn off v.lead
  - PLAY+OPT - turns on v.lead and resets v.lead back to home position

PIANO ROLL EDITOR
- [see also pg1 GLOBAL help]
- SHIFT+OPT - close piano roll editor
- U/D/L/R - move cursor (SHIFT+L/R jumps beat/bar, SHIFT+U/D jumps 5 semitones, 2xOPT zooms)
- EDIT - start note/chord placement (or 1-press stamp & advance when STP is active)
  - L/R - change length (hold SHIFT for beat steps), U/D - pitch, SHIFT+U/D - velocity
  - EDIT confirms placement, OPT+EDIT cancels and restores note
- if cursor on existing note:
  - EDIT - pick up to resize/re-pitch, OPT+EDIT - delete note
  - SHIFT+EDIT - toggle note in multiselection
    - EDIT+U/D/L/R moves selection, SHIFT+EDIT on empty space pastes copy, OPT+EDIT deletes selection, tap OPT clears selection
- OPT+U/D - step cursor in-scale, OPT+L - toggle bass note, OPT+R - toggle extended note
- PLAY+U/D - cycle chord voicings, PLAY+L/R - cycle chord inversions
- 2xSHIFT - toggle top quick bar (KEY, SCALE, CHD, STP):
  - STP supports OFF, straight, and triplet grids (1/16T, 1/8T, 1/4T) plus external MIDI step input
- on empty space (no selection): OPT+EDIT resets chord/voicing to single-note entry
- top MSG row (above G9):
  - EDIT - open MIDI message overlay (SHIFT+EDIT sends row), OPT+EDIT - clear cell

MASTER
- [see also pg1 GLOBAL help]
- 2xOPT - in track columns toggles between AUDIO and MIDI tracks
- on track VOL / IN box:
  - EDIT - toggle track SOLO on/off
  - SHIFT+EDIT - toggle track MUTED on/off
- EDIT+L/R - in the M and S boxes will toggle all tracks in the direction pressed
- 2xOPT - in bottom FX/EQ row will toggle between FX/EQ
- SHIFT+EDIT - in bottom FX/EQ row bypasses all Master FX or EQ
- tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4), OPT+EDIT resets % then FREE
- tap EDIT - on TAPE cycles oxide mode (CHROME, WORN 4-TRK, STUDIO), OPT+EDIT resets % then CHROME
- 2xSHIFT - invoke 6-DUB momentary tape dub macros
