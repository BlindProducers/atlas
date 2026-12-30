# Atlas

Atlas is an open-source, fully accessible AU/VST3 synthesizer for macOS and Windows. Built on the foundation of Matt Tytel's [Vital](https://github.com/mtytel/vital), Atlas preserves the original sound engine while significantly expanding it with more oscillator engines, filter types, effects, modular routing, and modulation sources.

Accessibility is a core priority: every parameter can be navigated and adjusted via the keyboard, with full screen reader support through VoiceOver on macOS and NVDA, JAWS, or Narrator on Windows.

---

## Atlas FX

Atlas FX processes mono or stereo track audio. It starts with an empty **Main chain**.
Press **P** and choose **Add effect**. Each chain has 20 top-level slots.

Press **B** and turn on **Enable parallel chain** to send the same input to a second
chain. Atlas FX aligns the two outputs before mixing them. **Parallel blend** runs
from 0% (main only) to 100% (parallel only) and starts at 50%. Leaving one chain
empty gives you a dry signal to blend with the effects.

### Splitters in Atlas and Atlas FX

In the synth, you can use splitters in the main effects chain and on each of
the three buses. In Atlas FX, you can use them in both chains.

Open **Add effect** → **Utilities** for **Utility**, **2 Band Splitter**,
**3 Band Splitter** and **Mid/Side Splitter**. A splitter takes one of the
chain’s 20 slots and has five extra effect slots shared across its branches.
You can use several splitters in a chain. A splitter can’t contain another splitter.

Choose **Add low band effect**, **Add mid band effect** or **Add high band effect**
on a band splitter. Effects in each band run in order. **[** and **]** reorder
them within the band. To change bands, press **Shift M** on the effect heading
and choose **Move to**. Moving, bypassing or deleting the splitter affects all
its branches. **Save bus FX preset** in the synth and **Save chain preset**
in Atlas FX keep the splitter and its effects together. You can load the
same preset in either plug-in.

**Crossover** starts at 500 Hz for two bands. For three bands, **Low crossover**
and **High crossover** start at 300 and 1200 Hz. You can automate or modulate
these frequencies. If the two values cross, the lower one sets the bottom of
the mid band. The 24 dB per octave filters change phase near the crossovers,
which can affect the sound when you blend with a dry chain.

By default, each effect can generate sound outside its band. Turn on **Limit
mid band output** to filter the mid band again after its last effect. For example,
if Frequency Shifter moves a 600 Hz tone down to 100 Hz, the output filter
reduces that tone by about 38 dB at the default crossovers. Low and high bands
have their own output switches.

**Mid/Side Splitter** separates the centre from the stereo difference. Choose
**Add mid effect** or **Add side effect**. Each branch feeds both channels of
its effects and returns their average. Both plug-ins align the branches
before recombining them.

### Modulation and triggers

Press **Shift M** on a parameter and choose **Add modulation source**. For example,
choose **Audio follower** on a reverb's mix and give it a negative amount to reduce
the reverb on loud notes. Press **M** for the 64 modulation slots.

Press **F** for **Audio follower**. **Pre FX** follows the track input. **Post FX**
listens after the chain blend and before **Global output**, so muting the output
keeps the follower active. Post FX modulation takes effect in the next processing
block, up to 128 samples later. The follower uses the louder channel. **Attack**,
**Release** and **Sensitivity** control how it responds.

Press **E** for the ten envelopes. Each has its own **Trigger source**, set to
**Audio input** by default. Choose **Delay**, **Attack**, **Hold**, **Decay**,
**Sustain** and **Release** to shape the modulation. **Tempo Sync** sets the
times in beat divisions. Envelope 1 also has **Analog** and **Analog Age**.
To open a filter on each MIDI note, set an envelope to **MIDI notes**, then
press **Shift M** on the filter cutoff and choose that envelope under
**Add modulation source** → **Envelopes**.

Press **L** for the 12 LFOs or **R** for the four random modulators. They start in
**Sync**. Set **Sync Type** to **Trigger** (in an LFO's Simple view, use
**Trigger Mode**) to choose from the same three sources as the envelopes.

- **Audio input** restarts the modulator when either input channel reaches
  **Input trigger threshold** in **Audio follower**. The threshold starts at
  −24 dB. Once both channels stay 6 dB below it for 30 ms, the envelope enters
  release and the detector can trigger again. It always listens before the effects.
- **MIDI notes** restarts the modulator on each note-on, including overlapping
  notes. The envelope releases when the last note ends. Route MIDI to Atlas FX
  in the host. The Audio Unit is a MIDI-controlled effect.
- **Audio or MIDI** accepts both triggers. The envelope releases when the audio
  falls quiet and no notes are held.

### Sidechain

Send another track to the **Sidechain** input of Atlas FX in your host.
In REAPER, send the source track’s channels 1 and 2 to channels 3 and 4 of
the track with Atlas FX. Map those channels to the plug-in’s sidechain inputs.
The sidechain controls modulation and stays out of the mix.

- Press **F** and turn on **Follow sidechain** to follow the other track’s
  level. Turn it off to return to your **Pre FX** or **Post FX** setting.
- For each envelope, LFO or random modulator, set **Trigger source** to
  **Audio input** or **Audio or MIDI** and turn on **Trigger from sidechain**.
  The MIDI trigger still works with **Audio or MIDI**.

The two inputs share **Input trigger threshold** and re-arm independently.
With no sidechain connected, controls set to the sidechain receive silence.

**Sidechain lookahead** in **Audio follower** gives the sidechain up to 10 ms
to act before the track audio reaches the effects. For example, set it to
5 ms to start ducking a bass just before a kick hits. The setting applies to
the follower and all sidechain triggers. It starts at 0 ms.

Atlas FX delays the track, including its audio triggers and bypass signal,
and reports the extra latency to your host. MIDI and the sidechain stay at
their original timing.

### MIDI and output level

Press **G** for **Global**. You can automate **Pitch Wheel** and **Mod Wheel**
in your host without routing MIDI to the track. Pitch Wheel runs from −100% to
100% with 0% at the centre. Mod Wheel runs from 0% to 100%. Each wheel follows
the latest slider change, automation or MIDI message. Live MIDI leaves the
saved slider positions unchanged.

Set a filter's **Key Track** to 100% to move its cutoff one semitone per MIDI
note, relative to middle C (note 60). It follows the most recent held note and
keeps the last pitch through release. Pitch Wheel also moves the cutoff.
**Pitch Bend Range** starts at 2 semitones in each direction
and goes up to 48. LFOs and random modulators in Keytrack mode follow the same pitch.

To assign either wheel directly, press **Shift M** on a destination and choose
**Add modulation source** → **MIDI and expression** → **Pitch bend** or
**Mod wheel** (CC1). Both wheels work across MIDI channels, even without a note.

**Global output** sets the level after the two chains mix. To shape the whole
track with MIDI notes, set an envelope's **Trigger source** to **MIDI notes**.
Press **G**, set **Global output**, then press **Shift M** and add that envelope.
Enter the level you want at the peak of the envelope.

- To gate the track, start at 0% and enter 100%. Each note opens the gate.
- To duck the track, start at 100% and enter 25%. **Attack** sets how fast the
  level drops and **Release** sets how fast it returns after the last note ends.

### Keyboard controls

Press **Backslash** for the 16 macros or **G** for Global. To control a crossover
or an effect inside a splitter, press **Shift M** on the parameter and choose
**Add modulation source** → **Macros**. **Tab** and **Shift Tab**
wrap through the controls. On sliders, use the arrows to adjust, Shift with an
arrow for a finer step, and Page Up or Page Down for a larger step. Home goes
to the minimum and End to the maximum. Return types a value. Backspace or Delete
resets it.

Press **P** for the main chain, **B** for the parallel chain or **M** for the
modulation matrix. Press **1** through **8** to jump to a slot. A splitter
counts as one slot. If an effect slot is empty, focus stays where it is.
In the modulation matrix, **Amount** takes percentages. Typing **1** sets 1%.

With an effect focused, **[** and **]** move it earlier or later in its chain.
**Shift M** on its heading opens the slot menu. On an effect parameter, choose
**Automate** from the same shortcut to assign a host automation slot.

### Shape editors

- In the **Custom** LFO editor, Left and Right move along the grid. Comma and
  period select the previous and next point. A adds a point, E or Delete removes
  it, and J and L move it in time. Up and Down change its value. I and K cycle
  through curve types. Page Up and Page Down bend the curve. Hold Shift for
  finer value or bend adjustments. Minus and equals change the grid.
- In the **modulation remap** editor, Left and Right select a point. Shift with
  Left or Right moves its input. Up and Down change its output. A adds a point,
  Delete removes it and I and K change the curve.
- In the **Trance gate** editor, Left and Right select a step, Up and Down change
  its shape and M toggles mute.

Your project saves the whole setup. Individual effects, chains and LFOs use the
same preset folders as the synth.

## The synth editor

The editor shows the whole synth as labelled groups of controls. Tab and the arrow
keys move between them, Enter types a value, and Backspace resets a control. Levels
and modulation amounts read as percentages. Choices that change which controls are
shown, such as an oscillator's Type or a filter's Model, are menus: the arrow keys
step through the choices, and Enter or Space opens the list. Focus stays on the menu
when the controls around it change.
Shift M opens a control's context menu to add modulation, MIDI learn or reset it.
Comma and period jump between sections. The Toolbar, the first group in the window, holds
the Settings button, Undo and Redo, each named after the change it would undo or redo, and
Show preset browser, which hides the preset search, filters and results when you don't need
them. Settings holds the version and links to this repository, tuning, the MIDI learn
mappings, the accessibility settings, the community library and the keyboard help, each a
group a screen reader enters. The Preset menu saves,
initialises, imports and exports patches and banks, and the preset browser searches
and filters the library by bank, category, tag and favourites. The Community presets and
Community banks rows of its Collection list show the patches and banks shared on
[atlas.blindproducers.org](https://atlas.blindproducers.org), filtered the same way; Return
downloads a patch into the Community library and loads it, or downloads a bank and unpacks
it into the Atlas folder, and P plays the recording its uploader attached, when there is one.
The Preset menu's Share patch and Share bank items upload the current patch or a folder of
the user library to the same site; the first share asks you to log in with the API token
from your account there. Settings logs in or out, or turns the community library off.

Atlas's own announcements, such as the cursor position in the LFO, Trance gate and
wavetable editors, are spoken by the screen reader. On Windows they go straight to
NVDA's speech and braille. With another screen reader they are sent as UI Automation
notifications. Atlas never speaks with the Windows SAPI voice. On macOS they go to
VoiceOver. The Accessibility group of Settings chooses which kinds of announcement you hear.

---

## Oscillators

Atlas includes eight oscillator slots, each capable of running one of ten synthesis engines:

- **Wavetable**: Vital’s wavetable engine featuring unison, distortion modes, frequency morphing, and secondary morph targets. Includes an integrated wavetable editor, audio import (splice, vocode, or pitch-tracked), and wavetable/.wav export.
- **Analog**: Classic virtual analog waveforms with shape controls, a dedicated sub-oscillator, and vintage drift/aging parameters.
- **Sample**: Standard audio playback with custom start, loop, and direction settings—useful for one-shots, transient attacks, and ambient textures.
- **Granular**: A granular engine with control over grain size, spray, density, and playback randomization.
- **Spectral**: Resynthesizes audio using spectral data, offering time-stretch, spectral blur, pitch-shift, freeze, and transient shaping.
- **Noise**: Multiple noise profiles with dedicated low- and high-pass filtering.
- **Multi-sample**: Plays SFZ, Decent Sampler, and SF2 soundfont files. Includes quick-actions to open SFZ/Decent Sampler definitions directly in your default text editor, hot-reloading on save, support for custom Decent Sampler UI parameters, and SF2 preset browsing.
- **[Braids](https://github.com/TOILmodular/Braids)**: An adaptation of the Mutable Instruments macro oscillator containing over 40 distinct synthesis models, ranging from vintage analog models to physical modeling and speech synthesis.
- **[OpenWurli](https://github.com/hal0zer0/openwurli)**: A physical model of the Wurlitzer 200A electric piano (pairs with the OpenWurli amp and tremolo in the effects section).
- **[Open B3](https://github.com/michele-perrone/OpenB3)**: Tonewheel organ emulation with functional drawbars, percussion, and an authentic rotary speaker simulation.

All oscillators share pitch, pan, and level controls, and can cross-modulate each other via frequency modulation (FM) and ring modulation (RM).

---

## Filters

Atlas features two voice filters configured in series or parallel, with independent output routing per filter.

In addition to Vital's models (Analog, Dirty, Ladder, Digital, Diode, Formant, Comb, and Phaser), Atlas adds:

- **Wavetable**: Uses any loaded wavetable frame as a custom filter frequency response curve.
- **Distortion**: Runs Atlas’s distortion algorithms per-voice before summing, preventing intermodulation distortion.
- **Band Reject**: A lowpass below the cutoff and a highpass above it in parallel, modelled on Serum 2's Bandreject filter; Blend sets the width of the notch.
- **Reverb & Scream**
- **Ring Modulation & Sample & Hold**

---

## Effects & Routing

### Effect Rack & Buses

Atlas contains over 35 effects covering everything from EQ and compression to advanced probabilistic delays and convolution reverb. Effects are loaded across four independent chains: a **Main chain** and **three auxiliary buses (Bus 1 through 3)**. Each chain can hold up to 20 re-orderable effect slots.

Press P for the main chain or Ctrl+1 through Ctrl+3 for a bus. Then press 1 through 8 to jump to an effect in chain order. Bypassed effects keep their place.

- **Routing matrix**: Oscillators and filters can route to the Main chain, Bus 1–3, or bypass the effects and go straight to the master output.
- **Bus nesting**: Auxiliary buses can route into other buses, into the Main chain, or straight to the master output.
- **Latency compensation (PDC)**: Lookahead effects and heavy spectral processing stay phase-aligned with parallel dry signals.
- **Preset management**: Individual slots or full chains can be copied, pasted, saved, or loaded with or without their modulation assignments.

### Effect Processors

- **Analogue**: Chorus, Flanger, Echo, Rotary, Spring Reverb, Wah, and Tape.
- **Dynamics**: Compressor (single and multi-band), Limiter, and Suppressor (dynamic resonance suppression).
- **Space**: Algorithmic Reverb, Convolution Reverb (with predelay, shape fades, and tone controls), Delay, Floaty Delay, and Glitch Delay (based on [Astralay](https://github.com/ironcross32/astralay)).
- **Modulation**: Chorus, Flanger, Phaser, Tremolo/Panner, Dimension Expander, Phase Shifter, Frequency Shifter, and Trance Gate.
- **Distortion & Character**: Distortion, Waveshaper, Erosion, and Resonator.
- **Filter & EQ**: Parametric EQ, Mid/Side EQ, FX Filter, and Defuse.
- **Spectral**: Spectral Gate, Spectral Compressor, Spectral Balance, and Spectral Lock (scale snapping via filterbank or retuning).
- **Utilities** includes **Utility** for gain, stereo width and high and low cuts, plus [2 Band, 3 Band and Mid/Side splitters](#splitters-in-atlas-and-atlas-fx).

---

## Modulation

- **12 LFOs**: Fully custom curve editor accessible via keyboard. Operates in Free (Hz), Tempo Sync (straight, dotted, triplet), or Key Track modes. Includes six trigger modes (Trigger, Sync, Envelope, Sustain Envelope, Loop Point, and Loop Hold) plus controls for stereo phase, smoothing, fade, delay, swing, and deform.
- **10 Envelopes**: DAHDSR envelopes with adjustable curve tension and tempo sync. Envelope 1 includes an optional analog mode with RC circuit curves and simulated component drift.
- **4 Random Generators**: Perlin Noise, Sample & Hold, Sine Interpolate, and Lorenz Attractor—available in mono or stereo, free or tempo-synced.
- **16 Macros & MIDI Sources**: Map velocity, channel aftertouch, mod wheel, pitch bend, key tracking, and 16 user macros.
- **Audio-Rate Modulation**: Oscillators can be chosen as modulation sources to drive parameters like pitch, phase, shape, and filter cutoffs at audio rate (per-sample) directly through the matrix.
- **Modulation Matrix**: Modulate nearly any parameter with bipolar/unipolar modes, remap curves, and stereo offsets. When assigning modulation, enter the target value in the destination’s units. Press M, then 1 through 8 to jump to a slot. Its Amount field takes percentages with or without the percent sign, so 1 means 1% and 0.5 means 0.5%.
- **Dual Arpeggiators**: Two independent arpeggiators with customizable pattern styles, step counts, octave ranges, gate, repeats, and swing, assignable to specific oscillators. An LFO, envelope, mod wheel, or other source can modulate the rate and time mode.

---

## Building from Source

### Prerequisites

- CMake 3.22+
- A C++17-capable compiler:
  - **macOS**: Xcode Command Line Tools
  - **Windows**: Visual Studio 2022 (with the *Desktop development with C++* workload installed to provide the Windows SDK and MIDL compiler for the NVDA speech bridge)

### Clone & Compile

Atlas pins dependencies (including JUCE 8) as Git submodules inside `third_party/`:

```sh
# Clone with required submodules
git clone --recurse-submodules https://github.com/BlindProducers/atlas.git
cd atlas

# Configure and build both plug-ins on macOS
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel 4 --target Atlas_VST3 Atlas_AU AtlasFX_VST3 AtlasFX_AU
```

On Windows, omit `Atlas_AU` and `AtlasFX_AU`. To build only Atlas FX, keep just the targets that start with `AtlasFX_`.

You'll find Atlas in `build/Atlas_artefacts/Release` and Atlas FX in `build/AtlasFX_artefacts/Release`. Copy the whole bundle from each format's folder.

- On macOS, copy `Atlas.vst3` and `Atlas FX.vst3` to `/Library/Audio/Plug-Ins/VST3` and `Atlas.component` and `Atlas FX.component` to `/Library/Audio/Plug-Ins/Components`. Run `installer/macos/build_pkg.sh` to build the installer.
- On Windows, copy `Atlas.vst3` and `Atlas FX.vst3` to `C:\Program Files\Common Files\VST3`. To build the installer, follow the staging and Inno Setup commands in `installer/windows/Atlas.iss`.

Atlas stores presets, wavetables, samples, and effect chains in
`Documents/Blind Producers Plugins/Atlas`. Copying the plug-ins by hand leaves out the Factory presets: copy `Factory/Banks/Factory` to `Factory/Banks/Factory` in that folder, or use an installer, which also creates the library folders.

### Pre-built Releases

Pushes to `main` publish releases and pushes to `dev` publish pre-releases. The [GitHub Releases page](https://github.com/BlindProducers/atlas/releases) has installers for macOS (`.pkg`) and Windows (`.exe`). Both include Atlas, Atlas FX and the Factory presets. On macOS, choose **Customize** to select individual plug-ins and the Factory library.

Each ZIP contains one plug-in in one format. Atlas FX ZIPs have `-FX-` in the filename.

*(Note: Some oscillators, filters and effects reach well above 0 dBFS. A limiter after Atlas in your DAW is recommended.)*

### Running Tests

Unit and timing tests are disabled by default. To enable and run them:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TIMING_TESTS=ON
cmake --build build --config Release --parallel 4
ctest --test-dir build -C Release --output-on-failure --parallel 1
```

To run reference tests that compare Atlas models to their original upstream codebases, pull the optional submodules first:

```sh
git submodule update --init --checkout third_party/aquanode-plugins third_party/WDL third_party/nih-plug \
  third_party/openwurli third_party/melange third_party/OpenB3
```

*(Note: `nih-plug`, `openwurli` and `melange` require `rustc` and Python 3 installed.)*

---

## License

Atlas is released under the GNU General Public License v3.0 (GPL-3.0), matching the license of Vital. See `LICENSE` for details.

Third-party libraries, audio algorithms, and adaptations used in Atlas are credited in `NOTICE` with their respective licenses. *Vital* is a trademark of Matt Tytel; this project is an independent fork and is not affiliated with or endorsed by the original author.
