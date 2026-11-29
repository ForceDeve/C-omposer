# C-omposer

**Cm7** (named after the chord), a C-like language for music composition, and **C-omposer**, the editor built for it.

| Folder | What it is |
|---|---|
| `editor/` | **C-omposer**, a GTK4 editor with music-aware highlighting and autocomplete. It will use the interpreter for live-coding mode. |
| `lang/` | **Cm7**, the language (source files: `.cm7`). It holds the runtime (music types, sound engine, prelude) and the `cm7` compiler, which renders songs to audio files from the terminal so any editor works. A real interpreter comes later. |

## Using the editor

- **Tabs**: every file opens in a tab of the same window (an already-open file is just focused; an untouched template tab is reused). Ctrl+N/Ctrl+T new tab, Ctrl+W close, Ctrl+PgUp/PgDn or Ctrl+Tab switch, Alt+1…9 jump, middle-click closes, drag to reorder. Unsaved tabs ask before closing. *☰ → New window* (Ctrl+Shift+N) for a second window.
- **Header bar**: **▶** runs `main()` live in the interpreter (F5); **🔨** compiles the song to an audio file and plays it (Ctrl+B; asks where once, *☰ → Export audio as…* to change; mp3, wav, flac, ogg, opus or m4a by extension); **■** stops. The lit button is the current mode: in interpreter mode `//viz` panels and background visuals stay live as you type.
- **Templates** live in *☰ → New from template*: *Basic C program* (the default), *Test functions*, and your own. *Save this file as a template…* adds one to `~/.config/c-omposer/templates/`. Unsaved work is never replaced: a template opens in a new tab instead.
- **▶ in the margin** plays any function on its own: no arguments, or only `note`/`chord` arguments (played with C4 / a C major chord). Functions returning a `part`, `note` or `chord` are played with a plain beep. Click ■ to stop.
- **`//midi`** after a function's closing brace (with or without `//viz`: `} //viz //midi`): a piano roll of what it played. Notes at their real pitch (31-EDO too), drums in their own lane, loaded samples as a purple bar with the file name, a playhead while it plays.
- **`//show`** at the end of a line shows what the variable it declares/assigns holds (or name it: `//show c, n`): a chord's name, notes and EDO, a note's name and Hz, a part's notes with their velocities, a sound's length and peak, a scale, a synth patch, numbers. In a loop: one value is shown as is; values that change while main() `play()`s follow the playback; otherwise `?` and hovering lists every value. (A `note` has no volume: loudness lives on the event that plays it, so it shows up as each note's velocity in a part.)
- **Output** panel: compiler errors (pointing at your file and line), `printf` output, render times.

- **Parameter hints**: inside a call's `( )` a popup shows what goes there: types and names, with the argument you're typing highlighted (your own functions and all built-ins).
- **Projects sidebar** (F9): a project is a folder for songs, code snippets and samples. *New project…* creates `samples/`, `snippets/` and `main.cm7`. Double-click opens code or previews a sample; right-click inserts a snippet or `load_sample("samples/…")` at the cursor; samples can be dragged into the code. Songs run inside the project folder, so relative sample paths work.
- **Themes** (Preferences, Ctrl+,): INI files in the same format as FHI's (an FHI theme works as is). Bundled: C-omposer Dark/Light, Catppuccin Mocha, Dracula, Gruvbox Dark, Nord, Solarized Light, Pastel Pink. Your own go in `~/.config/c-omposer/themes/`; every key is optional, including per-token syntax colours. See `editor/themes/c-omposer-dark.ini` for all keys.
- **Interpreter-mode background** (Preferences): a picture behind the code (dimmable) and/or an audio visualizer (spectrum bars, oscilloscope, radial spectrum, particles) that follows whatever is playing. Off by default; while off nothing is loaded or animated.

From a terminal, the same compiler: `./build/lang/cm7 song.cm7 -o song.mp3` (`--call chorus` renders one function, `--list` shows what's playable).

How it runs today: your code is translated (note literals `C4`, units `1b` `2bars` `120bpm` `250ms`) and compiled with gcc against the engine in the background, and each function runs in its own process, so a crashing song can't take the editor down. A real interpreter can replace that backend later without changing the editor.

How it all fits together, and where to add types/functions or change the editor: [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

## Build

Needs GTK 4.8+, CMake 3.20+ and gcc (songs are compiled with it). ffmpeg is optional (mp3/flac/ogg); playback uses `pw-play`, `paplay` or `aplay`.

```sh
cmake -B build -G Ninja && cmake --build build
./build/editor/C_omposer
```

## Branches

`main` is always buildable. Work happens on short branches named `editor/<feature>` or `lang/<feature>`, which merge back into `main`.
