# Atlas codebase analysis: Braids plucked/bowed strings and infrastructure for a new "String" oscillator

All sources are files in the Atlas repository at `C:\programming\atlas` (read on 2026-11-27, branch `string`, HEAD 2e80534). Links use `file:///` URLs with line numbers in the link text. Arithmetic marked "computed" was done by hand from constants in the code and has not been measured by running the plugin.

## Part 1: How Braids' plucked (PLUK) and bowed (BOWD) strings work in Atlas, and why they sound poor

### Takeaway
Atlas runs Mutable Instruments Braids 1.9 firmware unchanged: 16-bit fixed-point code, rendered at 96 kHz and resampled with a windowed sinc. Inside that, both string models actually run at 48 kHz, and every second output sample is just the average of its two neighbours. The plucked model is not a classic Karplus-Strong delay line. It is a power-of-two "wavetable" (1024 >> shift cells) read by a phase accumulator, with a fixed 2-point average applied to each cell once per cycle. It has:
- a white-noise burst whose length is the only "pluck position" control
- one knob (TIMBRE) for decay
- no velocity input, no brightness or damping filter, no dispersion and no body
- a tuning bias from the averaging filter that is never compensated, which grows with pitch

The bowed model stores its waveguide in 8-bit delay lines. It has a fixed bow-velocity envelope, a friction table read without interpolation, a fixed one-pole bridge filter with a perfect nut, and a single broad biquad as its "body". Each Atlas voice lane runs one MacroOscillator, which has no velocity input.

### Cited Findings

**Where the code is and how Atlas wraps it**
- The Braids sources are byte-identical to eurorack commit c25ff2b (Braids firmware 1.9). The only changes are a start-phase hook, a `thread_local` RNG and an MSVC attribute shim. The hardware's internal envelope, VCO drift and "signature" waveshaper are not used. There is no oracle test. — [README.atlas.md L9-38, L77-81](file:///C:/programming/atlas/src/synthesis/effects/braids/README.atlas.md)
- In the editor the type is called "Macro" (`kOscillatorTypeNames[7]`). Its modes "Plucked string" and "Bowed string" are Braids shapes 28 and 29 (`OSC_SHAPE_PLUCKED`, `OSC_SHAPE_BOWED`). The editor names their Timbre and Color "Decay"/"Plucking position" and "Bow friction"/"Bow position". — [synth_strings.h L223-235, L329-330, L381-382, L433-434](file:///C:/programming/atlas/src/interface/look_and_feel/synth_strings.h); [digital_oscillator.h L82-83](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.h); [braids_tests.cpp L446](file:///C:/programming/atlas/tests/braids_tests.cpp)
- The native rate is `kNativeSampleRate = 96000.0`, with blocks of `kBlockSize = 24` samples, rendered as 16-bit audio and scaled by 1/32768. — [braids_engine.h L13-17, L52](file:///C:/programming/atlas/src/synthesis/effects/braids/braids_engine.h); [braids_engine.cpp L100-116](file:///C:/programming/atlas/src/synthesis/effects/braids/braids_engine.cpp)
- Resampling to the host rate uses a 32-tap Blackman-windowed sinc with 256 phases, linearly interpolated. Below 96 kHz it low-passes at 90% of the output Nyquist; at 96 kHz it passes the samples through unchanged. — [braids_source.cpp L21-48](file:///C:/programming/atlas/src/synthesis/producers/braids_source.cpp); [braids_source.h L23-27](file:///C:/programming/atlas/src/synthesis/producers/braids_source.h)
- Pitch, Timbre and Color are ramped linearly across each engine block and set once for every 24-sample Braids block (`renderBlock`). Pitch is quantised to 1/128 semitone and clamped to 0..16383. — [braids_source.cpp L81-88, L158-167](file:///C:/programming/atlas/src/synthesis/producers/braids_source.cpp); [braids_engine.cpp L86-90](file:///C:/programming/atlas/src/synthesis/effects/braids/braids_engine.cpp)
- `DigitalOscillator::set_pitch` averages the new pitch with the old one above MIDI note 90 ("Smooth HF noise when the pitch CV is noisy"). — [digital_oscillator.h L270-277](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.h)
- Instances per voice: `BraidsSource` holds `kVoicesPerProcessor = poly_float::kSize/2` (2) `VoiceState`s, each with one `braids_engine::Voice`, which owns one `MacroOscillator`. Output is mono, copied to both lanes of the voice. — [braids_source.h L21, L71-87](file:///C:/programming/atlas/src/synthesis/producers/braids_source.h); [braids_source.cpp L185-189](file:///C:/programming/atlas/src/synthesis/producers/braids_source.cpp)
- The voice copies come from `kMaxPolyphony = 33`; CLAUDE.md describes them as "17 voice copies". — [synth_constants.h L36-37](file:///C:/programming/atlas/src/common/synth_constants.h); [CLAUDE.md](file:///C:/programming/atlas/CLAUDE.md)
- Triggering:
  - A `kVoiceOn` event calls `voice.strike()` at its sample offset. A voice that starts from silence (the reset mask) is powered on again first: memory zeroed, then `Init`.
  - Velocity is never passed to Braids. `BraidsModule` does not even connect the slot's `kVelocity` input.
  - Note-off is ignored by the model.

  — [braids_source.cpp L144-160](file:///C:/programming/atlas/src/synthesis/producers/braids_source.cpp); [braids_engine.cpp L59-74](file:///C:/programming/atlas/src/synthesis/effects/braids/braids_engine.cpp); [braids_module.cpp L23-25](file:///C:/programming/atlas/src/synthesis/modules/braids_module.cpp); [source_slot_module.cpp L254-262](file:///C:/programming/atlas/src/synthesis/modules/source_slot_module.cpp)
- The strike only sets a flag (`strike_ = true`). The model acts on it at the start of its next `Render` call, which means at a 24-sample block boundary of the read-ahead history. — [digital_oscillator.h L290-292](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.h); [braids_source.cpp L158-167](file:///C:/programming/atlas/src/synthesis/producers/braids_source.cpp)
- Atlas's Braids pitch test only checks a triangle setting (Timbre and Color at 0) for notes 57/69/81 with a 0.5% tolerance. The plucked test only checks that a note sounds and that a new note plucks again. Nothing tests the pitch of the plucked or bowed models. — [braids_tests.cpp L160-184, L188-203](file:///C:/programming/atlas/tests/braids_tests.cpp)

**Plucked string (`RenderPlucked`, [digital_oscillator.cc L1087-1188](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.cc))**
- **Half-rate rendering.** `phase_increment_ <<= 1` at L1091. Each loop iteration computes one sample and writes two: `(previous_sample + sample) >> 1` then `sample` (L1181-1185). So the model really runs at 48 kHz, and 2x upsampling to 96 kHz is a linear interpolation.
- **Internal polyphony.** `kNumPluckVoices = 3` (header L49). Each strike moves `active_voice_` to the next of 3 strings (L1092-1096). The strings share `delay_lines_.ks[1025*4]` int16 storage (header L371; per-string offset `i*1025` at L1144). Only the newest string follows pitch changes. Older strings keep ringing at their frozen increment (L1116-1122). All three are summed and hard-clipped with `CLIP` to ±32767 (L1181; [stmlib.h L39](file:///C:/programming/atlas/src/synthesis/effects/stmlib/stmlib/stmlib.h)).
- **Table and buffer sizing.** At strike, `shift` grows until `increment <= 2<<22`, then `size = 1024 >> shift` and `mask = size-1` (L1099-1106), so the table is always a power of two. The read pointer is `(phase >> (22+shift)) + 2`. The output reads the table with `Interpolate1022` (linear interpolation, L1178; [dsp.h L130-134](file:///C:/programming/atlas/src/synthesis/effects/stmlib/stmlib/utils/dsp.h)). Pitch therefore comes from a 32-bit phase accumulator, as in a wavetable oscillator, not from an integer delay length.
- **Pitch range of a string.** `max_phase_increment = phase_increment_ << 1` (L1108). The current string can be bent up by at most one octave above the pitch it was struck at.
- **Loop filter ("write pointer chases read pointer").** For every cell between `write_ptr` and `read_ptr` (L1158-1176):
  - `dl[w] = (dl[w] + dl[w+1]) / 2`, rounded toward zero (L1165-1166).
  - It then optionally multiplies by `(32768 - loss) >> 15` (L1167-1169).
  - The average is applied only if `Random::GetWord() & 0xffff <= update_probability` (L1163-1164).

  So the damping filter is a fixed 2-tap average applied once per cell per cycle.
- **TIMBRE (`parameter_[0]`, "Decay").**
  - Below half: `update_probability = 65535`, so cells are always averaged, and `loss = max(256, 4096 - (phase_increment_ >> 14)) * (16384 - timbre) >> 14`. That is extra gain loss of up to 4096/32768 = 12.5% per cell-update. It shrinks toward 0 at TIMBRE = 0.5 and is pitch-dependent, with the most loss on low notes.
  - Above half: `loss = 0` and `update_probability = 131072 - (timbre >> 3) * 31`, which falls to about 4127/65536, roughly 6% at full TIMBRE. This is probabilistic decay stretching: cells are randomly skipped.
  - Lines L1125-1136.
- **`loss` and `update_probability` depend on the slot's current pitch.** Both come from `phase_increment_`, the current pitch, and apply to all 3 strings, including older ones struck at other pitches (L1125-1136, L1140-1180).
- **Excitation (COLOR, `parameter_[1]`, "Plucking position").** Only read at strike:
  - `width = 3*color/2`, so `initialization_ptr = size * (8192 + width) >> 16` (L1110-1112). That is about 12.5% to 87.5% of the table.
  - Over that many output samples, the cells are filled from the top down with `(old_cell + 3 * Random::GetSample()) >> 2`, white noise mixed with whatever was in the cell. Those samples are also sent straight to the output (L1147-1152).
  - The rest of the table keeps its old contents. These are zeros for a voice that starts from silence in Atlas (power-on reset), or a previous note's residue otherwise.
- **Integer arithmetic.** The delay cells are `int16_t` and the arithmetic is integer, with `>> 1` and `>> 15` truncations. The output is int16, later masked by the optional bit-reduction setting (`kBitReductionMasks`, full resolution 0xffff by default). — [digital_oscillator.cc L1144-1170](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.cc); [braids_engine.cpp L18-22, L108-115](file:///C:/programming/atlas/src/synthesis/effects/braids/braids_engine.cpp)
- **No parameter smoothing.** `RenderPlucked` reads `parameter_[]` directly.

**Bowed string (`RenderBowed`, [digital_oscillator.cc L1190-1296](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.cc))**
- **Also half rate.** The comment says "Rendered at half the sample rate (for avoiding big rounding error in coefficients of body IIR filter)" (L1233-1234). It uses the same averaged pair output (L1281-1283).
- **Delay lines are 8-bit.** `int8_t bridge[kWGBridgeLength=1024]` and `int8_t neck[kWGNeckLength=4096]` (header L41-42, L372-375). Values are written `>> 8` (L1269-1270) and read back `<< 8` (L1247-1249).
- **Delay length.** `delay = (delay_ >> 1) - (2 << 16)`: half of `ComputeDelay`'s 16.16 value, minus a fixed 2-sample "compensation for 1-pole delay" (L1219). `ComputeDelay` interpolates `lut_oscillator_delays` linearly in 1/8-semitone steps (L73-92). A note too long for the buffers is transposed up an octave (L1221-1226).
- **Bow position (COLOR).** `parameter_1 = 6 + (color >> 9)` gives 6..69, and `bridge_delay = (delay >> 8) * parameter_1`, about 2.3% to 27% of the string (L1210, L1220).
- **Fractional delays.** Both lines use linear interpolation (`Mix`) between two taps (L1243-1249; [dsp.h L91-93](file:///C:/programming/atlas/src/synthesis/effects/stmlib/stmlib/utils/dsp.h)).
- **Bridge reflection.** A one-pole low-pass, `lp = (x*14008 + lp*18022) >> 15`, so gain 0.4275, pole 0.55, DC gain about 0.95, then the sign is inverted (L1190-1191, L1250-1251).
- **Nut reflection.** A perfect `-nut_value`, with no loss (L1252).
- **Friction (TIMBRE).**
  - `parameter_0 = 172 - (timbre >> 8)`, so 172..45 (L1209).
  - `friction = |Δv| * parameter_0 >> 5`, clamped to 2^17, then `lut_bowing_friction[friction >> 9]`, a 257-entry table read without interpolation. The interpolated version is commented out at L1266 (L1259-1268; [resources.h L121-124](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/resources.h)).
- **Bow velocity.** Comes from a fixed table, `lut_bowing_envelope` (752 entries), read at `excitation_ptr >> 1`, with the pointer advancing once per 48 kHz sample. It is held at entry 720 once it reaches the end (L1254-1256, L1287-1289). So every note has the same bow-attack shape, about 1500 samples at 48 kHz (computed: roughly 31 ms), and then constant bow speed. Velocity and pressure cannot be set per note.
- **Strike resets everything.** A strike memsets both delay lines and all state (L1203-1208).
- **Body.** One biquad: `temp = x*6553>>15 + y0*6948>>12 + y1*(-2959)>>12; out = temp - y1` (L1192-1194, L1273-1278). It is fed from the bridge, and its output is clipped with `CLIP` (L1280).

**Other context**
- The analog and digital oscillators' phase increments come from table lookups (`lut_oscillator_increments`) interpolated linearly over 16 steps per table entry. — [digital_oscillator.cc L51-71](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/digital_oscillator.cc)
- Optional BITS and RATE degradation (`kBitReductionMasks`, `kDecimationFactors` {24..1}) uses sample-and-hold decimation with no filtering, as on the hardware. It defaults to full resolution and full rate. — [braids_engine.cpp L18-22, L108-115](file:///C:/programming/atlas/src/synthesis/effects/braids/braids_engine.cpp); [synth_parameters.cpp L1883-1886](file:///C:/programming/atlas/src/common/synth_parameters.cpp)
- The Braids type has no unison parameter. — [synth_parameters.cpp L1876-1894](file:///C:/programming/atlas/src/common/synth_parameters.cpp)

### Inferences
Concrete weaknesses that plausibly explain why these models sound "thin, buzzy, metallic, plasticky". These are derived from the code above and not measured.

**Plucked**
1. **Uncompensated pitch bias that rises with pitch (computed).**
   - In the chase loop, the new `dl[c]` is the average of the value read at cell c one period ago and the value read at cell c+1, which came half a cell later. The effective loop delay is therefore the period minus half a cell, so the note plays sharp by a factor of size/(size - 0.5).
   - The table size is a power of two with cells-per-cycle × f in (48 000, 96 000], so size is about 64 at 1 kHz, 32 at 2 kHz and 16 at 4 kHz. That gives an error of roughly +13.5 cents at about 1 kHz, +27 cents at 2 kHz and +54 cents at 4 kHz.
   - The error falls when TIMBRE > 0.5, because averaging then happens less often. Tuning therefore moves with the Decay knob.
   - No test covers this. It should be confirmed by measurement before it is quoted as fact.
   - Good KS practice avoids it: compensate the loop filter's phase delay and tune with a fractional delay (allpass or Lagrange/Thiran).
2. **Timbre and decay jump at power-of-two pitch boundaries (computed: about 93.75 Hz × 2^n, i.e. ~94, 188, 375, 750, 1500 Hz).** The 2-tap average runs per cell, and the number of cells per period halves each time `shift` changes. The per-cycle loss of harmonic k (|cos(πk/size)|) therefore jumps at each boundary, and adjacent notes across one sound unevenly bright and long.
3. **Aliasing and graininess in the attack.**
   - The burst is full-band white noise written one value per cell. The table is read at 1 to 2 cells per 48 kHz output sample with linear interpolation and no band-limiting.
   - At 2 cells per sample, roughly the upper half of the table's spectrum folds back. This is worst in the bright attack.
   - Linear interpolation also adds pitch-dependent low-pass droop and modulation noise.
   - The burst itself (up to ~0.9 of a period) goes straight to the output.
4. **Effective 24 kHz bandwidth, with crude 2x upsampling.** The model renders at 48 kHz, and the 2x upsampling is a simple average of neighbours, so there is droop above ~10 kHz and images that only Atlas's resampler removes. At a 96 kHz host the kernel passes samples through, so those images reach the output.
5. **The damping filter is hard-wired.** It is a fixed 2-point average, with frequency-independent loss (TIMBRE lower half) or random skipping (upper half). There is:
   - no brightness or "damping" low-pass control (one-zero/one-pole with a variable coefficient)
   - no frequency-dependent decay (T60 per frequency)
   - no stiffness/dispersion allpass, so no inharmonicity
   - no pick-position comb (only a truncated noise burst)
   - no dynamic low-pass tied to velocity

   The result is one generic "Karplus" sound with little range from nylon to steel to harp.
6. **The decay-stretch half adds randomness.** Above TIMBRE 0.5, averaging is skipped at random per cell, so each period gets a different filter. This is audible as roughness or pitch jitter on long notes, and it shifts the tuning (point 1).
7. **No velocity.** The excitation amplitude and brightness are always the same: noise × 3/4, with burst length set only by COLOR. Dynamics exist only as Atlas's output level or an envelope, so soft and hard plucks have the same spectrum.
8. **No body or radiation.** The output is the raw string, mono. It sounds thin and "electric" next to an acoustic instrument, whose sound is dominated by body resonances. Mono output (`raw[i].set(lane)` and `lane+1` the same) means no stereo string or body.
9. **Fixed-point loss at the end of notes.** `(a+b)>>1` rounds toward zero, and `*(32768-loss)>>15` truncates; arithmetic shifts of negative numbers round toward -∞, which is asymmetric. Low-level tails get stepped, gritty and DC-biased, then cut to silence early, so the decay sounds short.
10. **Layering artefacts in mono, legato or retrigger.** Three internal strings run in one Atlas voice lane when that lane is struck again while it is still sounding, for example with Legato, mono or a repeated note on the same voice. Older strings stay at frozen pitches but take the *new* note's loss and probability, and the sum is hard-clipped at ±32767, so full-scale noise bursts can distort. In normal polyphonic playing each note starts from silence, so mostly one string sounds.
11. **No sustain or bowing for plucked tones, and no note-off damping.** The note rings out regardless of key release unless Atlas's amp envelope cuts it. Nothing models a damper.

**Bowed**
1. **8-bit waveguide memory.** About 48 dB SNR inside a feedback loop. Quantisation error re-enters the loop every pass and becomes audible hiss, grit or limit cycles. This is probably the biggest cause of a "buzzy/cheap" bowed tone.
2. **Friction table read without interpolation (256 steps).** The stick-slip nonlinearity becomes a staircase, which adds harsh, noisy harmonics and jitter at the slip transitions.
3. **Fixed 31 ms bow-velocity envelope and constant bow speed.** There are no velocity, pressure or bow-speed controls per note, nothing changes while the note is held, and there is no bow-release model. Every note has the same attack and a static sustain.
4. **The tuning compensation is a constant 2 samples.** It does not track the bridge one-pole's frequency-dependent phase delay, and with linear-interpolation fractional delays on both lines, that is likely to detune high notes slightly and make brightness vary with pitch.
5. **Lossless nut and fixed bridge filter.** There is no string-dependent damping or dispersion, so the timbre is the same in every register.
6. **One broad body resonance.** The biquad has a1 = 6948/4096 ≈ 1.696 and a2 = -2959/4096 ≈ -0.722 (computed: pole radius ≈ 0.85, centre ≈ 490 Hz at 48 kHz, bandwidth in the low kHz range), followed by y[n] - y[n-2]. That is a single wide band-pass, not a violin body with many modes. It is likely to sound "nasal/boxy".
7. **Strike clears the whole state.** Every note restarts from silence, so there is no legato bowing across notes in one voice.

**Common to both**
- There is no oversampled or band-limited nonlinearity.
- 16-bit output is followed by a sinc resample. The resampler is fine, but the underlying 48 kHz/16-bit signal caps quality.

### Gaps
- None of the computed numbers have been measured: the pitch bias (+13.5/27/54 cents), the boundary frequencies, the body biquad's centre frequency and Q, and the friction table's shape. `AtlasBraidsTests` does not test plucked or bowed pitch. Measure them, for example with a render plus a frequency estimate as in `braids_tests.cpp` `pitch()`, before stating them as fact.
- I did not inspect the contents of `lut_bowing_friction` or `lut_bowing_envelope` ([resources.cc L513, L703](file:///C:/programming/atlas/src/synthesis/effects/braids/braids/resources.cc)), so the exact friction curve and envelope shape are not described.
- I did not check whether Atlas's voice handler routes Legato or same-note retrigger into the same lane often enough for the 3-string layering to matter in practice.

## Part 2: Atlas infrastructure for a new "String" oscillator type

### Takeaway
An oscillator type is an entry in the `vital::source_types` registry plus four other pieces:
- a slot parameter list (`osc_N_<group>_*`)
- a display name
- a `SynthModule` and `Processor` pair that renders two voice lanes per processor, like `BraidsSource` or `OpenWurliSource`
- connection code in `SourceSlotModule`

Note-on, note-off, kill and velocity reach a source through the `kVoiceEvent` and `kVelocity` inputs, with sample offsets. A self-decaying instrument keeps the voice alive through the `kHold` output (the OpenWurli/OpenB3/Speech pattern).

Precedents for loading on a background thread with lock-free handoff:
- `multisample::Manager` and `speech::Manager`: per-slot shared state, published under the engine's lock.
- `ConvolutionReverbModule`: IR loaded and shaped on a worker, handed over through a try-lock.
- `TableFilter`: a per-voice zero-latency partitioned FFT convolver using `atlas::sharedFft`.

There is no per-slot stage after the voices are summed. A slot can only route to Filter 1/2, the effects, Bus 1-3 or Direct out. A per-slot body convolver must therefore either run per voice, which is expensive (17 copies × 8 slots, the TableFilter model), or need new engine plumbing. The existing workaround is to route the slot to a Bus that has a Convolution Reverb on it.

### Cited Findings

**Type registry and parameters**
- `source_types::Type` is the enum `kWavetable … kSpeech, kNumTypes`. The rule is to "append an enum value (values are stored in presets, never renumber), describe it below, add its display name to strings::kOscillatorTypeNames, give its parameters a slot parameter list in synth_parameters.cpp, and teach SourceSlotModule::createTypeModule". Each `Description` has `id`, `group` (the parameter prefix, e.g. "braids", "wurli", "b3", "speech"), `uses_wavetable`, `uses_sample`, `pitched`, `has_playhead`, `slot_fm` and `slot_rm`. — [source_types.h L24-78](file:///C:/programming/atlas/src/common/source_types.h)
- Display names live in `strings::kOscillatorTypeNames[]`. — [synth_strings.h L223-235](file:///C:/programming/atlas/src/interface/look_and_feel/synth_strings.h)
- Parameter lists are `ValueDetails` arrays such as `braids_slot_parameter_list` and `wurli_slot_parameter_list`. Each type is registered per slot with its own version constant: `kBraidsVersion = 0x02011a`, `kOpenWurliVersion 0x02011c`, `kOpenB3Version 0x02011d`, `kSpeechVersion 0x020126`. The comment says "Added after the slot types: a later version keeps existing host parameter ids". — [synth_parameters.cpp L1873-1909, L2226-2268](file:///C:/programming/atlas/src/common/synth_parameters.cpp)
- `SourceSlotModule::describeType` probes each type once per process to learn its controls. `createPermanentControls` makes permanent `Value`s for every type in every slot, with smoothers disabled until the type is active. Level, pan and the distortion/FM-RM controls are shared (`isSharedSlotParameter`). — [source_slot_module.cpp L63-86, L146-176](file:///C:/programming/atlas/src/synthesis/modules/source_slot_module.cpp); [source_types.h L121-128](file:///C:/programming/atlas/src/common/source_types.h)
- Only the active type's module exists. `prepareActiveType` destroys the old module and creates, connects and `init`s the new one when the type changes. It grows buffers for 2x oversampling up front, because a later quality change happens on the audio thread. — [source_slot_module.cpp L324-392](file:///C:/programming/atlas/src/synthesis/modules/source_slot_module.cpp)
- `createTypeModuleFor` (the switch on type) and `connectTypeModule` wire each module's inputs:
  - Braids: kReset, kVoiceEvent, kMidi.
  - OpenWurli: adds kVelocity and the kHold output.
  - MultiSample: adds kNote, kMidiKey, kVelocity and kRetrigger.

  — [source_slot_module.cpp L88-122, L199-322](file:///C:/programming/atlas/src/synthesis/modules/source_slot_module.cpp)
- `holdsVoiceOpen` and `process` only let Multi-sample, OpenWurli, OpenB3 and Speech hold the voice through `kHold`, and only when their own amp-env mode is selected (`*_amp_env < 0.5`). A new type must be added to both lists. — [source_slot_module.cpp L394-406, L453-459](file:///C:/programming/atlas/src/synthesis/modules/source_slot_module.cpp)
- `ProducersModule` builds the 8 `SourceSlotModule`s and passes reset, retrigger, voice event, MIDI (pitch-clamped), note count, notes pressed, velocity, zone note, MIDI key and sounding voices into each. Each slot's `destination` control picks Filter 1/2, dual filters, Effects, Bus 1-3 or Direct out. — [producers_module.cpp L40, L100-119, L381-400](file:///C:/programming/atlas/src/synthesis/modules/producers_module.cpp)

**Per-voice rendering template (OpenWurli, the cleanest newer model)**
- `OpenWurliModule::init` creates `Value`s for discrete settings (`createBaseControl`) and `Output`s for modulatable ones (`createPolyModControl`). It plugs them into the source, then the shared slot level and pan plus the distortion pair for slot RM. — [openwurli_module.cpp L12-60](file:///C:/programming/atlas/src/synthesis/modules/openwurli_module.cpp)
- `OpenWurliSource::process` handles events in each block:
  - It loops over the 2 voice lanes, reads `events->trigger_mask/trigger_value/trigger_offset`, and renders up to the event's sample offset.
  - On `kVoiceOn` it calls `strike(state, note, velocity_input[lane], …)`. On `kVoiceOff` it calls `reed.noteOff()`. On `kVoiceKill` it calls `fadeOut`.
  - It then renders the rest of the block and sets `hold` to 1 per lane while the reed is active and `kReedEnvelope` mode is on. Finally it applies slot RM, pan and level² × raw.

  — [openwurli_source.cpp L97-181](file:///C:/programming/atlas/src/synthesis/producers/openwurli_source.cpp)
- `BraidsSource` is the template for a model running at a fixed internal rate plus a resampler, and for "reset when starting from silence" (`getResetMask(kReset)`). — [braids_source.cpp L108-211](file:///C:/programming/atlas/src/synthesis/producers/braids_source.cpp)

**Build placement and floating point**
- Most producers and modules go into the fast-math unity file: `braids_source.cpp` and `braids_module.cpp` are in `unity_build/synthesis.cpp`. — [synthesis.cpp L44-47, L105-106](file:///C:/programming/atlas/src/unity_build/synthesis.cpp)
- OpenWurli and OpenB3 sources and modules are listed in `CMakeLists.txt` with `/fp:precise` (MSVC) or `-ffp-contract=off -fno-fast-math`, "Rust's all-pass recurrences…". — [CMakeLists.txt L278-289, L319-332](file:///C:/programming/atlas/CMakeLists.txt)
- Braids is built with `TEST` and `-fwrapv`. — [CMakeLists.txt L267-273, L345-352](file:///C:/programming/atlas/CMakeLists.txt)

**Editor**
- Choices that rebuild the rows are listed in `isRowSwitchingChoice`. For oscillator slots these are `type`, `analog_waveform`, `braids_model`, `*spectral_morph_type` and `random_phase_mode`; a String "excitation mode" choice would be added here. — [synth_editor.cpp L2255-2281](file:///C:/programming/atlas/src/plugin/synth_editor.cpp)
- `oscillatorModeKey` decides when a slot's rows are rebuilt (type × 64 + Braids model, Multi-sample UI state, analog waveform). — [synth_editor.cpp L9829-9856](file:///C:/programming/atlas/src/plugin/synth_editor.cpp)
- Type groups:
  - `add_group(OscillatorRowGroup::kType, "<Type> controls" …)` for most types.
  - `addMultiSampleControlsGroup` and `addSpeechControlsGroup` for types with extra buttons or text.
  - A `kTypeMode` group named after the Braids mode.

  — [synth_editor.cpp L9256-9282](file:///C:/programming/atlas/src/plugin/synth_editor.cpp); [synth_editor.cpp L23646, L23780](file:///C:/programming/atlas/src/plugin/synth_editor.cpp)
- Timbre and Color are relabelled per mode, which is a precedent for mode-dependent labels. — [synth_editor.cpp L9097-9119](file:///C:/programming/atlas/src/plugin/synth_editor.cpp)
- The Convolution Reverb's IR UI is a group of accessible buttons: "Load impulse response file", Browse (from the Impulse Responses folders, `showConvolutionIrBrowserMenu`), Previous, Next and Save, plus the `ir_*` and `fade_*` parameter rows. — [synth_editor.cpp L19205-19244](file:///C:/programming/atlas/src/plugin/synth_editor.cpp); [synth_editor.cpp L24467-24564](file:///C:/programming/atlas/src/plugin/synth_editor.cpp)

**Existing convolution and IR code**
- `ConvolutionReverbModule`:
  - It is an effect (`Effect::kConvolutionReverb`) built on `juce::dsp::Convolution`.
  - One `ConvolutionIrWorker` thread is shared per synth instance, because pre-constructed slot modules would otherwise create dozens of threads.
  - IR audio is rendered and shaped on the worker. JUCE's `loadImpulseResponse` must be synchronised with `process()`, so the audio thread takes a `pending_ir_` buffer with a non-blocking try-lock.
  - `requestIrFile` and `irLoadStatus` serve the UI.
  - IRs are capped at `kMaxIrSeconds = 30`.
  - Until an IR is ready, dry audio passes through.

  — [convolution_reverb_module.h L38-247](file:///C:/programming/atlas/src/synthesis/modules/convolution_reverb_module.h); [convolution_reverb_module.cpp L294-358](file:///C:/programming/atlas/src/synthesis/modules/convolution_reverb_module.cpp); [synth_constants.h L160](file:///C:/programming/atlas/src/common/synth_constants.h)
- IR file reading: `irFromAudioFile` uses `AudioFormatManager` (basic formats) and keeps up to 2 channels and 30 s. Custom IRs are saved *embedded* in the preset under `settings["convolution_irs"][prefix]`, as base64 16-bit PCM with `atpir_version`, name, length and sample_rate (`irToJson`/`irFromJson`). — [convolution_reverb_module.cpp L742-829](file:///C:/programming/atlas/src/synthesis/modules/convolution_reverb_module.cpp); [load_save.cpp L407-416, L832-841, L1803](file:///C:/programming/atlas/src/common/load_save.cpp)
- IR file types are `kIrExtension = "atpir"` and `kIrExtensionsList = "*.atpir;*.wav;*.flac;*.aif;*.aiff"`. The library has a `Kind::kImpulseResponses` folder ("Impulse Responses") in every library. `LoadSave::getAllIrs` and `getAllUserIrs` list IR files. — [synth_constants.h L70-71](file:///C:/programming/atlas/src/common/synth_constants.h); [library_layout.h L41-49](file:///C:/programming/atlas/src/common/library_layout.h); [load_save.cpp L317, L3028-3034](file:///C:/programming/atlas/src/common/load_save.cpp)
- `atlas::sharedFft(order)` hands out one `juce::dsp::FFT` per order for the whole process. With PFFFT or vDSP it is thread-safe and read-only; it was written so that every voice's Filter Table and Spectral source do not each hold one. — [shared_fft.h L11-31](file:///C:/programming/atlas/src/synthesis/effects/spectral_common/shared_fft.h)
- `TableFilter` is the per-voice convolution precedent:
  - It is zero-latency partitioned convolution: the first 128 taps directly, the rest in 128-sample FFT partitions one block ahead.
  - The voice filters use 2048 taps (`kVoiceOrder = 11`); Filter FX uses 4096.
  - Each poly_float voice pair has its own kernel, and kernels are crossfaded.
  - It allocates in `init()` for voices, but waits until its model is selected for FX slots.

  — [table_filter.h L15-28, L53-66](file:///C:/programming/atlas/src/synthesis/filters/table_filter.h); [table_filter.cpp L67-99](file:///C:/programming/atlas/src/synthesis/filters/table_filter.cpp)

**Background loading and saving slot state in presets**
- `SynthBase` creates `multisample::Manager` and `speech::Manager` with apply callbacks. The callback publishes the new shared object into the slot's `MultiSampleSlot`/`SpeechSlot` while holding the engine's `getCriticalSection()`, and frees the previous objects outside the lock. The voice callback reads the slot's type and parameters from `controls_`. — [synth_base.cpp L157-192, L265](file:///C:/programming/atlas/src/common/synth_base.cpp)
- `speech::Manager` details:
  - It renders on a `juce::ThreadPool pool_{1}` and delivers through `AsyncUpdater`.
  - A `Timer` watches the slot parameters, so automation and preset loads re-render.
  - `processPendingResults(blocking=false)` runs on the audio thread when rendering offline.

  — [speech_manager.h L29-118](file:///C:/programming/atlas/src/common/speech/speech_manager.h)
- `SpeechSlot` is shared by every voice copy of its slot module through `std::shared_ptr`. It publishes the current and retired phrase plus a `generation` counter, so notes that started on the old data finish with it. — [speech_slot.h L13-71](file:///C:/programming/atlas/src/synthesis/producers/speech_slot.h); [source_slot_module.cpp L46-53](file:///C:/programming/atlas/src/synthesis/modules/source_slot_module.cpp)
- Saving slot state in presets:
  - Speech saves `settings_data["osc_N_speech_text"]` only while the slot's type is Speech. Multi-sample saves `settings_data["osc_N_multisample"] = spec.toJson()` (path plus content hash). Sample-based types save `osc_N_sample` as JSON.
  - On load, `loadSlotSpeech` and `loadSlotInstruments` read them back.
  - The undo history special-cases `_speech_text` and `convolution_irs`.

  — [load_save.cpp L379-405, L585-611](file:///C:/programming/atlas/src/common/load_save.cpp); [undo_history.cpp L561, L726-732](file:///C:/programming/atlas/src/plugin/undo_history.cpp)
- The host project state carries extra slot data, for example `speech_song`. — [synth_plugin.cpp L39, L1122, L1177-1179](file:///C:/programming/atlas/src/plugin/synth_plugin.cpp)

**Memory constraints**
- `kReserveMemoryOnlyWhileUsed` is true on Windows, because committed pages count against the commit limit even if they are never touched. The voice filters' Reverb memory, parked effect shells' dry history and latency-compensation lines exist only while used. — [common.h L73-84](file:///C:/programming/atlas/src/synthesis/framework/common.h)
- Engine limits: `kMaxBufferSize = 128`, `kMaxOversample = 8`, `kMaxSampleRate = 192000`. — [common.h L50-54](file:///C:/programming/atlas/src/synthesis/framework/common.h)
- Per CLAUDE.md, zero-filled buffers go through `allocateZeroed` (`VirtualAlloc` for blocks of 64 KB or more on Windows). Anything multiplied by the 17 voice copies should be allocated only while it is used; `SynthVoiceHandler::updateReverbMemory` is the reserve-before-switch pattern. — [zeroed_buffer.h L40](file:///C:/programming/atlas/src/synthesis/framework/zeroed_buffer.h); [synth_voice_handler.cpp L725-736](file:///C:/programming/atlas/src/synthesis/modules/synth_voice_handler.cpp); [CLAUDE.md](file:///C:/programming/atlas/CLAUDE.md)

**Files an existing type touches (trace of OpenB3, excluding third_party)**
- `src/common/source_types.h`
- `src/common/synth_parameters.cpp` and `.h`
- `src/interface/look_and_feel/synth_strings.h`
- `src/synthesis/modules/source_slot_module.cpp`
- `src/synthesis/modules/openb3_module.{h,cpp}`
- `src/synthesis/producers/openb3_source.cpp`
- `CMakeLists.txt`
- `tests/openb3_tests.cpp`, `tests/oscillator_modulation_tests.h`
- `bench/atlas_bench.cpp`
- the engine's `README.atlas.md`

Speech additionally touches `load_save.cpp` (slot text), `synth_base.cpp` (manager), `synth_editor.cpp` (custom group), `synth_plugin.cpp` (host state) and `undo_history.cpp`. — [Grep of kOpenB3/OpenB3Module/b3_slot_parameter_list](file:///C:/programming/atlas/src/common/source_types.h); [load_save.cpp L398-404](file:///C:/programming/atlas/src/common/load_save.cpp)

### Inferences

**Files a String type would touch**
- `source_types.h`: append `kString` with group `"string"`, pitched, probably `slot_fm`/`slot_rm` true.
- `synth_strings.h`: add "String" and the excitation-mode and body names.
- `synth_parameters.cpp`: add `string_slot_parameter_list` with a new version constant above 0x020126.
- `source_slot_module.cpp`: create and connect the module, with velocity and kHold; add String to `holdsVoiceOpen` and the hold list in `process`.
- New `string_module.{h,cpp}` and `string_source.{h,cpp}` files.
- `unity_build/synthesis.cpp`, or `CMakeLists.txt` with precise floating point (see below).
- `synth_editor.cpp`: `isRowSwitchingChoice` for the excitation mode, `oscillatorModeKey`, and a custom group with IR buttons like the convolution UI.
- `load_save.cpp`: save and load the body IR as slot state.
- A body-IR manager in `synth_base.cpp`.
- `undo_history.cpp`.
- A new test target and `add_test` lines.
- `README.atlas.md` and `NOTICE` if any third-party code is adapted.
- `migrate`/`updateFromOldVersion` only if an older preset's behaviour changes. Adding a type does not change older presets.

**Floating point.** Karplus-Strong and waveguide loops with allpass tuning are recurrences. Building them under `/fp:fast` risks platform differences: MSVC and clang contract differently, and CLAUDE.md requires that presets sound the same on SSE2 and NEON. The OpenWurli and OpenB3 precedent, listed separately with `/fp:precise` and no FMA contraction, is the safer place for String DSP. Denormals in decaying loops also need flushing or a tiny DC/noise offset.

**Where the body convolver could live**
- **(a) Per voice (accurate, expensive).** A body IR applied before the voices are summed. Each of the 17 voice copies × 2 lanes would need its own frequency-domain delay line, while the IR spectra could be shared read-only across voices and slots. A 0.5-1 s body IR at 48 kHz is 24k-48k taps. Following TableFilter's 128-sample partitions, each lane would need a history of roughly 375 partition spectra × 1 KB, i.e. hundreds of KB per lane and over 10 MB per slot across 34 lanes. That memory must be allocated only while the type is String and the IR is loaded, especially on Windows. A shorter IR (≤ ~100 ms for the body alone) or non-uniform partitions (zero-latency head, larger tail blocks) would cut the cost.
- **(b) Per slot after the voices are summed (cheap).** Body resonance is linear and time-invariant, so convolving the sum of a slot's voices with one IR is mathematically the same as convolving each voice before summing, as long as nothing nonlinear or per-voice (per-voice filters, per-voice panning that differs per voice) sits between them. Atlas has no per-slot stage after the sum (`slot destination` → filters, effects, buses, direct out). It would need new engine plumbing (a per-slot accumulator outside the voice handler) and would break when the slot routes through per-voice filters. Routing to a Bus with Convolution Reverb (100% wet, short IR) already gives this behaviour without code. A String-specific solution could also be a dedicated "Body" effect reusing `ConvolutionReverbModule`'s worker and IR plumbing.
- **(c) Compromise: modal or IIR body per voice.** A bank of resonant filters fitted to the IR, or a short (2048-tap, like TableFilter) per-voice convolution of only the body's early response, with a longer room tail left to effects.

**IR storage in presets.** There are two precedents:
- Embedding the IR as base64 PCM (`convolution_irs`, portable, larger presets).
- Path plus hash (Multi-sample spec, `library_instrument`, which follows library moves through `currentPath`). An IR stored by path would sit in the library's `Impulse Responses` kind. Bank archives (`writeBankArchive`) would then need to carry it, and community sharing would need it embedded or packed. Embedding as Convolution Reverb does is simpler and robust.

**Threading.** Follow `speech::Manager` and `multisample::Manager`:
- Load or decode, resample to the engine rate, and compute the partition spectra on a pool thread.
- Publish a `shared_ptr<const BodyIr>` to a `StringSlot` shared by all voice copies, under `getCriticalSection()`, freeing old ones outside the lock.
- Use a generation counter so sounding notes keep their IR or crossfade.
- Never allocate on the audio thread.

**Excitation modes.** These map onto existing events. Pluck, strike and bow start on `kVoiceOn` with velocity. Note-off can engage damping (the OpenWurli `noteOff` pattern). `kVoiceKill` uses a fast fade. `kHold` keeps the voice alive while the string rings, with an amp-env mode switch like `wurli_amp_env`.

### Gaps
- I did not read `synth_voice_handler.cpp`'s voice lifecycle in detail. It is unconfirmed exactly how `kHold` interacts with Envelope 1 and voice stealing, and how `kVoiceKill` is scheduled.
- I did not inspect how `synth_plugin.cpp` maps the new `osc_N_*` parameters to host parameters. It appears automatic from the `ValueDetails` lists and their version constants, but this is unverified.
- I did not open `multisample::Manager` in detail; it is said to be the model for loading by path plus hash, with library lookup.
- The memory figures for per-voice convolution are rough estimates and have not been measured, for example with `AtlasPreparedEffectTests --construction` or `--editor-memory`.
- I did not check whether `juce::dsp::Convolution` (one loader thread per instance) is acceptable per slot. The ConvolutionReverb comments suggest instances should be few.
