#include <VASDK/goal/GoalState.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <spdlog/spdlog.h>
#include <sstream>
#include <stdexcept>

namespace va {
namespace goal {

//  Construction 

GoalState::GoalState(GoalDefinition def)
    : _definition(std::move(def)), _slots(_definition.slots) {}

//  Slot lookup 

GoalSlot* GoalState::findSlot(const std::string& dotPath) {
    auto dot = dotPath.find('.');
    const std::string head = (dot == std::string::npos) ? dotPath : dotPath.substr(0, dot);
    const std::string tail = (dot == std::string::npos) ? "" : dotPath.substr(dot + 1);

    for (auto& slot : _slots) {
        if (slot.name != head) continue;
        if (tail.empty()) return &slot;
        if (slot.type != SlotType::COMPOSITE) return nullptr;
        for (auto& sub : slot.subSlots) {
            if (sub.name == tail) return &sub;
        }
        return nullptr;
    }
    return nullptr;
}

const GoalSlot* GoalState::findSlot(const std::string& dotPath) const {
    return const_cast<GoalState*>(this)->findSlot(dotPath);
}

//  Requirement / collection helpers 

bool GoalState::isRequired(const GoalSlot& slot) const {
    if (!slot.required) return false;
    if (slot.condition) return slot.condition(*this);
    return true;
}

bool GoalState::allRequiredSubSlotsCollected(const GoalSlot& slot) const {
    for (const auto& sub : slot.subSlots) {
        if (isRequired(sub) && !sub.value.has_value()) return false;
    }
    return true;
}

bool GoalState::isCollected(const GoalSlot& slot) const {
    if (slot.type == SlotType::COMPOSITE) return allRequiredSubSlotsCollected(slot);
    return slot.value.has_value();
}

//  Validation 

namespace {

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c){ return std::tolower(c); });
    return s;
}

std::string stripNonDigits(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (std::isdigit(static_cast<unsigned char>(c))) out += c;
    }
    return out;
}

// The local time as `format` writes it: "%Y-%m-%d", or "%Y-%m-%dT%H:%M".
std::string localISO(std::chrono::system_clock::time_point now, const char* format) {
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char buf[17];
    std::strftime(buf, sizeof(buf), format, &tm);
    return buf;
}

std::string todayISO(std::chrono::system_clock::time_point now) {
    return localISO(now, "%Y-%m-%d");
}

bool isValidISODate(const std::string& s) {
    if (s.size() != 10) return false;
    if (s[4] != '-' || s[7] != '-') return false;
    for (int i : {0,1,2,3,5,6,8,9}) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

bool isValidISOTime(const std::string& s) {
    // HH:MM or H:MM
    if (s.size() < 4 || s.size() > 5) return false;
    auto colon = s.find(':');
    if (colon == std::string::npos) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i == colon) continue;
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

std::string joined(const std::vector<std::string>& items) {
    std::string text;
    for (size_t i = 0; i < items.size(); ++i) text += (i ? ", " : "") + items[i];
    return text;
}

SlotValidationResult accepted(nlohmann::json value) { return {true, std::move(value), ""}; }
SlotValidationResult rejected(std::string reason) { return {false, {}, std::move(reason)}; }

// 7 or 10 digits, or 11 with the country code 1: "555-123-4567".
SlotValidationResult checkPhone(const std::string& raw) {
    std::string digits = stripNonDigits(raw);
    if (digits.size() == 11 && digits[0] == '1') digits = digits.substr(1);
    if (digits.size() == 10) return accepted(digits.substr(0, 3) + "-" + digits.substr(3, 3) + "-" + digits.substr(6));
    if (digits.size() == 7) return accepted(digits.substr(0, 3) + "-" + digits.substr(3));
    return rejected("phone number must be 7 or 10 digits (got " + std::to_string(digits.size()) + ")");
}

SlotValidationResult checkEmail(const std::string& raw) {
    const auto at = raw.find('@');
    if (at == std::string::npos || at == 0) return rejected("email must contain '@'");
    const auto dot = raw.find('.', at + 1);
    if (dot == std::string::npos || dot == raw.size() - 1) return rejected("email must have a domain (e.g. user@example.com)");
    return accepted(raw);
}

SlotValidationResult checkDate(const std::string& raw, bool mustBeFuture, std::chrono::system_clock::time_point now) {
    if (!isValidISODate(raw)) return rejected("date must be in ISO 8601 format YYYY-MM-DD (got '" + raw + "')");
    if (mustBeFuture && raw <= todayISO(now)) return rejected("date must be in the future (got '" + raw + "')");
    return accepted(raw);
}

// "9:30" → "09:30".
SlotValidationResult checkTime(const std::string& raw) {
    if (!isValidISOTime(raw)) return rejected("time must be in HH:MM format (got '" + raw + "')");
    return accepted(raw.size() == 4 ? "0" + raw : raw);
}

// Any text: the LLM is asked for ISO 8601. With a time ("2026-11-06T17:00"), the future is later
// than now to the minute: later today counts. A date alone must be a later day, as in checkDate.
SlotValidationResult checkDateTime(const std::string& raw, bool mustBeFuture, std::chrono::system_clock::time_point now) {
    if (raw.empty()) return rejected("datetime must be a valid ISO 8601 datetime");
    const bool hasTime = raw.size() >= 16 && raw[10] == 'T';
    const bool future = hasTime ? raw.substr(0, 16) > localISO(now, "%Y-%m-%dT%H:%M") : raw.substr(0, 10) > todayISO(now);
    if (mustBeFuture && !future) return rejected("datetime must be in the future (got '" + raw + "')");
    return accepted(raw);
}

SlotValidationResult checkNumber(const std::string& raw, const SlotConstraints& constraints) {
    try {
        const double value = std::stod(raw);
        if (value < constraints.min || value > constraints.max)
            return rejected("value " + raw + " is outside allowed range [" + std::to_string(constraints.min) + ", " +
                            std::to_string(constraints.max) + "]");
        return accepted(value);
    } catch (...) {
        return rejected("'" + raw + "' is not a valid number");
    }
}

SlotValidationResult checkInteger(const std::string& raw, const SlotConstraints& constraints) {
    try {
        const long long value = std::stoll(raw);
        if (static_cast<double>(value) < constraints.min || static_cast<double>(value) > constraints.max)
            return rejected("value " + raw + " is outside allowed range");
        return accepted(value);
    } catch (...) {
        return rejected("'" + raw + "' is not a valid integer");
    }
}

SlotValidationResult checkBoolean(const std::string& raw) {
    const std::string lower = toLower(raw);
    if (lower == "yes" || lower == "true" || lower == "1" || lower == "on") return accepted(true);
    if (lower == "no" || lower == "false" || lower == "0" || lower == "off") return accepted(false);
    return rejected("'" + raw + "' is not a boolean (yes/no/true/false)");
}

// One of the allowed values, whatever its case.
SlotValidationResult checkEnum(const std::string& raw, const std::vector<std::string>& allowedValues) {
    const std::string lower = toLower(raw);
    for (const auto& value : allowedValues)
        if (toLower(value) == lower) return accepted(value);
    return rejected("'" + raw + "' is not valid - must be one of: " + joined(allowedValues));
}

} // namespace

SlotValidationResult GoalState::validateAndNormalize(const GoalSlot& slot, const std::string& raw) const {
    if (slot.validator) return slot.validator(nlohmann::json(raw));
    const auto& constraints = slot.constraints;
    const auto now = _now.value_or(std::chrono::system_clock::now());
    switch (slot.type) {
    case SlotType::STRING: return accepted(raw);
    case SlotType::PHONE: return checkPhone(raw);
    case SlotType::EMAIL: return checkEmail(raw);
    case SlotType::DATE: return checkDate(raw, constraints.mustBeFuture, now);
    case SlotType::TIME: return checkTime(raw);
    case SlotType::DATETIME: return checkDateTime(raw, constraints.mustBeFuture, now);
    case SlotType::NUMBER: return checkNumber(raw, constraints);
    case SlotType::INTEGER: return checkInteger(raw, constraints);
    case SlotType::BOOLEAN: return checkBoolean(raw);
    case SlotType::ENUM: return checkEnum(raw, constraints.allowedValues);
    case SlotType::OBJECT:   // from updateSlot(), which has only text: it may be JSON
        try {
            return validateObject(slot, nlohmann::json::parse(raw));
        } catch (...) {
            return rejected("slot '" + slot.name + "' is an OBJECT type - use update_object_slot instead");
        }
    case SlotType::COMPOSITE: return rejected("use dot notation (e.g. '" + slot.name + ".field') for COMPOSITE slots");
    }
    return rejected("unknown slot type");
}

SlotValidationResult GoalState::validateObject(const GoalSlot& slot,
                                                const nlohmann::json& obj) const {
    if (slot.validator) return slot.validator(obj);

    if (!obj.is_object())
        return {false, {}, "expected a JSON object for slot '" + slot.name + "'"};

    for (const auto& field : slot.constraints.objectSchema) {
        if (!field.required) continue;
        if (!obj.contains(field.name))
            return {false, {}, "missing required field '" + field.name + "' in slot '" + slot.name + "'"};

        const auto& val = obj[field.name];
        bool typeOk = false;
        if      (field.jsonType == "string")  typeOk = val.is_string();
        else if (field.jsonType == "number")  typeOk = val.is_number();
        else if (field.jsonType == "integer") typeOk = val.is_number_integer();
        else if (field.jsonType == "boolean") typeOk = val.is_boolean();
        else                                   typeOk = true; // unknown type - accept

        if (!typeOk)
            return {false, {}, "field '" + field.name + "' must be " + field.jsonType
                    + " in slot '" + slot.name + "'"};
    }
    return {true, obj, ""};
}

//  Public update API 

SlotValidationResult GoalState::updateSlot(const std::string& dotPath, const std::string& rawValue) {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    GoalSlot* slot = findSlot(dotPath);
    if (!slot) {
        return {false, {}, "unknown slot '" + dotPath + "'"};
    }
    auto result = validateAndNormalize(*slot, rawValue);
    if (result.valid) {
        slot->value = result.normalizedValue;
        _summaryCacheDirty = true;
        _confirmed = false;
        spdlog::info("[GoalState] Slot '{}' set to: {}", dotPath, result.normalizedValue.dump());
    }
    return result;
}

SlotValidationResult GoalState::updateObjectSlot(const std::string& name, const nlohmann::json& obj) {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    GoalSlot* slot = findSlot(name);
    if (!slot) {
        return {false, {}, "unknown slot '" + name + "'"};
    }
    if (slot->type != SlotType::OBJECT) {
        return {false, {}, "slot '" + name + "' is not an OBJECT type - use update_slot instead"};
    }
    auto result = validateObject(*slot, obj);
    if (result.valid) {
        slot->value = obj;
        _summaryCacheDirty = true;
        _confirmed = false;
        spdlog::info("[GoalState] Object slot '{}' set to: {}", name, obj.dump());
    }
    return result;
}

bool GoalState::prefillSlot(const std::string& dotPath, const nlohmann::json& value) {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    GoalSlot* slot = findSlot(dotPath);
    if (!slot) {
        spdlog::warn("[GoalState] prefillSlot: unknown slot '{}'", dotPath);
        return false;
    }
    slot->value = value;
    _summaryCacheDirty = true;
    _confirmed = false;
    spdlog::info("[GoalState] Slot '{}' pre-filled: {}", dotPath, value.dump());
    return true;
}

bool GoalState::clearSlot(const std::string& dotPath) {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    GoalSlot* slot = findSlot(dotPath);
    if (!slot) return false;
    slot->value.reset();
    for (auto& sub : slot->subSlots) sub.value.reset();
    _summaryCacheDirty = true;
    _confirmed = false;
    return true;
}

//  Completion checks 

std::vector<std::string> GoalState::missingSlots() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    std::vector<std::string> missing;
    for (const auto& slot : _slots)
        if (isRequired(slot) && !isCollected(slot)) missing.push_back(slot.name);
    return missing;
}

bool GoalState::isConfirmed() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    return _confirmed;
}

void GoalState::setConfirmed(bool confirmed) {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    _confirmed = confirmed;
}

bool GoalState::isComplete() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    for (const auto& slot : _slots) {
        if (isRequired(slot) && !isCollected(slot)) return false;
    }
    return true;
}

bool GoalState::isAwaitingConfirmation() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    return _awaitingConfirmation;
}

void GoalState::setAwaitingConfirmation(bool v) {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    _awaitingConfirmation = v;
}

int GoalState::confirmationAttempts() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    return _confirmationAttempts;
}

void GoalState::incrementConfirmationAttempts() {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    ++_confirmationAttempts;
}

int GoalState::repromptCount() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    return _repromptCount;
}

void GoalState::incrementRepromptCount() {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    ++_repromptCount;
}

const GoalDefinition& GoalState::definition() const {
    return _definition;
}

//  Slot value access (condition predicates) 

std::string GoalState::slotValueStr(const std::string& name) const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    const GoalSlot* slot = findSlot(name);
    if (!slot || !slot->value.has_value()) return "";
    if (slot->value->is_string()) return slot->value->get<std::string>();
    return slot->value->dump();
}

nlohmann::json GoalState::slotValueJson(const std::string& name) const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    const GoalSlot* slot = findSlot(name);
    if (!slot || !slot->value.has_value()) return nullptr;
    return *slot->value;
}

//  Prompt summary helpers 

namespace {

// " - range: 1 to any"; empty when there is no limit.
std::string describeRange(const SlotConstraints& constraints) {
    constexpr double unlimited = std::numeric_limits<double>::infinity();
    const bool hasMin = constraints.min != -unlimited, hasMax = constraints.max != unlimited;
    if (!hasMin && !hasMax) return {};
    auto limit = [](bool set, double value) { return set ? std::to_string(static_cast<long long>(value)) : std::string("any"); };
    return " - range: " + limit(hasMin, constraints.min) + " to " + limit(hasMax, constraints.max);
}

std::string describeObject(const SlotConstraints& constraints) {
    std::vector<std::string> fields;
    for (const auto& field : constraints.objectSchema)
        fields.push_back(field.name + " (" + field.jsonType + (field.required ? ", required" : ", optional") + ")");
    return "OBJECT - use update_object_slot; fields: " + joined(fields);
}

} // namespace

std::string GoalState::describeMissingSlot(const GoalSlot& slot) const {
    const auto& constraints = slot.constraints;
    std::string kind;
    switch (slot.type) {
    case SlotType::ENUM: kind = "ENUM - must be one of: " + joined(constraints.allowedValues); break;
    case SlotType::DATE:
        kind = std::string("DATE - ISO 8601 YYYY-MM-DD") + (constraints.mustBeFuture ? ", must be a future date" : "");
        break;
    case SlotType::TIME: kind = "TIME - HH:MM"; break;
    case SlotType::DATETIME:
        kind = std::string("DATETIME - ISO 8601") + (constraints.mustBeFuture ? ", must be in the future" : "");
        break;
    case SlotType::NUMBER: kind = "NUMBER" + describeRange(constraints); break;
    case SlotType::INTEGER: kind = "INTEGER" + describeRange(constraints); break;
    case SlotType::BOOLEAN: kind = "BOOLEAN - yes/no"; break;
    case SlotType::PHONE: kind = "PHONE"; break;
    case SlotType::EMAIL: kind = "EMAIL"; break;
    case SlotType::OBJECT: kind = describeObject(constraints); break;
    case SlotType::COMPOSITE: kind = describeComposite(slot); break;
    default: break;
    }
    return "- " + slot.name + ": " + slot.description + (kind.empty() ? "" : " (" + kind + ")");
}

std::string GoalState::describeComposite(const GoalSlot& slot) const {
    std::vector<std::string> collected, missing;
    for (const auto& sub : slot.subSlots) {
        if (sub.value.has_value()) collected.push_back(sub.name + "=" + sub.value->dump());
        else if (isRequired(sub)) missing.push_back(sub.name);
    }
    std::string text = "COMPOSITE - use update_slot with dot path";
    if (!collected.empty()) text += "; collected: " + joined(collected);
    if (!missing.empty()) text += "; still needed: " + joined(missing);
    return text;
}

std::string GoalState::describeCollectedSlot(const GoalSlot& slot) const {
    if (slot.type == SlotType::COMPOSITE) {
        nlohmann::json obj = nlohmann::json::object();
        for (const auto& sub : slot.subSlots) {
            if (sub.value.has_value()) obj[sub.name] = *sub.value;
        }
        return "- " + slot.name + ": " + obj.dump();
    }
    if (slot.value.has_value()) {
        return "- " + slot.name + ": " + slot.value->dump();
    }
    return "";
}

void GoalState::rebuildSummaryCache() const {
    std::string missing, collected;
    for (const auto& slot : _slots) {
        bool collected_ = isCollected(slot);
        if (isRequired(slot) && !collected_) {
            if (!missing.empty()) missing += "\n";
            missing += describeMissingSlot(slot);
        }
        if (collected_) {
            std::string line = describeCollectedSlot(slot);
            if (!line.empty()) {
                if (!collected.empty()) collected += "\n";
                collected += line;
            }
        }
    }
    _cachedMissing     = missing.empty()   ? "(none)"     : missing;
    _cachedCollected   = collected.empty() ? "(none yet)" : collected;
    _summaryCacheDirty = false;
}

std::string GoalState::missingSlotsSummary() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    if (_summaryCacheDirty) rebuildSummaryCache();
    return _cachedMissing;
}

std::string GoalState::collectedSlotsSummary() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    if (_summaryCacheDirty) rebuildSummaryCache();
    return _cachedCollected;
}

//  Full JSON export 

nlohmann::json GoalState::collectSlotJson(const GoalSlot& slot) const {
    if (slot.type == SlotType::COMPOSITE) {
        nlohmann::json obj = nlohmann::json::object();
        for (const auto& sub : slot.subSlots) {
            if (sub.value.has_value()) obj[sub.name] = *sub.value;
        }
        return obj;
    }
    return slot.value.has_value() ? *slot.value : nlohmann::json(nullptr);
}

nlohmann::json GoalState::toJson() const {
    std::lock_guard<std::recursive_mutex> lock(_mutex);
    nlohmann::json out = nlohmann::json::object();
    for (const auto& slot : _slots) {
        if (isCollected(slot)) {
            out[slot.name] = collectSlotJson(slot);
        }
    }
    return out;
}

} // namespace goal
} // namespace va
