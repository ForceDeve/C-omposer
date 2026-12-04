# Guitar synthesis: the state of the art, and what `<guitar>` is missing

Notes from a literature survey (December 2026) to guide the next work on
`lang/lib/std/guitar.cm7`. Costs are rough. Items marked (unverified) were
not checked against the full paper.

## What `<guitar>` does today

Per string a digital waveguide: one delay line per polarisation (two,
slightly detuned, mixed), cubic interpolation, a one-pole loss filter fitted
to two decay times, 2–4 allpasses for stiffness, a pluck (raised-cosine
push, width by pick/finger, a little noise, a comb for pluck position), a
fixed exponential pitch glide on hard plucks, bends/slides by delay length.
Body: 8 parallel resonators and direct sound into two "mics". Electric:
combs at the pickup positions, a resonant low-pass for the coil, an amp of
waveshapers at 1× rate and an EQ "cabinet". Timing: `humanize()` (1/f drift
+ independent error).

## Missing, most audible first

1. **A real body.** A real body has hundreds of overlapping modes. Eight
   resonators sound like a box. Use a measured or synthesised body impulse
   response: commuted synthesis (excitation ⊗ body stored as one table read
   per pluck; Smith, ICMC 1993; Karjalainen, Välimäki & Jánosy, ICMC 1993),
   or convolve the summed bridge signal with a stereo IR (keeps sympathetic
   coupling exact; partitioned FFT, a few % of a core). Get an IR by tapping
   the bridge with strings damped, by inverse-filtering a recorded note
   through the fitted string (the residual is excitation ⊗ body; Välimäki et
   al., JAES 1996), or synthesise: 2–3 low modes (air ~100 Hz, top ~200 Hz)
   plus decaying filtered noise above ~500 Hz. *Done: a synthesised modal
   IR (7 strong low modes, ~200 above 330 Hz with random strengths per
   mic), `modal_ir` + `fx_convolve` (partitioned FFT).*
2. **Playing noises and transitions** (what makes sample libraries sound real
   alongside round robins):
   - Wound-string squeak/slide noise is harmonic at f = |finger speed| /
     winding pitch (Pakarinen, Penttinen & Bank, JASA 122(6) 2007). Synthesis:
     a pulse/noise train at that frequency, driven by hand speed, through a
     comb, plus a bandpass at the string's longitudinal mode, level ∝ speed
     (Pakarinen, Välimäki & Puputti, "Virtual slide guitar", CMJ 2008).
   - Pick: ramp then sudden slip (asymmetric), a 1–5 ms high-passed click at
     release ∝ pick speed, scrape on wound strings with the model above.
   - Lift-off: a short buzz into the same string at the open length with
     heavy loss.
   - Dead/muted strokes: plucks into very lossy loops. Body knocks: an impulse
     into the body.
3. **Variation and timing.** Per note: pluck position, force, pick angle
   (the physical model's round robin). Strums with per-string offsets (5–15
   ms fast, 30+ ms slow), accelerating stroke, upstrokes brighter, weaker and
   skipping low strings (Laurson, Erkut, Välimäki & Kuuskankare, CMJ 25(3)
   2001). Timing: long-range correlated 1/f fluctuation preferred by
   listeners over white jitter (Hennig et al., PLoS ONE 6(10) 2011); a
   Wing–Kristofferson motor term on top. *Done: `humanize()`.*
4. **Parameters fitted to real notes** (see "Fitting" below). Correct
   high-frequency decay matters more than more filters.
5. **Sympathetic strings and a coupled bridge.** Treat the bridge as a shared
   junction: each string's incoming wave aᵢ, bridge velocity v = H(z)·Σaᵢ,
   each string gets back −aᵢ + v. H = 0.5 for a rigid-ish bridge (Smith,
   REALSIMPLE "Coupled strings"), or a few resonances for the body's
   admittance. Passive (stable) by construction; all strings run, so open
   ones ring along, and the two polarisations coupled this way give the real
   double decay and beating instead of a fixed detune. Cheaper: a coupling
   matrix C (off-diagonal 0.001–0.01) adding each string's bridge output to
   the others' loops, with loop gains reduced to stay under 1 (Karjalainen,
   Välimäki & Tolonen, CMJ 22(3) 1998). Muted strings get a very lossy loop.
   Cost: N adds and a small filter per sample. *Done, one-way: open-string
   loops (tuning + capo) driven by the summed bridge signal and fed back to
   it; a string in use (played or held quiet) is stopped. Not done: the
   two-way junction (the played strings feeling the others).*
6. **Amps.** Oversample 4–8× around each nonlinearity, or antiderivative
   antialiasing at 1–2× (Parker et al., DAFx-16). Yeh & Smith's closed-form
   tone stack (DAFx-06; Fender/Marshall/Vox by component values). Dynamics:
   grid-conduction bias shift (an envelope of positive peaks shifts the next
   stage's DC) and power-supply sag (50–200 ms). Cabinet: a 1–2k-tap IR, two
   mics blended. Or a neural capture: a single-layer LSTM (hidden 16–32) is
   ~1–3 % of a core (Wright et al., Appl. Sci. 10(3) 2020; GuitarML); NAM is
   heavier.
7. **Amplitude-driven tension modulation** (Tolonen, Välimäki & Karjalainen,
   IEEE TSAP 8(3) 2000): elongation ≈ Σ(sₖ − sₖ₋₁)² over the delay line, kept
   as a running sum (O(1)); tension T = T₀(1 + k·ΔL); delay d = d₀/√(T/T₀)
   each sample. Replaces the fixed glide: louder plucks go sharper and settle
   as they decay; feeding ΔL to the bridge adds the doubled-frequency
   component.
8. **Fret buzz.** Full physics is finite differences with a barrier
   (Bilbao & Torin, DAFx-14); real-time modal versions exist (Bilbao, Russo,
   Webb & Ducceschi, DAFx-24). Waveguide shortcut: at 1–3 points read
   y = y⁺ + y⁻; if below the fret height, reflect the excess back (unverified).
   *Done: the loop carries velocity, so the position is the loop smoothed
   at f0; past the gap (`action` mm × 0.029, higher up the neck) a noise
   slap as loud as the swing is fed back into the loop and out. Kept
   gentle (most songs want only a touch): the default grazes on hard
   strums. Reflecting
   the excess alone only rounds the wave and is inaudible: it needs the
   slap.*
9. **Longitudinal "zing" / phantom partials** (Bank & Sujbert, JASA 117(4)
   2005): square the bridge displacement, pass through 1–3 resonators at the
   longitudinal frequencies. Small on guitar; wound strings and slides.

## Fitting from recordings

Record single notes of one guitar (easier than chords: partials of different
strings overlap).

- Per-partial decay: long-window STFT at fₖ = k·f₀·√(1 + Bk²), a line fit to
  each partial's dB envelope, then fit the loss filter to the decay times
  (Bank & Välimäki, IEEE SPL 2003, unverified). A curved envelope or beating
  means two polarisations.
- Inharmonicity B: least squares on the partial frequencies (Rauhala,
  Lehtonen & Välimäki, JASA-EL 2007, unverified).
- Pluck position: the comb notches in the spectrum (Traube & Depalle,
  DAFx-03).
- Body and excitation: inverse-filter the note through the fitted string.
- Tension coefficient: initial pitch glide against amplitude (Tolonen 2000).

## Full-physics and commercial systems

- Finite differences / modal with nonlinear contacts (NESS, Bilbao; DAFx-24
  real-time guitar; "Measurement-Informed Nonlinear Modal Synthesis of 65
  Classical Guitars", DAFx-26): correct collisions and finger contact, about
  one core per guitar vs well under 1 % for waveguides.
- Physical: AAS Strum GS-2. Sample-based: Ample Sound, NI Session
  Guitarist, Orange Tree. Samples sound real from round robins, articulation
  layers, recorded noise layers fired by rules, strum engines and recorded
  legato transitions: variation, noises and transitions matter more than
  spectral accuracy.

## Sources

- https://ccrma.stanford.edu/realsimple/faust_strings/Coupled_Strings_Faust.html
- Välimäki et al., "Discrete-time modelling of musical instruments", Rep. Prog. Phys. 2006
- Smith, *Physical Audio Signal Processing*, https://ccrma.stanford.edu/~jos/pasp/
- https://nime.org/proc/pakarinen2008
- https://dafx.de/paper-archive/2024/papers/DAFx24_paper_50.pdf
- https://ccrma.stanford.edu/~dtyeh/tonestack
- https://home.mit.bme.hu/~bank/publist/jasa-longitud/
- https://pmc.ncbi.nlm.nih.gov/articles/PMC3202537 (Hennig et al. 2011)
- Werner, PhD thesis (wave digital filters), https://purl.stanford.edu/jy057cz8322
