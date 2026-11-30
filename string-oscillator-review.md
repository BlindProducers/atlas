# String oscillator code review

Reviewed: 2026-11-27

Scope: the standalone string voice, oscillator wrapper and module, body loading, and fretboard assignment.

## Correctness findings

1. **[P1] Repeating a fretboard note can leave its previous voice sounding.**
   `src/common/fretboard.h:239` removes the old assignment without emitting note-off. If the repeated note moves to another string, the original voice loses its release path. Reproduced with standard guitar tuning, Hammer-on Reach 0, and notes 45 → 53 → 45. A bowed voice can consequently remain sounding. Release or explicitly transfer the previous assignment.

2. **[P2] Lifting sustain can release a key that is still held.**
   `src/common/fretboard.h:177` processes pending note-offs by pitch. Releasing a note under sustain and pressing it again leaves the earlier pending release in place; lifting the pedal then releases the new press. Reproduced with note 40: note-on, pedal down, note-off, note-on, pedal up. The pedal-up emitted note-off and removed the held assignment. Cancel pending releases when that pitch is pressed again, or track individual presses.

3. **[P2] Body level changes with engine sample rate.**
   `src/synthesis/effects/string/string_voice.cpp:601` normalizes against the body's original discrete energy without accounting for resampling. With a fixed 48 kHz resonant body, output rose approximately 3 dB per sample-rate doubling, while the bare string stayed steady. Include the resampling ratio in the energy calculation and test across rates and oversampling settings.

   Harness measurements, using a 220 Hz exponentially decaying body at 48 kHz, MIDI note 45, Pick excitation, Noise 0, and one-second output RMS:

   | Engine rate | Bare string RMS | Body string RMS | Body/bare |
   | --- | --- | --- | --- |
   | 24 kHz | 0.0575777 | 0.170413 | +9.425 dB |
   | 48 kHz | 0.0576747 | 0.241642 | +12.444 dB |
   | 96 kHz | 0.0577125 | 0.341890 | +15.452 dB |
   | 192 kHz | 0.0577138 | 0.483542 | +18.463 dB |

   These measurements demonstrate the relative sample-rate dependence; they do not establish a universal absolute body/bare level difference.

4. **[P2] A one-sample body impulse produces silence.**
   `src/synthesis/effects/string/string_voice.cpp:714` excludes the final body sample. At 100% Body Mix, `{1}` produced zero output, while `{1, 0}` sounded normally (peak approximately 0.798835 in the harness). `{0, 1}` also produced zero output. Read the final sample using a zero-valued interpolation neighbour.

5. **[P2] Hammer-on damping depends on render block size.**
   `src/synthesis/effects/string/string_voice.cpp:678` applies one fixed attenuation step per loop iteration, even when that iteration contains fewer than 16 samples. Short blocks therefore compress the damping into less time. Base attenuation and its duration on the actual sample count.

   In a 48 kHz harness, a 57 → 59 hammer-on produced tail RMS values of approximately 0.0624781 with 128-sample blocks, 0.0624770 with 16-sample blocks, and 0.0685324 with one-sample blocks. This comparison is supporting evidence of block dependence, not an isolated measurement of attenuation alone: coefficient updates also occur at different intervals.

## Efficiency opportunities

- **Remove audio-thread allocations.** `src/synthesis/effects/string/string_voice.cpp:347` creates temporary vectors in `buildKernel` on every pluck, pick, hammer and finger excitation. Preallocate scratch storage or build directly into existing buffers.
- **Reduce hammer-on memory traffic.** `src/synthesis/effects/string/string_voice.cpp:612` traverses every 16,384-sample delay line in `scaleRinging` every 16 samples during the transition. A lazy gain representation could avoid repeated full-buffer scans, provided excitation and filter-state scaling remain correct.
- **Cache unchanged filter designs.** `src/synthesis/effects/string/string_voice.cpp:686` repeats expensive coefficient calculations every 16 samples during steady notes. Reuse coefficients until pitch, controls, release state or fingertip damping changes.

Performance gains require benchmarking; none were claimed as measured speedups.

## Validation and working-tree state

- All 12 existing string tests passed: tuning, decay, excitations, strings, body, oscillator, envelope, parameters, fretboard, legato, fretboard-engine and editor.
- The existing test executable and string voice object were newer than the reviewed string voice source.
- An isolated C++ harness compiled the current string voice source and exercised the fretboard header. Temporary harness files are under `build/string-review/`.
- No production code was changed during the review. The repository already contained uncommitted changes, including the string oscillator implementation.
- Source line numbers refer to the reviewed working tree and may shift after edits.

Recommended follow-up: add regression coverage for the correctness cases, fix them, then benchmark the performance changes separately.
