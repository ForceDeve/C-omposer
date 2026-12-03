# Streaming: live play and compiling are the same render

▶ plays a song while it renders, so sound starts at once (a few
milliseconds of rendering, then the sound server's ~50 ms). 🔨 and `cm7`
write the same song to a file. Both go through one renderer, so **the file
is sample for sample what you heard live** (`lang/tests/test_stream.c`,
`editor/tests/test_live.c` check this bit for bit).

## Sounds are recipes

While a song's code runs (`main`, `loop`, a function you ▶), `synth()`,
`fx_reverb()`, `mix()`, `play()` … don't render anything: they build a
recipe, a graph of nodes ("this synth playing this part", "reverb on
that", "these sounds, each starting here"). The renderer
(`lang/src/stream.c`) plays the recipe from frame 0, in order:

- **Block by block, any block size.** Every node is sample-sequential and
  anything block-based (the limiter's peak check, a voice's notes taking
  turns) uses a fixed grid from the node's own frame 0. Reading 1 frame
  at a time or 100 000 gives the same samples.
- **Sums add in placement order,** so floating point comes out the same
  however the work was scheduled.
- **On every core.** While a node renders, its children render ahead on a
  thread pool; the notes of a synth render in parallel into their own
  buffers and are added in note order.
- **Once per recipe.** Nodes are content-hashed (128 bit); identical
  recipes in one song render once and are read twice. `band()` called
  twice, or a `loop()` pass identical to the last one, costs nothing more.
  Anything that would change the sound (a global the voice reads,
  `rand()`, an effect, the tempo) is part of the hash, so a pass is only
  reused when it would sound the same.
- **Only what's needed.** Reading a sound's samples or `.frames` from
  Cm7, `sound_peak`, `sound_reverse`, `sound_pitch`, `sound_trim`,
  `sound_save` and `//show` render that sound right then (`.length` is
  free). Everything else waits until it's played.

Compile: `cm7_master()` puts `main()` and its `loop_count()` passes on a
stream, closes it and reads it to the end through the master limiter.
Live: the editor puts `main()` on a stream, adds `loop()` passes a few
seconds ahead of the playhead (forever, unless `loop_count()` says), and
reads it into a ring the audio thread drains to PulseAudio/PipeWire (or
`pw-cat` / `pacat` / `aplay`).

## Voices and the song

A voice function runs while its sound renders: later than the `synth()`
call, maybe on another thread, maybe while the song's code goes on. So a
voice keeps, from the moment `synth()` was called:

- **the globals it uses** (found by reading its code and everything it
  calls). It sees them as they were at `synth()`; what it writes stays its
  own. The song's code can change them for the next `synth()` (the guitar
  demo writes `bends[]` before each solo).
- **the tempo** (durations inside the voice);
- **its own random numbers**: `rand()` is Cm7's own, the same every
  render, and each `synth()` gets its own stream split off the song's.

What changed for songs:

- A voice can't pass values to the song or to *other* `synth()` calls
  through globals any more (it has its own copy). Drive per-note variation
  from the song: set a global or a knob before `synth()`.
- `rand()` gives different numbers than C's did (it is reproducible now).
- `play()`, `layer()`, `rest()`, `tempo()` and `loop_count()` inside a
  voice are ignored with a warning: the song has moved on.
- Voices whose notes share state (globals, `rand()`) render their notes
  one at a time in a fixed order; others render notes in parallel.

## Switches

`CM7_THREADS=n` (render threads, default: cores), `CM7_STREAM_DEBUG=1`
(what renders whole, and how), `COMPOSER_AUDIO_OUT=null` (live play into
nowhere at a device's pace: tests), `CM7_JIT=0`.

## Not yet

- Voices that read globals take turns (their copies are swapped into the
  one set of globals). Addressing globals through a per-thread base would
  let them run in parallel too.
- Editing while it plays: the next pass could come from the new code
  (recipes that didn't change keep playing, from cache).
- A quality setting (oversampling), the same for live and compile.
