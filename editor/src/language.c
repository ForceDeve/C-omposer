/*
 * language.c — ★ THE SYNTAX DEFINITION ★
 *
 * Everything that makes the language look like C-with-music lives here:
 *   - comment / string / preprocessor style
 *   - operators and punctuation
 *   - note literals (C4, F#3, Bb2) and number units (120bpm, 500ms, 2b)
 *   - keywords, base types, music types (with their fields), built-in
 *     functions and constants, each with the docs/snippets shown by the
 *     autocompletion popup
 *   - editor behaviour (indent string, auto-closed pairs, ...)
 *
 * Want `fn` instead of `void`, `#` comments, or `loop` instead of `repeat`?
 * Change the tables below and rebuild; nothing else needs to change.
 *
 * NOTE: note/scale/chord and their fields mirror lang/include/music.h;
 * voice/instrument/stereo mirror lang/include/voice.h.
 * Built-ins here are what the editor knows about (completion, hover docs);
 * the language itself takes them from lang/lib/prelude.cm7.
 */
#include "language.h"

#include <glib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  Fields of the built-in music types (shown after '.' / '->')        */
/* ------------------------------------------------------------------ */

/* note is a bare byte (uint8_t), so it has no fields. */

static const LangMember scale_members[] = {
    { "root", "note",    "Root note of the scale" },
    { "mode", "uint8_t", "Mode (IONIAN, DORIAN, ...); mode++ wraps around" },
    { "kind", "uint8_t", "Scale family (SCALE_MAJOR, SCALE_PENTATONIC, ...)" },
    { "edo",  "uint8_t", "Tuning: steps per octave (0 = 12; try 31)" },
    { NULL }
};

static const LangMember chord_members[] = {
    { "notes", "note[8]", "The notes, lowest first: c.notes[0] is the bass, c.notes[1] the next one up. "
                          "c.notes[1]++ raises that note a step (Cmaj -> Caug when it's the fifth... try it), "
                          "c.notes[2] = G4 replaces it. Only the first c.count are used." },
    { "count", "uint8_t", "How many notes are used (up to 8). chord_add(&c, n) adds one." },
    { "edo",   "uint8_t", "Tuning of the notes (0 = 12). chord_to_edo(c, 31) converts." },
    { NULL }
};

static const LangMember note_event_members[] = {
    { "pitch",    "note",     "The note (in the tuning given by edo)" },
    { "velocity", "uint8_t",  "How hard it's played, 1..127: its loudness" },
    { "start",    "uint32_t", "When it starts, in ticks from the part's start (960 per beat: BEATS(2))" },
    { "length",   "uint32_t", "How long it's held, in ticks (BEATS(0.5) = an eighth)" },
    { "edo",      "uint8_t",  "Tuning of pitch (0 = 12)" },
    { NULL }
};

static const LangMember osc_members[] = {
    { "wave",          "uint8_t", "WAVE_SAW, WAVE_SQUARE, WAVE_TRIANGLE, WAVE_SINE, WAVE_NOISE" },
    { "level",         "float",   "0..1" },
    { "semitones",     "float",   "Transpose" },
    { "cents",         "float",   "Fine tune" },
    { "pulse_width",   "float",   "Square only, 0.05..0.95" },
    { "unison",        "uint8_t", "Voices, 1..7" },
    { "unison_detune", "float",   "Cents between the outermost voices" },
    { "unison_width",  "float",   "Stereo spread 0..1" },
    { NULL }
};

static const LangMember drum_kit_members[] = {
    { "kick_tune",   "float", "Hz of the kick's body, ~40-70" },
    { "kick_punch",  "float", "Pitch sweep amount, 0..1" },
    { "kick_decay",  "float", "Seconds" },
    { "kick_drive",  "float", "0..1" },
    { "snare_tune",  "float", "Hz of the snare's body, ~150-250" },
    { "snare_snap",  "float", "Noise amount, 0..1" },
    { "snare_decay", "float", "Seconds" },
    { "hat_decay",   "float", "Closed hat, seconds" },
    { "tone",        "float", "Overall brightness 0..1" },
    { "gain",        "float", "dB" },
    { NULL }
};

static const LangMember sampler_members[] = {
    { "root",       "note",     "The pitch the sample was recorded at" },
    { "root_edo",   "uint8_t",  "Tuning of root (0 = 12)" },
    { "env",        "envelope", "Attack, decay, sustain, release" },
    { "gain",       "float",    "dB" },
    { "pan",        "float",    "-1 left .. 1 right" },
    { "loop",       "bool",     "Loop while a note is held" },
    { "loop_start", "uint32_t", "Frames" },
    { "loop_end",   "uint32_t", "Frames; 0 = the end of the sample" },
    { "pitched",    "bool",     "false: every note plays at the original speed" },
    { "n_slices",   "int",      "Slice mode: how many slices" },
    { "slice_base", "note",     "Slice mode: the note that plays slice 0" },
    { NULL }
};

static const LangMember duration_members[] = {
    { "beats", "float", "Length in beats (1.0 = one quarter note in 4/4)" },
    { NULL }
};

static const LangMember tempo_members[] = {
    { "bpm", "float", "Beats per minute" },
    { NULL }
};

static const LangMember time_sig_members[] = {
    { "beats", "char", "Beats per bar (top number)" },
    { "unit",  "char", "Note value of one beat (bottom number)" },
    { NULL }
};

/* Your own synths (lang/include/voice.h). */
static const LangMember instrument_members[] = {
    { "voice",        "voice_fn",  "The voice function: float organ(voice v)" },
    { "voice_stereo", "voice_fn_stereo", "Or a stereo one: stereo wide(voice v)" },
    { "knob",         "float[8]",  "Handed to every note as v->knob[0..7]: one voice, many sounds" },
    { "gain",         "float",     "dB" },
    { "tail",         "float",     "Longest a note may ring after its key is let go, seconds (0 = 10)" },
    { NULL }
};

static const LangMember voice_members[] = {
    { "hz",      "float",    "The note's pitch in Hz (any tuning)" },
    { "vel",     "float",    "Velocity 0..1" },
    { "pitch",   "note",     "The note itself" },
    { "edo",     "uint8_t",  "Its tuning (0 = 12)" },
    { "gate",    "bool",     "true while the key is held" },
    { "t",       "double",   "Seconds since the note started" },
    { "held",    "float",    "Seconds the key is held for" },
    { "from_hz", "float",    "The previous note's pitch (0 for the first): for glide" },
    { "index",   "uint32_t", "Which note of the part: 0, 1, 2, ..." },
    { "rate",    "float",    "Samples per second the voice runs at (2x the song's)" },
    { "knob",    "float[8]", "The instrument's knobs: v->knob[0]" },
    { "done",    "bool",     "Set it to end the note now" },
    { NULL }
};

static const LangMember stereo_members[] = {
    { "l", "float", "Left" }, { "r", "float", "Right" },
    { NULL }
};

static const LangMember track_members[] = {
    { "name",       "char*",      "Display name of the track" },
    { "instrument", "instrument", "Instrument the track plays on" },
    { "volume",     "char",       "Track volume (0-127)" },
    { NULL }
};

static const LangMember melody_members[] = {
    { "notes",  "note*", "Notes of the melody, in order" },
    { "length", "int",   "Number of notes" },
    { NULL }
};

static const LangMember sound_members[] = {
    { "frames", "uint32_t", "Frames of audio, including reverb/release tails" },
    { "length", "uint32_t", "Musical length in frames (what play() advances by)" },
    { NULL }
};

static const LangMember part_members[] = {
    { "events", "note_event[]", "The notes, in the order they were added: p.events[0].pitch, "
                                "p.events[2].velocity = 127. Only the first p.count are used." },
    { "count",  "uint32_t", "Number of notes" },
    { "length", "uint32_t", "Length in ticks (960 per beat)" },
    { NULL }
};

static const LangMember synth_members[] = {
    { "osc",               "osc_params[2]", "The two oscillators: s.osc[0].wave, s.osc[1].semitones ..." },
    { "cutoff",            "float",    "Filter cutoff in Hz" },
    { "resonance",         "float",    "0..1 (1 = self-oscillation)" },
    { "drive",             "float",    "Saturation into the filter, 0..1" },
    { "filter",            "uint8_t",  "FILTER_LADDER, FILTER_LOWPASS, ..." },
    { "filter_env_amount", "float",    "Envelope to cutoff, in octaves" },
    { "amp_env",           "envelope", "Loudness envelope" },
    { "filter_env",        "envelope", "Filter envelope" },
    { "glide",             "float",    "Seconds to slide between notes" },
    { "drift",             "float",    "Cents of analog pitch wander" },
    { "gain",              "float",    "Output level in dB" },
    { "pan",               "float",    "-1 left .. 1 right" },
    { "fm",                "float",    "Osc 2 phase-modulates osc 1" },
    { "sub",               "float",    "Sine one octave down" },
    { "noise",             "float",    "White noise level" },
    { "lfo_rate",          "float",    "LFO speed in Hz" },
    { "lfo_pitch",         "float",    "Vibrato depth in cents" },
    { "lfo_filter",        "float",    "LFO to cutoff, in octaves" },
    { "lfo_pulse_width",   "float",    "LFO to square pulse width" },
    { "fm_env",            "float",    "0..1: how much FM follows the filter envelope" },
    { "key_track",         "float",    "0..1: cutoff follows pitch" },
    { "velocity_to_filter","float",    "Octaves of cutoff at full velocity" },
    { "velocity_to_amp",   "float",    "0..1: how much velocity changes loudness" },
    { NULL }
};

static const LangMember envelope_members[] = {
    { "attack",  "float", "Seconds" }, { "decay", "float", "Seconds" },
    { "sustain", "float", "Level 0..1" }, { "release", "float", "Seconds" },
    { NULL }
};

/* ------------------------------------------------------------------ */
/*  Reserved words                                                      */
/*  { word, category, detail, doc, snippet, type, members }             */
/* ------------------------------------------------------------------ */

#define KW(w)            { w, TOK_KEYWORD, "keyword", NULL, NULL, NULL, NULL }
#define KW_S(w, snip)    { w, TOK_KEYWORD, "snippet", NULL, snip, NULL, NULL }
#define TYPE(w)          { w, TOK_TYPE,    "type",    NULL, NULL, NULL, NULL }
#define CONST(w, t, doc) { w, TOK_CONSTANT, t, doc, NULL, t, NULL }

static const LangWord words[] = {
    /* --- C keywords --------------------------------------------------- */
    KW_S("if",     "if ($0) {\n\t\n}"),
    KW_S("else",   "else {\n\t$0\n}"),
    KW_S("for",    "for (int i = 0; i < $0; i++) {\n\t\n}"),
    KW_S("while",  "while ($0) {\n\t\n}"),
    KW_S("switch", "switch ($0) {\n\tcase :\n\t\tbreak;\n}"),
    KW("do"), KW("case"), KW("default"), KW("break"), KW("continue"),
    KW("return"), KW("goto"), KW("sizeof"), KW("typedef"), KW("struct"),
    KW("union"), KW("enum"), KW("const"), KW("static"), KW("extern"),
    KW("volatile"), KW("register"), KW("inline"), KW("restrict"),

    /* --- C base types ------------------------------------------------- */
    TYPE("void"), TYPE("char"), TYPE("short"), TYPE("int"), TYPE("long"),
    TYPE("float"), TYPE("double"), TYPE("signed"), TYPE("unsigned"),
    TYPE("bool"),
    TYPE("uint8_t"), TYPE("int8_t"), TYPE("uint16_t"), TYPE("int16_t"),

    /* --- music keywords (semantics are up to the future runtime) ------ */
    { "repeat",   TOK_MUSIC_KEYWORD, "repeat (n) { }",
      "Run the block n times.", "repeat ($0) {\n\t\n}", NULL, NULL },

    /* --- music types -------------------------------------------------- */
    { "note",       TOK_MUSIC_TYPE, "music type", "A pitch in one byte (MIDI number, C4 = 60). n++ is a semitone up.",
      NULL, NULL, NULL },
    { "wheel",      TOK_MUSIC_TYPE, "music type", "WHEEL_CHROMATIC or WHEEL_FIFTHS: which clock face distance(), turn() ... count on.",
      NULL, NULL, NULL },
    { "scale",      TOK_MUSIC_TYPE, "music type", "Root + mode + kind (3 bytes); its notes are computed.",
      NULL, NULL, scale_members },
    { "chord",      TOK_MUSIC_TYPE, "music type", "Up to 8 notes: c.notes[0] .. c.notes[c.count - 1]. "
      "Its name and root are computed: chord_name(&c, buf, sizeof buf), chord_root(&c).",
      NULL, NULL, chord_members },
    { "note_event", TOK_MUSIC_TYPE, "music type", "One note of a part: pitch, velocity, start, length.",
      NULL, NULL, note_event_members },
    { "osc_params", TOK_MUSIC_TYPE, "music type", "One oscillator of a synth_patch.",
      NULL, NULL, osc_members },
    { "duration",   TOK_MUSIC_TYPE, "music type", "A length of time measured in beats.",
      NULL, NULL, duration_members },
    { "tempo",      TOK_MUSIC_TYPE, "music type", "Speed of the music in BPM.",
      NULL, NULL, tempo_members },
    { "time_sig",   TOK_MUSIC_TYPE, "music type", "Time signature, e.g. 4/4 or 6/8.",
      NULL, NULL, time_sig_members },
    { "instrument", TOK_MUSIC_TYPE, "music type", "A synth you wrote: a voice function plus knobs, gain and tail. "
      "instrument_of(organ) makes one; synth(ins, notes) plays it.",
      NULL, NULL, instrument_members },
    { "voice",      TOK_MUSIC_TYPE, "music type", "The note a voice function is playing: v->hz, v->vel, v->gate, v->t, v->knob[0]. "
      "float organ(voice v) { return saw(v->hz) * adsr(0.01, 0.2, 0.7, 0.3) * 0.3; }",
      NULL, NULL, voice_members },
    { "delay_line", TOK_MUSIC_TYPE, "music type", "A note's delay line, from line(): tap() reads it, feed() writes it.",
      NULL, NULL, NULL },
    { "stereo",     TOK_MUSIC_TYPE, "music type", "One stereo sample: s.l, s.r. A voice may return one.",
      NULL, NULL, stereo_members },
    { "track",      TOK_MUSIC_TYPE, "music type", "One part / voice of the piece.",
      NULL, NULL, track_members },
    { "melody",     TOK_MUSIC_TYPE, "music type", "An ordered sequence of notes.",
      NULL, NULL, melody_members },
    { "sound",      TOK_MUSIC_TYPE, "music type", "Rendered stereo audio. Effects take one and return one.",
      NULL, NULL, sound_members },
    { "part",       TOK_MUSIC_TYPE, "music type", "Notes over time: a melody, chords or a drum pattern.",
      NULL, NULL, part_members },
    { "synth_patch", TOK_MUSIC_TYPE, "music type", "A synth sound: oscillators, filter, envelopes.",
      NULL, NULL, synth_members },
    { "envelope",   TOK_MUSIC_TYPE, "music type", "Attack, decay, sustain, release.",
      NULL, NULL, envelope_members },
    { "drum_kit",   TOK_MUSIC_TYPE, "music type", "Drum synth settings.", NULL, NULL, drum_kit_members },
    { "sampler",    TOK_MUSIC_TYPE, "music type", "Plays a sample (or its slices) from notes.", NULL, NULL, sampler_members },
    { "song",       TOK_MUSIC_TYPE, "music type", "The timeline main() plays sections onto.", NULL, NULL, NULL },

    /* --- built-in functions ------------------------------------------- */
    { "play",           TOK_BUILTIN, "void play(sound s)",
      "Play a section on the song, then move past it.", "play($0)", "void", NULL },
    { "layer",          TOK_BUILTIN, "void layer(sound s)",
      "Play on top of what's there, without moving on.", "layer($0)", "void", NULL },
    { "rest",           TOK_BUILTIN, "void rest(uint32_t ticks)",
      "Silence, e.g. rest(2b).", "rest($0)", "void", NULL },
    { "tempo",          TOK_BUILTIN, "void tempo(double bpm)",
      "Tempo from here on, e.g. tempo(120bpm).", "tempo($0)", "void", NULL },
    { "beep",           TOK_BUILTIN, "sound beep(note n, uint32_t length)",
      "A plain C-style beep: beep(C4, 1b).", "beep($0)", "sound", NULL },
    { "beep_chord",     TOK_BUILTIN, "sound beep_chord(chord c, uint32_t length)", NULL, "beep_chord($0)", "sound", NULL },
    { "beep_part",      TOK_BUILTIN, "sound beep_part(part p)", "Play notes with a plain beep.", "beep_part($0)", "sound", NULL },
    { "synth",          TOK_BUILTIN, "sound synth(what, part p)",
      "Play notes on a synth: a preset (PATCH_PLUCK), a synth_patch (patch(PATCH_PLUCK) with changes), "
      "your own voice function (organ) or an instrument.", "synth($0)", "sound", NULL },
    { "patch",          TOK_BUILTIN, "synth_patch patch(patch_preset preset)",
      "A preset's settings to change: synth_patch p = patch(PATCH_ACID_BASS); p.cutoff = 500;", "patch($0)", "synth_patch", NULL },
    { "instrument_of",  TOK_BUILTIN, "instrument instrument_of(voice function)",
      "Wrap a voice function to give it knobs, gain and a tail: instrument i = instrument_of(organ); i.knob[0] = 300;",
      "instrument_of($0)", "instrument", NULL },

    /* --- synth blocks: only inside a voice function (lang/include/voice.h) --- */
    { "osc",       TOK_BUILTIN, "float osc(waveform w, float hz)", "Band-limited oscillator: osc(WAVE_SAW, v->hz).", "osc($0)", "float", NULL },
    { "saw",       TOK_BUILTIN, "float saw(float hz)", "Band-limited saw, -1..1.", "saw($0)", "float", NULL },
    { "square",    TOK_BUILTIN, "float square(float hz)", "Band-limited square.", "square($0)", "float", NULL },
    { "pulse",     TOK_BUILTIN, "float pulse(float hz, float width)", "Square with a pulse width 0.05..0.95.", "pulse($0)", "float", NULL },
    { "triangle",  TOK_BUILTIN, "float triangle(float hz)", NULL, "triangle($0)", "float", NULL },
    { "sine",      TOK_BUILTIN, "float sine(float hz)", NULL, "sine($0)", "float", NULL },
    { "noise",     TOK_BUILTIN, "float noise(void)", "White noise, -1..1.", "noise()", "float", NULL },
    { "lfo",       TOK_BUILTIN, "float lfo(float hz)", "Slow sine, -1..1: p.cutoff = 300 + 250 * lfo(4).", "lfo($0)", "float", NULL },
    { "fm",        TOK_BUILTIN, "float fm(float hz, float mod)",
      "Sine whose phase is pushed by mod (radians): fm(v->hz, 2 * sine(v->hz * 3.5)) is a bell.", "fm($0)", "float", NULL },
    { "unison",    TOK_BUILTIN, "stereo unison(waveform w, float hz, int voices, float detune_cents, float width)",
      "Up to 7 detuned copies spread in stereo: unison(WAVE_SAW, v->hz, 7, 40, 1) is a supersaw.", "unison($0)", "stereo", NULL },
    { "adsr",      TOK_BUILTIN, "float adsr(float attack, float decay, float sustain, float release)",
      "Envelope 0..1 that follows the key. Times in seconds.", "adsr($0)", "float", NULL },
    { "glide",     TOK_BUILTIN, "float glide(float seconds)", "Pitch in Hz sliding from the previous note to this one.", "glide($0)", "float", NULL },
    { "slew",      TOK_BUILTIN, "float slew(float x, float seconds)", "x, smoothed.", "slew($0)", "float", NULL },
    { "lowpass",   TOK_BUILTIN, "lowpass(float or stereo x, float hz, float res)", "12 dB filter; res 0..1.", "lowpass($0)", "float", NULL },
    { "highpass",  TOK_BUILTIN, "highpass(float or stereo x, float hz, float res)", NULL, "highpass($0)", "float", NULL },
    { "bandpass",  TOK_BUILTIN, "bandpass(float or stereo x, float hz, float res)", NULL, "bandpass($0)", "float", NULL },
    { "ladder",    TOK_BUILTIN, "ladder(float or stereo x, float hz, float res)",
      "24 dB Moog-style ladder; rings on its own at res 1.", "ladder($0)", "float", NULL },
    { "comb",      TOK_BUILTIN, "float comb(float x, float hz, float feedback, float damping)",
      "Tuned feedback comb: a noise burst in it is a plucked string.", "comb($0)", "float", NULL },
    { "drive",     TOK_BUILTIN, "drive(float or stereo x, float amount)", "tanh saturation, amount 0..1.", "drive($0)", "float", NULL },
    { "fold",      TOK_BUILTIN, "fold(float or stereo x, float amount)", "Wavefolder, amount 0..1.", "fold($0)", "float", NULL },
    { "line",      TOK_BUILTIN, "delay_line line(float max_seconds)",
      "A delay line for this note: read it with tap(), write it once a sample with feed(). Strings, tubes, flangers.",
      "line($0)", "delay_line", NULL },
    { "tap",       TOK_BUILTIN, "float tap(delay_line d, float seconds)",
      "Read a delay line, any (fractional) number of seconds back. Call before feed().", "tap($0)", "float", NULL },
    { "feed",      TOK_BUILTIN, "void feed(delay_line d, float x)",
      "Write this sample into a delay line (once per sample).", "feed($0)", "void", NULL },
    { "allpass",   TOK_BUILTIN, "float allpass(float x, float a)",
      "First-order allpass: changes timing, not level. a < 0 in a string loop = stiffness.", "allpass($0)", "float", NULL },
    { "onepole",   TOK_BUILTIN, "float onepole(float x, float hz)", "Gentle 6 dB/oct low-pass.", "onepole($0)", "float", NULL },
    { "memory",    TOK_BUILTIN, "float *memory(int count)",
      "Per-note floats, zero at the note's start, kept between samples: work things out once (if (v->t == 0) m[0] = ...).",
      "memory($0)", "float*", NULL },
    { "pan",       TOK_BUILTIN, "stereo pan(float x, float where)", "-1 left .. +1 right, equal power.", "pan($0)", "stereo", NULL },
    { "patch_voice", TOK_BUILTIN, "stereo patch_voice(synth_patch p)",
      "A stock synth inside your voice. p may change while the note plays (cutoff, drive, levels...).", "patch_voice($0)", "stereo", NULL },
    { "stereo_of", TOK_BUILTIN, "stereo stereo_of(float l, float r)", NULL, "stereo_of($0)", "stereo", NULL },
    { "stereo_add", TOK_BUILTIN, "stereo stereo_add(stereo a, stereo b)", NULL, "stereo_add($0)", "stereo", NULL },
    { "stereo_scale", TOK_BUILTIN, "stereo stereo_scale(stereo s, float gain)", NULL, "stereo_scale($0)", "stereo", NULL },
    { "instrument_render", TOK_BUILTIN, "sound instrument_render(instrument *ins, part *notes)",
      "Play a part on an instrument (synth() does this for you).", "instrument_render($0)", "sound", NULL },
    { "drum_machine",   TOK_BUILTIN, "sound drum_machine(kit_preset kit, part hits)",
      "Play a drum part: drum_machine(KIT_808, p).", "drum_machine($0)", "sound", NULL },
    { "load_sample",    TOK_BUILTIN, "sound load_sample(char *path)",
      "Load wav/mp3/flac/ogg.", "load_sample(\"$0\")", "sound", NULL },
    { "pattern",        TOK_BUILTIN, "part pattern(char *steps, note n)",
      "16th-note steps: pattern(\"x...x...\", KICK).", "pattern(\"$0\")", "part", NULL },
    { "one_note",       TOK_BUILTIN, "part one_note(note n, uint32_t length)", NULL, "one_note($0)", "part", NULL },
    { "one_chord",      TOK_BUILTIN, "part one_chord(chord c, uint32_t length)", NULL, "one_chord($0)", "part", NULL },
    { "chord_of",       TOK_BUILTIN, "chord chord_of(int count, ...)",
      "chord_of(3, C4, E4, G4)", "chord_of($0)", "chord", NULL },
    { "mix",            TOK_BUILTIN, "sound mix(sound a, sound b)", "Layer two sounds.", "mix($0)", "sound", NULL },
    { "then",           TOK_BUILTIN, "sound then(sound a, sound b)", "b after a.", "then($0)", "sound", NULL },
    { "repeat",         TOK_BUILTIN, "sound repeat(sound s, int times)", NULL, "repeat($0)", "sound", NULL },
    { "printf",         TOK_BUILTIN, "int printf(const char *fmt, ...)",
      "Print to the Output panel.", "printf(\"$0\")", "int", NULL },
    { "scale_degree",   TOK_BUILTIN, "note scale_degree(scale *s, int degree)",
      "Note at a scale degree; degrees past the top continue an octave up.", "scale_degree($0)", "note", NULL },
    { "mode_next",      TOK_BUILTIN, "void mode_next(scale *s)",
      "Next mode, wrapping (LOCRIAN -> IONIAN).", "mode_next($0)", "void", NULL },
    { "chord_from_scale", TOK_BUILTIN, "chord chord_from_scale(scale *s, int degree, int size)",
      "Stack thirds in a scale: size 3 = triad, 4 = seventh chord.", "chord_from_scale($0)", "chord", NULL },
    { "make_chord",     TOK_BUILTIN, "chord make_chord(char *name, uint8_t edo)",
      "A chord from its name: make_chord(\"Am7\") or make_chord(\"C7\", 31). The tuning is optional (12). "
      "Root in octave 4. Reads maj7 m7 dim7 m7b5 aug sus4 6/9 9 11 13 add9 (b9,#11) /bass ...",
      "make_chord(\"$0\")", "chord", NULL },
    { "chord_to_edo",   TOK_BUILTIN, "chord chord_to_edo(chord c, uint8_t edo)",
      "The same chord in another tuning, spelled (a 12-EDO dim7 stays a diminished seventh in 31-EDO).",
      "chord_to_edo($0)", "chord", NULL },
    { "chord_octave",   TOK_BUILTIN, "chord chord_octave(chord c, int octaves)",
      "Move a chord up or down whole octaves (in its own tuning).", "chord_octave($0)", "chord", NULL },
    /* --- the same math on notes and chords (cm7.h picks the version) --- */
    { "distance", TOK_BUILTIN, "int distance(a, b, wheel w = WHEEL_CHROMATIC, uint8_t edo = 12)",
      "How far apart two notes or two chords are, octaves ignored. Notes: 0..6 on the chromatic wheel (C-G = 5), in fifths with WHEEL_FIFTHS (C-G = 1). Chords: the least total voice movement (C -> Am = 2).", "distance($0)", "int", NULL },
    { "transpose", TOK_BUILTIN, "transpose(note or chord x, int steps)",
      "Exact steps up (negative: down), note or chord.", "transpose($0)", "note", NULL },
    { "turn", TOK_BUILTIN, "turn(note or chord x, int spots, wheel w = WHEEL_CHROMATIC, uint8_t edo = 12)",
      "Move round the wheel and stay in the same register: turn(C4, 1, WHEEL_FIFTHS) is G3.", "turn($0)", "note", NULL },
    { "mirror", TOK_BUILTIN, "mirror(note or chord x, note a, note b)",
      "Flip so a and b swap places: mirror(c, C4, G4) is negative harmony in C (C -> Cm, E -> Eb).", "mirror($0)", "note", NULL },
    { "interval_name", TOK_BUILTIN, "char *interval_name(int steps, uint8_t edo, char *buf, size_t size)",
      "\"P5\", \"M3\", \"m7\", \"-m3\" (down). Spelled per tuning: 7 steps of 31-EDO is \"A2\".", "interval_name($0)", "char*", NULL },
    { "wheel_pos", TOK_BUILTIN, "int wheel_pos(note n, wheel w, uint8_t edo)",
      "Spot on the wheel, C = 0 clockwise (fifths: G = 1, F = 11). -1 if off the wheel.", "wheel_pos($0)", "int", NULL },
    { "wheel_note", TOK_BUILTIN, "note wheel_note(int pos, wheel w, uint8_t edo)",
      "The note at a spot of the wheel, in octave 4 (spots wrap: -1 is F on the fifths).", "wheel_note($0)", "note", NULL },
    { "wheel_way", TOK_BUILTIN, "int wheel_way(note a, note b, wheel w, uint8_t edo)",
      "Signed shortest way round from a to b, + clockwise: C to F is -1 on the fifths.", "wheel_way($0)", "int", NULL },
    { "wheel_size", TOK_BUILTIN, "int wheel_size(wheel w, uint8_t edo)",
      "Spots on a wheel: 12 in 12-EDO, 31 in 31-EDO.", "wheel_size($0)", "int", NULL },
    { "chord_inversion", TOK_BUILTIN, "chord chord_inversion(chord c, int k)",
      "1 = first inversion (lowest note up an octave), 2 = second, negative: top note down.", "chord_inversion($0)", "chord", NULL },
    { "to_major", TOK_BUILTIN, "chord to_major(chord c)",
      "The same chord with a major third (root, voicing, 7th and extensions stay): Am -> A.", "to_major($0)", "chord", NULL },
    { "to_minor", TOK_BUILTIN, "chord to_minor(chord c)",
      "With a minor third: C -> Cm, Cmaj7 -> Cm(maj7).", "to_minor($0)", "chord", NULL },
    { "to_sus", TOK_BUILTIN, "chord to_sus(chord c)",
      "Suspended: the third becomes a fourth (same as to_sus4): C7 -> C7sus4.", "to_sus($0)", "chord", NULL },
    { "to_sus2", TOK_BUILTIN, "chord to_sus2(chord c)",
      "The third becomes a second: G -> Gsus2.", "to_sus2($0)", "chord", NULL },
    { "to_sus4", TOK_BUILTIN, "chord to_sus4(chord c)",
      "The third becomes a fourth: C -> Csus4.", "to_sus4($0)", "chord", NULL },
    { "to_aug", TOK_BUILTIN, "chord to_aug(chord c)",
      "Augmented: major third, raised fifth: C -> C+.", "to_aug($0)", "chord", NULL },
    { "to_dim", TOK_BUILTIN, "chord to_dim(chord c)",
      "Diminished: minor third, flat fifth: C -> Cdim, Cm7 -> Cm7b5.", "to_dim($0)", "chord", NULL },
    { "shimmer", TOK_BUILTIN, "chord shimmer(chord c)",
      "Shimmer voicing: the bass, the chord spread open above it, and the bass's octave+fifth and two octaves on top.", "shimmer($0)", "chord", NULL },
    { "walk", TOK_BUILTIN, "chord walk(chord c, string moves[, scale key][, int steps])",
      "Walk the Tonnetz: P L R S N H for chords, 5 M m for notes; \"3R\" repeats, \"(PL)\" groups, \"-x\" backwards. "
      "Voice-led, never climbs. With steps: the moves repeated round, stopped after that many (use loop's pass).",
      "walk($0)", "chord", NULL },
    { "walk_safe", TOK_BUILTIN, "chord walk_safe(chord c, string moves, scale key[, int steps])",
      "Like walk, but stays in the key: a move that would leave it goes to the key's nearest chord.",
      "walk_safe($0)", "chord", NULL },
    { "note_walk", TOK_BUILTIN, "note note_walk(note n, string moves, uint8_t edo)",
      "A note walk (5 M m) in a tuning.", "note_walk($0)", "note", NULL },
    { "to_harm7", TOK_BUILTIN, "chord to_harm7(chord c)",
      "Rebuilt on its root as the harmonic seventh 4:5:6:7 (in the chord's tuning: use 31, 22, 41, 53, 72).", "to_harm7($0)", "chord", NULL },
    { "to_harm9", TOK_BUILTIN, "chord to_harm9(chord c)", "As the harmonic ninth 4:5:6:7:9.", "to_harm9($0)", "chord", NULL },
    { "to_harm11", TOK_BUILTIN, "chord to_harm11(chord c)", "As 4:5:6:7:9:11.", "to_harm11($0)", "chord", NULL },
    { "to_harm13", TOK_BUILTIN, "chord to_harm13(chord c)", "As 4:5:6:7:9:11:13.", "to_harm13($0)", "chord", NULL },
    { "to_utonal", TOK_BUILTIN, "chord to_utonal(chord c)", "As the utonal tetrad 1/4:1/5:1/6:1/7 (dark, minor-ish).", "to_utonal($0)", "chord", NULL },
    { "to_subminor", TOK_BUILTIN, "chord to_subminor(chord c)", "As the subminor triad 6:7:9 (also to_subminor7).", "to_subminor($0)", "chord", NULL },
    { "to_supermajor", TOK_BUILTIN, "chord to_supermajor(chord c)", "As the supermajor triad 14:18:21.", "to_supermajor($0)", "chord", NULL },
    { "to_neutral", TOK_BUILTIN, "chord to_neutral(chord c)", "As the neutral triad 18:22:27 (also to_neutral7).", "to_neutral($0)", "chord", NULL },
    { "to_just", TOK_BUILTIN, "chord to_just(chord c)",
      "As the pure 4:5:6 major triad (also to_just_minor, to_just_maj7, to_just_m7, to_septimal_dim, to_undecimal).", "to_just($0)", "chord", NULL },
    { "shepard", TOK_BUILTIN, "sound shepard(chord c, uint32_t length, synth_patch p = sine)",
      "Shepard tone: the chord in 7 octaves under a fixed bell of loudness. Step it up every loop() pass and it rises forever.",
      "shepard($0)", "sound", NULL },
    { "micro_chord", TOK_BUILTIN, "chord micro_chord(string name, uint8_t edo = 0)",
      "A just-intonation chord in a tuning: \"C harm7\" (4:5:6:7), harm9 harm11 harm13, utonal, subminor, supermajor, neutral, neutral7, septimal_dim, undecimal, just, just_minor, just_maj7, just_m7, just_sus2, just_sus4.",
      "micro_chord(\"$0\", 31)", "chord", NULL },
    { "just_chord", TOK_BUILTIN, "chord just_chord(note root, string ratios, uint8_t edo = 0)",
      "A chord from frequency ratios above root: just_chord(C4, \"4:5:6:7\", 31) is the harmonic seventh.", "just_chord($0)", "chord", NULL },
    { "ratio_steps", TOK_BUILTIN, "int ratio_steps(int num, int den, uint8_t edo = 0)",
      "The tuning's nearest step to a ratio: ratio_steps(3, 2, 31) = 18.", "ratio_steps($0)", "int", NULL },
    { "ratio_error", TOK_BUILTIN, "float ratio_error(int num, int den, uint8_t edo = 0)",
      "How many cents a tuning misses a ratio by: 12-EDO's 5/4 is +13.7, 31-EDO's +0.8.", "ratio_error($0)", "float", NULL },
    { "chord_lead", TOK_BUILTIN, "chord chord_lead(chord from, chord to)",
      "to, voiced closest to from: chord_lead(C, F) keeps C and moves E->F, G->A.", "chord_lead($0)", "chord", NULL },
    { "chord_has", TOK_BUILTIN, "bool chord_has(chord *c, note n)",
      "Is the note (any octave) in the chord?", "chord_has(&$0)", "bool", NULL },
    { "chord_common", TOK_BUILTIN, "int chord_common(chord *a, chord *b)",
      "How many pitch classes two chords share (C and Am: 2).", "chord_common(&$0)", "int", NULL },
    { "chord_P", TOK_BUILTIN, "chord chord_P(chord c)",
      "Parallel: C <-> Cm (the third moves). Triads only.", "chord_P($0)", "chord", NULL },
    { "chord_L", TOK_BUILTIN, "chord chord_L(chord c)",
      "Leading tone: C <-> Em (C down to B). Triads only.", "chord_L($0)", "chord", NULL },
    { "chord_R", TOK_BUILTIN, "chord chord_R(chord c)",
      "Relative: C <-> Am (G up to A). Triads only.", "chord_R($0)", "chord", NULL },
    { "scale_has", TOK_BUILTIN, "bool scale_has(scale *s, note n)",
      "Is the note (any octave) in the scale?", "scale_has(&$0)", "bool", NULL },
    { "note_snap", TOK_BUILTIN, "note note_snap(note n, scale *s)",
      "The nearest note of the scale (ties go up): C#4 in C major -> D4.", "note_snap($0)", "note", NULL },
    { "chord_name",     TOK_BUILTIN, "char *chord_name(chord *c, char *buf, size_t size)",
      "Chord symbol computed from the notes: char buf[32]; chord_name(&c, buf, sizeof buf).", "chord_name(&$0)", "char*", NULL },
    { "chord_root",     TOK_BUILTIN, "uint8_t chord_root(chord *c)",
      "Pitch class of the root (0 = C .. 11 = B), computed from the notes.", "chord_root(&$0)", "uint8_t", NULL },
    { "chord_add",      TOK_BUILTIN, "void chord_add(chord *c, note n)",
      "Add a note to a chord (up to 8).", "chord_add(&$0)", "void", NULL },
    { "edo_note",       TOK_BUILTIN, "note edo_note(uint8_t edo, int fifths, int octave)",
      "A spelled note in a tuning: fifths from C (G=1, F=-1, F#=6, Db=-5).", "edo_note($0)", "note", NULL },
    { "edo_c4",         TOK_BUILTIN, "note edo_c4(uint8_t edo)",
      "Middle C in a tuning (60 in 12-EDO, 124 in 31-EDO).", "edo_c4($0)", "note", NULL },
    { "note_freq_edo",  TOK_BUILTIN, "double note_freq_edo(note n, uint8_t edo)",
      "Frequency in Hz of a note in a tuning.", "note_freq_edo($0)", "double", NULL },

    /* --- sound engine (lang/include/audio.h) -------------------------- */
    { "synth_render",   TOK_BUILTIN, "sound synth_render(synth_patch *patch, part *notes)",
      "Play a part on a synth.", "synth_render($0)", "sound", NULL },
    { "synth_preset",   TOK_BUILTIN, "synth_patch synth_preset(patch_preset p)",
      "Start from a preset (PATCH_SUPERSAW, PATCH_ACID_BASS, ...).", "synth_preset($0)", "synth_patch", NULL },
    { "drums_render",   TOK_BUILTIN, "sound drums_render(drum_kit *kit, part *hits)",
      "Play a part on the drum synth (KICK, SNARE, HAT, ...).", "drums_render($0)", "sound", NULL },
    { "drums_preset",   TOK_BUILTIN, "drum_kit drums_preset(kit_preset k)",
      "KIT_808, KIT_PUNCHY, KIT_LOFI.", "drums_preset($0)", "drum_kit", NULL },
    { "sound_load",     TOK_BUILTIN, "sound sound_load(char *path)",
      "Load a sample (wav natively; mp3/flac/ogg via ffmpeg).", "sound_load(\"$0\")", "sound", NULL },
    { "sampler_new",    TOK_BUILTIN, "sampler sampler_new(sound *sample, note root)",
      "Play a sample at pitch, rooted at a note.", "sampler_new($0)", "sampler", NULL },
    { "sampler_render", TOK_BUILTIN, "sound sampler_render(sampler *s, part *notes)",
      "Play a part on a sampler.", "sampler_render($0)", "sound", NULL },
    { "sound_chop",     TOK_BUILTIN, "int sound_chop(sound *s, int n, sound *out, int max)",
      "Chop into n equal slices.", "sound_chop($0)", "int", NULL },
    { "sound_chop_onsets", TOK_BUILTIN, "int sound_chop_onsets(sound *s, float sensitivity, sound *out, int max)",
      "Chop at the hits.", "sound_chop_onsets($0)", "int", NULL },
    { "sampler_slices", TOK_BUILTIN, "sampler sampler_slices(sound *slices, int n, note base)",
      "Play slices by note: base = slice 0, base+1 = slice 1 ...", "sampler_slices($0)", "sampler", NULL },
    { "sound_mix",      TOK_BUILTIN, "sound sound_mix(sound a, sound b)",
      "Layer two sounds.", "sound_mix($0)", "sound", NULL },
    { "sound_then",     TOK_BUILTIN, "sound sound_then(sound a, sound b)",
      "b starts where a ends.", "sound_then($0)", "sound", NULL },
    { "sound_repeat",   TOK_BUILTIN, "sound sound_repeat(sound s, int times)",
      "Loop a sound.", "sound_repeat($0)", "sound", NULL },
    { "sound_gain",     TOK_BUILTIN, "sound sound_gain(sound s, float db)", NULL, "sound_gain($0)", "sound", NULL },
    { "sound_pitch",    TOK_BUILTIN, "sound sound_pitch(sound s, float semitones)", NULL, "sound_pitch($0)", "sound", NULL },
    { "sound_reverse",  TOK_BUILTIN, "sound sound_reverse(sound s)", NULL, "sound_reverse($0)", "sound", NULL },
    { "fx_reverb",      TOK_BUILTIN, "sound fx_reverb(sound s, float size, float decay, float damping, float mix)",
      "Lush 8-line FDN reverb.", "fx_reverb($0)", "sound", NULL },
    { "fx_shimmer",     TOK_BUILTIN, "sound fx_shimmer(sound s, float size, float decay, float shimmer, float mix)",
      "A reverb whose tail climbs in octaves (shimmer 0..0.85: how much climbs back in). Ambient pads, microtonal chords.",
      "fx_shimmer($0)", "sound", NULL },
    { "fx_delay",       TOK_BUILTIN, "sound fx_delay(sound s, uint32_t ticks, float feedback, float tone, float mix, bool ping_pong)",
      "Tempo-synced delay.", "fx_delay($0)", "sound", NULL },
    { "fx_chorus",      TOK_BUILTIN, "sound fx_chorus(sound s, float rate, float depth_ms, float mix)", NULL, "fx_chorus($0)", "sound", NULL },
    { "fx_drive",       TOK_BUILTIN, "sound fx_drive(sound s, float drive_db, float tone, float mix)",
      "Anti-aliased tanh saturation.", "fx_drive($0)", "sound", NULL },
    { "fx_eq",          TOK_BUILTIN, "sound fx_eq(sound s, eq_kind kind, float freq, float gain_db, float q)", NULL, "fx_eq($0)", "sound", NULL },
    { "fx_compress",    TOK_BUILTIN, "sound fx_compress(sound s, float threshold_db, float ratio, float attack_ms, float release_ms, float makeup_db)",
      NULL, "fx_compress($0)", "sound", NULL },
    { "fx_pump",        TOK_BUILTIN, "sound fx_pump(sound s, uint32_t every, float depth, float release)",
      "Sidechain-style ducking on every beat.", "fx_pump($0)", "sound", NULL },
    { "fx_limit",       TOK_BUILTIN, "sound fx_limit(sound s, float ceiling_db)", NULL, "fx_limit($0)", "sound", NULL },
    { "part_new",       TOK_BUILTIN, "part part_new(uint32_t length)", "An empty part of notes.", "part_new($0)", "part", NULL },
    { "part_note",      TOK_BUILTIN, "void part_note(part *p, uint32_t start, uint32_t len, note n, uint8_t velocity)",
      NULL, "part_note($0)", "void", NULL },
    { "part_chord",     TOK_BUILTIN, "void part_chord(part *p, uint32_t start, uint32_t len, chord *c, uint8_t velocity)",
      NULL, "part_chord($0)", "void", NULL },
    { "part_pattern",   TOK_BUILTIN, "void part_pattern(part *p, char *steps, note n, uint32_t step, uint8_t velocity)",
      "Step pattern: \"x...x...\" (X = accent).", "part_pattern($0)", "void", NULL },
    { "part_repeat",    TOK_BUILTIN, "part part_repeat(part p, int times)", NULL, "part_repeat($0)", "part", NULL },
    { "BEATS",          TOK_BUILTIN, "uint32_t BEATS(float beats)", "Beats to ticks.", "BEATS($0)", "uint32_t", NULL },
    { "BARS",           TOK_BUILTIN, "uint32_t BARS(float bars)", "Bars (4/4) to ticks.", "BARS($0)", "uint32_t", NULL },
    { "song_play",      TOK_BUILTIN, "void song_play(song *s, sound section)",
      "Play a section at the cursor, then move past it.", "song_play($0)", "void", NULL },
    { "song_layer",     TOK_BUILTIN, "void song_layer(song *s, sound section)", NULL, "song_layer($0)", "void", NULL },
    { "song_export",    TOK_BUILTIN, "int song_export(song *s, char *path)",
      "Master and save (.wav, .mp3, .flac, .ogg).", "song_export($0)", "int", NULL },

    /* --- constants ---------------------------------------------------- */
    CONST("true",  "bool", NULL), CONST("false", "bool", NULL),
    CONST("NULL",  "void*", NULL),

    CONST("WHEEL_CHROMATIC", "wheel", "The wheel by steps: C C# D ... B"),
    CONST("WHEEL_FIFTHS", "wheel", "The wheel by fifths: C G D A E ... (related keys side by side)"),
    CONST("MAJOR", "mode", "Major mode (Ionian)"),
    CONST("MINOR", "mode", "Natural minor mode (Aeolian)"),
    CONST("IONIAN", "mode", NULL),     CONST("DORIAN", "mode", NULL),
    CONST("PHRYGIAN", "mode", NULL),   CONST("LYDIAN", "mode", NULL),
    CONST("MIXOLYDIAN", "mode", NULL), CONST("AEOLIAN", "mode", NULL),
    CONST("LOCRIAN", "mode", NULL),

    CONST("SCALE_MAJOR", "scale_kind", "Diatonic: the 7 church modes"),
    CONST("SCALE_HARMONIC_MINOR", "scale_kind", NULL),
    CONST("SCALE_MELODIC_MINOR", "scale_kind", NULL),
    CONST("SCALE_PENTATONIC", "scale_kind", "Major pentatonic; mode 4 = minor pentatonic"),
    CONST("SCALE_BLUES", "scale_kind", NULL),
    CONST("SCALE_WHOLE_TONE", "scale_kind", NULL),
    CONST("SCALE_CHROMATIC", "scale_kind", NULL),
    CONST("SCALE_EDO_ALL", "scale_kind", "Every step of the tuning (31 notes in 31-EDO)"),

    CONST("PATCH_SUPERSAW", "patch_preset", NULL), CONST("PATCH_WARM_PAD", "patch_preset", NULL),
    CONST("PATCH_ACID_BASS", "patch_preset", NULL), CONST("PATCH_SUB_BASS", "patch_preset", NULL),
    CONST("PATCH_REESE", "patch_preset", NULL), CONST("PATCH_PLUCK", "patch_preset", NULL),
    CONST("PATCH_LEAD", "patch_preset", NULL), CONST("PATCH_FM_KEYS", "patch_preset", NULL),
    CONST("PATCH_BRASS", "patch_preset", NULL),
    CONST("KIT_808", "kit_preset", NULL), CONST("KIT_PUNCHY", "kit_preset", NULL), CONST("KIT_LOFI", "kit_preset", NULL),
    CONST("KICK", "note", "Drum note 36"), CONST("SNARE", "note", "Drum note 38"),
    CONST("CLAP", "note", "Drum note 39"), CONST("HAT", "note", "Drum note 42"),
    CONST("OPEN_HAT", "note", "Drum note 46"), CONST("CRASH", "note", "Drum note 49"),
    CONST("RIM", "note", NULL), CONST("TOM_LOW", "note", NULL), CONST("TOM_HIGH", "note", NULL),
    CONST("FILTER_LADDER", "filter_kind", "24 dB Moog-style ladder"), CONST("FILTER_LOWPASS", "filter_kind", "12 dB SVF"),
    CONST("FILTER_BANDPASS", "filter_kind", NULL), CONST("FILTER_HIGHPASS", "filter_kind", NULL),
    CONST("FILTER_OFF", "filter_kind", NULL),
    CONST("WAVE_SAW", "waveform", NULL), CONST("WAVE_SQUARE", "waveform", NULL),
    CONST("WAVE_TRIANGLE", "waveform", NULL), CONST("WAVE_SINE", "waveform", NULL), CONST("WAVE_NOISE", "waveform", NULL),
    CONST("EQ_LOWPASS", "eq_kind", NULL), CONST("EQ_HIGHPASS", "eq_kind", NULL), CONST("EQ_PEAK", "eq_kind", NULL),
    CONST("EQ_LOWSHELF", "eq_kind", NULL), CONST("EQ_HIGHSHELF", "eq_kind", NULL),
    CONST("TICKS_PER_BEAT", "int", "960"),

    CONST("MAJ",  "quality", "Major triad"),
    CONST("MIN",  "quality", "Minor triad"),
    CONST("DIM",  "quality", "Diminished triad"),
    CONST("AUG",  "quality", "Augmented triad"),
    CONST("SUS2", "quality", NULL), CONST("SUS4", "quality", NULL),
    CONST("DOM7", "quality", "Dominant seventh"),
    CONST("MAJ7", "quality", "Major seventh"),
    CONST("MIN7", "quality", "Minor seventh"),

    CONST("WHOLE",     "duration", "4 beats"),
    CONST("HALF",      "duration", "2 beats"),
    CONST("QUARTER",   "duration", "1 beat"),
    CONST("EIGHTH",    "duration", "1/2 beat"),
    CONST("SIXTEENTH", "duration", "1/4 beat"),
};

/* ------------------------------------------------------------------ */
/*  Operators, units, the language itself                              */
/* ------------------------------------------------------------------ */

static const char *const operators[] = {
    "<<=", ">>=", "...", "->", "++", "--", "<<", ">>", "<=", ">=", "==",
    "!=", "&&", "||", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
    "+", "-", "*", "/", "%", "<", ">", "=", "!", "~", "&", "|", "^",
    "?", ":", ".",
    NULL
};

static const char *const number_units[] = {
    "bpm",  /* tempo        : 120bpm */
    "ms",   /* milliseconds : 250ms  */
    "s",    /* seconds      : 2s     */
    "b",    /* beats        : 4b     */
    "bar",  /* bars (4/4)   : 1bar   */
    "bars", /*                2bars  */
    "beat", /*                1beat  */
    "beats",/*                2beats */
    "hz",   /* frequency    : 440hz  */
    "Hz",   /*                440Hz  */
    NULL    /* keep in step with lang/src/cm7/syntax.def (the compiler's) */
};

static const char *const aggregate_keywords[] = { "struct", "union", NULL };
static const char *const member_access[]      = { ".", "->", NULL };

static const Language cm7_language = {
    .name                  = "Cm7",
    .file_extension        = "cm7",

    .line_comment          = "//",
    .block_comment_start   = "/*",
    .block_comment_end     = "*/",
    .string_delimiter      = '"',
    .char_delimiter        = '\'',
    .escape_char           = '\\',
    .preprocessor_char     = '#',
    .define_directive      = "define",

    .operators             = operators,
    .punctuation           = "(){}[];,",

    .note_literals         = true,
    .note_letters          = "ABCDEFG",
    .note_accidentals      = "#b",
    .max_accidentals       = 2,
    .max_octave_digits     = 1,
    .note_requires_octave  = false,

    .number_units          = number_units,
    .number_c_suffixes     = "uUlLfF",

    .typedef_keyword       = "typedef",
    .aggregate_keywords    = aggregate_keywords,
    .enum_keyword          = "enum",
    .member_access         = member_access,

    .words                 = words,
    .n_words               = G_N_ELEMENTS(words),

    .indent                = "    ",
    .block_open            = '{',
    .block_close           = '}',
    .auto_pairs            = "()[]{}\"\"''",
    .completion_min_prefix = 2,
};

const Language *language_get(void)
{
    return &cm7_language;
}

/* ------------------------------------------------------------------ */

const LangWord *language_lookup(const Language *lang, const char *s, size_t len)
{
    static GHashTable     *index;
    static const Language *indexed;

    if (indexed != lang) {
        if (index)
            g_hash_table_destroy(index);
        index = g_hash_table_new(g_str_hash, g_str_equal);
        for (size_t i = 0; i < lang->n_words; i++)
            g_hash_table_insert(index, (gpointer)lang->words[i].word, (gpointer)&lang->words[i]);
        indexed = lang;
    }

    char buf[128];
    if (len == 0 || len >= sizeof buf)
        return NULL;
    memcpy(buf, s, len);
    buf[len] = '\0';
    return g_hash_table_lookup(index, buf);
}
