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

#pragma once

#include "common.h"

#include <map>
#include <string>
#include <string_view>

namespace vital {

  // Later Atlas FX parameters follow the original host automation slots.
  constexpr int kFxFirstAppendedVersion = 0x02013c;

  struct ValueDetails {
    enum ValueScale {
      kIndexed,
      kLinear,
      kQuadratic,
      kCubic,
      kQuartic,
      kSquareRoot,
      kExponential
    };

    std::string name;
    int version_added = 0;
    mono_float min = 0.0f;
    mono_float max = 1.0f;
    mono_float default_value = 0.0f;

    // post_offset used to offset quadratic and exponential scaling.
    mono_float post_offset = 0.0f;

    mono_float display_multiply = 1.0f;
    ValueScale value_scale = kLinear;
    bool display_invert = false;
    std::string display_units;
    std::string display_name;
    const std::string* string_lookup = nullptr;
    std::string local_description;
  } typedef ValueDetails;

#ifdef ATLAS_FX_PLUGIN
  struct FxSlotParameter {
    int chain = 0, slot = -1;
    std::string_view suffix;
    explicit FxSlotParameter(std::string_view name);
  };
#endif

  class ValueDetailsLookup {
    public:
      ValueDetailsLookup();
      const ValueDetails* findDetails(const std::string& name) const {
        const auto it = details_lookup_.find(name);
        if (it != details_lookup_.end()) return &it->second;
#ifdef ATLAS_FX_PLUGIN
        return slotDetails(name);
#else
        return nullptr;
#endif
      }

      bool isParameter(const std::string& name) const { return findDetails(name) != nullptr; }

      const ValueDetails& getDetails(const std::string& name) const {
        auto* details = findDetails(name);
        VITAL_ASSERT(details != nullptr);
        return *details;
      }

      const ValueDetails* getDetails(int index) const {
        return details_list_[index];
      }

      std::string getDisplayName(const std::string& name) const {
        return getDetails(name).display_name;
      }

      int getNumParameters() const {
        return static_cast<int>(details_list_.size());
      }

      mono_float getParameterRange(const std::string& name) const {
        const auto& details = getDetails(name);
        return details.max - details.min;
      }

      std::map<std::string, ValueDetails> getAllDetails() const {
        return details_lookup_;
      }

      // Every parameter by name, without a copy.
      const std::map<std::string, ValueDetails>& detailsByName() const {
        return details_lookup_;
      }

      void addParameterGroup(const ValueDetails* list, int num_parameters, int index,
                             std::string id_prefix, std::string name_prefix, int version = -1);

      void addParameterGroup(const ValueDetails* list, int num_parameters, std::string id,
                             std::string id_prefix, std::string name_prefix, int version = -1);

      static const ValueDetails parameter_list[];
      static const ValueDetails env_parameter_list[];
      static const ValueDetails lfo_parameter_list[];
      static const ValueDetails random_lfo_parameter_list[];
      static const ValueDetails filter_parameter_list[];
      static const ValueDetails osc_parameter_list[];
      static const ValueDetails sample_slot_parameter_list[];
      static const ValueDetails granular_slot_parameter_list[];
      static const ValueDetails spectral_slot_parameter_list[];
      static const ValueDetails noise_slot_parameter_list[];
      static const ValueDetails multisample_slot_parameter_list[];
      static const ValueDetails braids_slot_parameter_list[];
      static const ValueDetails wurli_slot_parameter_list[];
      static const ValueDetails b3_slot_parameter_list[];
      static const ValueDetails speech_slot_parameter_list[];
      static const ValueDetails string_slot_parameter_list[];
      static const ValueDetails mod_parameter_list[];

    private:
#ifdef ATLAS_FX_PLUGIN
      const ValueDetails* slotDetails(const std::string& name) const;
#endif
      std::map<std::string, ValueDetails> details_lookup_;
      std::vector<const ValueDetails*> details_list_;

      JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ValueDetailsLookup)
  };

  class Parameters {
    public:
      static const ValueDetails& getDetails(const std::string& name) {
        return lookup_.getDetails(name);
      }

      static int getNumParameters() {
        return lookup_.getNumParameters();
      }

      static const ValueDetails* getDetails(int index) {
        return lookup_.getDetails(index);
      }

      static std::string getDisplayName(const std::string& name) {
        return lookup_.getDisplayName(name);
      }

      static const mono_float getParameterRange(const std::string& name) {
        return lookup_.getParameterRange(name);
      }

      static const bool isParameter(const std::string& name) {
        return lookup_.isParameter(name);
      }

      static std::map<std::string, ValueDetails> getAllDetails() {
        return lookup_.getAllDetails();
      }

      // Sorted by name like a control_map, so the two can be walked together.
      static const std::map<std::string, ValueDetails>& detailsByName() {
        return lookup_.detailsByName();
      }

      static ValueDetailsLookup lookup_;

    private:
      Parameters() { }
  };
} // namespace vital

