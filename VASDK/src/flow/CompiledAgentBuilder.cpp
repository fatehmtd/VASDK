#include "CompiledAgentBuilder.h"

#include "flow/ExamplePattern.h"
#include "flow/SlotExtraction.h"
#include "goal/GoalState.h"

#include <google/protobuf/duration.pb.h>
#include <google/protobuf/empty.pb.h>
#include <google/protobuf/field_mask.pb.h>
#include <google/protobuf/struct.pb.h>
#include <google/protobuf/timestamp.pb.h>
#include <google/protobuf/util/json_util.h>
#include <google/protobuf/wrappers.pb.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <regex>
#include <sstream>

namespace va {
namespace flow {

namespace {

using LanguagePacks = std::vector<std::shared_ptr<const nlu::Language>>;

// How messages name the declaration at `index`: its name, else its place ("intent 3").
std::string labelOf(const std::string& kind, const std::string& name, int index) {
    return kind + " " + (name.empty() ? std::to_string(index + 1) : quoted(name));
}

goal::SlotType slotType(vasdk::goal::Slot::Type type) {
    using Type = vasdk::goal::Slot;
    switch (type) {
    case Type::PHONE: return goal::SlotType::PHONE;
    case Type::EMAIL: return goal::SlotType::EMAIL;
    case Type::DATE: return goal::SlotType::DATE;
    case Type::TIME: return goal::SlotType::TIME;
    case Type::DATETIME: return goal::SlotType::DATETIME;
    case Type::NUMBER: return goal::SlotType::NUMBER;
    case Type::INTEGER: return goal::SlotType::INTEGER;
    case Type::BOOLEAN: return goal::SlotType::BOOLEAN;
    case Type::ENUM: return goal::SlotType::ENUM;
    default: return goal::SlotType::STRING;
    }
}

// The GoalState type that stores an entity's values.
goal::SlotType entitySlotType(const EntityCatalog& entities, const std::string& name) {
    std::string base = name;
    if (const auto* type = entities.type(name); type && type->has_derived()) base = entityName(type->derived().base());
    if (base == "sys.integer" || base == "sys.number") return goal::SlotType::NUMBER;
    if (base == "sys.phone") return goal::SlotType::PHONE;
    if (base == "sys.yes_no") return goal::SlotType::BOOLEAN;
    return goal::SlotType::STRING;
}

// Key-like literals: API keys and tokens of common services, private keys, bearer tokens.
const std::regex& secretPattern() {
    static const std::regex pattern(
        R"(sk-[A-Za-z0-9_-]{20,}|AKIA[0-9A-Z]{16}|gh[pousr]_[A-Za-z0-9]{30,}|xox[abprs]-[A-Za-z0-9-]{10,})"
        R"(|AIza[0-9A-Za-z_-]{35}|-----BEGIN [A-Z ]*PRIVATE KEY-----|[Bb]earer +[A-Za-z0-9._~+/=-]{16,})");
    return pattern;
}

// "${ACME_KEY}", with or without a default; "${session.x}" is a reference.
const std::regex& environmentPattern() {
    static const std::regex pattern(R"(\$\{[A-Z_][A-Z0-9_]*(:-[^}]*)?\})");
    return pattern;
}

// Calls `visit` with each string field in `message`, and where it is ("tools[1].http.headers[2].value").
void forEachString(const google::protobuf::Message& message, const std::string& at,
                   const std::function<void(const std::string& text, const std::string& where)>& visit) {
    using Field = google::protobuf::FieldDescriptor;
    const auto* reflection = message.GetReflection();
    std::vector<const Field*> fields;
    reflection->ListFields(message, &fields);
    for (const auto* field : fields) {
        const std::string name = (at.empty() ? "" : at + ".") + std::string(field->name());
        const bool repeated = field->is_repeated();
        const int count = repeated ? reflection->FieldSize(message, field) : 1;
        for (int index = 0; index < count; ++index) {
            const std::string where = repeated ? name + "[" + std::to_string(index + 1) + "]" : name;
            if (field->cpp_type() == Field::CPPTYPE_STRING && field->type() != Field::TYPE_BYTES) {
                visit(repeated ? reflection->GetRepeatedString(message, field, index) : reflection->GetString(message, field), where);
            } else if (field->cpp_type() == Field::CPPTYPE_MESSAGE) {
                forEachString(repeated ? reflection->GetRepeatedMessage(message, field, index) : reflection->GetMessage(message, field),
                              where, visit);
            }
        }
    }
}

// The same language code, in any case: "fr-CA" and "fr_ca".
bool sameCode(const std::string& left, const std::string& right) {
    const auto normalized = [](char letter) {
        return letter == '_' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
    };
    return std::equal(left.begin(), left.end(), right.begin(), right.end(),
                      [&](char one, char other) { return normalized(one) == normalized(other); });
}

// The first pack for a code, in the sources' order: the same code first, then the same language
// ("fr-CA" → "fr"). nullptr when there is none.
std::shared_ptr<const nlu::Language> findLanguage(const std::vector<const LanguagePacks*>& sources, const std::string& code) {
    for (const auto* source : sources)
        for (const auto& language : *source)
            if (sameCode(language->code(), code)) return language;
    for (const auto* source : sources)
        for (const auto& language : *source)
            if (language->serves(code)) return language;
    return nullptr;
}

// A bound written as a number; nullopt for an expression, known only in a conversation.
std::optional<double> literalNumber(const std::string& text) {
    char* end = nullptr;
    const double number = std::strtod(text.c_str(), &end);
    if (text.empty() || end == text.c_str() || *end != '\0') return std::nullopt;
    return number;
}

// Whether an HTTP header usually carries a credential.
bool holdsSecret(const std::string& header) {
    std::string lower = header;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char letter) { return std::tolower(letter); });
    return lower == "authorization" || lower.find("key") != std::string::npos || lower.find("token") != std::string::npos ||
           lower.find("secret") != std::string::npos;
}

// The well-known types an agent may name as params ("google.protobuf.Empty"): referenced, so a
// static link (Android) keeps them in the generated pool.
void keepWellKnownTypes() {
    for (const auto* known : {google::protobuf::Empty::descriptor(), google::protobuf::Struct::descriptor(),
                              google::protobuf::Timestamp::descriptor(), google::protobuf::Duration::descriptor(),
                              google::protobuf::StringValue::descriptor(), google::protobuf::FieldMask::descriptor()})
        (void)known;
}

} // namespace

CompiledAgent::Builder::Builder(vasdk::flow::Agent agent, std::shared_ptr<const ImportedTypes> imports,
                                std::shared_ptr<const FlowRegistry> registry, std::map<std::string, std::string> intentFiles)
    : _compiled(new CompiledAgent()), _definition(_compiled->_agent), _intentFiles(std::move(intentFiles)) {
    _compiled->_agent = std::move(agent);
    _compiled->_imports = std::move(imports);
    _compiled->_registry = registry ? std::move(registry) : FlowRegistry::defaults();
    keepWellKnownTypes();
}

std::shared_ptr<const CompiledAgent> CompiledAgent::Builder::build(std::string* error, std::vector<std::string>* warnings) {
    declareIntents();
    chooseLanguages();
    _compiled->_rules = std::make_shared<nlu::RuleNluProvider>(_definition.intents(), _compiled->_languages);
    _compiled->_exactRules = std::make_shared<nlu::RuleNluProvider>(_definition.intents(), _compiled->_languages, 1.0f);
    declareSessionParams();
    checkSecrets();
    declareTools();
    declareGoals();
    declarePageTypes();
    buildEntities();
    for (const auto& param : _definition.session_params()) checkSessionParam(param);
    for (const auto& goal : _definition.goals()) buildGoal(goal);
    declareFlows();
    findStartPage();
    declareEnvelopes();

    checkEnvelopes();
    checkPages();
    warnUnusedEnvelopes();
    if (_errors.empty()) indexPages();
    checkProactivePolicy();
    checkTriggers();
    warnUnreachedPages();
    warnUnusedIntents();
    warnSharedExamples();
    warnUnusedGoals();

    if (warnings) warnings->insert(warnings->end(), _warnings.begin(), _warnings.end());
    if (_errors.empty()) return _compiled;
    if (error) {
        error->clear();
        for (const auto& line : _errors) *error += (error->empty() ? "" : "\n") + line;
    }
    return nullptr;
}

void CompiledAgent::Builder::declareIntents() {
    std::set<std::string> names;
    for (int index = 0; index < _definition.intents_size(); ++index) {
        const auto& intent = _definition.intents(index);
        const std::string where = labelOf("intent", intent.name(), index);
        checkName(where, intent.name(), [&] { return names.insert(intent.name()).second; });
        for (const auto& example : intent.examples()) checkExample(example, where);
        if (intent.examples().empty()) error(where, "has no examples");
    }
}

void CompiledAgent::Builder::checkExample(const std::string& example, const std::string& where) {
    std::vector<std::string> tokens;
    std::istringstream read(example);
    for (std::string token; read >> token;) tokens.push_back(token);
    const bool onlyWildcards = !tokens.empty() && std::all_of(tokens.begin(), tokens.end(), isWildcard);
    if (onlyWildcards) error(where, "example " + quoted(example) + " is only wildcards: it would match anything");
    else if (splitWords(example).empty()) error(where, "example " + quoted(example) + " has no words");
    else if (tokens.front() == "*" || tokens.back() == "*")
        warn(where, "example " + quoted(example) + ": a * at its start or end adds nothing, examples are found anywhere in the words");
}

/**
 * Its languages: the locale first, then the others; each from the agent's own packs, then the
 * app's (FlowRegistry::addLanguage), then VASDK's built-in one.
 */
void CompiledAgent::Builder::chooseLanguages() {
    const LanguagePacks own = compileLanguages();
    const LanguagePacks builtIn{nlu::Language::builtIn()};
    const std::vector<const LanguagePacks*> sources{&own, &_compiled->registry().languages(), &builtIn};
    std::vector<std::string> codes;
    if (!_definition.locale().empty()) codes.push_back(_definition.locale());
    codes.insert(codes.end(), _definition.languages().begin(), _definition.languages().end());
    if (codes.empty()) codes.push_back("en-US");
    LanguagePacks chosen;
    for (const auto& code : codes) {
        auto language = findLanguage(sources, code);
        if (!language)
            error("language " + quoted(code), "has no pack: add one with language_files (start from VASDK's languages/en-US.txtpb), or "
                                              "FlowRegistry::addLanguage; en-US is built in");
        else if (std::find(chosen.begin(), chosen.end(), language) == chosen.end())
            chosen.push_back(std::move(language));
    }
    if (chosen.empty()) chosen.push_back(builtIn.front());
    _compiled->_languages = std::make_shared<const nlu::Languages>(std::move(chosen));
}

/** The agent's own language packs, without those that have a mistake. */
std::vector<std::shared_ptr<const nlu::Language>> CompiledAgent::Builder::compileLanguages() {
    LanguagePacks packs;
    for (int index = 0; index < _definition.language_defs_size(); ++index) {
        std::string languageError;
        auto language = nlu::Language::compile(_definition.language_defs(index), &languageError);
        if (language) packs.push_back(std::move(language));
        else error("language_defs[" + std::to_string(index) + "]", languageError);
    }
    return packs;
}

void CompiledAgent::Builder::declareSessionParams() {
    for (int index = 0; index < _definition.session_params_size(); ++index) {
        const auto& param = _definition.session_params(index);
        const std::string where = labelOf("session param", param.name(), index);
        checkName(where, param.name(), [&] { return _compiled->_sessionParams.emplace(param.name(), index).second; });
        if (!fitsType(param.type(), param.default_()))
            error(where, "default doesn't fit its type " + vasdk::flow::SessionParam::Type_Name(param.type()));
    }
}

/** Secrets stay in the engine config: agent files are shared, committed and sent to tools. */
void CompiledAgent::Builder::checkSecrets() {
    forEachString(_definition, "", [this](const std::string& text, const std::string& where) {
        if (std::regex_search(text, environmentPattern()))
            error(where, "${...} reads the environment, which agent files can't: put secrets in the engine "
                         "config's security.secrets and read them in a tool header with $secrets.<name>");
        if (std::regex_search(text, secretPattern()))
            error(where, "looks like a secret (an API key or token): put it in the engine config's "
                         "security.secrets and read it in a tool header with $secrets.<name>");
        if (text.find("$secrets.") != std::string::npos && where.rfind("tools[", 0) != 0)
            error(where, "$secrets.<name> is only read in a tool's headers");
    });
}

void CompiledAgent::Builder::declareTools() {
    for (int index = 0; index < _definition.tools_size(); ++index) {
        const auto& tool = _definition.tools(index);
        const std::string where = labelOf("tool", tool.name(), index);
        checkName(where, tool.name(), [&] { return _tools.insert(tool.name()).second; });
        if (tool.has_http()) checkHttpTool(tool.http(), where);   // else the app provides it (FlowRegistry::addTool)
    }
}

void CompiledAgent::Builder::checkHttpTool(const vasdk::flow::HttpCall& http, const std::string& where) {
    if (http.url().rfind("https://", 0) != 0 && http.url().rfind("http://", 0) != 0)
        error(where, "http url must start with https:// (or http://)");
    if (!http.method().empty() && http.method() != "GET" && http.method() != "POST") error(where, "http method must be GET or POST");
    for (const auto& [header, value] : http.headers())
        if (holdsSecret(header) && value.find("$secrets.") == std::string::npos)
            error(where, "header " + quoted(header) + " holds a literal: read it from the engine config with $secrets.<name>");
}

void CompiledAgent::Builder::declareGoals() {
    for (int index = 0; index < _definition.goals_size(); ++index) {
        const auto& name = _definition.goals(index).name();
        checkName(labelOf("goal", name, index), name, [&] { return _compiled->_goals.emplace(name, index).second; });
    }
}

void CompiledAgent::Builder::declarePageTypes() {
    for (int index = 0; index < _definition.page_types_size(); ++index) {
        const auto& type = _definition.page_types(index);
        const std::string where = labelOf("page type", type.name(), index);
        checkName(where, type.name(), [&] { return _pageTypes.emplace(type.name(), &type).second; });
        if (!type.params_type().empty() && !findType(type.params_type()))
            error(where, "params_type " + quoted(type.params_type()) +
                             " is unknown: list its .proto in proto_imports, or link it into the app");
    }
}

/** The entity catalog, and the entities the intents' examples name. */
void CompiledAgent::Builder::buildEntities() {
    std::vector<std::string> entityErrors;
    _compiled->_entities = EntityCatalog(_compiled->_languages);
    _compiled->_entities.build(_definition.entity_types(), entityErrors, _compiled->_registry);
    _errors.insert(_errors.end(), entityErrors.begin(), entityErrors.end());
    for (const auto& entity : _compiled->_rules->entitiesUsed()) checkEntity("@" + entity, "intent examples");
}

/** Bounded NUMBERs and ENUMs: bounds that are expressions, an ENUM's list entity, what fits which. */
void CompiledAgent::Builder::checkSessionParam(const vasdk::flow::SessionParam& param) {
    using Param = vasdk::flow::SessionParam;
    const std::string where = "session param " + quoted(param.name());
    if (param.type() == Param::ENUM) {
        checkEnumParam(param, where);
        return;
    }
    const bool isNumber = param.type() == Param::NUMBER;
    if (!isNumber && (!param.min().empty() || !param.max().empty() || !param.step().empty() || param.out_of_range() != Param::ALLOW))
        error(where, "min, max, step and out_of_range are for a NUMBER (an ENUM's bounds are its values)");
    if (!param.entity().empty() || param.wrap()) error(where, "entity and wrap are for an ENUM");
    if (isNumber) checkNumberParam(param, where);
}

void CompiledAgent::Builder::checkNumberParam(const vasdk::flow::SessionParam& param, const std::string& where) {
    if (!param.min().empty()) compileExpression(param.min(), where + " min");
    if (!param.max().empty()) compileExpression(param.max(), where + " max");
    if (!param.step().empty()) compileExpression(param.step(), where + " step");
    const auto low = literalNumber(param.min());
    const auto high = literalNumber(param.max());
    const auto step = literalNumber(param.step());
    if (low && high && *low > *high) error(where, "min is more than max");
    if (step && *step <= 0) error(where, "step must be more than 0");
    if (param.default_().kind_case() != Value::kNumberValue) return;
    const double initial = param.default_().number_value();
    if ((low && initial < *low) || (high && initial > *high)) error(where, "default is outside min and max");
}

void CompiledAgent::Builder::checkEnumParam(const vasdk::flow::SessionParam& param, const std::string& where) {
    if (!param.min().empty() || !param.max().empty() || !param.step().empty())
        error(where, "an ENUM's bounds are its first and last values, and it moves one value at a time (or `by`)");
    if (param.out_of_range() == vasdk::flow::SessionParam::CLAMP)
        error(where, "out_of_range CLAMP is for a NUMBER: an ENUM has no nearest value");
    const auto* type = _compiled->_entities.type(entityName(param.entity()));
    if (!type || !type->has_list()) {
        error(where, "an ENUM needs `entity`, a list entity whose values are its levels (\"@brightness_level\")");
        return;
    }
    if (param.default_().kind_case() != Value::kStringValue || type->dynamic()) return;
    const auto& initial = param.default_().string_value();
    const auto& values = type->list().values();
    if (std::none_of(values.begin(), values.end(), [&](const vasdk::nlu::EntityValue& value) { return value.value() == initial; }))
        error(where, "default " + quoted(initial) + " isn't one of " + param.entity() + "'s values");
}

/** Checks a goal and builds what GoalState runs. */
void CompiledAgent::Builder::buildGoal(const vasdk::goal::GoalDefinition& goal) {
    const std::string where = "goal " + quoted(goal.name());
    _formGoal = &goal;
    auto running = std::make_shared<goal::GoalDefinition>();
    running->name = goal.name();
    running->objective = goal.objective();
    running->requireConfirmation = goal.require_confirmation();
    std::set<std::string> names;
    for (int index = 0; index < goal.slots_size(); ++index) {
        const auto& slot = goal.slots(index);
        const std::string slotWhere = labelOf(where + " slot", slot.name(), index);
        if (checkName(slotWhere, slot.name(), [&] { return names.insert(slot.name()).second; }) && isFormStatus(slot.name()))
            error(slotWhere, "is a reserved name ($form.complete, confirmed and failed)");
        checkSlot(slot, slotWhere);
        running->slots.push_back(runningSlot(slot, slotWhere));
    }
    if (goal.slots().empty()) error(where, "has no slots");
    if (goal.require_confirmation() && goal.confirm().empty())
        error(where, "has require_confirmation but no confirm text to read back");
    checkTemplates(goal.confirm(), where + " confirm");
    checkTemplates(goal.change(), where + " change");
    if (goal.max_reprompts() < 0) error(where, "max_reprompts is negative");
    if (!goal.name().empty()) _compiled->_goalDefinitions[goal.name()] = std::move(running);
    _formGoal = nullptr;
}

void CompiledAgent::Builder::checkSlot(const vasdk::goal::Slot& slot, const std::string& where) {
    const bool isEnum = slot.type() == vasdk::goal::Slot::ENUM;
    if (slot.list() && slot.entity().empty() && !isEnum) error(where, "list needs an entity or ENUM values");
    if (slot.skippable() && slot.optional()) error(where, "is optional, so never asked: skippable has no effect");
    checkExpectation(slot.expect(), where);
    if (!slot.entity().empty()) {
        checkEntity(slot.entity(), where);
        if (!slot.values().empty()) error(where, "has both an entity and values");
    } else if (isEnum && slot.values().empty()) {
        error(where, "is an ENUM with no values (or give it an entity)");
    } else if (!isEnum && !slot.values().empty()) {
        warn(where, "has values, but only ENUM slots use them");
    }
    if (slot.has_min() && slot.has_max() && slot.min() > slot.max()) error(where, "min is above max");
    checkTemplates(slot.prompt(), where + " prompt");
    checkTemplates(slot.reprompt(), where + " reprompt");
}

/** A slot as GoalState runs it; its condition may read only the form's other slots. */
goal::GoalSlot CompiledAgent::Builder::runningSlot(const vasdk::goal::Slot& slot, const std::string& where) {
    goal::GoalSlot running;
    running.name = slot.name();
    running.description = slot.description();
    running.type = slot.entity().empty() ? slotType(slot.type()) : entitySlotType(_compiled->_entities, entityName(slot.entity()));
    running.required = !slot.optional();
    running.constraints.allowedValues.assign(slot.values().begin(), slot.values().end());
    if (slot.has_min()) running.constraints.min = slot.min();
    if (slot.has_max()) running.constraints.max = slot.max();
    running.constraints.mustBeFuture = slot.must_be_future();
    if (slot.condition().empty()) return running;
    const auto condition = compileExpression(slot.condition(), where + " condition");
    if (!condition) return running;
    for (const auto& path : condition->references())
        if (path[0] != "form" || isFormStatus(path.size() > 1 ? path[1] : ""))
            error(where + " condition", pathText(path) + ": a slot condition reads only $form.<slot>");
    running.condition = [condition](const goal::GoalState& state) {
        return isTruthy(condition->evaluate([&state](const Path& path) {
            return path.size() == 2 && path[0] == "form" ? slotValue(state, path[1]) : nullValue();
        }));
    };
    return running;
}

/** Flow and page names, which targets are resolved against, and each flow's start page. */
void CompiledAgent::Builder::declareFlows() {
    _compiled->_pages.resize(_definition.flows_size());
    _leadsTo.resize(_definition.flows_size());
    for (int flowIndex = 0; flowIndex < _definition.flows_size(); ++flowIndex) {
        const auto& flow = _definition.flows(flowIndex);
        auto& pages = _compiled->_pages[flowIndex];
        const std::string where = labelOf("flow", flow.name(), flowIndex);
        checkName(where, flow.name(), [&] { return _compiled->_flows.emplace(flow.name(), flowIndex).second; });
        _leadsTo[flowIndex].resize(flow.pages_size());
        for (int pageIndex = 0; pageIndex < flow.pages_size(); ++pageIndex) {
            const auto& name = flow.pages(pageIndex).name();
            checkName(labelOf(where + " page", name, pageIndex), name, [&] { return pages.emplace(name, pageIndex).second; });
        }
        if (flow.start_page().empty()) error(where, "has no start_page");
        else if (!pages.count(flow.start_page())) error(where, "start_page " + quoted(flow.start_page()) + " is not one of its pages");
    }
}

void CompiledAgent::Builder::findStartPage() {
    const auto& name = _definition.start_flow();
    if (name.empty()) error("agent", "has no start_flow");
    else if (const auto start = _compiled->resolve("flow:" + name, {})) _compiled->_startPage = *start;
    else if (!_compiled->_flows.count(name)) error("agent", "start_flow " + quoted(name) + " is not one of its flows");
}

/** Envelopes by name, and their extends chains. */
void CompiledAgent::Builder::declareEnvelopes() {
    for (int index = 0; index < _definition.envelope_defs_size(); ++index) {
        const auto& name = _definition.envelope_defs(index).name();
        checkName(labelOf("envelope", name, index), name, [&] { return _compiled->_envelopes.emplace(name, index).second; });
    }
    for (const auto& envelope : _definition.envelope_defs()) checkEnvelopeChain(envelope);
}

/** What an envelope extends, up to the last, must exist and not come back to it. */
void CompiledAgent::Builder::checkEnvelopeChain(const vasdk::flow::Envelope& envelope) {
    std::set<std::string> chain{envelope.name()};
    for (const auto* current = &envelope; !current->extends().empty();) {
        const auto& extended = current->extends();
        const auto base = _compiled->_envelopes.find(extended);
        if (base == _compiled->_envelopes.end()) {
            error("envelope " + quoted(current->name()), "extends unknown envelope " + quoted(extended));
            return;
        }
        if (!chain.insert(extended).second) {
            error("envelope " + quoted(envelope.name()), "extends itself through " + quoted(extended));
            return;
        }
        current = &_definition.envelope_defs(base->second);
    }
}

/** Each page's layers and extensions, for an agent without errors. */
void CompiledAgent::Builder::indexPages() {
    _compiled->_layers.resize(_definition.flows_size());
    _compiled->_extensions.resize(_definition.flows_size());
    for (int flowIndex = 0; flowIndex < _definition.flows_size(); ++flowIndex)
        for (const auto& page : _definition.flows(flowIndex).pages()) indexPage(flowIndex, page);
}

/**
 * A page's layers, innermost first: its own, its type's, then its envelopes, its flow's and the
 * agent's, each followed by what it extends. Envelopes written in C++ are kept apart, in the same order.
 */
void CompiledAgent::Builder::indexPage(int flowIndex, const vasdk::flow::Page& page) {
    PageExtensions extensions;
    std::vector<Layer> layers{{&page.routes(), &page.handlers(), nullptr}};
    if (const auto* declared = declaredPageType(page.type())) {
        extensions.declaredType = declared;
        layers.push_back({&declared->routes(), &declared->handlers(), nullptr});
    } else if (!page.type().empty()) {
        extensions.registeredType = _compiled->registry().pageType(page.type());
    }
    if (page.has_params()) readParamsValue(page, extensions);
    std::set<std::string> seen;
    applyEnvelopes(page.envelopes(), seen, layers, extensions);
    applyEnvelopes(_definition.flows(flowIndex).envelopes(), seen, layers, extensions);
    applyEnvelopes(_definition.envelopes(), seen, layers, extensions);
    _compiled->_layers[flowIndex].push_back(std::move(layers));
    _compiled->_extensions[flowIndex].push_back(std::move(extensions));
}

/** The page's params, and the same as $params reads them. */
void CompiledAgent::Builder::readParamsValue(const vasdk::flow::Page& page, PageExtensions& extensions) {
    extensions.params = _compiled->_params.at(&page.params()).get();
    google::protobuf::json::PrintOptions options;
    options.preserve_proto_field_names = true;
    std::string json;
    if (!google::protobuf::util::MessageToJsonString(*extensions.params, &json, options).ok() ||
        !google::protobuf::util::JsonStringToMessage(json, &extensions.paramsValue).ok())
        spdlog::warn("[CompiledAgent] page {}: $params can't be read", page.name());
}

/** Adds the envelopes, each followed by what it extends, but for those `seen` nearer the page. */
void CompiledAgent::Builder::applyEnvelopes(const Names& names, std::set<std::string>& seen, std::vector<Layer>& layers,
                                            PageExtensions& extensions) {
    for (const auto& name : names)
        for (std::string current = name; !current.empty() && seen.insert(current).second;) {
            const auto found = _compiled->_envelopes.find(current);
            if (found == _compiled->_envelopes.end()) {
                extensions.envelopes.push_back(_compiled->registry().envelope(current));
                break;
            }
            const auto& envelope = _definition.envelope_defs(found->second);
            layers.push_back({&envelope.routes(), &envelope.handlers(), &envelope.settings(), &envelope});
            current = envelope.extends();
        }
}

} // namespace flow
} // namespace va
