// SPDX-License-Identifier: GPL-3.0-or-later
#include "preset_preview.h"
#include "load_save.h"
#include "synth_plugin.h"
#include "tape_noise_library.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <utility>
#include <vector>

namespace atlas::preview {
namespace {
  constexpr double kSampleRate = 44100.0;
  constexpr int kBlockSamples = 512;
  constexpr juce::uint8 kVelocity = 100;
  constexpr double kHoldSeconds = 2.0;
  // After the note, or the MIDI file, the recording runs on until the sound
  // has been quiet this long, for kTailSeconds at most, and fades out over
  // kFadeSeconds when the sound has not ended by then.
  constexpr double kQuietSeconds = 0.25;
  constexpr double kTailSeconds = 5.0;
  constexpr double kFadeSeconds = 0.5;
  constexpr float kQuietLevel = 0.0005f;   // -66 dBFS
  // The engine runs this long before the first note, unrecorded, so that its
  // smoothed controls have reached the patch's values.
  constexpr double kSettleSeconds = 0.25;
  constexpr double kMaxMidiSeconds = 60.0;
  constexpr float kMaxPeak = 0.891f;       // -1 dBFS
  // The range of the patch's tempo control.
  constexpr double kMinBpm = 20.0;
  constexpr double kMaxBpm = 300.0;
  // The tempo a MIDI file without one is read at.
  constexpr double kMidiFileBpm = 120.0;

  int samplesFor(double seconds) {
    return static_cast<int>(std::ceil(seconds * kSampleRate));
  }

  // A stopped transport at a fixed tempo, as in a host before Play: synced
  // LFOs and arpeggiators follow the tempo and start with the first note.
  class TempoPlayHead : public juce::AudioPlayHead {
    public:
      explicit TempoPlayHead(double bpm) : bpm_(bpm) { }

      juce::Optional<PositionInfo> getPosition() const override {
        PositionInfo position;
        position.setBpm(bpm_);
        position.setIsPlaying(false);
        return position;
      }

    private:
      double bpm_;
  };
}

juce::File atlasMidiFolder() {
  return vital::bundleResourcesDirectory().getChildFile("Preview MIDI");
}

juce::Array<juce::File> atlasMidiFiles(const juce::File& folder) {
  juce::Array<juce::File> files = folder.findChildFiles(juce::File::findFiles, false, "*.mid");
  std::sort(files.begin(), files.end(), [](const juce::File& a, const juce::File& b) {
    return a.getFileName().compareNatural(b.getFileName()) < 0;
  });
  return files;
}

std::unique_ptr<Renderer> Renderer::create(const juce::File& preset, const juce::File& midi_file, int octave,
                                           juce::String& error) {
  auto synth = std::make_unique<SynthPlugin>();
  synth->setNonRealtime(true);
  synth->setPlayConfigDetails(0, 2, kSampleRate, kBlockSamples);
  synth->prepareToPlay(kSampleRate, kBlockSamples);
  std::string load_error;
  if (!synth->loadFromFile(preset, load_error)) {
    error = load_error.empty() ? juce::String("Unable to load the patch") : juce::String(load_error).trimCharactersAtEnd(".");
    return nullptr;
  }
  double patch_bpm = 0.0;
  const auto& controls = synth->getControls();
  const auto tempo = controls.find("beats_per_minute");   // in beats per second
  if (tempo != controls.end())
    patch_bpm = 60.0 * tempo->second->value();
  patch_bpm = juce::jlimit(kMinBpm, kMaxBpm, patch_bpm > 0.0 ? patch_bpm : kMidiFileBpm);

  std::unique_ptr<Renderer> renderer(new Renderer());
  double bpm = patch_bpm;
  if (midi_file != juce::File()) {
    error = renderer->readMidiFile(midi_file, 12 * (octave - kWrittenOctave), patch_bpm, bpm);
    if (error.isNotEmpty())
      return nullptr;
  }
  else {
    const int note = juce::jlimit(0, 127, 12 * (octave + 1));
    renderer->events_.addEvent(juce::MidiMessage::noteOn(1, note, kVelocity));
    renderer->events_.addEvent(juce::MidiMessage::noteOff(1, note).withTimeStamp(kHoldSeconds));
    renderer->seconds_ = kHoldSeconds;
  }
  renderer->play_head_ = std::make_unique<TempoPlayHead>(juce::jlimit(kMinBpm, kMaxBpm, bpm));
  synth->setPlayHead(renderer->play_head_.get());
  renderer->synth_ = std::move(synth);
  return renderer;
}

Renderer::~Renderer() = default;

namespace {
  // A variable-length quantity at `pos`, at most four bytes.
  bool readVariableLength(const uint8_t* data, size_t end, size_t& pos, uint32_t& value) {
    value = 0;
    for (int i = 0; i < 4; ++i) {
      if (pos >= end)
        return false;
      const uint8_t byte = data[pos++];
      value = (value << 7) | (byte & 0x7f);
      if ((byte & 0x80) == 0)
        return true;
    }
    return false;
  }

  uint32_t bigEndian(const uint8_t* bytes, int count) {
    uint32_t value = 0;
    for (int i = 0; i < count; ++i)
      value = (value << 8) | bytes[i];
    return value;
  }

  // Walks one track's events, calling on_channel(tick, status, data1, data2,
  // count) and on_tempo(tick, microseconds per quarter); either returns false
  // to stop. Stops at the track's end or at bytes that are not MIDI.
  template <typename Channel, typename Tempo>
  void walkTrack(const uint8_t* data, size_t pos, size_t end, Channel&& on_channel, Tempo&& on_tempo) {
    uint64_t tick = 0;
    uint8_t running = 0;
    while (pos < end) {
      uint32_t delta = 0;
      if (!readVariableLength(data, end, pos, delta) || pos >= end)
        return;
      tick += delta;
      uint8_t status = data[pos];
      if (status & 0x80)
        ++pos;
      else if (running != 0)
        status = running;
      else
        return;

      uint32_t length = 0;
      if (status == 0xff) {
        if (pos >= end)
          return;
        const uint8_t type = data[pos++];
        if (!readVariableLength(data, end, pos, length) || length > end - pos || type == 0x2f)
          return;
        if (type == 0x51 && length >= 3 && !on_tempo(tick, bigEndian(data + pos, 3)))
          return;
        pos += length;
      }
      else if (status == 0xf0 || status == 0xf7) {
        if (!readVariableLength(data, end, pos, length) || length > end - pos)
          return;
        pos += length;
      }
      else if (status > 0xf0) {
        return;
      }
      else {
        running = status;
        // Program change and channel pressure carry one data byte.
        const int count = (status & 0xe0) == 0xc0 ? 1 : 2;
        if (end - pos < static_cast<size_t>(count))
          return;
        if (!on_channel(tick, status, data[pos] & 0x7f, count > 1 ? data[pos + 1] & 0x7f : 0, count))
          return;
        pos += static_cast<size_t>(count);
      }
    }
  }
}

bool readMidiFileContents(const void* bytes, size_t size, double max_seconds, double scale_without_tempo,
                          MidiFileContents& contents) {
  // More than any minute of music holds; past it a file is cut.
  static constexpr size_t kMaxMessages = 1000000;
  contents = {};
  const auto* data = static_cast<const uint8_t*>(bytes);
  // An RMID file wraps the MIDI file in a RIFF chunk.
  if (size >= 24 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "RMID", 4) == 0) {
    data += 20;
    size -= 20;
  }
  if (size < 14 || std::memcmp(data, "MThd", 4) != 0 || bigEndian(data + 4, 4) < 6)
    return false;
  const uint32_t division = bigEndian(data + 12, 2);
  std::vector<std::pair<size_t, size_t>> tracks;
  for (size_t pos = 8 + static_cast<size_t>(bigEndian(data + 4, 4)); pos <= size && size - pos >= 8;) {
    const size_t length = bigEndian(data + pos + 4, 4);
    const size_t body = pos + 8;
    if (std::memcmp(data + pos, "MTrk", 4) == 0)
      tracks.emplace_back(body, body + std::min(length, size - body));
    if (length > size - body)
      break;
    pos = body + length;
  }

  // The tempo map and the first note, in ticks.
  struct Tempo {
    uint64_t tick;
    uint32_t microseconds;
  };
  std::vector<Tempo> tempos;
  uint64_t first_note = std::numeric_limits<uint64_t>::max();
  for (const auto& [begin, end] : tracks) {
    walkTrack(data, begin, end,
              [&](uint64_t tick, uint8_t status, uint8_t, uint8_t velocity, int) {
                if ((status & 0xf0) == 0x90 && velocity > 0)
                  first_note = std::min(first_note, tick);
                return true;
              },
              [&](uint64_t tick, uint32_t microseconds) {
                tempos.push_back({ tick, microseconds });
                return true;
              });
  }
  std::stable_sort(tempos.begin(), tempos.end(), [](const Tempo& a, const Tempo& b) { return a.tick < b.tick; });

  // Each stretch of the tempo map: where it starts, in ticks and seconds,
  // and how long a tick lasts in it. Frame-timed files have one.
  struct Stretch {
    uint64_t tick;
    double seconds;
    double tick_seconds;
  };
  std::vector<Stretch> stretches;
  double scale = 1.0;
  if (division & 0x8000) {
    const int frames_per_second = 256 - static_cast<int>(division >> 8);
    const int ticks_per_frame = static_cast<int>(division & 0xff);
    if (frames_per_second <= 0 || ticks_per_frame == 0)
      return false;
    stretches.push_back({ 0, 0.0, 1.0 / (frames_per_second * ticks_per_frame) });
  }
  else {
    if (division == 0)
      return false;
    stretches.push_back({ 0, 0.0, 0.5 / division });
    for (const Tempo& tempo : tempos) {
      const Stretch& last = stretches.back();
      stretches.push_back({ tempo.tick, last.seconds + static_cast<double>(tempo.tick - last.tick) * last.tick_seconds,
                            tempo.microseconds / 1.0e6 / division });
    }
    if (tempos.empty())
      scale = scale_without_tempo;
    else
      contents.seconds_per_quarter = tempos.front().microseconds / 1.0e6;
  }
  // The last stretch starting at or before `tick`, found by bisection, so
  // that many tracks cost no more than one.
  auto secondsAt = [&](uint64_t tick) {
    const auto after = std::upper_bound(stretches.begin(), stretches.end(), tick,
                                        [](uint64_t at, const Stretch& stretch) { return at < stretch.tick; });
    const Stretch& stretch = *std::prev(after);
    return (stretch.seconds + static_cast<double>(tick - stretch.tick) * stretch.tick_seconds) * scale;
  };

  const double end_seconds =
      first_note == std::numeric_limits<uint64_t>::max() ? max_seconds : secondsAt(first_note) + max_seconds;
  for (const auto& [begin, end] : tracks) {
    walkTrack(data, begin, end,
              [&](uint64_t tick, uint8_t status, uint8_t data1, uint8_t data2, int count) {
                const double seconds = secondsAt(tick);
                if (seconds >= end_seconds) {
                  contents.cut = true;
                  return false;
                }
                if (contents.messages.size() >= kMaxMessages)
                  return false;
                contents.messages.push_back(count > 1 ? juce::MidiMessage(status, data1, data2, seconds)
                                                      : juce::MidiMessage(status, data1, seconds));
                return true;
              },
              [](uint64_t, uint32_t) { return true; });
  }
  std::stable_sort(contents.messages.begin(), contents.messages.end(),
                   [](const juce::MidiMessage& a, const juce::MidiMessage& b) {
                     if (a.getTimeStamp() != b.getTimeStamp())
                       return a.getTimeStamp() < b.getTimeStamp();
                     return !a.isNoteOn() && b.isNoteOn();
                   });
  return true;
}

bool playedEvents(const MidiFileContents& contents, int transpose, juce::MidiMessageSequence& events,
                  double& seconds) {
  std::vector<juce::MidiMessage> messages;
  for (juce::MidiMessage message : contents.messages) {
    if (message.isNoteOnOrOff() || message.isAftertouch()) {
      const int note = message.getNoteNumber() + transpose;
      if (!juce::isPositiveAndBelow(note, 128))
        continue;
      message.setNoteNumber(note);
    }
    else if (!message.isController() && !message.isPitchWheel() && !message.isChannelPressure()) {
      continue;
    }
    messages.push_back(message);
  }
  const auto first_note = std::find_if(messages.begin(), messages.end(),
                                       [](const juce::MidiMessage& message) { return message.isNoteOn(); });
  if (first_note == messages.end())
    return false;

  // Before the first note, only the last value of each controller and each
  // channel's last pitch wheel and pressure count: at most 16 x 130 events,
  // all played as the first note starts.
  static constexpr int kLeadInSlots = 130;
  std::vector<bool> taken(16 * kLeadInSlots, false);
  std::vector<juce::MidiMessage> lead_in;
  for (auto message = first_note; message != messages.begin();) {
    --message;
    int slot = kLeadInSlots;
    if (message->isController())
      slot = message->getControllerNumber();
    else if (message->isPitchWheel())
      slot = 128;
    else if (message->isChannelPressure())
      slot = 129;
    // Note offs and key pressure do nothing before a note.
    const int channel = message->getChannel();
    if (slot == kLeadInSlots || !juce::isPositiveAndNotGreaterThan(channel, 16))
      continue;
    const size_t index = static_cast<size_t>((channel - 1) * kLeadInSlots + slot);
    if (!taken[index]) {
      taken[index] = true;
      lead_in.push_back(*message);
    }
  }

  const double start = first_note->getTimeStamp();
  std::set<std::pair<int, int>> sounding;   // channel and note
  std::set<int> sustained;                  // channels with the sustain pedal down
  // render() places each event in its block's buffer by a search of the
  // ones before it, so a block keeps at most this many controller, pitch
  // wheel and pressure events, and this many notes: every key of all 16
  // channels pressed and released twice in 11.6 ms, which no file does.
  static constexpr int kMaxOtherEventsPerBlock = 1024;
  static constexpr int kMaxNotesPerBlock = 8192;
  juce::int64 block = -1;
  int block_others = 0;
  int block_notes = 0;
  seconds = 0.0;
  // Adds `message`; false once the preview's length is reached.
  auto add = [&](juce::MidiMessage message, bool capped) {
    const double at = std::max(0.0, message.getTimeStamp() - start);
    if (at >= kMaxMidiSeconds) {
      seconds = kMaxMidiSeconds;
      return false;
    }
    if (capped) {
      const juce::int64 message_block = std::llround(at * kSampleRate) / kBlockSamples;
      if (message_block != block) {
        block = message_block;
        block_others = 0;
        block_notes = 0;
      }
      if (message.isNoteOnOrOff() ? ++block_notes > kMaxNotesPerBlock : ++block_others > kMaxOtherEventsPerBlock)
        return true;
    }
    const int channel = message.getChannel();
    if (message.isNoteOn())
      sounding.insert({ channel, message.getNoteNumber() });
    else if (message.isNoteOff())
      sounding.erase({ channel, message.getNoteNumber() });
    else if (message.isSustainPedalOn())
      sustained.insert(channel);
    else if (message.isSustainPedalOff())
      sustained.erase(channel);
    message.setTimeStamp(at);
    events.addEvent(message);
    seconds = std::max(seconds, at);
    return true;
  };
  for (auto message = lead_in.rbegin(); message != lead_in.rend(); ++message)
    add(*message, false);
  for (auto message = first_note; message != messages.end() && add(*message, true); ++message) {
  }
  if (contents.cut)
    seconds = kMaxMidiSeconds;
  for (const auto& [channel, note] : sounding)
    events.addEvent(juce::MidiMessage::noteOff(channel, note).withTimeStamp(seconds));
  for (int channel : sustained)
    events.addEvent(juce::MidiMessage::controllerEvent(channel, 64, 0).withTimeStamp(seconds));
  return true;
}

// The notes and controllers of `file`, from its first note on and for at most
// kMaxMidiSeconds, each note still on at the end ended there.
juce::String Renderer::readMidiFile(const juce::File& file, int transpose, double patch_bpm, double& bpm) {
  // The user's choice, read on the message thread: only a regular file, and
  // far more bytes than a preview's minute of notes needs.
  static constexpr juce::int64 kMaxMidiFileBytes = 8 << 20;
  const juce::String name = file.getFileName();
  std::string bytes;
  if (!LoadSave::readFileBytes(file, kMaxMidiFileBytes, bytes))
    return "Unable to read " + name;
  // A file without a tempo, as Atlas's own are, plays at the patch's: its
  // times, which a file reader gives at 120 BPM, stretch to it. One timed in
  // SMPTE frames has no tempo to follow.
  MidiFileContents contents;
  if (!readMidiFileContents(bytes.data(), bytes.size(), kMaxMidiSeconds, kMidiFileBpm / patch_bpm, contents))
    return name + " is not a MIDI file";
  bytes = {};
  bpm = contents.seconds_per_quarter > 0.0 ? 60.0 / contents.seconds_per_quarter : patch_bpm;

  return playedEvents(contents, transpose, events_, seconds_) ? juce::String() : name + " has no notes";
}

juce::String Renderer::render(const juce::File& output, const std::function<bool()>& stopped) {
  // With room for the delay the patch's effects report, dropped below.
  // And for the blocks running past the events and the tail.
  const int most_samples = samplesFor(seconds_ + kTailSeconds + 1.0);
  juce::AudioBuffer<float> recording(2, most_samples + std::max(0, synth_->getLatencySamples()));
  juce::AudioBuffer<float> block(2, kBlockSamples);
  juce::MidiBuffer midi;
  int recorded = 0;

  // One block, with the events from `cursor` on that fall in it when `from`
  // samples into them, or none. Returns the block's peak.
  int cursor = 0;
  auto play = [&](bool with_events, int from, bool record) {
    midi.clear();
    for (; with_events && cursor < events_.getNumEvents(); ++cursor) {
      const auto& message = events_.getEventPointer(cursor)->message;
      const int at = static_cast<int>(std::llround(message.getTimeStamp() * kSampleRate)) - from;
      if (at >= kBlockSamples)
        break;
      midi.addEvent(message, std::max(0, at));
    }
    block.clear();
    {
      const juce::ScopedLock lock(synth_->getCallbackLock());
      synth_->processBlock(block, midi);
    }
    if (record) {
      const int samples = std::min(kBlockSamples, recording.getNumSamples() - recorded);
      for (int channel = 0; channel < 2; ++channel)
        recording.copyFrom(channel, recorded, block, channel, 0, samples);
      recorded += samples;
    }
    return block.getMagnitude(0, kBlockSamples);
  };

  for (int at = 0; at < samplesFor(kSettleSeconds); at += kBlockSamples)
    play(false, 0, false);

  const int played = samplesFor(seconds_);
  for (int from = 0; from < played || cursor < events_.getNumEvents(); from += kBlockSamples) {
    if (stopped && stopped())
      return "Cancelled";
    play(true, from, true);
  }
  const int quiet_samples = samplesFor(kQuietSeconds);
  int quiet = 0;
  for (int tail = 0; tail < samplesFor(kTailSeconds) && quiet < quiet_samples; tail += kBlockSamples) {
    if (stopped && stopped())
      return "Cancelled";
    quiet = play(false, 0, true) < kQuietLevel ? quiet + kBlockSamples : 0;
  }
  const bool ended_quiet = quiet >= quiet_samples;

  // The patch's effects delay what it plays by its reported latency.
  const int start = juce::jlimit(0, recorded, synth_->getLatencySamples());
  const int length = recorded - start;
  const float peak = length > 0 ? recording.getMagnitude(start, length) : 0.0f;
  if (!std::isfinite(peak))
    return "The patch's output is not a number";
  if (peak < kQuietLevel)
    return "The patch made no sound";
  if (peak > kMaxPeak)
    recording.applyGain(start, length, kMaxPeak / peak);
  if (!ended_quiet) {
    const int fade = std::min(length, samplesFor(kFadeSeconds));
    recording.applyGainRamp(start + length - fade, fade, 1.0f, 0.0f);
  }

  output.deleteFile();
  std::unique_ptr<juce::OutputStream> stream = output.createOutputStream();
  if (stream == nullptr)
    return "Unable to write " + output.getFileName();
  juce::FlacAudioFormat flac;
  auto writer = flac.createWriterFor(stream, juce::AudioFormatWriterOptions {}
                                                 .withSampleRate(kSampleRate)
                                                 .withNumChannels(2)
                                                 .withBitsPerSample(16)
                                                 .withQualityOptionIndex(5));
  if (writer == nullptr)
    return "Unable to write " + output.getFileName();
  const bool written = writer->writeFromAudioSampleBuffer(recording, start, length);
  writer.reset();
  if (!written) {
    output.deleteFile();
    return "Unable to write " + output.getFileName();
  }
  return {};
}
}
