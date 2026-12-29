#include "flow/FlowRuntime.h"

#include "AgentDefinition.h"

#include "flow/ExamplePattern.h"
#include "flow/SlotExtraction.h"
#include "nlu/Language.h"
#include "goal/GoalState.h"

#include <google/protobuf/util/json_util.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

#include <cctype>
#include <cstdlib>
#include <ctime>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace va {
namespace flow {

namespace {
// An entity value as a slot keeps it: a composite's struct as JSON ({"make": "toyota", ...}).
std::string slotText(const Value& value) {
    if (value.kind_case() != Value::kStructValue) return toText(value);
    std::string json;
    (void)google::protobuf::util::MessageToJsonString(value.struct_value(), &json);
    return json;
}

// A number, or a string that reads entirely as one ("15"); nullopt otherwise.
std::optional<double> numberIn(const Value& value) {
    if (value.kind_case() == Value::kNumberValue) return value.number_value();
    if (value.kind_case() != Value::kStringValue || value.string_value().empty()) return std::nullopt;
    char* end = nullptr;
    const double number = std::strtod(value.string_value().c_str(), &end);
    if (end == value.string_value().c_str() || *end != '\0') return std::nullopt;
    return number;
}

// "$session.tier" → {"session", "tier"}; set keys were checked when the agent loaded.
Path splitReference(const std::string& key) {
    auto expression = Expression::parse(key);
    const Path* path = expression ? expression->reference() : nullptr;
    return path ? *path : Path{};
}


std::string trim(const std::string& text) {
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
}

std::string joined(const std::vector<std::string>& texts, const std::string& separator) {
    std::string all;
    for (const auto& text : texts) all += (all.empty() ? "" : separator) + text;
    return all;
}

nlohmann::json toJson(const Value& value) {
    std::string json;
    if (!google::protobuf::util::MessageToJsonString(value, &json).ok()) return nullptr;
    return nlohmann::json::parse(json, nullptr, false);
}

Value fromJson(const nlohmann::json& json) {
    Value value;
    if (!google::protobuf::util::JsonStringToMessage(json.dump(), &value).ok()) return nullValue();
    return value;
}
constexpr size_t maxSlotChoices = 5;   // a slot with more values offers no buttons

using Expectation = vasdk::flow::Expectation;

// `text` with each {name} replaced: "What's the {slot}?".
std::string withValues(std::string text, const std::vector<std::pair<std::string, std::string>>& values) {
    for (const auto& [name, value] : values) {
        const std::string key = "{" + name + "}";
        for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + value.size()))
            text.replace(at, key.size(), value);
    }
    return text;
}

// The derived expectation, with the fields `given` sets in place of its own.
Expectation merged(Expectation derived, const Expectation& given) {
    std::vector<const google::protobuf::FieldDescriptor*> fields;
    given.GetReflection()->ListFields(given, &fields);
    for (const auto* field : fields)
        if (field->is_repeated()) derived.GetReflection()->ClearField(&derived, field);
    derived.MergeFrom(given);
    return derived;
}

// What a form slot's answer is, from its type, then its own expect.
Expectation slotExpectation(const vasdk::goal::Slot& slot) {
    using Slot = vasdk::goal::Slot;
    Expectation expectation;
    expectation.set_mode(Expectation::SLOT);
    expectation.set_slot(slot.name());
    if (slot.entity().empty()) {
        if (slot.type() == Slot::PHONE) {
            expectation.set_mode(Expectation::DIGITS);
            expectation.set_min_digits(7);   // as GoalState accepts: 7 or 10, or 11 starting with 1
            expectation.set_max_digits(11);
        }
        if (slot.type() == Slot::PHONE || slot.type() == Slot::INTEGER || slot.type() == Slot::NUMBER)
            expectation.set_keyboard(Expectation::NUMERIC);
        if (slot.type() == Slot::EMAIL) expectation.set_keyboard(Expectation::EMAIL);
        if (slot.type() == Slot::BOOLEAN) expectation.set_mode(Expectation::YES_NO);
    }
    if (slot.sensitive()) expectation.set_secure_entry(true);
    return merged(std::move(expectation), slot.expect());
}

// "phone_number" → "phone number": how a slot is named when spoken.
std::string spokenName(const std::string& name) {
    std::string spoken = name;
    std::replace(spoken.begin(), spoken.end(), '_', ' ');
    return spoken;
}

// The system entity a slot's type reads (extractSlotValue), when its values can't be mistaken for other words.
std::string systemEntityOf(vasdk::goal::Slot::Type type) {
    using Slot = vasdk::goal::Slot;
    switch (type) {
    case Slot::DATE: return "sys.date";
    case Slot::TIME: return "sys.time";
    case Slot::DATETIME: return "sys.datetime";
    case Slot::PHONE: return "sys.phone";
    case Slot::EMAIL: return "sys.email";
    default: return {};
    }
}

// How a value of an entity is said: its spoken form, else the value itself.
const std::string& spokenForm(const vasdk::nlu::EntityValue& value) {
    return value.spoken().empty() ? value.value() : value.spoken();
}

// How well the words fit an intent; 0 when they don't.
float scoreOf(const nlu::NluResult& understood, const std::string& intent) {
    for (const auto& match : understood.intents)
        if (match.intent == intent) return match.score;
    return 0.0f;
}

// The texts as a list value; an unset value when there are none.
Value listOf(const std::vector<std::string>& texts) {
    Value list;
    for (const auto& text : texts) *list.mutable_list_value()->add_values() = stringValue(text);
    return list;
}

// The field that `path` names at `index`, and what the rest of the path reads in it.
Value fieldAt(const google::protobuf::Struct& fields, const Path& path, size_t index) {
    const auto found = fields.fields().find(path.size() > index ? path[index] : "");
    return found == fields.fields().end() ? nullValue() : valueAt(found->second, path, index + 1);
}

// `value` as a session param of `type` keeps it: a number or a truth value as text, "15" as a number.
Value convertedTo(vasdk::flow::SessionParam::Type type, const Value& value) {
    if (type == vasdk::flow::SessionParam::STRING &&
        (value.kind_case() == Value::kNumberValue || value.kind_case() == Value::kBoolValue))
        return stringValue(toText(value));
    if (type == vasdk::flow::SessionParam::NUMBER && value.kind_case() == Value::kStringValue)
        if (const auto number = numberIn(value)) return numberValue(*number);
    return value;
}

// What the LLM is told of how to answer: a JSON object with only the fields that apply.
std::string llmAnswerFormat(bool speaks, const std::string& targets, bool fillsSlots) {
    std::vector<std::string> fields;
    if (speaks) fields.push_back("\"say\": \"<your reply, spoken: no lists or markup; short unless the instructions say otherwise>\"");
    if (!targets.empty()) fields.push_back("\"goto\": \"<" + targets + ", or empty to stay>\"");
    if (fillsSlots) fields.push_back("\"slots\": {\"<slot>\": \"<the user's own words for its value>\"}");
    std::string format = "\nReply with only a JSON object:\n{" + joined(fields, ", ") + "}";
    if (fillsSlots) format += "\nPut only values the user gave in slots; never guess one.";
    return format;
}

// The LLM's answer as its JSON object; plain words are its reply when it may speak; null for neither.
nlohmann::json readLlmAnswer(const std::string& answer, bool speaks) {
    const auto parsed = nlohmann::json::parse(llm::jsonObjectIn(answer), nullptr, false);
    if (parsed.is_object()) return parsed;
    const auto text = trim(answer);
    if (!speaks || text.empty()) return nullptr;
    return {{"say", text}};
}

// A text field of the LLM's answer; empty when it isn't there or isn't text.
std::string textField(const nlohmann::json& answer, const char* name) {
    const auto found = answer.find(name);
    return found != answer.end() && found->is_string() ? found->get<std::string>() : std::string();
}

// Adds to the reply: to its last part when spoken alike, else as a part of its own.
void append(Reply& reply, const std::string& more, bool interruptible = true, const std::string& ssml = {},
            const std::string& voice = {}, float speed = 0,
            std::optional<vasdk::engine::Backchannel::BargeInDecision> bargeInDecision = std::nullopt) {
    if (more.empty()) return;
    if (!reply.text.empty()) reply.text += " ";
    reply.text += more;
    auto& segments = reply.segments;
    if (!segments.empty() && ssml.empty() && segments.back().ssml.empty() && segments.back().interruptible == interruptible &&
        segments.back().voice == voice && segments.back().speed == speed && segments.back().bargeInDecision == bargeInDecision) {
        segments.back().text += " " + more;
        return;
    }
    segments.push_back({more, ssml, interruptible, voice, speed, bargeInDecision});
}

// "<speak>Hi <break time='1s'/>there</speak>" → "Hi there": what a voice without SSML says.
std::string withoutTags(const std::string& ssml) {
    std::string text;
    bool inTag = false, space = false;
    for (const char c : ssml) {
        if (c == '<') inTag = true;
        else if (c == '>') inTag = false, space = true;
        else if (inTag) continue;
        else if (std::isspace(static_cast<unsigned char>(c))) space = true;
        else {
            if (space && !text.empty()) text += ' ';
            space = false;
            text += c;
        }
    }
    return text;
}

// A page's params for its C++ page type; an empty message when it takes none.
const google::protobuf::Message& paramsOf(const CompiledAgent::PageExtensions& extensions) {
    return extensions.params ? *extensions.params : vasdk::flow::End::default_instance();
}
} // namespace

//  TurnContext: what C++ steps, page types and envelopes see of the conversation

Value TurnContext::lookup(const std::string& reference) const {
    const auto expression = Expression::parse(reference);
    const Path* path = expression ? expression->reference() : nullptr;
    return path ? _runtime.lookup(*path) : nullValue();
}
void TurnContext::set(const std::string& key, const Value& value) { _runtime.store(key, value); }
const std::string& TurnContext::text() const { return _runtime._inputText; }
void TurnContext::setText(std::string text) {
    _runtime._inputText = std::move(text);
    _runtime._understood.reset();
}
void TurnContext::say(const std::string& text) { append(_reply, text); }
std::string TurnContext::render(const std::string& text) const { return _runtime.render(text); }
void TurnContext::goTo(const std::string& target) { _target = target; }
const std::string& TurnContext::replyText() const { return _reply.text; }
const EntityCatalog& TurnContext::entities() const { return _runtime._agent->entities(); }

bool TurnContext::apply(const vasdk::flow::StepOutcome& outcome, std::string* error) {
    const auto session = _runtime._session;
    const auto pageLocals = _runtime._pageLocals;
    const auto form = _runtime._form;
    auto refuse = [&](const std::string& why) {
        _runtime._session = session;
        _runtime._pageLocals = pageLocals;
        _runtime._form = form;
        spdlog::error("[FlowRuntime] step outcome refused on page \"{}\": {}", _runtime.pageName(), why);
        if (error) *error = why;
        return false;
    };
    std::string problem;
    for (const auto& [key, value] : outcome.set())
        if (!_runtime.store(key, value, &problem)) return refuse(problem);
    for (const auto& key : outcome.unset())
        if (!_runtime.store(key, nullValue(), &problem)) return refuse(problem);
    if (!outcome.goto_().empty() && !_runtime.toTarget(outcome.goto_(), "goto").moves())
        return refuse("unknown target \"" + outcome.goto_() + "\"");
    for (const auto& text : outcome.say()) append(_reply, text);
    if (outcome.has_ask())
        ask(outcome.ask().question(), {outcome.ask().choices().begin(), outcome.ask().choices().end()}, outcome.ask().expect());
    if (!outcome.goto_().empty()) _target = outcome.goto_();
    return true;
}
std::string TurnContext::flowName() const { return _runtime.flowName(); }
std::string TurnContext::pageName() const { return _runtime.pageName(); }

void TurnContext::ask(const std::string& question, const std::vector<vasdk::flow::Choice>& choices,
                      const vasdk::flow::Expectation& expect) {
    append(_reply, question);
    _runtime._lastQuestion = question;
    _runtime._questionChoices = choices;
    Expectation derived;
    derived.set_mode(choices.empty() ? Expectation::OPEN : Expectation::CHOICE);
    _runtime._expectation = merged(std::move(derived), expect);
    _reply.expectsReply = true;
    _runtime.offerChoices(_reply);
}

FlowRuntime::Form::Form() = default;
FlowRuntime::Form::Form(Form&& other) noexcept = default;
FlowRuntime::Form& FlowRuntime::Form::operator=(Form&& other) noexcept = default;
FlowRuntime::Form::~Form() = default;
FlowRuntime::Form::Form(const Form& other)
    : goal(other.goal), state(other.state ? std::make_unique<goal::GoalState>(*other.state) : nullptr),
      asking(other.asking), awaitingConfirmation(other.awaitingConfirmation), awaitingChange(other.awaitingChange),
      failed(other.failed), reprompts(other.reprompts) {}
FlowRuntime::Form& FlowRuntime::Form::operator=(const Form& other) {
    if (this != &other) *this = Form(other);
    return *this;
}

FlowRuntime::FlowRuntime(std::shared_ptr<const CompiledAgent> agent) : _agent(std::move(agent)) {
    for (const auto& param : _agent->definition().session_params()) {
        Value initial = param.has_default_() ? param.default_() : nullValue();
        (*_session.mutable_fields())[param.name()] = initial;
    }
}

bool FlowRuntime::setSessionParam(const std::string& name, const Value& value, std::string* error) {
    using Param = vasdk::flow::SessionParam;
    const auto* param = _agent->sessionParam(name);
    if (!param) {
        if (error) *error = "no session param \"" + name + "\" is declared";
        return false;
    }
    Value stored = convertedTo(param->type(), value);
    if (!fitsType(param->type(), stored)) {
        if (error) *error = "\"" + toText(value) + "\" doesn't fit session param \"" + name + "\" (" + Param::Type_Name(param->type()) + ")";
        return false;
    }
    _refusedOutOfRange = false;
    if (param->type() == Param::ENUM && stored.kind_case() == Value::kStringValue) {
        if (!fitEnum(*param, stored)) {
            if (error) *error = "\"" + toText(value) + "\" isn't one of session param \"" + name + "\"'s values (" + param->entity() + ")";
            return false;
        }
    } else if (param->type() == Param::NUMBER && stored.kind_case() == Value::kNumberValue) {
        if (!fitBounds(*param, stored)) {
            if (error) *error = toText(value) + " is outside session param \"" + name + "\"'s min and max";
            return false;
        }
    }
    (*_session.mutable_fields())[name] = stored;
    return true;
}

// An ENUM keeps one of its values: a synonym is stored as its value. False for any other.
bool FlowRuntime::fitEnum(const vasdk::flow::SessionParam& param, Value& stored) {
    const auto index = enumIndex(param, stored);
    if (!index) {
        _refusedOutOfRange = param.out_of_range() == vasdk::flow::SessionParam::REJECT;
        return false;
    }
    stored = stringValue(enumValues(param)[*index].value());
    return true;
}

// A bounded NUMBER outside its min and max, as its out_of_range says: ALLOW as given, CLAMP the
// nearest bound, REJECT not at all (false).
bool FlowRuntime::fitBounds(const vasdk::flow::SessionParam& param, Value& stored) {
    if (param.min().empty() && param.max().empty()) return true;
    const auto bounds = numberBounds(param);
    const double number = stored.number_value();
    const bool below = bounds.min && number < *bounds.min;
    const bool above = bounds.max && number > *bounds.max;
    if (!below && !above) return true;
    if (param.out_of_range() == vasdk::flow::SessionParam::REJECT) {
        _refusedOutOfRange = true;
        return false;
    }
    if (param.out_of_range() == vasdk::flow::SessionParam::CLAMP) stored = numberValue(below ? *bounds.min : *bounds.max);
    return true;
}

FlowRuntime::NumberBounds FlowRuntime::numberBounds(const vasdk::flow::SessionParam& param) const {
    auto read = [this](const std::string& expression) -> std::optional<double> {
        if (expression.empty()) return std::nullopt;
        const auto number = numberIn(evaluate(expression));
        return number;
    };
    NumberBounds bounds;
    bounds.min = read(param.min());
    bounds.max = read(param.max());
    if (const auto step = read(param.step()); step && *step > 0) bounds.step = *step;
    return bounds;
}

std::vector<vasdk::nlu::EntityValue> FlowRuntime::enumValues(const vasdk::flow::SessionParam& param) const {
    return _agent->entities().values(entityName(param.entity()), _dynamicEntities);
}

// Where `value` is among an ENUM's values: by its value or one of its synonyms, ignoring case.
std::optional<size_t> FlowRuntime::enumIndex(const vasdk::flow::SessionParam& param, const Value& value) const {
    if (value.kind_case() != Value::kStringValue) return std::nullopt;
    auto same = [](const std::string& a, const std::string& b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
                   return std::tolower(x) == std::tolower(y);
               });
    };
    const auto values = enumValues(param);
    for (size_t i = 0; i < values.size(); ++i) {
        if (same(values[i].value(), value.string_value())) return i;
        for (const auto& synonym : values[i].synonyms())
            if (same(synonym, value.string_value())) return i;
    }
    return std::nullopt;
}

// $bounds.<param>.<field>: a NUMBER's min, max, step, at_min and at_max; an ENUM's first and last
// values as min and max, its values, the index of the one it holds, and that one's attributes.
Value FlowRuntime::boundsValue(const vasdk::flow::SessionParam& param, const Path& path) const {
    const std::string field = path.size() > 2 ? path[2] : "";
    const Value current = sessionParam(param.name());
    if (param.type() == vasdk::flow::SessionParam::ENUM) {
        const auto values = enumValues(param);
        const auto index = enumIndex(param, current);
        if (field == "values") {
            Value list;
            for (const auto& value : values) *list.mutable_list_value()->add_values() = stringValue(value.value());
            return list;
        }
        if (values.empty()) return nullValue();
        if (field == "min") return stringValue(values.front().value());
        if (field == "max") return stringValue(values.back().value());
        if (field == "index") return index ? numberValue(static_cast<double>(*index)) : nullValue();
        if (field == "at_min") return boolValue(index && *index == 0);
        if (field == "at_max") return boolValue(index && *index + 1 == values.size());
        if (field == "attributes" && index) {
            Value attributes;
            *attributes.mutable_struct_value() = values[*index].attributes();
            return valueAt(attributes, path, 3);
        }
        return nullValue();
    }
    const auto bounds = numberBounds(param);
    const auto number = numberIn(current);
    if (field == "min") return bounds.min ? numberValue(*bounds.min) : nullValue();
    if (field == "max") return bounds.max ? numberValue(*bounds.max) : nullValue();
    if (field == "step") return numberValue(bounds.step);
    if (field == "at_min") return boolValue(number && bounds.min && *number <= *bounds.min);
    if (field == "at_max") return boolValue(number && bounds.max && *number >= *bounds.max);
    return nullValue();
}

Value FlowRuntime::sessionParam(const std::string& name) const {
    const auto found = _session.fields().find(name);
    return found == _session.fields().end() ? nullValue() : found->second;
}

bool FlowRuntime::setEntityValues(const std::string& name, std::vector<vasdk::nlu::EntityValue> values,
                                  std::string* error) {
    const auto* type = _agent->entities().type(name);
    if (!type || !type->dynamic()) {
        if (error) *error = "entity \"" + name + "\" is not a dynamic list entity";
        return false;
    }
    _dynamicEntities[name] = std::move(values);
    return true;
}

// What a $reference reads now, by its root; null for what isn't there. spoken: entity values and
// dates as replies say them.
Value FlowRuntime::resolve(const Path& path, bool spoken) const {
    const std::string& root = path[0];
    const std::string field = path.size() > 1 ? path[1] : "";
    if (root == "session") return fieldAt(_session, path, 1);
    if (root == "page" && field == "name") return stringValue(pageName());
    if (root == "page" && field == "locals" && path.size() > 2) return fieldAt(_pageLocals, path, 2);
    if (root == "input" && field == "text") return stringValue(_inputText);
    if (root == "input" && field == "digit_count") return numberValue(static_cast<double>(digitCount(_inputText)));
    if (root == "nlu") return resolveUnderstanding(path, field, spoken);
    if (root == "entity") return _entity ? entityField(*_entity, path, 1, spoken) : nullValue();
    if (root == "entities") return listOf(_agent->entities().spokenValues(field, _dynamicEntities));
    if (root == "context" && _context) return fieldAt(_context(), path, 1);
    if (root == "bounds") {
        const auto* param = _agent->sessionParam(field);
        return param ? boundsValue(*param, path) : nullValue();
    }
    if (root == "trigger" && _trigger) return resolveTrigger(path, field);
    if (root == "params" && started()) return valueAt(_agent->extensions(_position).paramsValue, path, 1);
    if (root == "form" && _form) return resolveForm(path, field, spoken);
    return nullValue();
}

// $nlu.*: the matched intent, how it was understood, and the entities in the words.
Value FlowRuntime::resolveUnderstanding(const Path& path, const std::string& field, bool spoken) const {
    if (field == "intent") return _intent.empty() ? nullValue() : stringValue(_intent);
    if (field == "entities" && path.size() > 2) {
        const auto match = _agent->entities().find(path[2], _inputText, _dynamicEntities, now());
        return match ? entityField(*match, path, 3, spoken) : nullValue();
    }
    if (!_understood) return nullValue();
    if (field == "stage") return stringValue(_understood->stage);
    if (field == "alternatives") return listOf(_alternatives);
    if (field == "confidence")
        for (const auto& match : _understood->intents)
            if (match.intent == _intent) return numberValue(match.confidence);
    return nullValue();
}

// $trigger.*: the name and the payload of the trigger being delivered.
Value FlowRuntime::resolveTrigger(const Path& path, const std::string& field) const {
    if (field == "name") return stringValue(_trigger->first);
    if (field != "payload") return nullValue();
    Value payload;
    *payload.mutable_struct_value() = _trigger->second;
    return valueAt(payload, path, 2);
}

// $form.*: how far the form is, or a slot's value.
Value FlowRuntime::resolveForm(const Path& path, const std::string& field, bool spoken) const {
    if (field == "complete") return boolValue(_form->state->isComplete());
    if (field == "confirmed") return boolValue(_form->state->isConfirmed());
    if (field == "failed") return boolValue(_form->failed);
    const Value value = slotValue(*_form->state, field);
    const auto* slot = findSlot(*_form->goal, field);
    if (!slot) return valueAt(value, path, 2);
    if (spoken && path.size() == 2)
        if (const auto said = spokenSlotValue(*slot, value)) return stringValue(*said);
    if (slot->entity().empty() || value.kind_case() == Value::kNullValue) return valueAt(value, path, 2);
    return entityField(describeSlotValue(entityName(slot->entity()), value), path, 2, spoken);
}

// A slot's list as a reply says it ("an oil change and a tire repair"), or its date or time
// ("2026-11-10" → "Tuesday, November 10th", "15:30" → "3:30 PM"); nullopt for any other value.
std::optional<std::string> FlowRuntime::spokenSlotValue(const vasdk::goal::Slot& slot, const Value& value) const {
    using Slot = vasdk::goal::Slot;
    const auto& language = _agent->languages().speaking();
    if (value.kind_case() == Value::kListValue) {
        std::vector<std::string> items;
        for (const auto& item : value.list_value().values())
            items.push_back(slot.entity().empty() ? toText(item) : describeSlotValue(entityName(slot.entity()), item).spoken);
        return language.spokenList(items);
    }
    if (!slot.entity().empty() || value.kind_case() != Value::kStringValue) return std::nullopt;
    const auto& text = value.string_value();
    std::string said;
    if (slot.type() == Slot::DATE) said = language.spokenDate(text);
    else if (slot.type() == Slot::TIME) said = language.spokenTime(text);
    else if (slot.type() == Slot::DATETIME) said = language.spokenDateTime(text.substr(0, 16));
    return said.empty() ? std::nullopt : std::make_optional(said);
}

// Writes a value to a set, extract or call_tool key (checked when the agent loaded), or a key
// from C++ (checked here). A null value empties it.
bool FlowRuntime::store(const std::string& key, const Value& value, std::string* error) {
    const Path path = splitReference(key);
    std::string problem;
    if (path.size() == 2 && path[0] == "session") {
        setSessionParam(path[1], value, &problem);
    } else if (path.size() == 3 && path[0] == "page" && path[1] == "locals") {
        if (value.kind_case() == Value::kNullValue) _pageLocals.mutable_fields()->erase(path[2]);
        else (*_pageLocals.mutable_fields())[path[2]] = value;
    } else if (path.size() == 2 && path[0] == "form" && _form &&
               std::any_of(_form->goal->slots().begin(), _form->goal->slots().end(),
                           [&](const auto& slot) { return slot.name() == path[1]; })) {
        if (value.kind_case() == Value::kNullValue) {
            _form->state->clearSlot(path[1]);
        } else {
            _form->state->setNow(now());   // must_be_future counts from the conversation's clock
            if (const auto result = _form->state->updateSlot(path[1], toText(value)); !result.valid) problem = result.errorMessage;
        }
    } else {
        problem = "can't be written: use $session.<declared param>, $page.locals.<name> or, on a form page, $form.<slot>";
    }
    if (problem.empty()) return true;
    if (error) *error = key + ": " + problem;
    else spdlog::error("[FlowRuntime] {}: {}", key, problem);
    return false;
}

// A slot's value in an answer: by its entity, else by its type.
std::optional<std::string> FlowRuntime::readSlot(const vasdk::goal::Slot& slot, const std::string& text) const {
    if (slot.entity().empty()) return extractSlotValue(slot, text, _agent->entities(), now());
    const auto match = _agent->entities().find(entityName(slot.entity()), text, _dynamicEntities, now(), entitySpans(text));
    if (!match) return std::nullopt;
    _slotEntities[match->entity + '\n' + slotText(match->value)] = *match;
    return slotText(match->value);
}

EntityMatch FlowRuntime::describeSlotValue(const std::string& entity, const Value& value) const {
    const auto found = _slotEntities.find(entity + '\n' + slotText(value));
    if (found != _slotEntities.end()) return found->second;
    // A composite's value kept as JSON (a resumed conversation): its parts again, said in order.
    if (value.kind_case() == Value::kStringValue && !value.string_value().empty() && value.string_value().front() == '{') {
        google::protobuf::Struct parts;
        if (google::protobuf::util::JsonStringToMessage(value.string_value(), &parts).ok()) {
            EntityMatch match;
            match.entity = entity;
            *match.value.mutable_struct_value() = parts;
            for (const auto& [name, part] : parts.fields()) match.spoken += (match.spoken.empty() ? "" : " ") + toText(part);
            return match;
        }
    }
    return _agent->entities().describe(entity, value, _dynamicEntities);
}

Value FlowRuntime::evaluate(const std::string& expression) const {
    auto compiled = _agent->expression(expression);
    if (!compiled) compiled = Expression::parse(expression);   // checked when the agent loaded
    if (!compiled) return nullValue();
    return compiled->evaluate([this](const Path& path) { return lookup(path); }, now());
}

bool FlowRuntime::holds(const std::string& condition) const {
    return condition.empty() || isTruthy(evaluate(condition));
}

std::string FlowRuntime::flowName() const { return started() ? _agent->flow(_position).name() : std::string(); }
std::string FlowRuntime::pageName() const { return started() ? _agent->page(_position).name() : std::string(); }

vasdk::flow::ConversationSnapshot FlowRuntime::snapshot() const {
    vasdk::flow::ConversationSnapshot saved;
    if (!started() || _ended) return saved;
    saved.set_flow(flowName());
    saved.set_page(pageName());
    auto& session = *saved.mutable_session()->mutable_fields();
    for (const auto& [name, value] : _session.fields()) {
        const auto* param = _agent->sessionParam(name);
        if (param && !param->sensitive() && value.kind_case() != Value::kNullValue && value.kind_case() != Value::KIND_NOT_SET)
            session[name] = value;
    }
    if (_form) {
        auto* form = saved.mutable_form();
        form->set_goal(_form->goal->name());
        auto& slots = *form->mutable_slots()->mutable_fields();
        for (const auto& slot : _form->goal->slots()) {
            if (slot.sensitive()) continue;
            const auto value = _form->state->slotValueJson(slot.name());
            if (!value.is_null()) slots[slot.name()] = fromJson(value);
        }
    }
    return saved;
}

Reply FlowRuntime::resume(const vasdk::flow::ConversationSnapshot& snapshot, bool* resumed) {
    if (resumed) *resumed = false;
    const auto page = findPage(snapshot.flow(), snapshot.page());
    if (!page) {
        if (!snapshot.flow().empty()) spdlog::info("[FlowRuntime] the saved conversation's page is gone: starting over");
        return start();
    }
    restoreValues(snapshot);
    clearConversation();
    _trigger.reset();
    _form.reset();
    Reply reply;
    _position = *page;   // where the "resumed" handler is looked for
    if (const auto* handler = findHandler("resumed")) run(handler->steps(), reply);
    _position = {};
    moveTo(*page, "resume", reply);
    _resumedSlots.reset();
    finishOpening(reply);
    if (resumed) *resumed = true;
    return reply;
}

// A page by its flow's name and its own; nullopt when the agent has none.
std::optional<CompiledAgent::PageRef> FlowRuntime::findPage(const std::string& flow, const std::string& page) const {
    const auto& flows = _agent->definition().flows();
    for (int flowIndex = 0; flowIndex < flows.size() && !flow.empty(); ++flowIndex) {
        if (flows.Get(flowIndex).name() != flow) continue;
        const auto& pages = flows.Get(flowIndex).pages();
        for (int pageIndex = 0; pageIndex < pages.size(); ++pageIndex)
            if (pages.Get(pageIndex).name() == page) return CompiledAgent::PageRef{flowIndex, pageIndex};
    }
    return std::nullopt;
}

// The saved session params that are still declared, and the form's slots for when its page opens.
void FlowRuntime::restoreValues(const vasdk::flow::ConversationSnapshot& snapshot) {
    for (const auto& [name, value] : snapshot.session().fields()) {
        const auto* param = _agent->sessionParam(name);
        if (param && !param->sensitive()) setSessionParam(name, value, nullptr);
    }
    _resumedSlots.reset();
    if (!snapshot.has_form()) return;
    Value slots;
    *slots.mutable_struct_value() = snapshot.form().slots();
    _resumedSlots.emplace(snapshot.form().goal(), toJson(slots));
}

// Forgets where the last conversation was; the session params stay.
void FlowRuntime::clearConversation() {
    _ended = false;
    _inputText.clear();
    _replyCut = false;
    _stack.clear();
    _offer.reset();
}

// The first reply of a conversation, once its page is entered: the LLM's transcript starts with it.
void FlowRuntime::finishOpening(Reply& reply) {
    runAfterEnvelopes(reply);
    finish(reply);
    _transcript.clear();
    remember(llm::MessageRole::ASSISTANT, reply.text);
}

Reply FlowRuntime::start() {
    Reply reply;
    clearConversation();
    // A session-start trigger whose condition holds takes the place of the start page's entry.
    if (const auto* opening = openingTrigger()) openWith(*opening, reply);
    else moveTo(_agent->startPage(), "start", reply);
    finishOpening(reply);
    return reply;
}

// The first session-start trigger whose condition holds, as $trigger; nullptr, and no $trigger, without one.
const vasdk::flow::Trigger* FlowRuntime::openingTrigger() {
    for (const auto& trigger : _agent->definition().triggers()) {
        if (!trigger.source().has_session_start()) continue;
        _trigger.emplace(trigger.name(), google::protobuf::Struct());
        if (holds(trigger.condition())) return &trigger;
    }
    _trigger.reset();
    return nullptr;
}

// Starts the conversation with a trigger's action: a flow, a page, or something said before the start page.
void FlowRuntime::openWith(const vasdk::flow::Trigger& trigger, Reply& reply) {
    reply.triggers.push_back({trigger.name(), vasdk::flow::STARTED, ""});
    const auto& action = trigger.action();
    if (action.has_start_flow()) {   // into the flow; coming back enters the start page
        enterStartQuietly(reply, "start");
        pushFrame();
        if (!_stack.empty()) _stack.back().reenter = true;
        follow(toTarget("flow:" + action.start_flow(), "trigger:" + trigger.name()), reply);
    } else if (action.has_goto_()) {
        const auto target = _agent->resolve(action.goto_(), _agent->startPage());
        moveTo(target ? *target : _agent->startPage(), "trigger:" + trigger.name(), reply);
    } else {
        sayOne(action.say().text(), &action.say(), reply);
        moveTo(_agent->startPage(), "start", reply);
    }
}

Reply FlowRuntime::handleText(const std::string& text) {
    Reply reply;
    reply.midChat = _languageModelHasConversation;
    // An answer to a sensitive slot isn't kept as said: its words may not match the value masked later.
    remember(llm::MessageRole::USER, privateTurn() ? "(a private answer)" : text);
    if (!_offer || !answerOffer(text, reply)) takeTurn(text, reply);
    runAfterEnvelopes(reply);
    deliverDue(reply);   // a queued trigger whose moment has come, after the reply
    finish(reply);
    remember(llm::MessageRole::ASSISTANT, reply.text);
    return reply;
}

Reply FlowRuntime::selectChoice(int index) {
    if (index < 0 || static_cast<size_t>(index) >= _choices.size()) {
        spdlog::warn("[FlowRuntime] no choice {} to select: the last reply offered {}", index, _choices.size());
        Reply reply;
        reply.matched = false;
        return reply;
    }
    return handleText(_choices[static_cast<size_t>(index)].value);
}

// What the reply expects, and how long to listen after it: a say's own value, the question's,
// else the page's settings, its envelopes', the flow's and the agent's.
void FlowRuntime::finish(Reply& reply) {
    reply.sensitiveValues = sensitiveValues();
    if (reply.expectsReply) {
        reply.expectation = _expectation;
        if (reply.expectation.mode() == Expectation::MODE_UNSET) reply.expectation.set_mode(Expectation::OPEN);
        listenFor(reply);
        _choices = reply.choices;
    } else {
        reply.expectation.set_mode(Expectation::NONE);
        _choices.clear();
    }
    if (reply.followUpListenMs || !started()) return;
    if (reply.expectsReply && reply.expectation.has_follow_up_listen_ms()) {
        reply.followUpListenMs = reply.expectation.follow_up_listen_ms();
        return;
    }
    for (const auto& layer : _agent->layers(_position)) {
        if (layer.settings && layer.settings->has_follow_up_listen_ms()) {
            reply.followUpListenMs = layer.settings->follow_up_listen_ms();
            return;
        }
    }
}

// Answers what the user said. The first that can, does: the page's envelopes and type, a command
// for every page, the form, a route, then knowledge and the LLM.
void FlowRuntime::takeTurn(const std::string& text, Reply& reply) {
    if (!started() || _ended) enterStartQuietly(reply, started() ? "restart" : "start");
    _inputText = text;
    _intent.clear();
    _entity.reset();
    _understood.reset();
    _alternatives.clear();
    if (answerFromEnvelopes(reply)) return;
    _inputText = chosenValue(_inputText);
    if (answerFromPageType(reply) || answerFromSureGlobalRoute(reply)) return;
    const bool answeredForm = formActive() && fillForm(_inputText);
    _replyCut = false;
    if (answeredForm) {
        _misses = 0;
        follow(advanceForm(reply), reply);
        return;
    }
    if (const auto* route = matchRoute()) answerFromRoute(*route, reply);
    else answerUnmatched(reply);
}

// The turn is answered: moves where the outcome says, or stays and asks again.
void FlowRuntime::conclude(Outcome outcome, Reply& reply) {
    _replyCut = false;
    _misses = 0;
    follow(answered(std::move(outcome), reply), reply);
}

// What wraps the page answers first, outermost first: a guard's condition that no longer holds
// (the user signed out), envelopes written in C++, then a move by the envelopes' before steps.
bool FlowRuntime::answerFromEnvelopes(Reply& reply) {
    if (const auto* guard = failingGuard(_position)) {
        conclude(runGuard(*guard, reply), reply);
        return true;
    }
    const auto& envelopes = _agent->extensions(_position).envelopes;
    for (auto envelope = envelopes.rbegin(); envelope != envelopes.rend(); ++envelope) {
        TurnContext turn(*this, reply);
        if (!(*envelope)->before || !(*envelope)->before(turn)) continue;
        conclude(fromContext(turn), reply);
        return true;
    }
    const auto& layers = _agent->layers(_position);
    for (auto layer = layers.rbegin(); layer != layers.rend(); ++layer) {
        if (!layer->envelope || layer->envelope->before().empty()) continue;
        if (auto outcome = run(layer->envelope->before(), reply); outcome.moves()) {
            conclude(std::move(outcome), reply);
            return true;
        }
    }
    return false;
}

// A guard whose condition doesn't hold: its steps, then where it sends the user.
FlowRuntime::Outcome FlowRuntime::runGuard(const vasdk::flow::Guard& guard, Reply& reply) {
    auto outcome = run(guard.steps(), reply);
    return outcome.moves() ? outcome : toTarget(guard.target(), "guard");
}

// A page type written in C++ may answer the turn itself.
bool FlowRuntime::answerFromPageType(Reply& reply) {
    const auto& extensions = _agent->extensions(_position);
    const auto* type = extensions.registeredType;
    if (!type || !type->onTurn) return false;
    TurnContext turn(*this, reply);
    if (!type->onTurn(paramsOf(extensions), turn)) return false;
    conclude(fromContext(turn), reply);
    return true;
}

// A free-text slot takes any words: a command for every page ("talk to a person") comes first.
bool FlowRuntime::answerFromSureGlobalRoute(Reply& reply) {
    const auto* route = asksFreeText() ? sureGlobalRoute() : nullptr;
    if (!route) return false;
    conclude(takeRoute(*route, reply), reply);
    return true;
}

// The best route's steps and target; but a knowledge question that is closer to the words
// answers, and with another intent as likely, the user is asked which, when the agent says how.
void FlowRuntime::answerFromRoute(const vasdk::flow::Route& route, Reply& reply) {
    if (_embeddings && understanding().stage == _embeddings->name()) {   // understood only by meaning
        const float intentScore = scoreOf(understanding(), route.intent());
        if (answerFromKnowledge(std::max(intentScore + 0.01f, 0.45f), reply)) return;
    }
    if (_alternatives.size() > 1) {
        if (const auto* clarify = findHandler(eventClarify)) {
            reply.event = eventClarify;
            follow(runHandler(*clarify, reply), reply);
            return;
        }
    }
    conclude(takeRoute(route, reply), reply);
}

// What no route takes: an answer the form can't read, a question the agent knows the answer to,
// a turn for the page's LLM, else a miss.
void FlowRuntime::answerUnmatched(Reply& reply) {
    if (formActive()) {
        if (!answerFromLlm(true, reply)) follow(repromptForm(reply), reply);
        return;
    }
    if (answerFromKnowledge(0.6f, reply) || answerFromLlm(false, reply)) return;
    reply.matched = false;
    follow(miss(eventNoMatch, reply), reply);
}

// The LLM of a generative page answers, or, with a form, finds its values in the words. False
// when nothing came of it.
bool FlowRuntime::answerFromLlm(bool form, Reply& reply) {
    std::optional<LlmTurn> turn;
    if (const auto* page = generativePage()) {
        turn = askLlm({page->instructions(), page->profile(), &page->allowed_targets(), true, &page->filler(), page}, reply);
    } else if (form) {
        LlmQuestion readForm;
        readForm.instructions = "The user is filling in a form and said something its rules can't read.";
        readForm.speaks = false;
        turn = askLlm(readForm, reply);
    }
    if (!turn || !(turn->said || turn->outcome.moves() || (form && turn->filled > 0))) return false;
    conclude(turn->outcome, reply);
    return true;
}

// Staying on the page after the turn was answered: the form asks for what it still needs (a
// cleared slot, say), and anything else asks its question again ("We're open 8 to 6." then the question).
FlowRuntime::Outcome FlowRuntime::answered(Outcome outcome, Reply& reply) {
    if (!outcome.moves() && formActive()) return advanceForm(reply);
    if (!outcome.moves() && !reply.expectsReply && !reply.endsSession) askAgain(reply);
    return outcome;
}

FlowRuntime::Outcome FlowRuntime::fromContext(const TurnContext& turn) const {
    if (turn._target.empty()) return {};
    auto outcome = toTarget(turn._target, "goto");
    if (!outcome.moves()) spdlog::error("[FlowRuntime] goTo: unknown target \"{}\" from page \"{}\"", turn._target, pageName());
    return outcome;
}

const vasdk::flow::Guard* FlowRuntime::failingGuard(CompiledAgent::PageRef where) const {
    if (!where.valid()) return nullptr;
    const auto& layers = _agent->layers(where);
    const std::string flow = _agent->flow(where).name();
    for (auto layer = layers.rbegin(); layer != layers.rend(); ++layer) {
        if (!layer->envelope) continue;
        for (const auto& guard : layer->envelope->guards()) {
            if (guard.target() == "flow:" + flow || holds(guard.condition())) continue;
            return &guard;
        }
    }
    return nullptr;
}

// Once the reply is ready, innermost first: the envelopes' after steps, then those written in C++.
void FlowRuntime::runAfterEnvelopes(Reply& reply) {
    if (!started()) return;
    for (const auto& layer : _agent->layers(_position))
        if (layer.envelope && !layer.envelope->after().empty()) (void)run(layer.envelope->after(), reply);   // they don't move
    for (const auto* envelope : _agent->extensions(_position).envelopes) {
        if (!envelope->after) continue;
        TurnContext turn(*this, reply);
        envelope->after(turn);
    }
}

Reply FlowRuntime::handleNoInput() {
    Reply reply;
    _replyCut = false;
    if (!started() || _ended) return reply;
    _inputText.clear();
    _intent.clear();
    _entity.reset();
    reply.matched = false;
    follow(miss(eventNoInput, reply), reply);
    runAfterEnvelopes(reply);
    deliverDue(reply);
    finish(reply);
    return reply;
}

int FlowRuntime::noInputMs() const {
    if (!started() || _ended) return 0;
    if (_expectation.has_no_input_ms()) return _expectation.no_input_ms();
    for (const auto& layer : _agent->layers(_position))
        if (layer.settings && layer.settings->has_no_input_ms()) return layer.settings->no_input_ms();
    return findHandler(eventNoInput) ? 8000 : 0;
}

int FlowRuntime::maxReprompts() const {
    if (_expectation.has_max_reprompts()) return _expectation.max_reprompts();
    for (const auto& layer : _agent->layers(_position))
        if (layer.settings && layer.settings->has_max_reprompts()) return layer.settings->max_reprompts();
    return 2;
}

const vasdk::flow::Handler* FlowRuntime::findHandler(const std::string& event) const {
    for (const auto& layer : _agent->layers(_position))
        for (const auto& handler : *layer.handlers)
            if (handler.event() == event) return &handler;
    return nullptr;
}

// No route understood the user, or they said nothing: the handler for it, or for max-reprompts
// once too many came in a row; without one, the built-in reply and the question again.
FlowRuntime::Outcome FlowRuntime::miss(const std::string& event, Reply& reply) {
    const auto* handler = ++_misses > maxReprompts() ? findHandler(eventMaxReprompts) : nullptr;
    reply.event = handler ? eventMaxReprompts : event;
    if (!handler) handler = findHandler(event);
    if (handler) return runHandler(*handler, reply);
    if (event == eventNoMatch) append(reply, replies().not_understood());
    askAgain(reply);
    return {};
}

FlowRuntime::Outcome FlowRuntime::runHandler(const vasdk::flow::Handler& handler, Reply& reply) {
    auto outcome = run(handler.steps(), reply);
    if (!outcome.moves()) outcome = toTarget(handler.target(), "handler:" + handler.event());
    if (!outcome.moves() && !reply.expectsReply) askAgain(reply);
    return outcome;
}

// The page's question again: the form's, or the last one asked.
void FlowRuntime::askAgain(Reply& reply) {
    if (formActive()) {
        advanceForm(reply);
        return;
    }
    if (_languageModelHasConversation) {   // mid-chat with the LLM: "You're welcome.", not the page's menu again
        reply.expectsReply = true;
        return;
    }
    append(reply, _lastQuestion);
    reply.expectsReply = !_lastQuestion.empty();
    offerChoices(reply);
}

void FlowRuntime::offerChoices(Reply& reply) const {
    reply.choices.clear();
    for (const auto& choice : _questionChoices)
        reply.choices.push_back({choice.label(), choice.value().empty() ? choice.label() : choice.value()});
}

// The value of the choice whose label, value or synonym is the whole answer; else the answer.
std::string FlowRuntime::chosenValue(const std::string& text) const {
    if (_questionChoices.empty()) return text;
    const auto words = splitWords(text);
    auto said = [&words](const std::string& name) { return !name.empty() && splitWords(name) == words; };
    for (const auto& choice : _questionChoices) {
        const std::string value = choice.value().empty() ? choice.label() : choice.value();
        if (said(choice.label()) || said(value) || std::any_of(choice.synonyms().begin(), choice.synonyms().end(), said))
            return value;
    }
    // "the second one", "number two": the choice at that place.
    const auto heard = entityWords(text);
    const auto ordinal = _agent->languages().each([&](const nlu::Language& language) { return language.ordinals(heard); });
    if (ordinal.size() == 1 && ordinal[0].length * 2 >= words.size()) {
        const size_t index = static_cast<size_t>(std::stoi(ordinal[0].value)) - 1;
        if (index < _questionChoices.size())
            return _questionChoices[index].value().empty() ? _questionChoices[index].label() : _questionChoices[index].value();
    }
    return text;
}

// The page's own routes first, however short their example. Then the envelopes' (the page's, the
// flow's, the agent's): their intent routes compete, and the best score wins, so "some chill music"
// is the music's even when a climate envelope comes first and its "chilly" matches a word. On a
// tie, the first layer's. Only when no envelope has an intent match is the first entity or
// condition route taken. The question's expect narrows what's matched: only its intents on the
// page, and no envelope routes without allow_global.
const vasdk::flow::Route* FlowRuntime::matchRoute() {
    const bool global = !_expectation.has_allow_global() || _expectation.allow_global();
    const auto& understood = understanding();
    const vasdk::flow::Route* best = nullptr;
    float bestScore = 0;
    std::optional<EntityMatch> bestEntity;
    std::vector<std::string> bestAlternatives;
    const vasdk::flow::Route* fallback = nullptr;   // the first envelope's entity or condition route
    std::optional<EntityMatch> fallbackEntity;
    for (const auto& layer : _agent->layers(_position)) {
        const bool own = layer.settings == nullptr;
        if (!own && !global) continue;
        const auto* route = matchRoute(*layer.routes, own ? &_expectation.intents() : nullptr);
        if (!route) continue;
        if (own) return route;
        if (route->intent().empty()) {
            if (!fallback) {
                fallback = route;
                fallbackEntity = _entity;
            }
            continue;
        }
        if (const float score = scoreOf(understood, route->intent()); score > bestScore) {
            best = route;
            bestScore = score;
            bestEntity = _entity;
            bestAlternatives = _alternatives;
        }
    }
    if (best) {
        _entity = std::move(bestEntity);
        _alternatives = std::move(bestAlternatives);
        return best;
    }
    _entity = std::move(fallbackEntity);
    _alternatives.clear();
    return fallback;
}

std::string FlowRuntime::intentByRules(const std::string& text) const {
    FlowRuntime trial = *this;
    if (!started() || _ended) {   // where the next turn begins
        trial._position = _agent->startPage();
        trial._form.reset();
        trial._ended = false;
    }
    trial._understandingProvider.reset();
    trial._entityExtractor.reset();
    trial._inputText = text;
    trial._understood.reset();
    const auto* route = trial.matchRoute();
    return route ? route->intent() : std::string();
}

bool FlowRuntime::asksFreeText() const {
    const auto* slot = formActive() ? askedSlot() : nullptr;
    return slot && slot->type() == vasdk::goal::Slot::STRING && slot->entity().empty() && slot->values().empty();
}

// An intent route of an envelope (not the page's own) whose example the words fully match, by
// the rules alone: no model or LLM is asked about a name or an address.
const vasdk::flow::Route* FlowRuntime::sureGlobalRoute() const {
    nlu::NluRequest request;
    request.text = _inputText;
    request.mentions = [this](const std::string& entity) {
        return _agent->entities().find(entity, _inputText, _dynamicEntities, now(), entitySpans(_inputText)).has_value();
    };
    const auto understood = rules()->understand(request);
    for (const auto& layer : _agent->layers(_position)) {
        if (layer.settings == nullptr) continue;   // the page's own
        for (const auto& route : *layer.routes) {
            if (route.intent().empty() || !route.entity().empty() || !holds(route.condition())) continue;
            for (const auto& match : understood.intents)
                if (match.intent == route.intent() && match.confidence >= 0.99f) return &route;
        }
    }
    return nullptr;
}

// One layer's route for the turn: the best intent, else an entity that is named, else a condition
// that holds. `intents`: only these, when it isn't empty.
const vasdk::flow::Route* FlowRuntime::matchRoute(const Routes& routes, const Texts* intents) {
    if (const auto* route = matchIntentRoute(routes, intents)) return route;
    if (const auto* route = matchEntityRoute(routes)) return route;
    _entity.reset();
    for (const auto& route : routes)
        if (route.intent().empty() && route.entity().empty() && holds(route.condition())) return &route;
    return nullptr;
}

// A route's entity must be in the words; $entity reads it while its condition is checked.
bool FlowRuntime::routeHolds(const vasdk::flow::Route& route) {
    _entity.reset();
    if (!route.entity().empty()) {
        _entity = _agent->entities().find(entityName(route.entity()), _inputText, _dynamicEntities, now(), entitySpans(_inputText));
        if (!_entity) return false;
    }
    return holds(route.condition());
}

// The route whose intent fits the words best. Intents that fit as well are kept (_alternatives):
// the first route wins, or the user is asked which.
const vasdk::flow::Route* FlowRuntime::matchIntentRoute(const Routes& routes, const Texts* intents) {
    const auto& understood = understanding();
    const auto contains = [](const auto& names, const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    const vasdk::flow::Route* best = nullptr;
    std::optional<EntityMatch> bestEntity;
    float bestScore = 0;
    std::vector<std::string> tied;
    for (const auto& route : routes) {
        const auto& intent = route.intent();
        if (intent.empty() || (intents && !intents->empty() && !contains(*intents, intent))) continue;
        const float score = scoreOf(understood, intent);
        if (score <= 0 || score < bestScore) continue;
        if (score > bestScore) {
            if (!routeHolds(route)) continue;
            best = &route;
            bestEntity = _entity;
            bestScore = score;
            tied = {intent};
        } else if (!contains(tied, intent) && routeHolds(route)) {
            tied.push_back(intent);
        }
    }
    if (!best) return nullptr;
    _entity = bestEntity;
    _alternatives = std::move(tied);
    return best;
}

// The first route whose entity is named. Mid-chat with the LLM, the entity has to be most of the
// words: "tire repair", not a service named in a story about last year's.
const vasdk::flow::Route* FlowRuntime::matchEntityRoute(const Routes& routes) {
    std::optional<size_t> wordCount;
    auto entityIsTheAnswer = [&] {
        if (!chatting()) return true;
        if (!wordCount) wordCount = entityWords(_inputText).size();
        return *wordCount == 0 || static_cast<float>(_entity->length) >= _chatMinShare * static_cast<float>(*wordCount);
    };
    for (const auto& route : routes)
        if (route.intent().empty() && !route.entity().empty() && routeHolds(route) && entityIsTheAnswer()) return &route;
    return nullptr;
}

FlowRuntime::Outcome FlowRuntime::toTarget(const std::string& target, std::string reason) const {
    Outcome outcome;
    if (target.empty()) return outcome;
    if (target == targetEndSession) {
        outcome.ended = true;
    } else if (target == targetEndFlow) {
        outcome.endFlow = true;
    } else {
        outcome.jump = _agent->resolve(target, _position);
        outcome.pushFlow = target.rfind("flow:", 0) == 0;
        outcome.reason = std::move(reason);
    }
    return outcome;
}

FlowRuntime::Outcome FlowRuntime::takeRoute(const vasdk::flow::Route& route, Reply& reply) {
    reply.intent = _intent = route.intent();
    auto outcome = run(route.steps(), reply);
    if (outcome.moves()) return outcome;
    if (route.target() == targetLlm) {   // the LLM's to answer; offline, the steps were the answer
        reply.toLlm = true;
        reply.llmProfile = route.llm_profile();
        return outcome;
    }
    return toTarget(route.target(), "route:" + route.intent());
}

void FlowRuntime::follow(Outcome outcome, Reply& reply) {
    if (outcome.ended) {
        end(reply);
    } else if (outcome.endFlow) {
        returnFromFlow(reply);
    } else if (outcome.jump) {
        if (outcome.pushFlow) pushFrame();
        moveTo(*outcome.jump, std::move(outcome.reason), reply);
    }
}

void FlowRuntime::pushFrame() {
    if (_stack.size() >= maxFlowDepth) {
        spdlog::error("[FlowRuntime] {} flows deep: \"{}\" won't be returned to", maxFlowDepth, pageName());
        return;
    }
    _stack.push_back({_position, _lastQuestion, _questionChoices, _expectation, _form, _pageLocals});
}

// END_FLOW: back to the page that entered this flow, as it was, and its question again. In the
// start flow there's nowhere to go back to: the conversation ends.
void FlowRuntime::returnFromFlow(Reply& reply) {
    if (_stack.empty()) {
        end(reply);
        return;
    }
    Frame frame = std::move(_stack.back());
    _stack.pop_back();
    if (frame.reenter) {   // entered from the start, before the start page ran
        moveTo(frame.page, "return", reply);
        return;
    }
    reply.pageChanges.push_back(changeTo(frame.page, "return"));
    _position = frame.page;
    _lastQuestion = std::move(frame.lastQuestion);
    _questionChoices = std::move(frame.questionChoices);
    _expectation = std::move(frame.expectation);
    _form = std::move(frame.form);
    _pageLocals = std::move(frame.pageLocals);
    _misses = 0;
    askAgain(reply);
}

// Runs the steps in order, until one moves the conversation. Nothing after a goto runs.
FlowRuntime::Outcome FlowRuntime::run(const Steps& steps, Reply& reply) {
    for (const auto& step : steps) {
        if (step.has_goto_()) return toTarget(step.goto_().target(), "goto");
        if (auto outcome = runStep(step, reply); outcome.moves()) return outcome;
    }
    return {};
}

FlowRuntime::Outcome FlowRuntime::runStep(const vasdk::flow::Step& step, Reply& reply) {
    switch (step.kind_case()) {
    case vasdk::flow::Step::kSay:
        say(step.say(), reply);
        return {};
    case vasdk::flow::Step::kAsk:
        runAsk(step.ask(), reply);
        return {};
    case vasdk::flow::Step::kSet: return runSet(step.set(), reply);
    case vasdk::flow::Step::kIncrease: return adjust(step.increase(), true, reply);
    case vasdk::flow::Step::kDecrease: return adjust(step.decrease(), false, reply);
    case vasdk::flow::Step::kExtract:
        if (const auto match = _agent->entities().find(entityName(step.extract().entity()), _inputText, _dynamicEntities, now(),
                                                       entitySpans(_inputText)))
            store(step.extract().into(), match->value);
        return {};
    case vasdk::flow::Step::kClearSlot:
        if (_form) {
            _form->state->clearSlot(step.clear_slot().slot());
            _form->awaitingConfirmation = _form->awaitingChange = false;
        }
        return {};
    case vasdk::flow::Step::kBranch: return run(holds(step.branch().if_()) ? step.branch().then() : step.branch().else_(), reply);
    case vasdk::flow::Step::kSwitch: return runSwitch(step.switch_(), reply);
    case vasdk::flow::Step::kEnd: return toTarget(targetEndSession, "end");
    case vasdk::flow::Step::kCallTool: return callTool(step.call_tool(), reply);
    case vasdk::flow::Step::kLlm: return runLlm(step.llm(), reply);
    case vasdk::flow::Step::kCustom: return runCustom(step.custom(), reply);
    case vasdk::flow::Step::kGoto:   // run() takes it
    case vasdk::flow::Step::KIND_NOT_SET: return {};
    }
    return {};
}

// Asks a question: kept to ask again, with its choices and what it expects.
void FlowRuntime::runAsk(const vasdk::flow::Ask& ask, Reply& reply) {
    _lastQuestion = say(ask.say(), reply);
    _questionChoices.assign(ask.choices().begin(), ask.choices().end());
    Expectation derived;
    derived.set_mode(ask.choices().empty() ? Expectation::OPEN : Expectation::CHOICE);
    _expectation = merged(std::move(derived), ask.expect());
    reply.expectsReply = true;
    offerChoices(reply);
}

// Writes a value. One that a session param refuses (out_of_range REJECT) raises out-of-range: the
// value stays, and the steps after it don't run.
FlowRuntime::Outcome FlowRuntime::runSet(const vasdk::flow::Set& set, Reply& reply) {
    _refusedOutOfRange = false;
    store(set.key(), evaluate(set.value()));
    const auto* param = sessionParamOf(set.key());
    return _refusedOutOfRange && param ? refuseOutOfRange(*param, reply) : Outcome{};
}

// The steps of the case that equals the value, else the default's.
FlowRuntime::Outcome FlowRuntime::runSwitch(const vasdk::flow::Switch& choice, Reply& reply) {
    const Value value = evaluate(choice.on());
    for (const auto& option : choice.cases())
        if (valuesEqual(value, stringValue(option.value()))) return run(option.steps(), reply);
    return run(choice.default_(), reply);
}

// Asks the LLM; without an answer, the step's offline steps, or that it wasn't understood.
FlowRuntime::Outcome FlowRuntime::runLlm(const vasdk::flow::Llm& step, Reply& reply) {
    const auto turn = askLlm({step.instructions(), step.profile(), &step.allowed_targets(), true, &step.filler(), &step}, reply);
    if (turn && (turn->said || turn->outcome.moves())) return turn->outcome;
    if (!step.offline().empty()) return run(step.offline(), reply);
    append(reply, replies().not_understood());
    return {};
}

// A step written in C++.
FlowRuntime::Outcome FlowRuntime::runCustom(const google::protobuf::Any& custom, Reply& reply) {
    const auto* function = _agent->registry().step(typeName(custom));
    const auto* params = _agent->params(custom);
    if (!function || !params) return {};   // checked when the agent loaded
    TurnContext turn(*this, reply);
    (*function)(*params, turn);
    return fromContext(turn);
}

// The session param that a "$session.<name>" key names; nullptr for any other key.
const vasdk::flow::SessionParam* FlowRuntime::sessionParamOf(const std::string& key) const {
    const Path path = splitReference(key);
    return path.size() == 2 && path[0] == "session" ? _agent->sessionParam(path[1]) : nullptr;
}

// An event the conversation raises itself: its handler on the page, else the engine's own words and
// the page's question again; either way the steps after it and the route's target are skipped.
FlowRuntime::Outcome FlowRuntime::raiseEvent(const char* event, const std::string& defaultText, Reply& reply) {
    reply.event = event;
    Outcome outcome;
    if (const auto* handler = findHandler(event)) {
        outcome = runHandler(*handler, reply);
    } else {
        append(reply, defaultText);
        askAgain(reply);
    }
    outcome.halted = true;
    return outcome;
}

FlowRuntime::Outcome FlowRuntime::refuseOutOfRange(const vasdk::flow::SessionParam& param, Reply& reply) {
    std::string low, high;
    if (param.type() == vasdk::flow::SessionParam::ENUM) {
        const auto values = enumValues(param);
        if (!values.empty()) {
            low = spokenForm(values.front());
            high = spokenForm(values.back());
        }
    } else {
        const auto bounds = numberBounds(param);
        if (bounds.min) low = toText(numberValue(*bounds.min));
        if (bounds.max) high = toText(numberValue(*bounds.max));
    }
    spdlog::info("[FlowRuntime] session param \"{}\": out of range, on page \"{}\"", param.name(), pageName());
    return raiseEvent(eventOutOfRange, withValues(replies().out_of_range(), {{"min", low}, {"max", high}}), reply);
}

// increase and decrease: a NUMBER by `by` (else its step) within its min and max; an ENUM to its
// next or previous value (wrap: round). At its bound already, it stays and at-limit is raised.
FlowRuntime::Outcome FlowRuntime::adjust(const vasdk::flow::Adjust& adjust, bool up, Reply& reply) {
    const auto* param = sessionParamOf(adjust.key());
    if (!param) return {};   // checked when the agent loaded
    const auto by = adjust.by().empty() ? std::nullopt : numberIn(evaluate(adjust.by()));
    return param->type() == vasdk::flow::SessionParam::ENUM ? adjustEnum(*param, by, up, reply) : adjustNumber(*param, by, up, reply);
}

FlowRuntime::Outcome FlowRuntime::adjustEnum(const vasdk::flow::SessionParam& param, std::optional<double> by, bool up, Reply& reply) {
    const auto values = enumValues(param);
    if (values.empty()) return {};
    const long count = static_cast<long>(values.size());
    const long steps = by ? std::max(1L, std::lround(std::fabs(*by))) : 1;
    const auto index = enumIndex(param, sessionParam(param.name()));
    if (index && !param.wrap() && static_cast<long>(*index) == (up ? count - 1 : 0))
        return raiseAtLimit(param, up, spokenForm(values[*index]), reply);
    // None held yet: up starts before the first value, down after the last.
    const long from = index ? static_cast<long>(*index) : (up ? -1 : count);
    long next = from + (up ? steps : -steps);
    next = param.wrap() ? ((next % count) + count) % count : std::clamp(next, 0L, count - 1);
    (*_session.mutable_fields())[param.name()] = stringValue(values[static_cast<size_t>(next)].value());
    return {};
}

FlowRuntime::Outcome FlowRuntime::adjustNumber(const vasdk::flow::SessionParam& param, std::optional<double> by, bool up, Reply& reply) {
    const auto bounds = numberBounds(param);
    const double current = numberIn(sessionParam(param.name())).value_or(bounds.min.value_or(0));
    if ((up && bounds.max && current >= *bounds.max) || (!up && bounds.min && current <= *bounds.min))
        return raiseAtLimit(param, up, toText(numberValue(current)), reply);
    double next = current + (up ? 1 : -1) * (by ? std::fabs(*by) : bounds.step);
    if (bounds.max) next = std::min(next, *bounds.max);
    if (bounds.min) next = std::max(next, *bounds.min);
    (*_session.mutable_fields())[param.name()] = numberValue(next);
    return {};
}

FlowRuntime::Outcome FlowRuntime::raiseAtLimit(const vasdk::flow::SessionParam& param, bool up, const std::string& spokenValue, Reply& reply) {
    spdlog::info("[FlowRuntime] session param \"{}\" is already at its {}", param.name(), up ? "max" : "min");
    return raiseEvent(eventAtLimit, withValues(replies().at_limit(), {{"value", spokenValue}}), reply);
}

// Calls a tool and keeps its result (`into`). A failure raises tool-error: the steps after it are skipped.
FlowRuntime::Outcome FlowRuntime::callTool(const vasdk::flow::CallTool& call, Reply& reply) {
    if (!call.filler().empty() && !call.has_filler_after_ms()) {
        sayOne(call.filler(), &call, reply);
        sendToFillerSink(reply);
    }
    nlohmann::json arguments = nlohmann::json::object();
    for (const auto& [name, expression] : call.args()) arguments[name] = toJson(evaluate(expression));
    const ToolResult result = runTool(call, arguments, reply);
    ReplyToolCall record;
    record.name = call.name();
    record.argumentsJson = arguments.dump();
    record.ok = result.ok;
    record.resultJson = result.ok ? result.value.dump() : nlohmann::json{{"error", result.error}}.dump();
    reply.toolCalls.push_back(std::move(record));
    if (!result.ok) {
        spdlog::warn("[FlowRuntime] tool \"{}\" failed on page \"{}\": {}", call.name(), pageName(), result.error);
        return raiseEvent(eventToolError, replies().tool_failed(), reply);
    }
    if (!call.into().empty()) store(call.into(), fromJson(result.value));
    return {};
}

// With filler_after_ms, the filler is said only when the tool is slow; the call runs to its end (its timeout).
ToolResult FlowRuntime::runTool(const vasdk::flow::CallTool& call, const nlohmann::json& arguments, Reply& reply) {
    if (!_toolCaller) _toolCaller = ToolRunner::caller(std::make_shared<ToolRunner>(_agent));
    if (!call.has_filler_after_ms()) return _toolCaller(call.name(), arguments);
    auto finished = std::make_shared<ToolResult>();
    waitWhile([finished, caller = _toolCaller, name = call.name(), arguments] { *finished = caller(name, arguments); },
              &call.filler(), &call, call.filler_after_ms(), false, reply);
    return *finished;
}

// What the turn has said so far is heard now, while something slow runs; the reply starts empty after it.
void FlowRuntime::sendToFillerSink(Reply& reply) {
    if (!_fillerSink) return;
    _fillerSink(reply);
    reply.text.clear();
    reply.segments.clear();
}

// What the words mean, worked out once per turn: the agent's rules, or the NLU set with setNlu.
const nlu::NluResult& FlowRuntime::understanding() {
    if (!_understood) {
        nlu::NluRequest request;
        request.text = _inputText;
        request.mentions = [this](const std::string& entity) {
            return _agent->entities().find(entity, _inputText, _dynamicEntities, now(), entitySpans(_inputText)).has_value();
        };
        request.sensitive = privateTurn();
        const bool chat = chatting();
        const std::shared_ptr<const nlu::NluProvider> provider = _understandingProvider && !chat ? _understandingProvider : rules();
        _understood = provider->understand(request);
        if (chat) {
            auto& intents = _understood->intents;
            intents.erase(std::remove_if(intents.begin(), intents.end(),
                                         [this](const nlu::IntentMatch& match) { return match.explains < _chatMinShare; }),
                          intents.end());
        }
    }
    return *_understood;
}

//  LLM

void FlowRuntime::remember(llm::MessageRole role, const std::string& text) {
    if (text.empty()) return;
    _transcript.push_back({role, text, 0});
    while (_transcript.size() > transcriptSize) _transcript.pop_front();
}

// The answer to a sensitive slot: kept from the LLM.
const std::vector<nlu::EntitySpan>* FlowRuntime::entitySpans(const std::string& text) const {
    if (!_entityExtractor) return nullptr;
    if (!_spans || _spans->first != text) {
        _spans.emplace(text, _entityExtractor->extract(entityWords(text), _agent->entities().modelLabels(), privateTurn()));
        for (const auto& span : _spans->second)
            spdlog::debug("[FlowRuntime] {} found @{} at words {}+{} ({:.2f})", _entityExtractor->name(), span.entity,
                          span.start, span.length, span.score);
    }
    return &_spans->second;
}

bool FlowRuntime::privateTurn() const {
    const auto* slot = askedSlot();
    return slot && slot->sensitive();
}

// Mid-chat with an LLM: the session's took the last turn, or this page's LLM answers what its
// routes don't (a story, a game). Then the words are the chat's unless a command is enough of them:
// "Paris" in a quiz isn't "navigate", by the LLM's guess or a sentence encoder's.
bool FlowRuntime::chatting() const { return _languageModelHasConversation || generativePage() != nullptr; }

const vasdk::flow::GenerativeParams* FlowRuntime::generativePage() const {
    if (!started() || _agent->page(_position).type() != "generative") return nullptr;
    const auto& extensions = _agent->extensions(_position);
    if (extensions.declaredType || !extensions.registeredType) return nullptr;   // a page type of the agent's own by that name
    const auto& params = paramsOf(extensions);
    return params.GetDescriptor() == vasdk::flow::GenerativeParams::descriptor()
               ? static_cast<const vasdk::flow::GenerativeParams*>(&params) : nullptr;
}

// The LLM a step or a page names (llm_profiles), else setLlm's.
std::shared_ptr<const llm::Completion> FlowRuntime::completionFor(const std::string& profile) const {
    if (profile.empty()) return _languageModel;
    if (const auto found = _languageModelProfiles.find(profile); found != _languageModelProfiles.end()) return found->second;
    spdlog::warn("[FlowRuntime] no LLM profile \"{}\" in the engine config: the default LLM answers", profile);
    return _languageModel;
}

// Asks the LLM about the turn: it may say a reply (`speaks`), move to one of allowedTargets and
// fill the form's slots, each only with what the slot reads in the words it gives. nullopt
// without an LLM, on a private turn, or when it fails.
std::optional<FlowRuntime::LlmTurn> FlowRuntime::askLlm(const LlmQuestion& question, Reply& reply) {
    const auto languageModel = completionFor(question.profile);
    if (!languageModel || privateTurn()) return std::nullopt;
    const bool form = formActive();
    const auto answer = waitForLlm(languageModel, llmMessages(question), question.speaks ? question.filler : nullptr,
                                   question.fillerKey, reply);
    if (!answer) return std::nullopt;
    const auto parsed = readLlmAnswer(*answer, question.speaks);
    if (parsed.is_null()) return std::nullopt;

    LlmTurn turn;
    if (form && parsed.contains("slots") && parsed["slots"].is_object()) turn.filled = fillSlotsFromLlm(parsed["slots"]);
    if (const auto text = trim(textField(parsed, "say")); question.speaks && !text.empty()) {
        append(reply, text);
        turn.said = true;
        if (!form) reply.expectsReply = true;   // a conversation: the user answers it
    }
    if (const auto target = textField(parsed, "goto"); !target.empty()) {
        const auto* allowed = question.allowedTargets;
        if (allowed && std::find(allowed->begin(), allowed->end(), target) != allowed->end()) turn.outcome = toTarget(target, "llm");
        else spdlog::info("[FlowRuntime] ignored the LLM's move to \"{}\": not in allowed_targets", target);
    }
    return turn;
}

// The question's instructions with the form's slots and the answer's format, then the conversation
// so far, with sensitive values masked.
std::vector<llm::ConversationMessage> FlowRuntime::llmMessages(const LlmQuestion& question) const {
    std::string system = render(question.instructions);
    if (const auto& name = _agent->definition().name(); !name.empty()) system += "\nYou speak for the voice assistant \"" + name + "\".";
    std::string slots;
    if (formActive())
        for (const auto& slot : _form->goal->slots())
            if (!slot.sensitive()) slots += describeSlotForLlm(slot);
    if (!slots.empty()) system += "\nThe form on this page collects:\n" + slots;
    const auto* allowed = question.allowedTargets;
    const auto targets = allowed ? joined({allowed->begin(), allowed->end()}, ", ") : std::string();
    system += llmAnswerFormat(question.speaks, targets, !slots.empty());

    std::vector<llm::ConversationMessage> messages{{llm::MessageRole::SYSTEM, system, 0}};
    const auto masked = sensitiveValues();
    for (auto message : _transcript) {
        message.content = redact(message.content, masked);
        messages.push_back(std::move(message));
    }
    return messages;
}

// "- service: what to repair (one of: tire, oil); now "tire"": a line about a slot.
std::string FlowRuntime::describeSlotForLlm(const vasdk::goal::Slot& slot) const {
    constexpr size_t mostValues = 20;
    std::vector<std::string> values(slot.values().begin(), slot.values().end());
    if (!slot.entity().empty()) {
        values.clear();
        for (const auto& value : _agent->entities().values(entityName(slot.entity()), _dynamicEntities)) values.push_back(spokenForm(value));
    }
    if (values.size() > mostValues) values.resize(mostValues);
    std::string line = "- " + slot.name();
    if (!slot.description().empty()) line += ": " + slot.description();
    if (!values.empty()) line += " (one of: " + joined(values, ", ") + ")";
    const auto current = _form->state->slotValueJson(slot.name());
    if (!current.is_null()) line += "; now " + current.dump();
    return line + "\n";
}

// Fills the form with the words the LLM gave for its slots, each only when the slot reads a value
// in them. How many it filled.
int FlowRuntime::fillSlotsFromLlm(const nlohmann::json& slots) {
    int filled = 0;
    for (const auto& [name, words] : slots.items()) {
        const auto* slot = findSlot(*_form->goal, name);
        if (!slot || slot->sensitive() || !words.is_string()) continue;
        const auto said = words.get<std::string>();
        bool kept = false;
        if (slot->list()) {
            const auto values = readList(*slot, said);
            kept = !values.empty() && _form->state->prefillSlot(name, values);
        } else if (const auto value = readSlot(*slot, said)) {
            kept = setSlot(name, *value);
        }
        if (kept) ++filled;
        else spdlog::info("[FlowRuntime] the LLM's \"{}\" isn't a value slot \"{}\" takes", said, name);
    }
    if (filled > 0) _form->awaitingConfirmation = _form->awaitingChange = false;
    return filled;
}

// The LLM's answer, asked on a thread of its own while the turn waits. When the turn is given up
// (_interrupted), it stops waiting: nullopt, and the reply is givenUp. The request runs to its own
// timeout; its answer is then dropped.
std::optional<std::string> FlowRuntime::waitForLlm(std::shared_ptr<const llm::Completion> languageModel,
                                                   std::vector<llm::ConversationMessage> messages, const Texts* filler,
                                                   const void* fillerKey, Reply& reply) {
    auto answer = std::make_shared<std::optional<std::string>>();
    const bool answered = waitWhile([answer, languageModel = std::move(languageModel), messages = std::move(messages)] { *answer = languageModel->complete(messages); },
                                    filler, fillerKey, _languageModelFillerAfterMs, true, reply);
    if (!answered) {
        spdlog::info("[FlowRuntime] the turn was given up while the LLM thought, on page \"{}\"", pageName());
        return std::nullopt;
    }
    return *answer;
}

// Past fillerAfterMs, what the turn has said so far and a filler phrase go to the filler sink, to
// be heard meanwhile.
bool FlowRuntime::waitWhile(std::function<void()> work, const Texts* filler, const void* fillerKey, int fillerAfterMs,
                            bool mayGiveUp, Reply& reply) {
    struct Pending {
        std::mutex mutex;
        std::condition_variable finished;
        bool done = false;
    };
    auto pending = std::make_shared<Pending>();
    std::thread([pending, work = std::move(work)] {
        work();
        std::lock_guard<std::mutex> lock(pending->mutex);
        pending->done = true;
        pending->finished.notify_all();
    }).detach();

    const auto pollEvery = std::chrono::milliseconds(50);
    const auto fillerAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, fillerAfterMs));
    bool fillerSaid = false;
    std::unique_lock<std::mutex> lock(pending->mutex);
    while (!pending->done) {
        if (mayGiveUp && _interrupted && _interrupted()) {
            reply.givenUp = true;
            return false;
        }
        pending->finished.wait_for(lock, pollEvery);
        if (pending->done || fillerSaid || std::chrono::steady_clock::now() < fillerAt) continue;
        fillerSaid = true;
        lock.unlock();
        if (filler && !filler->empty()) sayOne(*filler, fillerKey, reply);
        if (!reply.text.empty()) sendToFillerSink(reply);
        lock.lock();
    }
    return true;
}

bool FlowRuntime::answerFromKnowledge(float atLeast, Reply& reply) {
    const auto* knowledge = knowledgeAnswering(_inputText, atLeast);
    if (!knowledge) return false;
    reply.intent = "knowledge";
    _misses = 0;
    sayOne(knowledge->answer(), knowledge, reply);
    askAgain(reply);
    return true;
}

// The knowledge entry the words ask about: the closest question by meaning, with a sentence
// encoder; else one whose words (those that matter) are almost all there, misspellings allowed.
const vasdk::flow::Knowledge* FlowRuntime::knowledgeAnswering(const std::string& text, float atLeast) const {
    const auto& entries = _agent->definition().knowledge();
    if (entries.empty() || text.empty()) return nullptr;
    if (_embeddings) {
        std::vector<std::string> questions;
        std::vector<int> owner;
        for (int i = 0; i < entries.size(); ++i)
            for (const auto& question : entries.Get(i).questions()) {
                questions.push_back(question);
                owner.push_back(i);
            }
        const auto [index, similarity] = _embeddings->closest(text, questions, atLeast);
        return index < 0 ? nullptr : &entries.Get(owner[static_cast<size_t>(index)]);
    }
    const auto words = splitWords(text);
    const vasdk::flow::Knowledge* best = nullptr;
    float bestShare = 0.75f;
    for (const auto& entry : entries) {
        for (const auto& question : entry.questions()) {
            int needed = 0, found = 0;
            for (const auto& word : splitWords(question)) {
                if (_agent->languages().isStopWord(word)) continue;
                ++needed;
                if (std::any_of(words.begin(), words.end(), [&](const std::string& said) { return nlu::wordMatch(said, word, 0.8f) > 0; }))
                    ++found;
            }
            const float share = needed ? static_cast<float>(found) / static_cast<float>(needed) : 0.0f;
            if (share >= bestShare && found >= std::min(needed, 2)) {
                bestShare = share;
                best = &entry;
            }
        }
    }
    return best;
}

//  Triggers

FlowRuntime::TimePoint FlowRuntime::now() const { return _clock ? _clock() : std::chrono::system_clock::now(); }

// The start page, without running it: a turn before start(), or a trigger with no conversation.
void FlowRuntime::enterStartQuietly(Reply& reply, const std::string& reason) {
    reply.pageChanges.push_back(changeTo(_agent->startPage(), reason));
    _position = _agent->startPage();
    _ended = false;
    _lastQuestion.clear();
    _questionChoices.clear();
    _expectation.Clear();
    _stack.clear();
    _misses = 0;
    _form.reset();
    if (const auto* goal = _agent->goal(_agent->page(_position).form().goal())) {
        _form.emplace();
        _form->goal = goal;
        _form->state = _agent->newGoalState(goal->name());
    }
}

bool FlowRuntime::quietHours(TimePoint when) const {
    const auto& policy = _agent->definition().proactive_policy();
    if (policy.quiet_from().empty() || policy.quiet_until().empty()) return false;
    auto minuteOf = [](const std::string& time) { return std::stoi(time.substr(0, 2)) * 60 + std::stoi(time.substr(3, 2)); };
    const std::time_t seconds = std::chrono::system_clock::to_time_t(when);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    const int minute = local.tm_hour * 60 + local.tm_min;
    const int from = minuteOf(policy.quiet_from()), until = minuteOf(policy.quiet_until());
    return from <= until ? minute >= from && minute < until : minute >= from || minute < until;   // past midnight
}

Reply FlowRuntime::fireTrigger(const std::string& name, const google::protobuf::Struct& payload, bool betweenTurns) {
    Reply reply;
    bool known = false;
    for (const auto& trigger : _agent->definition().triggers()) {
        if (trigger.source().has_session_start()) continue;
        const auto& event = trigger.source().app_event().name();
        if (trigger.name() != name && !(trigger.source().has_app_event() && event == name)) continue;
        known = true;
        arbitrate(trigger, payload, betweenTurns, reply);
    }
    if (!known) {
        spdlog::warn("[FlowRuntime] no trigger or app event \"{}\"", name);
        reply.triggers.push_back({name, vasdk::flow::DROPPED, "no such trigger"});
    }
    if (!reply.text.empty() || reply.expectsReply) finish(reply);   // else the last reply's choices stay
    return reply;
}

// Whether a fired trigger is delivered now, waits for its moment (deliverDue) or is dropped, as
// its delivery says; the reply records which, and why.
void FlowRuntime::arbitrate(const vasdk::flow::Trigger& trigger, const google::protobuf::Struct& payload, bool betweenTurns,
                            Reply& reply) {
    using Delivery = vasdk::flow::Delivery;
    const auto& delivery = trigger.delivery();
    QueuedTrigger fired{&trigger, payload, now(), {}};
    if (const auto refusal = refusalOf(fired)) {
        spdlog::info("[FlowRuntime] trigger \"{}\": {}", trigger.name(), refusal->reason);
        reply.triggers.push_back({trigger.name(), refusal->decision, refusal->reason});
        return;
    }
    const bool immediate = delivery.interrupt() == Delivery::IMMEDIATE;
    const bool betweenFlows = !formActive() && _stack.empty();
    const bool itsMoment = betweenTurns && !_offer && (delivery.interrupt() != Delivery::AFTER_FLOW || betweenFlows);
    if (!conversationActive() || immediate || itsMoment) {
        if (conversationActive() && immediate) reply.cutsIn = true;
        deliver(fired, reply);
        return;
    }
    _queuedTriggers.push_back(std::move(fired));
    reply.triggers.push_back({trigger.name(), vasdk::flow::QUEUED, ""});
}

// Why a fired trigger isn't delivered, now or later; nullopt when it is. Works out its dedupe key.
std::optional<FlowRuntime::Refusal> FlowRuntime::refusalOf(QueuedTrigger& fired) {
    using Delivery = vasdk::flow::Delivery;
    const auto& trigger = *fired.trigger;
    const auto& delivery = trigger.delivery();
    const auto saved = _trigger;
    _trigger.emplace(trigger.name(), fired.payload);   // what the condition and the key read as $trigger
    const bool conditionHolds = holds(trigger.condition());
    if (!delivery.dedupe_key().empty()) fired.dedupe = toText(evaluate(delivery.dedupe_key()));
    _trigger = saved;
    if (!conditionHolds) return Refusal{vasdk::flow::DROPPED, "its condition doesn't hold"};
    if (trigger.source().has_inactivity() && !conversationActive()) return Refusal{vasdk::flow::DROPPED, "no conversation"};
    if (delivery.priority() != Delivery::CRITICAL && quietHours(fired.firedAt)) return Refusal{vasdk::flow::SUPPRESSED, "quiet hours"};
    const auto last = _lastDelivered.find(trigger.name());
    if (last != _lastDelivered.end() && fired.firedAt - last->second < std::chrono::milliseconds(delivery.cooldown_ms()))
        return Refusal{vasdk::flow::DROPPED, "cooling down"};
    if (reachedMostPerHour(fired.firedAt)) return Refusal{vasdk::flow::DROPPED, "max_per_hour reached"};
    for (const auto& queued : _queuedTriggers)
        if (!fired.dedupe.empty() && queued.trigger == fired.trigger && queued.dedupe == fired.dedupe)
            return Refusal{vasdk::flow::DROPPED, "already queued for " + fired.dedupe};
    if (conversationActive() && delivery.interrupt() == Delivery::NEVER)
        return Refusal{vasdk::flow::DROPPED, "a conversation is going on"};
    return std::nullopt;
}

// Whether proactive_policy's max_per_hour triggers were delivered in the last hour.
bool FlowRuntime::reachedMostPerHour(TimePoint when) {
    while (!_deliveredThisHour.empty() && when - _deliveredThisHour.front() >= std::chrono::hours(1)) _deliveredThisHour.pop_front();
    const int most = _agent->definition().proactive_policy().max_per_hour();
    return most > 0 && static_cast<int>(_deliveredThisHour.size()) >= most;
}

// Says it (or asks first), then the conversation's question again when nothing else asked one.
void FlowRuntime::deliver(const QueuedTrigger& queued, Reply& reply) {
    const auto& trigger = *queued.trigger;
    const auto when = now();
    _lastDelivered[trigger.name()] = when;
    _deliveredThisHour.push_back(when);
    reply.triggers.push_back({trigger.name(), vasdk::flow::STARTED, ""});
    if (trigger.delivery().has_follow_up_listen_ms()) reply.followUpListenMs = trigger.delivery().follow_up_listen_ms();
    _trigger.emplace(trigger.name(), queued.payload);
    if (!conversationActive()) enterStartQuietly(reply, "trigger:" + trigger.name());
    if (trigger.delivery().has_ask_first()) {
        _offer = Offer{queued, _lastQuestion, _questionChoices, _expectation};
        const auto& question = trigger.delivery().ask_first();
        _lastQuestion = sayOne(question.text(), &question, reply);
        _questionChoices.clear();
        _expectation.Clear();
        _expectation.set_mode(Expectation::YES_NO);
        reply.choices.clear();
        reply.expectsReply = true;
        return;
    }
    runTriggerAction(trigger, reply);
}

void FlowRuntime::runTriggerAction(const vasdk::flow::Trigger& trigger, Reply& reply) {
    const auto& action = trigger.action();
    if (action.has_start_flow()) {
        follow(toTarget("flow:" + action.start_flow(), "trigger:" + trigger.name()), reply);
    } else if (action.has_goto_()) {
        follow(toTarget(action.goto_(), "trigger:" + trigger.name()), reply);
    } else {
        const bool asked = reply.expectsReply;   // appended to a reply that asks: it needn't be asked again
        sayOne(action.say().text(), &action.say(), reply);
        if (!asked && !_ended) askAgain(reply);
    }
}

// The queued trigger whose moment has come, highest priority first; expired ones are dropped.
bool FlowRuntime::deliverDue(Reply& reply) {
    using Delivery = vasdk::flow::Delivery;
    const auto when = now();
    for (auto queued = _queuedTriggers.begin(); queued != _queuedTriggers.end();) {
        const int expiresMs = queued->trigger->delivery().expires_after_ms();
        if (expiresMs > 0 && when - queued->firedAt >= std::chrono::milliseconds(expiresMs)) {
            reply.triggers.push_back({queued->trigger->name(), vasdk::flow::EXPIRED, "queued past expires_after_ms"});
            queued = _queuedTriggers.erase(queued);
        } else {
            ++queued;
        }
    }
    if (_offer || _ended) return false;
    auto rank = [](const QueuedTrigger& queued) {
        switch (queued.trigger->delivery().priority()) {
        case Delivery::CRITICAL: return 3;
        case Delivery::HIGH: return 2;
        case Delivery::LOW: return 0;
        default: return 1;
        }
    };
    auto best = _queuedTriggers.end();
    for (auto queued = _queuedTriggers.begin(); queued != _queuedTriggers.end(); ++queued) {
        const bool due = queued->trigger->delivery().interrupt() != Delivery::AFTER_FLOW || (!formActive() && _stack.empty());
        if (due && (best == _queuedTriggers.end() || rank(*queued) > rank(*best))) best = queued;
    }
    if (best == _queuedTriggers.end()) return false;
    const QueuedTrigger due = std::move(*best);
    _queuedTriggers.erase(best);
    deliver(due, reply);
    return true;
}

Reply FlowRuntime::deliverQueued() {
    Reply reply;
    if (deliverDue(reply)) finish(reply);
    return reply;
}

// The answer to a trigger's ask_first: yes runs its action, no says so; anything else lets the
// offer lapse and is a turn as usual (false).
bool FlowRuntime::answerOffer(const std::string& text, Reply& reply) {
    Offer offer = std::move(*_offer);
    _offer.reset();
    _lastQuestion = std::move(offer.lastQuestion);
    _questionChoices = std::move(offer.questionChoices);
    _expectation = std::move(offer.expectation);
    const auto answer = extractYesNo(text, _agent->entities());
    if (!answer) return false;
    if (*answer) {
        runTriggerAction(*offer.trigger.trigger, reply);
    } else {
        append(reply, replies().declined());
        askAgain(reply);
    }
    return true;
}

// When a schedule trigger is next due after `since`: daily "HH:MM", once "YYYY-MM-DDTHH:MM"
// (references filled in now), or every N minutes from `since`.
std::optional<FlowRuntime::TimePoint> FlowRuntime::dueAt(const vasdk::flow::Trigger& trigger, TimePoint since) const {
    const auto& schedule = trigger.source().schedule();
    if (schedule.every_minutes() > 0) return since + std::chrono::minutes(schedule.every_minutes());
    const std::string at = render(schedule.at());
    std::tm local{};
    const std::time_t sinceSeconds = std::chrono::system_clock::to_time_t(since);
#ifdef _WIN32
    localtime_s(&local, &sinceSeconds);
#else
    localtime_r(&sinceSeconds, &local);
#endif
    int year = 0, month = 0, day = 0, hour = 0, minute = 0;
    const bool once = std::sscanf(at.c_str(), "%d-%d-%dT%d:%d", &year, &month, &day, &hour, &minute) == 5;
    if (once) {
        local.tm_year = year - 1900;
        local.tm_mon = month - 1;
        local.tm_mday = day;
    } else if (std::sscanf(at.c_str(), "%d:%d", &hour, &minute) != 2) {
        return std::nullopt;   // not a time (a reference not set yet)
    }
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = 0;
    local.tm_isdst = -1;
    auto due = std::chrono::system_clock::from_time_t(std::mktime(&local));
    if (!once && due <= since) due += std::chrono::hours(24);   // daily: tomorrow's, once today's has passed
    if (once && due <= since) return std::nullopt;             // once, and already past
    return due;
}

Reply FlowRuntime::checkTriggers(bool betweenTurns) {
    Reply reply;
    const auto when = now();
    for (const auto& trigger : _agent->definition().triggers()) {
        const auto& source = trigger.source();
        if (source.has_schedule()) {
            const auto seen = _scheduleChecked.find(trigger.name());
            if (seen == _scheduleChecked.end()) {   // first look: counted from now, nothing past fires
                _scheduleChecked[trigger.name()] = when;
                continue;
            }
            const auto due = dueAt(trigger, seen->second);
            if (!due || *due > when) continue;
            seen->second = when;
            arbitrate(trigger, {}, betweenTurns, reply);
        } else if (source.has_context_change()) {
            const bool holdsNow = holds(source.context_change().condition());
            const auto seen = _contextHeld.find(trigger.name());
            const std::optional<bool> before = seen == _contextHeld.end() ? std::nullopt : std::optional<bool>(seen->second);
            _contextHeld[trigger.name()] = holdsNow;
            if (!before || *before == holdsNow) continue;   // its first value, or no change
            const auto edge = source.context_change().edge();
            if (edge == vasdk::flow::ContextChange::BOTH || (edge == vasdk::flow::ContextChange::RISING) == holdsNow)
                arbitrate(trigger, {}, betweenTurns, reply);
        }
    }
    if (!reply.text.empty() || reply.expectsReply) finish(reply);
    return reply;
}

std::optional<std::chrono::system_clock::time_point> FlowRuntime::nextScheduledTrigger() const {
    std::optional<TimePoint> next;
    for (const auto& trigger : _agent->definition().triggers()) {
        if (!trigger.source().has_schedule()) continue;
        const auto seen = _scheduleChecked.find(trigger.name());
        const auto due = dueAt(trigger, seen == _scheduleChecked.end() ? now() : seen->second);
        if (due && (!next || *due < *next)) next = due;
    }
    return next;
}

std::string FlowRuntime::triggerState() const {
    nlohmann::json state = {{"schedules", nlohmann::json::object()}, {"context", nlohmann::json::object()}};
    for (const auto& [name, at] : _scheduleChecked)
        state["schedules"][name] = std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count();
    for (const auto& [name, held] : _contextHeld) state["context"][name] = held;
    return state.dump();
}

bool FlowRuntime::restoreTriggerState(const std::string& json) {
    const auto state = nlohmann::json::parse(json, nullptr, false);
    if (state.is_discarded() || !state.is_object()) return false;
    const auto schedules = state.value("schedules", nlohmann::json::object());
    const auto context = state.value("context", nlohmann::json::object());
    for (const auto& [name, at] : schedules.items())
        if (at.is_number_integer()) _scheduleChecked[name] = TimePoint(std::chrono::milliseconds(at.get<long long>()));
    for (const auto& [name, held] : context.items())
        if (held.is_boolean()) _contextHeld[name] = held.get<bool>();
    return true;
}

std::vector<std::pair<std::string, int>> FlowRuntime::inactivityTriggers() const {
    std::vector<std::pair<std::string, int>> found;
    for (const auto& trigger : _agent->definition().triggers())
        if (trigger.source().has_inactivity()) found.emplace_back(trigger.name(), trigger.source().inactivity().after_ms());
    return found;
}

// How to listen for the answer: when it's over (a number said with pauses, a quick yes), and
// words the speech recognizer should expect (the choices, the asked slot's values, the page's intents).
void FlowRuntime::listenFor(Reply& reply) const {
    auto& expect = reply.expectation;
    if (expect.turn_end() == Expectation::TURN_END_UNSET) {
        if (expect.mode() == Expectation::DIGITS || expect.keyboard() == Expectation::EMAIL) expect.set_turn_end(Expectation::PATIENT);
        else if (expect.mode() == Expectation::YES_NO || expect.mode() == Expectation::CONFIRMATION) expect.set_turn_end(Expectation::SNAPPY);
    }
    const size_t mostHints = 50;
    std::vector<std::string> hints(expect.hints().begin(), expect.hints().end());
    auto add = [&hints, mostHints](const std::string& phrase) {
        if (!phrase.empty() && hints.size() < mostHints && std::find(hints.begin(), hints.end(), phrase) == hints.end())
            hints.push_back(phrase);
    };
    for (const auto& choice : reply.choices) add(choice.label);
    if (const auto* slot = askedSlot()) {
        for (const auto& value : slot->values()) add(value);
        if (!slot->entity().empty())
            for (const auto& value : _agent->entities().values(entityName(slot->entity()), _dynamicEntities)) {
                add(value.spoken().empty() ? value.value() : value.spoken());
                for (const auto& synonym : value.synonyms()) add(synonym);
            }
    }
    if (started())
        for (const auto& route : _agent->page(_position).routes())
            for (const auto& intent : _agent->definition().intents())
                if (intent.name() == route.intent())
                    for (const auto& example : intent.examples())
                        if (example.find('@') == std::string::npos) add(withoutWildcards(example));
    expect.clear_hints();
    for (const auto& hint : hints) expect.add_hints(hint);
}

std::vector<std::string> FlowRuntime::sensitiveValues() const {
    std::vector<std::string> values;
    auto add = [&](const Path& path) {
        for (const bool spoken : {false, true}) {
            const Value value = resolve(path, spoken);
            if (value.kind_case() == Value::kStringValue || value.kind_case() == Value::kNumberValue) values.push_back(toText(value));
        }
    };
    for (const auto& param : _agent->definition().session_params())
        if (param.sensitive()) add({"session", param.name()});
    if (_form)
        for (const auto& slot : _form->goal->slots())
            if (slot.sensitive()) add({"form", slot.name()});
    return values;
}

std::string FlowRuntime::say(const vasdk::flow::Say& say, Reply& reply) {
    std::string text = pick(say.text(), &say);
    const std::string ssml = say.ssml().empty() ? std::string() : render(say.ssml());
    if (text.empty()) text = withoutTags(ssml);
    // Who decides on speech over this part: its own choice, else its page's.
    std::optional<vasdk::engine::Backchannel::BargeInDecision> bargeInDecision;
    if (say.has_barge_in_decision()) bargeInDecision = say.barge_in_decision();
    else if (started() && _agent->page(_position).has_barge_in_decision()) bargeInDecision = _agent->page(_position).barge_in_decision();
    append(reply, text, !say.has_interruptible() || say.interruptible(), ssml, say.voice(), say.has_speed() ? say.speed() : 0.f,
           bargeInDecision);
    if (say.has_ui()) reply.ui.MergeFrom(say.ui());
    if (say.has_follow_up_listen_ms()) reply.followUpListenMs = say.follow_up_listen_ms();
    return text;
}

std::string FlowRuntime::render(const std::string& text) const {
    return renderTemplate(text, TemplateScope{[this](const Path& path) { return resolve(path, true); },
                                              [this](const Path& path) { return resolve(path, false); }, now(),
                                              &_agent->languages().speaking()});
}

std::string FlowRuntime::pick(const Texts& texts, const void* key) {
    if (texts.empty()) return {};
    auto& count = _sayCounts[key];
    return render(texts.Get(static_cast<int>(count++ % texts.size())));
}

std::string FlowRuntime::sayOne(const Texts& texts, const void* key, Reply& reply) {
    const std::string text = pick(texts, key);
    append(reply, text);
    return text;
}

std::string FlowRuntime::ask(const Texts& texts, const void* key, const std::string& fallback, Reply& reply) {
    std::string question = texts.empty() ? fallback : sayOne(texts, key, reply);
    if (texts.empty()) append(reply, fallback);
    _lastQuestion = question;
    _questionChoices.clear();
    _expectation = formExpectation();
    if (const auto* slot = askedSlot()) reply.choices = slotChoices(*slot);
    reply.expectsReply = true;
    return question;
}

// What the form is asking for: what to change, a slot, or a yes to the read-back.
Expectation FlowRuntime::formExpectation() const {
    Expectation expectation;
    if (_form->awaitingChange) {
        expectation.set_mode(Expectation::OPEN);
    } else if (const auto* slot = askedSlot()) {
        expectation = slotExpectation(*slot);
    } else if (_form->awaitingConfirmation) {
        expectation.set_mode(Expectation::CONFIRMATION);
    }
    return expectation;
}

const vasdk::goal::Slot* FlowRuntime::askedSlot() const {
    if (!_form || _form->asking.empty() || _form->awaitingChange || _form->awaitingConfirmation) return nullptr;
    for (const auto& slot : _form->goal->slots())
        if (slot.name() == _form->asking) return &slot;
    return nullptr;
}

// A slot's values as buttons: its list entity's or ENUM values, when there are few.
std::vector<ReplyChoice> FlowRuntime::slotChoices(const vasdk::goal::Slot& slot) const {
    std::vector<ReplyChoice> choices;
    if (!slot.entity().empty()) {
        for (const auto& value : _agent->entities().values(entityName(slot.entity()), _dynamicEntities))
            choices.push_back({value.spoken().empty() ? value.value() : value.spoken(), value.value()});
    } else if (slot.type() == vasdk::goal::Slot::ENUM) {
        for (const auto& value : slot.values()) choices.push_back({value, value});
    }
    if (choices.size() > maxSlotChoices) choices.clear();
    return choices;
}

// The most digits said or written in a row ("five five five, one two" → 5).
size_t FlowRuntime::digitCount(const std::string& text) const {
    const auto run = _agent->entities().find("sys.digits", text);
    return run ? run->value.string_value().size() : 0;
}

// The answer to the slot asked: its digits when DIGITS are expected of a plain slot, else as
// readSlot reads it.
std::optional<std::string> FlowRuntime::readAnswer(const vasdk::goal::Slot& slot, const std::string& text) const {
    using Slot = vasdk::goal::Slot;
    if (_expectation.mode() != Expectation::DIGITS || !slot.entity().empty() ||
        (slot.type() != Slot::STRING && slot.type() != Slot::ENUM))
        return readSlot(slot, text);
    const auto run = _agent->entities().find("sys.digits", text);
    if (!run) return std::nullopt;
    const auto& digits = run->value.string_value();
    const auto count = static_cast<int>(digits.size());
    if ((_expectation.has_min_digits() && count < _expectation.min_digits()) ||
        (_expectation.has_max_digits() && count > _expectation.max_digits()))
        return std::nullopt;
    return digits;
}

//  Forms

bool FlowRuntime::saysSkip(const std::string& text) const {
    nlu::NluRequest request;
    request.text = text;
    request.candidates = {"sys.skip"};
    return !rules()->understand(request).intents.empty();
}

// Every value of a list slot named in the words, in the order said: "tires and an oil change".
nlohmann::json FlowRuntime::readList(const vasdk::goal::Slot& slot, const std::string& text) const {
    nlohmann::json values = nlohmann::json::array();
    auto add = [&values](const std::string& value) {
        if (std::find(values.begin(), values.end(), value) == values.end()) values.push_back(value);
    };
    if (!slot.entity().empty()) {
        for (const auto& match : _agent->entities().findAll(text, _dynamicEntities, now(), entitySpans(text)))
            if (match.entity == entityName(slot.entity())) {
                _slotEntities[match.entity + '\n' + slotText(match.value)] = match;
                add(toText(match.value));
            }
    } else {
        const auto words = splitWords(text);
        std::vector<std::pair<size_t, std::string>> found;   // where it was said, the value
        for (const auto& value : slot.values()) {
            const auto valueWords = splitWords(value);
            const auto at = std::search(words.begin(), words.end(), valueWords.begin(), valueWords.end());
            if (!valueWords.empty() && at != words.end()) found.emplace_back(static_cast<size_t>(at - words.begin()), value);
        }
        std::sort(found.begin(), found.end());
        for (const auto& [at, value] : found) add(value);
    }
    return values;
}

// Sets a slot; a changed answer clears the slots whose condition reads it ("make it an oil change"
// clears the tire size), so they're asked again if they still apply.
bool FlowRuntime::setSlot(const std::string& name, const std::string& value) {
    const auto before = _form->state->slotValueJson(name);
    _form->state->setNow(now());   // must_be_future counts from the conversation's clock
    if (!_form->state->updateSlot(name, value).valid) return false;
    if (before.is_null() || before == _form->state->slotValueJson(name)) return true;
    for (const auto& slot : _form->goal->slots()) {
        if (slot.condition().empty() || _form->state->slotValueJson(slot.name()).is_null()) continue;
        const auto condition = _agent->expression(slot.condition());
        if (!condition) continue;
        const auto& references = condition->references();
        const bool reads = std::any_of(references.begin(), references.end(), [&](const Path& path) {
            return path.size() >= 2 && path[0] == "form" && path[1] == name;
        });
        if (reads) _form->state->clearSlot(slot.name());
    }
    return true;
}

bool FlowRuntime::formActive() const {
    if (!_form) return false;
    const bool needsYes = _form->goal->require_confirmation() && !_form->state->isConfirmed();
    return !_form->state->isComplete() || needsYes || _form->awaitingChange;
}

// Fills the slots whose values the user named ("make it tire repair"): the empty ones, or any with
// `overwrite`. True when a value changed.
bool FlowRuntime::fillNamedValues(const std::string& text, bool overwrite) {
    bool filled = false;
    for (const auto& slot : _form->goal->slots()) {
        if (slot.name() == _form->asking || !isUnmistakable(slot, overwrite)) continue;
        if (!overwrite && !_form->state->slotValueJson(slot.name()).is_null()) continue;
        const auto value = readSlot(slot, text);
        if (!value || toText(slotValue(*_form->state, slot.name())) == *value) continue;
        filled = setSlot(slot.name(), *value) || filled;
    }
    return filled;
}

// Whether a slot's value can't be mistaken for other words: a list value, a list, pattern or code
// entity (the app's own values: "text Sam" names a contact), or a date, time, duration, email or
// phone number that only this slot takes ("set a timer for 10 minutes" fills the duration, but a
// form with a start and an end date can't tell which "Tuesday" is).
bool FlowRuntime::isUnmistakable(const vasdk::goal::Slot& slot, bool correction) const {
    if (slot.entity().empty() && slot.type() == vasdk::goal::Slot::ENUM) return true;
    // A correction ("no, Tuesday") may name the value of a slot read by its type (DATE, PHONE) too.
    auto entityOf = [correction](const vasdk::goal::Slot& candidate) {
        return candidate.entity().empty() && correction ? systemEntityOf(candidate.type()) : entityName(candidate.entity());
    };
    const auto name = entityOf(slot);
    const auto* entity = slot.entity().empty() ? nullptr : _agent->entities().type(name);
    if (entity && (entity->has_list() || entity->has_pattern() || entity->has_code())) return true;
    constexpr const char* systemEntities[] = {"sys.duration", "sys.date", "sys.time", "sys.datetime", "sys.email", "sys.phone"};
    if (std::find(std::begin(systemEntities), std::end(systemEntities), name) == std::end(systemEntities))
        return false;   // numbers neither: "3 eggs" isn't a quantity slot's
    return std::count_if(_form->goal->slots().begin(), _form->goal->slots().end(),
                         [&](const vasdk::goal::Slot& other) { return entityOf(other) == name; }) == 1;
}

// Takes the user's words as an answer to the form: to its read-back, to "what would you like to
// change?", or to the slot asked for. False when it reads nothing in them.
bool FlowRuntime::fillForm(const std::string& text) {
    auto& form = *_form;
    bool used = false;
    if (form.awaitingConfirmation) {
        const auto answer = extractYesNo(text, _agent->entities());
        if (!answer) return correctReadBack(text);
        answerReadBack(*answer, text);
        used = true;
    } else if (form.awaitingChange) {
        used = fillNamedValues(text, true) || clearNamedSlot(text);
        if (used) form.awaitingChange = false;
    } else {
        used = fillAskedSlot(text);
        used = fillNamedValues(text, false) || used;
    }
    if (used) form.reprompts = 0;
    return used;
}

// "To John" at "Send it to Sarah?": a new value is a no with it, and is read back again.
bool FlowRuntime::correctReadBack(const std::string& text) {
    if (!fillNamedValues(text, true)) return false;
    _form->awaitingConfirmation = false;
    return true;
}

// A yes confirms the form. A no with a value ("no, make it Tuesday") changes it straight away; a
// plain no asks what to change.
void FlowRuntime::answerReadBack(bool yes, const std::string& text) {
    _form->awaitingConfirmation = false;
    if (!yes) _form->awaitingChange = !fillNamedValues(text, true);
    // Cut off before its end, the read-back wasn't all heard: it's read again.
    else if (!_replyCut) _form->state->setConfirmed(true);
}

// "The phone number", or a word of it no other slot's name has ("the phone"): that slot is asked for again.
bool FlowRuntime::clearNamedSlot(const std::string& text) {
    const auto words = splitWords(text);
    const vasdk::goal::Slot* named = nullptr;
    int partlyNamed = 0;
    for (const auto& slot : _form->goal->slots()) {
        const auto name = splitWords(spokenName(slot.name()));
        if (std::search(words.begin(), words.end(), name.begin(), name.end()) != words.end()) {
            _form->state->clearSlot(slot.name());
            return true;
        }
        if (std::find_first_of(name.begin(), name.end(), words.begin(), words.end()) == name.end()) continue;
        named = &slot;
        ++partlyNamed;
    }
    if (partlyNamed != 1) return false;
    _form->state->clearSlot(named->name());
    return true;
}

// The answer to the slot just asked for. "I don't know" leaves a skippable slot empty; any other
// is asked again.
bool FlowRuntime::fillAskedSlot(const std::string& text) {
    const auto* slot = findSlot(*_form->goal, _form->asking);
    if (!slot) return false;
    if (saysSkip(text)) return slot->skippable() && _form->state->prefillSlot(slot->name(), "");
    if (slot->list()) {
        const auto values = readList(*slot, text);
        return !values.empty() && _form->state->prefillSlot(slot->name(), values);
    }
    const auto value = readAnswer(*slot, text);
    return value && setSlot(slot->name(), *value);
}

// Asks for what the form still needs: the next slot, the read-back, or what to change. Once it
// has everything, the first condition route that holds is taken.
FlowRuntime::Outcome FlowRuntime::advanceForm(Reply& reply) {
    auto& form = *_form;
    form.asking.clear();
    const auto& goal = *form.goal;
    if (form.awaitingChange) {
        ask(goal.change(), &goal.change(), replies().what_to_change(), reply);
        return {};
    }
    const auto missing = form.state->missingSlots();
    if (!missing.empty()) {
        form.asking = missing.front();
        askSlot(*findSlot(goal, form.asking), reply);
        return {};
    }
    if (goal.require_confirmation() && !form.state->isConfirmed()) {
        form.awaitingConfirmation = true;
        ask(goal.confirm(), &goal.confirm(), "", reply);
        return {};
    }
    return conditionRoute(reply);
}

// The answer fit nothing: asks again, or, after too many in a row, takes the page's route for
// $form.failed or its max-reprompts handler.
FlowRuntime::Outcome FlowRuntime::repromptForm(Reply& reply) {
    auto& form = *_form;
    reply.matched = false;
    reply.event = eventNoMatch;
    const int limit = form.goal->max_reprompts() > 0 && !_expectation.has_max_reprompts() ? form.goal->max_reprompts()
                                                                                          : maxReprompts();
    if (++form.reprompts > limit && !form.failed) {
        form.failed = true;
        auto outcome = conditionRoute(reply);
        if (outcome.moves() || !reply.text.empty()) return outcome;
        if (const auto* handler = findHandler(eventMaxReprompts)) {
            reply.event = eventMaxReprompts;
            return runHandler(*handler, reply);
        }
    }
    const auto& goal = *form.goal;
    if (form.awaitingConfirmation) {
        append(reply, replies().say_yes_or_no());
        ask(goal.confirm(), &goal.confirm(), "", reply);
    } else if (form.awaitingChange) {
        ask(goal.change(), &goal.change(), replies().what_to_change(), reply);
    } else {
        const auto* slot = findSlot(goal, form.asking);
        if (!slot) return advanceForm(reply);
        repromptSlot(*slot, reply);
    }
    return {};
}

void FlowRuntime::askSlot(const vasdk::goal::Slot& slot, Reply& reply) {
    ask(slot.prompt(), &slot.prompt(), withValues(replies().ask_slot(), {{"slot", spokenName(slot.name())}}), reply);
}

// Asks for the slot again, in its own words when it has them.
void FlowRuntime::repromptSlot(const vasdk::goal::Slot& slot, Reply& reply) {
    const auto digits = digitCount(_inputText);
    const bool tooFewDigits = _expectation.mode() == Expectation::DIGITS && digits > 0 && _expectation.has_min_digits() &&
                              digits < static_cast<size_t>(_expectation.min_digits());
    // Too few digits: say so, rather than that the answer wasn't understood.
    const auto& reprompt = tooFewDigits ? slot.expect().partial_reprompt() : slot.reprompt();
    if (!reprompt.empty()) {
        ask(reprompt, &reprompt, "", reply);
        return;
    }
    if (!tooFewDigits) {
        append(reply, replies().did_not_get_that());
    } else if (const auto& forms = replies().too_few_digits(); !forms.empty()) {
        append(reply, withValues(_agent->languages().speaking().plural({forms.begin(), forms.end()}, static_cast<double>(digits)),
                                 {{"count", std::to_string(digits)}}));
    }
    askSlot(slot, reply);
}

FlowRuntime::Outcome FlowRuntime::conditionRoute(Reply& reply) {
    for (const auto& route : _agent->page(_position).routes())
        if (route.intent().empty() && route.entity().empty() && holds(route.condition())) return takeRoute(route, reply);
    return {};
}

PageChange FlowRuntime::changeTo(CompiledAgent::PageRef target, std::string reason) const {
    PageChange change;
    change.fromFlow = flowName();
    change.fromPage = pageName();
    change.toFlow = _agent->flow(target).name();
    change.toPage = _agent->page(target).name();
    change.reason = std::move(reason);
    return change;
}

// Enters a page, and the ones its steps move on to, up to maxTransitions. A page that its
// envelopes' guards keep the user from is never entered: the guard says where to go instead.
void FlowRuntime::moveTo(CompiledAgent::PageRef target, std::string reason, Reply& reply) {
    std::optional<CompiledAgent::PageRef> next = target;
    for (int transitions = 0; next; ++transitions) {
        if (transitions == maxTransitions) {
            spdlog::error("[FlowRuntime] {} pages entered in one turn (a goto loop?): staying on \"{}\"",
                          maxTransitions, pageName());
            return;
        }
        const auto* guard = failingGuard(*next);
        auto outcome = guard ? runGuard(*guard, reply) : enterPage(*next, reason, reply);
        if (outcome.ended || outcome.endFlow) {
            follow(std::move(outcome), reply);
            return;
        }
        if (guard && (!outcome.jump || *outcome.jump == *next)) {   // nowhere else to go: stay, and ask again
            if (started() && !reply.expectsReply) askAgain(reply);
            return;
        }
        if (outcome.jump && outcome.pushFlow) pushFrame();
        next = outcome.jump;
        reason = outcome.reason;
    }
}

// Makes a page the current one and runs what it does on arrival: its type's steps, its own, then
// its form's first question.
FlowRuntime::Outcome FlowRuntime::enterPage(CompiledAgent::PageRef page, const std::string& reason, Reply& reply) {
    reply.pageChanges.push_back(changeTo(page, reason));
    const bool samePage = _position == page;
    _position = page;
    _lastQuestion.clear();
    _questionChoices.clear();
    _expectation.Clear();
    _pageLocals.Clear();
    _misses = 0;
    openForm(samePage);
    auto outcome = enterPageType(reply);
    if (!outcome.moves()) outcome = run(_agent->page(_position).on_enter(), reply);
    if (outcome.ended || outcome.jump || !_form) return outcome;
    if (!samePage && !_inputText.empty()) fillNamedValues(_inputText, false);   // "book an oil change"
    return advanceForm(reply);
}

// The page's form starts empty on arrival, and keeps its values on CURRENT_PAGE.
void FlowRuntime::openForm(bool samePage) {
    const auto* goal = _agent->goal(_agent->page(_position).form().goal());
    if (!goal) {
        _form.reset();
        return;
    }
    if (samePage && _form) return;
    _form.emplace();
    _form->goal = goal;
    _form->state = _agent->newGoalState(goal->name());
    if (!_resumedSlots || _resumedSlots->first != goal->name()) return;
    for (const auto& [name, value] : _resumedSlots->second.items())   // resume(): what the caller gave last time
        if (!_form->state->prefillSlot(name, value))
            spdlog::info("[FlowRuntime] the saved value of slot \"{}\" doesn't fit any more", name);
    _resumedSlots.reset();
}

// What the page's type does on arrival: the steps an agent file declares, or its C++ callback.
FlowRuntime::Outcome FlowRuntime::enterPageType(Reply& reply) {
    const auto& extensions = _agent->extensions(_position);
    if (extensions.declaredType) return run(extensions.declaredType->on_enter(), reply);
    if (!extensions.registeredType || !extensions.registeredType->onEnter) return {};
    TurnContext turn(*this, reply);
    extensions.registeredType->onEnter(paramsOf(extensions), turn);
    return fromContext(turn);
}

void FlowRuntime::end(Reply& reply) {
    _ended = true;
    _stack.clear();
    reply.endsSession = true;
    reply.expectsReply = false;
}

} // namespace flow
} // namespace va
