# Cm7 — the language

## Runtime music types (`include/music.h`, `src/music.c`)

| Type | Size | Notes |
|---|---|---|
| `note` | 1 byte | `uint8_t` MIDI pitch, C4 = 60. `n++` = semitone up, `n += 7` = fifth up. No loudness: that belongs to the event that plays it. |
| `scale` | 4 bytes | `root`, `mode`, `kind`, `edo`. Notes are computed: `scale_degree(&s, d)` walks forever across octaves; `mode_next()` wraps (Locrian → Ionian). |
| `chord` | 10 bytes | `notes[8]` + `count` + `edo`. Root and name are **computed** from the notes, so `c.notes[1]--` turns C into Cm. Any note set gets a name (`Cmaj7sus4(b5)`, `C7(b9)`, `C/E`). |

`chord_from_scale(&s, degree, 3|4)` stacks thirds, so a progression is a list of degrees: I–vi–IV–V = `{0, 5, 3, 4}`.

Chords by name, and between tunings:

```c
chord a = make_chord("Am7");               /* A C E G, root in octave 4      */
chord b = make_chord("C7", 31);            /* tuning optional: 31-EDO C7      */
chord c = chord_to_edo(a, 31);             /* the same chord, spelled, in 31  */
chord d = chord_octave(b, -1);             /* an octave down (31 steps here)  */
```

`make_chord` reads what `chord_name` writes plus the usual spellings (`maj7 M7 Δ7`, `m min -`, `dim °`, `dim7`, `m7b5 ø`, `aug +`, `sus2 sus4`, `5 6 6/9 7 9 11 13`, `add9`, `(b9,#11)`, `no3`, `/E`). An unreadable name gives an empty chord and a message in the Output panel. Notes are spelled on the chain of fifths, so in 31-EDO a diminished seventh isn't a major sixth and C# isn't Db. `chord_to_edo` converts by spelling, not nearest pitch: a 12-EDO chord is read first (root, third, fifth…) and rebuilt interval by interval; 12-EDO can't tell C# from Db, so it picks the spelling with the fewest accidentals (Db major, C# minor). Quarter tones and other notes off the chain of fifths go to the nearest pitch. (`chord_make` is the plain-C name in `music.h`.)

## Wheels, distances and chord moves (`include/music.h`, `src/music_math.c`)

Pitch classes sit round a clock face, C at the top: the **chromatic wheel** (`WHEEL_CHROMATIC`, neighbours a step apart) or the **wheel of fifths** (`WHEEL_FIFTHS`, C G D A …, related keys side by side). There are no octaves on a wheel. The same functions work on notes and chords and in every tuning:

```c
distance(C4, G4)                    /* 5: the short way round the chromatic wheel */
distance(C4, G4, WHEEL_FIFTHS)      /* 1: neighbours                               */
distance(c, am)                     /* 2: voice leading, the least total movement  */
transpose(c, 2)                     /* exact steps, note or chord                  */
turn(C4, 1, WHEEL_FIFTHS)           /* G3: round the wheel, same register          */
mirror(c, C4, G4)                   /* C -> Cm: negative harmony in C              */
```

Plus `wheel_pos`/`wheel_note`/`wheel_way`/`wheel_size`, `interval_name` ("P5", "-m3", "A2" in 31-EDO), `chord_inversion`, `chord_lead` (`to` voiced closest to `from`), `chord_has`, `chord_common`, the neo-Riemannian `chord_P`/`chord_L`/`chord_R`, `scale_has` and `note_snap`. A note's tuning is the last argument (`distance(a, b, WHEEL_FIFTHS, 31)`); a chord carries its own, and a chord in another tuning is converted first. `distance`, `transpose`, `turn` and `mirror` are prelude macros (C11 `_Generic`), so a song can't define its own functions with those names.

## Tunings (EDO)

`edo` = equal steps per octave; `0` means 12, so zero-initialised structs are standard tuning. In a tuning the note byte counts its steps (`note++` = one step). Middle C is `edo_c4(edo)`: 60 in 12-EDO (MIDI-compatible), 124 in 31-EDO, about 256/edo octaves of range.

Scales are spelled on the chain of fifths, so one definition works everywhere: C major is 0 2 4 5 7 9 11 in 12-EDO and 0 5 10 13 18 23 28 in 31-EDO. `SCALE_EDO_ALL` gives every step. Names are spelled too (31-EDO: C, Dbb, C#, Db, …; 24-EDO uses ups: `C^4`).

```c
scale s = { .root = edo_c4(31), .kind = SCALE_MAJOR, .edo = 31 };
chord c = chord_from_scale(&s, 0, 4);   /* Cmaj7 with 31-EDO's near-pure third */
double hz = note_freq_edo(c.notes[1], 31);
```

Still to flesh out: chord names in other tunings use the nearest 12-tone reading (31-EDO's harmonic seventh C-E-G-A# reads as `C7`), and C4 is anchored at the same 261.63 Hz in every tuning.

Tests: `ctest` from the build dir, or `./build/lang/test_music`.

## The prelude (`include/cm7.h`)

Every song gets: `play(sound)`, `layer`, `rest(ticks)`, `tempo(bpm)`, `beep(note, len)`, `beep_chord`, `synth(PATCH_…, part)`, `drum_machine(KIT_…, part)`, `load_sample(path)`, `pattern("x...", KICK)`, `one_note`, `one_chord`, `chord_of(n, …)`, `make_chord(name[, edo])`, `mix`, `then`, `repeat`, plus all of `audio.h` and `music.h`.

Language extras are translated to C on the same lines (`src/source.c`): note literals `C4 F#3 Bb2` → MIDI numbers, `1b` → `BEATS(1)`, `2bars` → `BARS(2)`, `250ms` → `MS(250)`, `2s` → `SECONDS(2)`, `120bpm` → `120`.

`cm7` (`tools/cm7.c`) builds a song: `cm7 song.cm7 -o song.mp3`, `--call fn`, `--list`, `--emit-c`.

## Program structure

A song is a C-style program. `main()` takes no arguments (nothing to pass to an mp3); it plays sections in order. Sections, instruments and effects are ordinary functions, and they compose:

```c
sound chorus(void) {
    return mix(drums(true),
               pump(reverb(synth(&supersaw, chords()), 0.6, 2.2, 0.5, 0.25), BEATS(1), 0.65, 0.28));
}

void main() {
    play(intro());
    play(verse());
    play(chorus());
}
```

Two kinds of value flow through it:
- **`part`**: notes over time (melody, chords, drum pattern). Plain data.
- **`sound`**: rendered stereo audio. Synths turn parts into sounds; samples load as sounds; every effect takes a sound and returns one.

A sound has a musical `length` and may ring longer (`frames`, for reverb/release tails), so `play()` steps by the length and tails overlap the next section.

Until the interpreter exists, `demo/demo_song.c` is a full song written in exactly this shape in C (`./build/lang/demo_song` writes `demo_song.wav` + `.mp3`).

## Sound engine (`include/audio.h`)

| Piece | What it is |
|---|---|
| Synth | 2 oscillators (saw/square/triangle/sine/noise, up to 7-voice unison with stereo spread), sub, noise, FM, drift, glide. **2× oversampled** with PolyBLEP/BLAMP oscillators and a half-band decimator. Filters: zero-delay-feedback 24 dB **ladder** with saturating feedback (self-oscillates cleanly) and a 12 dB SVF (LP/BP/HP). Analog-style envelopes, LFO to pitch/filter/PWM. |
| Presets | supersaw, warm pad, acid bass, sub bass, reese, pluck, lead, FM keys, brass. |
| Drum synth | kick, snare, clap, closed/open hat, toms, rim, crash; kits 808 / punchy / lo-fi. `part_pattern(&p, "x...x...", KICK, ...)`. |
| Sampler | WAV loading built in (8–32-bit, float, any rate); mp3/flac/ogg via ffmpeg. Windowed-sinc (Kaiser, 32-tap) pitching with anti-alias filtering when pitched up. Loops, envelopes. |
| Chopper | `sound_chop` (equal slices) and `sound_chop_onsets` (at the hits); `sampler_slices` plays slice *n* from note base+*n*, MPC-style. |
| Effects | FDN reverb (8 lines, Hadamard, modulated), ping-pong delay (tempo-synced), chorus, ADAA tanh drive, RBJ EQ, compressor (soft knee), sidechain pump, true-peak look-ahead limiter. |
| Export | `.wav` 24-bit dithered natively; `.mp3` (320k) `.flac` `.ogg` `.opus` `.m4a` via ffmpeg. Songs are mastered to −1 dBTP. |

Measured (tests): saw/square aliasing −56 dB at A7 and −61 dB at A5 (total inharmonic energy below 18 kHz), triangle −84/−101 dB; all filters stable at full resonance and drive.

## Planned
- interpreter: parses the language into these calls; runs code live in C-omposer
- compiler / CLI: `<name> song.<ext> -o song.mp3`, renders to an audio file
- live playback (needs an audio output library: ALSA/PipeWire dev headers aren't installed yet)
- higher-order (4-point) BLEP for even lower aliasing; wavetable oscillators
- microtonal chord naming; per-note detune (`mnote`) if wanted

`sketch.c` is the original data-type sketch. The editor's syntax tables are in `editor/src/language.c` for now.
