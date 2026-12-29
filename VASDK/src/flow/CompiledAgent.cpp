#include "AgentFiles.h"
#include "CompiledAgentBuilder.h"

#include "engine/ProtoFileLoader.h"
#include "goal/GoalState.h"

#include <cctype>
#include <filesystem>
#include <functional>
#include <set>

namespace va {
namespace flow {

std::vector<std::string> splitWords(const std::string& said) {
    const std::string text = nlu::foldedText(said);
    std::vector<std::string> words;
    std::string word;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        // Letters, digits, apostrophes ("don't") and any non-ASCII byte (accented letters) make words.
        if (std::isalnum(byte) || c == '\'' || byte >= 0x80) {
            word += static_cast<char>(std::tolower(byte));
        } else if (!word.empty()) {
            words.push_back(std::move(word));
            word.clear();
        }
    }
    if (!word.empty()) words.push_back(std::move(word));
    return words;
}

google::protobuf::FileDescriptorSet CompiledAgent::protoFiles() const {
    google::protobuf::FileDescriptorSet files;
    if (!_imports) return files;
    std::set<std::string> added;
    std::function<void(const google::protobuf::FileDescriptor*)> add = [&](const google::protobuf::FileDescriptor* file) {
        if (!file || !added.insert(std::string(file->name())).second) return;
        for (int index = 0; index < file->dependency_count(); ++index) add(file->dependency(index));
        file->CopyTo(files.add_file());
    };
    for (const auto& name : _agent.proto_imports()) add(_imports->pool.FindFileByName(name));
    return files;
}

std::shared_ptr<const CompiledAgent> CompiledAgent::load(const std::string& path, std::string* error,
                                                         std::vector<std::string>* warnings,
                                                         std::shared_ptr<const FlowRegistry> registry) {
    const auto fail = [error](const std::string& message) {
        if (error) *error = message;
        return nullptr;
    };
    std::shared_ptr<ImportedTypes> imports;
    for (const auto& file : readProtoImports(path)) {
        if (!imports) imports = std::make_shared<ImportedTypes>(std::filesystem::path(path).parent_path().string());
        if (!imports->pool.FindFileByName(file))
            return fail(path + ": proto_imports " + quoted(file) + ": " +
                        (imports->errors.text.empty() ? "not found next to the agent" : imports->errors.text));
    }
    const auto* types = imports ? &imports->pool : nullptr;
    vasdk::flow::Agent agent;
    // No ${ENV} expansion: secrets belong in the engine config, never in an agent.
    if (!engine::loadProtoFile(path, agent, error, false, types)) return nullptr;
    AgentFileReader files(path, types);
    if (!files.complete(agent)) return fail(files.error());
    auto& expansion = files.expansion();
    if (warnings) warnings->insert(warnings->end(), expansion.warnings.begin(), expansion.warnings.end());
    return Builder(std::move(agent), std::move(imports), std::move(registry), std::move(expansion.intentFiles)).build(error, warnings);
}

/** An agent built in code is one file: its examples are expanded in one scope. */
std::shared_ptr<const CompiledAgent> CompiledAgent::compile(vasdk::flow::Agent agent, std::string* error,
                                                            std::vector<std::string>* warnings,
                                                            std::shared_ptr<const FlowRegistry> registry) {
    PatternExpansion expansion;
    if (!expandFilePatterns(agent, nullptr, "", expansion)) {
        if (error) *error = expansion.error;
        return nullptr;
    }
    if (warnings) warnings->insert(warnings->end(), expansion.warnings.begin(), expansion.warnings.end());
    return Builder(std::move(agent), nullptr, std::move(registry), std::move(expansion.intentFiles)).build(error, warnings);
}

std::optional<CompiledAgent::PageRef> CompiledAgent::resolve(const std::string& target, PageRef from) const {
    if (target == targetCurrentPage) return from.valid() ? std::optional<PageRef>(from) : std::nullopt;
    static const std::string flowPrefix = "flow:";
    if (target.compare(0, flowPrefix.size(), flowPrefix) == 0) {
        const auto flow = _flows.find(target.substr(flowPrefix.size()));
        if (flow == _flows.end()) return std::nullopt;
        const auto page = _pages[flow->second].find(_agent.flows(flow->second).start_page());
        if (page == _pages[flow->second].end()) return std::nullopt;
        return PageRef{flow->second, page->second};
    }
    if (from.flow < 0) return std::nullopt;
    const auto page = _pages[from.flow].find(target);
    if (page == _pages[from.flow].end()) return std::nullopt;
    return PageRef{from.flow, page->second};
}

const google::protobuf::Message* CompiledAgent::params(const google::protobuf::Any& params) const {
    const auto found = _params.find(&params);
    return found == _params.end() ? nullptr : found->second.get();
}

const vasdk::flow::SessionParam* CompiledAgent::sessionParam(const std::string& name) const {
    const auto found = _sessionParams.find(name);
    return found == _sessionParams.end() ? nullptr : &_agent.session_params(found->second);
}

std::shared_ptr<const Expression> CompiledAgent::expression(const std::string& text) const {
    const auto found = _expressions.find(text);
    return found == _expressions.end() ? nullptr : found->second;
}

std::string entityName(const std::string& reference) {
    return !reference.empty() && reference[0] == '@' ? reference.substr(1) : std::string();
}

const vasdk::goal::GoalDefinition* CompiledAgent::goal(const std::string& name) const {
    const auto found = _goals.find(name);
    return found == _goals.end() ? nullptr : &_agent.goals(found->second);
}

std::unique_ptr<goal::GoalState> CompiledAgent::newGoalState(const std::string& name) const {
    const auto found = _goalDefinitions.find(name);
    return found == _goalDefinitions.end() ? nullptr : std::make_unique<goal::GoalState>(*found->second);
}

bool fitsType(vasdk::flow::SessionParam::Type type, const Value& value) {
    switch (value.kind_case()) {
    case Value::KIND_NOT_SET:
    case Value::kNullValue: return true;
    case Value::kStringValue: return type == vasdk::flow::SessionParam::STRING || type == vasdk::flow::SessionParam::ENUM;
    case Value::kNumberValue: return type == vasdk::flow::SessionParam::NUMBER;
    case Value::kBoolValue: return type == vasdk::flow::SessionParam::BOOL;
    case Value::kListValue: return type == vasdk::flow::SessionParam::LIST;
    case Value::kStructValue: return type == vasdk::flow::SessionParam::STRUCT;
    default: return false;
    }
}

bool CompiledAgent::knowsIntent(const std::string& name) const { return _rules && _rules->knows(name); }

} // namespace flow
} // namespace va
