# Cm7 — the language

Cm7 has its own compiler: `cm7 song.cm7 -o song.mp3` checks the song with
Cm7's front end and runs it with Cm7's interpreter, no C compiler needed.
The language is specified in `docs/LANGUAGE.md`; the compiler lives in
`src/cm7/` (lex.c → parse.c → check.c → run.c, native.c calls the engine)
and the standard library is `lib/prelude.cm7`, written in Cm7.

The sections below describe the engine (the C runtime the library calls).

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

Every song gets: `play(sound)`, `layer`, `rest(ticks)`, `tempo(bpm)`, `beep(note, len)`, `beep_chord`, `synth(preset | patch | voice | instrument, part)`, `patch(PATCH_…)`, `instrument_of(voice)`, `drum_machine(KIT_…, part)`, `load_sample(path)`, `pattern("x...", KICK)`, `one_note`, `one_chord`, `chord_of(n, …)`, `make_chord(name[, edo])`, `mix`, `then`, `repeat`, plus all of `audio.h` and `music.h`.

Language extras are translated to C on the same lines (`src/source.c`): note literals `C4 F#3 Bb2` → MIDI numbers, `1b` → `BEATS(1)`, `2bars` → `BARS(2)`, `250ms` → `MS(250)`, `2s` → `SECONDS(2)`, `120bpm` → `120`.

`cm7` (`tools/cm7.c`) builds a song: `cm7 song.cm7 -o song.mp3`, `--call fn`, `--list`, `--emit-c`, `--hash` (a fingerprint of the rendered samples; the same song gives the same hash on any x86-64 machine), `--threads n` (render on n threads instead of 2; same sound, faster export).

Maths is Cm7's own (`src/cm7math.c`, `include/cm7math.h`): sin, exp, pow, tanh ... built only from + − × ÷ √, which IEEE 754 rounds identically everywhere, and compiled with `-ffp-contract=off`, so no machine or C library changes a sample. Within 2 ulp of glibc (`test_math`), inaudible against it (`tools/null_test.py`: below −120 dB), and as fast. Tables come from `tools/gen_cm7math_tables.py`.

## Libraries: `#include`

`#include <name>` brings in a standard library; they are built into `cm7` and the editor (`lib/std/*.cm7`, embedded at build time like the prelude), so a song needs no files beside it. `#include "drums.cm7"` (or `import "drums.cm7";`) brings in a file next to the song. Either is read once however many times it is included, before the file that includes it, so its types can be used there. `#include <cm7.h>` is the prelude, which is always there. The editor's completion and signature help know what an include declares (with its doc comments); a library keeps its helpers out of them with `#pragma private gt_ GT_` (name prefixes).

### `<guitar>`

Guitars played as a guitarist plays them: an acoustic (steel strings), a classical (nylon), an electric with any pickup (single coils at neck, neck+middle, middle, middle+bridge, bridge; humbuckers at neck, both, bridge) and a five-string banjo.

```c
#include <guitar>

sound verse(void) {
    guitar g = acoustic();                               /* classical(), electric(HUMBUCKER_BRIDGE), banjo() */
    strum_pattern(&g, "C",  0,    "D.DU.UDU", 0.5b);     /* D U down/up, d u lighter, X a muted chuck */
    strum_pattern(&g, "Am", 1bar, "D.DU.UDU", 0.5b);
    fingerpick(&g, "F", 2bars, "B 3 b 2 B 1 b 2", 0.5b);  /* B b the bass strings, 1-6 the strings, "B1" a pinch */
    tab(&g, 3bars, 0.25b, "e|-0-3h5-|\nB|-1-----|\nG|-------|");
    finish(&g, 4bars);
    return perform(&g);                                  /* an electric: amp(perform(&g), AMP_CRUNCH) */
}
```

Chords are given by name; `voicing()` finds the shape a guitarist would hold. It looks first in a database of about 2000 shapes players use (`lib/std/guitar_chords.cm7`, from [chords-db](https://github.com/tombatossals/chords-db), MIT, every key, triads to 13ths, altered and slash chords; each shape checked to sound its chord, the 28 that didn't left out, a sample checked against other chord charts, and the very common shapes it lacked (Bm x24432, B x24442, Cmaj7 x32000, C#m x46654, Ab 466544, Gm 355333, the E and A barres in every key) added from chord sites, named in the file). Among the shapes that sound exactly the chord with its bass lowest, it takes the ones charts show first, low on the neck, near the hand; it only searches when none fits (odd chords, open tunings). Power chords (`E5`) are root, 5th and octave. A slash chord's note is in the bass (`D/F#` is 2 0 0 2 3 2); in a big chord the 5th, 9th or 11th may go, as players leave them out. Tuning and capo belong to the guitar (`tune(&g, TUNING_DROP_D)`, `capo(&g, 2)`), and the shapes follow them: in drop D, D is 0 0 0 2 3 2; open G's G is the open strings; with a capo, chord names are what sounds (capo 2, `"A"` is the G shape). `chord_shape()` does the same and moves the hand there, so the next chord is found near it (`hand_at(&g, 7)` puts it somewhere); strumming by name does this. `sounding(&g, frets)` goes the other way: the chord a shape sounds on this guitar (its tuning and capo), for the instruments that play along. A strum also crosses the strings marked x between the played ones, held dead: a tick.

Each string is a string, not a pitch. `gauge(&g, GAUGE_ELECTRIC_10)` (also `_9`, `_11`, `GAUGE_ACOUSTIC_11/12/13`, `GAUGE_NYLON`, `GAUGE_BANJO`, or your own six, inches) sets them; steel from .020" is wound. A thicker or shorter (fretted) string is stiffer, so its partials stretch sharp, and it rings a little longer and darker, so an A on the low E's 5th fret is not the open A. Where the pick and the pickups sit stays put as the hand moves up the neck. A fretting finger pushes the note a little sharp, differently each time (`press(&g, cents)`, 5 by default): the same note on two or three strings beats. `bend(&g, s, tones, at, time)` bends by any amount in tones (1 a full bend, 0.5 a half, 0.25 a curl, 1.5); it lands as a hand lands it, up to `bend_miss(&g, cents)` off (12 by default, tighter with `humanize`). Natural harmonics (`harmonic(&g, s, fret, at)`, or `<12>` in a tab) are exactly the open string's 1:2 (fret 12), 1:3 (7, 19), 1:4 (5, 24) or 1:5 (4, 9, 16), on every kind, frets counted from the capo. `fret_noise(&g, amount)` (0.5 by default) is the fingers heard on the strings: a squeak on a wound string when a chord change slides a finger along it, and in slides, pitched by how fast the hand moves. The fretting hand is worked out from the notes when the guitar is performed (`hand_model(&g, false)` turns it off), as by a player who has rehearsed the part: positions are chosen over the whole part for the fewest, shortest moves that reach every note and keep held notes under the fingers. It reaches four frets low on the neck, five in the middle, six high up (the frets get closer, and the hand turns: the index can lie on a high string or a low one). When it must move, the fretted notes it leaves stop at the last moment (10 ms, 2 more per fret travelled). A humanized player also lands a little late; a perfect one doesn't. When the notes held in a position make a chart chord shape, every finger goes down as the shape is grabbed, so a string picked later in the arpeggio gets a very faint tap first (`press_noise(&g, 0..1)`, 0.3 by default). Up to about 900 notes per guitar. `demo/guitars.cm7`: `harmonics`, `hands_ab`, `hand_ab` (the hand on, then off), `unison`. `demo/fret_lines.cm7` is a short song played only on guitars that uses all of it.

**The bass**: `bass(pickup)` is a four-string bass guitar (E1 A1 D2 G2, 34" scale, roundwounds .045-.105), `bass5(pickup)` a five-string with a low B (B0, .130). It's its own instrument, not a guitar pitched down: long-sustaining strings whose stiffness grows toward the low ones, the pitch drop when you dig in, fingerstyle by default with the fingers about 5" from the bridge (`g.fingers = 0` for a pick), the fretting hand's span narrower (the frets are further apart), and the strings kept quiet between notes. Its pickups sit where they do on real basses: `BASS_P` (a Precision's split coil: round and punchy), `BASS_J_NECK`, `BASS_J_BRIDGE`, `BASS_J_BOTH` (a Jazz: warm; nasal and growly; scooped), `BASS_HUMBUCKER` (a MusicMan's, near the bridge: bright). Measured: a Jazz's bridge pickup has 26 dB more of the 5th-12th partials, against the 1st-3rd, than its neck pickup. Everything a guitar does works on it (`pick`, `mute`, `ghost`, `tab`, slides, bends, `hammer`, `humanize`). `bass_amp(di, gain_db or AMP_CLEAN..AMP_METAL, blend)` is the usual bass recording: a compressed DI blended with a miked amp (tube preamp, the sagging power stage, an 8x10: `CAB_8X10`); `blend` 0 is the DI alone, 1 the amp alone, at the same level. `demo/guitars.cm7` has `bass_groove`, `bass_pick` and `bass5_low`.

**Where the pick plays**: `pick_position(&g, PICK_BRIDGE)` (also `PICK_BACK`, `PICK_MIDDLE`, `PICK_NECK`, `PICK_FRETBOARD`, or any fraction of the scale from the bridge) from that note on: by the bridge thin and twangy, toward the middle round and hollow, the way a real string does it (a pluck point is a node for every partial that has one there). `PICK_DEFAULT` is each kind's own place, the sound as it's always been. `pick_harmonic(&g, n)` plays at each note's harmonic point instead: the hand follows the fretting hand and plucks 1/n of the way along what rings (2: 12 frets above the note, 3: 19, 4: 24), so the note stays the note, every n-th partial goes missing and the colour stays the same all the way up the neck. Measured: picked at n = 2, a fretted note's even partials drop 25-45 dB.

**The amp's knobs**: `amp(di, AMP_CRUNCH, bass, mid, treble, presence, resonance)`, each 0..10 like on an amp, 5 the amp as it was (to the bit: a knob at 5 isn't there at all). Bass, mid and treble are the tone stack, between the preamp and the power stage, so they change what distorts (mids scooped and the rest up: metal; mids up: a lead that cuts); presence and resonance are the power stage's, after it. `amp_miked(di, kind, cab, ...)` takes the same knobs; `bass_amp(di, kind, blend, bass, mid, treble)` its own three. `amp_ir(di, gain, load_sample("cab.wav"), ...)` is the head into your own cabinet impulse response (a .wav of a real miked speaker, as made for amp sims) instead of the built-in curve.

**Pedals** (`#include <pedals>`; `<guitar>` includes it): stompboxes as effects on any sound, on the DI before the amp (drives, fuzz, wah, octave, compression) or after it (modulation, echo, reverb), as on a board. Gain: `boost` (with a treble boost), `overdrive` (only the mids clip: the green kind), `distortion` (op-amp, darker the more gain), `fuzz` (two stages, a mid-scooping tone, a starve knob that makes it sputter), `octave_fuzz`. Filter: `wah` (a cocked wah at a position), `auto_wah` (rocked at a rate), `envelope_filter` (moved by the playing), `eq5`. Modulation: `phaser`, `flanger`, `tremolo` (sine to choppy, or harmonic), `vibrato`, `univibe`, `rotary` (a rotating speaker, slow or fast), `ring_mod`. Pitch: `pitch_shift`, `whammy`, `harmonizer`, `detune`, `octave` (one and two down, one up): two read heads that realign their waveforms when they splice, so a sine shifted an octave down is the octave alone, every other partial 120 dB under. Time: `tape_echo` (each repeat darker, wow and flutter), `reverse_delay`, `spring_reverb`. Dynamics and the rest: `sustainer`, `noise_gate`, `volume_swell`, `slicer(s, "x.xx.x..", 0.25b)`, `bitcrusher`. At their defaults the drives come out about 3 dB over the guitar alone, like a pedal at noon. `demo/guitars.cm7` has `pedal_tour`, `pick_spots` and `amp_knobs`.

**Drums** (`#include <drums>`): a physically modelled kit, no samples, no drum machine. `drumkit k = drumkit_new(length)`, then `strike(&k, at, DRUM_SNARE, vel)` for each hit, and `drums_mix(&k)` for the kit miked and mixed (each drum its own EQ, a compressed bus, a crushed parallel copy, a small room). The heads are membranes (their inharmonic modes, the pitch dropping as the head relaxes), the snare's wires rattle with the bottom head (a ghost note is mostly wires), the cymbals are a few dozen metal resonances struck by the stick, the hi-hat chokes when the foot closes it, and a ride stroke takes over the ring of the one before. The drummer plays like one: hats a hair ahead, the snare laid back, a few ms and a few steps of velocity of variation; `k.machine = true` quantizes. Pieces: `DRUM_KICK SNARE XSTICK RIM HTOM LTOM FLOOR HAT PEDAL OPEN RIDE BELL CRASH` (General MIDI numbers); an open hat or a crash rings as long as its note, then is closed or grabbed. `demo/halogen.cm7` is a song played on it.

**The drummer** (also `<drums>`): say what the drums should do instead of writing each hit. Everything is played at an *energy* 0..1. At 0 they're silent. Around 0.1 it's a pulse (the foot, a kick, a rim). Up to about 0.4 the groove is held back (a cross-stick, closed hats). Ghost notes and extra kicks come in through 0.7. From about 0.85 it's wide open: the ride or open hats, rimshots, flams in the fills.
- `groove(&k, at, GROOVE_ROCK, 0.6, bar)` plays a bar.
- `drum_section(&k, at, bars, style, from, to, END_FILL)` plays bars with the energy ramping and an ending:
  - `END_FILL`: a fill a beat to a bar long, as wild as the energy;
  - `END_BUILD`: a snare roll speeding up into a drop;
  - `END_STOP`: the band stops on 1;
  - `END_NONE`.
  It crashes in when it starts loud and gives back where it ends, so sections chain.
- `drums_follow(&k, at, style, energy, bars)` takes one energy value a bar and decides the rest the way a drummer would:
  - a fill in the bar before the energy rises;
  - a crash where it arrives;
  - a build when it jumps from quiet;
  - a stop when it falls away;
  - a small fill closing each 8 bars.
- The grooves: `GROOVE_ROCK HALFTIME DANCE TRANCE BREAKBEAT FUNK SHUFFLE MOTORIK SIX_EIGHT POLY` (POLY is Halogen's bell in threes).
- On their own: `drum_fill`, `drum_build`, `drum_stop`, `drum_crash`.
- The kit's feel: `k.loose` (1 human, 0.5 tight, 2 sloppy), `k.swing` (0 straight .. 1 the off sixteenths a triplet late) and `k.seed` (another take: other ghost notes and fills; the same seed always plays the same).

**The kit's controls** (also `<drums>`):
- **Cymbals:** `k.cymbal_model` is `CYMBALS_NATURAL` (the default) or `CYMBALS_CHIME`. Natural cymbals are shaped noise: they bloom, shimmer, and lose their highs first, with a few loose modes for colour. Chime cymbals are ringing pitched tones, like a triangle or a bell tree: an effect, not a real cymbal.
- **More pieces:**
  - `DRUM_SPLASH`, `DRUM_CHINA`, `DRUM_CRASH2`;
  - `hat(&k, at, openness, vel, len)` for any openness 0..1 (a half-open hat sizzles as its plates clash, and the foot closes it at the note's end with a "chick");
  - `DRUM_SWELL`, a hat that opens over the note.
- **Tuning:** `k.kick_tune`, `k.snare_tune`, `k.tom_tune` in semitones; `k.wires` (0 off .. 2 loose).
- **Mix:**
  - levels in dB from the stock mix: `k.kick_db`, `snare_db`, `tom_db`, `cymbal_db`;
  - `k.room_db` and `k.crush_db` (-100 turns either off);
  - `k.glue` (0 none, 1 stock, 2 squashed).
- **Stems:** `drums_stem(&k, STEM_KICK / SNARE / TOMS / CYMBALS)` for your own mix.
- **Character:** `k.kick_decay`, `k.kick_click`, `k.snare_ring`, `k.tom_decay` (1 stock: 0.5 dead, 1.5 long), and the natural cymbals' `k.cym_bright`, `k.cym_size`.
- **Bus colour:** `k.drive` (tape/console saturation 0..1), `k.tilt_db` (a high shelf), `k.lofi` (band-limited and crunchy).
- **Presets:** `drumkit_preset(&k, ...)`: six normal kits, `DRUMKIT_STUDIO / POP / ROCK / JAZZ / FUNK / METAL`, and three coloured ones, `DRUMKIT_VINTAGE / LOFI / CHIME`. Each changes the drums themselves, not just the mix: a clean tight pop kit, a booming rock kit, a small high-tuned jazz kit with a dark ride, a dead funk kit, a clicky metal kick, a '60s kit on tape. A preset only sets the kit's fields, so tune any of them after it.
- **Sympathy:** `k.sympathy` (1 by default, 0 off). The kit rings along: a kick or a tom stirs the snare's wires, and a kick or a hard snare hit makes the rack tom hum. It sits about 22–25 dB under the drum itself, and costs about 4% render time.

`demo/drummer.cm7` plays each groove rising from 0.2 to 1, a song's arc as sections, the same arc from an energy curve, the cymbals A/B (chime, natural), every hat opening and cymbal, each kit preset, and sympathy A/B.

The acoustic and the classical ring as long as a real guitar: measured against a recording of a steel-string's open strings (Wikimedia Commons, CC BY-SA), whose notes hold about 7 s and whose G holds as long as its low E. They used to die in about 2 s, the treble fastest, and a pluck that dies that fast is a harpsichord's "plink". The banjo is heard through its head (its honk around 500 Hz-1 kHz) more than straight off the strings, and the head takes the pluck's energy faster; measured against a recorded banjo, it was 8-12 dB too bright above 2 kHz. `fingerpick()` and `roll()` play with a hand: the thumb a little heavier and a hair early, the ring finger the weakest and a hair late, the first note and the beats leaning and the off-beats lighter, and the hand's intensity swelling and ebbing slowly over the bars.

The amp's head is the rig's noise (hiss and mains hum before the preamp, so gain lifts it between notes: `amp_noise(amount, hum_hz)`, 1 by default, 0 for digital silence), two tube stages, and a power stage whose supply sags when you dig in (the attack squashes, the note blooms as it recovers), whose output tubes shift their bias on big chords, and whose transformer rounds the lows (`amp_power(0..1)`, 1 by default; 0 is the old two-stage head). A pick pushes the string aside for a millisecond or three, quicker the harder, before it snaps off, and the pickup hears the push: through gain, the front of every note (`pick_attack(&g, amount)`, 0.6 on an electric). `squeal(&g, di, amount, hz)`, after `perform` and before the amp, is feedback that sings like a lead: it reads the notes the guitar holds, and over each chord one of the chord's own harmonics blooms out of the ringing strings (the strum chokes it, the ring lets it swell) and sings with a hand's vibrato, then jumps to a harmonic of the next chord, as if someone were playing it (over E, G#m, Amaj7, Am6 it sings B, D#, E, E). `overtone_feedback(&g, di, amount, hz)` is the other kind: many overtones of the open strings at once, a glassy, shifting cluster that swells in the gaps. A pick's push before it lets go goes straight to the pickup, so the note itself (its beating, its warble) is the same with or without it. The amp's sag follows the playing over tens and hundreds of milliseconds, too slowly to iron out a held note's own beating. `fret_lines.cm7` has an A/B for each (`ab_power_*`, `ab_noise_*`, `ab_pick_*`, `ab_lead_*`), `squeal_demo` and `overtone_demo`.

How a note ends is heard. `mute(&g, s, at)` is the fretting hand letting go: a fretted note gives the small sound of the finger leaving it (for a moment the string is its whole length, still touched: a blip at the open string's pitch), an open string rings on a little (`ring_out(&g, seconds)`, 0.12 by default; 0 stops it), `lift(&g, 0..1)` sets how much of the finger is heard. `mute_all` (a palm or the whole hand) just stops them, and so does playing the string again. Also `pick`, `strum` (shape or name, `DOWN`/`UP`), `ghost` (a dead note), `harmonic`, `hammer`/`pull`, `slide`, `bend`/`release`, `shake` (vibrato), `mute`, `roll` (banjo), `tune(&g, TUNING_DROP_D)` (also `TUNING_DADGAD`, `TUNING_OPEN_G`, `TUNING_OPEN_D`), `capo`, `take` (another take for double tracking), `action(&g, mm)` (how high the strings sit: low buzzes), `sympathy(&g, amount)`, and the fields `palm` (palm mute), `fingers` (pick to fingertips), `vibrato`, `loose_ms` (how much the timing breathes), `let_ring` (tabs: every note rings under the next; off, the electric's default, open strings still ring on and a fretted note goes only when the hand needs its finger: the same fret on another string, or more than 3 frets away), `tone`/`volume` (electric). Every string rings until it's stopped or its finger leaves it; velocity (1-127) sets how hard, from about -30 dB to full and darker when soft, so a soft note fades from hearing sooner (the string itself decays at its own rate, as a real one does). Tabs understand frets, `h p / \` (hammer, pull, slides), `b` with an amount in tones (`7b1`, `7b.5`) and `r` (release), `<12>` (a harmonic), `~ x` and bar lines.

The strings are physical models: a delay line per direction of vibration (two, a hair apart: the beating and two-stage decay of real strings), stiffness allpasses, frequency-dependent loss, a pluck shaped by what plucks it and where, pitch bending of the string that is ringing.

What a real guitar does by itself:

- **A body.** An acoustic's body is its impulse response: the strong low modes (the air in the box near 100 Hz, the top near 200 Hz) and above ~330 Hz a dense forest of ~200 modes, about 60 per octave, each with its own strength at each of two mics (lower bout, 12th fret), decaying faster as they go up. The strings go through it by convolution (`fx_convolve`, the IR made by `modal_ir`). A classical's body is smaller and warmer, a banjo's is a drum head. Measured: the air and top modes stand ~10 dB above the midrange, the forest swings ±10 dB mode to mode, as measured bodies do.
- **Sympathetic strings.** The strings not being played hang off the same bridge: every note shakes them and those that share its partials ring along. Play a fretted A and stop it: the open A rings on at about −20 dB, the low E (which shares nothing) doesn't. A string being played or held quiet by the hand doesn't ring along. `sympathy(&g, 0)` turns it off.
- **Fret buzz.** When the string swings closer to the frets than the action allows, it slaps one: a rattle at the note's own period, as long as the swing lasts. Most songs want only a touch: at the default action (2.3 mm acoustic, 3.2 classical, 2.0 electric) only the hardest strums graze the frets (+1 dB of highs on the attack); `action(&g, 1.2)` buzzes when you dig in (+5 dB), 0.8 rattles on everything (+7 dB).
- **A miked speaker.** `amp()` models the cabinet as its smooth average curve, which is what a plugin sounds like. `amp_miked(di, AMP_CRUNCH)` is the same amp heard through a close mic on a speaker: below ~800 Hz the cone moves as one piece and nothing changes, above it the paper breaks up and the response becomes a jagged comb (6 to 13 dB of peaks and dips per third of an octave). `cabinet(s, CAB_4X12 | CAB_1X12)` adds just the breakup. `demo/crumple_zone.cm7` has loudness-matched A/B tests: the cabinet, double-tracking, the room, the amp's noise.

An electric hears the string where its pickups sit, through the coil. Measured: every kind in tune within 2 cents; a bend from C4 lands on D4 within 3 cents; the bridge pickup hears the 4th harmonic 10+ dB more than the neck. A guitar's sound is as long as `finish(&g, at, ring)` says (`at`); what still rings is a tail, under whatever plays next (`sound_until(s, ticks)` does this for any sound). Fast because everything that doesn't change is worked out once per note, pitch moves are followed every 16 samples, and the body, sympathy and coil run once on the whole guitar: `demo/guitars.cm7` (82 s of music) renders in 24 s on 2 threads, the same bits on any number of threads, and every piece starts playing within 250 ms. `sympathy_ab`, `buzz` and `fingerpicking_low` in the demo play each effect and then without it.

### `<vocals>`: singing, vowels only

```c
#include <vocals>
vocals c = vocals_new(VOCALS_GREGORIAN, 32b);
sing_gabc(&c, 0, "(c3) VE(e)ni(f) Cre(ed)á(e)tor(fe) Spí(h')ri(i)tus,(h.) (;) ...", 0.5b);   /* a chant from its notation */
note line[4] = { D3, F3, G3, A3 };
sing_words(&c, 32b, line, 4, 1b, "al-le-lu-ia");     /* the vowels of the words, one syllable a note */
sing(&c, 36b, 3b, A3, 84, "on");                     /* a note: o, closing to a hummed n */
play(vocals_mix(&c));                                /* the singers, in their room */
```

- **Styles:**
  - `VOCALS_GREGORIAN`: a schola of men.
  - `VOCALS_CHOIR`: four parts; each note goes to bass, tenor, alto or soprano by its pitch.
  - `VOCALS_HUM`.
  - `VOCALS_SOLO`: one singer, close.
  - `VOCALS_THROAT`: deep monks; `c.sub` is the undertone an octave down, and `c.overtone = 10` makes that harmonic whistle above it.
  - `VOCALS_TIBETAN`: the cartoon monk of the 2002 Delay Lama plugin, as MonkSynth remade it (MIT, credited in the library). It isn't realistic: it has its own sound, made of grains, with a slide between joined notes and a two-tap echo (`c.echo`, `c.echo_rate`).
  - `VOCALS_SYNTH`: the first version's singer, clean and a little robotic.
- **Vowels:** `a e i o u @` (the "uh" of "sofa") and the hums `m n`. A string glides through them across the note (`"o-a"`). An `m` or `n` before the vowel hums in, and after it hums out. `sing_words` keeps only the vowels of the syllables, and `_` holds the vowel before over another note.
- **`sing_gabc`** sings GregoBase's notation (gregobase.selapa.net): clefs, note letters, dots, episemas, flats and bars as breaths. Latin syllables become their vowels: accents, æ/œ and the silent u of "qu" are handled, and the accented syllable is sung a little louder.
- **Every setting is a field** you can set after the style: `voice` (`SINGERS_AUTO / MEN / WOMEN`, or one `SINGER_BASS … SINGER_SOPRANO`), `singers` (1–8 a note), `detune`, `spread` (ms), `drift` (cents), `vibrato` (semitones), `vib_rate`, `vib_delay` (0: there at once), `scoop`, `glide`, `fall` (the sag of a let-go note), `breath`, `air`, `jitter` and `shimmer` (cycle to cycle, %), `bright`, `size`, `morph`, `attack`, `release`, `width`, `room` (s), `room_db`, `level_db`.
- **How the singers work:** a source and a filter that emulate behaviour rather than model a throat:
  - The folds are a real glottal pulse (KLGLOTT88). It is open longer when soft (breathy) and shorter when loud (pressed), and every cycle varies a little in length and strength.
  - The mouth is the vowel's five formants plus the tract's higher resonances, and the first formant widens while the folds are open. The nose is a notch.
  - The breath goes through the mouth, plus a band of air above it.
  - The vibrato's rate and depth wander, and so do the formants. A note lands slightly past its pitch, a slur is an S-curve, and a let-go note sags.
- **Calibrated against recordings:** three recordings of chant, from Wikimedia Commons, measured with the same analysis as the renders:
  - pitch: wobble on held notes (~±20 cents in about half of them), slow drift (~8 cents), slur time and overshoot;
  - the vocal-fold pulse (H1−H2) and breathiness (harmonics-to-noise);
  - the spectrum by band.

  The first version was 10–30 dB too dark above 1.5 kHz and sang chant almost straight.
- **Sections are cheap:** each singer is only a source, with their own detune, drift, vibrato and late entry, and they share one mouth (two, for left and right). The demo's four-part choir renders 27 s in under 3 s.
- **Measured (tests):**
  - an "a" is open and an "i" is front;
  - a hum's harmonics are 35 dB down by 2.2 kHz;
  - the undertone and the overtone work;
  - the monk's "a" sits on its formants, and its echo is in stereo;
  - `sing_gabc` reads Veni Creator note for note.

`demo/vocals.cm7` has each style: `gregorian` (Veni Creator Spiritus, from GregoBase's gabc), `choir`, `hum`, `tibetan`, `throat`, `overtone`, `solo`, `synth`.

### `humanize()` (always there)

`humanize(part, tightness)` plays a part the way a person would: notes off the grid, louder and softer, longer and shorter. `tightness` 0 is a loose amateur (timing spread ~30 ms), 0.5 a good player (~10 ms), 0.8 a tight session pro (~3 ms), 1 the perfect performer: no note further than one tick (1/960 beat, half a millisecond at 120 bpm, the finest time a part has) or one velocity step from where it was written. Most of the error is a drift shared by neighbouring notes at every time scale (1/f, as measured in human players: Hennig et al. 2011), the rest each note's own; chords drift together. Deterministic: the same part humanizes the same way each render (`seed` picks another way; by default each part gets its own). Works on anything made of a part: `synth(p, humanize(notes, 0.8))`, `drum_machine(KIT_808, humanize(beat, 0.7))`. A guitar: `humanize(&g, 0.8)` before playing it (it replaces `loose_ms`). `demo/paper_angels.cm7` has the same intro and heavy part played perfectly (`intro_robot`) and by people (`intro_human`).

Libraries can give completion a template: a `//@snippet name text` comment (`\n` new line, `\t` indent, `$0` the cursor). Completing `tab` writes out an empty six-string tab in standard tuning.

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
| Effects | FDN reverb (8 lines, Hadamard, modulated), ping-pong delay (tempo-synced), chorus, ADAA tanh drive, RBJ EQ, compressor (soft knee), sidechain pump, true-peak look-ahead limiter, convolution (`fx_convolve`: uniformly partitioned FFT, 256-frame blocks, no latency, any IR length; `modal_ir` builds an IR from modes). |
| Export | `.wav` 24-bit dithered natively; `.mp3` (320k) `.flac` `.ogg` `.opus` `.m4a` via ffmpeg. Songs are mastered to −1 dBTP. |

Measured (tests): saw/square aliasing −56 dB at A7 and −61 dB at A5 (total inharmonic energy below 18 kHz), triangle −84/−101 dB; all filters stable at full resonance and drive.

## Your own synths (`include/voice.h`, `src/voice.c`)

`synth(what, notes)` plays notes on any of: a preset (`PATCH_PLUCK`), a `synth_patch` (`patch(PATCH_PLUCK)` with changes), a **voice function** you wrote, or an `instrument`.

A voice makes one sample of one note; the engine calls it for every sample of every note, 2× oversampled through the same half-band filter as the stock synth, and ends a note when it has been silent for 50 ms after release (or `tail` seconds, 10 by default).

```c
float organ(voice v) {
    float s = saw(v->hz) + 0.5 * square(v->hz * 2);
    s = ladder(s, 300 + 4000 * adsr(0.001, 0.25, 0.2, 0.3) * v->vel, 0.45);
    return s * adsr(0.005, 0.2, 0.7, 0.4) * 0.3;
}

float string(voice v) {                              /* Karplus-Strong */
    float burst = noise() * (v->t < 0.004 ? 1.0 : 0.0);
    return comb(burst, v->hz, 0.997, 0.25) * adsr(0, 0, 1, 0.3) * 0.5;
}

stereo wobble_acid(voice v) {                        /* a preset, changed while it plays */
    synth_patch p = patch(PATCH_ACID_BASS);
    p.cutoff = 300 + 250 * lfo(4);
    return drive(patch_voice(p), 0.3);
}

play(synth(organ, riff()));
instrument dull = instrument_of(keys);  dull.knob[0] = 600;    /* v->knob[0] in the voice */
```

| | |
|---|---|
| The note | `v->hz vel pitch edo gate t held from_hz index rate knob[8] done` |
| Oscillators (band-limited) | `osc(w, hz) saw square pulse(hz, width) triangle sine noise lfo fm(hz, mod) unison(w, hz, n, cents, width)` |
| Envelopes | `adsr(a, d, s, r)` (follows the key), `glide(seconds)`, `slew(x, seconds)` |
| Filters (float or stereo) | `lowpass highpass bandpass ladder (x, hz, res)`, `comb(x, hz, feedback, damping)` |
| Shaping | `drive(x, amount) fold(x, amount) pan(x, where)`, `stereo_of stereo_add stereo_scale` |
| Stock synth inside | `patch_voice(p)`: plays a `synth_patch`; its filter, drive, levels, LFO amounts can change every sample |
| Delay lines | `delay_line d = line(max_s)`, `tap(d, seconds)` (fractional, any number of taps), `feed(d, x)` once per sample: waveguides, flangers, feedback loops |
| Low-level | `allpass(x, a)`, `onepole(x, hz)`, `memory(n)`: per-note floats kept between samples, for work done once per note |

Rules: return a `float` (mono) or a `stereo`. ±1 is full scale, and chords add up, so one note at about 0.3 leaves room. Blocks keep their state by the order they're called in, so call the same blocks every sample: compute both and pick (`s = held ? a : b`) instead of hiding a `saw()` behind an `if`. If the order changes, the engine restarts the affected blocks and warns once. Times passed to blocks are plain seconds (`0.25`): the `250ms` unit means ticks.

`lib/std/guitar.cm7` (`#include <guitar>`) builds physically modelled guitars from these blocks alone (waveguide strings with stiffness and two polarisations, bodies, pickups, an amp and cab written as effects, strumming and picking hands, bends); `demo/guitars.cm7` and `demo/paper_angels.cm7` play it.

**Your own effects**: `effect(sound, fn)` runs a voice function on a sound. Each sample of the sound comes in as `v->in` (a `stereo`); what the function returns goes out. It streams like the built-in effects (live play starts at once, nothing waits for the whole sound), and blocks, `keep` and knobs work as in a note: an amp or a pedal is a few lines.

```c
stereo fuzz(voice v) { return stereo_of(drive(v->in.l, v->knob[0]), drive(v->in.r, v->knob[0])); }
instrument f = { .voice_stereo = fuzz }; f.knob[0] = 6; f.tail = 0.2;   /* tail: seconds it plays on */
s = effect(s, f);
```

A mono function (`float f(voice v)`) runs on each side separately (`v->index` 0 left, 1 right). `v->gate` turns false when the sound ends; `v->done = true` ends the effect. Effects run at `audio.rate` (voices run at twice that).

The editor's ▶ plays a voice function (`float f(voice v)` / `stereo f(voice v)`) on a short phrase (`cm7_audition()`). Measured: a voice's saw aliases −56 dB at A7, the same as the stock synth's; comb strings are in tune within 0.2 cents from A2 to A5; `patch_voice(p)` matches `synth_render(p)` to −100 dB.

## Planned
- interpreter: parses the language into these calls; runs code live in C-omposer
- compiler / CLI: `<name> song.<ext> -o song.mp3`, renders to an audio file
- live playback (needs an audio output library: ALSA/PipeWire dev headers aren't installed yet)
- higher-order (4-point) BLEP for even lower aliasing; wavetable oscillators
- microtonal chord naming; per-note detune (`mnote`) if wanted

`sketch.c` is the original data-type sketch. The editor's syntax tables are in `editor/src/language.c` for now.
