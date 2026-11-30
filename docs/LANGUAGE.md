# Cm7 — language spec

> **Status (2026-12-01).** Implemented: the front end (`lang/src/cm7/`:
> lexer, parser, checker), the interpreter, the standard library in Cm7
> (`lang/lib/prelude.cm7`), safe pointers, durations, notes, overloading,
> default arguments, `keep`, `repeat`, `import`, `main`/`loop`/`loop_count`,
> `chord ± int`. `cm7` renders songs with no C compiler. Not yet: the
> `motion` type, `chord | & ^`, sound blend operators, part operators,
> built-in FLAC/LAME, live play in C-omposer.

Cm7 is a programming language for composing music. It looks like C on
purpose: anyone who has seen C can read a song, and the songs written so
far keep working with few or no changes. But it is its own language: it has
its own grammar, its own types and its own rules, checked by its own
compiler, and **nothing a song does can crash the program running it**.

```
#include <cm7.h>                      // optional: the prelude is always there

sound verse(void) {
    part p = part_new(2bars);
    for (int i = 0; i < 8; i++)
        part_note(&p, i * 0.5b, 0.4b, C3 + i, 90);
    return synth(PATCH_PLUCK, p);
}

void main() {
    tempo(120bpm);
    play(verse());
}
```

## 1. How it runs

One front end, two back ends.

| | |
|---|---|
| **Front end** (lexer, parser, type checker) | Defines the language. Same code for everything below, so every tool agrees on what Cm7 is. |
| **Interpreter** | Runs a checked program. Powers live mode in C-omposer and renders files. |
| **`cm7` the compiler** | `cm7 song.cm7 -o song.mp3`. One self-contained program: parses, checks, runs `main` (and `loop`), renders, encodes. **No gcc, no C toolchain needed**: someone writes a song in Notepad, runs `cm7`, gets an mp3. |
| *later:* native back end | `cm7 --native`: translate to C and build with gcc for speed (heavy voice code). Optional, same results. |

Errors are reported in Cm7's terms, with file, line and column:
`verse.cm7:12:9: part_note wants a duration for its length, got a note`.

## 2. Program structure

* `main()` runs **once**: when compiled to a file, and when played live.
* `loop()` (optional) runs after `main`, **again and again**. It may take the
  pass number: `void loop(int pass)`.
  * live: forever; edits are heard from the next bar.
  * compiled: `loop_count(8);` in `main`, or `cm7 song.cm7 --loop-count 8`.
    Without either, it plays once and the compiler says so. (`loop` is
    always `loop`: the count is a separate setting, never part of its name.)
* Any other function returning `sound`, `part`, `note` or `chord`, or a
  voice, can be played on its own (C-omposer's ▶, `cm7 --call name`).
* `import "drums.cm7";` brings in another file's functions (relative path).
  `#include <cm7.h>` is accepted and ignored.

## 3. Lexical

C's: `//` and `/* */` comments, identifiers, `'c'`, `"strings"`, decimal and
hex numbers (`0.5f`, `10u` suffixes accepted, ignored). Plus:

| Literal | Type | |
|---|---|---|
| `C4` `F#3` `Bb2` `Ebb4` `C-1` | `note` | 12-EDO MIDI pitch (C4 = 60) |
| `1b` `0.5b` `2bar` `2bars` | `duration` | musical time: follows the tempo |
| `250ms` `2s` | `duration` | clock time |
| `120bpm` | `float` | |
| `440hz` | `float` | |

`//show`, `//viz`, `//midi` stay editor markers (comments to the compiler).

All keywords, literal forms and operators live in **one syntax table**
(`lang/src/syntax.def`), read by the compiler and by C-omposer's highlighter,
so changing the syntax is still changing a table.

## 4. Types

**Numbers.** `int` (64-bit, wraps on overflow), `float` (64-bit), `bool`.
For DSP code and hashing, the C sized types are storage types that wrap on
store: `int8_t … int64_t`, `uint8_t … uint64_t` (arithmetic on `uint32_t`
behaves like C: `x * 2654435761u` wraps at 32 bits). `double` = `float`,
`char` = `int8_t`. No undefined behaviour: overflow wraps, `x / 0` and
`x % 0` stop the program with an error at that line.

**Music types**, built in (not structs from a header):

| Type | |
|---|---|
| `note` | one pitch (byte); `n + 7` a fifth up |
| `chord` | up to 8 notes + tuning; `c.notes[1]--`, `c.count` |
| `scale` | root, mode, kind, tuning |
| `duration` | **beats + seconds**: `1b + 250ms` is a duration. Turned into seconds or ticks where it's used, at the tempo there. Fixes today's bug where `adsr(250ms, …)` meant ticks. Plain numbers still work where seconds or ticks are expected. |
| `part` | notes over time; `p.events[i]`, `p.count`, `p.length` |
| `sound` | stereo audio; `s.length`, `s.l[i]`, `s.r[i]` (bounds-checked) |
| `synth_patch`, `envelope`, `osc_params`, `drum_kit`, `sampler`, `instrument`, `voice`, `stereo`, `delay_line` | the engine's, as today |

**Strings.** `string` (immutable text). `const char *` is accepted as a
spelling of it, and string literals are strings.

**Arrays.** `float a[8]`, `note ns[] = { C3, E3, G3 }` (size from the list),
`float m[8][3]`. Always bounds-checked; `len(a)` gives the size (`sizeof a /
sizeof a[0]` still works). Arrays are values: assigning copies.

**Structs and enums.** `struct guitar { … };` then `guitar g;` (the
`typedef struct { … } guitar;` spelling works too). Designated and positional
initialisers, compound literals `(bend){ 2, 0.06, 0.16 }`. Enums as in C. No
unions, no bitfields.

**Functions as values.** A function's name is a value of its type and can be
passed and stored: `synth(organ, notes)`, `instrument i = { .voice = organ }`.

## 5. Pointers, made safe

`*`, `&` and `->` work as in C, so `part_note(&p, …)`,
`void pick(guitar *g, …)` and `g->open` are unchanged. But a Cm7 pointer can
only ever point at something that exists:

* made only with `&` on a variable, field or array element (or `NULL`)
* **keeps what it points to alive**: `&` on a local moves that local to the
  heap if needed, so returning or storing the pointer is fine
* no pointer arithmetic, no casts between pointer types, no `malloc`/`free`
  (memory is managed: values are freed when nothing refers to them)
* `p[i]` only on a pointer into an array, and bounds-checked
* following `NULL` stops the program with an error at that line, never a crash

So a pointer here is "a reference to that thing", nothing more.

## 6. Statements and expressions

C's: blocks, `if`/`else`, `for`, `while`, `do`/`while`, `switch`/`case`
(with fall-through), `break`, `continue`, `return`; all C operators except
the pointer arithmetic above; `?:`, casts between number types, `sizeof`.
Variables are zero when declared without a value. No `goto`.

Additions:
* `repeat (n) { … }`: a block `n` times.
* **Overloading**: functions may share a name with different parameter types
  (this is how `synth()` takes a preset, a patch, a voice or an instrument).
* **Default arguments**: `chord make_chord(string name, int edo = 12)`.
* `keep` locals in voice functions: `keep float phase = 0;` keeps its value
  from one sample to the next for that note (replaces `memory()`).

## 7. Operators on music types

The music types form a small algebra: things you can add a step to, and
differences between them you can add back. For any of them,
`a + (b - a) == b`.

**Notes and chords**

| Expression | Result | |
|---|---|---|
| `note + int`, `note - int` | `note` | steps up / down |
| `note - note` | `int` | the interval in steps: `G4 - C4 == 7` |
| `chord + int`, `chord - int` | `chord` | transpose |
| `chord - chord` | `motion` | **the voice leading from the second chord to the first**: how far each voice moves, matched the shortest way (`C - Am`: the G moves +2 to A, C and E stay). |
| `chord + motion` | `chord` | move each voice by its step (voices counted from the bass up) |
| `motion + motion`, `-motion`, `motion * int` | `motion` | chain, reverse, repeat moves |
| `size(m)` | `int` | total steps moved: the voice-leading distance (`distance()` today) |
| `chord \| chord` | `chord` | all notes of both (a polychord) |
| `chord & chord` | `chord` | the common tones |
| `chord ^ chord` | `chord` | the notes only one of them has |

So `chord - chord` answers the question composers actually ask, "how do I
get from this chord to that one", and the answer is reusable: apply the same
motion to another chord, reverse it, or measure it.

**How `b - a` is worked out**

1. Both chords in one tuning: `b` is spelled into `a`'s (`chord_to_edo`).
2. Each note's **pitch class** counts, not its octave; a step between two
   pitch classes goes the short way round (in 12-EDO: −6 … +6).
3. Find the moves with the **least total movement** such that every voice
   of `a` moves somewhere, and every pitch class of `b` is reached:
   * same number of notes: each voice goes to its own note
   * `b` has fewer: two voices may **merge** onto one note
   * `b` has more: a voice may **split** into two
   Exact search (at most 8 × 8 notes: instant).
4. Ties: fewer voices moving, then the smaller largest move, then upwards.
5. The motion is the list of moves per voice of `a`, from the bass up.
   Applying it moves each voice from its own octave, so `a + (b - a)` has
   exactly `b`'s notes, **voiced as close to `a` as possible** (the voicing a
   pianist would choose).

Example: `Cdim7add9 - Daug6add13`, spelled by the chord reader as
C4 Eb4 F#4 A4 D5 → D4 F#4 Bb4 B4 B5 (pitch classes D, F#, Bb, B):

| voice of Cdim7add9 | goes to | move |
|---|---|---|
| C4 | B | −1 |
| Eb4 | D | −1 |
| F#4 | F# | 0 |
| A4 | Bb | +1 |
| D5 | D | 0 |

Total 3 steps; Eb and D **merge** onto D (five voices into four notes). No
cheaper motion exists: every voice already takes its nearest target. Applied
back: `Cdim7add9 + m` = B3 D4 F#4 Bb4 D5, the same chord voiced closest to
where the hand already is.

Applying a motion to another chord moves voice for voice, so it keeps the
*shape* of the movement, not the harmony: `Am + (F - C)` moves A by 0, C by
+1, E by +2, giving F#m. To move a whole chord by the root motion, transpose:
`Am + (F4 - C4)` is Dm. A motion and a chord with different numbers of
voices is an error at that line.

**Sounds**: blend modes, sample by sample. Where one sound is shorter, it
counts as silence.

| Expression | Blend | What it does |
|---|---|---|
| `a + b` | additive | the plain mix |
| `a - b` | subtractive | a with b phase-inverted: removes what they share (cancel a layer, mid/side tricks, null tests) |
| `a * b` | multiplicative | ring modulation: sum and difference frequencies, metallic, bell-like; with a slow sound, a tremolo/gate shaped by it |
| `a / b` | division | a divided by b, *regularised* so silence in b can't blow up: `a·b / (b² + ε)` with ε tied to b's level. Where b is loud it un-does `a * b`; where b is quiet it fades out |
| `sound * float`, `sound / float` | gain | `s * 0.5`: half the level |

More blend modes (screen, min, max, crossfade …) can come later as
functions: `blend(a, b, BLEND_SCREEN)`.

## 8. The library

Everything songs use today — `play layer rest tempo synth patch drum_machine
pattern one_note mix then repeat fx_* part_* chord_* scale_* make_chord
distance turn mirror …` and the voice blocks (`saw adsr ladder comb line tap
feed …`) — is the standard library, implemented in C inside the compiler and
declared in Cm7 (`lang/lib/prelude.cm7`). math: `sin cos tan atan2 exp log
pow sqrt floor abs min max clamp …` (the `f` spellings `sinf`, `powf` …
work too). `print("x = %d\n", x)` (and `printf`).

## 9. What changes for existing songs

Almost nothing:
* `float *m = memory(1)` → `keep float m = 0;`
* `uint32_t x = …` hashing: works as is.
* helper functions written in plain C style: work as is.
* anything relying on raw memory (pointer arithmetic, `malloc`) is rejected
  with an error that says why.

## 10. Audio files

| Format | How | |
|---|---|---|
| `.wav` | built in | 24-bit |
| `.flac` | built in (own encoder) | lossless, ~half the size |
| `.mp3` | LAME, loaded at run time (`libmp3lame`, 300 KB) | the encoder ffmpeg itself uses for mp3 |
| `.ogg` `.opus` `.m4a` … | `ffmpeg` if it is installed | |

ffmpeg pulls in ~200 libraries (libavcodec alone is 15 MB) to do one
thing we need; LAME is that one thing.

## 11. Open questions

1. `part` operators too? `part + int` transpose, `part * 3` repeat,
   `part + part` layer.
2. `#define`: drop it for `const float PI = 3.14159;`, or keep simple
   `#define NAME value` constants for familiarity?
