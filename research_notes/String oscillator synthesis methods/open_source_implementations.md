# Open-source plucked and bowed string implementations: code-level design choices

Scope: concrete DSP choices in well-regarded open-source string models, for building a Karplus-Strong "String" oscillator in a GPLv3 C++ synth (Atlas). Primary-source reading this session covered Rings `string.cc`, Plaits `string.cc` and `string_voice.cc`, Elements `exciter.cc` and `resonator.cc`, Surge XT `StringOscillator.cpp`, STK `StifKarp.cpp`, `Bowed.cpp` and `Twang.cpp`, and Faust `physmodels.lib` (first 100k characters). Items marked "(unverified this session)" come from background knowledge and need checking before anyone relies on them.

## Q1. Mutable Instruments Rings (string, sympathetic strings, modal) and Elements (exciter, resonator), MIT licence

### Takeaway
Rings' string is a Hermite-interpolated Karplus-Strong loop. It has a combined FIR+SVF damping filter whose cutoff tracks pitch, an allpass "stretch" section for dispersion, noise jitter of the delay length, an amplitude-dependent "curved bridge" delay modulation for the sitar/buzz side, and a linear-resampling fallback for very low notes. Elements, by contrast, is modal: a bank of SVF bandpasses with stiffness-stretched partials, pickup position applied as cosine mode weights, and bowing done with banded waveguides fed through a bow table. Both are MIT, so they are GPLv3-compatible with attribution.

### Cited Findings
**Rings `rings/dsp/string.cc` (MIT, (c) 2015 Emilie Gillet)** — [Source](https://raw.githubusercontent.com/pichenettes/eurorack/master/rings/dsp/string.cc)
- Delay read uses 4-point Hermite interpolation: `s = string_.ReadHermite(delay);`. The auxiliary/position output uses a plain `string_.Read(comb_delay)`.
- Two-stage loop damping. A FIR damping filter is configured as `fir_damping_filter_.Configure(damping_coefficient, brightness, size)`, followed by an SVF low-pass at Q 0.5: `iir_damping_filter_.set_f_q<FREQUENCY_ACCURATE>(damping_f, 0.5f)`.
- Decay maps to an RT60 in samples: `lf_damping = damping_ * (2.0f - damping_); rt60 = 0.07f * SemitonesToRatio(lf_damping * 96.0f) * kSampleRate;`. The per-pass gain is derived from that RT60, so decay time is independent of pitch.
- The loop low-pass cutoff tracks pitch: `damping_cutoff = min(24 + damping^2*48 + brightness^2*24, 84)` semitones above f0, then `damping_f = min(frequency_ * SemitonesToRatio(damping_cutoff), 0.499f)`. Brightness is squared first.
- Infinite-sustain crossfade above damping 0.95: `to_infinite = 20.0f * (damping_ - 0.95f)`.
- Loop-delay compensation: `delay -= 1.0f; // FIR delay.` The IIR's group delay is compensated by scaling the delay through a lookup on the damping cutoff.
- Dispersion is an allpass "stretch" that replaces part of the delay. It runs as a template instance, so it costs nothing when off: `stretch_point = dispersion * (2 - dispersion) * 0.475f`, `ap_delay = delay * stretch_point`, `main_delay = delay - ap_delay`, `ap_gain = -0.618f * dispersion / (0.15f + fabs(dispersion))`, and `s = stretch_.Allpass(s, ap_delay, ap_gain)`. If either sub-delay is under 4 samples, the code falls back to a plain read.
- Above dispersion 0.75, one-pole-filtered noise jitters the delay length: `delay_fm += dispersion_noise_ * noise_amount`.
- Negative dispersion gives the "curved bridge" nonlinearity: `value = fabs(s) - 0.025f; curved_bridge_ = (fabs(value) + value) * sign;`. `sign` is 1.0 for positive samples and -1.5 for negative ones, an asymmetric rectifier. The result shortens the delay: `delay_fm -= curved_bridge_ * bridge_curving;`. This gives a sitar/buzzing-bridge effect.
- Delay, position and dispersion are linearly interpolated per block (`ParameterInterpolator`), and delay is clamped to [4, kDelayLineSize-4].
- Low-pitch fallback: below about 11.7 Hz (when `src_ratio = delay * frequency_` < 0.9999), the loop runs at the lowest possible pitch and the output is linearly resampled. There is no oversampling.
- A DC blocker at about 20 Hz (`dc_blocker_.Init(1.0f - 20.0f / kSampleRate)`) is applied only on the AC-blocking branch, which is mixed in with negative dispersion.
- Pickup position is remapped as `clamped_position = 0.5f - 0.98f * fabs(position_ - 0.5f)` and scales the aux read delay (comb-like position).

**Elements `elements/dsp/exciter.cc` (MIT, (c) 2014 Emilie Gillet)** — [Source](https://raw.githubusercontent.com/pichenettes/eurorack/master/elements/dsp/exciter.cc)
- Seven strike-side exciter models: granular sample player, sample player (8 recorded segments crossfaded), mallet, plectrum, particles, flow, noise. Bow and blow are not in this file.
- All models except the sample players are followed by an SVF low-pass whose cutoff comes from timbre (`lut_approx_svf_g`, fixed resonance arg 2.0). The noise model takes its resonance from `parameter_` instead.
- Mallet: one impulse `GetPulseAmplitude(timbre_)` at the rising edge, shaped by the low-pass. Its damping is `damp_state_ * (1 - parameter_)`.
- Plectrum: a negative impulse `-amplitude * (0.05f + signature_ * 0.2f)`, then after `4096 * parameter^2 + 64` samples a positive impulse of `amplitude`. This models the pick catching and releasing the string. During the catch, damping is `1 - 0.997*(1 - damp)`, and `0.9 * damp` after the release.
- Particles: random impulses while the gate is high, spaced `particle_state_ * 0.15 * kSampleRate` samples apart, with amplitude varying as a random walk. Flow: a smoothed random walk with random sign flips. Noise: white noise.

**Elements `elements/dsp/resonator.cc` (MIT)** — [Source](https://raw.githubusercontent.com/pichenettes/eurorack/master/elements/dsp/resonator.cc)
- Modal bank: harmonics `harmonic += frequency_`, stretched by stiffness, `partial_frequency = harmonic * stretch_factor`. The stiffness increment shrinks per mode (x0.93 if negative, x0.98 if positive) so that partials never fold back. Modes at or above 0.49 fs are dropped.
- Q mapping: `q = 500 * Interpolate(lut_4_decades, damping_ * 0.8)`, multiplied per mode by `q_loss = brightness*(2-brightness)*0.85 + 0.15`. Each filter gets `Q = 1 + partial_frequency * q`, so higher modes decay faster unless brightness is high.
- Position is applied as cosine-oscillator amplitudes per mode. The code comment says: "we directly apply the comb filter in the frequency domain by adjusting the amplitude of each mode in the sum". This avoids flanging when position is modulated.
- Stereo: a side output `sum_side - sum_center` from a second cosine oscillator offset by a 0.5 Hz triangle LFO.
- Bowing uses banded waveguides. Each bowed mode has a delay line of one partial period (halved until it fits), feedback 0.99, and a normalized bandpass with `Q = 1 + partial_frequency * 1500`. The summed output goes through `BowTable(bow_signal, bow_strength)` and is fed back.

### Inferences
- The techniques that matter most for Rings' sound: (1) Hermite rather than linear interpolation, which keeps the loop bright and limits pitch-dependent HF loss; (2) a loop low-pass whose cutoff tracks pitch, so the timbre is consistent across the keyboard; (3) decay specified as RT60, so it is consistent across the keyboard; (4) compensating loop delay for the filters' group delay, so tuning is correct; (5) the asymmetric curved-bridge delay modulation, which gives cheap sitar character.
- For a polyphonic synth oscillator, Rings' linear resampling below about 12 Hz is irrelevant if the delay buffer is sized for, say, 8 Hz at the highest supported sample rate.
- Position via cosine mode weights (Elements) does not carry over directly to a delay-line KS. In a KS, position is usually a comb on the excitation, which flanges when modulated. Modulating the excitation comb only at note-on avoids that.

### Gaps
- Rings' sympathetic-string mode (`string_synth` / `part.cc`, several strings tuned to chord ratios sharing one exciter) and its modal mode were not read this session.
- The exact FIR damping filter in Rings (`fir_damping_filter_.Configure`) lives in stmlib/`dsp/` headers that were not read.
- Elements' `BowTable` function body and the blow/tube exciter (`tube.cc`) were not read. Atlas already vendors stmlib (`src/synthesis/effects/stmlib`), so the headers can be checked locally.

## Q2. Plaits physical models and the improvement over Braids PLUK/BOWD

### Takeaway
Plaits' string (MIT, 2016) is explicitly a "Lite" version of Rings' string. It keeps Hermite reads, the pitch-tracking SVF loop filter, the allpass stretch with delay-length compensation, noise jitter and the curved bridge, and adds a DC blocker inside the loop. Its exciter is a one-period white-noise burst (or, in sustain mode, accent-scaled dust), low-passed at a cutoff that tracks pitch and brightness.

### Cited Findings
- Plaits `plaits/dsp/physical_modelling/string.cc`: the MIT header, (c) 2016 Emilie Gillet, describes itself as a "Lite" version of Rings' implementation. Main read: `s = string_.ReadHermite(delay)`. — [Source](https://raw.githubusercontent.com/pichenettes/eurorack/master/plaits/dsp/physical_modelling/string.cc)
- Loop filter cutoff: `damping_cutoff = min(12.0f + damping*damping*60.0f + brightness*24.0f, 84.0f)` semitones above f0, then `damping_f = min(f0 * SemitonesToRatio(damping_cutoff), 0.499f)`, an SVF low-pass at Q 0.5. Infinite-decay crossfade above 0.95. — same source
- Dispersion compensation is improved over Rings: `main_delay = delay - ap_delay * (0.408f - stretch_point * 0.308f) * stretch_correction`. This corrects tuning for the allpass's phase delay. Gain: `ap_gain = -0.618f * nl / (0.15f + fabsf(nl))`. — same source
- Curved bridge: `bridge_curving = nl*nl*0.01f`, `delay *= 1.0f - curved_bridge_ * bridge_curving`. — same source
- The DC blocker (about 20 Hz) runs on every loop sample before the damping filter: `dc_blocker_.Process(&s, 1)`. This keeps nonlinear or asymmetric modes from building up DC. — same source
- Low-note fallback is the same as Rings'. The code comment reads "we upsample on the fly with a shitty linear interpolator". — same source
- Exciter (`string_voice.cc`): a noise burst of length `1.0f / f0` samples, one period (`2.0f * Random::GetFloat() - 1.0f`). It goes through an SVF low-pass with cutoff `4*f0 * SemitonesToRatio((brightness*(2-brightness) - 0.5) * 72)`, clamped to 0.499, with q 0.5 for a pluck and 1.0 for sustain. — [Source](https://raw.githubusercontent.com/pichenettes/eurorack/master/plaits/dsp/physical_modelling/string_voice.cc)
- Sustain mode replaces the burst with dust: `dust_f = 0.00005 + 0.99995 * density^2` where `density = brightness^2`, and `temp[i] = Dust(dust_f) * (8 - dust_f*6) * accent`. This gives a continuously re-excited, bowed or scraped texture without a friction model. — same source
- Accent pushes brightness and damping toward 1: `brightness += 0.25f * accent * (1.0f - brightness)`. — same source
- The Structure knob maps to non-linearity with a dead zone at 0.24-0.26: below it, negative (curved bridge); above it, positive (dispersion). — same source

### Inferences
- Plaits' recipe, burst length = one period and burst low-pass cutoff = a multiple of f0 moved by brightness, makes the attack spectrum scale with pitch. That is a key reason it sounds consistent across registers, where a fixed-cutoff noise burst sounds thin low and harsh high.
- The DC blocker inside the loop is the cheap fix that makes strong nonlinearity usable.

### Gaps
- Braids' PLUK/BOWD (Atlas already vendors Braids in `src/synthesis/effects/braids`, so this can be checked locally) were not read this session. From background knowledge (unverified this session): Braids PLUK is a short integer-arithmetic KS with a fixed averaging loop filter and limited polyphony inside the macro-oscillator, and BOWD is a simple two-delay bowed waveguide. The Plaits improvements are float processing, Hermite interpolation, a pitch-tracking SVF damping filter, RT60-based decay, dispersion and a filtered excitation. Confirm against `digital_oscillator.cc` in the local Braids copy.
- Plaits' modal engine (`resonator.cc`, "Rings-lite" modal) and its `ModalVoice` exciter were not read.

## Q3. Surge XT String oscillator (GPL-3.0-or-later)

### Takeaway
Two delay lines are seeded by the same exciter and mixed. Reads use 16384-sample SSE windowed-sinc interpolation by default, with linear and zero-order-hold options. The loop has a fixed-Q 0.707 low-pass or high-pass ("Stiffness", bipolar), and empirical pitch-correction tables offset that filter's tuning effect. There are 16 excitation modes (burst or constant: noise, pink noise, sine, ramp, triangle, square, sweep, plus audio in), hard clipping inside the loop, a soft clipper on the output, 2x oversampling with a halfband decimator, drift LFOs and FM on the read position. It is GPLv3, so it is directly licence-compatible with Atlas.

### Cited Findings
All from [Surge StringOscillator.cpp](https://raw.githubusercontent.com/surge-synthesizer/surge/main/src/common/dsp/oscillators/StringOscillator.cpp):
- Design comment: "run two delay lines seeded the same and take two taps". `delayLine[0..1]` are `SSESincDelayLine<16384>`. Mix: `out = val[0] + t2level * (val[1] - val[0])`, with String 2 detuned relatively or by an absolute Hz offset.
- Interpolation: sinc by default (`delayLine[t]->read(v)` with `storage->sinctable`, `init_default_values` sets `os_onex | interp_sinc`). `readLinear` and `readZOH` are selectable.
- Stiffness = a bipolar loop filter tone, 2-pole with Q 0.707. In the default fixed mode, positive values move a high-pass cutoff `tv*(60 - (-70)) + (-70)` and negative values a low-pass `tv*(10-100)+100` (semitone-like units, `calc_omega(cutoff/12 - 2)`). A pitch-tracking mode exists (`lpCutoff = pitch - 40*tv`).
- Tuning correction for the filter's phase delay is empirical: tables `{-0.0591202, -0.122405, -0.225738, -0.406056, -0.7590243}` (negative) and `{0.02752047, 0.09026062, 0.31, 0.615, 0.87}` (positive). The code comment says: "I just whacked at it in a tuner at levels and came up with this".
- Decay maps to feedback gain: `0.85 + 0.5*fbp` for fbp < 0.2, otherwise `0.9375 + 0.0625*fbp`. An extended range is bipolar.
- Loop nonlinearity: `fbv[t] = limit_range(val[t] + fbNoOutVal[t], -1.f, 1.f)`, a hard clip before the write. Output soft clip: `out = out * (1.5 - 0.5*out*out)`. Denormal flush: `if (fabs(filtv) < 1e-16) filtv = 0`.
- Burst modes prefill the delay at `init()`. Constant modes add the waveform every sample, scaled by `examp` (`d0^4` for constant modes, `powf(d0, 0.25)` for burst). The pink noise uses a pre-filtered `dustBuffer`.
- 2x oversampling: phase increments are divided by OS, read offsets multiplied by OS, then `halfband.process_block_D2`.
- Pitch modulation: drift LFOs per string (`drift * driftLFO[i].next()`), pitch clamped to 148 (MIDI note units), and FM by scaling the read offset with `fastexp(limit_range(fmdepth * master_osc * 3, -6, 4))`.
- No explicit DC blocker in this file.
- Known weaknesses flagged in its own comments: "We should do something else with amplitude here", ZOH audio-in in the oversampled case, and the empirical tuning tables. The `& comb_size` write-index mask may be a bug (unverified).

### Inferences
- Surge's "Stiffness" is not physical dispersion. It is a loop low-pass/high-pass whose phase detunes partials, corrected by hand-fitted tables. Rings/Plaits' allpass stretch with analytic compensation is the more principled dispersion. STK's allpass cascade or Rauhala-Välimäki dispersion filters are more accurate still.
- Surge's big strengths for a synth oscillator are the many excitation waveforms, the constant (sustained) excitation that turns the string into a resonator, the two detuned strings for chorus and beating, and FM of the read position. The sinc interpolation keeps HF flat at the cost of CPU.
- Hard-clipping the loop is crude but keeps high-feedback self-oscillation bounded. A tanh or the soft clip used on the output would sound smoother.

### Gaps
- `SSESincDelayLine` kernel size and window, and the exact `charFilt`, were not read.
- No forum comparison of Surge String vs Rings was found.

## Q4. STK: Plucked, StifKarp, Mandolin, Twang, Bowed, Sitar

### Takeaway
STK models are the textbook reference designs: allpass-interpolated delay (DelayA) for plucked strings, a one-zero/averaging loop filter, a pickup comb, frequency-dependent loop gain, and explicit phase-delay compensation. StifKarp's stiffness is four cascaded 2nd-order allpass biquads. Bowed uses two delays split at the bow point, a power-law bow table, and a 6-biquad body filter. The STK licence is permissive (MIT-style), but `Bowed.cpp` carries a waveguide patent notice (Stanford/Yamaha patents, long expired).

### Cited Findings
- StifKarp stiffness: four biquads with `temp = 0.5 + stretch*0.5` (max 0.99999), `A2 = B0 = temp^2`, `B2 = 1`, and `A1 = B1 = -2*temp*cos(2*pi*freq/fs)`, i.e. 2nd-order allpasses. The centre frequency starts at `2*lastFrequency_` and steps by `(0.5*fs - freq)*0.25` per stage. — [StifKarp.cpp](https://raw.githubusercontent.com/thestk/stk/master/src/StifKarp.cpp)
- StifKarp: `delay = lastLength_ - 0.5` (half-sample compensation for the one-zero filter). Loop gain is `baseLoopGain_ + frequency*0.000005`, capped at 0.99999, so higher notes lose less per pass. Pickup comb: `combDelay_.setDelay(0.5 * pickupPosition_ * lastLength_)`, though the comb in `pluck()` is commented out. Pluck excitation mixes noise into the existing loop: `delayLine_.tick(delayLine_.lastOut()*0.6 + 0.4*noise*amplitude)` for one period. Note-off damping: `loopGain_ = (1 - amplitude)*0.5`. CC mapping: sustain `0.97 + v*0.03`, stretch `0.9 + 0.1*(1-v)`. — same source
- Twang (the modern generic KS in STK): loop filter is a two-tap average (`coefficients(2, 0.5)`), replaceable via `setLoopFilter`. Delay compensation: `delay = fs/frequency - loopFilter_.phaseDelay(frequency)`. Pluck-position comb `0.5 * pluckPosition_ * delay`, default position 0.4, default loop gain 0.995 with the same `+ frequency*0.000005` term. — [Twang.cpp](https://raw.githubusercontent.com/thestk/stk/master/src/Twang.cpp)
- Bowed: neck and bridge delays split by `betaRatio_` (default 0.127236) from `baseDelay_ = fs/f - 4.0`. Bow table slope 3.0, offset 0.001, with pressure mapped to `slope = 5 - 4*pressure`. String filter is a one-pole, `pole = 0.75 - 0.2*22050/fs`, gain 0.95. Body: six biquads (an Esteban Maestre violin body fit), e.g. `bodyFilters_[0].setCoefficients(1.0, 1.5667, 0.3133, -0.5509, -0.3925)`. Vibrato 6.12723 Hz with depth up to 0.4. ADSR on bow velocity, `maxVelocity_ = 0.03 + 0.2*amplitude`. The file carries a notice that the waveguide model may be subject to patents held by Stanford University, Yamaha and others; copyright Perry R. Cook and Gary P. Scavone, 1995-2023. — [Bowed.cpp](https://raw.githubusercontent.com/thestk/stk/master/src/Bowed.cpp)
- Faust's equivalent bow table (from the same STK lineage): `bowTable(offset,slope) = pow(abs(sample) + 0.75, -4) : min(1)` with `tableSlope = 5 - 4*bowPressure`. — [physmodels.lib](https://raw.githubusercontent.com/grame-cncm/faustlibraries/master/physmodels.lib)

### Inferences
- `Twang`'s `fs/f - loopFilter.phaseDelay(f)` is the general and correct tuning rule. Any loop filter (Rings' SVF, a brightness one-zero) should be compensated by its phase delay at f0, computed analytically rather than with Surge's hand-fitted tables.
- The STK body filter coefficients (6 SOS) are directly reusable for a "violin body" option and are tiny in cost.
- The frequency-dependent loop gain (`+ f*5e-6`) is a crude equal-decay correction. Rings' RT60-to-gain is better: `g = 10^(-3 / (rt60_samples / period))`.

### Gaps
- From background knowledge (unverified this session): STK `Plucked`, `Twang` and `StifKarp` use `DelayA` (allpass interpolation) for the main loop and `DelayL` for the comb; `Bowed` uses `DelayL`; `Mandolin` uses two detuned strings excited by a commuted body impulse response (sampled mandolin-body "pluck" WAVs `mand1-12.raw`); `Sitar` uses a `DelayA` whose length is modulated by an envelope-follower-like noise term to mimic the jawari bridge. Check the headers (`Twang.h`, `Mandolin.cpp`, `Sitar.cpp`).
- The exact text of STK's licence file (`LICENSE`) was not fetched. It is widely described as an MIT-style permissive licence that asks for acknowledgement.

## Q5. Faust physmodels.lib / pm.lib

### Takeaway
Faust strings are bidirectional waveguide chains with 4th-order fractional delays (`fdelay4`) and a two-zero FIR "bridgeFilter" reflectance that sets brightness and absorption. Guitar body is a pass-through stub. Violin uses an STK-style power-law bow table and a single `resonbp(500,2,1)` body. Licence: LGPL-2.1+ with an exception allowing compiled programs under any licence, which is GPLv3-compatible.

### Cited Findings
All from [physmodels.lib](https://raw.githubusercontent.com/grame-cncm/faustlibraries/master/physmodels.lib):
- `stringSegment = waveguide(nMax,n)`, with `waveguide = waveguideFd4` built on `de.fdelay4` (4th-order fractional delay; Faust's `fdelay4` is Lagrange, unverified this session).
- `bridgeFilter(brightness,absorption,x) = rho * (h0 * x' + h1*(x+x''))`, `h0 = (1+brightness)/2`, `h1 = (1-brightness)/4`, `t60 = (1-absorption)*20`. This is a symmetric (linear-phase) 3-tap FIR with a constant 1-sample delay, so tuning compensation is trivial.
- `nylonString` stiffness 0.4 vs `steelString` 0.05. `elecGuitarBridge` uses `bridgeFilter(0.8,0.6)`. `guitarBody` is "not implemented yet" (pass-through).
- Violin: `violinBridge` reflectance `-bridgeFilter(0.2,0.9)`, `violinBody = fi.resonbp(500,2,1)`.
- `ks`: reflection `refCoef = (1-damping)*0.2+0.8`, with `ksReflexionFilter = (_+_')/2`, the classic averaging filter.
- Licence: GRAME section, LGPL v2.1 or later, with an exception for distributing compiled programs.

### Inferences
- The `bridgeFilter` 3-tap symmetric FIR is the single most reusable piece. It is a brightness-controllable loop filter with exactly 1 sample of delay at all frequencies, so no tuning drift when brightness is modulated. That is a significant advantage over IIR loop filters for a synth oscillator whose brightness is modulatable. Its limit is that it can only go from flat (b=1) to `0.5 + 0.5cos(w)` (b=0).

### Gaps
- `pluckString`/`pluckExcitation` definitions lie beyond the portion read (characters 100k+). From background knowledge (unverified), `pluckString` is a short smoothed noise or impulse burst low-passed by a "sharpness" parameter.

## Q6. Other notable implementations

### Takeaway
SuperCollider's DWG UGens (Victor Bombi) implement the "proper" academic models. DWGPlucked has `c1` (inverse DC decay time) and `c3` (HF loss factor), the Välimäki-style loss parameterisation. DWGPluckedStiff adds a Rauhala-Välimäki tunable dispersion filter. There are also bowed and soundboard variants. Other candidates (Odin 2, Csound, Befaco, Resonarium) could not be verified at code level this session.

### Cited Findings
- DWGPlucked: "Digital wave guide physical model of a plucked instrument". Args: `pos` (0.14 default, relative pluck position), `c1` (inverse of DC decay time), `c3` (high-frequency loss factor), `inp` (the excitation, can be "the first part of a plucked sample for commuted synthesis"), `release`. — [DWGPlucked help](https://depts.washington.edu/dxscdoc/Help/Classes/DWGPlucked.html)
- DWGPluckedStiff "implements inharmonicity due to string stiffness according to J. Rauhala and V. Välimäki, Tunable dispersion filter design for piano synthesis". — [DWGPluckedStiff help](https://depts.washington.edu/dxscdoc/Help/Classes/DWGPluckedStiff.html)
- The sc3-plugins source is under `source/DWGUGens` (GPL, as SuperCollider plugins are). — [sc3-plugins](https://supercollider.github.io/sc3-plugins); [Debian DWG.hpp listing](https://sources.debian.org/src/supercollider-sc3-plugins/3.7.1~repack-2/source/DWGUGens/dwglib/DWG.hpp)
- Csound's original `pluck` opcode source is available. — [csound pluck.c](https://sources.debian.org/src/csound/1:6.18.1+dfsg-4/Opcodes/pluck.c)
- Resonarium (Stanford, gns) is a recent waveguide-synth paper/plugin. The PDF exceeded the fetch size limit and was not read. — [resonarium.pdf](https://web.stanford.edu/~gns/resonarium.pdf)

### Inferences
- The c1/c3 loss parameterisation (Välimäki/Bank one-pole loss filter: `g = 1 - c1/f0`, `a = 4*c3/(f0 ...)` style) separates the fundamental's decay from the HF decay. That maps well onto two synth knobs, Decay and Damping/Brightness. An implementer can derive it from Bank & Välimäki's papers rather than copy code.
- Audible Instruments (VCV Rack, GPLv3 wrapper) is a port of Rings/Elements/Plaits, so it adds no new DSP. Cardinal bundles it.

### Gaps
- DWGUGens.cpp (the 404 path tried was wrong): exact loss-filter coefficient formulas, Thiran vs Lagrange interpolation and the DWGBowed friction model were not read.
- Odin 2 (GPLv3) has no dedicated KS oscillator to my knowledge (unverified). Csound `wgpluck2`/`repluck`, JUCE tutorials and Befaco modules were not examined at code level.
- "Pianoteq-like open alternatives" (e.g. Faust piano, Physis/Polyphone open projects): no reliable sources gathered.

## Q7. Which are considered to sound best, and why

### Takeaway
No direct forum shoot-out (KVR/ModWiggler/lines) comparing Rings, Plaits, Surge and STK was found. The available signals are Rings' standing as a commercial plugin port (Softube) and positive reviews, and a review calling Strymon's KS module a "superb implementation of Karplus-Strong". Code reading suggests why Mutable's models are respected: pitch-tracked damping, RT60 decay, Hermite interpolation, exact tuning compensation, and characterful nonlinearities kept stable by DC blocking.

### Cited Findings
- Rings' "modulated/inharmonic string" mode is "based on extended Karplus-Strong techniques", and Softube licensed it as a commercial plugin (Softube Rings). — [Softube Rings](https://softube.com/rings); [Sound On Sound Rings review](https://www.soundonsound.com/reviews/mutable-instruments-rings); [Ask.Audio review](https://ask.audio/articles/review-mutable-instruments-rings)
- A VCV Rack forum user describes Surge's string-type tools as "banks of karplus strong resonators which allow you to excite them with an input signal" (a discussion of alternatives, not a quality verdict). — [VCV Community thread](https://community.vcvrack.com/t/is-there-a-vcv-rack-equivalent-of-reasons-objekt/20070)
- Strymon SuperKar+ (commercial, closed) was called a "superb implementation of Karplus-Strong" by reviewers. — [Perfect Circuit](https://www.perfectcircuit.com/signal/strymon-superkar-plus-review-1)

### Inferences
- Recommended technique set for the Atlas String oscillator, taking the best of each:
  1. Delay read: 4-point Hermite (Rings/Plaits) or 4th-order Lagrange (Faust fdelay4). Sinc (Surge) is a premium option. Avoid linear except for a "lo-fi" mode (linear interpolation low-passes and detunes high notes).
  2. Loop filter: pitch-tracked low-pass (Rings/Plaits cutoff = f0 x semitone offset) or Faust's 3-tap symmetric bridgeFilter for modulation-safe brightness. Always subtract the filter's phase delay at f0 from the delay length (STK Twang).
  3. Decay: RT60-to-per-period gain (Rings), not a raw feedback gain (Surge, STK).
  4. Dispersion: Plaits' allpass stretch with `0.408 - 0.308*stretch_point` compensation (cheap), or a StifKarp-style allpass-biquad cascade / Rauhala-Välimäki filter for piano-like stiffness.
  5. Excitation: one-period noise burst low-passed at a pitch-relative cutoff (Plaits). Add Elements' plectrum (negative impulse, delayed positive impulse), mallet impulse and particles/dust (sustain). Add Surge's constant-excitation waveforms and audio input for resonator use. Apply the pluck-position comb on the excitation only.
  6. Nonlinearity: Rings' asymmetric curved-bridge delay modulation for sitar, a DC blocker inside the loop (Plaits), and a soft clip rather than a hard clip in the loop.
  7. Extras: second detuned string (Surge, STK Mandolin), drift LFOs, read-position FM, an optional body filter (STK Bowed 6-SOS violin body).
- Licence compatibility with GPLv3: Mutable (MIT), STK (permissive), Faust libraries (LGPL-2.1+ with exception), Surge (GPL-3.0-or-later) and sc3-plugins (GPL) are all usable. MIT/STK code requires keeping the notices (Atlas's `NOTICE` and a `README.atlas.md`).

### Gaps
- No primary forum-consensus threads (KVR, ModWiggler, lines) ranking these were retrieved. Consensus claims beyond the reviews above are not sourced.
