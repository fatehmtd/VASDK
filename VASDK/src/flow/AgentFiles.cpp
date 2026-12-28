#include "AgentDefinition.h"
#include "AgentFiles.h"

#include "engine/ProtoFileLoader.h"

#include <google/protobuf/io/tokenizer.h>
#include <google/protobuf/text_format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>

namespace va {
namespace flow {

namespace {

using Patterns = google::protobuf::RepeatedPtrField<std::string>;

// A scope's phrase sets, their names checked: letters, digits and _, each once. nullptr, with
// `error` set, for a mistake.
std::shared_ptr<PhraseScope> phraseScope(PhraseScope::Kind kind, const std::string& name, const std::string& where,
                                         const google::protobuf::RepeatedPtrField<vasdk::flow::PhraseSet>& sets,
                                         std::string& error) {
    auto scope = std::make_shared<PhraseScope>();
    scope->kind = kind;
    scope->name = name;
    scope->where = where;
    for (const auto& set : sets) {
        const std::string label = where + ": phrase set " + quoted(set.name());
        if (!isPhraseSetName(set.name())) error = label + ": a name is letters, digits and _";
        else if (set.phrases().empty()) error = label + " has no phrases";
        else if (!scope->sets.emplace(set.name(), std::vector<std::string>(set.phrases().begin(), set.phrases().end())).second)
            error = label + " is declared twice";
        else continue;
        return nullptr;
    }
    return scope;
}

/** One file's examples being expanded: expandFilePatterns, a step a method. */
class FilePatterns {
public:
    FilePatterns(vasdk::flow::Agent& part, const std::filesystem::path* directory, const std::string& file,
                 PatternExpansion& expansion)
        : _part(part), _directory(directory), _where(file.empty() ? "the agent" : file), _expansion(expansion) {}

    bool expand() {
        if (!openScopes()) return false;
        _expander.emplace(_scopes);
        for (auto& intent : *_part.mutable_intents())
            if (!expandIntent(intent)) return false;
        for (auto& knowledge : *_part.mutable_knowledge())
            if (!expandAll(*knowledge.mutable_questions(), nullptr, "knowledge question")) return false;
        warnUnused();
        _part.clear_phrase_sets();
        _part.clear_phrase_set_files();
        return true;
    }

private:
    // The file's own phrase sets, then the packs it uses, each name once.
    bool openScopes() {
        const auto own = phraseScope(PhraseScope::Kind::File, "", _where, _part.phrase_sets(), _expansion.error);
        if (!own) return false;
        _scopes.push_back(own);
        std::set<std::string> packNames;
        for (const auto& name : _part.phrase_set_files()) {
            const auto pack = openPack(name);
            if (!pack) return false;
            if (!packNames.insert(pack->name).second) return fail(": phrase_set_files: two packs named " + quoted(pack->name));
            _scopes.push_back(pack);
        }
        return true;
    }

    // A pack of phrase sets, read the first time a file uses it.
    std::shared_ptr<const PhraseScope> openPack(const std::string& name) {
        const std::string label = ": phrase_set_files " + quoted(name) + ": ";
        if (!_directory) {
            fail(label + "load the agent from its file to use packs");
            return nullptr;
        }
        const auto path = std::filesystem::absolute(*_directory / name).lexically_normal().string();
        if (const auto found = _expansion.packs.find(path); found != _expansion.packs.end()) return found->second;
        vasdk::flow::PhraseSetPack pack;
        std::string packError;
        if (!engine::loadProtoFile(path, pack, &packError)) {
            fail(label + packError);
            return nullptr;
        }
        if (!isPhraseSetName(pack.name())) {
            fail(label + "the pack needs a name, letters, digits and _ (${" +
                 (pack.name().empty() ? std::string("name") : pack.name()) + ".set})");
            return nullptr;
        }
        const auto scope = phraseScope(PhraseScope::Kind::Pack, pack.name(), "pack " + quoted(pack.name()) + " (" + name + ")",
                                       pack.phrase_sets(), _expansion.error);
        if (scope) _expansion.packs.emplace(path, scope);
        return scope;
    }

    // An intent's examples, its own phrase sets nearest.
    bool expandIntent(vasdk::flow::Intent& intent) {
        const std::string label = "intent " + quoted(intent.name());
        const auto intentSets = phraseScope(PhraseScope::Kind::Intent, "", label, intent.phrase_sets(), _expansion.error);
        if (!intentSets) return false;
        const PhraseScope* nearest = intentSets->sets.empty() ? nullptr : intentSets.get();
        if (!expandAll(*intent.mutable_examples(), nearest, label + " example") ||
            !expandAll(*intent.mutable_negative_examples(), nearest, label + " negative example"))
            return false;
        for (const auto& note : _expander->hidingNotes(nearest)) _notes.insert(note);
        warnUnusedSets(*intentSets, _where + ": " + label);
        intent.clear_phrase_sets();
        if (!intent.name().empty()) _expansion.intentFiles.emplace(intent.name(), _where);
        return true;
    }

    // Replaces patterns by the sentences they spell, each once.
    bool expandAll(Patterns& patterns, const PhraseScope* intentSets, const std::string& label) {
        std::vector<std::string> sentences;
        for (const auto& pattern : patterns) {
            std::string patternError;
            const auto spelled = _expander->expand(pattern, intentSets, &patternError);
            if (!spelled) return fail(": " + label + " " + quoted(pattern) + ": " + patternError);
            for (const auto& sentence : *spelled)
                if (std::find(sentences.begin(), sentences.end(), sentence) == sentences.end()) sentences.push_back(sentence);
        }
        patterns.Clear();
        for (auto& sentence : sentences) patterns.Add(std::move(sentence));
        return true;
    }

    void warnUnusedSets(const PhraseScope& scope, const std::string& where) {
        for (const auto& [name, phrases] : scope.sets)
            if (!_expander->used(scope, name)) _expansion.warnings.push_back(where + ": phrase set " + quoted(name) + " is never used");
    }

    // The file's sets and packs that no example used, and its sets that hide others.
    void warnUnused() {
        warnUnusedSets(*_scopes.front(), _where);
        for (size_t index = 1; index < _scopes.size(); ++index)
            if (!_expander->usedAny(*_scopes[index]))
                _expansion.warnings.push_back(_where + ": uses " + _scopes[index]->where + ", but none of its sets");
        for (const auto& note : _notes) _expansion.warnings.push_back("note: " + note);
    }

    bool fail(const std::string& message) {
        _expansion.error = _where + message;
        return false;
    }

    vasdk::flow::Agent& _part;
    const std::filesystem::path* _directory;
    std::string _where;
    PatternExpansion& _expansion;
    std::vector<std::shared_ptr<const PhraseScope>> _scopes;   // the file's own, then its packs
    std::optional<ExampleExpander> _expander;
    std::set<std::string> _notes;
};

// proto_imports of a .json agent, under either spelling.
std::vector<std::string> protoImportsInJson(const std::string& content) {
    std::vector<std::string> imports;
    const auto json = nlohmann::json::parse(content, nullptr, false);
    for (const char* key : {"protoImports", "proto_imports"})
        if (json.is_object() && json.contains(key) && json[key].is_array())
            for (const auto& name : json[key])
                if (name.is_string()) imports.push_back(name.get<std::string>());
    return imports;
}

// Reads what it can of a text agent whose params may be of types not known yet: those are read as
// empty messages, their fields skipped. Errors are left to the real parse.
void parseLeniently(const std::string& content, vasdk::flow::Agent& agent) {
    class AnyAsEmpty : public google::protobuf::TextFormat::Finder {
        const google::protobuf::Descriptor* FindAnyType(const google::protobuf::Message& message, const std::string& prefix,
                                                        const std::string& name) const override {
            const auto* type = Finder::FindAnyType(message, prefix, name);
            return type ? type : vasdk::flow::End::descriptor();
        }
    } finder;
    class Quiet : public google::protobuf::io::ErrorCollector {
        void RecordError(int, google::protobuf::io::ColumnNumber, absl::string_view) override {}
    } quiet;
    google::protobuf::TextFormat::Parser parser;
    parser.SetFinder(&finder);
    parser.AllowUnknownField(true);
    parser.RecordErrorsTo(&quiet);
    (void)parser.ParseFromString(content, &agent);
}

// The fields an included file sets that only the main one may.
std::vector<std::string> mainFileFields(const vasdk::flow::Agent& included) {
    std::vector<std::string> fields;
    if (included.schema_version() != 0) fields.push_back("schema_version");
    if (!included.name().empty()) fields.push_back("name");
    if (!included.locale().empty()) fields.push_back("locale");
    if (included.languages_size() > 0) fields.push_back("languages");
    if (!included.start_flow().empty()) fields.push_back("start_flow");
    if (included.has_proactive_policy()) fields.push_back("proactive_policy");
    if (included.has_barge_in_decision()) fields.push_back("barge_in_decision");
    if (included.proto_imports_size() > 0) fields.push_back("proto_imports");
    return fields;
}

} // namespace

bool expandFilePatterns(vasdk::flow::Agent& part, const std::filesystem::path* directory, const std::string& file,
                        PatternExpansion& expansion) {
    return FilePatterns(part, directory, file, expansion).expand();
}

std::vector<std::string> readProtoImports(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::stringstream buffer;
    buffer << file.rdbuf();
    const std::string content = buffer.str();
    const auto extension = std::filesystem::path(path).extension().string();
    if (extension == ".json") return protoImportsInJson(content);
    vasdk::flow::Agent agent;
    if (extension == ".pb" || extension == ".binpb") (void)agent.ParseFromString(content);
    else if (content.find("proto_imports") != std::string::npos) parseLeniently(content, agent);
    return {agent.proto_imports().begin(), agent.proto_imports().end()};
}

AgentFileReader::AgentFileReader(const std::string& path, const google::protobuf::DescriptorPool* types)
    : _directory(std::filesystem::path(path).parent_path()),
      _types(types),
      _including{std::filesystem::absolute(path).lexically_normal()} {}

bool AgentFileReader::complete(vasdk::flow::Agent& agent) {
    return complete(agent, {_directory, "", labelOf(_including.front())});
}

bool AgentFileReader::complete(vasdk::flow::Agent& part, const Source& source) {
    if (!expandFilePatterns(part, &source.directory, source.label, _expansion)) return fail(source.where + _expansion.error);
    if (!addGoals(part, source) || !addEntities(part, source) || !addLanguages(part, source)) return false;
    const auto files = part.include_files();
    part.clear_include_files();
    for (const auto& file : files)
        if (!addIncluded(part, source, file)) return false;
    return true;
}

bool AgentFileReader::addGoals(vasdk::flow::Agent& part, const Source& source) {
    for (const auto& file : part.goal_files()) {
        vasdk::goal::GoalDefinition goal;
        std::string goalError;
        if (!engine::loadProtoFile((source.directory / file).string(), goal, &goalError))
            return fail(source.where + "goal_files " + quoted(file) + ": " + goalError);
        *part.add_goals() = std::move(goal);
    }
    part.clear_goal_files();
    return true;
}

/** An entity the file declares itself wins over a pack's of the same name. */
bool AgentFileReader::addEntities(vasdk::flow::Agent& part, const Source& source) {
    for (const auto& file : part.entity_files()) {
        vasdk::nlu::EntityPack pack;
        std::string packError;
        if (!engine::loadProtoFile((source.directory / file).string(), pack, &packError))
            return fail(source.where + "entity_files " + quoted(file) + ": " + packError);
        for (auto& type : *pack.mutable_entity_types()) {
            const bool own = std::any_of(part.entity_types().begin(), part.entity_types().end(),
                                         [&type](const vasdk::nlu::EntityType& declared) { return declared.name() == type.name(); });
            if (!own) *part.add_entity_types() = std::move(type);
        }
    }
    part.clear_entity_files();
    return true;
}

bool AgentFileReader::addLanguages(vasdk::flow::Agent& part, const Source& source) {
    for (const auto& file : part.language_files()) {
        vasdk::nlu::Language pack;
        std::string packError;
        if (!engine::loadProtoFile((source.directory / file).string(), pack, &packError))
            return fail(source.where + "language_files " + quoted(file) + ": " + packError);
        *part.add_language_defs() = std::move(pack);
    }
    part.clear_language_files();
    return true;
}

/** Merges an included file into `part`: its intents, flows, envelopes... are appended. */
bool AgentFileReader::addIncluded(vasdk::flow::Agent& part, const Source& source, const std::string& file) {
    const auto path = std::filesystem::absolute(source.directory / file).lexically_normal();
    const std::string where = source.where + "include_files " + quoted(file) + ": ";
    if (std::find(_including.begin(), _including.end(), path) != _including.end()) return fail(where + "includes itself");
    vasdk::flow::Agent included;
    std::string includeError;
    if (!engine::loadProtoFile(path.string(), included, &includeError, false, _types)) return fail(where + includeError);
    std::string notItsOwn;
    for (const auto& field : mainFileFields(included)) notItsOwn += (notItsOwn.empty() ? "" : ", ") + field;
    if (!notItsOwn.empty()) return fail(where + notItsOwn + ": only the main agent file sets these");
    _including.push_back(path);
    if (!complete(included, {path.parent_path(), where, labelOf(path)})) return false;
    _including.pop_back();
    part.MergeFrom(included);
    return true;
}

/** A file as messages name it: relative to the main agent's folder. */
std::string AgentFileReader::labelOf(const std::filesystem::path& file) const {
    std::error_code ignored;
    const auto relative = std::filesystem::relative(file, std::filesystem::absolute(_directory), ignored);
    return (relative.empty() ? file : relative).generic_string();
}

bool AgentFileReader::fail(const std::string& message) {
    _expansion.error = message;
    return false;
}

} // namespace flow
} // namespace va
