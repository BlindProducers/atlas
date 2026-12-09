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

#include "load_save.h"
#include "json_scan.h"
#include "library_layout.h"
#include "multisample_container.h"
#include "multisample_manager.h"
#include "speech_manager.h"
#include <mutex>
#include <filesystem>
#if !JUCE_WINDOWS
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "source_types.h"
#include "legacy_source_aliases.h"
#include "utf8_text.h"
#include "convolution_reverb_module.h"
#include "modulation_connection_processor.h"
#include "sound_engine.h"
#include "midi_manager.h"
#include "sample_source.h"
#include "synth_base.h"
#include "synth_constants.h"
#include "trance_gate_sequence.h"
#include "synth_parameters.h"
#include "synth_oscillator.h"
#include "synth_strings.h"

#include <algorithm>
#include <cmath>

#define QUOTE(x) #x
#define STRINGIFY(x) QUOTE(x)

namespace {
  const std::string kLinuxUserDataDirectory = "~/.local/share/Atlas/";
  const std::string kAvailablePacksFile = "available_packs.json";
  const std::string kInstalledPacksFile = "packs.json";

  Time getBuildTime() {
    StringArray date_tokens;
    date_tokens.addTokens(STRINGIFY(BUILD_DATE), true);
    if (date_tokens.size() != 5)
      return Time::getCompilationDate();

    int year = date_tokens[0].getIntValue();
    int month = date_tokens[1].getIntValue() - 1;
    int day = date_tokens[2].getIntValue();
    int hour = date_tokens[3].getIntValue();
    int minute = date_tokens[4].getIntValue();

    return Time(year, month, day, hour, minute);
  }

  bool jsonHasObject(const json& data, const char* field) {
    return data.count(field) && data[field].is_object();
  }

  bool jsonHasArray(const json& data, const char* field) {
    return data.count(field) && data[field].is_array();
  }

  bool getJsonString(const json& data, const char* field, std::string& value) {
    if (!data.count(field) || !data[field].is_string())
      return false;

    value = data[field].get<std::string>();
    return true;
  }

  bool jsonNumber(const json& json_value, float& value) {
    if (json_value.is_number())
      value = json_value.get<float>();
    else if (json_value.is_boolean())
      value = json_value.get<bool>() ? 1.0f : 0.0f;
    else
      return false;

    return std::isfinite(value);
  }

  bool getJsonFloat(const json& data, const std::string& field, float& value) {
    const auto found = data.find(field);
    if (found == data.end())
      return false;

    return jsonNumber(*found, value);
  }

  // A parameter of an effect slot: fx_slot_N_... or bus_N_fx_slot_N_...
  bool isEffectSlotControl(const std::string& name) {
    size_t position = 0;
    if (name.compare(0, 4, "bus_") == 0) {
      position = name.find('_', 4);
      if (position == std::string::npos)
        return false;
      ++position;
    }
    return name.compare(position, 8, "fx_slot_") == 0;
  }

  float clampControlValue(const vital::ValueDetails& details, float value) {
    float clamped = std::min(std::max(value, details.min), details.max);
    if (details.value_scale == vital::ValueDetails::kIndexed)
      clamped = std::round(clamped);

    return clamped;
  }

  json arrayFieldOrEmpty(const json& data, const char* field) {
    if (jsonHasArray(data, field))
      return data[field];

    return json::array();
  }

  json objectFieldOrEmpty(const json& data, const char* field) {
    if (jsonHasObject(data, field))
      return data[field];

    return json::object();
  }

  String safeVersionString(const json& data) {
    if (data.count("synth_version") && data["synth_version"].is_string()) {
      const std::string& version = data["synth_version"].get_ref<const std::string&>();
      if (version.size() <= LoadSave::kMaxVersionStringLength)
        return String(version);
    }

    return "0.0.0";
  }

  void shiftOldDirectEffectDestination(json& settings, const std::string& field) {
    static constexpr int kOldDirectEffectDestinationStart = 7;
    float value = 0.0f;
    if (getJsonFloat(settings, field, value) && value >= kOldDirectEffectDestinationStart)
      settings[field] = value + 1.0f;
  }

  void migrateVitalSourceDestinationLayout(json& settings) {
    // Native Atlas presets contain the expanded producers/bus controls. Vital
    // presets do not, and use 4 for Direct Out with direct-effect routes
    // starting at 5. Atlas inserted Bus 1, Bus 2 and Bus 3 into that enum.
    if (settings.count("bus_1_destination") || settings.count("osc_4_destination"))
      return;

    auto migrate = [&settings](const std::string& field) {
      float value = 0.0f;
      if (!getJsonFloat(settings, field, value))
        return;

      static constexpr int kVitalDirectOut = 4;
      static constexpr int kVitalFirstEffect = 5;
      static constexpr int kAtlasInsertedDestinations = 3;
      if (value == kVitalDirectOut)
        settings[field] = static_cast<float>(vital::constants::kDirectOut);
      else if (value >= kVitalFirstEffect)
        settings[field] = value + kAtlasInsertedDestinations;
    };

    static constexpr int kVitalNumOscillators = 3;
    for (int oscillator = 1; oscillator <= kVitalNumOscillators; ++oscillator)
      migrate("osc_" + std::to_string(oscillator) + "_destination");
    migrate("sample_destination");
    migrate("filter_1_destination");
    migrate("filter_2_destination");
  }

  bool hasDynamicEffectSlots(const json& settings, const std::string& chain_prefix) {
    for (int slot = 0; slot < vital::constants::kMaxEffectSlots; ++slot) {
      float type = 0.0f;
      if (getJsonFloat(settings, chain_prefix + "fx_slot_" + std::to_string(slot + 1) + "_type", type) &&
          type > 0.5f)
        return true;
    }

    return false;
  }

  bool isLegacyEffectEnabled(const json& settings, const std::string& chain_prefix, int effect) {
    float enabled = 0.0f;
    return getJsonFloat(settings, chain_prefix + strings::kEffectOrder[effect] + "_on", enabled) &&
           enabled >= 0.5f;
  }

  void readLegacyEffectOrder(const json& settings, const std::string& chain_prefix, int* order) {
    bool seen[vital::constants::kNumEffects] = {};
    int position = 0;

    for (int slot = 0; slot < vital::constants::kNumEffects; ++slot) {
      float value = 0.0f;
      const std::string slot_id = chain_prefix + "effect_chain_slot_" + std::to_string(slot + 1);
      if (!getJsonFloat(settings, slot_id, value))
        continue;

      const int effect = static_cast<int>(std::round(value));
      if (!isPositiveAndBelow(effect, vital::constants::kNumEffects) || seen[effect])
        continue;

      order[position++] = effect;
      seen[effect] = true;
    }

    if (position == 0) {
      for (int i = 0; i < vital::constants::kNumEffects; ++i)
        order[i] = i;

      float encoded_order = 0.0f;
      if (getJsonFloat(settings, chain_prefix + "effect_chain_order", encoded_order)) {
        int reorderable[vital::constants::kNumReorderableEffects];
        const float max_order = vital::utils::factorial(vital::constants::kNumReorderableEffects) - 1;
        vital::utils::decodeFloatToOrder(reorderable, std::min(std::max(encoded_order, 0.0f), max_order),
                                         vital::constants::kNumReorderableEffects);
        for (int i = 0; i < vital::constants::kNumReorderableEffects; ++i)
          order[i] = reorderable[i];
      }

      position = vital::constants::kNumEffects;
      for (int i = 0; i < vital::constants::kNumEffects; ++i)
        seen[i] = true;
    }

    for (int effect = 0; position < vital::constants::kNumEffects && effect < vital::constants::kNumEffects; ++effect) {
      if (seen[effect])
        continue;

      order[position++] = effect;
      seen[effect] = true;
    }

    float post_order = 0.0f;
    if (getJsonFloat(settings, chain_prefix + "post_effect_order", post_order) && post_order >= 0.5f) {
      int frequency_slot = -1;
      int limiter_slot = -1;
      for (int i = 0; i < vital::constants::kNumEffects; ++i) {
        if (order[i] == vital::constants::kFrequencyShifter)
          frequency_slot = i;
        else if (order[i] == vital::constants::kLimiter)
          limiter_slot = i;
      }
      if (frequency_slot >= 0 && limiter_slot >= 0)
        std::swap(order[frequency_slot], order[limiter_slot]);
    }
  }

  void migrateLegacyEffectChain(json& settings, json& modulations, const std::string& chain_prefix) {
    if (hasDynamicEffectSlots(settings, chain_prefix))
      return;

    int legacy_order[vital::constants::kNumEffects];
    readLegacyEffectOrder(settings, chain_prefix, legacy_order);

    std::map<std::string, std::string> modulation_destination_map;
    int dynamic_slot = 0;
    for (int position = 0; position < vital::constants::kNumEffects; ++position) {
      const int effect = legacy_order[position];
      if (!isPositiveAndBelow(effect, vital::constants::kNumEffects) ||
          !isLegacyEffectEnabled(settings, chain_prefix, effect))
        continue;
      if (dynamic_slot >= vital::constants::kMaxEffectSlots)
        break;

      const std::string effect_id = strings::kEffectOrder[effect];
      const std::string old_prefix = chain_prefix + effect_id + "_";
      const std::string slot_prefix = chain_prefix + "fx_slot_" + std::to_string(dynamic_slot + 1) + "_";
      const std::string new_prefix = slot_prefix + effect_id + "_";
      settings[slot_prefix + "type"] = static_cast<float>(effect + 1);
      settings[slot_prefix + "enabled"] = 1.0f;

      for (auto it = settings.begin(); it != settings.end(); ++it) {
        if (!it.key().rfind(old_prefix, 0)) {
          const std::string suffix = it.key().substr(old_prefix.length());
          const std::string destination = new_prefix + suffix;
          settings[destination] = it.value();
          modulation_destination_map[it.key()] = destination;
        }
      }

      ++dynamic_slot;
    }

    if (!modulations.is_array() || modulation_destination_map.empty())
      return;

    for (json& modulation : modulations) {
      if (!modulation.is_object() || !modulation.count("destination") || !modulation["destination"].is_string())
        continue;

      const std::string destination = modulation["destination"].get<std::string>();
      auto mapped = modulation_destination_map.find(destination);
      if (mapped != modulation_destination_map.end())
        modulation["destination"] = mapped->second;
    }
  }

  void migrateLegacyEffectChains(json& settings, json& modulations) {
    migrateLegacyEffectChain(settings, modulations, "");
    for (int bus = 0; bus < vital::kNumBuses; ++bus)
      migrateLegacyEffectChain(settings, modulations, "bus_" + std::to_string(bus + 1) + "_");
  }

} // namespace

const std::string LoadSave::kUserDirectoryName = "User";
const std::string LoadSave::kPresetFolderName = "Presets";
const std::string LoadSave::kWavetableFolderName = "Wavetables";
const std::string LoadSave::kSkinFolderName = "Skins";
const std::string LoadSave::kSampleFolderName = "Samples";
const std::string LoadSave::kLfoFolderName = "LFOs";
const std::string LoadSave::kFxFolderName = "FX";
const std::string LoadSave::kIrFolderName = "Impulse Responses";
const std::string LoadSave::kMultisampleFolderName = "Multisamples";

const std::string LoadSave::kAdditionalWavetableFoldersName = "wavetable_folders";
const std::string LoadSave::kAdditionalSampleFoldersName = "sample_folders";

void LoadSave::convertBufferToPcm(json& data, const std::string& field) {
  if (data.count(field) == 0)
    return;

  MemoryOutputStream decoded;
  std::string wave_data = data[field];
  Base64::convertFromBase64(decoded, wave_data);
  int size = static_cast<int>(decoded.getDataSize()) / sizeof(float);
  std::unique_ptr<float[]> float_data = std::make_unique<float[]>(size);
  memcpy(float_data.get(), decoded.getData(), size * sizeof(float));
  std::unique_ptr<int16_t[]> pcm_data = std::make_unique<int16_t[]>(size);
  vital::utils::floatToPcmData(pcm_data.get(), float_data.get(), size);

  String encoded = Base64::toBase64(pcm_data.get(), sizeof(int16_t) * size);
  data[field] = encoded.toStdString();
}

void LoadSave::convertPcmToFloatBuffer(json& data, const std::string& field) {
  if (data.count(field) == 0)
    return;

  MemoryOutputStream decoded;
  std::string wave_data = data[field];
  Base64::convertFromBase64(decoded, wave_data);
  int size = static_cast<int>(decoded.getDataSize()) / sizeof(int16_t);
  std::unique_ptr<int16_t[]> pcm_data = std::make_unique<int16_t[]>(size);
  memcpy(pcm_data.get(), decoded.getData(), size * sizeof(int16_t));
  std::unique_ptr<float[]> float_data = std::make_unique<float[]>(size);
  vital::utils::pcmToFloatData(float_data.get(), pcm_data.get(), size);

  String encoded = Base64::toBase64(float_data.get(), sizeof(float) * size);
  data[field] = encoded.toStdString();
}

json LoadSave::stateToJson(SynthBase* synth, const CriticalSection& critical_section) {
  json settings_data = json::object();
  vital::control_map& controls = synth->getControls();
  // Every effect of every slot of every chain has its controls (60,000 and
  // more). An effect's parameter is saved only where it differs from its
  // default, which loading restores for any control a state leaves out; the
  // rest is saved as before. The controls and the parameter details are
  // maps sorted by name, so they are walked together.
  const auto& details = vital::Parameters::detailsByName();
  auto detail = details.begin();
  json::object_t& settings_object = settings_data.get_ref<json::object_t&>();
  for (auto& control : controls) {
    const vital::mono_float value = control.second->value();
    if (isEffectSlotControl(control.first)) {
      while (detail != details.end() && detail->first < control.first)
        ++detail;
      if (detail != details.end() && detail->first == control.first && value == detail->second.default_value)
        continue;
    }
    settings_object.emplace_hint(settings_object.end(), control.first, value);
  }

  // A slot's sample is saved while a sample-based type uses it; the built-in
  // default is not written (loading restores it).
  for (int slot = 0; slot < vital::kNumOscillators; ++slot) {
    const std::string prefix = vital::source_types::slotPrefix(slot);
    const auto type = controls.find(prefix + "type");
    const int type_value = type == controls.end() ? 0 : static_cast<int>(type->second->value() + 0.5f);
    vital::Sample* sample = synth->getSample(slot);
    if (sample && vital::source_types::describe(type_value).uses_sample) {
      if (!sample->isDefault())
        settings_data[prefix + "sample"] = sample->stateToJson();
      // The Slicer mode's slices: where each begins in samples of the file, and its pitch.
      settings_data[prefix + "sample_slices"] = sample->slicesToJson();
    }

    // A Multi-sample slot names its instrument (path and content hash);
    // container presets add the file list when they are written.
    vital::multisample::Manager* multisample = synth->getMultiSampleManager();
    if (multisample != nullptr && type_value == vital::source_types::kMultiSample) {
      const vital::multisample::InstrumentSpec spec = multisample->spec(slot);
      if (!spec.empty())
        settings_data[prefix + "multisample"] = spec.toJson(false);
    }

    // A Speech slot's text, which espeak-ng renders again on load.
    vital::speech::Manager* speech = synth->getSpeechManager();
    if (speech != nullptr && type_value == vital::source_types::kSpeech) {
      const std::string text = speech->text(slot);
      if (!text.empty())
        settings_data[prefix + "speech_text"] = text;
    }

    // A String slot's body impulse response, embedded as an .atpir would hold it.
    if (type_value == vital::source_types::kString && synth->hasStringBody(slot))
      settings_data[prefix + "string_body"] = synth->stringBodyToJson(slot);
  }

  json convolution_irs = json::object();
  for (auto& prefix_module : synth->getConvolutionReverbModules()) {
    if (prefix_module.second && prefix_module.second->hasCustomIr()) {
      json ir_state = prefix_module.second->irStateToJson();
      if (!ir_state.is_null())
        convolution_irs[prefix_module.first] = std::move(ir_state);
    }
  }
  if (!convolution_irs.empty())
    settings_data["convolution_irs"] = std::move(convolution_irs);

  json modulations;
  vital::ModulationConnectionBank& modulation_bank = synth->getModulationBank();
  for (int i = 0; i < vital::kMaxModulationConnections; ++i) {
    vital::ModulationConnection* connection = modulation_bank.atIndex(i);
    json modulation_data;
    modulation_data["source"] = connection->source_name;
    modulation_data["destination"] = connection->destination_name;

    LineGenerator* line_mapping = connection->modulation_processor->lineMapGenerator();
    if (!line_mapping->linear())
      modulation_data["line_mapping"] = line_mapping->stateToJson();

    modulations.push_back(std::move(modulation_data));
  }

  settings_data["modulations"] = std::move(modulations);

  if (synth->getWavetableCreator(0)) {
    json wavetables;
    for (int i = 0; i < vital::kNumOscillators; ++i) {
      WavetableCreator* wavetable_creator = synth->getWavetableCreator(i);
      wavetables.push_back(wavetable_creator->stateToJson());
    }

    settings_data["wavetables"] = std::move(wavetables);
  }

  // Filter Table wavetables, keyed by filter prefix.
  {
    json filter_tables = json::object();
    for (const std::string& prefix : synth->filterTablePrefixes()) {
      if (WavetableCreator* creator = synth->getFilterTableCreator(prefix, false))
        filter_tables[prefix] = creator->stateToJson();
    }
    if (!filter_tables.empty())
      settings_data["filter_tables"] = std::move(filter_tables);
  }

  json lfos;
  for (int i = 0; i < vital::kNumLfos; ++i) {
    LineGenerator* lfo_source = synth->getLfoSource(i);
    lfos.push_back(lfo_source->stateToJson());
  }

  settings_data["lfos"] = std::move(lfos);

  json data;
  data["synth_version"] = ProjectInfo::versionString;
  data["engine_behavior_version"] = kEngineBehaviorVersion;
  data["preset_name"] = synth->getPresetName().toStdString();
  data["author"] = synth->getAuthor().toStdString();
  data["comments"] = synth->getComments().toStdString();
  data["preset_style"] = synth->getStyle().toStdString();
  data["preset_tags"] = synth->getTags().toStdString();
  for (int i = 0; i < vital::kNumMacros; ++i) {
    std::string name = synth->getMacroName(i).toStdString();
    data["macro" + std::to_string(i + 1)] = name;
  }
  data["settings"] = std::move(settings_data);
  return data;
}

void LoadSave::loadControls(SynthBase* synth, const json& data) {
  // The controls, their details and the saved settings are all maps sorted by
  // name: walk them together rather than look tens of thousands of names up.
  const vital::control_map& controls = synth->getControls();
  const auto& all_details = vital::Parameters::detailsByName();
  auto detail = all_details.begin();
  const bool has_settings = data.is_object();
  auto setting = data.begin();
  for (const auto& control : controls) {
    while (detail != all_details.end() && detail->first < control.first)
      ++detail;
    if (detail == all_details.end() || detail->first != control.first)
      continue;
    const vital::ValueDetails& details = detail->second;
    float value = 0.0f;
    bool saved = false;
    if (has_settings) {
      while (setting != data.end() && setting.key() < control.first)
        ++setting;
      saved = setting != data.end() && setting.key() == control.first && jsonNumber(*setting, value);
    }
    if (saved) {
      control.second->set(clampControlValue(details, value));
    }
    else {
      control.second->set(details.default_value);
    }
  }

  const auto mod_wheel = controls.find("mod_wheel");
  if (mod_wheel != controls.end())
    synth->modWheelGuiChanged(mod_wheel->second->value());
}

void LoadSave::loadModulations(SynthBase* synth, const json& modulations) {
  if (!modulations.is_array())
    return;

  synth->clearModulations();
  vital::ModulationConnectionBank& modulation_bank = synth->getModulationBank();
  int index = 0;
  for (const json& modulation : modulations) {
    if (index >= vital::kMaxModulationConnections)
      break;

    if (!modulation.is_object())
      continue;

    std::string source;
    std::string destination;
    if (!getJsonString(modulation, "source", source) || !getJsonString(modulation, "destination", destination))
      continue;

    vital::ModulationConnection* connection = modulation_bank.atIndex(index);
    index++;

    if (!destination.empty())
      synth->prepareModulationDestination(destination);
    if (synth->getEngine()->getModulationSource(source) == nullptr ||
        synth->getEngine()->getMonoModulationDestination(destination) == nullptr) {
      continue;
    }
    
    if (source.length() && destination.length()) {
      connection->source_name = source;
      connection->destination_name = destination;
      synth->connectModulation(connection);
    }

    if (modulation.count("line_mapping") && modulation["line_mapping"].is_object() &&
        LineGenerator::isValidJson(modulation["line_mapping"])) {
      try {
        connection->modulation_processor->lineMapGenerator()->jsonToState(modulation["line_mapping"]);
      }
      catch (const json::exception&) {
        connection->modulation_processor->lineMapGenerator()->initLinear();
      }
    }
    else {
      connection->modulation_processor->lineMapGenerator()->initLinear();
    }
  }
}

bool LoadSave::stripPrivatePaths(json& state) {
  json* settings = &state;
  if (state.is_object() && state.count("settings") && state["settings"].is_object())
    settings = &state["settings"];
  if (!settings->is_object())
    return false;
  bool removed = false;
  for (auto& item : settings->items()) {
    const std::string& key = item.key();
    json& value = item.value();
    if (!value.is_object() || key.rfind("osc_", 0) != 0)
      continue;
    if (key.size() > 7 && key.compare(key.size() - 7, 7, "_sample") == 0)
      removed = value.erase("last_browsed_file") > 0 || removed;
    else if (key.size() > 12 && key.compare(key.size() - 12, 12, "_multisample") == 0)
      removed = value.erase("path") > 0 || removed;
  }
  return removed;
}

void LoadSave::loadSlotSamples(SynthBase* synth, const json& settings) {
  for (int slot = 0; slot < vital::kNumOscillators; ++slot) {
    vital::Sample* sample = synth->getSample(slot);
    if (sample == nullptr)
      continue;
    const std::string key = vital::source_types::slotPrefix(slot) + "sample";
    json json_sample = objectFieldOrEmpty(settings, key.c_str());
    if (!json_sample.is_object() || json_sample.empty()) {
      // Rebuilding the default noise sample costs a few milliseconds per slot
      // and changes nothing when the slot already holds it.
      if (!sample->isDefault())
        sample->init();
    }
    else {
      try {
        sample->jsonToState(std::move(json_sample));
      }
      catch (const json::exception&) { }
    }
    // The slices saved beside it; a preset without any starts from the grid.
    const auto slices = settings.find(key + "_slices");
    if (slices != settings.end() && (slices->is_array() || slices->is_object()))
      sample->slicesFromJson(*slices);
    else
      sample->resetSlices();
  }
}

void LoadSave::loadSlotInstruments(SynthBase* synth, const json& settings) {
  vital::multisample::Manager* multisample = synth->getMultiSampleManager();
  if (multisample == nullptr)
    return;
  for (int slot = 0; slot < vital::kNumOscillators; ++slot) {
    const std::string prefix = vital::source_types::slotPrefix(slot);
    const json data = objectFieldOrEmpty(settings, (prefix + "multisample").c_str());
    vital::multisample::InstrumentSpec spec;
    const auto type = settings.find(prefix + "type");
    const bool multisample_type = type != settings.end() && type->is_number() &&
                                  static_cast<int>(type->get<float>() + 0.5f) == vital::source_types::kMultiSample;
    if (multisample_type && data.is_object() && !data.empty())
      spec = vital::multisample::InstrumentSpec::fromJson(data);
    multisample->applySpec(slot, spec, synth->multiSampleContainer(), synth->multiSampleLibrary());
  }
}

void LoadSave::loadSlotSpeech(SynthBase* synth, const json& settings) {
  vital::speech::Manager* speech = synth->getSpeechManager();
  if (speech == nullptr)
    return;
  for (int slot = 0; slot < vital::kNumOscillators; ++slot) {
    const auto text = settings.find(vital::source_types::slotPrefix(slot) + "speech_text");
    speech->setText(slot, text != settings.end() && text->is_string() ? text->get<std::string>() : std::string());
  }
  speech->refresh();
}

void LoadSave::loadSlotStringBodies(SynthBase* synth, const json& settings) {
  for (int slot = 0; slot < vital::kNumOscillators; ++slot)
    synth->stringBodyFromJson(slot, objectFieldOrEmpty(settings, (vital::source_types::slotPrefix(slot) + "string_body").c_str()));
}

void LoadSave::migrateFixedSourcesToSlots(json& settings, json& modulations) {
  struct LegacySource {
    const char* prefix;
    const char* sample_key;
    const char* phase_source;
    int slot;
  };
  static const LegacySource kLegacySources[] = {
    { "sample", "sample", "sample_phase", 4 },
    { "granular", "granular_sample", "granular_phase", 5 },
    { "spectral", "spectral_sample", nullptr, 6 },
    { "noise", nullptr, nullptr, 7 },
  };
  static const char* kSlotLevel[] = {
    "on", "solo", "destination", "key_zone_start", "key_zone_end", "velocity_zone_start", "velocity_zone_end",
    "level", "pan"
  };

  // Maps a legacy fixed-source parameter name to its slot parameter, or returns empty.
  auto slotName = [&](const std::string& name) -> std::string {
    for (const LegacySource& source : kLegacySources) {
      const std::string legacy_prefix = std::string(source.prefix) + "_";
      if (name.rfind(legacy_prefix, 0) != 0)
        continue;
      const std::string suffix = name.substr(legacy_prefix.size());
      const std::string slot_prefix = vital::source_types::slotPrefix(source.slot);
      for (const char* slot_level : kSlotLevel) {
        if (suffix == slot_level)
          return slot_prefix + suffix;
      }
      const std::string target = slot_prefix + legacy_prefix + suffix;
      // Effects such as spectral_gate_* also start with "spectral_"; only real slot parameters move.
      if (vital::Parameters::isParameter(target))
        return target;
      return {};
    }
    return {};
  };

  if (!settings.is_object())
    return;

  std::vector<std::string> keys;
  for (auto it = settings.begin(); it != settings.end(); ++it)
    keys.push_back(it.key());
  for (const std::string& key : keys) {
    const std::string target = slotName(key);
    if (target.empty())
      continue;
    json value = settings[key];
    settings.erase(key);
    settings[target] = std::move(value);
    for (const LegacySource& source : kLegacySources) {
      if (key.rfind(std::string(source.prefix) + "_", 0) == 0) {
        const std::string type_key = vital::source_types::slotPrefix(source.slot) + "type";
        settings[type_key] = static_cast<float>(
            vital::source_types::kLegacySourceTypes[source.slot - vital::source_types::kFirstLegacySourceSlot]);
      }
    }
  }

  for (const LegacySource& source : kLegacySources) {
    if (source.sample_key != nullptr && settings.count(source.sample_key)) {
      json sample = settings[source.sample_key];
      settings.erase(source.sample_key);
      // Only a sample object moves to the slot; a null or stray value must
      // not replace the sample the slot already holds.
      if (sample.is_object())
        settings[vital::source_types::slotPrefix(source.slot) + "sample"] = std::move(sample);
    }
    for (int arp = 1; arp <= 2; ++arp) {
      const std::string legacy = "arp_" + std::to_string(arp) + "_destination_" + source.prefix;
      if (settings.count(legacy)) {
        json value = settings[legacy];
        settings.erase(legacy);
        settings["arp_" + std::to_string(arp) + "_destination_osc_" + std::to_string(source.slot + 1)] =
            std::move(value);
      }
    }
  }

  if (modulations.is_array()) {
    for (json& modulation : modulations) {
      if (!modulation.is_object())
        continue;
      if (modulation.count("destination") && modulation["destination"].is_string()) {
        const std::string target = slotName(modulation["destination"].get<std::string>());
        if (!target.empty())
          modulation["destination"] = target;
      }
      if (modulation.count("source") && modulation["source"].is_string()) {
        const std::string source_name = modulation["source"].get<std::string>();
        for (const LegacySource& source : kLegacySources) {
          if (source.phase_source != nullptr && source_name == source.phase_source)
            modulation["source"] = vital::source_types::slotPrefix(source.slot) + "playhead";
        }
      }
    }
  }
}

// Early slot builds saved level and pan per type (osc_N_sample_level ...). They
// are slot controls now: the active type's values move to osc_N_level/pan and
// the rest are dropped. Slots 5-8 used to default to the Sample, Granular,
// Spectral and Noise sources they replaced, so a save without their type keeps them.
void LoadSave::migrateSlotTypeLevels(json& settings, json& modulations) {
  if (!settings.is_object())
    return;
  static const char* kGroups[] = { "sample", "granular", "spectral", "noise" };
  static const int kGroupTypes[] = { vital::source_types::kSample, vital::source_types::kGranular,
                                     vital::source_types::kSpectral, vital::source_types::kNoise };
  static const char* kSuffixes[] = { "level", "pan" };
  for (int slot = 0; slot < vital::kNumOscillators; ++slot) {
    const std::string prefix = vital::source_types::slotPrefix(slot);
    const std::string type_key = prefix + "type";
    if (slot >= vital::source_types::kFirstLegacySourceSlot && !settings.count(type_key))
      settings[type_key] = static_cast<float>(
          vital::source_types::kLegacySourceTypes[slot - vital::source_types::kFirstLegacySourceSlot]);
    int type = static_cast<int>(vital::Parameters::getDetails(type_key).default_value);
    if (settings.count(type_key) && settings[type_key].is_number())
      type = static_cast<int>(settings[type_key].get<float>() + 0.5f);
    for (int group = 0; group < 4; ++group) {
      for (const char* suffix : kSuffixes) {
        const std::string key = prefix + kGroups[group] + "_" + suffix;
        const std::string target = prefix + suffix;
        if (settings.count(key)) {
          if (type == kGroupTypes[group])
            settings[target] = settings[key];
          settings.erase(key);
        }
        if (!modulations.is_array())
          continue;
        for (auto it = modulations.begin(); it != modulations.end();) {
          const bool matches = it->is_object() && it->count("destination") && (*it)["destination"].is_string() &&
                               (*it)["destination"].get<std::string>() == key;
          if (!matches) {
            ++it;
            continue;
          }
          if (type == kGroupTypes[group]) {
            (*it)["destination"] = target;
            ++it;
          }
          else {
            // Routes are positional (their amounts live in modulation_N_*
            // controls), so a dropped route leaves an empty entry behind
            // rather than shifting the later ones onto the wrong amounts.
            *it = json::object({ { "source", "" }, { "destination", "" } });
            ++it;
          }
        }
      }
    }
  }
}

namespace {
  // Dev builds between d789d76 and 44fdd17 gated the analog aging amounts
  // (defaults of 50%) behind an Age control that no longer exists. Fold Age
  // into the amounts so those states keep the sound they had, and drop the
  // removed controls.
  void migrateAnalogAging(json& settings) {
    if (!settings.is_object())
      return;
    for (int slot = 0; slot < vital::kNumOscillators; ++slot) {
      const std::string prefix = vital::source_types::slotPrefix(slot) + "analog_";
      const auto age = settings.find(prefix + "age");
      if (age == settings.end())
        continue;
      const float amount = age->is_number() ? std::max(0.0f, std::min(1.0f, age->get<float>())) : 0.0f;
      for (const char* control : { "drift", "voice_spread", "wear", "noise", "sag" }) {
        const auto found = settings.find(prefix + control);
        if (found != settings.end() && found->is_number())
          *found = found->get<float>() * amount;
      }
      settings.erase(prefix + "age");
      settings.erase(prefix + "tracking");
    }
  }

  // Oscillators 1 and 2 played into Filter 1 and Filter 2 by default before
  // every slot defaulted to the main effects. Atlas and Vital save every
  // destination, so only a state written some other way leaves one out: it
  // keeps the routing it was made with.
  void migrateSourceDestinations(json& settings) {
    if (!settings.is_object())
      return;
    if (!settings.count("osc_1_destination"))
      settings["osc_1_destination"] = static_cast<float>(vital::constants::kFilter1);
    if (!settings.count("osc_2_destination"))
      settings["osc_2_destination"] = static_cast<float>(vital::constants::kFilter2);
  }

  // Destroy's Drive and Level defaulted to 25 % and 0.5 before behaviour
  // version 3. A state leaves out an effect's controls at their defaults, so
  // a slot holding Destroy in an older state gets those values back where it
  // left them out. Slots holding another effect keep the new defaults.
  void migrateDestroyDefaults(json& settings) {
    if (!settings.is_object())
      return;
    auto migrate_chain = [&settings](const std::string& chain_prefix) {
      for (int slot = 1; slot <= vital::constants::kMaxEffectSlots; ++slot) {
        const std::string slot_prefix = chain_prefix + "fx_slot_" + std::to_string(slot) + "_";
        float type = 0.0f;
        if (!getJsonFloat(settings, slot_prefix + "type", type) ||
            static_cast<int>(type + 0.5f) != vital::constants::kDestroy + 1)
          continue;
        if (!settings.count(slot_prefix + "destroy_drive"))
          settings[slot_prefix + "destroy_drive"] = 25.0f;
        if (!settings.count(slot_prefix + "destroy_level"))
          settings[slot_prefix + "destroy_level"] = 0.5f;
      }
    };
    migrate_chain("");
    for (int bus = 1; bus <= vital::kNumBuses; ++bus)
      migrate_chain("bus_" + std::to_string(bus) + "_");
  }

  // Before behaviour version 4 a Trance gate's Ramp up rose from the step's
  // level to full. Each Ramp up step in a slot holding a Trance gate gets the
  // value and shape that sound the same now (trance_gate::migrateRampUp).
  // A level left out of the state is the default, full.
  void migrateTranceGateRampUp(json& settings) {
    if (!settings.is_object())
      return;
    auto migrate_chain = [&settings](const std::string& chain_prefix) {
      for (int slot = 1; slot <= vital::constants::kMaxEffectSlots; ++slot) {
        const std::string prefix = chain_prefix + "fx_slot_" + std::to_string(slot) + "_trance_gate_step_";
        float type = 0.0f;
        if (!getJsonFloat(settings, chain_prefix + "fx_slot_" + std::to_string(slot) + "_type", type) ||
            static_cast<int>(type + 0.5f) != vital::constants::kTranceGate + 1)
          continue;
        for (int step = 1; step <= vital::trance_gate::kSteps; ++step) {
          const std::string step_prefix = prefix + std::to_string(step) + "_";
          float mode_value = 0.0f;
          float level = 0.0f;
          if (!getJsonFloat(settings, step_prefix + "mode", mode_value))
            continue;
          getJsonFloat(settings, step_prefix + "value", level);
          int mode = static_cast<int>(mode_value + 0.5f);
          double value = level;
          if (!vital::trance_gate::migrateRampUp(value, mode))
            continue;
          settings[step_prefix + "mode"] = static_cast<float>(mode);
          settings[step_prefix + "value"] = static_cast<float>(value);
        }
      }
    };
    migrate_chain("");
    for (int bus = 1; bus <= vital::kNumBuses; ++bus)
      migrate_chain("bus_" + std::to_string(bus) + "_");
  }
}

void LoadSave::loadConvolutionIrs(SynthBase* synth, const json& convolution_irs) {
  for (auto& prefix_module : synth->getConvolutionReverbModules()) {
    vital::ConvolutionReverbModule* module = prefix_module.second;
    if (module == nullptr)
      continue;

    bool loaded = false;
    if (convolution_irs.is_object() && convolution_irs.count(prefix_module.first)) {
      try {
        loaded = module->irStateFromJson(convolution_irs[prefix_module.first]);
      }
      catch (const json::exception&) { }
    }
    if (!loaded && module->hasCustomIr())
      module->setDefaultIr();
  }
}

void LoadSave::loadWavetables(SynthBase* synth, const json& wavetables) {
  if (synth->getWavetableCreator(0) == nullptr || !wavetables.is_array())
    return;

  int i = 0;
  for (const json& wavetable : wavetables) {
    if (i >= vital::kNumOscillators)
      break;

    if (!wavetable.is_object()) {
      i++;
      continue;
    }

    WavetableCreator* wavetable_creator = synth->getWavetableCreator(i);
    try {
      // A slot that plays this very table and has it rendered keeps it: a
      // project's state arriving at a new instance, a preset's oscillators
      // left on the default table. Rendering it again changes nothing.
      if (synth->slotUsesWavetable(i) && !synth->isWavetableRenderPending(i) &&
          wavetable_creator->holdsState(wavetable)) {
        i++;
        continue;
      }
      // Controls are loaded already, so the slot's type decides whether the
      // table renders now or waits for the slot to play a wavetable. Taking
      // the state does not render it as well: that was every table twice.
      wavetable_creator->jsonToState(wavetable, false);
      synth->renderWavetable(i);
    }
    catch (const json::exception& error) {
      // The slot plays the default table, not whatever it held before.
      wavetable_creator->clear();
      wavetable_creator->loadDefaultCreator();
      synth->renderWavetable(i);
      writeErrorLog("Oscillator " + String(i + 1) + "'s wavetable did not load: " + error.what());
    }
    i++;
  }
}

void LoadSave::loadFilterTables(SynthBase* synth, const json& filter_tables) {
  synth->clearFilterTables();
  if (!filter_tables.is_object())
    return;
  for (auto it = filter_tables.begin(); it != filter_tables.end(); ++it) {
    if (!it.value().is_object())
      continue;
    WavetableCreator* creator = synth->getFilterTableCreator(it.key(), true);
    if (creator == nullptr)
      continue;
    try {
      creator->jsonToState(it.value());
      creator->render();
    }
    catch (const json::exception&) { }
  }
}

void LoadSave::loadLfos(SynthBase* synth, const json& lfos) {
  if (!lfos.is_array())
    return;

  int i = 0;
  for (const json& lfo : lfos) {
    if (i >= vital::kNumLfos)
      break;

    if (!lfo.is_object() || !LineGenerator::isValidJson(lfo)) {
      i++;
      continue;
    }

    LineGenerator* lfo_source = synth->getLfoSource(i);
    try {
      lfo_source->jsonToState(lfo);
      lfo_source->render();
    }
    catch (const json::exception&) { }
    i++;
  }
}

void LoadSave::loadSaveState(std::map<std::string, String>& state, const json& data) {
  if (data.count("preset_name") && data["preset_name"].is_string()) {
    std::string preset_name = data["preset_name"];
    state["preset_name"] = preset_name;
  }

  if (data.count("author") && data["author"].is_string()) {
    std::string author = data["author"];
    state["author"] = author;
  }

  if (data.count("comments") && data["comments"].is_string()) {
    std::string comments = data["comments"];
    state["comments"] = comments;
  }

  if (data.count("preset_style") && data["preset_style"].is_string()) {
    std::string style = data["preset_style"];
    state["style"] = style;
  }

  if (data.count("preset_tags")) {
    if (data["preset_tags"].is_string()) {
      std::string tags = data["preset_tags"];
      state["tags"] = tags;
    }
    else if (data["preset_tags"].is_array()) {
      StringArray tags;
      for (const auto& tag : data["preset_tags"]) {
        if (tag.is_string()) {
          std::string tag_text = tag;
          tags.add(String(tag_text).trim());
        }
      }
      state["tags"] = tags.joinIntoString(", ");
    }
  }

  for (int i = 0; i < vital::kNumMacros; ++i) {
    std::string key = "macro" + std::to_string(i + 1);
    if (data.count(key) && data[key].is_string()) {
      std::string name = data[key];
      state[key] = name;
    }
    else
      state[key] = "MACRO " + std::to_string(i + 1);
  }
}

void LoadSave::initSaveInfo(std::map<std::string, String>& save_info) {
  save_info["preset_name"] = "";
  save_info["author"] = "";
  save_info["comments"] = "";
  save_info["style"] = "";
  save_info["tags"] = "";

  for (int i = 0; i < vital::kNumMacros; ++i)
    save_info["macro" + std::to_string(i + 1)] = "MACRO " + std::to_string(i + 1);
}

json LoadSave::updateFromOldVersion(json state) {
  json settings = state["settings"];
  json modulations = settings["modulations"];
  // Reading a missing key through operator[] inserts null, and a null
  // "sample" written back below would later be moved onto oscillator 5's
  // sample, replacing it. Only a state that has one gets it written back.
  const bool has_sample = settings.count("sample") > 0;
  json sample = has_sample ? settings["sample"] : json();
  json wavetables = settings.count("wavetables") ? settings["wavetables"] : json();

  std::string version = state["synth_version"];

  if (compareVersionStrings(version, "0.2.0") < 0 || settings.count("sub_octave")) {
    int sub_waveform = settings["sub_waveform"];
    if (sub_waveform == 4)
      sub_waveform = 5;
    else if (sub_waveform == 5)
      sub_waveform = 4;
    settings["sub_waveform"] = sub_waveform;

    int sub_octave = settings["sub_octave"];
    settings["sub_transpose"] = vital::kNotesPerOctave * sub_octave;

    int osc_1_filter_routing = settings["osc_1_filter_routing"];
    int osc_2_filter_routing = settings["osc_2_filter_routing"];
    int sample_filter_routing = settings["sample_filter_routing"];
    int sub_filter_routing = settings["sub_filter_routing"];
    settings["filter_1_osc1_input"] = 1 - osc_1_filter_routing;
    settings["filter_1_osc2_input"] = 1 - osc_2_filter_routing;
    settings["filter_1_sample_input"] = 1 - sample_filter_routing;
    settings["filter_1_sub_input"] = 1 - sub_filter_routing;
    settings["filter_2_osc1_input"] = osc_1_filter_routing;
    settings["filter_2_osc2_input"] = osc_2_filter_routing;
    settings["filter_2_sample_input"] = sample_filter_routing;
    settings["filter_2_sub_input"] = sub_filter_routing;

    int filter_1_style = settings["filter_1_style"];
    if (filter_1_style == 2)
      filter_1_style = 3;
    else if (filter_1_style == 3)
      filter_1_style = 2;
    settings["filter_1_style"] = filter_1_style;

    int filter_2_style = settings["filter_2_style"];
    if (filter_2_style == 2)
      filter_2_style = 3;
    else if (filter_2_style == 3)
      filter_2_style = 2;
    settings["filter_2_style"] = filter_2_style;
  }

  if (compareVersionStrings(version, "0.2.1") < 0) {
    std::string env_start = "env_";

    for (int i = 0; i < vital::kNumEnvelopes; ++i) {
      std::string number = std::to_string(i + 1);
      std::string attack_string = env_start + number + "_attack";
      std::string decay_string = env_start + number + "_decay";
      std::string release_string = env_start + number + "_release";
      if (settings.count(attack_string) == 0)
        break;

      settings[attack_string] = std::pow(settings[attack_string], 1.0f / 1.5f);
      settings[decay_string] = std::pow(settings[decay_string], 1.0f / 1.5f);
      settings[release_string] = std::pow(settings[release_string], 1.0f / 1.5f);
    }

    if (settings.count("wave_tables"))
      settings["wavetables"] = settings["wave_tables"];
  }

  wavetables = settings["wavetables"];

  if (compareVersionStrings(version, "0.2.4") < 0) {
    int portamento_type = settings["portamento_type"];
    settings["portamento_force"] = std::max(0, portamento_type - 1);

    if (portamento_type == 0)
      settings["portamento_time"] = -10.0f;
  }

  if (compareVersionStrings(version, "0.2.5") < 0) {
    std::string env_start = "env_";

    for (int i = 0; i < vital::kNumEnvelopes; ++i) {
      std::string number = std::to_string(i + 1);
      std::string attack_string = env_start + number + "_attack";
      std::string decay_string = env_start + number + "_decay";
      std::string release_string = env_start + number + "_release";
      if (settings.count(attack_string) == 0)
        break;

      float adjust_power = 3.0f / 4.0f;
      settings[attack_string] = std::pow(settings[attack_string], adjust_power);
      settings[decay_string] = std::pow(settings[decay_string], adjust_power);
      settings[release_string] = std::pow(settings[release_string], adjust_power);
    }
  }

  if (compareVersionStrings(version, "0.2.6") < 0) {
    std::string lfo_start = "lfo_";

    for (int i = 0; i < vital::kNumLfos; ++i) {
      std::string number = std::to_string(i + 1);
      std::string fade_string = lfo_start + number + "_fade_time";
      std::string delay_string = lfo_start + number + "_delay_time";
      settings[fade_string] = 0.0f;
      settings[delay_string] = 0.0f;
    }
  }

  if (compareVersionStrings(version, "0.2.7") < 0) {
    static constexpr float adjustment = 0.70710678119f;
    float osc_1_level = settings["osc_1_level"];
    float osc_2_level = settings["osc_2_level"];
    float sub_level = settings["sub_level"];
    float sample_level = settings["sample_level"];
    osc_1_level = adjustment * osc_1_level * osc_1_level;
    osc_2_level = adjustment * osc_2_level * osc_2_level;
    sub_level = adjustment * sub_level * sub_level;
    sample_level = adjustment * sample_level * sample_level;

    settings["osc_1_level"] = sqrtf(osc_1_level);
    settings["osc_2_level"] = sqrtf(osc_2_level);
    settings["sub_level"] = sqrtf(sub_level);
    settings["sample_level"] = sqrtf(sample_level);
  }

  if (compareVersionStrings(version, "0.3.0") < 0) {
    float reverb_damping = settings["reverb_damping"];
    float reverb_feedback = settings["reverb_feedback"];
    settings["decay_time"] = (reverb_feedback - 0.8f) * 10.0f;
    settings["reverb_high_shelf_gain"] = -reverb_damping * 4.0f;
    settings["reverb_pre_high_cutoff"] = 128.0f;

    json new_modulations;
    for (json& modulation : modulations) {
      if (modulation["destination"] == "reverb_damping")
        modulation["destination"] = "reverb_high_shelf_gain";
      if (modulation["destination"] == "reverb_feedback")
        modulation["destination"] = "reverb_decay_time";

      new_modulations.push_back(modulation);
    }
    modulations = new_modulations;
  }

  if (compareVersionStrings(version, "0.3.1") < 0) {
    float sample_transpose = settings["sample_transpose"];
    float sample_keytrack = settings["sample_keytrack"];
    if (sample_keytrack)
      settings["sample_transpose"] = sample_transpose + 28.0f;
  }

  if (compareVersionStrings(version, "0.3.2") < 0) {
    float osc_1_transpose = settings["osc_1_transpose"];
    float osc_1_midi_track = settings["osc_1_midi_track"];
    if (osc_1_midi_track == 0.0f)
      settings["osc_1_transpose"] = osc_1_transpose - 48.0f;

    float osc_2_transpose = settings["osc_2_transpose"];
    float osc_2_midi_track = settings["osc_2_midi_track"];
    if (osc_2_midi_track == 0.0f)
      settings["osc_2_transpose"] = osc_2_transpose - 48.0f;
  }

  if (compareVersionStrings(version, "0.3.4") < 0) {
    static constexpr int kEffectsBeforeFilterFx = 8;

    float float_order = settings["effect_chain_order"];
    int effect_order[vital::constants::kNumReorderableEffects];
    int old_effect_order[kEffectsBeforeFilterFx];
    vital::utils::decodeFloatToOrder(old_effect_order, float_order, kEffectsBeforeFilterFx);
    for (int i = 0; i < kEffectsBeforeFilterFx; ++i) {
      effect_order[i] = old_effect_order[i];
      if (effect_order[i] >= vital::constants::kFilterFx)
        effect_order[i] += 1;
    }
    effect_order[kEffectsBeforeFilterFx] = vital::constants::kFilterFx;
    settings["effect_chain_order"] = vital::utils::encodeOrderToFloat(effect_order,
                                                                      vital::constants::kNumReorderableEffects);
  }

  if (compareVersionStrings(version, "0.3.5") < 0) {
    float osc_1_distortion_type = settings["osc_1_distortion_type"];
    float osc_2_distortion_type = settings["osc_2_distortion_type"];
    if (osc_1_distortion_type >= 10.0f)
      settings["osc_1_distortion_type"] = osc_1_distortion_type + 1.0f;
    if (osc_2_distortion_type >= 10.0f)
      settings["osc_2_distortion_type"] = osc_2_distortion_type + 1.0f;
  }

  if (compareVersionStrings(version, "0.3.6") < 0) {
    std::string lfo_start = "lfo_";

    for (int i = 0; i < vital::kNumLfos; ++i) {
      std::string sync_type_string = lfo_start + std::to_string(i + 1) + "_sync_type";
      if (settings.count(sync_type_string)) {
        float value = settings[sync_type_string];
        if (value >= 2.0f)
          settings[sync_type_string] = value - 1.0f;
      }
    }
  }

  if (compareVersionStrings(version, "0.3.7") < 0) {
    convertBufferToPcm(sample, "samples");
    convertBufferToPcm(sample, "samples_stereo");
  }

  if (compareVersionStrings(version, "0.4.1") < 0) {
    bool update = false;
    json new_modulations;
    for (json& modulation : modulations) {
      if (modulation["source"] == "perlin") {
        update = true;
        modulation["source"] = "random_1";
      }

      new_modulations.push_back(modulation);
    }

    if (update) {
      modulations = new_modulations;
      settings["random_1_sync"] = 0.0f;
      settings["random_1_frequency"] = 1.65149612947f;
      settings["random_1_stereo"] = 1.0f;
    }
  }

  if (compareVersionStrings(version, "0.4.3") < 0) {
    float osc_1_distortion_type = settings["osc_1_distortion_type"];
    float osc_1_distortion_amount = settings["osc_1_distortion_amount"];
    if (osc_1_distortion_type == vital::SynthOscillator::kFormant) {
      settings["osc_1_distortion_amount"] = 0.5f + 0.5f * osc_1_distortion_amount;

      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "osc_1_distortion_amount") {
          std::string amount_string = "modulation_" + std::to_string(index) + "_amount";
          float last_amount = settings[amount_string];
          settings[amount_string] = 0.5f * last_amount;
        }

        index++;
      }
    }

    float osc_2_distortion_type = settings["osc_2_distortion_type"];
    float osc_2_distortion_amount = settings["osc_2_distortion_amount"];
    if (osc_2_distortion_type == vital::SynthOscillator::kFormant) {
      settings["osc_2_distortion_amount"] = 0.5f + 0.5f * osc_2_distortion_amount;

      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "osc_2_distortion_amount") {
          std::string amount_string = "modulation_" + std::to_string(index) + "_amount";
          float last_amount = settings[amount_string];
          settings[amount_string] = 0.5f * last_amount;
        }

        index++;
      }
    }
  }

  if (compareVersionStrings(version, "0.4.4") < 0) {
    float osc_1_distortion_type = settings["osc_1_distortion_type"];
    float osc_1_distortion_amount = settings["osc_1_distortion_amount"];
    if (osc_1_distortion_type == vital::SynthOscillator::kSync) {
      settings["osc_1_distortion_amount"] = 0.5f + 0.5f * osc_1_distortion_amount;

      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "osc_1_distortion_amount") {
          std::string amount_string = "modulation_" + std::to_string(index) + "_amount";
          float last_amount = settings[amount_string];
          settings[amount_string] = 0.5f * last_amount;
        }

        index++;
      }
    }

    float osc_2_distortion_type = settings["osc_2_distortion_type"];
    float osc_2_distortion_amount = settings["osc_2_distortion_amount"];
    if (osc_2_distortion_type == vital::SynthOscillator::kSync) {
      settings["osc_2_distortion_amount"] = 0.5f + 0.5f * osc_2_distortion_amount;

      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "osc_2_distortion_amount") {
          std::string amount_string = "modulation_" + std::to_string(index) + "_amount";
          float last_amount = settings[amount_string];
          settings[amount_string] = 0.5f * last_amount;
        }

        index++;
      }
    }
  }

  if (compareVersionStrings(version, "0.4.5") < 0) {
    float compressor_low_band = settings["compressor_low_band"];
    float compressor_high_band = settings["compressor_high_band"];
    if (compressor_low_band && compressor_high_band)
      settings["compressor_enabled_bands"] = 0;
    else if (compressor_low_band)
      settings["compressor_enabled_bands"] = 1;
    else if (compressor_high_band)
      settings["compressor_enabled_bands"] = 2;
    else
      settings["compressor_enabled_bands"] = 3;
  }

  if (compareVersionStrings(version, "0.4.7") < 0 && settings.count("osc_1_distortion_type")) {
    static const int kRemapResolution = 32;

    float osc_1_distortion_type = settings["osc_1_distortion_type"];
    if (osc_1_distortion_type)
      settings["osc_1_distortion_type"] = osc_1_distortion_type - 1.0f;

    float osc_2_distortion_type = settings["osc_2_distortion_type"];
    if (osc_2_distortion_type)
      settings["osc_2_distortion_type"] = osc_2_distortion_type - 1.0f;

    if (osc_1_distortion_type == 1.0f)
      settings["osc_1_spectral_morph_type"] = vital::SynthOscillator::kLowPass;

    if (osc_2_distortion_type == 1.0f)
      settings["osc_2_spectral_morph_type"] = vital::SynthOscillator::kLowPass;

    json new_modulations;
    for (json& modulation : modulations) {
      if (osc_1_distortion_type == 1.0f && modulation["destination"] == "osc_1_distortion_amount")
        modulation["destination"] = "osc_1_spectral_morph_amount";
      else if (osc_2_distortion_type == 1.0f && modulation["destination"] == "osc_2_distortion_amount")
        modulation["destination"] = "osc_2_spectral_morph_amount";

      new_modulations.push_back(modulation);
    }

    osc_1_distortion_type = settings["osc_1_distortion_type"];
    osc_2_distortion_type = settings["osc_2_distortion_type"];
    if (osc_1_distortion_type == 7 || osc_1_distortion_type == 8 || osc_1_distortion_type == 9) {
      float original_fm_amount = settings["osc_1_distortion_amount"];
      float new_fm_amount = std::pow(original_fm_amount, 1.0f / 2.0f);
      settings["osc_1_distortion_amount"] = new_fm_amount;

      int index = 1;
      for (json& modulation : new_modulations) {
        if (modulation["destination"] == "osc_1_distortion_amount") {
          std::string number = std::to_string(index);
          std::string amount_string = "modulation_" + number + "_amount";
          float last_amount = settings[amount_string];
          if (last_amount == 0.0f)
            continue;

          bool bipolar = settings["modulation_" + number + "_bipolar"] != 0.0f;
          float min = std::min(original_fm_amount, original_fm_amount + last_amount);
          float max = std::max(original_fm_amount, original_fm_amount + last_amount);

          if (bipolar) {
            min = std::min(original_fm_amount + last_amount * 0.5f, original_fm_amount - last_amount * 0.5f);
            max = std::max(original_fm_amount + last_amount * 0.5f, original_fm_amount - last_amount * 0.5f);
          }

          float min_target = std::pow(min, 1.0f / 2.0f);
          float max_target = std::pow(max, 1.0f / 2.0f);
          float new_amount = max_target - min_target;
          if (bipolar)
            new_amount = 2.0f * std::max(new_fm_amount - min_target, max_target - new_fm_amount);
          settings[amount_string] = new_amount;

          LineGenerator scale;
          scale.initLinear();
          scale.setNumPoints(kRemapResolution);
          for (int i = 0; i < kRemapResolution; ++i) {
            float t = i / (kRemapResolution - 1.0f);
            float old_value = vital::utils::interpolate(min, max, t);
            float adjusted_old_value = std::pow(old_value, 1.0f / 2.0f);
            float y = 1.0f - (adjusted_old_value - min_target) / new_amount;
            scale.setPoint(i, std::pair<float, float>(t, y));
          }
          modulation["line_mapping"] = scale.stateToJson();
        }
        index++;
      }
    }

    if (osc_2_distortion_type == 7 || osc_2_distortion_type == 8 || osc_2_distortion_type == 9) {
      float original_fm_amount = settings["osc_2_distortion_amount"];
      float new_fm_amount = std::pow(original_fm_amount, 1.0f / 2.0f);
      settings["osc_2_distortion_amount"] = new_fm_amount;

      int index = 1;
      for (json& modulation : new_modulations) {
        if (modulation["destination"] == "osc_2_distortion_amount") {
          std::string number = std::to_string(index);
          std::string amount_string = "modulation_" + number + "_amount";
          float last_amount = settings[amount_string];
          if (last_amount == 0.0f)
            continue;

          bool bipolar = settings["modulation_" + number + "_bipolar"] != 0.0f;
          float min = std::min(original_fm_amount, original_fm_amount + last_amount);
          float max = std::max(original_fm_amount, original_fm_amount + last_amount);

          if (bipolar) {
            min = std::min(original_fm_amount + last_amount * 0.5f, original_fm_amount - last_amount * 0.5f);
            max = std::max(original_fm_amount + last_amount * 0.5f, original_fm_amount - last_amount * 0.5f);
          }

          float min_target = std::pow(min, 1.0f / 2.0f);
          float max_target = std::pow(max, 1.0f / 2.0f);
          float new_amount = max_target - min_target;
          if (bipolar)
            new_amount = 2.0f * std::max(new_fm_amount - min_target, max_target - new_fm_amount);
          settings[amount_string] = new_amount;

          LineGenerator scale;
          scale.initLinear();
          scale.setNumPoints(kRemapResolution);
          for (int i = 0; i < kRemapResolution; ++i) {
            float t = i / (kRemapResolution - 1.0f);
            float old_value = vital::utils::interpolate(min, max, t);
            float adjusted_old_value = std::pow(old_value, 1.0f / 2.0f);
            float y = 1.0f - (adjusted_old_value - min_target) / new_amount;
            scale.setPoint(i, std::pair<float, float>(t, y));
          }
          modulation["line_mapping"] = scale.stateToJson();
        }
        index++;
      }
    }

    modulations = new_modulations;
  }

  if (compareVersionStrings(version, "0.5.0") < 0 && settings.count("sub_on")) {
    settings["osc_3_on"] = settings["sub_on"];
    settings["osc_3_level"] = settings["sub_level"];
    settings["osc_3_pan"] = settings["sub_pan"];
    settings["osc_3_transpose"] = settings["sub_transpose"];

    if (settings.count("sub_transpose_quantize"))
      settings["osc_3_transpose_quantize"] = settings["sub_transpose_quantize"];

    settings["osc_3_tune"] = settings["sub_tune"];
    settings["osc_3_phase"] = 0.25f;
    settings["osc_3_random_phase"] = 0.0f;
    
    float sub_waveform = settings["sub_waveform"];
    settings["osc_3_wave_frame"] = sub_waveform * 257.0f / 6.0f;

    float sub_filter1 = settings["filter_1_sub_input"];
    float sub_filter2 = settings["filter_2_sub_input"];
    float sub_direct_out = settings["sub_direct_out"];
    if (sub_direct_out)
      settings["osc_3_destination"] = 4.0f;
    else if (sub_filter1 && sub_filter2)
      settings["osc_3_destination"] = 2.0f;
    else if (sub_filter2)
      settings["osc_3_destination"] = 1.0f;
    else if (sub_filter1)
      settings["osc_3_destination"] = 0.0f;
    else
      settings["osc_3_destination"] = 3.0f;

    float osc1_filter1 = settings["filter_1_osc1_input"];
    float osc1_filter2 = settings["filter_2_osc1_input"];
    if (osc1_filter1 && osc1_filter2)
      settings["osc_1_destination"] = 2.0f;
    else if (osc1_filter2)
      settings["osc_1_destination"] = 1.0f;
    else if (osc1_filter1)
      settings["osc_1_destination"] = 0.0f;
    else
      settings["osc_1_destination"] = 3.0f;

    float osc2_filter1 = settings["filter_1_osc2_input"];
    float osc2_filter2 = settings["filter_2_osc2_input"];
    if (osc2_filter1 && osc2_filter2)
      settings["osc_2_destination"] = 2.0f;
    else if (osc2_filter2)
      settings["osc_2_destination"] = 1.0f;
    else if (osc2_filter1)
      settings["osc_2_destination"] = 0.0f;
    else
      settings["osc_2_destination"] = 3.0f;

    float sample_filter1 = settings["filter_1_sample_input"];
    float sample_filter2 = settings["filter_2_sample_input"];
    if (sample_filter1 && sample_filter2)
      settings["sample_destination"] = 2.0f;
    else if (sample_filter2)
      settings["sample_destination"] = 1.0f;
    else if (sample_filter1)
      settings["sample_destination"] = 0.0f;
    else
      settings["sample_destination"] = 3.0f;

    vital::Wavetable wavetable(vital::kNumOscillatorWaveFrames);
    WavetableCreator wavetable_creator(&wavetable);
    wavetable_creator.initPredefinedWaves();
    wavetable_creator.setName("Sub");

    json new_wavetables;
    for (int i = (int)wavetables.size() - 1; i >= 0; --i)
      new_wavetables.push_back(wavetables[i]);

    new_wavetables.push_back(wavetable_creator.stateToJson());
    settings["wavetables"] = new_wavetables;

    json new_modulations;
    for (json& modulation : modulations) {
      if (modulation["destination"] == "sub_transpose")
        modulation["destination"] = "osc_3_transpose";
      else if (modulation["destination"] == "sub_tune")
        modulation["destination"] = "osc_3_tune";
      else if (modulation["destination"] == "sub_level")
        modulation["destination"] = "osc_3_level";
      else if (modulation["destination"] == "sub_pan")
        modulation["destination"] = "osc_3_pan";

      new_modulations.push_back(modulation);
    }

    modulations = new_modulations;
  }

  if (compareVersionStrings(version, "0.5.5") < 0) {
    float flanger_tempo = settings["flanger_tempo"];
    settings["flanger_tempo"] = flanger_tempo + 1.0f;

    float phaser_tempo = settings["phaser_tempo"];
    settings["phaser_tempo"] = phaser_tempo + 1.0f;

    float chorus_tempo = settings["chorus_tempo"];
    settings["chorus_tempo"] = chorus_tempo + 1.0f;

    float delay_tempo = settings["delay_tempo"];
    settings["delay_tempo"] = delay_tempo + 1.0f;

    std::string lfo_start = "lfo_";
    for (int i = 0; i < vital::kNumLfos; ++i) {
      std::string tempo_string = lfo_start + std::to_string(i + 1) + "_tempo";
      if (settings.count(tempo_string)) {
        float tempo = settings[tempo_string];
        settings[tempo_string] = tempo + 1.0f;
      }
    }

    std::string random_start = "random_";
    for (int i = 0; i < vital::kNumRandomLfos; ++i) {
      std::string tempo_string = random_start + std::to_string(i + 1) + "_tempo";
      if (settings.count(tempo_string)) {
        float tempo = settings[tempo_string];
        settings[tempo_string] = tempo + 1.0f;
      }
    }
  }

  if (compareVersionStrings(version, "0.5.7") < 0) {
    settings["delay_aux_sync"] = settings["delay_sync"];
    settings["delay_aux_frequency"] = settings["delay_frequency"];
    settings["delay_aux_tempo"] = settings["delay_tempo"];

    float style = settings["delay_style"];
    if (style)
      settings["delay_style"] = style + 1.0f;
  }

  if (compareVersionStrings(version, "0.5.8") < 0)
    settings["chorus_damping"] = 1.0f;

  if (compareVersionStrings(version, "0.6.5") < 0) {
    settings["stereo_mode"] = 1.0f;
    float routing = settings["stereo_routing"];
    routing *= 0.125f;
    if (routing < 0.0f)
      settings["stereo_routing"] = 1.0f - routing;
    else
      settings["stereo_routing"] = routing;
  }

  if (compareVersionStrings(version, "0.6.6") < 0) {
    float stereo_mode = settings["stereo_mode"];
    float routing = settings["stereo_routing"];
    if (stereo_mode == 0.0f)
      settings["stereo_routing"] = 1.0f - routing;
  }

  if (compareVersionStrings(version, "0.6.7") < 0) {
    float chorus_damping = settings["chorus_damping"];
    settings["chorus_cutoff"] = 20.0f;
    settings["chorus_spread"] = chorus_damping;

    json new_modulations;
    for (json& modulation : modulations) {
      if (modulation["destination"] == "chorus_damping")
        modulation["destination"] = "chorus_spread";

      new_modulations.push_back(modulation);
    }
    modulations = new_modulations;
  }

  if (compareVersionStrings(version, "0.7.1") < 0) {
    float osc_1_spectral_morph_type = 0.0f;
    if (settings.count("osc_1_spectral_morph_type"))
      osc_1_spectral_morph_type = settings["osc_1_spectral_morph_type"];

    float osc_2_spectral_morph_type = 0.0f;
    if (settings.count("osc_2_spectral_morph_type"))
      osc_2_spectral_morph_type = settings["osc_2_spectral_morph_type"];

    if (osc_1_spectral_morph_type == 9.0f) {
      float osc_1_spectral_morph_amount = settings["osc_1_spectral_morph_amount"];
      settings["osc_1_spectral_morph_amount"] = -0.5f * osc_1_spectral_morph_amount + 0.5f;

      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "osc_1_spectral_morph_amount") {
          std::string name = "modulation_" + std::to_string(index) + "_amount";
          float modulation_amount = settings[name];
          settings[name] = modulation_amount * -0.5f;
        }

        index++;
      }
    }
    if (osc_2_spectral_morph_type == 9.0f) {
      float osc_2_spectral_morph_amount = settings["osc_2_spectral_morph_amount"];
      settings["osc_2_spectral_morph_amount"] = -0.5f * osc_2_spectral_morph_amount + 0.5f;

      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "osc_2_spectral_morph_amount") {
          std::string name = "modulation_" + std::to_string(index) + "_amount";
          float modulation_amount = settings[name];
          settings[name] = modulation_amount * -0.5f;
        }

        index++;
      }
    }
  }

  if (compareVersionStrings(version, "0.7.5") < 0) {
    static constexpr float kFlangerCenterMultiply = 48.0f / 128.0f;
    static constexpr float kFlangerCenterOffset = 53.69f;
    static constexpr float kPhaserCenterMultiply = 48.0f / 128.0f;

    if (settings.count("flanger_center")) {
      float flanger_center = settings["flanger_center"];
      settings["flanger_center"] = flanger_center + kFlangerCenterOffset;
    }

    int index = 1;
    for (json& modulation : modulations) {
      if (modulation["destination"] == "flanger_center") {
        std::string name = "modulation_" + std::to_string(index) + "_amount";
        float modulation_amount = settings[name];
        settings[name] = modulation_amount * kFlangerCenterMultiply;
      }
      if (modulation["destination"] == "phaser_center") {
        std::string name = "modulation_" + std::to_string(index) + "_amount";
        float modulation_amount = settings[name];
        settings[name] = modulation_amount * kPhaserCenterMultiply;
      }

      index++;
    }
  }

  if (compareVersionStrings(version, "0.7.6") < 0) {
    int filter_1_model = settings["filter_1_model"];
    int filter_2_model = settings["filter_2_model"];

    if (filter_1_model == 6) {
      int filter_1_style = settings["filter_1_style"];
      if (filter_1_style == 1)
        settings["filter_1_style"] = 3;
    }

    if (filter_2_model == 6) {
      int filter_2_style = settings["filter_2_style"];
      if (filter_2_style == 1)
        settings["filter_2_style"] = 3;
    }

    if (settings.count("filter_fx_model")) {
      int filter_fx_model = settings["filter_fx_model"];
      if (filter_fx_model == 6) {
        int filter_fx_style = settings["filter_fx_style"];
        if (filter_fx_style == 1)
          settings["filter_fx_style"] = 3;
      }
    }
  }

  if (compareVersionStrings(version, "0.7.6") < 0) {
    if (settings.count("osc_1_spectral_morph_type")) {
      float osc_1_spectral_morph_type = settings["osc_1_spectral_morph_type"];
      if (osc_1_spectral_morph_type == 10.0f)
        settings["osc_1_spectral_morph_type"] = 7.0f;
    }

    if (settings.count("osc_2_spectral_morph_type")) {
      float osc_2_spectral_morph_type = settings["osc_2_spectral_morph_type"];
      if (osc_2_spectral_morph_type == 10.0f)
        settings["osc_2_spectral_morph_type"] = 7.0f;
    }
    
    if (settings.count("osc_3_spectral_morph_type")) {
      float osc_3_spectral_morph_type = settings["osc_3_spectral_morph_type"];
      if (osc_3_spectral_morph_type == 10.0f)
        settings["osc_3_spectral_morph_type"] = 7.0f;
    }
  }

  if (compareVersionStrings(version, "0.8.1") < 0) {
    for (int i = 0; i < vital::kNumLfos; ++i) {
      std::string name = "lfo_" + std::to_string(i) + "_smooth_mode";
      settings[name] = 0.0f;
    }
  }

  if (compareVersionStrings(version, "0.9.0") < 0) {
    float filter_1_model = settings["filter_1_model"];
    if (filter_1_model == 4) {
      settings["filter_1_blend"] = 0.0f;
      settings["filter_1_style"] = 0.0f;
      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "filter_1_blend") {
          std::string name = "modulation_" + std::to_string(index) + "_amount";
          settings[name] = 0.0f;
        }

        index++;
      }
    }

    float filter_2_model = settings["filter_2_model"];
    if (filter_2_model == 4) {
      settings["filter_2_blend"] = 0.0f;
      settings["filter_2_style"] = 0.0f;
      int index = 1;
      for (json& modulation : modulations) {
        if (modulation["destination"] == "filter_2_blend") {
          std::string name = "modulation_" + std::to_string(index) + "_amount";
          settings[name] = 0.0f;
        }

        index++;
      }
    }
  }

  if (compareVersionStrings(version, "1.0.8") < 0) {
    for (int i = 0; i < 3; ++i)
      shiftOldDirectEffectDestination(settings, "osc_" + std::to_string(i + 1) + "_destination");
    shiftOldDirectEffectDestination(settings, "sample_destination");
  }

  migrateVitalSourceDestinationLayout(settings);

  settings["modulations"] = modulations;
  if (has_sample)
    settings["sample"] = sample;
  state["settings"] = settings;
  return state;
}

bool LoadSave::jsonToState(SynthBase* synth, std::map<std::string, String>& save_info, json data) {
  if (!data.is_object() || !data.count("settings") || !data["settings"].is_object())
    return false;

  const bool has_version = data.count("synth_version") && data["synth_version"].is_string();
  String version = has_version ? safeVersionString(data) : String(ProjectInfo::versionString);
  data["synth_version"] = version.toStdString();

  // Behaviour version 2 is the sample-accurate modulation engine. Older
  // presets are intentionally migrated to the corrected clock/event rules;
  // subsequent saves persist this marker instead of silently changing again.
  // Version 3 is Destroy's new Drive and Level defaults
  // (migrateDestroyDefaults). Version 4 is the Trance gate's Ramp up shape
  // rising from silence (migrateTranceGateRampUp).
  int engine_behavior_version = 1;
  if (data.count("engine_behavior_version") && data["engine_behavior_version"].is_number_integer())
    engine_behavior_version = data["engine_behavior_version"].get<int>();
  if (engine_behavior_version < kEngineBehaviorVersion)
    data["engine_behavior_version"] = kEngineBehaviorVersion;
  
  int compare_versions = compareVersionStrings(version, ProjectInfo::versionString);
  if ((has_version && compare_versions < 0) || data["settings"].count("sub_octave"))
    data = updateFromOldVersion(std::move(data));
  
  // The settings hold every control (tens of thousands of entries): move
  // them out rather than copy.
  json settings = jsonHasObject(data, "settings") ? std::move(data["settings"]) : json::object();
  json modulations = arrayFieldOrEmpty(settings, "modulations");
  migrateFixedSourcesToSlots(settings, modulations);
  migrateSlotTypeLevels(settings, modulations);
  migrateAnalogAging(settings);
  migrateSourceDestinations(settings);
  if (engine_behavior_version < 3)
    migrateDestroyDefaults(settings);
  if (engine_behavior_version < 4)
    migrateTranceGateRampUp(settings);
  json wavetables = arrayFieldOrEmpty(settings, "wavetables");
  json lfos = arrayFieldOrEmpty(settings, "lfos");

  migrateLegacyEffectChains(settings, modulations);

  loadControls(synth, settings);
  // Routes plug into the controls of each oscillator's type, so build the
  // types the state selects before reading them. Clear the routes first: they
  // belong to the state being replaced.
  synth->clearModulations();
  synth->prepareSourceEngines();
  loadModulations(synth, modulations);
  loadSlotSamples(synth, settings);
  loadSlotInstruments(synth, settings);
  loadSlotSpeech(synth, settings);
  loadSlotStringBodies(synth, settings);
  loadConvolutionIrs(synth, objectFieldOrEmpty(settings, "convolution_irs"));
  loadWavetables(synth, wavetables);
  loadFilterTables(synth, objectFieldOrEmpty(settings, "filter_tables"));
  loadLfos(synth, lfos);
  loadSaveState(save_info, data);
  synth->checkOversampling();
  synth->clearPendingGuiUpdates();
  
  return true;
}

namespace {
  // Preset metadata reads work on plain and container presets alike, from
  // regular files only: a pipe named like a preset would block the open.
  std::unique_ptr<InputStream> openPresetStream(const File& file) {
    if (!LoadSave::isRegularFile(file))
      return nullptr;
    if (vital::multisample::container::isContainer(file)) {
      std::string text;
      if (!vital::multisample::container::readPresetText(file, text, 65536))
        return nullptr;
      return std::make_unique<MemoryInputStream>(text.data(), text.size(), true);
    }
    auto stream = std::make_unique<FileInputStream>(file);
    if (!stream->openedOk())
      return nullptr;
    return stream;
  }

  // The whole text of a preset whose metadata its first bytes don't give,
  // which Atlas and Vital never write; none over kMaxContentFileBytes.
  std::string loadMetadataFallbackText(const File& file) {
    static constexpr int64 kMaxBytes = LoadSave::kMaxContentFileBytes;
    std::string text;
    if (!vital::multisample::container::readPresetText(file, text, kMaxBytes + 1) ||
        static_cast<int64>(text.size()) > kMaxBytes)
      return {};
    return text;
  }
}

json LoadSave::parseJsonText(const std::string& text, bool allow_exceptions) {
  if (!atlas::json_scan::withinLimits(text)) {
    if (allow_exceptions)
      throw json::parse_error::create(101, 0, "JSON nested too deeply or holding too many values");
    return json(json::value_t::discarded);
  }
  return json::parse(text, nullptr, allow_exceptions);
}

// Reads a regular file's bytes, at most max_bytes of them; false when it is
// anything else (a link to a device or pipe) or holds more. Off Windows the
// open file says what it is, so a link swapped in between changes nothing.
bool LoadSave::readFileBytes(const File& file, int64 max_bytes, std::string& text) {
  static constexpr size_t kChunk = 64 * 1024;
  text.clear();
  if (max_bytes <= 0)
    return false;
  const size_t limit = static_cast<size_t>(max_bytes);
  // One byte past the limit says the file is larger.
  auto nextRead = [&] { return std::min(kChunk, limit + 1 - text.size()); };
#if JUCE_WINDOWS
  if (!isRegularFile(file))
    return false;
  FileInputStream stream(file);
  if (!stream.openedOk())
    return false;
  text.reserve(static_cast<size_t>(std::min<int64>(std::max<int64>(stream.getTotalLength(), 0),
                                                   static_cast<int64>(limit))) + 1);
  for (;;) {
    const size_t used = text.size();
    const size_t wanted = nextRead();
    text.resize(used + wanted);
    const int read = stream.read(text.data() + used, static_cast<int>(wanted));
    text.resize(used + static_cast<size_t>(std::max(read, 0)));
    if (read <= 0)
      break;
    if (text.size() > limit)
      return false;
  }
  return true;
#else
  const int descriptor = ::open(file.getFullPathName().toRawUTF8(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (descriptor < 0)
    return false;
  struct stat info {};
  bool ok = ::fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode);
  if (ok)
    text.reserve(std::min(static_cast<size_t>(std::max<off_t>(info.st_size, 0)), limit) + 1);
  while (ok) {
    const size_t used = text.size();
    const size_t wanted = nextRead();
    text.resize(used + wanted);
    const ssize_t read = ::read(descriptor, text.data() + used, wanted);
    if (read < 0 && errno == EINTR) {
      text.resize(used);
      continue;
    }
    text.resize(used + static_cast<size_t>(std::max<ssize_t>(read, 0)));
    if (read < 0)
      ok = false;
    else if (read == 0)
      break;
    else if (text.size() > limit)
      ok = false;
  }
  ::close(descriptor);
  return ok;
#endif
}

json LoadSave::readJsonFile(const File& file, int64 max_bytes, bool allow_exceptions) {
  std::string text;
  if (!readFileBytes(file, max_bytes, text)) {
    if (allow_exceptions)
      throw json::parse_error::create(101, 0, "JSON file missing, unreadable or too large");
    return json(json::value_t::discarded);
  }
  // Editors on Windows may start UTF-8 text with a byte order mark.
  if (text.compare(0, 3, "\xEF\xBB\xBF") == 0)
    text.erase(0, 3);
  return parseJsonText(text, allow_exceptions);
}

namespace {
  // Preset files come from shared banks and downloads, so their bytes reach a
  // juce::String only once the JSON parser has checked them: JUCE sizes a
  // String by bytes and writes each invalid UTF-8 byte as three.

  // Decodes the JSON string whose opening quote is text[quote]. False when it
  // ends past the text or is not valid UTF-8.
  bool readJsonString(const std::string& text, size_t quote, String& result) {
    if (quote >= text.size() || text[quote] != '"')
      return false;
    const size_t end = atlas::json_scan::stringEnd(text, quote);
    if (end == std::string::npos)
      return false;
    const json value = json::parse(text.substr(quote, end - quote + 1), nullptr, false);
    if (!value.is_string())
      return false;
    result = String::fromUTF8(value.get_ref<const std::string&>().c_str());
    return true;
  }

  // Where the value of the first "key" in text starts, or npos.
  size_t jsonValueStart(const std::string& text, const std::string& key) {
    static constexpr const char* kWhitespace = " \t\r\n";
    const std::string quoted_key = "\"" + key + "\"";
    const size_t key_index = text.find(quoted_key);
    if (key_index == std::string::npos)
      return std::string::npos;
    const size_t colon = text.find_first_not_of(kWhitespace, key_index + quoted_key.size());
    if (colon == std::string::npos || text[colon] != ':')
      return std::string::npos;
    return text.find_first_not_of(kWhitespace, colon + 1);
  }

  // The string value of the first "key" in text, or empty.
  String jsonStringField(const std::string& text, const std::string& key) {
    String result;
    if (!readJsonString(text, jsonValueStart(text, key), result))
      return {};
    return result;
  }

  // The first bytes of a preset, where its metadata keys are: they sort before
  // "settings".
  std::string readPresetHead(InputStream& stream, int size) {
    MemoryBlock block;
    stream.readIntoMemoryBlock(block, size);
    return { static_cast<const char*>(block.getData()), block.getSize() };
  }
}

String LoadSave::getAuthorFromFile(const File& file) {
  // Atlas and Vital write the author first, so most presets answer from their
  // first bytes without being parsed whole.
  static constexpr int kHeadSize = 1024;
  static constexpr int kMinSize = 60;
  std::unique_ptr<InputStream> stream = openPresetStream(file);
  if (stream == nullptr || stream->getTotalLength() < kMinSize)
    return "";

  static const std::string kAuthorPrefix = "{\"author\":\"";
  const std::string head = readPresetHead(*stream, kHeadSize);
  String author;
  if (head.compare(0, kAuthorPrefix.size(), kAuthorPrefix) == 0 &&
      readJsonString(head, kAuthorPrefix.size() - 1, author))
    return author;

  // The parser rejects text that is not valid UTF-8.
  try {
    return getAuthor(parseJsonText(loadMetadataFallbackText(file)));
  }
  catch (const json::exception&) {
    return "";
  }
}

String LoadSave::getStyleFromFile(const File& file) {
  static constexpr int kMinSize = 5000;
  std::unique_ptr<InputStream> stream = openPresetStream(file);
  if (stream == nullptr || stream->getTotalLength() < kMinSize)
    return "";
  return jsonStringField(readPresetHead(*stream, kMinSize), "preset_style");
}

String LoadSave::getTagsFromFile(const File& file) {
  static constexpr int kMetadataScanSize = 16384;
  std::unique_ptr<InputStream> stream = openPresetStream(file);
  if (stream == nullptr)
    return "";

  const std::string text = readPresetHead(*stream, kMetadataScanSize);
  const size_t value_start = jsonValueStart(text, "preset_tags");
  if (value_start == std::string::npos)
    return "";
  if (text[value_start] == '"')
    return jsonStringField(text, "preset_tags");
  if (text[value_start] != '[')
    return "";

  // The array ends at the first closing bracket outside a string.
  size_t value_end = value_start + 1;
  while (value_end < text.size() && text[value_end] != ']') {
    if (text[value_end] == '"' && (value_end = atlas::json_scan::stringEnd(text, value_end)) == std::string::npos)
      return "";
    ++value_end;
  }
  if (value_end >= text.size())
    return "";

  const json values = parseJsonText(text.substr(value_start, value_end - value_start + 1));
  if (!values.is_array())
    return "";
  StringArray tags;
  for (const json& value : values) {
    if (!value.is_string())
      continue;
    const String tag = String::fromUTF8(value.get_ref<const std::string&>().c_str()).trim();
    if (tag.isNotEmpty())
      tags.add(tag);
  }
  return tags.joinIntoString(", ");
}

String LoadSave::getPresetNameFromFile(const File& file) {
  return getPresetStringField(file, "preset_name");
}

String LoadSave::getPresetStringField(const File& file, const std::string& key) {
  static constexpr int kHeadSize = 65536;
  std::unique_ptr<InputStream> stream = openPresetStream(file);
  if (stream == nullptr)
    return "";

  const std::string head = readPresetHead(*stream, kHeadSize);
  const size_t settings = head.find("\"settings\"");
  const size_t value_start = jsonValueStart(head, key);
  if (value_start != std::string::npos && (settings == std::string::npos || value_start < settings)) {
    String value;
    // A value that isn't a string answers too; an unfinished or invalid one
    // is left to the parser.
    if (head[value_start] != '"' || readJsonString(head, value_start, value))
      return value;
  }
  else if (settings != std::string::npos) {
    // Sorted keys: none before "settings" means the preset has none.
    return "";
  }

  try {
    const json data = parseJsonText(loadMetadataFallbackText(file));
    if (data.is_object() && data.count(key) && data[key].is_string())
      return String::fromUTF8(data[key].get_ref<const std::string&>().c_str());
  }
  catch (const json::exception&) { }
  return "";
}

std::string LoadSave::getAuthor(json data) {
  if (data.count("author"))
    return data["author"];
  return "";
}

std::string LoadSave::getLicense(json data) {
  if (data.count("license"))
    return data["license"];
  return "";
}

namespace {
  File& configFileOverride() {
    static File file;
    return file;
  }

  // The last config read, kept while the file on disk is unchanged. The editor
  // reads settings (such as hz_frequency) for every readout it refreshes, and
  // parsing the file each time cost a large share of the idle editor's CPU.
  struct ConfigCache {
    std::mutex mutex;
    bool valid = false;
    File file;
    Time modified;
    int64 size = -1;
    json data;
  };

  ConfigCache& configCache() {
    static ConfigCache cache;
    return cache;
  }

  void makeStringsUtf8(json& value) {
    if (value.is_string()) {
      const std::string& text = value.get_ref<const std::string&>();
      if (!vital::text::isValidUtf8(text))
        value = vital::text::utf8FromLegacyText(text);
    }
    else if (value.is_array()) {
      for (json& item : value)
        makeStringsUtf8(item);
    }
    else if (value.is_object()) {
      json fixed = json::object();
      for (auto it = value.begin(); it != value.end(); ++it) {
        json item = std::move(it.value());
        makeStringsUtf8(item);
        fixed[vital::text::utf8FromLegacyText(it.key())] = std::move(item);
      }
      value = std::move(fixed);
    }
  }
} // namespace

std::string LoadSave::dumpState(json& data) {
  try {
    return data.dump();
  }
  catch (const json::exception&) {
    makeStringsUtf8(data);
    return data.dump();
  }
}

void LoadSave::setConfigFileForTesting(const File& file) {
  configFileOverride() = file;
}

namespace {
  File& favoritesFileOverride() {
    static File file;
    return file;
  }
}

void LoadSave::setFavoritesFileForTesting(const File& file) {
  favoritesFileOverride() = file;
}

File LoadSave::getConfigFile() {
  if (configFileOverride() != File())
    return configFileOverride();
  // The editor reads settings many times a second; work the path out once.
  static const File file = defaultConfigFile();
  return file;
}

File LoadSave::defaultConfigFile() {
#if defined(JUCE_DATA_STRUCTURES_H_INCLUDED)
  PropertiesFile::Options config_options;
  config_options.applicationName = "Atlas";
  config_options.osxLibrarySubFolder = "Application Support";
  config_options.filenameSuffix = "config";

#ifdef LINUX
  config_options.folderName = "." + String(ProjectInfo::projectName).toLowerCase();
#else
  config_options.folderName = String(ProjectInfo::projectName).toLowerCase();
#endif

  return config_options.getDefaultFile();
#else
  return File();
#endif
}

void LoadSave::writeCrashLog(String crash_log) {
  File data_dir = getDataDirectory();
  if (!data_dir.exists() || !data_dir.isDirectory())
    return;
  File file = data_dir.getChildFile("crash.txt");
  file.replaceWithText(crash_log);
}

void LoadSave::writeErrorLog(String error_log) {
  File data_dir = getDataDirectory();
  if (!data_dir.exists() || !data_dir.isDirectory())
    return; 

  File file = getDataDirectory().getChildFile("errors.txt");
  file.appendText(error_log + "\n");
}

File LoadSave::getFavoritesFile() {
  if (favoritesFileOverride() != File())
    return favoritesFileOverride();
#if defined(JUCE_DATA_STRUCTURES_H_INCLUDED)
  PropertiesFile::Options config_options;
  config_options.applicationName = "Atlas";
  config_options.osxLibrarySubFolder = "Application Support";
  config_options.filenameSuffix = "favorites";

#ifdef LINUX
  config_options.folderName = "." + String(ProjectInfo::projectName).toLowerCase();
#else
  config_options.folderName = String(ProjectInfo::projectName).toLowerCase();
#endif

  return config_options.getDefaultFile();
#else
  return File();
#endif
}

File LoadSave::getDefaultSkin() {
#if defined(JUCE_DATA_STRUCTURES_H_INCLUDED)
  PropertiesFile::Options config_options;
  config_options.applicationName = "Atlas";
  config_options.osxLibrarySubFolder = "Application Support";
  config_options.filenameSuffix = "skin";

#ifdef LINUX
  config_options.folderName = "." + String(ProjectInfo::projectName).toLowerCase();
#else
  config_options.folderName = String(ProjectInfo::projectName).toLowerCase();
#endif

  return config_options.getDefaultFile();
#else
  return File();
#endif
}

namespace {
  // The current config, read again only when the file has changed. Call with
  // the cache's mutex held.
  const json& currentConfig(ConfigCache& cache) {
    static const json empty;
    File config_file = LoadSave::getConfigFile();
    if (!config_file.exists())
      return empty;

    // Another instance or process may have rewritten the file since; its time
    // and size say whether the cached copy still matches it.
    const Time modified = config_file.getLastModificationTime();
    const int64 size = config_file.getSize();
    if (cache.valid && cache.file == config_file && cache.modified == modified && cache.size == size)
      return cache.data;

    json parsed;
    try {
      parsed = LoadSave::readJsonFile(config_file, LoadSave::kMaxSettingsFileBytes);
      if (parsed.is_discarded() || !parsed.is_object())
        parsed = json();
    }
    catch (const json::exception& e) {
      parsed = json();
    }
    cache.valid = true;
    cache.file = config_file;
    cache.modified = modified;
    cache.size = size;
    cache.data = std::move(parsed);
    return cache.data;
  }
}

json LoadSave::getConfigJson() {
  ConfigCache& cache = configCache();
  std::lock_guard<std::mutex> lock(cache.mutex);
  return currentConfig(cache);
}

json LoadSave::getFavoritesJson() {
  File favorites_file = getFavoritesFile();
  if (!favorites_file.exists())
    return json();

  try {
    json parsed = readJsonFile(favorites_file, kMaxSettingsFileBytes);
    if (parsed.is_discarded() || !parsed.is_object())
      return json();
    return parsed;
  }
  catch (const json::exception& e) {
    return json();
  }
}

void LoadSave::addFavorite(const File& new_favorite) {
  json favorites = getFavoritesJson();
  favorites[new_favorite.getFullPathName().toStdString()] = 1;
  saveJsonToFavorites(favorites);
}

void LoadSave::removeFavorite(const File& old_favorite) {
  json favorites = getFavoritesJson();
  std::string path = old_favorite.getFullPathName().toStdString();

  if (favorites.count(path)) {
    favorites.erase(path);
    saveJsonToFavorites(favorites);
  }
}

std::set<std::string> LoadSave::getFavorites() {
  json favorites_json = getFavoritesJson();
  
  std::set<std::string> favorites;
  for (auto& pair : favorites_json.items())
    favorites.insert(pair.key());

  return favorites;
}

void LoadSave::saveJsonToConfig(json config_state) {
  File config_file = getConfigFile();

  if (!config_file.exists())
    config_file.create();
  config_file.replaceWithText(config_state.dump());
  // A rewrite within the file time's resolution could keep its time and size.
  ConfigCache& cache = configCache();
  std::lock_guard<std::mutex> lock(cache.mutex);
  cache.valid = false;
}

void LoadSave::saveJsonToFavorites(json favorites_json) {
  File favorites_file = getFavoritesFile();

  if (!favorites_file.exists())
    favorites_file.create();
  favorites_file.replaceWithText(favorites_json.dump());
}

void LoadSave::saveAuthor(std::string author) {
  json data = getConfigJson();

  data["author"] = author;
  saveJsonToConfig(data);
}

void LoadSave::savePreferredTTWTLanguage(std::string language) {
  json data = getConfigJson();
  data["ttwt_language"] = language;
  saveJsonToConfig(data);
}

void LoadSave::saveVersionConfig() {
  json data = getConfigJson();

  data["synth_version"] = ProjectInfo::versionString;
  saveJsonToConfig(data);
}

void LoadSave::saveContentVersion(std::string version) {
  json data = getConfigJson();

  data["content_version"] = version;
  saveJsonToConfig(data);
}

void LoadSave::saveUpdateCheckConfig(bool check_for_updates) {
  json data = getConfigJson();
  data["check_for_updates"] = check_for_updates;
  saveJsonToConfig(data);
}

void LoadSave::saveWorkOffline(bool work_offline) {
  json data = getConfigJson();
  data["work_offline"] = work_offline;
  saveJsonToConfig(data);
}

void LoadSave::saveLoadedSkin(const std::string& name) {
  json data = getConfigJson();
  data["loaded_skin"] = name;
  saveJsonToConfig(data);
}

void LoadSave::saveAnimateWidgets(bool animate_widgets) {
  json data = getConfigJson();
  data["animate_widgets"] = animate_widgets;
  saveJsonToConfig(data);
}

void LoadSave::saveScanDownloads(bool scan_downloads) {
  json data = getConfigJson();
  data["scan_downloads"] = scan_downloads;
  saveJsonToConfig(data);
}

void LoadSave::saveDisplayHzFrequency(bool hz_frequency) {
  json data = getConfigJson();
  data["hz_frequency"] = hz_frequency;
  saveJsonToConfig(data);
}

void LoadSave::saveSamplePositionUnits(int units) {
  json data = getConfigJson();
  data["sample_position_units"] = units;
  saveJsonToConfig(data);
}

void LoadSave::savePresetAutoload(bool autoload) {
  json data = getConfigJson();
  data["preset_autoload"] = autoload;
  saveJsonToConfig(data);
}

void LoadSave::saveAuthenticated(bool authenticated) {
  json data = getConfigJson();
  data["authenticated"] = authenticated;
  saveJsonToConfig(data);
}

void LoadSave::saveWindowSize(float window_size) {
  json data = getConfigJson();
  data["window_size"] = window_size;
  saveJsonToConfig(data);
}

void LoadSave::saveLayoutConfig(vital::StringLayout* layout) {
  std::wstring chromatic_layout;
  wchar_t up_key;
  wchar_t down_key;

  if (layout) {
    chromatic_layout = layout->getLayout();
    up_key = layout->getUpKey();
    down_key = layout->getDownKey();
  }
  else {
    chromatic_layout = getComputerKeyboardLayout();
    std::pair<wchar_t, wchar_t> octave_controls = getComputerKeyboardOctaveControls();
    down_key = octave_controls.first;
    up_key = octave_controls.second;
  }

  json layout_data;

  layout_data["chromatic_layout"] = chromatic_layout;
  layout_data["octave_up"] = up_key;
  layout_data["octave_down"] = down_key;

  json data = getConfigJson();
  data["keyboard_layout"] = layout_data;
  saveJsonToConfig(data);
}

void LoadSave::saveMidiMapConfig(MidiManager* midi_manager) {
  saveMidiMapConfig(midi_manager->getMidiLearnMap());
}

void LoadSave::saveMidiMapConfig(const MidiManager::midi_map& midi_learn_map) {
  json midi_mapping_data;

  for (auto& midi_mapping : midi_learn_map) {
    json midi_map_data;
    midi_map_data["source"] = midi_mapping.first;

    json destinations_data;
    for (auto& midi_destination : midi_mapping.second) {
      json destination_data;

      destination_data["destination"] = midi_destination.first;
      destination_data["min_range"] = midi_destination.second->min;
      destination_data["max_range"] = midi_destination.second->max;
      destinations_data.push_back(destination_data);
    }

    midi_map_data["destinations"] = destinations_data;
    midi_mapping_data.push_back(midi_map_data);
  }

  json data = getConfigJson();
  data["midi_learn"] = midi_mapping_data;
  saveJsonToConfig(data);
}

void LoadSave::loadConfig(MidiManager* midi_manager, vital::StringLayout* layout) {
  json data = getConfigJson();

  // Computer Keyboard Layout
  if (layout) {
    layout->setLayout(getComputerKeyboardLayout());
    std::pair<wchar_t, wchar_t> octave_controls = getComputerKeyboardOctaveControls();
    layout->setDownKey(octave_controls.first);
    layout->setUpKey(octave_controls.second);
  }

  // Midi Learn Map. The config is shared by every Atlas build, so a mapping
  // may name a parameter that is no longer a control of this one (the fixed
  // Sample, Granular, Spectral and Noise sources became slots 5-8). Translate
  // those, and drop whatever still names no control or is malformed: a
  // controller must never reach a control that does not exist.
  if (data.count("midi_learn") && data["midi_learn"].is_array()) {
    MidiManager::midi_map midi_learn_map = midi_manager->getMidiLearnMap();
    try {
      for (const json& midi_map_data : data["midi_learn"]) {
        if (!midi_map_data.is_object() || !midi_map_data.count("source") ||
            !midi_map_data["source"].is_number_integer() || !midi_map_data.count("destinations") ||
            !midi_map_data["destinations"].is_array())
          continue;
        const int source = midi_map_data["source"].get<int>();
        for (const json& midi_destination : midi_map_data["destinations"]) {
          if (!midi_destination.is_object() || !midi_destination.count("destination") ||
              !midi_destination["destination"].is_string())
            continue;
          std::string dest = midi_destination["destination"].get<std::string>();
          if (!midi_manager->isLearnable(dest))
            dest = vital::source_types::legacySourceAliasTarget(dest);
          if (!dest.empty() && midi_manager->isLearnable(dest))
            midi_learn_map[source][dest] = &vital::Parameters::getDetails(dest);
        }
      }
    }
    catch (const json::exception&) {
    }
    midi_manager->setMidiLearnMap(midi_learn_map);
  }
}

bool LoadSave::hasDataDirectory() {
  json data = getConfigJson();
  if (data.count("data_directory")) {
    std::string path = data["data_directory"];
    File directory(path);
    File packages = directory.getChildFile(kInstalledPacksFile);
    return directory.exists() && directory.isDirectory() && packages.exists();
  }
  return false;
}

File LoadSave::getAvailablePacksFile() {
  json data = getConfigJson();
  if (data.count("data_directory") == 0)
    return File();

  std::string path = data["data_directory"];
  File directory(path);
  if (!directory.exists() || !directory.isDirectory())
    return File();

  return directory.getChildFile(kAvailablePacksFile);
}

json LoadSave::getAvailablePacks() {
  File packs_file = getAvailablePacksFile();
  if (!packs_file.exists())
    return json();

  try {
    json parsed = readJsonFile(packs_file, kMaxSettingsFileBytes);
    if (parsed.is_discarded())
      return json();
    return parsed;
  }
  catch (const json::exception& e) {
    return json();
  }
}

File LoadSave::getInstalledPacksFile() {
  json data = getConfigJson();
  if (data.count("data_directory") == 0)
    return File();

  std::string path = data["data_directory"];
  File directory(path);
  if (!directory.exists() || !directory.isDirectory())
    return File();

  return directory.getChildFile(kInstalledPacksFile);
}

json LoadSave::getInstalledPacks() {
  File packs_file = getInstalledPacksFile();
  if (!packs_file.exists())
    return json();

  try {
    json parsed = readJsonFile(packs_file, kMaxSettingsFileBytes);
    if (parsed.is_discarded())
      return json();
    return parsed;
  }
  catch (const json::exception& e) {
    return json();
  }
}

void LoadSave::saveInstalledPacks(const json& packs) {
  File packs_file = getInstalledPacksFile();

  if (!packs_file.exists())
    packs_file.create();
  packs_file.replaceWithText(packs.dump());
}

void LoadSave::markPackInstalled(int id) {
  json packs = getInstalledPacks();
  packs[std::to_string(id)] = 1;
  saveInstalledPacks(packs);
}

void LoadSave::markPackInstalled(const std::string& name) {
  json packs = getInstalledPacks();
  std::string cleaned = String(name).removeCharacters(" ._").toLowerCase().toStdString();

  packs[cleaned] = 1;
  saveInstalledPacks(packs);
}

void LoadSave::saveDataDirectory(const File& data_directory) {
  json data = getConfigJson();
  std::string path = data_directory.getFullPathName().toStdString();
  data["data_directory"] = path;
  saveJsonToConfig(data);
}

bool LoadSave::isInstalled() {
  return getDataDirectory().exists();
}

bool LoadSave::wasUpgraded() {
  json data = getConfigJson();

  if (!data.count("synth_version"))
    return true;

  std::string version = data["synth_version"];
  return compareVersionStrings(version, ProjectInfo::versionString) < 0;
}

bool LoadSave::isExpired() {
  return getDaysToExpire() < 0;
}

bool LoadSave::doesExpire() {
#ifdef EXPIRE_DAYS
  return true;
#else
  return false;
#endif
}

int LoadSave::getDaysToExpire() {
#ifdef EXPIRE_DAYS
  Time current_time = Time::getCurrentTime();
  Time build_time = getBuildTime();

  RelativeTime time_since_compile = current_time - build_time;
  int days_since_compile = time_since_compile.inDays();
  return EXPIRE_DAYS - days_since_compile;
#else
  return 0;
#endif
}

bool LoadSave::shouldCheckForUpdates() {
  json data = getConfigJson();

  if (!data.count("check_for_updates"))
    return true;

  return data["check_for_updates"];
}

bool LoadSave::shouldWorkOffline() {
  json data = getConfigJson();

  if (!data.count("work_offline"))
    return false;

  return data["work_offline"];
}

std::string LoadSave::getLoadedSkin() {
  json data = getConfigJson();

  if (!data.count("loaded_skin"))
    return "";

  return data["loaded_skin"];
}

bool LoadSave::shouldAnimateWidgets() {
  json data = getConfigJson();

  if (!data.count("animate_widgets"))
    return true;

  return data["animate_widgets"];
}

bool LoadSave::shouldScanDownloads() {
  json data = getConfigJson();

  if (!data.count("scan_downloads"))
    return false;

  return data["scan_downloads"];
}

bool LoadSave::displayHzFrequency() {
  // Every frequency readout asks this, so read the cache without copying it.
  ConfigCache& cache = configCache();
  std::lock_guard<std::mutex> lock(cache.mutex);
  const json& data = currentConfig(cache);
  const auto found = data.is_object() ? data.find("hz_frequency") : data.end();
  return found != data.end() && found->is_boolean() && found->get<bool>();
}

int LoadSave::samplePositionUnits() {
  ConfigCache& cache = configCache();
  std::lock_guard<std::mutex> lock(cache.mutex);
  const json& data = currentConfig(cache);
  const auto found = data.is_object() ? data.find("sample_position_units") : data.end();
  return found != data.end() && found->is_number_integer() ? std::clamp(found->get<int>(), 0, 2) : 0;
}

bool LoadSave::presetAutoload() {
  const json data = getConfigJson();
  const auto found = data.is_object() ? data.find("preset_autoload") : data.end();
  return found != data.end() && found->is_boolean() && found->get<bool>();
}

bool LoadSave::authenticated() {
  json data = getConfigJson();

  if (!data.count("authenticated"))
    return false;

  return data["authenticated"];
}

int LoadSave::getOversamplingAmount() {
  json data = getConfigJson();

  if (!data.count("oversampling_amount"))
    return 2;

  return data["oversampling_amount"];
}

float LoadSave::loadWindowSize() {
  static constexpr float kMinWindowSize = 0.25f;
  
  json data = getConfigJson();

  if (!data.count("window_size"))
    return 1.0f;

  return std::max<float>(kMinWindowSize, data["window_size"]);
}

String LoadSave::loadVersion() {
  json data = getConfigJson();

  if (!data.count("synth_version"))
    return "0.0.0";

  std::string version = data["synth_version"];
  return version;
}

String LoadSave::loadContentVersion() {
  json data = getConfigJson();

  if (!data.count("content_version"))
    return "0.0";

  std::string version = data["content_version"];
  return version;
}

std::wstring LoadSave::getComputerKeyboardLayout() {
  json data = getConfigJson();

  if (data.count("keyboard_layout")) {
    json layout = data["keyboard_layout"];

    if (layout.count("chromatic_layout"))
      return layout["chromatic_layout"];
  }

  return vital::kDefaultKeyboard;
}

std::string LoadSave::getPreferredTTWTLanguage() {
  json data = getConfigJson();

  if (!data.count("ttwt_language"))
    return "";

  std::string language = data["ttwt_language"];
  return language;
}

std::string LoadSave::getAuthor() {
  json data = getConfigJson();

  if (data.count("author"))
    return data["author"];

  return "";
}

std::pair<wchar_t, wchar_t> LoadSave::getComputerKeyboardOctaveControls() {
  std::pair<wchar_t, wchar_t> octave_controls(vital::kDefaultKeyboardOctaveDown, vital::kDefaultKeyboardOctaveUp);
  json data = getConfigJson();

  if (data.count("keyboard_layout")) {
    json layout = data["keyboard_layout"];
    std::wstring down = layout["octave_down"];
    std::wstring up = layout["octave_up"];
    octave_controls.first = down[0];
    octave_controls.second = up[0];
  }

  return octave_controls;
}

void LoadSave::saveAdditionalFolders(const std::string& name, std::vector<std::string> folders) {
  json data = getConfigJson();
  json wavetable_folders;
  for (std::string& folder : folders)
    wavetable_folders.push_back(folder);
  data[name] = wavetable_folders;

  saveJsonToConfig(data);
}

std::vector<std::string> LoadSave::getAdditionalFolders(const std::string& name) {
  json data = getConfigJson();
  std::vector<std::string> folders;

  if (data.count(name)) {
    json folder_list = data[name];
    for (json& folder : folder_list)
      folders.push_back(folder);
  }

  return folders;
}

namespace {
  // Rewrites every path in a JSON value that sits inside `from` to sit inside `to`.
  bool rebasePaths(json& value, const String& from, const String& to) {
    bool changed = false;
    if (value.is_string()) {
      const String path(value.get<std::string>());
      if (path == from || path.startsWith(from + File::getSeparatorString())) {
        value = (to + path.substring(from.length())).toStdString();
        changed = true;
      }
    }
    else if (value.is_array() || value.is_object()) {
      for (auto& item : value)
        changed = rebasePaths(item, from, to) || changed;
    }
    return changed;
  }
}

File LoadSave::getLegacyDataDirectory() {
  return File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("Alessio Plugins").getChildFile("Atlas");
}

void LoadSave::migrateLegacyDataDirectory() {
#ifndef LINUX
  // Atlas's library used to default to Documents/Alessio Plugins/Atlas. Move
  // it once to Documents/Blind Producers Plugins/Atlas and repoint the
  // settings and favourites; never merge into a library already there.
  const File legacy = getLegacyDataDirectory();
  const File target = getDefaultDataDirectory();
  json config = getConfigJson();
  const bool configured = config.is_object() && config.count("data_directory") && config["data_directory"].is_string();
  const bool points_at_legacy = configured && File(String(config["data_directory"].get<std::string>())) == legacy;
  if (configured && !points_at_legacy)
    return;
  if (legacy.isDirectory()) {
    if (target.exists() || !target.getParentDirectory().createDirectory() || !legacy.moveFileTo(target)) {
      if (!configured)
        saveDataDirectory(legacy);   // keep using the old library where it is
      return;
    }
  }
  else if (!(points_at_legacy && target.isDirectory())) {
    return;   // nothing to move, or the installer already moved it and nothing points at the old place
  }
  const String from = legacy.getFullPathName(), to = target.getFullPathName();
  if (!config.is_object())
    config = json::object();
  rebasePaths(config, from, to);
  config["data_directory"] = to.toStdString();
  saveJsonToConfig(config);

  json favorites = getFavoritesJson();
  if (favorites.is_object()) {
    json moved = json::object();
    for (auto& entry : favorites.items()) {
      const String key(entry.key());
      moved[(key.startsWith(from + File::getSeparatorString()) ? to + key.substring(from.length()) : key).toStdString()] =
          entry.value();
    }
    saveJsonToFavorites(moved);
  }
#endif
}

File LoadSave::getDataDirectory() {
  static std::once_flag migrated;
  std::call_once(migrated, [] { migrateLegacyDataDirectory(); });
  json data = getConfigJson();
  if (data.count("data_directory")) {
    std::string path = data["data_directory"];
    File folder(path);
    if (folder.exists() && folder.isDirectory())
      return folder;
  }

#ifdef LINUX
  File directory = File(kLinuxUserDataDirectory);
  String xdg_data_home = SystemStats::getEnvironmentVariable ("XDG_DATA_HOME", {});

  if (!xdg_data_home.trim().isEmpty())
    directory = File(xdg_data_home).getChildFile("Atlas");

#else
  File directory = getDefaultDataDirectory();
#endif

  return directory;
}

File LoadSave::getLibraryLocation() {
  const json data = getConfigJson();
  if (data.is_object() && data.count("data_directory") && data["data_directory"].is_string()) {
    const String path(data["data_directory"].get<std::string>());
    if (File::isAbsolutePath(path))
      return File(path);
  }
  return getDefaultDataDirectory();
}

bool LoadSave::isLibraryLocationMissing() {
  const File location = getLibraryLocation();
  return location != getDefaultDataDirectory() && !location.isDirectory();
}

File LoadSave::getDefaultDataDirectory() {
  return File::getSpecialLocation(File::userDocumentsDirectory)
      .getChildFile("Blind Producers Plugins").getChildFile("Atlas");
}

std::vector<File> LoadSave::getDirectories(const String& folder_name) {
  // Every bank's folder of this kind, library by library (library_layout.h).
  atlas::library::Kind kind;
  if (!atlas::library::kindFromFolderName(folder_name, kind))
    return {};
  return atlas::library::kindFolders(kind, getDataDirectory());
}

std::vector<File> LoadSave::getPresetDirectories() {
  return getDirectories(kPresetFolderName);
}

std::vector<File> LoadSave::getWavetableDirectories() {
  return getDirectories(kWavetableFolderName);
}

std::vector<File> LoadSave::getSkinDirectories() {
  return getDirectories(kSkinFolderName);
}

std::vector<File> LoadSave::getSampleDirectories() {
  return getDirectories(kSampleFolderName);
}

std::vector<File> LoadSave::getLfoDirectories() {
  return getDirectories(kLfoFolderName);
}

std::vector<File> LoadSave::getIrDirectories() {
  return getDirectories(kIrFolderName);
}

std::vector<File> LoadSave::getFxDirectories() {
  return getDirectories(kFxFolderName);
}

File LoadSave::getUserDirectory() {
  File directory = getDataDirectory().getChildFile(kUserDirectoryName);
  if (!directory.exists())
    directory.createDirectory();
  return directory;
}

namespace {
  // Where the user's own files of a kind are saved, created if need be: the
  // User library's kind folder, and for presets the default bank.
  File defaultBankKindDirectory(atlas::library::Kind kind) {
    return atlas::library::userKindDirectory(kind, LoadSave::getDataDirectory());
  }
}

File LoadSave::getUserPresetDirectory() {
  return defaultBankKindDirectory(atlas::library::Kind::kPresets);
}

File LoadSave::getUserWavetableDirectory() {
  return defaultBankKindDirectory(atlas::library::Kind::kWavetables);
}

File LoadSave::getUserSkinDirectory() {
  // Vital's skins; Atlas has no graphical interface and never makes the folder.
  return getUserDirectory().getChildFile(kSkinFolderName);
}

File LoadSave::getUserSampleDirectory() {
  return defaultBankKindDirectory(atlas::library::Kind::kSamples);
}

File LoadSave::getUserLfoDirectory() {
  return defaultBankKindDirectory(atlas::library::Kind::kLfos);
}

File LoadSave::getUserFxDirectory() {
  return defaultBankKindDirectory(atlas::library::Kind::kFx);
}

File LoadSave::getUserIrDirectory() {
  return defaultBankKindDirectory(atlas::library::Kind::kImpulseResponses);
}

File LoadSave::getStringBodyLoadDirectory() {
  const json data = getConfigJson();
  const auto found = data.find("string_body_load_directory");
  if (found != data.end() && found->is_string()) {
    const String path(found->get<std::string>());
    if (File::isAbsolutePath(path) && File(path).isDirectory())
      return File(path);
  }
  return getUserIrDirectory();
}

void LoadSave::saveStringBodyLoadDirectory(const File& directory) {
  json data = getConfigJson();
  const auto path = directory.getFullPathName().toStdString();
  if (data["string_body_load_directory"] != path) {
    data["string_body_load_directory"] = path;
    saveJsonToConfig(data);
  }
}

File LoadSave::getDownloadsDirectory() {
  return File::getSpecialLocation(File::userHomeDirectory).getChildFile("Downloads");
}

int LoadSave::scanDownloadsForPresets() {
  // Not before the library has moved to its current layout: the default bank
  // the downloads go to is named by the migration.
  if (atlas::library::needsMigration())
    return 0;
  File downloads = getDownloadsDirectory();
  if (!downloads.exists() || !downloads.isDirectory())
    return 0;

  Array<File> found;
  downloads.findChildFiles(found, File::findFiles | File::ignoreHiddenFiles, false, vital::kPresetExtensionsList);

  File destination = getUserPresetDirectory();
  int imported = 0;
  for (const File& preset : found) {
    File target = destination.getChildFile(preset.getFileName());
    if (target.exists())
      continue;

    if (preset.copyFileTo(target))
      ++imported;
    else
      writeErrorLog("Failed to copy downloaded preset: " + preset.getFullPathName());
  }

  return imported;
}

namespace {
  // What a folder is, whichever path or link reaches it: links to '.', to a
  // parent folder or to each other (a bank unpacked from an archive can carry
  // them) lead back to a folder already read. Empty when it can't be told.
  std::string folderIdentity(const File& folder) {
#if JUCE_WINDOWS
    std::error_code error;
    const auto real = std::filesystem::canonical(std::filesystem::path(folder.getFullPathName().toWideCharPointer()),
                                                 error);
    // Some drives (network, FUSE) answer no final path: the folder's own
    // path stands for it, and the depth and entry limits bound a cycle.
    const String path = error ? folder.getFullPathName() : String(real.wstring().c_str());
    return path.toLowerCase().toStdString();
#else
    struct stat info {};
    if (::stat(folder.getFullPathName().toRawUTF8(), &info) != 0)
      return {};
    return std::to_string(static_cast<unsigned long long>(info.st_dev)) + ":" +
           std::to_string(static_cast<unsigned long long>(info.st_ino));
#endif
  }
}

bool LoadSave::isRegularFile(const File& file) {
#if JUCE_WINDOWS
  std::error_code error;
  return std::filesystem::is_regular_file(std::filesystem::path(file.getFullPathName().toWideCharPointer()), error);
#else
  struct stat info {};
  return ::stat(file.getFullPathName().toRawUTF8(), &info) == 0 && S_ISREG(info.st_mode);
#endif
}

bool LoadSave::FolderWalker::walk(const File& folder, const Options& options,
                                  const std::function<void(const File&, bool)>& on_file) {
  auto stopped = [&] {
    return (options.cancelled != nullptr && options.cancelled->load(std::memory_order_relaxed)) ||
           (options.stop && options.stop());
  };
  struct Entry {
    File file;
    bool folder;
  };
  struct Level {
    std::vector<Entry> entries;
    size_t next;
    bool below_link;
    int depth;
  };
  // The folders being read, without recursion: a crafted tree can't
  // overflow the stack.
  std::vector<Level> levels;
  // Lists a folder not entered before; false when the walk must stop.
  auto enter = [&](const File& path, bool below_link, int depth) {
    const std::string identity = folderIdentity(path);
    if (identity.empty() || !entered_.insert(identity).second) {
      if (options.on_skipped_folder)
        options.on_skipped_folder(path);
      return true;
    }
    Level level { {}, 0, below_link, depth };
    for (const auto& entry : RangedDirectoryIterator(path, false, "*",
                                                     File::findFilesAndDirectories | File::ignoreHiddenFiles)) {
      if (++entries_ > kMaxFolderEntries || stopped())
        return false;
      File file = entry.getFile();
      if (!options.skip || !options.skip(file))
        level.entries.push_back({ std::move(file), entry.isDirectory() });
    }
    if (options.order) {
      std::sort(level.entries.begin(), level.entries.end(),
                [&](const Entry& a, const Entry& b) { return options.order(a.file, b.file); });
    }
    levels.push_back(std::move(level));
    return true;
  };

  if (!folder.isDirectory())
    return true;
  const bool folder_is_link = folder.isSymbolicLink();
  if (folder_is_link && !options.follow_links) {
    if (options.on_skipped_link)
      options.on_skipped_link(folder);
    return true;
  }
  if (!enter(folder, folder_is_link, 0))
    return false;

  while (!levels.empty()) {
    Level& level = levels.back();
    if (level.next == level.entries.size()) {
      levels.pop_back();
      continue;
    }
    if (stopped())
      return false;
    // Copied: entering a folder adds a level, which may move this one.
    const Entry entry = level.entries[level.next++];
    const bool below_link = level.below_link;
    const int depth = level.depth;
    if (!entry.folder) {
      on_file(entry.file, below_link);
      continue;
    }
    const bool link = entry.file.isSymbolicLink();
    if (link && !options.follow_links) {
      if (options.on_skipped_link)
        options.on_skipped_link(entry.file);
    }
    else if (options.subfolders && depth >= kMaxFolderDepth) {
      if (options.on_skipped_folder)
        options.on_skipped_folder(entry.file);
    }
    else if (options.subfolders && !enter(entry.file, below_link || link, depth + 1))
      return false;
  }
  return true;
}

bool LoadSave::findFilesInFolders(Array<File>& files, const String& wildcards, const std::vector<File>& folders,
                                  bool subfolders, const std::atomic<bool>* cancelled) {
  StringArray patterns;
  patterns.addTokens(wildcards, ";,", "\"'");
  patterns.trim();
  patterns.removeEmptyStrings();
  const bool ignore_case = !File::areFileNamesCaseSensitive();
  FolderWalker walker;
  FolderWalker::Options options;
  options.subfolders = subfolders;
  options.cancelled = cancelled;
  for (const File& folder : folders) {
    const bool finished = walker.walk(folder, options, [&](const File& file, bool) {
      const String name = file.getFileName();
      for (const String& pattern : patterns) {
        if (name.matchesWildcard(pattern, ignore_case)) {
          if (isRegularFile(file))
            files.add(file);
          return;
        }
      }
    });
    if (!finished)
      return false;
  }
  return true;
}

void LoadSave::getAllFilesOfTypeInDirectories(Array<File>& files, const String& extensions,
                                              const std::vector<File>& directories) {
  files.clear();
  findFilesInFolders(files, extensions, directories);
}

void LoadSave::getAllPresets(Array<File>& presets) {
  getAllFilesOfTypeInDirectories(presets, vital::kPresetExtensionsList, getPresetDirectories());
}

void LoadSave::getAllWavetables(Array<File>& wavetables) {
  getAllFilesOfTypeInDirectories(wavetables, vital::kWavetableExtensionsList, getWavetableDirectories());
}

void LoadSave::getAllSkins(Array<File>& skins) {
  getAllFilesOfTypeInDirectories(skins, String("*.") + vital::kSkinExtension, getSkinDirectories());
}

void LoadSave::getAllLfos(Array<File>& lfos) {
  getAllFilesOfTypeInDirectories(lfos, vital::kLfoExtensionsList, getLfoDirectories());
}

void LoadSave::getAllSamples(Array<File>& samples) {
  getAllFilesOfTypeInDirectories(samples, vital::kSampleExtensionsList, getSampleDirectories());
}

void LoadSave::getAllFx(Array<File>& fx) {
  getAllFilesOfTypeInDirectories(fx, String("*.") + vital::kFxExtension, getFxDirectories());
}

namespace {
  void getAllUserFilesOfKind(Array<File>& files, const String& extensions, atlas::library::Kind kind) {
    LoadSave::getAllFilesOfTypeInDirectories(
        files, extensions, atlas::library::kindFolders(kind, atlas::library::Library::kUser, LoadSave::getDataDirectory()));
  }
}

void LoadSave::getAllUserPresets(Array<File>& presets) {
  getAllUserFilesOfKind(presets, vital::kPresetExtensionsList, atlas::library::Kind::kPresets);
}

void LoadSave::getAllUserWavetables(Array<File>& wavetables) {
  getAllUserFilesOfKind(wavetables, vital::kWavetableExtensionsList, atlas::library::Kind::kWavetables);
}

void LoadSave::getAllUserLfos(Array<File>& lfos) {
  getAllUserFilesOfKind(lfos, vital::kLfoExtensionsList, atlas::library::Kind::kLfos);
}

void LoadSave::getAllUserSamples(Array<File>& samples) {
  getAllUserFilesOfKind(samples, vital::kSampleExtensionsList, atlas::library::Kind::kSamples);
}

void LoadSave::getAllUserFx(Array<File>& fx) {
  getAllUserFilesOfKind(fx, String("*.") + vital::kFxExtension, atlas::library::Kind::kFx);
}

void LoadSave::getAllIrs(Array<File>& irs) {
  getAllFilesOfTypeInDirectories(irs, vital::kIrExtensionsList, getIrDirectories());
}

void LoadSave::getAllUserIrs(Array<File>& irs) {
  getAllUserFilesOfKind(irs, vital::kIrExtensionsList, atlas::library::Kind::kImpulseResponses);
}

int LoadSave::compareFeatureVersionStrings(String a, String b) {
  a.trim();
  b.trim();

  return compareVersionStrings(a.upToLastOccurrenceOf(".", false, true),
                               b.upToLastOccurrenceOf(".", false, true));
}

namespace {
  // A version part is a number only when it is all digits; anything else
  // counts as 0, as it always has. Moves past the part and its dot.
  int nextVersionPart(String::CharPointerType& text) {
    static constexpr int kMaxPartValue = 1000000000;
    int value = 0;
    bool digits_only = true;
    while (!text.isEmpty() && *text != '.') {
      const juce_wchar character = text.getAndAdvance();
      if (character < '0' || character > '9')
        digits_only = false;
      else if (value < kMaxPartValue)
        value = std::min(kMaxPartValue, value * 10 + static_cast<int>(character - '0'));
    }
    if (!text.isEmpty())
      ++text;
    return digits_only ? value : 0;
  }
}

int LoadSave::compareVersionStrings(String a, String b) {
  // Real versions have three or four parts; a crafted one with thousands of
  // dots compares as equal past this many.
  static constexpr int kMaxVersionParts = 16;

  String::CharPointerType text_a = a.getCharPointer();
  String::CharPointerType text_b = b.getCharPointer();
  for (int part = 0; part < kMaxVersionParts && !(text_a.isEmpty() && text_b.isEmpty()); ++part) {
    const int value_a = nextVersionPart(text_a);
    const int value_b = nextVersionPart(text_b);
    if (value_a != value_b)
      return value_a > value_b ? 1 : -1;
  }
  return 0;
}

File LoadSave::getShiftedFile(const String directory_name, const String& extensions,
                              const std::string& additional_folders_name, const File& current_file, int shift) {
  FileSorterAscending file_sorter;

  std::vector<File> directories = getDirectories(directory_name);
  const bool current_is_atlas_content = current_file.existsAsFile() &&
      std::any_of(directories.begin(), directories.end(), [&current_file](const File& directory) {
        return current_file == directory || current_file.isAChildOf(directory);
      });

  // Samples always cycle within their current folder, including Factory/User
  // subfolders. Other asset types retain their existing library navigation.
  if (current_file.existsAsFile() && (directory_name == String(kSampleFolderName) || !current_is_atlas_content)) {
    Array<File> sibling_files;
    current_file.getParentDirectory().findChildFiles(sibling_files, File::findFiles | File::ignoreHiddenFiles, false, extensions);
    sibling_files.sort(file_sorter);
    const int sibling_index = sibling_files.indexOf(current_file);
    if (sibling_index >= 0 && !sibling_files.isEmpty())
      return sibling_files[(sibling_index + shift + sibling_files.size()) % sibling_files.size()];
  }

  std::vector<std::string> additional = getAdditionalFolders(additional_folders_name);
  for (const std::string& path : additional)
    directories.push_back(File(path));

  Array<File> all_files;
  getAllFilesOfTypeInDirectories(all_files, extensions, directories);
  if (all_files.isEmpty())
    return File();

  all_files.sort(file_sorter);
  int index = all_files.indexOf(current_file);
  if (index < 0)
    return all_files[0];
  return all_files[(index + shift + all_files.size()) % all_files.size()];
}
