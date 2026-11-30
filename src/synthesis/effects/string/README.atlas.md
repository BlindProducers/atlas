# String oscillator

The String oscillator type plucks, picks, strikes, bows or drives (Custom) a modelled string. The
code is Atlas's own (GPL v3), written from the published descriptions below. Only
the bow's friction curve and the range of its speeds follow the STK's `BowTable`
and `Bowed` classes (Perry R. Cook and Gary P. Scavone, STK licence; see NOTICE).

## Plucked, picked and struck strings

An extended Karplus-Strong string (Jaffe and Smith, "Extensions of the
Karplus-Strong Plucked-String Algorithm", Computer Music Journal 7(2), 1983, and
Julius O. Smith's *Physical Audio Signal Processing*):

- **Delay.** One delay line per string, read with third-order Lagrange
  interpolation, so bends, glides and vibrato move the pitch smoothly. Its
  length is the period less the phase delay, at the fundamental, of every filter
  in the loop, so each note plays in tune (within about half a cent at every rate
  the tests try).
- **Decay and damping.** A one-pole low-pass loss filter, redesigned every 16
  samples when its inputs change. Its gain makes the fundamental fall 60 dB in Decay seconds on every
  note. Damping sets how much faster the highs die: the pole is solved so that
  at 4 kHz (or three times the fundamental, above that) the partials reach
  -60 dB in Decay / 2^(9 x Damping). The loop's gain at DC may not pass 0.99999,
  so on a high note with a long decay the pole is reduced and the decay wins.
- **Stiffness.** Four first-order allpasses with a negative coefficient, whose
  delay falls with frequency, stretch the upper partials sharp (Van Duyne and
  Smith's dispersion by allpass). The pole is chosen for 48 kHz and moved as
  r^(48000 / rate), so the stretch covers the same hertz at every rate; together
  the sections take at most 40% of the period, and their phase delay at the
  fundamental comes off the delay.
- **Excitation.** Built at each note-on, then fed into the loop:
  - Pluck: the finger pad's half-sine pulse (about 1.5 ms, shorter for harder
    notes) blended by Noise with a Hann-windowed noise burst a period long, the
    grain that makes no two plucks alike (Plaits plucks with a burst of that length).
  - Pick: an impulse, with a short decaying scrape set by Noise.
  - Hammer: a half-sine force pulse whose contact time shortens with velocity and
    Brightness (0.3 to 8 ms), with a little felt noise.

  Each is scaled to unit energy, then low-passed by a Butterworth biquad whose
  corner follows the pitch (Brightness: from the fundamental to six octaves
  above; Velocity brightness adds up to two octaves for a hard note), then
  passed through the pluck-position comb, 1 - z^-(position x period) (Jaffe and
  Smith's pick-position filter). Its level carries the energy of a noise burst a
  period long at full scale, never peaking above 3, times a velocity curve.
  The position and brightness vary slightly from note to note, seeded from the
  key and a running count so renders repeat exactly.
- **Second string.** Detune above 0 adds a second string that many cents sharp,
  excited alike and damped a little more, the two spread left and right.
- **Body.** A loaded body impulse response is commuted into the excitation
  (Smith, "Efficient Synthesis of Stringed Musical Instruments", ICMC 1993):
  the string is excited by the body's response instead of an impulse, through
  the same low-pass and comb, which for a linear string sounds as a body after
  it would, for each voice, at the cost of reading a table. Body mix blends the
  bare excitation with it. The body is stored mono, trimmed (from 60 dB below
  its peak to 80 dB below), at most 5 seconds, faded out over 10 ms, and scaled
  to unit energy, and its energy spectrum is kept. At each strike the spectrum, weighted by that note's low-pass and comb, gives the body the energy the bare excitation has after them, so a body plays about as loud as none. A preset embeds it
  as an `.atpir` would (`osc_N_string_body`). It is read at its own sample rate
  with linear interpolation.
- **Note-off.** Release damping moves the decay towards 30 ms on a log scale.
  A re-struck string keeps ringing and takes the new excitation, as a real one
  does.
- **Repeated notes.** `string_repeat` decides what a key played again does
  while its note still rings, held by the sustain pedal or in its release. New
  string (the default, as before) gives it a voice of its own, so the notes
  stack. Restrike has the voice handler hand the new note that note's ringing
  voice (`VoiceHandler::grabRingingVoice`, asked through
  `ProducersModule::restrikesRepeatedNotes` for every slot that is on, plays
  the note's channel and has a String set to Restrike). The voice was not dead,
  so no source resets: the note retriggers and the string is struck again.
  The other slots' notes on that key restart on the same voice. A fretboard
  string already plays one note at a time, so its slot ignores the choice.
- **Restrike damping.** With Restrike or a fretboard, a strike on a string that
  still sounds first meets the ringing (`string_restrike_damping`, 50% by
  default; New string passes 0, since a sounding voice struck anew there is a
  stolen one). At the strike `Loop::smooth` low-passes the wave one trip round
  each loop holds, forwards and backwards so it keeps its phase, at three times
  the fundamental (300 Hz to 1.5 kHz), blended in by the amount: a loop filter
  touches the wave only once a period, too seldom to dull it within a contact.
  The ringing then loses level over the excitation's contact time (Pluck 8 ms,
  Pick 3, Hammer and Custom 4), down to a quarter at 100%, through the same
  `ring_gain_` ramp a hammer-on uses, so the new excitation keeps its own level.
  The bow ignores it.

## Fretboard: hammer-ons and pull-offs

`string_fretboard` chooses an instrument and tuning (`src/common/fretboard.h`,
`kTunings`, append only); Off plays every key on a string of its own. With one
chosen, `SynthBase::routeFretboards` sends presses within the slot's key and velocity
zones to its `atlas::fretboard::Assigner`. Each press keeps its release path across zone edits.

- **Legato.** A note-on while a string holds a note within Hammer-on reach
  (`string_hammer_reach`, frets), struck more than 30 ms after that string's
  pluck, goes on that string: a hammer-on going up, a pull-off going down.
  Releasing the sounding note with a lower finger still down pulls off to it.
- **Plucks.** Any other note goes on a string that can play it (its open note
  up to the last fret), preferring a free one near the hand's last fret. Notes
  within 30 ms of each other are a chord: each on its own string, higher notes
  on higher-sounding strings. Plucking a held string cuts its note. A note no
  string can play goes on the nearest.
- **Sustain pedal.** Held note-offs wait for the pedal to lift.

Each string's notes reach the engine on its own channel
(`vital::voice_channels::stringChannel`, 24 up, eight per slot). The voice
handler gives a string channel one voice, always legato, so a note into a held
string retargets its voice without a retrigger, and a new pluck takes over the
string's ringing voice. The keys play every other slot as before, and start no
voices at all while no slot is left to them. A note-on without a retrigger
(`StringSource::kRetrigger`) calls `Voice::legato`: the string keeps ringing at
the new pitch and the finger adds a little. Cutting the loop to its new
length at once left a kink in the ringing wave that circulated as a buzz, so
the delay reaches the new length over 4 ms, and a fingertip low-pass in the
loop (from 1.5 kHz, fading with a 25 ms time constant, its delay and its loss
at the fundamental compensated) smooths what the change leaves. The finger's
own excitation is a soft pluck: for a hammer-on at 0.2 of a pluck's level and
0.3 darker, for a pull-off at 0.35 and 0.15 darker, at the finger's own
velocity (the voice handler gives a string's legato note its velocity). The
finger also absorbs vibration: a hammer-on leaves 0.7 of it, a pull-off 0.75,
applied sample by sample across the 4 ms. A
steady trill therefore fades, as on a real string. The bow slurs with no new
excitation.

The assigner keeps a model of how loud each string still rings (the strike
level, falling 60 dB in the slot's Decay, and changed by each hammer-on and
pull-off by the same shares, `fretboard.h`), and each voice keeps the same
model of its own string. A finger landing softer than the string still rings
(its velocity's strike level below that level) does not stop the string
cleanly at the fret: it leaves only sqrt(strike / ringing) of the usual share
(`fingerKeeps`), so a soft hammer-on or pull-off into a loud string damps
more of it and sounds quieter. A pull-off on release is flicked at 0.8 of
the lifted finger's velocity. Mono Legato on the keys gives the same hammer-ons.
An arpeggiator playing the slot takes over from its fretboard.

## Bowed string

Smith's bowed-string waveguide as the STK's `Bowed` builds it: two delay lines
meet at the bow, the nut reflects with -1 and the bridge through the loss filter
and dispersion above (so Decay, Damping and Stiffness work as for a pluck). The
bow's force is the velocity difference times the STK's friction table,
(|difference x slope| + 0.75)^-4 clamped to 0.01..0.98, where slope = 5 - 4 x
Pressure before speed compensation. The friction curve's breakaway speed tracks
the stroke speed so soft notes can hold a steady fundamental. A fresh stroke
starts both delay lines with the travelling waves for a single slip per period.
Its output rises with a 20 to 140 ms time constant (faster for harder notes).
The reference speed is 0.03 + 0.2 x velocity. Bow Speed changes the drive,
contact bandwidth and radiated level over 12 ms. Faster strokes bring out the
upper bridge resonance. Slow, irregular variations in bow motion colour the
stroke. Noise sets slip-dependent rosin grain at the output. Above 80% strike
velocity, a stroke can open with the octave-heavy sound of a double slip. A seeded draw
chooses its strength and the chance rises quadratically to 45% at full velocity.
The attack briefly blends the bridge signal with a half-period-delayed copy,
so the even partials stand out and then fall back without circulating in the
guide. On a slur, each side of the guide resamples its travelling wave to the
new length at the finger change. The wave keeps its phase and the bow continues
its stroke. Note-off lifts the bow with a
60 ms time constant, tapering friction and gradually applying release damping.
Both delay lines use Lagrange interpolation
and compensate the bridge filter's phase delay. The bowed output passes through
a built-in body with broad resonances at 460 Hz and 2.4 kHz and a high-frequency
roll-off. Loaded body impulses belong to the three one-shot excitations.

## Custom

The plucked string, struck by an impulse the user shapes and kept going by two
sources with an envelope each (linear attack, decay, sustain and release,
`string_impulse_*` and `string_clock_*`):

- **Impulse.** Built as the pluck's kernel is, at unit energy: a Half sine,
  Raised cosine, Gaussian, Triangle, Ramp up or down, Rectangle, Exponential,
  Dirac, Sinc or Noise burst, its width in milliseconds (0.02 to 20) or as a
  share of the period, its middle moved by Skew. Bipolar plays the shape, then
  its negative, in the same width. Noise blends in a windowed burst, drawn twice
  from the same seed (once for its energy) so nothing is allocated. It then
  passes the same Brightness low-pass and Position comb as a pluck, and the
  note's first impulse plays the body by Body mix. While its envelope is up the
  impulse repeats at a ratio of the note's frequency or at a rate in hertz,
  each repeat taking the envelope's level as it starts. With attack, decay and
  sustain at zero it plays once, a pluck of the user's shape. With an attack
  the first impulse waits for the first repeat or the attack's peak (which
  also strikes, and restarts the repeats, unless a repeat struck in the half
  interval before), so an attack shorter than the repeats delays the strike
  rather than losing it; that impulse plays the body. A repeating
  impulse is never longer than the time between repeats; a noisy one is
  rebuilt at each repeat, so the repeats do not buzz.
- **Clock noise.** Single-sample impulses at Density a second, from a steady
  clock (Jitter 0) to exponential, Poisson spacing (1), each of random or
  positive sign and level varied by Variation. Grain softens them with two
  one-poles scaled to keep their energy; a band-pass (Q 0.71, unit gain at
  Tone) and a comb of their own (Clock position) shape them for the loop.
  Through body plays the body with each impulse, by Body mix: up to eight at
  once, a new impulse taking the read furthest along, so dense clock noise
  plays only a long body's start. Each impulse carries a pluck's energy after
  the grain and band-pass. The bare tick's peak is limited to 3. Pitch sets
  its level using filter energy cached until grain or tone changes by 1%.
  Through body also accounts for the filtered body's energy at the playback rate.

A linear string driven without end grows by 1 / (1 - g) on a partial the drive
lands on, g being the loop's gain per period: 40 dB for a 3 second note at
220 Hz. A peak follower on the string (falling over 50 ms) holds a driven
note near a pluck's level: each impulse is scaled as it starts by a gate that
closes over the top 30% below 1.5 times a pluck's peak at that velocity, times
the source's envelope (and Clock level), so the string follows the envelope
and Sustain sets the held note's level. (Scaling by target / level instead
settles a coherent drive at the square root of its overshoot, several times
the target on a long low note.) Repeats faster than the period carry
sqrt(interval / period) of a pluck, since several land before the follower
sees them. Clock impulses, being random, add as energy: each carries
sqrt((1 - g^2) / r) of a pluck, r being impulses a period. The drive passes
a 5 Hz DC blocker before the loop. A plucked voice ends once its output,
after the output DC blocker, stays below -100 dB (before the output gain) for
a period, so DC the loop holds from rounding, which dies four times slower
than the fundamental, does not keep it alive. The voice keeps sounding while either
envelope is up, and a note-off releases both, with Release damping as for a
pluck. A hammer-on or pull-off fires the impulse once at a finger's level
(0.2 and 0.35 of a strike) and leaves the envelopes and clock running.

## Memory and precision

Each voice holds one block of 53,248 floats (two delay lines of 16,384, the
two combs' 8,192 each, the excitation's 4,096) from `allocateZeroed`, made when the slot
switches to String; the lowest playable pitch is 15 Hz, or the rate over 16,376
samples (about 23 Hz at 192 kHz with 2x oversampling). The loop runs in double
precision and is built with `/fp:precise` or `-ffp-contract=off -fno-fast-math`,
outside the fast-math unity file.

## Tests

`AtlasStringTests` (`tests/string_tests.cpp`): `--tuning` (every excitation in
tune at 44.1 to 192 kHz, stiff or not), `--decay` (Decay, Damping and Release
damping), `--excitations` (levels, velocity, silence, kills, extremes),
`--strings` (the second string, determinism), `--body` (trimming, unit energy,
mix, colour), `--oscillator`, `--envelope` and `--parameters` through the plugin,
`--editor`, `--restrike` (repeated notes under the pedal and in the release,
for every excitation, and the damping's level and dulling of the old ringing), and `--custom` (every shape, held levels at every decay, sustain,
clock noise, bodies, release, determinism).
