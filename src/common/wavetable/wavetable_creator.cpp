/* Copyright 2013-2019 Matt Tytel
 *
 * vital is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * vital is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with vital.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "wavetable_creator.h"
#include "line_generator.h"
#include "load_save.h"
#include "synth_constants.h"
#include "wave_frame.h"
#include "wave_line_source.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>
#include "wave_source.h"
#include "wavetable.h"

namespace {
  int getFirstNonZeroSample(const float* audio_buffer, int num_samples) {
    for (int i = 0; i < num_samples; ++i) {
      if (audio_buffer[i])
        return i;
    }
    return 0;
  }
}

int WavetableCreator::getGroupIndex(WavetableGroup* group) {
  for (int i = 0; i < groups_.size(); ++i) {
    if (groups_[i].get() == group)
      return i;
  }
  return -1;
}

void WavetableCreator::moveUp(int index) {
  if (index <= 0)
    return;
  
  groups_[index].swap(groups_[index - 1]);
}

void WavetableCreator::moveDown(int index) {
  if (index < 0 || index >= groups_.size() - 1)
    return;

  groups_[index].swap(groups_[index + 1]);
}

void WavetableCreator::removeGroup(int index) {
  if (index < 0 || index >= groups_.size())
    return;

  std::unique_ptr<WavetableGroup> group = std::move(groups_[index]);
  groups_.erase(groups_.begin() + index);
}

float WavetableCreator::render(int position) {
  return renderFrame(position, false);
}

float WavetableCreator::renderFrame(int position, bool in_order) {
  const bool started_edit = wavetable_->beginEdit();
  compute_frame_combine_.clear();
  compute_frame_combine_.index = position;
  compute_frame_.index = position;

  for (auto& group : groups_) {
    group->render(&compute_frame_, position);
    compute_frame_combine_.addFrom(&compute_frame_);
  }

  if (groups_.size() > 1)
    compute_frame_combine_.multiply(1.0f / groups_.size());

  if (remove_all_dc_)
    compute_frame_combine_.removedDc();

  float max_value = 0.0f;
  float min_value = 0.0f;
  for (int i = 0; i < vital::WaveFrame::kWaveformSize; ++i) {
    max_value = std::max(compute_frame_combine_.time_domain[i], max_value);
    min_value = std::min(compute_frame_combine_.time_domain[i], min_value);
  }

  // A shape held from one keyframe to the next gives the frame before it
  // again (most of Basic Shapes' 225 frames are one of seven). What the table
  // keeps of a frame follows from its wave and harmonics alone, so such a
  // frame is copied from its neighbour in the table instead of worked out.
  const size_t time_bytes = sizeof(held_time_);
  const size_t harmonic_bytes = sizeof(held_harmonics_);
  const bool held = in_order && held_position_ == position - 1 &&
                    memcmp(held_time_, compute_frame_combine_.time_domain, time_bytes) == 0 &&
                    memcmp(held_harmonics_, compute_frame_combine_.frequency_domain, harmonic_bytes) == 0;
  if (held) {
    wavetable_->copyWaveFrame(position - 1, position);
  }
  else {
    wavetable_->loadWaveFrame(&compute_frame_combine_);
    if (in_order) {
      memcpy(held_time_, compute_frame_combine_.time_domain, time_bytes);
      memcpy(held_harmonics_, compute_frame_combine_.frequency_domain, harmonic_bytes);
    }
  }
  held_position_ = in_order ? position : -1;

  const float span = max_value - min_value;
  if (started_edit)
    wavetable_->commitEdit();
  return span;
}

void WavetableCreator::render() {
  // Every frame is regenerated below, so avoid copying the complete published
  // table into staging before doing the same work again.
  const bool started_edit = wavetable_->beginEdit(false);
  int last_waveframe = 0;
  bool shepard = groups_.size() > 0;
  for (auto& group : groups_) {
    group->prerender();
    last_waveframe = std::max(last_waveframe, group->getLastKeyframePosition());
    shepard = shepard && group->isShepardTone();
  }
  
  wavetable_->setNumFrames(last_waveframe + 1);
  wavetable_->setShepardTable(shepard);
  float max_span = 0.0f;
  held_position_ = -1;
  for (int i = 0; i < last_waveframe + 1; ++i)
    max_span = std::max(renderFrame(i, true), max_span);
  held_position_ = -1;
  wavetable_->setFrequencyRatio(compute_frame_.frequency_ratio);
  wavetable_->setSampleRate(compute_frame_.sample_rate);

  postRender(max_span);
  if (started_edit)
    wavetable_->commitEdit();
}

void WavetableCreator::postRender(float max_span) {
  if (full_normalize_)
    wavetable_->postProcess(max_span);
  else
    wavetable_->postProcess(0.0f);
}

void WavetableCreator::renderToBuffer(float* buffer, int num_frames, int frame_size) {
  int total_samples = num_frames * frame_size;
  for (int i = 0; i < num_frames; ++i) {
    float position = (1.0f * i * vital::kNumOscillatorWaveFrames) / num_frames;
    compute_frame_combine_.clear();
    compute_frame_combine_.index = position;
    compute_frame_.index = position;

    for (auto& group : groups_) {
      group->render(&compute_frame_, position);
      compute_frame_combine_.addFrom(&compute_frame_);
    }

    float* output_buffer = buffer + (i * frame_size);

    if (frame_size != vital::WaveFrame::kWaveformSize)
      VITAL_ASSERT(false); // TODO: support different waveframe size.
    else {
      for (int s = 0; s < vital::WaveFrame::kWaveformSize; ++s)
        output_buffer[s] = compute_frame_combine_.time_domain[s];
    }
  }

  float max_value = 1.0f;
  for (int i = 0; i < total_samples; ++i)
    max_value = std::max(max_value, fabsf(buffer[i]));

  float scale = 1.0f / max_value;
  for (int i = 0; i < total_samples; ++i)
    buffer[i] *= scale;
}

void WavetableCreator::init() {
  clear();
  loadDefaultCreator();
  render();
}

void WavetableCreator::clear() {
  groups_.clear();
  remove_all_dc_ = true;
  full_normalize_ = true;
}

void WavetableCreator::loadDefaultCreator() {
  wavetable_->setName("Init");
  WavetableGroup* new_group = new WavetableGroup();
  new_group->loadDefaultGroup();
  addGroup(new_group);
}

void WavetableCreator::initPredefinedWaves() {
  clear();

  WavetableGroup* new_group = new WavetableGroup();
  WaveSource* wave_source = new WaveSource();

  int num_shapes = vital::PredefinedWaveFrames::kNumShapes;
  for (int i = 0; i < num_shapes; ++i) {
    int position = (vital::kNumOscillatorWaveFrames * i) / num_shapes;
    wave_source->insertNewKeyframe(position);
    WaveSourceKeyframe* keyframe = wave_source->getKeyframe(i);

    vital::PredefinedWaveFrames::Shape shape = static_cast<vital::PredefinedWaveFrames::Shape>(i);
    keyframe->wave_frame()->copy(vital::PredefinedWaveFrames::getWaveFrame(shape));
  }
  wave_source->setInterpolationStyle(WaveSource::kNone);
  full_normalize_ = false;
  remove_all_dc_ = false;

  new_group->addComponent(wave_source);
  addGroup(new_group);
  render();
}

void WavetableCreator::initBasicShapes(bool render_table) {
  // Each shape starts at zero, or high for the square and pulses, and holds
  // until the next: Vital's factory Basic Shapes table, drawn here rather than
  // shipped, since Vital's factory content may not be redistributed.
  enum Shape { kSine, kSaturatedSine, kTriangle, kSaw, kSquare, kQuarterPulse, kEighthPulse };
  static constexpr struct { Shape shape; int position; } kKeyframes[] = {
    { kSine, 0 }, { kSaturatedSine, 32 }, { kTriangle, 64 }, { kSaw, 96 },
    { kSquare, 128 }, { kQuarterPulse, 192 }, { kEighthPulse, 224 },
  };

  clear();
  wavetable_->setName("Basic Shapes");
  WavetableGroup* new_group = new WavetableGroup();
  WaveSource* wave_source = new WaveSource();
  constexpr int kSize = vital::WaveFrame::kWaveformSize;
  int index = 0;
  for (const auto& keyframe : kKeyframes) {
    wave_source->insertNewKeyframe(keyframe.position);
    vital::WaveFrame* wave_frame = wave_source->getKeyframe(index++)->wave_frame();
    for (int i = 0; i < kSize; ++i) {
      const float t = i / static_cast<float>(kSize);
      const float phase = 2.0f * vital::kPi * t;
      float value = 0.0f;
      switch (keyframe.shape) {
        case kSine: value = std::sin(phase); break;
        // A sine rounded towards a square by its third and fifth harmonics.
        case kSaturatedSine:
          value = std::sin(phase) + 0.2194f * std::sin(3.0f * phase) + 0.0481f * std::sin(5.0f * phase);
          break;
        case kTriangle: value = t < 0.25f ? 4.0f * t : (t < 0.75f ? 2.0f - 4.0f * t : 4.0f * t - 4.0f); break;
        case kSaw: value = t < 0.5f ? 2.0f * t : 2.0f * t - 2.0f; break;
        case kSquare: value = t < 0.5f ? 1.0f : -1.0f; break;
        case kQuarterPulse: value = t < 0.25f ? 1.0f : -1.0f; break;
        case kEighthPulse: value = t < 0.125f ? 1.0f : -1.0f; break;
      }
      wave_frame->time_domain[i] = value;
    }
    wave_frame->toFrequencyDomain();
  }
  wave_source->setInterpolationMode(WaveSource::kTime);
  wave_source->setInterpolationStyle(WaveSource::kNone);

  new_group->addComponent(wave_source);
  addGroup(new_group);
  if (render_table)
    render();
}

void WavetableCreator::initFromAudioFile(const float* audio_buffer, int num_samples, int sample_rate,
                                         AudioFileLoadStyle load_style, FileSource::FadeStyle fade_style) {
  int beginning_sample = getFirstNonZeroSample(audio_buffer, num_samples);
  int shortened_num_samples = num_samples - beginning_sample;
  if (load_style == kVocoded)
    initFromVocodedAudioFile(audio_buffer + beginning_sample, shortened_num_samples, sample_rate, false);
  else if (load_style == kTtwt)
    initFromVocodedAudioFile(audio_buffer + beginning_sample, shortened_num_samples, sample_rate, true);
  else if (load_style == kPitched)
    initFromPitchedAudioFile(audio_buffer + beginning_sample, shortened_num_samples, sample_rate);
  else
    initFromSplicedAudioFile(audio_buffer, num_samples, sample_rate, fade_style);
}

void WavetableCreator::initFromCycles(const float* audio_buffer, int num_samples, int sample_rate, double period) {
  clear();
  const int beginning_sample = getFirstNonZeroSample(audio_buffer, num_samples);
  num_samples -= beginning_sample;
  period = std::max(1.0, period);

  WavetableGroup* new_group = new WavetableGroup();
  FileSource* file_source = new FileSource();

  file_source->loadBuffer(audio_buffer + beginning_sample, num_samples, sample_rate);
  file_source->setWindowSize(period);
  file_source->setFadeStyle(FileSource::kCycleBlend);
  file_source->insertNewKeyframe(0);
  file_source->insertNewKeyframe(vital::kNumOscillatorWaveFrames - 1);
  file_source->getKeyframe(0)->setStartPosition(0);
  file_source->getKeyframe(1)->setStartPosition(FileSource::lastLoopedCycle(num_samples, period) * period);

  new_group->addComponent(file_source);
  addGroup(new_group);
  render();
}

void WavetableCreator::initFromSplicedAudioFile(const float* audio_buffer, int num_samples, int sample_rate,
                                                FileSource::FadeStyle fade_style) {
  clear();

  WavetableGroup* new_group = new WavetableGroup();
  FileSource* file_source = new FileSource();

  file_source->loadBuffer(audio_buffer, num_samples, sample_rate);
  file_source->setFadeStyle(fade_style);
  file_source->setPhaseStyle(FileSource::PhaseStyle::kNone);
  file_source->insertNewKeyframe(0);
  file_source->detectWaveEditTable();

  double window_size = file_source->getWindowSize();
  if (fade_style == FileSource::kNoInterpolate) {
    int num_cycles = std::max<int>(1, num_samples / window_size);
    int buffer_frames = vital::kNumOscillatorWaveFrames / num_cycles;
    file_source->insertNewKeyframe(std::max(0, vital::kNumOscillatorWaveFrames - 1 - buffer_frames));
  }
  else
    file_source->insertNewKeyframe(vital::kNumOscillatorWaveFrames - 1);

  file_source->getKeyframe(0)->setStartPosition(0);
  int last_sample_position = num_samples - window_size;
  last_sample_position = std::min<int>(file_source->getKeyframe(1)->position() * window_size, last_sample_position);
  file_source->getKeyframe(1)->setStartPosition(std::max(0, last_sample_position));

  new_group->addComponent(file_source);
  addGroup(new_group);
  render();
}

void WavetableCreator::initFromVocodedAudioFile(const float* audio_buffer, int num_samples,
                                                int sample_rate, bool ttwt) {
  static constexpr float kMaxTTWTPeriod = .02f;
  clear();

  WavetableGroup* new_group = new WavetableGroup();
  FileSource* file_source = new FileSource();

  file_source->loadBuffer(audio_buffer, num_samples, sample_rate);
  if (ttwt)
    file_source->detectPitch(kMaxTTWTPeriod * sample_rate);
  else
    file_source->detectPitch();

  file_source->setFadeStyle(FileSource::FadeStyle::kWaveBlend);
  file_source->setPhaseStyle(FileSource::PhaseStyle::kVocode);
  file_source->insertNewKeyframe(0);
  file_source->insertNewKeyframe(vital::kNumOscillatorWaveFrames - 1);
  file_source->getKeyframe(0)->setStartPosition(0);
  int samples_needed = file_source->getKeyframe(1)->getSamplesNeeded();
  // A file shorter than the window would put the last keyframe before 0.
  file_source->getKeyframe(1)->setStartPosition(std::max(0, num_samples - samples_needed));

  new_group->addComponent(file_source);
  addGroup(new_group);
  render();
}

void WavetableCreator::initFromPitchedAudioFile(const float* audio_buffer, int num_samples, int sample_rate) {
  clear();

  WavetableGroup* new_group = new WavetableGroup();
  FileSource* file_source = new FileSource();

  file_source->loadBuffer(audio_buffer, num_samples, sample_rate);
  file_source->detectPitch();
  file_source->setFadeStyle(FileSource::FadeStyle::kWaveBlend);
  file_source->insertNewKeyframe(0);
  file_source->insertNewKeyframe(vital::kNumOscillatorWaveFrames - 1);
  file_source->getKeyframe(0)->setStartPosition(0);
  int samples_needed = file_source->getKeyframe(1)->getSamplesNeeded();
  file_source->getKeyframe(1)->setStartPosition(std::max(0, num_samples - samples_needed));

  new_group->addComponent(file_source);
  addGroup(new_group);
  render();
}

void WavetableCreator::initFromLineGenerator(LineGenerator* line_generator, bool render_table) {
  clear();

  wavetable_->setName(line_generator->getName());
  WavetableGroup* new_group = new WavetableGroup();

  WaveLineSource* line_source = new WaveLineSource();
  line_source->insertNewKeyframe(0);
  WaveLineSource::WaveLineSourceKeyframe* keyframe = line_source->getKeyframe(0);
  keyframe->getLineGenerator()->jsonToState(line_generator->stateToJson());

  new_group->addComponent(line_source);
  addGroup(new_group);
  if (render_table)
    render();
}

bool WavetableCreator::isValidJson(json data) {
  if (LineGenerator::isValidJson(data))
    return true;

  if (!data.count("version") || !data.count("groups") || !data.count("name"))
    return false;

  json groups_data = data["groups"];
  return groups_data.is_array();
}

namespace {
  // A Line Source saved before 0.7.7 gives its point count, without the two
  // end points the conversion adds, and that many points and powers. The file
  // may be damaged or crafted: a count the arrays don't hold, or one that
  // doesn't fit LineGenerator's fixed arrays, fails the load.
  int oldLineSourcePointCount(const json& component) {
    const json* count = component.count("num_points") ? &component["num_points"] : nullptr;
    const double value = count != nullptr && count->is_number() ? count->get<double>() : 0.0;
    if (!(value >= 1.0 && value <= LineGenerator::kMaxPoints - 2))
      throw json::other_error::create(501, "Line Source point count out of range");
    const int num_points = static_cast<int>(value);

    auto holdsNumbers = [](const json& keyframe, const char* key, size_t needed) {
      if (!keyframe.is_object() || !keyframe.count(key))
        return false;
      const json& values = keyframe[key];
      if (!values.is_array() || values.size() < needed)
        return false;
      for (size_t i = 0; i < needed; ++i) {
        if (!values[i].is_number())
          return false;
      }
      return true;
    };
    // Every value the conversion loops over, whatever "keyframes" holds.
    if (component.count("keyframes")) {
      for (const json& keyframe : component["keyframes"]) {
        if (!holdsNumbers(keyframe, "points", 2 * num_points) || !holdsNumbers(keyframe, "powers", num_points))
          throw json::other_error::create(501, "Line Source points missing");
      }
    }
    return num_points;
  }
}

json WavetableCreator::updateJson(json data) {
  std::string version = "0.0.0";
  if (data.count("version")) {
    std::string ver = data["version"];
    if (ver.size() <= LoadSave::kMaxVersionStringLength)
      version = ver;
  }

  if (LoadSave::compareVersionStrings(version, "0.3.3") < 0) {
    const std::string kOldOrder[] = {
      "Wave Source", "Line Source", "Audio File Source", "Phase Shift", "Wave Window",
      "Frequency Filter", "Slew Limiter", "Wave Folder", "Wave Warp"
    };
    json json_groups = data["groups"];
    json new_groups;
    for (json json_group : json_groups) {
      json json_components = json_group["components"];
      json new_components;
      for (json json_component : json_components) {
        // Tables before 0.3.3 store the type as its index in kOldOrder.
        const json& type = json_component["type"];
        const long long index = type.is_number_integer() ? type.get<long long>() : -1;
        if (index < 0 || index >= static_cast<long long>(std::size(kOldOrder)))
          throw json::other_error::create(501, "Unknown wavetable component type");
        json_component["type"] = kOldOrder[index];

        new_components.push_back(json_component);
      }
      json_group["components"] = new_components;
      new_groups.push_back(json_group);
    }
    data["groups"] = new_groups;
  }

  if (LoadSave::compareVersionStrings(version, "0.3.7") < 0) {
    json json_groups = data["groups"];
    json new_groups;
    for (json json_group : json_groups) {
      json json_components = json_group["components"];
      json new_components;
      for (json json_component : json_components) {
        std::string type = json_component["type"];
        if (type == "Audio File Source")
          LoadSave::convertBufferToPcm(json_component, "audio_file");

        new_components.push_back(json_component);
      }

      json_group["components"] = new_components;
      new_groups.push_back(json_group);
    }

    data["groups"] = new_groups;
  }

  if (LoadSave::compareVersionStrings(version, "0.3.8") < 0)
    data["remove_all_dc"] = false;

  if (LoadSave::compareVersionStrings(version, "0.3.9") < 0 && LoadSave::compareVersionStrings(version, "0.3.7") >= 0) {
    json json_groups = data["groups"];
    json new_groups;
    for (json json_group : json_groups) {
      json json_components = json_group["components"];
      json new_components;
      for (json json_component : json_components) {
        std::string type = json_component["type"];
        if (type == "Wave Source" || type == "Shepard Tone Source") {
          json old_keyframes = json_component["keyframes"];
          json new_keyframes;
          for (json json_keyframe : old_keyframes) {
            LoadSave::convertPcmToFloatBuffer(json_keyframe, "wave_data");
            new_keyframes.push_back(json_keyframe);
          }

          json_component["keyframes"] = new_keyframes;
        }

        new_components.push_back(json_component);
      }

      json_group["components"] = new_components;
      new_groups.push_back(json_group);
    }

    data["groups"] = new_groups;
  }

  if (LoadSave::compareVersionStrings(version, "0.4.7") < 0)
    data["full_normalize"] = false;

  if (LoadSave::compareVersionStrings(version, "0.7.7") < 0) {
    LineGenerator line_converter;

    json json_groups = data["groups"];
    json new_groups;
    for (json json_group : json_groups) {
      json json_components = json_group["components"];
      json new_components;
      for (json json_component : json_components) {
        std::string type = json_component["type"];
        if (type == "Line Source") {
          json old_keyframes = json_component["keyframes"];
          const int num_points = oldLineSourcePointCount(json_component);
          json_component["num_points"] = num_points + 2;
          line_converter.setNumPoints(num_points + 2);

          json new_keyframes;
          for (json json_keyframe : old_keyframes) {
            json point_data = json_keyframe["points"];
            json power_data = json_keyframe["powers"];
            for (int i = 0; i < num_points; ++i) {
              float x = point_data[2 * i];
              float y = point_data[2 * i + 1];
              line_converter.setPoint(i + 1, { x, y * 0.5f + 0.5f });
              line_converter.setPower(i + 1, power_data[i]);
            }
            float start_x = point_data[0];
            float start_y = point_data[1];
            float end_x = point_data[2 * (num_points - 1)];
            float end_y = point_data[2 * (num_points - 1) + 1];

            float range_x = start_x - end_x + 1.0f;
            float y = end_y;
            if (range_x < 0.001f)
              y = 0.5f * (start_y + end_y);
            else {
              float t = (1.0f - end_x) / range_x;
              y = vital::utils::interpolate(end_y, start_y, t);
            }

            line_converter.setPoint(0, { 0.0f, y * 0.5f + 0.5f });
            line_converter.setPoint(num_points + 1, { 1.0f, y * 0.5f + 0.5f });
            line_converter.setPower(0, 0.0f);
            line_converter.setPower(num_points + 1, 0.0f);

            json_keyframe["line"] = line_converter.stateToJson();
            new_keyframes.push_back(json_keyframe);
          }

          json_component["keyframes"] = new_keyframes;
        }

        new_components.push_back(json_component);
      }

      json_group["components"] = new_components;
      new_groups.push_back(json_group);
    }

    data["groups"] = new_groups;
  }

  return data;
}

json WavetableCreator::stateToJson() {
  json json_groups;
  for (auto& group : groups_)
    json_groups.push_back(group->stateToJson());

  return {
    { "groups", json_groups },
    { "name", wavetable_->getName() },
    { "author", wavetable_->getAuthor() },
    { "version", ProjectInfo::versionString },
    { "remove_all_dc", remove_all_dc_ },
    { "full_normalize", full_normalize_ },
  };
}

bool WavetableCreator::holdsState(const json& data) {
  if (!data.is_object() || !data.count("name") || !data["name"].is_string() ||
      data["name"].get<std::string>() != wavetable_->getName() ||
      !data.count("groups") || !data["groups"].is_array() || data["groups"].size() != groups_.size() ||
      !data.count("version") || !data["version"].is_string())
    return false;
  // States from before 0.7.7 are converted as they load (updateJson), so they
  // never read the same as what stateToJson writes.
  if (LoadSave::compareVersionStrings(data["version"].get<std::string>(), "0.7.7") < 0)
    return false;
  // The same table whichever version saved it.
  json held = stateToJson();
  json given = data;
  held.erase("version");
  given.erase("version");
  return held == given;
}

void WavetableCreator::jsonToState(json data, bool render_table) {
  if (LineGenerator::isValidJson(data)) {
    LineGenerator generator(vital::WaveFrame::kWaveformSize);
    generator.jsonToState(data);
    initFromLineGenerator(&generator, render_table);
    return;
  }

  // Everything is read before anything changes: a state that fails to load
  // leaves the table, its name and its groups as they were.
  data = updateJson(data);
  const std::string name = data.count("name") ? data["name"].get<std::string>() : std::string();
  const std::string author = data.count("author") ? data["author"].get<std::string>() : std::string();
  const bool remove_all_dc = data.count("remove_all_dc") ? data["remove_all_dc"].get<bool>() : true;
  const bool full_normalize = data.count("full_normalize") ? data["full_normalize"].get<bool>() : false;

  std::vector<std::unique_ptr<WavetableGroup>> groups;
  for (const json& json_group : data["groups"]) {
    auto group = std::make_unique<WavetableGroup>();
    group->jsonToState(json_group);
    groups.push_back(std::move(group));
  }

  groups_ = std::move(groups);
  wavetable_->setName(name);
  wavetable_->setAuthor(author);
  remove_all_dc_ = remove_all_dc;
  full_normalize_ = full_normalize;

  if (render_table)
    render();
}
