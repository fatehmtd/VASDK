#include "CompiledAgentBuilder.h"

#include "flow/ExamplePattern.h"

#include <algorithm>
#include <cctype>
#include <deque>
#include <iterator>
#include <sstream>

// What refers to the names an agent declares: references, steps, routes, pages and triggers; then
// what nothing refers to.
namespace va {
namespace flow {

namespace {

// More example sentences than this slow every turn.
constexpr size_t manySentences = 5000;

// "08:00": HH:MM, 00:00 to 23:59.
bool isTimeOfDay(const std::string& text) {
    if (text.size() != 5 || text[2] != ':') return false;
    for (const size_t index : {0, 1, 3, 4})
        if (!std::isdigit(static_cast<unsigned char>(text[index]))) return false;
    return std::stoi(text.substr(0, 2)) < 24 && std::stoi(text.substr(3)) < 60;
}

bool isHandlerEvent(const std::string& event) {
    for (const char* known : {eventNoMatch, eventNoInput, eventMaxReprompts, eventToolError, eventClarify, "resumed", eventAtLimit,
                              eventOutOfRange})
        if (event == known) return true;
    return false;
}

// An example as its words and its wildcards: "turn _ light on" isn't "turn light on".
std::string sentenceKey(const std::string& example) {
    std::string key;
    const auto add = [&key](const std::string& word) { key += (key.empty() ? "" : " ") + word; };
    std::istringstream read(example);
    for (std::string token; read >> token;) {
        if (isWildcard(token)) add(token);
        else for (const auto& word : splitWords(token)) add(word);
    }
    return key;
}

// Every two of the names, in order.
std::set<std::pair<std::string, std::string>> pairsOf(const std::set<std::string>& names) {
    std::set<std::pair<std::string, std::string>> pairs;
    for (auto first = names.begin(); first != names.end(); ++first)
        for (auto second = std::next(first); second != names.end(); ++second) pairs.insert({*first, *second});
    return pairs;
}

void addRoutedIntents(const google::protobuf::RepeatedPtrField<vasdk::flow::Route>& routes, std::set<std::string>& intents) {
    for (const auto& route : routes)
        if (!route.intent().empty()) intents.insert(route.intent());
}

} // namespace

// ---- References, expressions and texts

/** A params message's type: linked into the binary, else from proto_imports. */
const google::protobuf::Descriptor* CompiledAgent::Builder::findType(const std::string& name) const {
    if (const auto* type = google::protobuf::DescriptorPool::generated_pool()->FindMessageTypeByName(name)) return type;
    return _compiled->_imports ? _compiled->_imports->pool.FindMessageTypeByName(name) : nullptr;
}

/** Reads an Any's params once, for every conversation to use. */
const google::protobuf::Message* CompiledAgent::Builder::readParams(const google::protobuf::Any& any, const std::string& where) {
    if (const auto found = _compiled->_params.find(&any); found != _compiled->_params.end()) return found->second.get();
    const std::string name = typeName(any);
    const auto* type = findType(name);
    if (!type) {
        error(where, "params type " + quoted(name) + " is unknown: list its .proto in proto_imports, or link it into the app");
        return nullptr;
    }
    const auto* prototype = type->file()->pool() == google::protobuf::DescriptorPool::generated_pool()
                                ? google::protobuf::MessageFactory::generated_factory()->GetPrototype(type)
                                : _compiled->_imports->factory.GetPrototype(type);
    std::shared_ptr<google::protobuf::Message> params(prototype->New());
    if (!params->ParseFromString(any.value())) {
        error(where, "params aren't a valid " + quoted(name));
        return nullptr;
    }
    _compiled->_params[&any] = params;
    return params.get();
}

void CompiledAgent::Builder::checkEntity(const std::string& reference, const std::string& where) {
    if (!_compiled->_entities.knows(entityName(reference)))
        error(where, "unknown entity " + quoted(reference) + " (declare it in entity_types, or use @sys.integer, "
                                                             "@sys.number, @sys.phone, @sys.digits or @sys.yes_no)");
}

/** References must name something that exists: a declared session param, a page field, ... */
void CompiledAgent::Builder::checkReferences(const std::vector<Path>& references, const std::string& where) {
    for (const auto& path : references) {
        const std::string problem = referenceProblem(path);
        if (!problem.empty())
            error(where, pathText(path) + ": " + problem);
        else if (!referenceExists(path))
            error(where, "unknown reference " + pathText(path) +
                             " (use $session.<name>, $page.name, $page.locals.<name>, $input.text, "
                             "$nlu.intent, $nlu.entities.<entity>, $entities.<list entity>, $context.<name>, "
                             "$params.<field>, $bounds.<param>.<min|max|step|at_min|at_max|values|index|attributes> "
                             "or, on a form page, $form.<slot>)");
    }
}

/** Why a reference can't be read where the check is; empty when it can. */
std::string CompiledAgent::Builder::referenceProblem(const Path& path) const {
    const std::string& root = path[0];
    const std::string field = path.size() > 1 ? path[1] : "";
    if (root == "entity" && _routeEntity.empty()) return "$entity is read only in a route with an entity";
    if (root == "params" && !_paramsType) return "the page has no params";
    if (root == "form" && !_formGoal) return "the page has no form";
    if (root != "session" && root != "bounds") return {};
    const auto* param = _compiled->sessionParam(field);
    if (!param) return "no session param " + quoted(field) + " is declared";
    const bool hasBounds = param->type() == vasdk::flow::SessionParam::NUMBER || param->type() == vasdk::flow::SessionParam::ENUM;
    return root == "bounds" && !hasBounds ? "$bounds reads a NUMBER or ENUM param" : "";
}

/** Whether a reference that can be read here (referenceProblem) names something. */
bool CompiledAgent::Builder::referenceExists(const Path& path) const {
    const std::string& root = path[0];
    const std::string field = path.size() > 1 ? path[1] : "";
    if (root == "session" || root == "entity") return true;
    if (root == "page") return (field == "name" && path.size() == 2) || (field == "locals" && path.size() >= 3);
    if (root == "input") return (field == "text" || field == "digit_count") && path.size() == 2;
    if (root == "nlu") {
        if (field == "entities") return path.size() >= 3 && _compiled->_entities.knows(path[2]);
        return (field == "intent" || field == "confidence" || field == "stage" || field == "alternatives") && path.size() == 2;
    }
    if (root == "entities") {
        const auto* type = _compiled->_entities.type(field);
        return path.size() == 2 && type && type->has_list();
    }
    if (root == "trigger") return (field == "name" && path.size() == 2) || (field == "payload" && path.size() >= 2);
    if (root == "context") return path.size() >= 2;
    if (root == "bounds") return boundExists(*_compiled->sessionParam(field), path);
    if (root == "params") return _paramsType->FindFieldByName(field) != nullptr;
    if (root == "form") {
        const auto* slot = findSlot(*_formGoal, field);
        return path.size() > 2 ? slot && !slot->entity().empty() : path.size() == 2 && (slot || isFormStatus(field));
    }
    return false;
}

/** $bounds.<param>.<field>: a NUMBER's bounds, an ENUM's values. */
bool CompiledAgent::Builder::boundExists(const vasdk::flow::SessionParam& param, const Path& path) const {
    const bool isEnum = param.type() == vasdk::flow::SessionParam::ENUM;
    const std::string field = path.size() > 2 ? path[2] : "";
    if (field == "attributes") return isEnum && path.size() >= 4;
    if (path.size() != 3) return false;
    if (field == "min" || field == "max" || field == "at_min" || field == "at_max") return true;
    return isEnum ? field == "values" || field == "index" : field == "step";
}

/** Parses an expression and keeps it for the conversations; nullptr when it has a mistake. */
std::shared_ptr<const Expression> CompiledAgent::Builder::compileExpression(const std::string& text, const std::string& where) {
    if (text.empty()) {
        error(where, "is empty");
        return nullptr;
    }
    std::string parseError;
    auto expression = Expression::parse(text, &parseError);
    if (!expression) {
        error(where, quoted(text) + ": " + parseError);
        return nullptr;
    }
    checkReferences(expression->references(), where);
    _compiled->_expressions.emplace(text, expression);
    return expression;
}

void CompiledAgent::Builder::checkTemplate(const std::string& text, const std::string& where) {
    std::vector<Path> references;
    std::string templateError;
    if (!templateReferences(text, references, &templateError)) error(where, templateError);
    checkReferences(references, where);
}

void CompiledAgent::Builder::checkTemplates(const Names& texts, const std::string& where) {
    for (const auto& text : texts) checkTemplate(text, where);
}

void CompiledAgent::Builder::checkFollowUpListen(int milliseconds, const std::string& where) {
    if (milliseconds < -1) error(where, "follow_up_listen_ms must be -1 (never close), 0 or more");
}

void CompiledAgent::Builder::checkExpectation(const vasdk::flow::Expectation& expect, const std::string& where) {
    const std::string expectWhere = where + " expect";
    for (const auto& intent : expect.intents())
        if (!_compiled->knowsIntent(intent)) error(expectWhere, "unknown intent " + quoted(intent));
    if (expect.has_min_digits() && expect.has_max_digits() && expect.min_digits() > expect.max_digits())
        error(expectWhere, "min_digits is more than max_digits");
    if (expect.has_no_input_ms() && expect.no_input_ms() < 0) error(expectWhere, "no_input_ms is negative");
    if (expect.has_max_reprompts() && expect.max_reprompts() < 0) error(expectWhere, "max_reprompts is negative");
    if (expect.has_follow_up_listen_ms()) checkFollowUpListen(expect.follow_up_listen_ms(), expectWhere);
    checkTemplates(expect.partial_reprompt(), expectWhere + " partial_reprompt");
}

/** A target must exist; where it leads is kept for warnUnreachedPages. */
void CompiledAgent::Builder::checkTarget(const std::string& target, const std::string& where) {
    if (target.empty() || target == targetEndSession || target == targetEndFlow) return;
    if (!_inEnvelope) {
        if (const auto next = _compiled->resolve(target, _here)) _leadsTo[_here.flow][_here.page].push_back(*next);
        else error(where, "unknown target " + quoted(target));
        return;
    }
    if (target == targetCurrentPage) return;
    const auto next = target.rfind("flow:", 0) == 0 ? _compiled->resolve(target, {}) : std::nullopt;
    if (next) _reachedFromAnywhere.push_back(*next);
    else error(where, "unknown target " + quoted(target) + " (an envelope's targets are flow:<name>, END_FLOW, END_SESSION or CURRENT_PAGE)");
}

/** `key` must be a value a step can write; `label`: which field of the step it is. */
void CompiledAgent::Builder::checkWritable(const std::string& key, const std::string& where, const std::string& label) {
    const auto expression = Expression::parse(key);
    const Path* path = expression ? expression->reference() : nullptr;
    const bool writable = path && ((path->size() == 2 && (*path)[0] == "session") ||
                                   (path->size() == 3 && (*path)[0] == "page" && (*path)[1] == "locals") ||
                                   (path->size() == 2 && (*path)[0] == "form" && !isFormStatus((*path)[1])));
    if (writable) checkReferences({*path}, where + " " + label);
    else error(where, label + " " + quoted(key) + " must be $session.<name>, $page.locals.<name> or $form.<slot>");
}

// ---- Steps, routes and handlers

void CompiledAgent::Builder::checkSteps(const Steps& steps, const std::string& where) {
    for (int index = 0; index < steps.size(); ++index) checkStep(steps.Get(index), where + " step " + std::to_string(index + 1));
}

void CompiledAgent::Builder::checkStep(const vasdk::flow::Step& step, const std::string& where) {
    switch (step.kind_case()) {
    case vasdk::flow::Step::kSay: return checkSay(step.say(), where, "say");
    case vasdk::flow::Step::kAsk: return checkAsk(step.ask(), where);
    case vasdk::flow::Step::kSet:
        compileExpression(step.set().value(), where + " set value");
        return checkWritable(step.set().key(), where, "set key");
    case vasdk::flow::Step::kIncrease: return checkAdjust(step.increase(), where + " increase");
    case vasdk::flow::Step::kDecrease: return checkAdjust(step.decrease(), where + " decrease");
    case vasdk::flow::Step::kExtract:
        checkEntity(step.extract().entity(), where + " extract");
        return checkWritable(step.extract().into(), where, "extract into");
    case vasdk::flow::Step::kBranch:
        compileExpression(step.branch().if_(), where + " branch if");
        checkSteps(step.branch().then(), where + " then");
        return checkSteps(step.branch().else_(), where + " else");
    case vasdk::flow::Step::kSwitch: return checkSwitch(step.switch_(), where);
    case vasdk::flow::Step::kClearSlot: return checkClearSlot(step.clear_slot().slot(), where);
    case vasdk::flow::Step::kGoto:
        if (step.goto_().target().empty()) error(where, "goto has no target");
        return checkTarget(step.goto_().target(), where);
    case vasdk::flow::Step::kEnd: return;
    case vasdk::flow::Step::kCallTool: return checkCallTool(step.call_tool(), where);
    case vasdk::flow::Step::kLlm: return checkLlm(step.llm(), where);
    case vasdk::flow::Step::kCustom:
        if (readParams(step.custom(), where) && !_compiled->registry().step(typeName(step.custom())))
            error(where, "no step is registered for " + quoted(typeName(step.custom())) + " (FlowRegistry::addStep)");
        return;
    case vasdk::flow::Step::KIND_NOT_SET: return error(where, "is empty");
    }
}

void CompiledAgent::Builder::checkSay(const vasdk::flow::Say& say, const std::string& where, const std::string& kind) {
    if (say.text().empty() && say.ssml().empty()) error(where, kind + " has no text");
    checkTemplates(say.text(), where);
    if (!say.ssml().empty()) checkTemplate(say.ssml(), where + " ssml");
    if (say.has_follow_up_listen_ms()) checkFollowUpListen(say.follow_up_listen_ms(), where);
    if (say.has_speed() && (say.speed() < 0.5f || say.speed() > 2.0f)) error(where, kind + " speed must be 0.5 to 2");
}

void CompiledAgent::Builder::checkAsk(const vasdk::flow::Ask& ask, const std::string& where) {
    checkSay(ask.say(), where, "ask");
    for (int index = 0; index < ask.choices_size(); ++index)
        if (ask.choices(index).label().empty()) error(where, "choice " + std::to_string(index + 1) + " has no label");
    checkExpectation(ask.expect(), where);
}

/** increase and decrease: a session param that goes up and down. */
void CompiledAgent::Builder::checkAdjust(const vasdk::flow::Adjust& adjust, const std::string& where) {
    const auto parsed = Expression::parse(adjust.key());
    const Path* key = parsed ? parsed->reference() : nullptr;
    const auto* param = key && key->size() == 2 && (*key)[0] == "session" ? _compiled->sessionParam((*key)[1]) : nullptr;
    if (!param) error(where, quoted(adjust.key()) + ": a declared $session.<param>, a NUMBER or an ENUM");
    else if (param->type() != vasdk::flow::SessionParam::NUMBER && param->type() != vasdk::flow::SessionParam::ENUM)
        error(where, quoted(adjust.key()) + ": only a NUMBER or an ENUM goes up and down");
    if (!adjust.by().empty()) compileExpression(adjust.by(), where + " by");
}

void CompiledAgent::Builder::checkSwitch(const vasdk::flow::Switch& choice, const std::string& where) {
    compileExpression(choice.on(), where + " switch on");
    for (int index = 0; index < choice.cases_size(); ++index)
        checkSteps(choice.cases(index).steps(), where + " case " + std::to_string(index + 1));
    checkSteps(choice.default_(), where + " default");
}

void CompiledAgent::Builder::checkClearSlot(const std::string& slot, const std::string& where) {
    if (!_formGoal) error(where, "clear_slot needs a form on the page");
    else if (!findSlot(*_formGoal, slot))
        error(where, "clear_slot: goal " + quoted(_formGoal->name()) + " has no slot " + quoted(slot));
}

void CompiledAgent::Builder::checkCallTool(const vasdk::flow::CallTool& call, const std::string& where) {
    if (call.name().empty()) error(where, "call_tool has no name");
    else if (!_compiled->registry().tool(call.name()) && !_tools.count(call.name()))
        error(where, "unknown tool " + quoted(call.name()) + " (declare it in tools, or FlowRegistry::addTool)");
    for (const auto& [argument, expression] : call.args()) compileExpression(expression, where + " call_tool arg " + quoted(argument));
    if (!call.into().empty()) checkWritable(call.into(), where, "call_tool into");
    checkTemplates(call.filler(), where + " filler");
    if (call.has_filler_after_ms() && call.filler_after_ms() < 0) error(where, "filler_after_ms is negative");
}

void CompiledAgent::Builder::checkLlm(const vasdk::flow::Llm& step, const std::string& where) {
    if (step.instructions().empty()) error(where, "llm has no instructions");
    for (const auto& target : step.allowed_targets()) checkTarget(target, where + " llm allowed_targets");
    checkSteps(step.offline(), where + " offline");
}

void CompiledAgent::Builder::checkRoutes(const Routes& routes, const std::string& where) {
    for (int index = 0; index < routes.size(); ++index) {
        const auto& route = routes.Get(index);
        const std::string routeWhere = where + " route " + std::to_string(index + 1);
        if (route.intent().empty() && route.entity().empty() && route.condition().empty())
            error(routeWhere, "has no intent, entity or condition");
        else if (!route.intent().empty() && !_compiled->knowsIntent(route.intent()))
            error(routeWhere, "unknown intent " + quoted(route.intent()));
        if (!route.entity().empty()) checkEntity(route.entity(), routeWhere);
        _routeEntity = route.entity();   // $entity, in its condition and steps
        if (!route.condition().empty()) compileExpression(route.condition(), routeWhere + " condition");
        _usedIntents.insert(route.intent());
        checkSteps(route.steps(), routeWhere);
        _routeEntity.clear();
        if (route.target() != targetLlm) checkTarget(route.target(), routeWhere);
        if (!route.llm_profile().empty() && route.target() != targetLlm)
            error(routeWhere, "llm_profile " + quoted(route.llm_profile()) + " without target LLM: no LLM answers this route");
    }
}

void CompiledAgent::Builder::checkHandlers(const Handlers& handlers, const std::string& where) {
    for (int index = 0; index < handlers.size(); ++index) {
        const auto& handler = handlers.Get(index);
        const std::string handlerWhere = where + " handler " + std::to_string(index + 1);
        if (!isHandlerEvent(handler.event()))
            error(handlerWhere, "unknown event " + quoted(handler.event()) +
                                    " (no-match, no-input, max-reprompts, tool-error, clarify, resumed, at-limit or out-of-range)");
        checkSteps(handler.steps(), handlerWhere);
        checkTarget(handler.target(), handlerWhere);
    }
}

// ---- Envelopes and pages

void CompiledAgent::Builder::checkEnvelopeNames(const Names& names, const std::string& where) {
    for (const auto& name : names) {
        _usedEnvelopes.insert(name);
        if (!_compiled->_envelopes.count(name) && !_compiled->registry().envelope(name))
            error(where, "unknown envelope " + quoted(name) + " (declare it in envelope_defs, or register it with FlowRegistry::addEnvelope)");
    }
}

/** Envelopes are checked once, for no page in particular. */
void CompiledAgent::Builder::checkEnvelopes() {
    _inEnvelope = true;
    for (const auto& envelope : _definition.envelope_defs()) checkEnvelope(envelope);
    _inEnvelope = false;
}

void CompiledAgent::Builder::checkEnvelope(const vasdk::flow::Envelope& envelope) {
    const std::string where = "envelope " + quoted(envelope.name());
    checkRoutes(envelope.routes(), where);
    checkHandlers(envelope.handlers(), where);
    checkSettings(envelope.settings(), where);
    for (int index = 0; index < envelope.guards_size(); ++index) {
        const auto& guard = envelope.guards(index);
        const std::string guardWhere = where + " guard " + std::to_string(index + 1);
        compileExpression(guard.condition(), guardWhere + " condition");
        checkSteps(guard.steps(), guardWhere);
        checkTarget(guard.target(), guardWhere);
    }
    checkSteps(envelope.before(), where + " before");
    checkSteps(envelope.after(), where + " after");
    checkStaysPut(envelope.after(), where + " after");
}

void CompiledAgent::Builder::checkSettings(const vasdk::flow::Settings& settings, const std::string& where) {
    if (settings.has_no_input_ms() && settings.no_input_ms() < 0) error(where, "no_input_ms is negative");
    if (settings.has_max_reprompts() && settings.max_reprompts() < 0) error(where, "max_reprompts is negative");
    if (settings.has_follow_up_listen_ms()) checkFollowUpListen(settings.follow_up_listen_ms(), where);
}

/** After the reply is ready, nothing moves: a step that would is in a route or before. */
void CompiledAgent::Builder::checkStaysPut(const Steps& steps, const std::string& where) {
    for (int index = 0; index < steps.size(); ++index) {
        const auto& step = steps.Get(index);
        const std::string stepWhere = where + " step " + std::to_string(index + 1);
        if (step.has_goto_() || step.has_end() || step.has_ask() || step.has_llm())
            error(stepWhere, "an after step can't move or ask (goto, end, ask, llm): put it in before or a route");
        if (step.has_branch()) {
            checkStaysPut(step.branch().then(), stepWhere + " then");
            checkStaysPut(step.branch().else_(), stepWhere + " else");
        }
        if (!step.has_switch_()) continue;
        const auto& choice = step.switch_();
        for (int option = 0; option < choice.cases_size(); ++option)
            checkStaysPut(choice.cases(option).steps(), stepWhere + " case " + std::to_string(option + 1));
        checkStaysPut(choice.default_(), stepWhere + " default");
    }
}

void CompiledAgent::Builder::checkPages() {
    checkEnvelopeNames(_definition.envelopes(), "agent envelopes");
    for (int flowIndex = 0; flowIndex < _definition.flows_size(); ++flowIndex) {
        const auto& flow = _definition.flows(flowIndex);
        checkEnvelopeNames(flow.envelopes(), "flow " + quoted(flow.name()) + " envelopes");
        for (int pageIndex = 0; pageIndex < flow.pages_size(); ++pageIndex) checkPage({flowIndex, pageIndex});
    }
    _formGoal = nullptr;
    _paramsType = nullptr;
}

void CompiledAgent::Builder::checkPage(PageRef at) {
    const auto& flow = _compiled->flow(at);
    const auto& page = _compiled->page(at);
    const std::string where = "flow " + quoted(flow.name()) + " page " + quoted(page.name());
    _here = at;
    checkForm(page, where);
    checkEnvelopeNames(page.envelopes(), where + " envelopes");
    checkPageType(page, where);
    if (const auto* type = declaredPageType(page.type())) {   // its steps are checked on each page that uses it
        const std::string typeWhere = where + " (page type " + quoted(page.type()) + ")";
        checkSteps(type->on_enter(), typeWhere + " on_enter");
        checkRoutes(type->routes(), typeWhere);
        checkHandlers(type->handlers(), typeWhere);
    }
    checkSteps(page.on_enter(), where + " on_enter");
    checkRoutes(page.routes(), where);
    checkHandlers(page.handlers(), where);
    warnDeadEnds(flow, page, where);
}

/** The page's form, whose slots $form reads on it. */
void CompiledAgent::Builder::checkForm(const vasdk::flow::Page& page, const std::string& where) {
    _formGoal = nullptr;
    if (!page.has_form()) return;
    const auto& name = page.form().goal();
    _formGoal = _compiled->goal(name);
    _usedGoals.insert(name);
    if (name.empty()) error(where, "form has no goal");
    else if (!_formGoal) error(where, "form: unknown goal " + quoted(name));
}

/** The page's type and its params, which $params reads on it. */
void CompiledAgent::Builder::checkPageType(const vasdk::flow::Page& page, const std::string& where) {
    _paramsType = nullptr;
    const auto* declared = declaredPageType(page.type());
    const auto* registered = declared || page.type().empty() ? nullptr : _compiled->registry().pageType(page.type());
    const std::string paramsType = declared ? declared->params_type() : registered ? registered->paramsType : "";
    if (const auto problem = pageTypeProblem(page, declared || registered, paramsType); !problem.empty()) {
        error(where, problem);
        return;
    }
    const auto* params = page.has_params() ? readParams(page.params(), where + " params") : nullptr;
    if (!params) return;
    _paramsType = params->GetDescriptor();
    if (registered && registered->targets)
        for (const auto& target : registered->targets(*params)) checkTarget(target, where + " params");
}

/** What doesn't fit between a page, its type (`known`: it exists) and the params it takes; empty when all does. */
std::string CompiledAgent::Builder::pageTypeProblem(const vasdk::flow::Page& page, bool known, const std::string& paramsType) const {
    const auto& type = page.type();
    if (!type.empty() && !known)
        return "unknown page type " + quoted(type) +
               " (declare it in page_types, register it with FlowRegistry::addPageType, or use menu, yes_no or end)";
    if (page.has_params() && type.empty()) return "has params but no type";
    if (page.has_params() && paramsType.empty()) return "page type " + quoted(type) + " takes no params";
    if (paramsType.empty()) return {};
    if (!page.has_params()) return "page type " + quoted(type) + " needs params of type " + quoted(paramsType);
    const auto given = typeName(page.params());
    if (given != paramsType) return "params are " + quoted(given) + ", but page type " + quoted(type) + " takes " + quoted(paramsType);
    return {};
}

/** A page nothing leaves: no routes of any kind, or a form with nothing to do once it's complete. */
void CompiledAgent::Builder::warnDeadEnds(const vasdk::flow::Flow& flow, const vasdk::flow::Page& page, const std::string& where) {
    const bool leavesOnEntry = std::any_of(page.on_enter().begin(), page.on_enter().end(),
                                           [](const auto& step) { return step.has_goto_() || step.has_end(); });
    const bool sharesRoutes = !page.envelopes().empty() || !flow.envelopes().empty() || !_definition.envelopes().empty();
    if (page.routes().empty() && !leavesOnEntry && !page.has_form() && !sharesRoutes && page.type().empty())
        warn(where, "has no routes: every answer on it is not understood");
    const bool hasConditionRoute = std::any_of(page.routes().begin(), page.routes().end(),
                                               [](const auto& route) { return route.intent().empty() && route.entity().empty(); });
    if (page.has_form() && !hasConditionRoute)
        warn(where, "has a form but no condition route: nothing happens once it is complete");
}

const vasdk::flow::PageType* CompiledAgent::Builder::declaredPageType(const std::string& name) const {
    const auto found = _pageTypes.find(name);
    return found == _pageTypes.end() ? nullptr : found->second;
}

// ---- Triggers

void CompiledAgent::Builder::checkProactivePolicy() {
    const auto& policy = _definition.proactive_policy();
    if (policy.quiet_from().empty() != policy.quiet_until().empty())
        error("proactive_policy", "quiet_from and quiet_until go together");
    for (const auto* time : {&policy.quiet_from(), &policy.quiet_until()})
        if (!time->empty() && !isTimeOfDay(*time)) error("proactive_policy", quoted(*time) + " must be HH:MM, 00:00 to 23:59");
    if (policy.max_per_hour() < 0) error("proactive_policy", "max_per_hour is negative");
}

void CompiledAgent::Builder::checkTriggers() {
    std::set<std::string> names;
    for (int index = 0; index < _definition.triggers_size(); ++index) {
        const auto& trigger = _definition.triggers(index);
        const std::string where = "trigger " + (trigger.name().empty() ? std::to_string(index + 1) : quoted(trigger.name()));
        checkName(where, trigger.name(), [&] { return names.insert(trigger.name()).second; });
        checkTriggerSource(trigger.source(), where);
        if (!trigger.condition().empty()) compileExpression(trigger.condition(), where + " condition");
        checkDelivery(trigger.delivery(), where);
        checkTriggerAction(trigger.action(), where);
    }
}

void CompiledAgent::Builder::checkTriggerSource(const vasdk::flow::TriggerSource& source, const std::string& where) {
    if (source.kind_case() == vasdk::flow::TriggerSource::KIND_NOT_SET) error(where, "has no source");
    if (source.has_inactivity() && source.inactivity().after_ms() <= 0) error(where, "inactivity after_ms must be more than 0");
    if (source.has_schedule()) {
        const auto& schedule = source.schedule();
        if (schedule.at().empty() == (schedule.every_minutes() <= 0))
            error(where, "schedule needs either at (\"08:00\", \"2026-11-09T08:00\") or every_minutes");
        else if (!schedule.at().empty()) checkTemplate(schedule.at(), where + " schedule at");
    }
    if (source.has_context_change()) compileExpression(source.context_change().condition(), where + " context_change condition");
}

void CompiledAgent::Builder::checkDelivery(const vasdk::flow::Delivery& delivery, const std::string& where) {
    if (!delivery.dedupe_key().empty()) compileExpression(delivery.dedupe_key(), where + " dedupe_key");
    if (delivery.expires_after_ms() < 0 || delivery.cooldown_ms() < 0)
        error(where, "expires_after_ms and cooldown_ms can't be negative");
    checkTemplates(delivery.ask_first().text(), where + " ask_first");
    if (delivery.has_follow_up_listen_ms()) checkFollowUpListen(delivery.follow_up_listen_ms(), where);
}

/** A trigger's targets are resolved from the start page: it can fire on any. */
void CompiledAgent::Builder::checkTriggerAction(const vasdk::flow::TriggerAction& action, const std::string& where) {
    switch (action.kind_case()) {
    case vasdk::flow::TriggerAction::kStartFlow:
        if (const auto entered = _compiled->resolve("flow:" + action.start_flow(), _compiled->_startPage))
            _reachedFromAnywhere.push_back(*entered);
        else error(where, "unknown flow " + quoted(action.start_flow()));
        return;
    case vasdk::flow::TriggerAction::kGoto: {
        const auto& target = action.goto_();
        if (target == targetEndSession || target == targetEndFlow || target == targetCurrentPage) return;
        if (const auto next = _compiled->resolve(target, _compiled->_startPage)) _reachedFromAnywhere.push_back(*next);
        else error(where, "unknown target " + quoted(target));
        return;
    }
    case vasdk::flow::TriggerAction::kSay:
        if (action.say().text().empty()) error(where, "say has no text");
        checkTemplates(action.say().text(), where + " say");
        return;
    case vasdk::flow::TriggerAction::KIND_NOT_SET: error(where, "has no action");
    }
}

// ---- What is declared but never used, or can be mistaken

/** An envelope another extends is used through it. */
void CompiledAgent::Builder::warnUnusedEnvelopes() {
    const auto& envelopes = _definition.envelope_defs();
    for (const auto& envelope : envelopes) {
        if (envelope.name().empty() || _usedEnvelopes.count(envelope.name())) continue;
        const bool extended = std::any_of(envelopes.begin(), envelopes.end(),
                                          [&](const auto& other) { return other.extends() == envelope.name(); });
        if (!extended) warn("envelope " + quoted(envelope.name()), "is not applied anywhere");
    }
}

/** Follows every target from the start page, and from what envelopes and triggers enter. */
void CompiledAgent::Builder::warnUnreachedPages() {
    if (!_compiled->_startPage.valid()) return;
    std::set<std::pair<int, int>> reached;
    std::deque<PageRef> pending;
    const auto reach = [&](PageRef page) {
        if (reached.insert({page.flow, page.page}).second) pending.push_back(page);
    };
    reach(_compiled->_startPage);
    for (const auto& entered : _reachedFromAnywhere) reach(entered);
    while (!pending.empty()) {
        const PageRef current = pending.front();
        pending.pop_front();
        for (const auto& next : _leadsTo[current.flow][current.page]) reach(next);
    }
    for (int flowIndex = 0; flowIndex < _definition.flows_size(); ++flowIndex) {
        const auto& flow = _definition.flows(flowIndex);
        for (int pageIndex = 0; pageIndex < flow.pages_size(); ++pageIndex)
            if (!reached.count({flowIndex, pageIndex}))
                warn("flow " + quoted(flow.name()) + " page " + quoted(flow.pages(pageIndex).name()),
                     "is never reached from the start page");
    }
}

void CompiledAgent::Builder::warnUnusedIntents() {
    for (const auto& intent : _definition.intents())
        if (!intent.name().empty() && !_usedIntents.count(intent.name()))
            warn("intent " + quoted(intent.name()), "is not used by any route");
}

void CompiledAgent::Builder::warnUnusedGoals() {
    for (const auto& goal : _definition.goals())
        if (!goal.name().empty() && !_usedGoals.count(goal.name())) warn("goal " + quoted(goal.name()), "is not used by any form");
}

/**
 * The same sentence in two intents that can be matched on one page: the longest example wins,
 * then the first route, which is rarely what was meant. Patterns make it easy to do by accident.
 */
void CompiledAgent::Builder::warnSharedExamples() {
    size_t sentences = 0;
    for (const auto& intent : _definition.intents()) sentences += static_cast<size_t>(intent.examples_size());
    if (sentences > manySentences)
        warn("the agent", "its examples spell " + std::to_string(sentences) +
                              " sentences: understanding them all slows every turn; use fewer alternatives");
    const auto competing = competingIntents();
    std::map<IntentPair, std::vector<std::string>> shared;
    for (const auto& [sentence, intents] : intentsBySentence())
        for (const auto& pair : pairsOf(intents))
            if (competing.count(pair)) shared[pair].push_back(sentence);
    for (const auto& [pair, said] : shared)
        warn("intents " + intentWithFile(pair.first) + " and " + intentWithFile(pair.second),
             "both have " + quoted(said.front()) + (said.size() > 1 ? " and " + std::to_string(said.size() - 1) + " more" : std::string()) +
                 ", and compete on the same page: the better match wins, then the first route");
}

/** Each example sentence (sentenceKey), and the intents that have it. */
std::map<std::string, std::set<std::string>> CompiledAgent::Builder::intentsBySentence() const {
    std::map<std::string, std::set<std::string>> intents;
    for (const auto& intent : _definition.intents())
        for (const auto& example : intent.examples())
            if (const auto key = sentenceKey(example); !key.empty()) intents[key].insert(intent.name());
    return intents;
}

/**
 * The intents routed at the same level of a page. A page's own routes (and its type's) win over
 * its envelopes' whatever they match, those over its flow's, those over the agent's; within a
 * level, the best match wins and then the first.
 */
std::set<CompiledAgent::Builder::IntentPair> CompiledAgent::Builder::competingIntents() const {
    std::set<IntentPair> competing = pairsOf(intentsOfEnvelopes(_definition.envelopes()));
    for (const auto& flow : _definition.flows()) {
        competing.merge(pairsOf(intentsOfEnvelopes(flow.envelopes())));
        for (const auto& page : flow.pages()) {
            std::set<std::string> own;
            addRoutedIntents(page.routes(), own);
            if (const auto* type = declaredPageType(page.type())) addRoutedIntents(type->routes(), own);
            competing.merge(pairsOf(own));
            competing.merge(pairsOf(intentsOfEnvelopes(page.envelopes())));
        }
    }
    return competing;
}

/** The intents that envelopes applied together route, those they extend included. */
std::set<std::string> CompiledAgent::Builder::intentsOfEnvelopes(const Names& applied) const {
    std::set<std::string> intents;
    std::set<std::string> seen;
    for (const auto& name : applied)
        for (std::string current = name; !current.empty() && seen.insert(current).second;) {
            const auto found = _compiled->_envelopes.find(current);
            if (found == _compiled->_envelopes.end()) break;
            const auto& envelope = _definition.envelope_defs(found->second);
            addRoutedIntents(envelope.routes(), intents);
            current = envelope.extends();
        }
    return intents;
}

std::string CompiledAgent::Builder::intentWithFile(const std::string& intent) const {
    const auto file = _intentFiles.find(intent);
    return quoted(intent) + (file == _intentFiles.end() ? "" : " (" + file->second + ")");
}

} // namespace flow
} // namespace va
