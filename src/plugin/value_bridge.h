/* Copyright 2013-2019 Matt Tytel
 *
 * pylon is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * pylon is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with pylon.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once
#include "suppressor_parameter_utils.h"

#include "JuceHeader.h"
#include "value.h"
#include "synth_parameters.h"
#include "envelope_time_utils.h"
#include "drive_dynamics_controls.h"

#include <algorithm>
#include <cmath>

class ValueBridge : public AudioProcessorParameterWithID {
  public:
    class Listener {
      public:
        virtual ~Listener() { }
        virtual void parameterChanged(const std::string& name, vital::mono_float value) = 0;
    };

    ValueBridge() = delete;

    ValueBridge(std::string name, vital::Value* value, const String& hostParameterId = {}) :
        AudioProcessorParameterWithID(
            ParameterID(hostParameterId.isNotEmpty() ? hostParameterId : String(name),
                        std::max(1, vital::Parameters::getDetails(name).version_added)),
            vital::Parameters::getDetails(name).display_name),
        name_(name), engine_name_(name), value_(value), listener_(nullptr),
        source_changed_(false) {
      details_ = vital::Parameters::getDetails(name);
      span_ = details_.max - details_.min;
      if (details_.value_scale == vital::ValueDetails::kIndexed)
        span_ = std::round(span_);
    }

    std::function<double()> suppressorSampleRate;
    double getSuppressorSampleRate() const { return suppressorSampleRate ? suppressorSampleRate() : 44100.0; }

    float getValue() const override {
      return convertToPluginValue(value_->value());
    }

    void setValue(float value) override {
      // Hosts can send NaN/out-of-range normalized values; don't pass them on.
      if (!std::isfinite(value))
        return;
      value = std::clamp(value, 0.0f, 1.0f);
      if (listener_ && !source_changed_) {
        source_changed_ = true;
        vital::mono_float synth_value = convertToEngineValue(value);
        listener_->parameterChanged(engine_name_, synth_value);
        source_changed_ = false;
      }
    }

    void setListener(Listener* listener) {
      listener_ = listener;
    }

    float getDefaultValue() const override {
      return convertToPluginValue(details_.default_value);
    }

    String getName(int maximumStringLength) const override {
      return String(details_.display_name).substring(0, maximumStringLength);
    }

    String getLabel() const override {
      return "";
    }

    String getText(float value, int maximumStringLength) const override {
      if (isEnvelopeTimeSynced())
        return envelopeTimeDivisionName(envelopeTimeDivision(value)).substring(0, maximumStringLength);
      float adjusted = convertToEngineValue(value);
      if (vital::suppressor::isFrequency(details_.name))
        return (String(vital::suppressor::positionHz(adjusted, getSuppressorSampleRate()), 2) + " Hz").substring(0, maximumStringLength);
      if (String text; destroyDisplay(details_, adjusted, text))
        return text.substring(0, maximumStringLength);
      if (const int ratio = multibandRatio(details_.name); ratio != 0) {
        // Multiband Dynamics reads its ratios as its own display does: "1 : x".
        const double denominator = vital::drive_dynamics::multibandRatioDenominator(adjusted, ratio > 0);
        return (denominator == 0.0 ? String("1 : inf") : "1 : " + String(denominator, 2)).substring(0, maximumStringLength);
      }
      if (usesRangePercentDisplay(details_))
        return rangePercentText(adjusted).substring(0, maximumStringLength);
      String result = "";
      if (details_.string_lookup)
        result = details_.string_lookup[std::max<int>(0, std::min(adjusted, details_.max))];
      else {
        float display_value = details_.display_multiply * skewValue(adjusted) + details_.post_offset;
        result = formatDisplayValue(display_value);
      }
      return result.substring(0, maximumStringLength).trim();
    }

    float getValueForText(const String &text) const override {
      const String trimmed = text.trim();
      if (vital::suppressor::isFrequency(details_.name)) {
        const double hz = trimmed.getDoubleValue() * (trimmed.containsIgnoreCase("k") ? 1000.0 : 1.0);
        return convertToPluginValue(jlimit(details_.min, details_.max,
            static_cast<float>(vital::suppressor::hzPosition(hz, getSuppressorSampleRate()))));
      }
      if (isEnvelopeTimeSynced()) {
        const String division_text = trimmed.toLowerCase().replace("dotted", "d").replace("triplet", "t")
                                            .removeCharacters(" ");
        if (division_text == "none" || division_text == "off" || division_text == "0")
          return valueForEnvelopeTimeDivision(0);
        for (int i = 0; i < static_cast<int>(vital::envelope_time::divisions.size()); ++i)
          if (division_text == vital::envelope_time::divisions[i].name)
            return valueForEnvelopeTimeDivision(i + 1);
      }
      if (float engine_value = 0.0f; destroyEngineValue(details_, trimmed, engine_value))
        return convertToPluginValue(engine_value);
      if (const int ratio = multibandRatio(details_.name); ratio != 0 && trimmed.contains(":")) {
        // "1 : x" back to the stored gain change per dB; a plain number is the stored value itself.
        const String after = trimmed.fromFirstOccurrenceOf(":", false, false).trim();
        const double slope = after.startsWithIgnoreCase("inf") ? 0.0 : 1.0 / std::max(0.001, after.getDoubleValue());
        const double stored = ratio > 0 ? slope - 1.0 : 1.0 - slope;
        return convertToPluginValue(std::clamp(static_cast<float>(stored), details_.min, details_.max));
      }
      if (details_.string_lookup) {
        // The names are indexed by engine value, as getText reads them.
        const int first = static_cast<int>(std::round(details_.min));
        const int last = static_cast<int>(std::round(details_.max));
        for (int i = first; i <= last; ++i) {
          if (trimmed.equalsIgnoreCase(String(details_.string_lookup[i])))
            return convertToPluginValue(static_cast<float>(i));
        }
      }
      if (usesRangePercentDisplay(details_))
        return convertToPluginValue(rangePercentEngineValue(details_, trimmed));

      float display_value = trimmed.getFloatValue();
      if ((name_.startsWith("tape_") || name_.contains("_tape_") || name_.endsWith("defuse_frequency") ||
           name_.startsWith("resonator_") || name_.contains("_resonator_")) &&
          String(details_.display_units).trim() == "Hz" && trimmed.containsIgnoreCase("kHz"))
        display_value *= 1000.0f;
      // "ms" typed into a control that shows seconds; a control whose own unit
      // is milliseconds (a limiter release, a delay time) keeps the number.
      if (trimmed.toLowerCase().contains("ms") && String(details_.display_units).trim() == "secs")
        display_value *= 0.001f;
      else if (usesPercentDisplay() && trimmed.contains("%") &&
               details_.display_multiply == 1.0f && details_.max <= 1.0f)
        display_value /= 100.0f;
      else if (usesPercentDisplay() && details_.display_multiply == 1.0f &&
               details_.max <= 1.0f && std::abs(display_value) > 1.0f)
        display_value /= 100.0f;

      float scaled_value = (display_value - details_.post_offset) /
                           (details_.display_multiply == 0.0f ? 1.0f : details_.display_multiply);
      if (usesPercentDisplay() && details_.display_multiply == 1.0f)
        scaled_value = display_value;

      float engine_value = unskewValue(scaled_value);
      return convertToPluginValue(std::max(details_.min, std::min(engine_value, details_.max)));
    }

    bool isAutomatable() const override {
      return true;
    }

    int getNumSteps() const override {
      if (isDiscrete())
        return 1 + (int)span_;
      return AudioProcessorParameter::getNumSteps();
    }

    bool isDiscrete() const override {
      static constexpr int kMaxIndexedSteps = 300;
      return details_.value_scale == vital::ValueDetails::kIndexed &&
             (span_ < kMaxIndexedSteps || name_.endsWith("defuse_stages") ||
              name_.endsWith("spectral_morph_seed") || name_.endsWith("random_phase_seed"));
    }

    bool isBoolean() const override {
      return isDiscrete() && span_ == 1.0f;
    }

    const String& getParameterId() const { return name_; }
    const vital::ValueDetails& getDetails() const { return details_; }
    // The engine control this bridge reads and writes.
    const vital::Value* engineControl() const { return value_; }

    // Unitless levels and amounts read as a percentage of their range: 0% to
    // 100%, or -100% to 100% for bipolar ones such as modulation amounts. A
    // level shows its control position, not the squared gain behind it.
    // A Multiband Dynamics band's Above Ratio (1) or Below Ratio (-1), else 0.
    static int multibandRatio(const std::string& name) {
      if (name.find("multiband_dynamics_") == std::string::npos) return 0;
      const auto ends = [&name](const std::string& end) {
        return name.size() >= end.size() && name.compare(name.size() - end.size(), end.size(), end) == 0;
      };
      return ends("_above_ratio") ? 1 : ends("_below_ratio") ? -1 : 0;
    }

    // Destroy's Filter Frequency and Level hold its script's 0 to 1 sliders and
    // read as its display does: whole Hz below 1 kHz, kHz above, and dB.
    static bool destroyDisplay(const vital::ValueDetails& details, float engine_value, String& text) {
      if (vital::drive_dynamics::destroyParameterIs(details.name, "filter_frequency")) {
        const double hz = vital::drive_dynamics::destroyFrequencyHz(engine_value);
        text = hz < 999.5 ? String(roundToInt(hz)) + " Hz" : String(hz / 1000.0, 2) + " kHz";
        return true;
      }
      if (vital::drive_dynamics::scriptLevelParameter(details.name)) {
        const double db = vital::drive_dynamics::scriptLevelDb(engine_value) +
                          vital::drive_dynamics::scriptLevelOffsetDb(details.name);
        text = vital::drive_dynamics::scriptLevelSilent(engine_value) ? String("-inf dB")
            : compactFloat(std::abs(db) < 0.05 ? 0.0f : static_cast<float>(db), 1) + " dB";
        return true;
      }
      return false;
    }

    static bool destroyEngineValue(const vital::ValueDetails& details, const String& text, float& engine_value) {
      double value = 0.0;
      if (vital::drive_dynamics::destroyParameterIs(details.name, "filter_frequency"))
        value = vital::drive_dynamics::destroyFrequencyValue(
            text.getDoubleValue() * (text.containsIgnoreCase("k") ? 1000.0 : 1.0));
      else if (vital::drive_dynamics::scriptLevelParameter(details.name))
        value = text.containsIgnoreCase("inf") ? 0.0 : vital::drive_dynamics::scriptLevelValue(
            text.getDoubleValue() - vital::drive_dynamics::scriptLevelOffsetDb(details.name));
      else
        return false;
      engine_value = std::clamp(static_cast<float>(value), details.min, details.max);
      return true;
    }

    static bool usesRangePercentDisplay(const vital::ValueDetails& details) {
      if (details.string_lookup != nullptr || String(details.display_units).trim().isNotEmpty() ||
          details.display_multiply != 1.0f || details.post_offset != 0.0f || details.max != 1.0f ||
          (details.min != 0.0f && details.min != -1.0f))
        return false;
      if (details.value_scale != vital::ValueDetails::kLinear && details.value_scale != vital::ValueDetails::kQuadratic)
        return false;
      // Mixes already read as percentages. Ratios and the trance gate's step
      // shapes are not amounts. An LFO's Phase reads as a percentage of its cycle.
      const String name(details.name);
      return !name.endsWith("_mix") && !name.endsWith("_dry_wet") && !name.contains("ratio") &&
             !name.contains("trance_gate_step_");
    }

    static String rangePercentText(float engineValue) {
      const float percent = engineValue * 100.0f;
      return compactFloat(std::abs(percent) < 0.05f ? 0.0f : percent, 1) + "%";
    }

    // Slot amounts always use the displayed percentage, even for 1 and 0.5.
    // Other controls still accept fractions without a percent sign.
    static float rangePercentEngineValue(const vital::ValueDetails& details, const String& text) {
      float amount = text.trim().getFloatValue();
      const String name(details.name);
      if ((name.startsWith("modulation_") && name.endsWith("_amount")) ||
          text.contains("%") || std::abs(amount) > 1.0f)
        amount /= 100.0f;
      return std::clamp(amount, details.min, details.max);
    }

    void setEnvelopeSyncContext(const vital::Value* sync, const vital::Value* beats_per_second) {
      envelope_sync_ = sync;
      envelope_beats_per_second_ = beats_per_second;
    }
    bool hasEnvelopeSyncContext() const { return envelope_sync_ != nullptr; }
    bool isEnvelopeTimeSynced() const { return envelope_sync_ != nullptr && envelope_sync_->value() >= 0.5f; }
    float envelopeBeatsPerSecond() const {
      return std::max(.0001f, envelope_beats_per_second_ != nullptr ? envelope_beats_per_second_->value() : 2.0f);
    }
    // Division 0 is None, the stage's minimum (no time at all); division n is
    // envelope_time::divisions[n - 1].
    int envelopeTimeDivision(float normalized) const {
      return vital::envelope_time::closestDivision(skewValue(convertToEngineValue(normalized)),
                                                   envelopeBeatsPerSecond()) + 1;
    }
    float valueForEnvelopeTimeDivision(int index) const {
      if (index <= 0)
        return convertToPluginValue(details_.min);
      index = std::clamp(index - 1, 0, static_cast<int>(vital::envelope_time::divisions.size()) - 1);
      const float seconds = vital::envelope_time::divisions[index].beats / envelopeBeatsPerSecond();
      return convertToPluginValue(std::clamp(unskewValue(seconds), details_.min, details_.max));
    }
    static String envelopeTimeDivisionName(int index) {
      if (index <= 0)
        return "None";
      index = std::clamp(index - 1, 0, static_cast<int>(vital::envelope_time::divisions.size()) - 1);
      return vital::envelope_time::divisions[index].name;
    }
    int maximumEnvelopeTimeDivision() const {
      // Include the endpoint's nearest division: that is what the DSP plays
      // even when its exact duration lies just outside the free-time range.
      return envelopeTimeDivision(1.0f);
    }

    // Converts internal value to value from 0.0 to 1.0.
    float convertToPluginValue(vital::mono_float synth_value) const {
      return (synth_value - details_.min) / span_;
    }

    // Converts from value from 0.0 to 1.0 to internal engine value.
    float convertToEngineValue(vital::mono_float plugin_value) const {
#ifdef ATLAS_FX_PLUGIN
      // An AU reset must recover the exact default even when the range
      // starts at a fraction, as it does for the follower's attack.
      if (plugin_value == getDefaultValue())
        return details_.default_value;
#endif
      float value = plugin_value * span_ + details_.min;

      if (details_.value_scale == vital::ValueDetails::kIndexed)
        return std::round(value);

      return value;
    }

    void setValueNotifyHost(float new_value) {
      if (!source_changed_) {
        source_changed_ = true;
        setValueNotifyingHost(new_value);
        source_changed_ = false;
      }
    }

  private:
    float getSkewedValue() const {
      return skewValue(value_->value());
    }

    bool usesPercentDisplay() const {
      return details_.display_units == "%" || name_.endsWith("_mix") || name_.endsWith("_dry_wet");
    }

    static String compactFloat(float value, int decimals) {
      String result(value, decimals);
      if (result.containsChar('.')) {
        while (result.endsWithChar('0'))
          result = result.dropLastCharacters(1);
        if (result.endsWithChar('.'))
          result = result.dropLastCharacters(1);
      }
      return result;
    }

    // A unit after a number, singular for exactly one: "1 voice", "1 sec",
    // "-1 semitone", where a plural would be read out as "1 voices".
    static String withUnits(const String& number, const String& units) {
      static const char* const kPlurals[] = { "secs", "semitones", "cents", "voices", "degrees", "octaves" };
      const String unit = units.trim();
      if (number == "1" || number == "-1" || number == "+1") {
        for (const char* plural : kPlurals) {
          if (unit == plural)
            return number + " " + unit.dropLastCharacters(1);
        }
      }
      return number + units;
    }

    String formatDisplayValue(float display_value) const {
      if (usesPercentDisplay()) {
        float percent = details_.display_units == "%" ? display_value : display_value * 100.0f;
        if (details_.name.rfind("suppressor_", 0) == 0 || details_.name.find("_suppressor_") != std::string::npos)
          return compactFloat(percent, 2) + "%";
        return String(static_cast<int>(std::round(percent))) + "%";
      }

      const String units(details_.display_units);
      const String trimmed_units = units.trim();
      if (trimmed_units == "secs") {
        if (std::abs(display_value) < 1.0f)
          return compactFloat(display_value * 1000.0f, std::abs(display_value) < 0.01f ? 2 : 1) + " ms";
        return withUnits(compactFloat(display_value, display_value < 10.0f ? 2 : 1), " secs");
      }

      if (trimmed_units == "dB")
        return compactFloat(display_value, 1) + " dB";
      if (trimmed_units == "dB/oct")
        return compactFloat(display_value, 1) + " dB/oct";
      // Resonator's Fine Tune and Spread step 0.1 cent with Shift; show that step.
      if (trimmed_units == "cents" && (name_.startsWith("resonator_") || name_.contains("_resonator_")))
        return compactFloat(std::abs(display_value) < 0.05f ? 0.0f : display_value, 1) + " cents";
      // Detune Range and other continuous semitone amounts keep their fraction.
      if (trimmed_units == "semitones" && details_.value_scale != vital::ValueDetails::kIndexed)
        return withUnits(compactFloat(display_value, 2), " semitones");
      if (trimmed_units == "semitones" || trimmed_units == "cents" || trimmed_units == "voices")
        return withUnits(String(static_cast<int>(std::round(display_value))), " " + trimmed_units);
      if (trimmed_units == "Hz")
        return compactFloat(display_value, std::abs(display_value) < 10.0f ? 2 : 1) + " Hz";

      const int decimals = std::abs(display_value) < 10.0f ? 3 : (std::abs(display_value) < 100.0f ? 2 : 1);
      return withUnits(compactFloat(display_value, decimals), units);
    }

    float skewValue(float value) const {
      switch (details_.value_scale) {
        case vital::ValueDetails::kQuadratic:
          return value * value;
        case vital::ValueDetails::kCubic:
          return value * value * value;
        case vital::ValueDetails::kQuartic:
          value *= value;
          return value * value;
        case vital::ValueDetails::kExponential:
          if (details_.display_invert)
            return 1.0f / powf(2.0f, value);
          return powf(2.0f, value);
        case vital::ValueDetails::kSquareRoot:
          return sqrtf(value);
        default:
          return value;
      }
    }

    float unskewValue(float value) const {
      switch (details_.value_scale) {
        case vital::ValueDetails::kQuadratic:
          return sqrtf(value);
        case vital::ValueDetails::kCubic:
          return powf(value, 1.0f / 3.0f);
        case vital::ValueDetails::kQuartic:
          return powf(value, 1.0f / 4.0f);
        case vital::ValueDetails::kSquareRoot:
          return value * value;
        case vital::ValueDetails::kExponential:
          if (details_.display_invert)
            return log2(1.0f / value);
          return log2(value);
        default:
          return value;
      }
    }

    String name_;
    const std::string engine_name_;
    vital::ValueDetails details_;
    vital::mono_float span_;
    vital::Value* value_;
    Listener* listener_;
    bool source_changed_;
    const vital::Value* envelope_sync_ = nullptr;
    const vital::Value* envelope_beats_per_second_ = nullptr;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ValueBridge)
};
