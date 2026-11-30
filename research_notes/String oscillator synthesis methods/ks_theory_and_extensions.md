# Karplus-Strong and Digital Waveguide Plucked-String Synthesis: Theory and Extensions

Scope: notes for building a high-quality, polyphonic, realtime Karplus-Strong / digital-waveguide "String" oscillator in C++ at 44.1–192 kHz.

How to read the sourcing:
- Items in **Cited Findings** were checked against the linked page in this session.
- Items in **Inferences** are derivations or standard results I'm confident of from the literature (Jaffe-Smith 1983, Välimäki et al. 2006, Karjalainen-Välimäki-Tolonen 1998, Van Duyne-Smith 1994, Tolonen et al. 2000, Abel-Välimäki-Smith 2010) but did not re-read here. Where it matters, each is tagged "(background, not re-verified)". Verify those against the primary paper before treating them as quoted fact.
- I could not open several primary PDFs: the Välimäki 2006 UVic copy returned 404, the core.ac.uk copy returned 403, and one PDF downloaded but the text could not be extracted. That is why some formulas sit under Inferences rather than Cited Findings.

Primary references:
- Karplus & Strong, "Digital Synthesis of Plucked-String and Drum Timbres", CMJ 7(2), 1983.
- Jaffe & Smith, "Extensions of the Karplus-Strong Plucked-String Algorithm", CMJ 7(2):56–69, 1983, doi:10.2307/3680063 — [Wikipedia citation](https://en.wikipedia.org/wiki/Karplus%E2%80%93Strong_string_synthesis).
- J.O. Smith, *Physical Audio Signal Processing* (PASP) — [online](https://ccrma.stanford.edu/~jos/pasp/pasp.html).
- Välimäki, Pakarinen, Erkut, Karjalainen, "Discrete-time modelling of musical instruments", Rep. Prog. Phys. 69:1–78, 2006, doi:10.1088/0034-4885/69/1/R01 — [AAU listing](https://vbn.aau.dk/da/publications/discrete-time-modelling-of-musical-instruments).
- Karjalainen, Välimäki, Tolonen, "Plucked-string models: from the Karplus-Strong algorithm to digital waveguides and beyond", CMJ 22(3):17–32, 1998 — [Project MUSE](https://muse.jhu.edu/article/7837/pdf).
- Rauhala & Välimäki, "Tunable dispersion filter design for piano synthesis", IEEE SPL 2006, and the DAFx-06 follow-up — [DAFx archive](https://dafx.de/paper-archive/details/n4Qv1ScD_VbmqShsq0ZVQQ).
- Abel, Välimäki, Smith, "Robust, efficient design of allpass filters for dispersive string sound synthesis", IEEE SPL 2010 (cited via [PASP Dispersion Filter Design](https://ccrma.stanford.edu/~jos/pasp/Dispersion_Filter_Design.html)).

---

## Q1. Original Karplus-Strong and the Jaffe-Smith Extended Karplus-Strong (EKS): what each extension does

### Takeaway
Original KS is a delay line of N samples, filled with white noise and closed through a two-point average. EKS (Jaffe & Smith 1983) wraps this loop in a set of cheap filters, each fixing one musical shortcoming:
- a pick-direction lowpass and a pick-position comb on the excitation;
- a damping filter, a stiffness allpass and a tuning allpass in the loop;
- a dynamic-level lowpass on the output.

Together they turn a "toy" tone into a controllable instrument voice. All of them are first-order or FIR, so per-voice cost is tiny.

### Cited Findings
- **Original KS recurrence:** y[n] = (y[n−N] + y[n−N−1]) / 2, with y[0..N−1] filled with random values. The loop filter is H(z) = (1 + z⁻¹)/2 — [Lynn, Stanford notes](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **KS pitch:** the period is N + 1/2 samples, so f0 = fs/(N + 1/2) — [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **KS as a waveguide:** PASP describes KS as an ideal string with "the simplest frequency-dependent loss filter" (one-zero), with all losses lumped at one point. White noise as the initial delay-line contents plucks the string — [PASP: KS Algorithm](https://ccrma.stanford.edu/~jos/pasp/Karplus_Strong_Algorithm.html).
- **Excitation filtering:** PASP calls white noise "a very energetic excitation", so it is usually lowpass filtered. The lowpass cutoff doubles as a dynamic-level control, because real strings are brighter when played louder — [PASP: KS Algorithm](https://ccrma.stanford.edu/~jos/pasp/Karplus_Strong_Algorithm.html).
- **One-zero loop filter:** H(z) = g0 + g1 z⁻¹. It has linear phase when g0 = g1, which gives a phase and group delay of exactly 1/2 sample. Unity DC gain gives g0 = g1 = 1/2, so H(e^{jωT}) = cos(ωT/2). The half-sample delay "is compensated elsewhere in the loop, such as in the delay-line interpolation filter" — [PASP: One-Zero Loop Filter](https://ccrma.stanford.edu/~jos/pasp/One_Zero_Loop_Filter.html).
- **EKS filter set** — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html):
  - Pick direction: H_p(z) = (1 − p)/(1 − p z⁻¹). Use p = 0 for one pick direction and 0 < p < 1 for the other.
  - Pick position: H_β(z) = 1 − z^(−⌊βN + 1/2⌋), with β ∈ (0,1) the normalised pick position along the string.
  - String damping H_d(z): "typically one or two poles/zeros", and it must satisfy |H_d(e^{jωT})| ≤ 1 for stability.
  - String stiffness H_s(z): an allpass with several poles and zeros.
  - String tuning: H_η(z) = −(η − z⁻¹)/(1 − η z⁻¹), a first-order allpass.
  - Dynamic level: H_L(z) = (1 − R_L)/(1 − R_L z⁻¹), with R_L = e^(−π L T), where L is the bandwidth in Hz and T = 1/fs.
  - η ∈ [−1/11, 2/3] gives tuning delays in [0.2, 1.2] samples. PASP suggests shifting the range to [ε, 1+ε) to avoid near-zero delay, where a pole-zero cancellation on the unit circle occurs.
- **Decay shortening:** y[n] = ρ·(y[n−N] + y[n−N−1])/2 with ρ < 1. This mainly fixes low notes ringing too long — [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **Decay stretching:** y[n] = (1−S)·y[n−N] + S·y[n−N−1], 0 < S < 1. It lengthens high-note decay, since high notes otherwise die too fast, and it changes the loop's phase delay (S = 1/2 is plain KS) — [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **Note articulation:** muting applies a loss factor at note end; slurs change N on the fly; glissandi change N gradually — [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **Origin of the extensions:** they came from Jaffe asking Smith for musical control over tuning, brightness and dynamic level — [PASP KS history](https://ccrma.stanford.edu/%7Ejos/pasp/Karplus_Strong_Algorithms.html), via search summary.

### Inferences
- **Why each extension matters audibly** (background, not re-verified):
  1. *Tuning allpass.* With integer N plus the 1/2-sample filter, the available pitches are fs/(N+½). At 44.1 kHz and C7 (2093 Hz), N ≈ 20.6. Rounding to 20.5 or 21.5 gives errors up to about ±40 cents, so high notes sound badly out of tune without fractional delay.
  2. *Decay shortening/stretching.* KS decay rate per second scales with f0 and with the per-period loss. Low notes ring for minutes and high notes vanish in milliseconds unless ρ and S compensate.
  3. *Pick position comb.* It notches harmonics k ≈ m/β. Plucking near the bridge (β ≈ 0.1) gives a thin, nasal tone; plucking mid-string (β = 0.5) removes the even harmonics and gives a hollow, clarinet-like tone. Its absence is part of why plain KS sounds "generic".
  4. *Pick direction / dynamic lowpass.* These control the spectral tilt of the attack. Soft notes must be darker as well as quieter, or velocity sounds like a volume knob.
- **Two-point average loss per harmonic** (from H = cos(ωT/2)): the loop gain at harmonic k is |cos(π k f0/fs)|. With P = fs/f0 samples per period, harmonic k loses 20·log10|cos(πk/P)| dB per period. For small πk/P the loss per period is about 4.3·(πk/P)² dB, and there are f0 periods per second. So the fundamental (k = 1) loses about 4.3·π²·f0³/fs² dB per second, and its decay time scales roughly as 1/f0³. A note two octaves lower rings about 64× longer. This is why plain KS decay is so uneven across the keyboard.
- **Sample-rate scaling:** every coefficient here (ρ, S, R_L, p, loss filter) is per-sample. In a 44.1–192 kHz plugin, express parameters in physical units (Hz, seconds, T60, β) and recompute coefficients per sample rate. Otherwise brightness and decay change by up to 4.35× between 44.1 kHz and 192 kHz.

### Gaps
- Full text of Jaffe & Smith 1983 was not fetched. The exact S-to-phase-delay formula is not reproduced here: for 0 < S < 1, the loop delay at DC is S samples rather than ½ (exact at DC), with frequency-dependent error. The paper's suggested value ranges for p and ρ were not fetched either.
- PASP's EKS block diagram is an image, so the filter order in the loop was not readable. Conventionally the excitation filters (H_p, H_β) sit outside the loop, the in-loop filters are H_d, H_s and H_η, and H_L sits at the output.

---

## Q2. Tuning accuracy: allpass vs Lagrange vs Thiran, high notes, loop-filter phase compensation, and glides/vibrato without clicks

### Takeaway
Total loop delay must equal fs/f0, and that total is the sum of every component's phase delay at f0:

  N_int + d_frac + τ_lossfilter(f0) + τ_dispersion(f0) + τ_other(f0) = fs/f0

A first-order allpass (or a Thiran allpass) is ideal for static fine tuning, because its magnitude is exactly 1 and so it adds no extra damping. It handles modulation poorly: recursive state causes transients and zipper noise. Lagrange FIR (order 3–5) is the robust choice for pitch bends and vibrato, at the cost of slight high-frequency damping that varies with the fractional delay.

### Cited Findings
- **First-order allpass interpolator:** H(z) = (η + z⁻¹)/(1 + η z⁻¹), with y(n) = η[x(n) − y(n−1)] + x(n−1). For delay Δ, η ≈ (1−Δ)/(1+Δ), and the phase delay is exact at DC — [PASP: First-Order Allpass Interpolation](https://ccrma.stanford.edu/~jos/pasp/First_Order_Allpass_Interpolation.html).
- **Allpass delay range:** use Δ ∈ [0.1, 1.1] (η ∈ [−0.05, 0.82]). Avoid Δ near 0, where a pole-zero cancellation is sensitive to round-off — [PASP: First-Order Allpass Interpolation](https://ccrma.stanford.edu/~jos/pasp/First_Order_Allpass_Interpolation.html).
- **Allpass under modulation:** it is recursive, so it is unsuitable for random-access interpolation and must run continuously to reach steady state. Ramping its coefficient "grows" or "hides" one sample of delay, which must be handled when the integer index crosses a boundary. PASP has a separate subsection, "Minimizing First-Order Allpass Transient Response" — [PASP: First-Order Allpass Interpolation](https://ccrma.stanford.edu/~jos/pasp/First_Order_Allpass_Interpolation.html).
- **Thiran allpass of order N, delay Δ = N + δ:** H(z) = z^{−N}A(z^{−1})/A(z), with a_k = (−1)^k C(N,k) ∏_{n=0}^{N} (Δ−N+n)/(Δ−N+k+n). It has maximally flat group delay at DC. Rule of thumb: Δ ≈ order, which keeps it stable. Thiran is described as the recursive counterpart of Lagrange (both maximally flat at DC), which suits tuning, since pitch perception is most sensitive at low frequencies — [PASP: Thiran Allpass Interpolators](https://ccrma.stanford.edu/~jos/pasp/Thiran_Allpass_Interpolators.html).
- **Compensating the loop filter's delay:** the 1/2-sample delay of a linear-phase one-zero loop filter must be compensated in the interpolation filter — [PASP: One-Zero Loop Filter](https://ccrma.stanford.edu/~jos/pasp/One_Zero_Loop_Filter.html). A low-order IIR loss filter's phase may be ignored only "if tuning is unaffected"; otherwise adjust the tuning allpass to compensate — [PASP: Damping Filter Design](https://ccrma.stanford.edu/~jos/pasp/Damping_Filter_Design.html).

### Inferences
- **Tuning recipe** (standard practice, background):
  1. Compute P = fs/f0.
  2. Subtract the phase delay at ω0 = 2π f0/fs of every in-loop filter: τ(ω0) = −∠H(e^{jω0})/ω0. Evaluate this for the actual loss filter and dispersion filter (complex evaluation, or closed form for one-pole/one-zero filters); do not assume the DC value.
  3. The remainder is N_int + Δ, with Δ placed in the interpolator's comfortable range ([0.1, 1.1] for a first-order allpass; around (order−1)/2 to (order+1)/2 for Lagrange, i.e. keep the read point centred in the taps).
  - Recompute whenever f0, the brightness/damping setting or the dispersion amount changes. All three change the loop phase.
- **One-pole loss filter phase delay** (background): for H(z) = g(1+a)/(1+a z⁻¹), ∠H = −atan2(−a sin ω, 1 + a cos ω), so τ(ω) = atan2(−a sin ω, 1 + a cos ω)/ω (with a < 0 for a lowpass). Near DC, τ ≈ −a/(1+a) samples. At high f0 the DC approximation fails, which is a classic source of sharp or flat top notes.
- **High notes:**
  - At 44.1 kHz, notes above ~2–4 kHz have P below about 20 samples. The fixed delays of the loss filter, interpolator and dispersion filter can then consume a large fraction of the loop, or even exceed P.
  - Options:
    - Upsample the string loop, e.g. run it at 2× when P is below about 16–32 samples.
    - Reduce the dispersion filter order for high notes.
    - Use a zero-latency loss filter (one-pole or a 3-tap symmetric FIR with its delay accounted for).
  - Running at 96/192 kHz eases this naturally, but costs 2–4× CPU per voice. Polyphonic plugins sometimes run strings at a fixed internal rate (e.g. 48 kHz) and resample. Note that this would change brightness with host rate unless parameters are in physical units.
- **Pitch bends and vibrato** (background; Välimäki and Laakso's fractional-delay tutorial, IEEE SPM 1996, and Välimäki et al. 2006):
  - **Lagrange (3rd order) FIR** has no state, so a coefficient change takes effect instantly with no transient. It is the usual choice for modulated delays.
  - Its drawback is a magnitude droop at high frequencies, worst at δ = 0.5. That droop adds extra, pitch-dependent loop damping, so the brightness at a fractional delay of 0.5 differs from that at 0. The effect is audible as subtle brightness flutter during slow vibrato. Using 4th–5th order, or oversampling, reduces it.
  - **Linear interpolation** is the worst: strong δ-dependent lowpass, so low and high notes and vibrato produce audible brightness modulation.
  - **First-order allpass** is perfect for static tuning (no amplitude loss). Under modulation, coefficient changes cause small transients. Larger jumps, such as the integer part of the delay changing, click unless handled: Van Duyne-Jaffe-Scandalis-Stilson's transient elimination, or a short crossfade between two read taps.
  - **Practical hybrid:** use an allpass for the static fractional part and keep modulation small and smoothed (per-sample coefficient interpolation). Alternatively, use Lagrange-3 for everything and compensate its loss by slightly reducing the loss filter's damping.
- **Smoothing:** compute coefficients per sample or every few samples, with the pitch-control signal smoothed (one-pole, about 5 ms). Never let the read index jump.
- **Long glides:** changing the delay length changes the pitch of the energy already in the line (Doppler-like) as well as the resonance, which is physically correct for a tension change. Shortening the line very fast creates a brief, buzzy pitch overshoot.

### Gaps
- The PASP subsection "Minimizing First-Order Allpass Transient Response" was not fetched, so the exact transient-suppression method is not reproduced.
- I found no quantitative listening-test data in-session comparing Lagrange vs allpass for vibrato in KS loops.

---

## Q3. Frequency-dependent decay: designing the loop loss filter from T60, consistent decay across the keyboard, brightness/damping controls

### Takeaway
Specify decay physically: T60 at DC (sustain) and at high frequency (damping/brightness). Map T60 to per-period loop gain at a few frequencies, then fit a low-order filter. Välimäki's one-pole loss filter H(z) = g(1+a)/(1+a z⁻¹) is the standard realtime choice: two coefficients, about 3 multiply-adds per sample. Because the gain is per loop period, deriving g and a from T60 automatically keeps decay consistent across the keyboard.

### Cited Findings
- **Stability:** the damping filter must satisfy |H_d| ≤ 1, and is typically one or two poles/zeros — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html).
- **Design methods:**
  - For strings with negligible dispersion (guitar), linear-phase FIR design (remez/firls/fir2) gives good quality at very low order, because strings are lightly damped.
  - Alternatively, fit a low-order IIR to a minimum-phase version of the desired magnitude. Its phase is then subtracted from the target phase when designing the tuning/dispersion allpass.
  — [PASP: Damping Filter Design](https://ccrma.stanford.edu/~jos/pasp/Damping_Filter_Design.html)
- **Decay shortening factor ρ:** it scales the whole loop gain and mainly fixes low notes that ring too long — [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).

### Inferences
- **T60 to loop gain** (background, standard): a partial with gain G(ω) per loop pass, with P = fs/f0 samples per pass, decays by 20·log10 G per P/fs seconds. Hence

  G(ω) = 10^(−3·P / (fs·T60(ω))) = 10^(−3 / (f0·T60(ω)))

  and the per-sample equivalent is 10^(−3/(fs·T60)).
- **Välimäki one-pole loss filter** (background; Välimäki et al. 1996 JAES "Physical modeling of plucked string instruments with application to real-time sound synthesis", and the 2006 review):
  - Form: H(z) = g·(1+a)/(1 + a z⁻¹), with −1 < a < 0, so it is a lowpass with DC gain g.
  - g = 10^(−3/(f0·T60_dc)).
  - a is chosen so that |H(e^{jω_h})| equals the target G at some high frequency ω_h, e.g. ω_h = π (Nyquist) or a chosen "damping frequency". The magnitude is |H(ω)| = g(1+a)/√(1 + 2a cos ω + a²).
  - Solving for a at ω = π gives |H(π)| = g(1+a)/(1−a) = G_π, so a = (G_π − g)/(G_π + g). This is valid when G_π < g, which yields a < 0.
  - Typical guitar fits (from published tables, recalled, not re-verified): g ≈ 0.99–0.9995 and a ≈ −0.001 to −0.05 per period at 44.1/22.05 kHz.
- **Two-point / three-tap FIR alternative:** H(z) = b1·z + b0 + b1·z⁻¹ (zero-phase; implement as causal with 1 sample of delay), with DC gain b0 + 2b1 = g and Nyquist gain b0 − 2b1. Choosing those two gains from two T60s is closed-form, there is no phase to compensate beyond 1 sample, and it is very cheap. This is the "length-3 FIR loop filter" in PASP and is used widely, e.g. Smith's and Bank's piano work.
- **Keyboard consistency:** if the user sets T60_dc(note) and T60_hf(note) and coefficients are derived per note, decay is equal across the keyboard by construction.
  - Real instruments have shorter T60 for higher notes, roughly T60 ∝ 1/f0^k for some k between 0.5 and 1.
  - Expose a "decay key-tracking" control: T60(f0) = T60_ref·(f0/f_ref)^(−k).
  - A "brightness/damping" control sets the ratio T60_hf/T60_dc, or the frequency where damping begins.
- **Must-haves:**
  - Clamp G < 1 strictly, e.g. G ≤ 0.99999, because round-off can push the loop gain over 1 and blow up a polyphonic voice.
  - Use double precision (or carefully ordered float) for the coefficient computation when T60 is very long.
- **Release/mute:** on note-off, crossfade to a much shorter T60, e.g. 50–150 ms ("finger damping"). Abruptly truncating the delay line clicks.
- **Measured-data designs:** Välimäki/Karjalainen fit g and a to decay rates of individual partials, estimated by STFT tracking of recorded tones and weighted toward the lower partials. Bank's later work found the one-pole fit adequate for guitar but needing more for piano.

### Gaps
- I could not open the PDF of Välimäki et al. 2006 (404) or the 1996 JAES paper, so the exact weighting function and the published per-note g/a tables are not quoted.
- I found no specific numeric k for T60 key-tracking in-session. The range above is an inference from general acoustics knowledge.

---

## Q4. Inharmonicity and dispersion: allpass dispersion filters for stiff strings; how much it matters for guitar vs piano

### Takeaway
Stiffness makes higher partials sharp: f_n = n·f0·√(1 + B n²). A waveguide reproduces this with an allpass in the loop whose group delay falls with frequency. For guitar (B ≈ 10⁻⁵–10⁻⁴) it is subtle and usually skipped, or done with one or two first-order sections for "steel" character. For piano (B ≈ 10⁻⁴–10⁻³, larger for bass strings) it is essential: allpass cascades of order 4–20, often designed with closed-form Thiran-based (Rauhala-Välimäki) or Abel-Välimäki-Smith formulas.

### Cited Findings
- **Families of dispersion-filter design methods:**
  - optimized parametric (optimal group-delay designs);
  - closed-form parametric (formulas in terms of inharmonicity);
  - nonparametric (from measured data; suboptimal, but can reach very high order).
  — [PASP: Dispersion Filter Design](https://ccrma.stanford.edu/~jos/pasp/Dispersion_Filter_Design.html)
- **Rocchesso & Scalcon:** least-squares allpass design (Lang-Laakso) with Bark-scale warping, calibrated to recorded piano strings. It tuned the first several tens of partials with a total allpass order of 20 or less — [PASP: Dispersion Filter Design](https://ccrma.stanford.edu/~jos/pasp/Dispersion_Filter_Design.html).
- **Further methods:** Rauhala & Välimäki give a "dynamically tunable method based on Thiran's closed-form maximally flat group-delay formulas". Abel, Välimäki and Smith give "an improved closed-form solution for robust design of very high-order allpass filters" — [PASP: Dispersion Filter Design](https://ccrma.stanford.edu/~jos/pasp/Dispersion_Filter_Design.html).
- **Rauhala-Välimäki (SPL 2006):** cascades second-order allpass sections whose coefficients come from simple formulas based on Thiran design. The DAFx-06 follow-up uses a cascade of first-order allpasses with an arbitrary number of sections, in closed form, and shows integration into a waveguide piano — [DAFx-06 paper listing](https://dafx.de/paper-archive/details/n4Qv1ScD_VbmqShsq0ZVQQ); [search summary of SPL letter](https://typeset.io/papers/tunable-dispersion-filter-design-for-piano-synthesis-fy4bq64bfk).
- **Abel-Välimäki-Smith (2010):** "numerically robust and yields stable allpass filters", and is positioned as more robust and efficient than Rauhala-Välimäki — via search summary of [PASP: Dispersion Filter Design](https://ccrma.stanford.edu/%7Ejos/pasp/Dispersion_Filter_Design.html).
- **Stiffness allpass in EKS:** H_s(z) is an allpass "with several poles and zeros" — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html).

### Inferences
- **Van Duyne-Smith 1994** (background; "A simplified approach to modeling dispersion caused by stiffness in strings and plates", ICMC 1994): a cascade of M identical first-order allpasses, H(z) = [(a + z⁻¹)/(1 + a z⁻¹)]^M, gives a monotonically decreasing group delay for a < 0 (i.e. stretched partials). The single coefficient a and count M set the amount. It is cheap (M multiply-adds) and easy to tune by ear, but not accurate for fitting a measured B.
- **Group delay a dispersion filter must provide** (background): for a loop of total delay D(ω), partial n is at the frequency where ω·D(ω_n) = 2πn. Target D_disp(ω) = total target delay minus the rest of the loop. Subtract the dispersion filter's group/phase delay at f0 from the delay line, so the fundamental stays in tune.
- **Cost:** order-M first-order cascade ≈ M multiply-adds and M states per sample per string. For a guitar, M ≤ 4 is plenty. For piano bass strings, 8–16 or more. A polyphonic 16-voice piano with order-16 dispersion is still cheap on modern CPUs.
- **Audibility:** dispersion gives the "metallic/piano" quality and makes low piano notes "beat" against themselves. On nylon guitar it is barely audible. On steel strings, a small amount adds realism on low strings.
- **Precision:** high-order allpass cascades are sensitive to coefficient precision, and also have large DC delay that limits the highest playable note. This is another reason to limit order for high notes and to use double precision for the coefficient design.

### Gaps
- Exact Rauhala-Välimäki and Abel-Välimäki-Smith coefficient formulas were not retrieved (paywalled IEEE), so the implementer should obtain them.
- Typical B values per instrument are given from general knowledge, not a fetched source.

---

## Q5. Two polarizations, sympathetic strings, nonlinearities

### Takeaway
Real strings vibrate in two transverse planes with slightly different effective lengths and damping. Two slightly detuned, differently damped loops summed together give beating and a two-stage ("double") decay: a fast initial drop, then a long tail. This is one of the cheapest, most audible realism gains (2× string cost).

Sympathetic resonance couples other open strings through the bridge. Tension modulation makes strong plucks start slightly sharp and glide down, and can be modelled cheaply by modulating the fractional delay with the string's energy. Fret buzz and sitar "jawari" are amplitude-dependent clipping/displacement nonlinearities at the termination.

### Cited Findings
- **Polarization coupling in commuted synthesis:** PASP notes that the string is the least linear element. Its main nonlinearity is "a slight pitch rise with amplitude" plus "coupling between polarizations", and vibrato makes it time-varying. These are small enough that commuting the body still gives substantially the same sound — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Tension modulation reference:** Tolonen et al., IEEE Trans. Speech and Audio Processing 8(3):300–311, 2000, covers the tension-modulation nonlinearity in waveguide strings — via search summary from [Aalto repository listing](https://aaltodoc.aalto.fi/items/2a2302cd-d0d7-4390-b531-fc743eff29e2).
- **Nonlinear string modelling:** the Välimäki et al. 2006 review includes "new results on digital waveguide modelling of a nonlinear string" — [AAU listing](https://vbn.aau.dk/da/publications/discrete-time-modelling-of-musical-instruments).

### Inferences
- **Dual polarization** (background; Karjalainen-Välimäki-Tolonen 1998, Välimäki et al. 2006):
  - Two string models, horizontal and vertical, with delay lengths differing by about 0.1–1 cent to a few cents, and the vertical one usually damped more (shorter T60).
  - Split the excitation between them with a "polarization angle" mix m: in_h = m·x, in_v = (1−m)·x.
  - Sum the outputs, optionally with cross-coupling via the bridge. The KVT model feeds a fraction g_c of one polarization's output into the other. Keep the coupling matrix passive (eigenvalues < 1).
  - Audible result: slow beating at |f_h − f_v| Hz plus a two-slope decay envelope.
  - Implementation default: detune ≈ 0.5–2 cents; vertical T60 ≈ 0.5–0.7× horizontal. Randomise the detune slightly per note for natural variation.
- **Sympathetic strings:**
  - Option 1: a bank of 6 (guitar) or 12+ (sitar tarafs) undamped open-string loops, driven by the sum of all bridge outputs through a small coupling gain (~0.01–0.05). Polyphonic cost is about 6 more string loops per instrument; share the bank across voices.
  - Option 2: a fixed comb/resonator bank on the summed output.
  - In a synth context, a shared post-voice sympathetic bank tuned to an "open-string chord" parameter is the cost-effective version.
  - Keep total loop gain under 1, including the coupling: feedback through the bridge can otherwise go unstable.
- **Tension modulation / pitch glide** (background; Tolonen et al. 2000, Pakarinen et al.):
  - Effective tension rises with displacement squared, so pitch rises with amplitude and glides down as the note decays.
  - Cheap model: estimate string elongation from the energy in the delay line (a running sum of squared slope or squared sample differences over one period), then modulate the fractional delay: D(n) = D0·(1 − c·E(n)).
  - It needs a smoothly modulated fractional delay, which is a good reason for Lagrange or a well-behaved allpass.
  - Typical glides are a few cents to tens of cents for hard plucks (from general knowledge; not quantified in-session).
- **Fret/finger buzz:** a spatially localised hard limit on displacement. Clip the sum y⁺ + y⁻ at a point on the string, and reflect the excess back into the travelling waves. In a single-delay-loop KS, an approximation is a soft clipper in the loop on a band-passed component. Watch for aliasing: oversample or use polynomial soft clippers.
- **Sitar/tanpura jawari:** a curved bridge that shortens the effective string length when displacement is large. Model it with displacement-dependent delay or a bridge-contact nonlinearity (Siddiq 2012 and Välimäki et al. have papers; not fetched).

### Gaps
- No in-session numeric data on typical polarization detuning or coupling coefficients from measured guitars. The values above are implementation defaults, not cited.
- The Tolonen 2000 formulas were not retrieved.

---

## Q6. Commuted synthesis vs a separate body filter/convolution

### Takeaway
Because string and body are approximately LTI, their order can be swapped: convolve the excitation with the body impulse response once, store it as a table, and pluck the string with that table. The body then costs nothing per sample.

The trade-offs:
- you lose independent body outputs/parameters;
- excitation tables are needed per body and per dynamic level;
- it breaks down somewhat with nonlinear strings or time-varying effects (vibrato, tension glide);
- re-triggering a still-ringing string with a long table works, since the table is just added in.

A post-string body filter (low-order resonator bank, or a shared partitioned convolution on the summed bus) costs more but stays editable. In a polyphonic synth a single shared body convolution after the voice sum is often the pragmatic middle ground, because it is not per-voice.

### Cited Findings
- **The core idea:** string and body combine multiplicatively and are approximately LTI, so they can be commuted. The excitation is convolved with the resonator IR into one aggregate excitation table. This replaces the body filter with an inexpensive lookup, which matters for single-processor polyphonic synthesis. In the simplest case, the string is plucked with a half-windowed body impulse response — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Force injection:** a force per sample divided by 4R gives the velocity injected into both travelling-wave directions — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Pick position in commuted form:** a single one-direction impulse loses the pick-position effect. It can be restored with a second, negated impulse delayed by the round-trip time to the bridge (the comb 1 − z^(−βN)) — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Limitations:** commuting is not exact, because string nonlinearity (pitch rise with amplitude, polarization coupling) and vibrato are time-varying. Separate body outputs are lost, though mixing several body outputs can be simulated by mixing excitation tables — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Tables:** multiple tables can cover different excitations and resonators, with interpolation along parameter dimensions, and "sampling-synthesis issues apply" — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Shortening tables:** convert the body IR to minimum phase (which keeps the magnitude spectrum), then window the tail. An exponential window uniformly increases damping by radially contracting all poles and zeros — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).
- **Measuring the body:** strike the bridge with a force hammer, record with a microphone, and use an accelerometer for the driving-point impedance. A near output point keeps the response short — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).

### Inferences
- **Karjalainen-Välimäki** (background; CMJ 1998 and ICASSP 1993 "Towards high-quality sound synthesis of the guitar and string instruments"): extract the excitation from a recorded note by inverse-filtering the string model (dividing out the string loop's transfer function), which leaves body + pluck. Truncate or window the result to ~50–200 ms. They also note that the strongest few body modes, i.e. the low air (Helmholtz) and top-plate modes around 100–250 Hz, can be split out as separate low-order resonators. The remaining table is then short, and the main resonances stay tunable (a "body factoring" hybrid; PASP has a subpage "Body-Model Factoring").
- **For a synth oscillator:**
  - Store a few short commuted tables: body type × pick hardness. Read them at a fixed rate (resampled to the host rate), and apply the excitation lowpass, pick-position comb and dynamic filter on top.
  - Optionally add a shared post-voice body EQ/resonator for tone shaping.
  - CPU: table read ≈ free; per-voice 2–3 biquad body resonators ≈ 15 multiply-adds; shared partitioned convolution (FFT, e.g. PFFFT) ≈ fixed cost regardless of polyphony.
- **Re-plucking:** with commuted synthesis, a fresh table injection into a ringing loop sums correctly (linearity). With a separate per-voice body, voice stealing must crossfade the body state too.

### Gaps
- Specific excitation table lengths and sample rates from Karjalainen-Välimäki were not retrieved in-session.
- The "Body-Model Factoring" subpage was not fetched.

---

## Q7. Why KS sounds "cheap/plastic/buzzy/thin", and the fixes

### Takeaway
Most cheap-KS artefacts come from a handful of omissions:
- an unfiltered, identical noise burst every note;
- integer-delay tuning;
- the KS averaging filter's keyboard-dependent decay;
- no pick-position comb;
- no second polarization;
- no body;
- per-sample coefficients that are not rescaled with sample rate;
- aliasing and DC in the excitation.

Each has a cheap, cited or standard fix.

### Cited Findings
- **White noise is too energetic:** it is usually lowpass filtered, and the cutoff should track dynamic level (louder → brighter) — [PASP: KS Algorithm](https://ccrma.stanford.edu/~jos/pasp/Karplus_Strong_Algorithm.html).
- **Integer delay limits tuning:** EKS adds a tuning allpass for this reason — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html); see also the fs/(N + ½) pitch quantisation in [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **Uneven decay across the keyboard:** low notes ring too long (fix with shortening ρ) and high notes too short (fix with stretching S) — [Lynn](https://theory.stanford.edu/~blynn/sound/karplusstrong.html).
- **No body:** fix with commuted synthesis or a body filter — [PASP: Commuted Synthesis](https://ccrma.stanford.edu/~jos/pasp/Commuted_Synthesis.html).

### Inferences
Each item gives the cause, then the fix (standard practice, background).
- **"Plastic/static" from an identical attack each note**
  - Cause: a fixed or wavetable noise burst repeated note after note.
  - Fix: generate fresh noise per note, or pick from several stored excitations. Add small per-note randomisation of β (pick position ±5–10%), excitation cutoff, detune and polarization mix.
- **"Buzzy/harsh/fizzy" attack**
  - Cause: a full-band noise burst, whose energy above about 5–8 kHz rings briefly, sounds like hiss rather than a pluck.
  - Fix: lowpass the excitation, e.g. a one-pole at 1–8 kHz mapped from velocity, or a two-pole. Shape it with a short amplitude envelope or use a shaped pulse: a half-sine or raised-cosine pluck of width ~0.5–3 ms for a finger, shorter for a pick.
- **"Thin"**
  - Causes: single polarization, no body, no low-mid resonance, pick position too close to the bridge, too much loop damping at low harmonics.
  - Fixes: dual detuned polarizations; body resonances near 100–250 Hz; β around 0.1–0.3 (measured from the bridge) as a default; check the loss filter DC gain.
- **"Out of tune high notes"**
  - Causes: integer delay; uncompensated loss/dispersion filter phase delay; evaluating phase delay at DC instead of f0.
  - Fixes: fractional delay, and full phase-delay compensation evaluated at f0 (Q2).
- **Decay too uniform / "synthy"**
  - Cause: all partials decay exponentially at rates fixed by a single two-point average.
  - Fixes: frequency-dependent T60 with a damping/brightness control (Q3). Dual polarizations add two-slope decay, and tension-modulation glide adds pitch life.
- **Aliasing of the excitation at high pitches**
  - Cause: at high f0 the delay line is short (P < ~20), and a noise burst fills the whole line with full-band noise. Its period-P repetition makes every harmonic up to Nyquist equally strong at the start, which sounds harsh and digital. Shaped pulses with sharp edges alias too when resampled.
  - Fixes:
    - Make excitation bandwidth track f0, e.g. cap the excitation lowpass at about 8–16 × f0 or a fixed fraction of Nyquist.
    - Band-limit any pulse or table, e.g. a windowed-sinc-resampled table read at the right rate.
    - Oversample high notes.
- **DC buildup / thumps**
  - Causes: a noise burst with a non-zero mean; asymmetric pulses; nonlinear elements (clippers, buzz); loss filters with DC gain at or near 1 for very long T60, which keep that DC circulating for the whole note.
  - Fixes: remove the excitation's mean (subtract its average over the burst); use a DC-blocker (one-zero/one-pole highpass at ~5–20 Hz) at the output, or in the loop with its phase compensated (it slightly flattens low notes). In this codebase, effects that add DC go through `addsDc`. An oscillator should block its own DC before output.
- **Clicks on retrigger/steal**
  - Cause: re-exciting by overwriting the delay line.
  - Fix: add (sum) the new excitation into the running line. On a voice steal, crossfade or fast-damp the old note (T60 to ~10–30 ms) before reusing the buffer.
- **Denormals**
  - Cause: long decays push loop values into the subnormal range, which costs heavy CPU on x86.
  - Fix: flush-to-zero/denormals-are-zero, or a tiny alternating offset. Stop the voice once its energy falls below about −120 dBFS.
- **Sample-rate dependence**
  - Cause: per-sample coefficients copied unchanged at 44.1 vs 192 kHz alter brightness and decay.
  - Fix: derive everything from physical units (Q1 inference).

### Gaps
- I found no in-session forum (KVR/musicdsp) thread to cite for the practical tips. They come from general DSP practice and are flagged as inference.

---

## Q8. Recommended numeric defaults from the literature

### Takeaway
Cited hard numbers are few. The figures below are the ones the fetched sources state. The rest are implementation defaults derived from the cited formulas and marked as such.

### Cited Findings
- **Tuning allpass:** η ∈ [−1/11, 2/3], i.e. Δ ∈ [0.2, 1.2] samples. Shift the range to [ε, 1+ε) to avoid Δ ≈ 0 — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html).
- **First-order allpass interpolation:** Δ ∈ [0.1, 1.1], i.e. η ∈ [−0.05, 0.82] — [PASP: First-Order Allpass Interpolation](https://ccrma.stanford.edu/~jos/pasp/First_Order_Allpass_Interpolation.html).
- **Pick position:** β ∈ (0, 1), comb delay ⌊βN + ½⌋ — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html).
- **Dynamic lowpass:** R_L = e^(−πL/fs), with L the bandwidth in Hz — [PASP: EKS](https://ccrma.stanford.edu/~jos/pasp/Extended_Karplus_Strong_Algorithm.html).
- **Loop filter:** one-zero with g0 = g1 = ½ (DC gain 1, delay ½ sample) — [PASP: One-Zero Loop Filter](https://ccrma.stanford.edu/~jos/pasp/One_Zero_Loop_Filter.html).
- **Thiran order:** keep Δ ≈ order for stability — [PASP: Thiran](https://ccrma.stanford.edu/~jos/pasp/Thiran_Allpass_Interpolators.html).
- **Piano dispersion:** total allpass order ≤ 20 was enough to tune several tens of partials in a calibrated piano model — [PASP: Dispersion Filter Design](https://ccrma.stanford.edu/~jos/pasp/Dispersion_Filter_Design.html).

### Inferences (implementation defaults; not literature-quoted)
- **Excitation lowpass cutoff:** about 1 kHz (pp) to 10 kHz (ff) for one-pole; for velocity v ∈ [0,1], cutoff ≈ 800·(12)^v Hz. Also cap at ≤ 16·f0 or 0.45·fs.
- **Pick position β:** 0.05–0.5, default 0.13 (about 1/7.5 of the string length from the bridge, typical for guitar). Small random variation per note.
- **T60:**
  - DC: ~2–8 s for low guitar notes, ~0.5–2 s for high notes; expose it with key-tracking.
  - High frequency (4–8 kHz): 0.1–0.5 s.
  - Loop gain per period g = 10^(−3/(f0·T60)), clamped below 0.99999.
- **Polarization detune:** 0.5–2 cents; vertical T60 ≈ 0.6× horizontal; mix 0.3–0.7.
- **Interpolator:** Lagrange-3 (4 taps) when pitch modulates, with the read point kept centred (fractional part plus 1 sample offset). Otherwise a first-order allpass for static notes. A good single choice is Lagrange-3 plus loss compensation, or Lagrange-5 at 44.1/48 kHz.
- **Dispersion:** off for guitar or nylon; 1–4 first-order sections (Van Duyne-Smith) for steel and electric; 8–16 for piano-like.
- **DC blocker:** highpass at 5–10 Hz on the voice output.
- **Release (finger mute):** T60 of 0.05–0.15 s, ramped over ~5 ms.
- **CPU per voice** (single polarization): delay read with Lagrange-3 (4 MACs) + one-pole loss (3) + allpass tuning (3) + excitation filters (~5) ≈ 15–20 flops per sample. Dual polarization doubles it, and dispersion adds M. That is a few hundred flops per sample for 16 voices, which is negligible next to the engine's other DSP. Memory is a delay of fs/f_min samples: about 2,350 samples for 82 Hz at 192 kHz, or ~5,900 floats for a 32 Hz lowest note.

### Gaps
- No fetched source gives the canonical Jaffe-Smith recommended p, ρ or S values, or Välimäki's per-string g/a tables. Obtain the primary papers (JSTOR 10.2307/3680063; JAES 1996; Rep. Prog. Phys. 2006) for those numbers.
