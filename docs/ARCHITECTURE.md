# How Cm7 and C-omposer work (and where to change things)

**Cm7** is the language (source files `.cm7`, compiler `cm7`, prelude `cm7.h`).
**C-omposer** is the GTK4 editor for it. Both live in this repo:

```
lang/      Cm7: runtime library (cm7_runtime), the translator, the cm7 CLI, tests
editor/    C-omposer: the GTK editor (links cm7_runtime for scanning/building)
```

## Status (2026-11-28)

| Piece | State |
|---|---|
| Music types (`note`, `scale`, `chord`, EDO tunings) | Done, tested (`test_music`). |
| Sound engine (synth, drums, sampler/chopper, effects, export) | Done, tested (`test_audio`). |
| Your own synths (voice functions, `synth(organ, notes)`) | Done, tested (`test_audio`, `test_source`); template "Make a synth". |
| Cm7 compiler + interpreter (own front end, no gcc) | `lang/src/cm7/` + `lang/lib/prelude.cm7`; tested (`test_cm7`); templates render bit-identical to the old gcc route. Spec: `docs/LANGUAGE.md`. |
| Guitar tech demo | `lang/demo/guitars.cm7`: the `<guitar>` library played: acoustic, classical, a pickup tour, a clean and a heavy electric, a banjo (`cm7 lang/demo/guitars.cm7 -o guitars.mp3`). `lang/demo/paper_angels.cm7`: a whole song on it (a turning arpeggio, a band, a 4/4 + 7/8 heavy section, a fade). |
| Prelude (`play`, `beep`, `synth`, `pattern`, …) | Done: `lang/include/cm7.h` + `lang/src/prelude.c`. |
| "Compiler" | **Not a real compiler yet.** Cm7 source is translated to C line-for-line (note literals and units only) and built with gcc against `cm7_runtime`. Anything that is valid C (plus those extras) works; anything else is a gcc error. |
| Interpreter | **Not started.** Editor "interpreter mode" is the same gcc build, re-run on every edit (cached by text hash). |
| `cm7` CLI | Works: `cm7 song.cm7 -o song.mp3`, `--call fn`, `--list`, `--emit-c`, `--hash`, `--threads n`. |
| Same song, same samples | Done: Cm7's own maths (`lang/src/cm7math.c`) replaces libm's sin, exp, pow, tanh …, so any x86-64 machine renders the same bits (`cm7 --hash` to compare). Tested against glibc (`test_math`, ≤ 2 ulp) and by ear-proof null test (`lang/tools/null_test.py`, below −120 dB); as fast as glibc. |
| Two render threads | Done: notes that share nothing render at the same time, on 2 threads whatever the machine has (a 2011 dual core is the target; the rest of a bigger machine stays free). `cm7 --threads n` uses more for a long export. A voice that only reads globals (a bend table) plays its notes at once too; one that writes them plays them in turn. The sound is bit-identical for any thread count. |
| Play starts at once | Done: live play renders on every thread the machine has while less than 1 s is ready, 3 under 3 s, then 2 (threads not wanted sleep); a start rendering slower than 1.25 × real time waits for 250 ms first instead of stuttering. ▶ stops the editor's background //viz renders (they hold the song lock) and runs them again after. Effects can be written in Cm7 (`effect(sound, voice)`, `v->in`) and stream, so an amp no longer makes play wait for the whole guitar. |
| Libraries | Done: `#include <guitar>` (standard libraries, built in from `lang/lib/std`) and `#include "file.cm7"` (next to the song), loaded before the file that includes them. `<guitar>`: acoustic, classical, electric (8 pickup settings) and banjo as physical models; chords by name, strum/fingerpick patterns, tabs with bends/slides/hammer-ons, amps. 4.6 × real time on 2 threads, play starts within 45 ms. |
| Humanize | Done: `humanize(part, tightness)` in the prelude: 1/f drift shared by neighbouring notes plus each note's own error; 0 loose (~30 ms) .. 1 perfect (within a tick). Works on any part, drums and guitars. Editor: completion knows includes, signature help stays out of strings, `tab` completes to a six-string template. Research for the next guitar work: `docs/GUITAR_RESEARCH.md`. |
| Guitar realism | Done: `<guitar>` bodies are modal impulse responses (`modal_ir`, ~200 modes, two mics) convolved with `fx_convolve` (partitioned FFT, no latency); sympathetic strings (open-string loops on the bridge, stopped while a string is in use); fret buzz (`action(&g, mm)`: a slap against the frets when the swing exceeds the gap). |
| Editor | Highlighting, completion, parameter hints, ▶ per function, `//viz` waveform panels, projects sidebar, themes, templates, visualizer backgrounds. |
| Live audio output | None: everything renders to a file and plays it via `pw-play`/`paplay`/`aplay`. |

### Known drift between the editor and the language

The editor's word list (`editor/src/language.c`) was written before the runtime, so a few entries
highlight/complete but **don't exist** when you build:

- types `duration`, `tempo`, `time_sig`, `instrument`, `track`, `melody`
- keyword `repeat { }` (the translator doesn't know it; `repeat(sound, n)` the *function* does exist). The placeholder keywords `section` and `parallel` are gone: they stopped you naming your own things `section`.
- constants `MAJ MIN DIM AUG SUS2 SUS4 DOM7 MAJ7 MIN7`, `WHOLE HALF QUARTER EIGHTH SIXTEENTH`
- units `hz`, `st`, `ct` are coloured but not translated

Either implement them in `lang/` or delete them from the table; that's a design call.

## The pipeline: what happens to a `.cm7` file

```
song.cm7
  │  src_scan_functions()   lang/src/source.c:273   finds top-level functions, return types,
  │                                                 note/chord params, "//viz" markers
  │  src_translate()        lang/src/source.c:103   C4 → 60, 2b → BEATS(2), 3bars → BARS(3),
  │                                                 250ms → MS(250), 2s → SECONDS(2), 120bpm → 120
  │  src_harness()          lang/src/source.c:379   #include <cm7.h>, your code (main renamed),
  │                                                 one wrapper per playable function, a runner main()
  │  src_build()            lang/src/source.c:427   gcc -std=gnu2x … libcm7_runtime.a -lm
  ▼
runner executable:   ./runner list            → playable function names
                     ./runner call fn out.wav → cm7_run() (lang/src/prelude.c:129) renders fn, limits to −1 dBTP, saves
```

The CLI (`lang/tools/cm7.c`) and the editor (`editor/src/runner.c`) both drive exactly this; the
editor just does it in a background thread and caches the build. Each function render is its own
process, so a crashing song can't take the editor down.

`--info <prefix>` (the editor always passes it, `cm7` never does) also writes `<prefix>.notes` (every note/drum hit/sample in the result, from the `marks` each `sound` carries through mix/then/repeat/trim/play) and `<prefix>.show` (the `//show` values with the song position they were taken at). `editor/src/runinfo.c` reads them for the `//midi` panels and `//show` labels. `//show` works by the translator appending `cm7_show_(line, "x", (x));` to the line; `_Generic` in `cm7.h` picks how each type is printed (`cm7_show_*` in `prelude.c`: add a type there).

A function is **playable** (gets a ▶ / can be `--call`ed) if it has no parameters or only `note`/`chord`
ones (filled with C4 / C major). What its return value turns into: `sound` as is, `part` → beep,
`note`/`chord` → beep, `void`/other → whatever it `play()`ed.

## Where types and functions are defined

There are **two layers**, and adding something to the language usually touches both:

1. **What really exists** (the compiler/runtime): `lang/include/*.h` + `lang/src/*.c`
2. **What the editor knows about** (colour, completion, hints, `.` members): `editor/src/language.c`

### Layer 1: the runtime

| Thing | Declared | Implemented |
|---|---|---|
| `note` (uint8_t), `scale`, `chord`, EDO functions, chord naming, chords from names (`chord_make`) and between tunings (`chord_to_edo`) | `lang/include/music.h` (`note` :32, `scale` :118, `chord` :149) | `lang/src/music.c` |
| Wheels (chromatic / fifths), `distance`, `turn`, `mirror`, intervals, voice leading, P/L/R, `note_snap` | `lang/include/music.h` (`wheel` :235) + generic macros in `cm7.h` | `lang/src/music_math.c` |
| `sound`, `part`, `synth_patch`, `drum_kit`, `sampler`, `song`, presets, effects | `lang/include/audio.h` (`sound` :66, `part` :107, `synth_patch` :172, `song` :275) | `audio_core.c` (sound/part/song/files), `synth.c`, `sampler.c`, `fx.c` |
| Synths written in a song: `voice`, `instrument`, `stereo`, blocks (`saw adsr ladder comb unison patch_voice …`) | `lang/include/voice.h` | `lang/src/voice.c` (engine + blocks); DSP shared with the stock synth in `lang/src/synth_dsp.h` |
| Prelude: `play layer rest tempo beep beep_chord synth patch instrument_of drum_machine load_sample pattern one_note one_chord chord_of make_chord mix then repeat` | `lang/include/cm7.h` | `lang/src/prelude.c` |
| Note literals & units (`C4`, `2b`, `120bpm`) | — | `lang/src/source.c`: `note_literal()` :85, unit table :170 |
| Playability rules, `//viz` | `lang/include/source.h` | `lang/src/source.c` |

Every song is compiled with `#include <cm7.h>`, which pulls in `audio.h` and `music.h`, so **anything
declared in those three headers is callable from Cm7**.

### Layer 2: the editor's view of the language — `editor/src/language.c`

- `words[]` (:130) — one row per keyword / type / built-in / constant:
  `{ word, category, detail, doc, snippet, type, members }`.
  - `detail` for a built-in is its signature, e.g. `"sound beep(note n, uint32_t length)"`; the
    parameter-hint popup parses it, so write it as a real C prototype.
  - `snippet`: `$0` = cursor, `\n` newline, `\t` indent.
  - `members`: for types, a `LangMember` list (`scale_members` :31 etc.) shown after `.`/`->`.
    Mirror the struct in `music.h`/`audio.h`.
- `number_units[]` (:360) — which suffixes colour as units.
- `cm7_language` (:374) — name, `.cm7` extension, comment/string style, note-literal rules,
  indent, auto-pairs, completion trigger length.

Your own `typedef`/`struct`/functions in a song are found automatically (`editor/src/symbols.c`); no table needed.

### Recipes

**Add a built-in function** (e.g. `sound arp(chord c, uint32_t step)`):
1. Declare it in `lang/include/cm7.h`, implement it in `lang/src/prelude.c` (or in `audio.h`/`fx.c` if it's engine-level).
2. Add a row in `words[]` with `TOK_BUILTIN`, signature as `detail`, return type as `type`.
3. Optional: a test in `lang/tests/`.

**Add a type**: define it in `music.h`/`audio.h` (behaviour in the matching `.c`), then a `TOK_MUSIC_TYPE` row + a `LangMember` list in `language.c`.

**Add a constant**: `enum`/`#define` in a header, then a `CONST(...)` row.

**Add a unit** (e.g. `440hz`): add the rewrite in `src_translate()`'s unit table (`source.c` :170) and make sure the suffix is in `number_units[]`.

**Rename something / change syntax**: the editor side is just the tables. The language side is whatever
`src_translate()` rewrites plus C itself; deeper syntax changes (new keywords, `fn` instead of `void`)
need either translator rules or, eventually, the real parser/interpreter.

## How the editor works

| File | Job |
|---|---|
| `main.c` | The window: tabs (`Doc` = one tab: editor, file, runner, export path; `Window` = header bar, output, status bar, sidebar, run mode), open/save, unsaved-changes prompts, templates, export, run modes, actions & shortcuts (`window_new`, `doc_new`). Only the visible tab does live work. |
| `editor.c` / `.h` | The code widget (`ComposerEditor`): `GtkTextView` subclass, the per-change update (re-lex → symbols → tags → brackets → gutter → completion), auto-indent/pairs, gutter with line numbers and ▶, `//viz` panels drawn in the text layer. Highlighting is re-lexed in full but **re-tagged only where tokens changed**: touching tags across the whole buffer makes GTK re-lay out every line (the theme's bold/italic tags affect text size). Everything attached to the view is torn down in the view's `dispose`. |
| `lexer.c` | Table-driven tokenizer: reads only `Language` (no hard-coded keywords). |
| `tokens.h` | Token categories (`TOK_KEYWORD`, `TOK_NOTE`, …). Add one here + a style in `theme.c`. |
| `language.c` | ★ The syntax tables (above). |
| `symbols.c` | Finds your typedefs/structs/enums/#defines/variables/functions for colouring & completion. |
| `completion.c` | Completion popup, incl. `a.b->c` member chains. A name resolves to the declaration *in scope at the cursor* (`symbols_lookup_at`), so `c` in one function isn't another function's `c`. Array fields insert `[]`. The fields come from the `LangMember` tables in `language.c`: keep them in step with the structs. |
| `sighelp.c` | Parameter-hint popup inside `( )`. |
| `runner.c` | Background build (thread + hash cache), render (subprocess `runner call fn out.wav --info …`), playback. |
| `runinfo.c` | Reads a render's `.notes` / `.show` side files for `//midi` and `//show`. |
| `theme.c` / `theme.h` | ★ Colours & fonts: built-in defaults (`default_styles` :24) + INI theme loader (format in `theme.h`). |
| `themes/*.ini` | Bundled themes; yours go in `~/.config/c-omposer/themes/`. |
| `settings.c`, `prefs.c` | `~/.config/c-omposer/settings.ini` and the Preferences dialog. |
| `sidebar.c` | Projects sidebar (folders, samples, snippets, drag & drop). |
| `visuals.c` | Optional background image / audio visualizers (off = zero cost). |
| `templates/*.cm7` | "New from template"; embedded at build time (list them in `editor/CMakeLists.txt` `TEMPLATE_NAMES`). |
| `icons/hicolor/…` | App icon (`apps/dev.composer.CComposer.svg`, the logo) and the hammer button icon. |
| `data/*.desktop` | Menu/dock entry; `cmake --install` puts it, the icon and the binary in place. |

**Run modes** (`main.c`): *Compiler* (🔨, Ctrl+B) builds, renders `main()` to your chosen file and plays it.
*Interpreter* (▶, F5) builds and plays `main()`; while this mode is on, each edit (50 ms debounce)
rebuilds and re-renders every `//viz` function so the panels stay live.

## Build & test

```sh
cmake -B build -G Ninja && cmake --build build
(cd build && ctest)                     # test_music, test_audio, test_source
xvfb-run -a ./build/editor/test_tabs    # the window code: tabs, prompts, closing
xvfb-run -a ./build/editor/test_completion  # what the "." popup offers
xvfb-run -a ./build/editor/bench_editor # timings: open, type, move the cursor
xvfb-run -a ./build/editor/screenshot song.cm7 out.png --at main 1.5   # what the editor shows, 1.5 s into main()
./build/editor/C_omposer
./build/lang/cm7 song.cm7 -o song.mp3
```
