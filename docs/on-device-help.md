GLOBAL | TUNER | TRANSPORT | AUDIO | MIDI | INSTRUMENT | CHORD/NOTE INPUT | PIANO ROLL EDITOR | MASTER

GLOBAL
- SHIFT+U/D/L/R - navigate through pages
- EDIT+U/D/L/R - change value
- tap EDIT - when on a toggle button toggles on/off
- OPT+EDIT - resets value to default or off
- PLAY - start/stop playback
- SHIFT+PLAY - cycle playhead: zero, punch/loop start, end
- OPT+U/D - navigate and snap playhead by beat
- OPT+L/R - navigate playhead by milliseconds
- (SHIFT+)OPT - cancel action, exit page
- SHIFT+L - cancel action, exit page
- U+D+L+R - opens context help

TUNER
- [see also pg1 GLOBAL help]
- in A4 REF box:
  - SHIFT+EDIT - uses SOURCE audio to set new reference pitch
  - OPT+EDIT - reset back to 440 Hz

TRANSPORT
- [see also pg1 GLOBAL help]
- SHIFT+U/D - when on AUDIO and MIDI pages first navigates cursor through main page area
- tap EDIT - 4+ taps on BPM to set to tap tempo
- 2xOPT - when on BPM/MET/CNT toggles between this and punch/loop times
- SHIFT+EDIT - on record button toggles punch in
- OPT+U/D/L/R - on punch/loop times scrubs playhead, then SHIFT+EDIT to set IN/OUT point
- SHIFT+EDIT - on << and >> buttons to seek playhead to punch/loop in and out points
- SHIFT+EDIT - on play button cycles speed mode (RATIO 0.25x, SEMI +/-12st, FINE +/-50c)
- EDIT+U/D - on play button flips forward and reverse direction
- EDIT+L/R - on play button changes speed/pitch (armed rec supports +/-0.5x, +/-1.0x, +/-2.0x)
- OPT+EDIT - on play button resets to 1.0x fwrd playback
- Bar/Beat punch/loop windows rescale automatically with BPM (set TIME SIGNATURE, VARISPEED LINK, and TAPE MOTOR in Song Settings)

AUDIO
- [see also pg1 GLOBAL help]
- SHIFT+U/D - navigates cursor first to top and bottom transport bars before moving pages
- 2xOPT - change timeline zoom (except when noted)
- 2xOPT - on VOL/BAL cycles through track FX
  - tap EDIT - on DFB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)
  - tap EDIT - on TAP cycles tape oxide mode (CHROME, WORN 4-TRK, STUDIO)
- 2xSHIFT - invoke CHORD/NOTE input tool (defaults to 6-DUB tape dub macros)
- SHIFT+EDIT - on track header box will toggle punch recording on/off
- on VOL box:
  - EDIT - toggle track SOLO on/off
  - SHIFT+EDIT - toggle track MUTED on/off
- on track waveform box:
  - EDIT - toggle arm recording on/off
  - SHIFT+EDIT - toggle punch+arm recording on/off
  - OPT+EDIT - undo/redo last audio pass or clear track
  - SHIFT+OPT - start track editor selection. then:
    - OPT - toggle between defining start/end points
    - when selecting start/end - use cursor in top timeline bar to define point
    - when selecting start/end - OPT+U/D/L/R can be used for ms and beat adjustment
    - when selecting start/end - SHIFT+EDIT set highlight region to match punch/loop window
    - then SHIFT+OPT to confirm region and open track edit options
    - OPT - at any point after this cancels operation
    - QUANTIZE - opens live-audition modal (GRID, STRENGTH, SWING)
    - BOUNCE TO SAMPLER - bounces/slices region (1, 4, 8, 16 keys) directly to Sampler
    - if COPY/CUT chosen:
      - use EDIT to select destination track
      - then define start point
      - then EDIT again to confirm

MIDI
- [see also pg1 GLOBAL help]
- SHIFT+U/D - navigates cursor first to top and bottom transport bars before moving pages
- 2xOPT - change timeline zoom (except when noted)
- 2xEDIT - on track waveform to invoke piano roll editor
- 2xSHIFT - invoke CHORD/NOTE input tool
- SHIFT+EDIT - on track header box will toggle punch recording on/off
- on IN box:
  - EDIT - toggle track SOLO on/off
  - SHIFT+EDIT - toggle track MUTED on/off
- on track waveform box:
  - EDIT - toggle arm recording on/off
  - SHIFT+EDIT - toggle punch+arm recording on/off
  - SHIFT+OPT - start track editor selection. then:
    - OPT - toggle between defining start/end points
    - when selecting start/end - use cursor in top timeline bar to define point
    - when selecting start/end - OPT+U/D/L/R can be used for ms and beat adjustment
    - when selecting start/end - SHIFT+EDIT set highlight region to match punch/loop window
    - then SHIFT+OPT to confirm region and open track edit options
    - OPT - at any point after this cancels operation
    - QUANTIZE - opens live-audition modal (GRID, STRENGTH, SWING)
    - -> SMPLR - bounces/slices MIDI region (1, 4, 8, 16 keys) directly to Sampler
    - if COPY/CUT chosen:
      - use EDIT to select destination track
      - then define start point
      - then EDIT again to confirm

INSTRUMENT
- [see also pg1 GLOBAL help]
- SHIFT+R/L - flip between instrument MIDI learn assignments and edit views
- 2xSHIFT - invoke CHORD/NOTE input tool
- Currently available instruments:
  - 2-OP FM
  - PHASE DIST
  - SAMPLER
    - keys C2..B5 (C4 = 60); SHIFT+EDIT on key for CHOKE groups (OFF, 1..4)
  - NOISE TEXTURE DRONE
  - SOUNDFONT
- tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4)

CHORD/NOTE INPUT
- [see also pg1 GLOBAL help]
- 2xSHIFT - toggle between PLAY and SETUP views
- COMPASS mode: maps keys combo to all 7 chord degrees
- 6-CHORD mode: maps keys to chord degrees
- 6-NOTE mode: maps keys to scale notes
- 6-SMPLR mode: maps keys to sampler instr
- 6-DUB mode: momentary tape dub macros (L:stutter, U:dub dly, R:verb wash, D:flutter, OPT:radio EQ, EDT:brake; SHIFT:intense)
- COMPASS, 6-CHORD play modes:
  - hold SHIFT - common borrowed chords from parallel keys
  - PLAY+U/D - changes chord voicings
  - PLAY+L/R - changes chord inversions and turn off v.lead
  - PLAY+OPT - turns on v.lead and resets v.lead back to home position

PIANO ROLL EDITOR
- [see also pg1 GLOBAL help]
- U/D/L/R - navigate cursor across grid
- EDIT - start note placement
  - L/R - change note length (hold SHIFT for larger adjustments)
  - U/D - change note pitch
  - SHIFT+U/D - change note velocity
  - EDIT again to confirm note placement
- if cursor on existing note:
  - EDIT - allow changing note length and pitch
  - OPT+EDIT - delete note
  - SHIFT+EDIT - add note to multiselection
    - EDIT+U/D/L/R - change all notes pitch and position
- OPT+U/D - cycle through chord degrees
- OPT+L - toggle bass note on/off
- OPT+R - toggle extended note on/off
- PLAY+U/D - cycle through chord voicings
- PLAY+L/R - cycle through chord inversions
- 2xSHIFT - open top quick bar
  - STP supports straight and triplet grids (1/16T, 1/8T, 1/4T)
- if cursor on empty space:
  - OPT+EDIT - reset all chord/voicings to single note entry

MASTER
- [see also pg1 GLOBAL help]
- 2xOPT - in track columns toggles between AUDIO and MIDI tracks
- on track VOL / IN box:
  - EDIT - toggle track SOLO on/off
  - SHIFT+EDIT - toggle track MUTED on/off
- EDIT+L/R - in the M and S boxes will toggle all tracks in the direction pressed
- 2xOPT - in bottom FX/EQ row will toggle between FX/EQ
- tap EDIT - on D.FB cycles tempo-synced Delay (FREE, 1/16, 1/8T, 1/8, 1/8D, 1/4); OPT+EDIT resets % then FREE
- tap EDIT - on TAPE cycles oxide mode (CHROME, WORN 4-TRK, STUDIO); OPT+EDIT resets % then CHROME
- 2xSHIFT - invoke 6-DUB momentary tape dub macros
