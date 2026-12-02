# Cm7 reference: every type and function, and the music behind it

Everything here is in every program (the prelude, `lang/lib/prelude.cm7`);
there's nothing to include. Each section is one area of music, and each
entry says what the function does and what it means musically.

How to read the signatures: `uint8_t edo = 0` means the argument may be
left out (0 = ordinary 12-tone tuning). `float32` is a float stored in 32
bits; you can pass any number.

**Contents**
1. [Types](#1-types)
2. [Notes and pitch](#2-notes-and-pitch)
3. [Tunings and microtonality](#3-tunings-edo-and-microtonality)
4. [Intervals](#4-intervals)
5. [Scales and modes](#5-scales-and-modes)
6. [Chords: building and naming](#6-chords-building-and-naming)
7. [Chords: quality](#7-chords-changing-quality)
8. [Chords: voicing](#8-chords-voicing)
9. [Chords: movement and transformation](#9-chords-movement-and-transformation)
10. [Just intonation and microtonal chords](#10-just-intonation-and-microtonal-chords)
11. [The wheels: chromatic circle and circle of fifths](#11-the-wheels-chromatic-circle-and-circle-of-fifths)
12. [Time, tempo and durations](#12-time-tempo-and-durations)
13. [Parts: notes over time](#13-parts-notes-over-time)
14. [Making sound: instruments](#14-making-sound-instruments)
15. [The synth and its patches](#15-the-synth-and-its-patches)
16. [Drums](#16-drums)
17. [Editing sounds](#17-editing-sounds)
18. [Effects](#18-effects)
19. [The song: arrangement](#19-the-song-arrangement)
20. [Writing your own instruments: voices](#20-writing-your-own-instruments-voices)
21. [Maths, random numbers, printing](#21-maths-random-numbers-printing)
22. [Operators](#22-operators)
23. [Constants](#23-constants)

---

## 1. Types

### Music types

| Type | What it is | Music theory |
|---|---|---|
| `note` | One pitch, a byte. In 12-tone tuning it's the MIDI number: `C4` = 60, `A4` = 69. `n + 7` is a fifth up. | A pitch: letter, accidental and octave. Middle C is `C4`. |
| `chord` | Up to 8 notes and their tuning: `c.notes[i]`, `c.count`, `c.edo`. Lowest note first. | A chord, voiced: which notes and in which octaves. The lowest note is the bass. |
| `scale` | `{ root, mode, kind, edo }`. The notes are worked out, not stored. | A key or mode: a tonic (`root`), a family (`kind`: major, harmonic minor ...) and a rotation of it (`mode`: dorian, phrygian ...). |
| `duration` | Beats plus seconds: `1b + 250ms`. Turned into time where it's used, at the tempo then. | Note values (beats, bars) and absolute time (ms, s). |
| `part` | Notes over time: `p.events[i]`, `p.count`, `p.length` (ticks). | A phrase, riff or track of MIDI-like notes: pitch, start, length, velocity. |
| `sound` | Stereo audio: `s.length`, `s.frames`, `s.l[i]`, `s.r[i]`. Made lazily: it renders when it's played (see `docs/STREAMING.md`). | Recorded or synthesised audio: a stem, a section, a whole song. |
| `note_event` | `{ start, length, pitch, velocity, edo }` | One note in a part, like a MIDI note-on/off pair. |

### Enums

| Enum | Values | Music theory |
|---|---|---|
| `scale_kind` | `SCALE_MAJOR` `SCALE_HARMONIC_MINOR` `SCALE_MELODIC_MINOR` `SCALE_PENTATONIC` `SCALE_BLUES` `SCALE_WHOLE_TONE` `SCALE_CHROMATIC` `SCALE_EDO_ALL` | The scale's family. `SCALE_MAJOR` holds all 7 church modes; `SCALE_EDO_ALL` is every step of a tuning (31 notes in 31-EDO). |
| `mode` | `IONIAN` `DORIAN` `PHRYGIAN` `LYDIAN` `MIXOLYDIAN` `AEOLIAN` `LOCRIAN`, `MAJOR` (= ionian), `MINOR` (= aeolian) | Which degree of the family the scale starts on. Other families use the same numbers: mode 4 of pentatonic is minor pentatonic. |
| `wheel` | `WHEEL_CHROMATIC` `WHEEL_FIFTHS` | The chromatic circle (neighbours a semitone apart) or the circle of fifths (neighbours a fifth apart, related keys side by side). |
| `waveform` | `WAVE_SAW` `WAVE_SQUARE` `WAVE_TRIANGLE` `WAVE_SINE` `WAVE_NOISE` | Oscillator shapes: bright and buzzy (saw), hollow (square), soft (triangle), pure (sine). |
| `filter_kind` | `FILTER_OFF` `FILTER_LADDER` `FILTER_LOWPASS` `FILTER_BANDPASS` `FILTER_HIGHPASS` | Subtractive synthesis filters; the ladder is the classic 24 dB/oct analog sound. |
| `patch_preset` | `PATCH_SUPERSAW` `PATCH_WARM_PAD` `PATCH_ACID_BASS` `PATCH_SUB_BASS` `PATCH_REESE` `PATCH_PLUCK` `PATCH_LEAD` `PATCH_FM_KEYS` `PATCH_BRASS` | Ready-made synth sounds (see [15](#15-the-synth-and-its-patches)). |
| `drum` | `KICK` `RIM` `SNARE` `CLAP` `HAT` `OPEN_HAT` `TOM_LOW` `TOM_HIGH` `CRASH` | General MIDI drum notes: put them in a part to trigger drums. |
| `kit_preset` | `KIT_808` `KIT_PUNCHY` `KIT_LOFI` | Drum machine kits. |
| `eq_kind` | `EQ_LOWPASS` `EQ_HIGHPASS` `EQ_BANDPASS` `EQ_NOTCH` `EQ_PEAK` `EQ_LOWSHELF` `EQ_HIGHSHELF` | Equaliser band shapes, as on a mixing desk. |

### Sound design types

| Type | Fields | |
|---|---|---|
| `synth_patch` | two `osc_params`, `sub`, `noise`, `fm`, `fm_env`, `filter`, `cutoff`, `resonance`, `drive`, `key_track`, `filter_env_amount`, `velocity_to_filter`, `amp_env`, `filter_env`, `lfo_rate`, `lfo_pitch`, `lfo_filter`, `lfo_pulse_width`, `glide`, `drift`, `velocity_to_amp`, `gain`, `pan` | Everything a subtractive/FM synth patch is. |
| `osc_params` | `wave`, `level`, `semitones`, `cents`, `pulse_width`, `unison`, `unison_detune`, `unison_width` | One oscillator, with unison (several detuned copies: the "supersaw"). |
| `envelope` | `attack`, `decay`, `sustain`, `release` (seconds; sustain 0..1) | ADSR: how a sound starts, falls, holds and fades when the key is let go. |
| `drum_kit` | `kick_tune`, `kick_punch`, `kick_decay`, `kick_drive`, `snare_tune`, `snare_snap`, `snare_decay`, `hat_decay`, `tone`, `gain` | A drum machine's knobs. |
| `instrument` | `voice` or `voice_stereo`, `knob[8]`, `gain`, `tail` | A playable instrument made from your voice function. |
| `voice` | `v->hz`, `v->vel`, `v->pitch`, `v->edo`, `v->gate`, `v->t`, `v->held`, `v->from_hz`, `v->index`, `v->rate`, `v->knob[8]`, `v->done` | The note a voice is playing (see [20](#20-writing-your-own-instruments-voices)). |
| `stereo` | `{ l, r }` | A stereo sample. |
| `delay_line` | | A delay buffer inside a voice (strings, tubes, echoes). |

---

## 2. Notes and pitch

| Function | Does | Music theory |
|---|---|---|
| `C4`, `F#3`, `Bb2`, `Ebb4`, `C-1` | Note literals. | Letter, accidentals (`#`, `b`, `x`), octave. Octave 4 starts at middle C. |
| `note_freq(note n)` | Frequency in Hz, 12-tone equal temperament, A4 = 440. | Concert pitch. |
| `note_freq_edo(note n, uint8_t edo)` | Frequency of a note in any tuning. | |
| `note_name(note n, uint8_t edo = 0)` | `"C4"`, `"F#3"`; in other tunings spelled on the chain of fifths (`"C^4"` = one step up). | Enharmonic spelling: in 31-EDO C# and Db are different notes. |
| `note_pitch_class(note n)` | 0..11 (C = 0). | Pitch class: the note without its octave. |
| `note_octave(note n)` | The octave number (MIDI 0 is octave -1). | |
| `transpose(note n, int steps)` | `n + steps`. | Transposition. |
| `mirror(note n, note a, note b)` | `a + b - n`: a and b swap, everything else flips around the point between them. | Inversion around an axis. Mirroring around C and G is negative harmony in C (E becomes Eb). |
| `note_snap(note n, const scale *s)` | The nearest note of the scale (ties go up). | Quantising a pitch to a key. |
| `distance(note a, note b, wheel w = WHEEL_CHROMATIC, uint8_t edo = 0)` | How far apart two pitch classes are on a wheel, octaves ignored. | Interval class (chromatic) or key closeness (fifths). |
| `turn(note n, int spots, wheel w = WHEEL_CHROMATIC, uint8_t edo = 0)` | Move round a wheel, keeping the register. | `turn(C4, 1, WHEEL_FIFTHS)` = G3: one step round the circle of fifths. |
| `note - note` | The interval in steps: `G4 - C4 == 7`. | |

## 3. Tunings (EDO) and microtonality

A tuning is a number of **equal divisions of the octave** (EDO). 12 is
standard. 19, 22, 24, 31, 41, 53 and 72 are the usual microtonal ones. In a
tuning, `note++` is one step of that tuning. Notes, chords and scales carry
their tuning, so every function works in all of them.

| Function | Does | Music theory |
|---|---|---|
| `edo_of(uint8_t edo)` | `edo`, with 0 read as 12. | |
| `edo_c4(uint8_t edo)` | Step number of middle C in a tuning (60 in 12-EDO, 124 in 31-EDO). | Where to start counting. |
| `edo_fifth(uint8_t edo)` | Steps in the tuning's fifth: 12 → 7, 31 → 18, 53 → 31. | The fifth generates the chain of fifths, and with it the tuning's note names and intervals. |
| `edo_note(uint8_t edo, int fifths, int octave)` | A note by its place on the chain of fifths: 0 = C, 1 = G, -1 = F, 6 = F#, -5 = Db. | Spelling notes properly in any tuning. |
| `edo_cents(int steps, uint8_t edo)` | How big `steps` are in cents (1200 = an octave). | Cents: 100 per 12-tone semitone. |
| `ratio_steps(int num, int den, uint8_t edo = 0)` | The tuning's nearest step to a frequency ratio: 3/2 → 7 in 12-EDO, 18 in 31-EDO. | How a tuning approximates a just interval. |
| `ratio_error(int num, int den, uint8_t edo = 0)` | How many cents it misses by: 12-EDO's 5/4 is +13.7, 31-EDO's +0.8. | Small errors mean pure, beatless intervals. Use it to pick a tuning for a chord (see [10](#10-just-intonation-and-microtonal-chords)). |
| `chord_to_edo(chord c, uint8_t edo)` | The same chord in another tuning, by spelling: Cdim7's Bbb stays a diminished seventh. | Re-tuning a progression. |
| `make_chord(name, edo)`, `micro_chord(name, edo)`, `just_chord(...)` | Chords in any tuning: see [6](#6-chords-building-and-naming) and [10](#10-just-intonation-and-microtonal-chords). | |
| `part_note_edo(...)` | A note in a given tuning inside a part. | |

**Why microtonal chords can sound bad.** Taking 12-tone chord shapes into a
tuning like 24-EDO just plays the same chords (24 contains 12), and any
in-between step you add is a dissonance unless it means something. Microtonal
tunings shine with the chords 12-tone *can't* play: the harmonic seventh
(4:5:6:7), neutral thirds (11/9), subminor and supermajor thirds (7/6, 9/7).
Build those with [`micro_chord`](#10-just-intonation-and-microtonal-chords)
in a tuning that has them, and they lock into place.

## 4. Intervals

| Function | Does | Music theory |
|---|---|---|
| `interval_name(int steps, uint8_t edo = 0)` | `"P5"`, `"M3"`, `"m7"`, `"A4"`, `"M10"`, `"-m3"` (down). In other tunings spelled on the chain of fifths: 31-EDO's 7 steps is `"A2"`, 6 steps `"d3"`; off-chain steps get `^`. | Interval quality (perfect, major, minor, augmented, diminished) and number (unison to compound intervals). |
| `edo_cents(steps, edo)` | Its size in cents. | |

## 5. Scales and modes

```
scale key = { .root = A3, .mode = AEOLIAN, .kind = SCALE_MAJOR };   // A natural minor
```

| Function | Does | Music theory |
|---|---|---|
| `scale_degree(const scale *s, int degree)` | The note at a degree: 0 = tonic, 1 = second, ...; past the top it continues into the next octave, negative goes down. | Scale degrees (1̂ 2̂ 3̂ ...); walking a scale. |
| `scale_size(const scale *s)` | Notes per octave: 7, 5 (pentatonic), the EDO for `SCALE_EDO_ALL`. | Heptatonic, pentatonic ... |
| `scale_has(const scale *s, note n)` | Is the note in the key (any octave)? | Diatonic or chromatic? |
| `note_snap(note n, const scale *s)` | Nearest note of the scale. | Quantise to the key. |
| `mode_next(scale *s)`, `mode_prev(scale *s)` | Next or previous mode, same tonic (wrapping: locrian → ionian). | Modal interchange: C ionian → C dorian → C phrygian ... |
| `scale_name(const scale *s)` | `"dorian"`, `"harmonic minor mode 5"` ... | Mode names: harmonic minor mode 5 is phrygian dominant. |
| `chord_from_scale(const scale *s, int degree, int size)` | Stack thirds inside the scale from a degree: size 3 = triad, 4 = seventh chord. | Diatonic harmony: degrees 0, 5, 3, 4 give I-vi-IV-V. |

## 6. Chords: building and naming

| Function | Does | Music theory |
|---|---|---|
| `make_chord(string name, uint8_t edo = 0)` (also `chord_make`) | A chord from its symbol, root in octave 4. Reads `maj7 M7 Δ7`, `m min -`, `dim °`, `dim7`, `m7b5 ø`, `aug +`, `sus sus2 sus4`, `5`, `6`, `6/9`, `7 9 11 13`, `add9 add11 add13`, `b5 #5 b9 #9 #11 b13`, `no3 no5`, `/bass`. | Chord symbols as in lead sheets. In other tunings each interval is the tuning's own: `make_chord("C7", 31)` has 31-EDO's thirds and seventh. |
| `chord_of(note a, note b, ...)` | A chord of 2 to 6 given notes. | Voicing by hand. |
| `chord_add(chord *c, note n)` | Add a note. | Add a tone (an added 9th, a doubling). |
| `chord_name(chord c)` | `"C"`, `"Am7"`, `"G7(b9)"`, `"Bm7b5"`, `"C/E"`. Any set of notes gets a name. | Chord recognition: root, quality, extensions, slash bass. |
| `chord_root(const chord *c)` | Pitch class of the root (0..11). | The root, which isn't always the bass. |
| `chord_from_scale(...)` | See [5](#5-scales-and-modes). | Diatonic chords. |
| `one_chord(chord c, uint32_t length)` | A part playing the chord once. | Block chord. |

## 7. Chords: changing quality

Each keeps the root, the voicing (which octave each note is in), the seventh
and the extensions, and moves only the third (and for aug/dim the fifth).
Intervals are the chord's tuning's own (spelled on the chain of fifths), so
they're right in 31-EDO too. A chord without a third (a power chord) or a
fifth gets one.

| Function | Does | Music theory |
|---|---|---|
| `to_major(chord c)` | Major third, perfect fifth: Am → A, Cm7 → C7. | Major quality: the "Picardy third", or borrowing from the parallel major. |
| `to_minor(chord c)` | Minor third: C → Cm, Cmaj7 → Cm(maj7). | Minor quality; modal mixture (iv in a major key). |
| `to_sus(chord c)` = `to_sus4` | The third becomes a perfect fourth: C7 → C7sus4. | Suspension: the fourth wants to fall to the third. |
| `to_sus2(chord c)` | The third becomes a major second: G → Gsus2. | Open, ambiguous sound (neither major nor minor). |
| `to_aug(chord c)` | Major third and augmented fifth: Am → Aaug (A C# E#, printed A C# F in 12-tone). | Augmented triad: symmetric, pulls up by half step (I → I+ → IV). |
| `to_dim(chord c)` | Minor third and diminished fifth: C → Cdim, Cm7 → Cm7b5. | Diminished triad (vii°); on a minor seventh chord, the half-diminished ii° of minor keys. |

## 8. Chords: voicing

| Function | Does | Music theory |
|---|---|---|
| `chord_inversion(chord c, int k)` | 1 = first inversion (lowest note up an octave), 2 = second; negative: top note down. | Inversions: root position, 6, 6/4. |
| `chord_octave(chord c, int octaves)` | Every note up/down whole octaves. | Register. |
| `shimmer(chord c)` | The bass, the rest of the chord spread open over the octave and a half above, and on top the bass's 3rd and 4th harmonics (an octave and a fifth, two octaves up). | Open (spread) voicing plus overtone doublings: bright, ringing, "shimmer" pads. Pair with `fx_shimmer`. |
| `chord_lead(chord from, chord to)` | `to`, voiced as close as possible to `from`: every voice moves the shortest way. | Smooth voice leading, as a pianist would play it: C → F keeps C and moves E → F, G → A. |

## 9. Chords: movement and transformation

| Function | Does | Music theory |
|---|---|---|
| `transpose(chord c, int steps)` (also `chord_transpose`), `chord + int`, `chord - int` | Every note moves by `steps`. | Transposition. |
| `turn(chord c, int spots, wheel w = WHEEL_CHROMATIC)` (also `chord_turn`), `turn(chord c, int spots, wheel w, uint8_t edo)` | Every note moves round a wheel (register kept). A chord carries its own tuning; with `edo` it is spelled into that tuning first. Gives the turned chord: `c = turn(c, 2);`. | On the fifths wheel: a key a fifth away (closely related keys). |
| `mirror(chord c, note a, note b)` (also `chord_mirror`) | Every note mirrored around the axis between a and b. | Negative harmony: around C and G, C major (C E G) becomes C minor (G Eb C). |
| `chord_P(chord c)` | Parallel: C ↔ Cm (the third moves a chromatic semitone). | Neo-Riemannian P. |
| `chord_L(chord c)` | Leading-tone exchange: C ↔ Em (C moves down to B). | Neo-Riemannian L. |
| `chord_R(chord c)` | Relative: C ↔ Am (G moves up to A). | Neo-Riemannian R. Compose them (`chord_L(chord_P(c))`) to walk the Tonnetz; film-music chord moves. |
| `chord_has(const chord *c, note n)` | Is the pitch class in the chord? | Chord tone or non-chord tone. |
| `chord_common(const chord *a, const chord *b)` | Pitch classes shared (C and Am: 2). | Common tones: why some progressions feel smooth. |
| `distance(chord a, chord b, wheel w = WHEEL_CHROMATIC)` (also `chord_distance`) | Least total movement turning a into b, in steps (C → Am = 2, C → G = 3, C → F# = 6). | Voice-leading distance: parsimonious voice leading. |

### Walks on the Tonnetz: progressions that move but don't climb

The **Tonnetz** ("tone network") lays notes on a triangular grid: across,
each note is a fifth from the next; the two diagonals are major and minor
thirds. Every major and minor triad is a triangle, and each triangle shares
an edge (two notes) with three others. Flipping across those edges moves one
voice by a step and gives the three **neo-Riemannian** moves:

| Move | Flips | C goes to | Moves one voice |
|---|---|---|---|
| `P` parallel | across C–G | Cm | the third, a semitone |
| `L` leading-tone | across E–G | Em | the root down a semitone |
| `R` relative | across C–E | Am | the fifth up a tone |
| `S` slide (= LPR) | | C♯m | |
| `N` (= RLP) | | Fm | |
| `H` hexatonic pole (= LPL) | | A♭m | |

A path is a string: `"P L R"`; `"3R"` repeats; `"(PL)"` groups; `-` walks a
move or group backwards (`"-(PL)"` is L then P). P, L, R, S, N and H each
undo themselves, so `-P` is just `P`; `-` matters on groups and paths.
Spaces and commas are ignored.

Every move changes only the voices that must move, by the smallest step,
so a walk **changes colour without climbing**. Repeating a path walks a
cycle that comes home in the same register:

| Path | Cycle | |
|---|---|---|
| `"PL"` | C Cm A♭ A♭m E Em (6) | hexatonic cycle: around by major thirds, dramatic, filmic |
| `"PR"` | C Cm E♭ E♭m F♯ F♯m A Am (8) | octatonic cycle: around by minor thirds |
| `"LR"` | all 24 major and minor chords | the circle of fifths, alternating major/minor |

| Function | Does | Music theory |
|---|---|---|
| `walk(chord c, string moves)` | The chord at the end of the path. | A progression as a path through harmonic space. |
| `walk(chord c, string moves, int steps)` | The path repeated round, stopped after `steps` moves; negative goes backwards. | Made for `loop(int pass)`: `walk(C, "PL", pass)` cycles forever without climbing. |
| `walk(chord c, string moves, scale key[, int steps])` | The moves as written; chords that leave the key are fine (in the key's tuning). | **Borrowing** (modal mixture): C → P → Cm in C major is the minor world borrowed from C minor. |
| `walk_safe(chord c, string moves, scale key[, int steps])` | Stays in the key: a move that would leave it goes to the key's chord nearest to where the move was heading, never staying put. | Diatonic harmony. In C major, P from C gives Em. |
| `walk(note n, string moves[, int steps, uint8_t edo])`, `note_walk(n, moves, edo)` | Note walks: `5` a fifth, `M` a major third, `m` a minor third (`-` for down). The note stays within half an octave of where it started. | Melodies and bass lines on the Tonnetz: `"5 5 5"` walks the circle of fifths. |
| `walk(note n, string moves, scale key[, int steps])`, `walk_safe(...)` | With a key; `walk_safe` snaps every step into it. | |

```
chord C = make_chord("C");
void loop(int pass) {
    play(synth(PATCH_WARM_PAD, one_chord(walk(C, "PL", pass), 2b)));   // C Cm Ab Abm E Em C ...
}
```

Things to know:
- Moves act on the major or minor triad in a chord. Sevenths and other
  extensions keep their interval above the root: C7 goes to Cm7 (P), Em7
  (L), C♯m7 (S), and round the whole circle of fifths (`"LR"`, 24 steps) it
  passes D7, E7, F♯7 ... and comes home as C7. A chord with no major or
  minor triad (diminished, augmented, sus) stays where it is under `walk`.
- Small steps can add up (the circle of fifths would come home an octave
  lower), so when the chord drifts half an octave from where the walk began,
  its outermost voice moves an octave back, like a new inversion. A walk
  keeps its register forever.
- In a 7-note key the chords don't alternate major/minor all the way round
  (the diminished chord breaks the pattern), so a two-move path like `"LR"`
  under `walk_safe` can settle into going back and forth between two
  chords (in C major: B° ↔ Dm).
- In other tunings the moves use the tuning's own thirds. In 31-EDO the
  cycles don't quite close: `"PL"` comes back one step (a diesis) lower
  each time round. That's a **comma pump**, a famous microtonal effect.

## 10. Just intonation and microtonal chords

Just intonation builds chords from **whole-number frequency ratios**. Their
overtones coincide, so they sound settled and beatless. Each note is the
tuning's nearest step to its ratio, so the tuning decides how pure the chord
is: check with `ratio_error`. Good tunings for each family:

| Ratios use | Good tunings | Why |
|---|---|---|
| 3 and 5 (just major/minor) | 31, 41, 53, 72 | 12-EDO's thirds are 14 cents off; 31's are within a cent |
| 7 (harmonic seventh, subminor, supermajor) | 22, 31, 41, 53, 72 | 12-EDO misses 7/4 by 31 cents (a plain dominant seventh) |
| 11 (neutral thirds, undecimal) | 22, 24, 41, 72 | 24-EDO's quarter tones are for 11, not 7 |

| Function | Does | Music theory |
|---|---|---|
| `micro_chord(string name, uint8_t edo = 0)` | A named just chord with its root in octave 4: `micro_chord("C harm7", 31)`. | See the table below. |
| `just_chord(note root, string ratios, uint8_t edo = 0)` | Any chord from ratios: `just_chord(C4, "4:5:6:7:9:11", 72)`. | Otonal chords from the harmonic series, or anything you like. |
| `ratio_steps`, `ratio_error` | See [3](#3-tunings-edo-and-microtonality). | Choosing a tuning. |

Named chords (`micro_chord("<root> <name>", edo)`):

| Name | Ratios | Sounds like |
|---|---|---|
| `harm7` (= `otonal`) | 4:5:6:7 | The harmonic seventh: a dominant seventh whose seventh is ~31 cents low. Sweet, barbershop, blues. Resolves nowhere: it *is* the overtone series. |
| `harm9` `harm11` `harm13` | 4:5:6:7:9(:11:13) | More of the harmonic series: lush, glassy, "spectral" chords. |
| `utonal` | 1/4:1/5:1/6:1/7 | The harmonic seventh upside down: a dark, minor-ish tetrad (subminor third, septimal tritone, harmonic seventh). |
| `subminor` / `subminor7` | 6:7:9 / 12:14:18:21 | Third of 7/6 (267 cents): darker, bluesier than minor. |
| `supermajor` | 14:18:21 | Third of 9/7 (435 cents): brighter, wider than major. |
| `neutral` / `neutral7` | 18:22:27 / 18:22:27:33 | Third of 11/9 (347 cents), exactly between minor and major: the sound of Arabic and Persian maqam. |
| `septimal_dim` | 5:6:7 | A diminished triad that sounds consonant. |
| `undecimal` | 8:11:12 | Root, 11/8 (a fourth leaning sharp), fifth: an eerie suspended chord. |
| `just` `just_minor` | 4:5:6, 10:12:15 | Pure (5-limit) major and minor triads: what choirs and string quartets tune to. |
| `just_maj7` `just_m7` | 8:10:12:15, 10:12:15:18 | Pure seventh chords. |
| `just_sus2` `just_sus4` | 8:9:12, 6:8:9 | Pure suspended chords. |

**Changing a chord's microtonal quality.** Like `to_major` … `to_dim`, but
the chord is rebuilt on its own root as a just chord, in its own tuning (so
give it a tuning that has the ratios: `make_chord("C", 31)`):

| Function | Becomes | Music theory |
|---|---|---|
| `to_harm7(chord c)`, `to_harm9`, `to_harm11`, `to_harm13` | 4:5:6:7, … 4:5:6:7:9:11:13 | The harmonic series over the root: a dominant chord tuned to nature. |
| `to_utonal(chord c)` | 1/4:1/5:1/6:1/7 | The harmonic chord upside down: subharmonic, dark. |
| `to_subminor(chord c)`, `to_subminor7` | 6:7:9, 12:14:18:21 | Darker than minor (7/6 third). |
| `to_supermajor(chord c)` | 14:18:21 | Brighter than major (9/7 third). |
| `to_neutral(chord c)`, `to_neutral7` | 18:22:27, 18:22:27:33 | Neither major nor minor (11/9 third): maqam colour. |
| `to_septimal_dim(chord c)` | 5:6:7 | A consonant diminished triad. |
| `to_undecimal(chord c)` | 8:11:12 | Suspended on the 11th harmonic. |
| `to_just(chord c)`, `to_just_minor`, `to_just_maj7`, `to_just_m7` | 4:5:6, 10:12:15, ... | The same chord, purely tuned. |
| `chord_to_micro(chord c, string kind)` | any `micro_chord` kind | The general form. |

`otonal` (= `harm7`) and the just sus chords (`to_sus2`/`to_sus4` cover them)
have no separate `to_` function.

### Shepard tones: the endless rise

| Function | Does | Music theory |
|---|---|---|
| `shepard(chord c, uint32_t length)`, `shepard(note n, uint32_t length)` | Every note of the chord in seven octaves at once, loudest in the middle of the range and fading out at the top and bottom (sine tones). | The **Shepard tone** (Roger Shepard, 1964): an auditory illusion of a pitch that rises forever. |
| `shepard(chord c, uint32_t length, synth_patch p)` | The same on your own patch (`shepard_patch()` is the default). | |

The loudness curve is fixed in pitch while the notes move: as you step up,
the top octaves fade out and new bottom ones fade in, so after a whole
octave the sound is exactly where it started, but every step sounds higher.
Pitch has two sides, *which note* (chroma: C, D, E ...) and *how high*
(height); Shepard tones keep the first and blur the second, so pitch moves
round a circle that feels like a spiral (Shepard's "pitch helix"). The
continuous, gliding version is the **Risset glissando**; composers use it
for endless tension (Risset's *Computer Suite*, Ligeti's *L'escalier du
diable*, the rising engine of film scores).

```
chord c = make_chord("Cmaj7", 31);
void main() { loop_count(31); }          // live: leave it out and it rises forever
void loop(int pass) {
    play(shepard(c, 1b));
    c = c + 1;                           // one step up, every pass
}
```

Tips for microtonal music that sounds good:
- Stay on one family per piece: 7-limit chords in 31-EDO, or neutral chords
  in 24-EDO.
- Voice microtonal chords open (`shimmer`), and use timbres with clear
  harmonics (`WAVE_SAW`, pads, FM keys), which make the ratios audible.
- `fx_shimmer` adds octaves of the chord itself, which reinforce its
  harmonic-series structure.

## 11. The wheels: chromatic circle and circle of fifths

A wheel lays the pitch classes of a tuning round a clock face, C at 12
o'clock. On `WHEEL_CHROMATIC` neighbours are a step apart; on `WHEEL_FIFTHS`
a fifth apart, so related keys sit side by side.

| Function | Does | Music theory |
|---|---|---|
| `wheel_size(wheel w, uint8_t edo)` | Spots on the wheel (12 in 12-EDO; 24-EDO's fifths wheel has 12, its quarter tones aren't on it). | |
| `wheel_pos(note n, wheel w, uint8_t edo)` | Where a note sits (fifths wheel: G = 1, F = 11). -1 if off that wheel. | Position on the circle of fifths: number of sharps or flats. |
| `wheel_note(int pos, wheel w, uint8_t edo)` | The note at a spot, octave 4. | |
| `wheel_way(note a, note b, wheel w, uint8_t edo)` | Signed shortest way round (+ is clockwise). | Sharpwards or flatwards modulation. |
| `distance(note, note, wheel, edo)`, `turn(...)` | See [2](#2-notes-and-pitch). | |

## 12. Time, tempo and durations

| Form | Does | Music theory |
|---|---|---|
| `1b`, `0.5b`, `2bar`, `2bars` | Beats and bars (4/4). Follow the tempo. | Note values: `1b` is a crotchet (quarter note) in 4/4. |
| `250ms`, `2s` | Clock time. | |
| `120bpm` | A tempo number. | Beats per minute. |
| `440hz` | A frequency number. | |
| `MS(float)`, `SECONDS(float)`, `BEATS(float)`, `BARS(float)` | Durations from numbers. | |
| `tempo(float bpm)` | Set the tempo from here on. | Tempo changes. |
| `TICKS_PER_BEAT` | 960 ticks per beat (parts count in ticks). | PPQ resolution. |

## 13. Parts: notes over time

Times and lengths are durations (`1b`) or ticks.

| Function | Does | Music theory |
|---|---|---|
| `part_new(uint32_t length = 0)` | An empty part (it grows to fit its notes). | An empty bar or phrase. |
| `part_note(part *p, start, len, note n, velocity = 100)` | Add a note. | Writing a note: onset, duration, dynamics (velocity 1..127). |
| `part_note_edo(part *p, start, len, note n, uint8_t edo, velocity = 100)` | A note in a tuning. | |
| `part_chord(part *p, start, len, const chord *c, velocity = 90)` | Add a chord. | Block chord at a beat. |
| `part_pattern(part *p, string steps, note n, uint32_t step, velocity = 100)` | `"x..x..x."`: `x` hit, `X` accent, `.` or `-` rest, other characters ignored. | Step sequencing (drum grids, rhythmic ostinatos). |
| `pattern(string steps, note n)` | A part from a pattern, 16th-note steps. | A one-bar groove line. |
| `one_note(note n, uint32_t length)` | A part of one note. | |
| `one_chord(chord c, uint32_t length)` | A part of one chord. | |
| `part_then(part a, part b)` | b after a. | Sequence phrases. |
| `part_repeat(part p, int times)` | Repeat. | Loops, repeated bars. |
| `part_transpose(part p, int steps)` | Transpose every note. | Sequence a phrase in another key. |
| `part_copy(const part *p)` | A copy. | |

## 14. Making sound: instruments

| Function | Does | Music theory |
|---|---|---|
| `synth(patch_preset preset, part p)` | Play a part on a preset. | Performing a part on an instrument. |
| `synth(synth_patch patch, part p)` | On your own patch. | |
| `synth(voice_fn fn, part p)`, `synth(instrument ins, part p)` | On your own voice/instrument (see [20](#20-writing-your-own-instruments-voices)). | |
| `drum_machine(kit_preset kit, part p)` | Play drum notes (`KICK`, `SNARE` ...) on a kit. | |
| `beep(note n, uint32_t length)`, `beep_chord(chord c, length)`, `beep_part(part p)` | A simple sound to hear a note, chord or part. | Auditioning. |
| `cm7_audition()` | The part ▶ plays on a voice function: a bass note, a quick run up, a held Cmaj7. | Hearing an instrument across its range. |
| `load_sample(string path)` (also `sound_load`) | A sound from a file: WAV, or mp3/flac/ogg through ffmpeg. | Samples, loops, recordings. |
| `synth_render(const synth_patch *patch, const part *notes)`, `drums_render(const drum_kit *, const part *)`, `instrument_render(const instrument *, const part *)` | The same, with explicit patch, kit or instrument structs. | |

## 15. The synth and its patches

| Function | Does | Music theory |
|---|---|---|
| `patch(patch_preset preset)` (also `synth_preset`) | A preset's patch, to change and play: `synth_patch p = patch(PATCH_LEAD); p.cutoff = 900;`. | Sound design from a starting point. |

| Preset | Sound |
|---|---|
| `PATCH_SUPERSAW` | Wide detuned saws: trance/EDM leads and chords. |
| `PATCH_WARM_PAD` | Slow, soft, detuned: pads and drones. |
| `PATCH_ACID_BASS` | Resonant squelchy bass (TB-303 style), with glide. |
| `PATCH_SUB_BASS` | Clean, deep sine bass. |
| `PATCH_REESE` | Detuned saw bass: drum & bass. |
| `PATCH_PLUCK` | Short filtered pluck: arpeggios. |
| `PATCH_LEAD` | Mono lead with glide and vibrato. |
| `PATCH_FM_KEYS` | Electric-piano-like FM keys. |
| `PATCH_BRASS` | Filter-swell brass stabs. |

Patch fields in musical terms: `osc[]` = the tone source; `unison` and
`unison_detune` = thickness (chorus of many players); `cutoff` and
`resonance` = brightness and "wah"; `amp_env` = articulation (staccato,
legato, swells); `filter_env` = the "pluck" or "swell" in the tone;
`lfo_pitch` = vibrato; `lfo_filter` = wobble; `glide` = portamento;
`drift` = analog wander; `velocity_to_amp` = touch sensitivity.

## 16. Drums

| Function | Does | Music theory |
|---|---|---|
| `drum_machine(kit_preset kit, part p)` | See [14](#14-making-sound-instruments). | |
| `drums_preset(kit_preset preset)` | A kit's settings, to change: `drum_kit k = drums_preset(KIT_808); k.kick_decay = 1.2;`. | Tuning a drum machine. |
| `KICK RIM SNARE CLAP HAT OPEN_HAT TOM_LOW TOM_HIGH CRASH` | Drum notes. | General MIDI percussion map. |

## 17. Editing sounds

| Function | Does | Music theory |
|---|---|---|
| `mix(sound a, sound b)` (also `sound_mix`) | Both at once. | Layering, mixing stems. |
| `then(sound a, sound b)` (also `sound_then`) | b after a's musical length (tails ring over). | Arranging sections in order. |
| `repeat(sound s, int times)` (also `sound_repeat`) | Repeat. | Looping. |
| `sound_gain(sound s, float db)` | Louder/quieter by decibels. | Fader level. |
| `sound_pan(sound s, float pan)` | -1 left .. +1 right. | Stereo placement. |
| `sound_reverse(sound s)` | Backwards. | Reverse cymbals, swells. |
| `sound_pitch(sound s, float semitones)` | Resampled: faster and higher, or slower and lower. | Tape-style pitch shift. |
| `sound_trim(sound s, uint32_t start_frame, uint32_t frames)` | Cut a piece out. | Editing, chopping samples. |
| `sound_silence(uint32_t ticks)` | Silence of a length. | A rest as audio. |
| `sound_new(uint32_t frames)` | Silent audio you can write samples into (`s.l[i] = ...`). | Sample-level sound design. |
| `sound_peak(const sound *s)` | Loudest sample (linear). | Peak level / headroom. |
| `sound_save(const sound *s, string path)` | Write .wav (24-bit), .mp3, .flac, .ogg, .opus, .m4a. | Bouncing/exporting. |

## 18. Effects

Each takes a sound and gives the processed one.

| Function | Does | Music theory / production |
|---|---|---|
| `fx_reverb(sound s, size, decay, damping, mix)` | Lush reverb (8-line feedback delay network). `decay` in seconds. | Space: room, hall, ambience. |
| `fx_shimmer(sound s, size, decay, shimmer, mix)` | A reverb whose tail climbs in octaves (`shimmer` 0..0.85: how much climbs back in). | The "shimmer" of ambient guitar and pads: a halo of octaves above the chord. |
| `fx_delay(sound s, uint32_t time, feedback, tone, mix, bool ping_pong = false)` | Echoes every `time` (a duration: `0.75b` is a dotted eighth). | Rhythmic delay, ping-pong across the stereo field. |
| `fx_chorus(sound s, rate_hz, depth_ms, mix)` | Thickening by slightly delayed, wobbling copies. | Ensemble / chorus. |
| `fx_drive(sound s, drive_db, tone, mix)` | Warm saturation (anti-aliased tanh). | Overdrive, tape and tube warmth. |
| `fx_eq(sound s, eq_kind kind, freq, gain_db, q)` | One EQ band. | Tone shaping: cut mud, add air, notch a resonance. |
| `fx_compress(sound s, threshold_db, ratio, attack_ms, release_ms, makeup_db)` | Compressor. | Dynamics control: punch, glue, evenness. |
| `fx_pump(sound s, uint32_t every, depth, release)` | Ducks the level on every beat. | Sidechain "pumping" (EDM). |
| `fx_limit(sound s, ceiling_db)` | True-peak limiter (5 ms look-ahead). | Mastering: loud without clipping. Every song is mastered to -1 dBTP when played or written. |

## 19. The song: arrangement

A song is a `main()` that plays sections in order, and optionally a
`loop(int pass)` that plays after it: `loop_count(n)` times in a file, and
forever when played live (unless `loop_count` says).

| Function | Does | Music theory |
|---|---|---|
| `play(sound s)` | Put s at the song's cursor and move the cursor past its length. | Sections in order: intro, verse, chorus. |
| `layer(sound s)` | Put s at the cursor without moving it. | Stacking parts on the same section. |
| `rest(uint32_t ticks)` | Move the cursor on (silence). | Bars of rest, a pause. |
| `tempo(float bpm)` | Tempo from here on. | |
| `loop_count(int n)` | How many passes of `loop()` a file gets. | Form: repeats. |
| `main()`, `loop(int pass)` | Your song's entry points; `pass` counts 0, 1, 2 ... | Through-composed intro, then a repeating section that can vary per pass. |

## 20. Writing your own instruments: voices

A voice is a function that makes one sample of one note; the engine calls it
for every sample of every note (2× oversampled) and handles polyphony and
timing:

```
float organ(voice v) {
    float s = saw(v->hz) + 0.5 * square(v->hz * 2);
    s = ladder(s, 400 + 3000 * adsr(0.001, 0.3, 0.2, 0.3), 0.4);
    return s * adsr(0.005, 0.2, 0.7, 0.4) * 0.3;
}
play(synth(organ, melody()));
```

Building blocks keep their state by call order: call the same ones in the
same order every sample (don't hide one behind an `if`).

**What the note is**: `v->hz` (pitch in Hz, any tuning), `v->vel` (0..1),
`v->pitch`, `v->edo`, `v->gate` (key held), `v->t` (seconds since it
started), `v->held` (how long the key is held), `v->from_hz` (the previous
note: glides), `v->index` (which note of the part), `v->knob[0..7]` (the
instrument's knobs), `v->done = true` (end the note now). `keep` variables
keep their value from sample to sample within a note.

| Building block | Does | Music / synthesis |
|---|---|---|
| `osc(waveform w, hz)`, `saw(hz)`, `square(hz)`, `pulse(hz, width)`, `triangle(hz)`, `sine(hz)` | Band-limited oscillators (no aliasing). | Tone sources. |
| `noise()` | White noise. | Breath, percussion, bow noise. |
| `lfo(hz)` | Slow sine, -1..1. | Vibrato, tremolo, wobble. |
| `fm(hz, mod)` | Sine with its phase pushed by `mod`. | FM synthesis: bells, electric pianos. |
| `unison(waveform w, hz, voices, detune_cents, width)` | Detuned stereo copies. | Supersaw thickness. |
| `adsr(attack, decay, sustain, release)` | Envelope that follows the key. | Articulation. |
| `glide(seconds)` | Hz sliding from the previous note. | Portamento. |
| `slew(x, seconds)` | Smoothed value. | Smoothing knob moves. |
| `lowpass(x, hz, res)`, `highpass(...)`, `bandpass(...)` | State-variable filters (float or stereo). | Subtractive synthesis. |
| `ladder(x, hz, res)` | 4-pole ladder filter with saturation. | The classic analog filter. |
| `drive(x, amount)`, `fold(x, amount)` | Saturation, wavefolding. | Grit, harmonics. |
| `comb(x, hz, feedback, damping)` | Feedback comb tuned to a pitch. | Plucked strings (Karplus-Strong), metallic resonance. |
| `line(max_seconds)`, `tap(d, seconds)`, `feed(d, x)` | A delay line: read any delay, write once per sample. | Waveguides: strings, tubes, flangers. |
| `allpass(x, a)` | First-order allpass. | Stiffness, inharmonicity, phasers. |
| `onepole(x, hz)` | Gentle 6 dB/oct low-pass. | Damping, tone. |
| `patch_voice(synth_patch p)` | A stock synth patch as a building block. | Layering a preset inside your voice. |
| `pan(x, where)` | Mono to stereo, equal power. | Placement. |
| `stereo_of(l, r)`, `stereo_add(a, b)`, `stereo_scale(s, g)` | Stereo helpers. | |
| `instrument_of(voice_fn fn)` | An instrument from a voice (then set knobs, gain, tail). | |

## 21. Maths, random numbers, printing

| Function | Does |
|---|---|
| `sin cos tan asin acos atan atan2 sinh cosh tanh exp exp2 log log2 log10 pow sqrt cbrt hypot floor ceil round trunc fmod fabs fmin fmax` (and the `f`-suffixed C names: `sinf`, `fminf` ...) | C's maths. |
| `abs min max clamp` (int and float), `isnan isfinite` | |
| `rand()`, `srand(uint32_t seed)` | Random numbers, the same on every render; each voice gets its own stream. |
| `printf(string format, ...)`, `print(...)` | Print; `%v` prints any value, music types included (`%v` of a chord: `Am7 · A4 C5 E5 G5 · 12-EDO`). |
| `len(array)` | An array's size. |

Editor markers (comments to the compiler): `//show` at the end of a line
shows the value it computes; `//viz` under a function draws its sound; `//midi`
its notes as a piano roll.

## 22. Operators

| Expression | Result | Music |
|---|---|---|
| `note + int`, `note - int` | `note` | Up/down by steps. |
| `note - note` | `int` | The interval in steps: `G4 - C4 == 7`. |
| `chord + int`, `chord - int` | `chord` | Transpose. |
| `duration + duration`, `duration * number` | `duration` | `1b + 250ms`, `2 * 1bar`. |

Planned (designed in `docs/LANGUAGE.md` §7, not built yet): `chord - chord`
as a voice-leading motion, `chord | chord` (polychord), `&` (common tones),
`^`, and blend operators on sounds (`a + b`, `a * b` ring modulation ...).

## 23. Constants

`TICKS_PER_BEAT` (960), `CHORD_MAX` (8), `VOICE_KNOBS` (8), `M_PI`,
`M_SQRT2`, `M_E`.
