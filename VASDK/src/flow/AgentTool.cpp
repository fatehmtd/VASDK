#include "flow/AgentTool.h"
#include "flow/ExamplePattern.h"
#include "engine/ProtoFileLoader.h"
#include "llm/Completion.h"
#include "engine/ProviderRegistry.h"
#include "nlu/EmbeddingNluProvider.h"
#include "nlu/LlmEntityExtractor.h"
#include "nlu/LlmNluProvider.h"
#include "nlu/RuleNluProvider.h"
#include "nlu/TaggerEntityExtractor.h"

#include <google/protobuf/util/json_util.h>
#include <algorithm>
#include <map>
#include <optional>
#include <sstream>

#include "flow/CompiledAgent.h"
#include "flow/FlowRuntime.h"
#include "flow/FlowTestRunner.h"

#include <spdlog/spdlog.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#endif

namespace va {
namespace flow {

namespace {

int usage(const std::string& program) {
    const char* name = program.c_str();
    std::fprintf(stderr,
                 "usage: %s lint <agent or phrase set pack>\n"
                 "       %s expand <agent> [intent]...   (the sentences each intent's examples spell)\n"
                 "       %s expand <agent> --collisions  (sentences two intents both have, on one page)\n"
                 "       %s test <agent> <case>...\n"
                 "       %s chat <agent> [--session name=value]...\n"
                 "         (an empty line is silence, #2 taps the second choice, !<trigger> {json} fires a trigger)\n"
                 "       %s try <agent> [--entity @name] <words>\n"
                 "       %s eval <agent> <set.txtpb> [--min-accuracy 0.8]   (intent accuracy, entity F1)\n"
                 "         [--sweep chat_min_share=0.15,0.25,0.5] [--sweep keyword_words=4,6,8] [--sweep min_confidence=...]\n"
                 "         (accuracy at each combination of the engine config's `understanding` values)\n"
                 "  with an LLM after the rules (test, chat, try, eval):\n"
                 "    --llm                   the endpoint, model and key from LLM_ENDPOINT, LLM_MODEL, LLM_API_KEY\n"
                 "                            (or OPENROUTER_API_KEY, OPENAI_API_KEY)\n"
                 "    --llm-endpoint <url>    an OpenAI-compatible chat completions URL; --llm-model, --llm-api-key\n"
                 "  with models (test, chat, try, eval):\n"
                 "    --engine-config <file>  its sentence_encoder, entity_model and understanding settings (minilm and\n"
                 "                            gliner need a tool built with the providers, such as garage_agentc;\n"
                 "                            entity_model llm needs --llm)\n",
                 name, name, name, name, name, name, name);
    return 2;
}

// Whether a file says it's a pack of phrase sets: "# proto-message: vasdk.flow.PhraseSetPack".
bool isPhraseSetPack(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    for (int read = 0; read < 10 && std::getline(in, line); ++read)
        if (line.find("proto-message:") != std::string::npos && line.find("vasdk.flow.PhraseSetPack") != std::string::npos) return true;
    return false;
}

// A pack on its own: its name, its sets' names, and what each spells.
int lintPack(const std::string& path) {
    vasdk::flow::PhraseSetPack pack;
    std::string error;
    if (!engine::loadProtoFile(path, pack, &error)) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), error.c_str());
        return 1;
    }
    if (!isPhraseSetName(pack.name())) {
        std::fprintf(stderr, "%s: the pack needs a name, letters, digits and _\n", path.c_str());
        return 1;
    }
    auto scope = std::make_shared<PhraseScope>();
    scope->kind = PhraseScope::Kind::Pack;
    scope->name = pack.name();
    scope->where = "pack \"" + pack.name() + "\"";
    for (const auto& set : pack.phrase_sets()) {
        if (!isPhraseSetName(set.name()) || set.phrases().empty() ||
            !scope->sets.emplace(set.name(), std::vector<std::string>(set.phrases().begin(), set.phrases().end())).second) {
            std::fprintf(stderr, "%s: phrase set \"%s\": a name is letters, digits and _, given once, with phrases\n", path.c_str(),
                         set.name().c_str());
            return 1;
        }
    }
    ExampleExpander expander({scope});
    size_t sentences = 0;
    for (const auto& [name, phrases] : scope->sets) {
        const auto spelled = expander.expand("${" + pack.name() + "." + name + "}", nullptr, &error);
        if (!spelled) {
            std::fprintf(stderr, "%s: %s\n", path.c_str(), error.c_str());
            return 1;
        }
        sentences += spelled->size();
    }
    std::printf("%s: ok (pack \"%s\", %zu sets, %zu sentences)\n", path.c_str(), pack.name().c_str(), scope->sets.size(), sentences);
    return 0;
}

std::shared_ptr<const va::flow::CompiledAgent> load(const std::string& path, bool showWarnings,
                                                    std::shared_ptr<const FlowRegistry> registry) {
    std::string error;
    std::vector<std::string> warnings;
    auto agent = va::flow::CompiledAgent::load(path, &error, &warnings, std::move(registry));
    if (showWarnings)
        for (const auto& warning : warnings) std::fprintf(stderr, "%s: warning: %s\n", path.c_str(), warning.c_str());
    if (!agent) {
        std::string line;
        for (const char c : error + "\n") {
            if (c != '\n') { line += c; continue; }
            if (!line.empty()) std::fprintf(stderr, "%s: error: %s\n", path.c_str(), line.c_str());
            line.clear();
        }
    }
    return agent;
}

std::string environment(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

// Takes the --llm flags out of the arguments: an LLM to ask when given, else null.
std::shared_ptr<const llm::Completion> takeLlmFlags(std::vector<std::string>& arguments, std::string* error) {
    bool wanted = false;
    llm::LLMConfig config;
    for (size_t i = 0; i < arguments.size();) {
        const auto& flag = arguments[i];
        const bool valued = flag == "--llm-endpoint" || flag == "--llm-model" || flag == "--llm-api-key";
        if (flag != "--llm" && !valued) {
            ++i;
            continue;
        }
        if (valued && i + 1 >= arguments.size()) {
            *error = flag + " needs a value";
            return nullptr;
        }
        wanted = true;
        if (flag == "--llm-endpoint") config.endpoint = arguments[i + 1];
        if (flag == "--llm-model") config.model = arguments[i + 1];
        if (flag == "--llm-api-key") config.apiKey = arguments[i + 1];
        arguments.erase(arguments.begin() + static_cast<long>(i), arguments.begin() + static_cast<long>(i + (valued ? 2 : 1)));
    }
    if (!wanted) return nullptr;
    if (config.endpoint.empty()) config.endpoint = environment("LLM_ENDPOINT");
    if (config.model.empty()) config.model = environment("LLM_MODEL");
    for (const char* key : {"LLM_API_KEY", "OPENROUTER_API_KEY", "OPENAI_API_KEY"})
        if (config.apiKey.empty()) config.apiKey = environment(key);
    if (config.endpoint.empty()) {
        *error = "--llm: no endpoint (set LLM_ENDPOINT or pass --llm-endpoint)";
        return nullptr;
    }
    config.temperature = 0.0f;
    config.maxTokens = 400;
    config.timeoutMs = 20000;
    std::fprintf(stderr, "LLM: %s (%s)\n", config.endpoint.c_str(), config.model.empty() ? "default model" : config.model.c_str());
    return std::make_shared<llm::OpenAICompletion>(config);
}

// Takes --engine-config <file> out of the arguments: the config when given.
std::optional<vasdk::engine::EngineConfig> takeEngineConfig(std::vector<std::string>& arguments, std::string* error) {
    for (size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] != "--engine-config") continue;
        if (i + 1 >= arguments.size()) {
            *error = "--engine-config needs a file";
            return std::nullopt;
        }
        vasdk::engine::EngineConfig config;
        if (!engine::loadEngineConfig(arguments[i + 1], config, error)) return std::nullopt;
        arguments.erase(arguments.begin() + static_cast<long>(i), arguments.begin() + static_cast<long>(i + 2));
        return config;
    }
    return std::nullopt;
}

// The models folder beside the tool, as the apps look for it: VASDK_3P_IMPL/models up to 3 levels up.
std::string modelsNear(const std::string& program) {
    std::error_code error;
    auto directory = std::filesystem::canonical(program, error).parent_path();
    for (int level = 0; !error && level <= 3; ++level) {
        if (std::filesystem::exists(directory / "VASDK_3P_IMPL" / "models")) return (directory / "VASDK_3P_IMPL" / "models").string();
        if (directory == directory.parent_path()) break;
        directory = directory.parent_path();
    }
    return "models";
}

std::string describe(const va::flow::EntityMatch& match) {
    std::string text = "@" + match.entity + " = " + va::flow::toText(match.value);
    if (match.spoken != va::flow::toText(match.value)) text += "  spoken \"" + match.spoken + "\"";
    text += "  heard \"" + match.raw + "\"";
    for (const auto& [name, value] : match.attributes.fields()) text += "  " + name + "=" + va::flow::toText(value);
    return text;
}

void print(const va::flow::Reply& reply, const va::flow::FlowRuntime& conversation) {
    std::printf("bot: %s   [%s/%s]%s%s\n", reply.text.empty() ? "(nothing)" : reply.text.c_str(),
                conversation.flowName().c_str(), conversation.pageName().c_str(),
                reply.event.empty() ? "" : ("  (" + reply.event + ")").c_str(),
                reply.endsSession ? "  (conversation ended)" : "");
    const auto stage = conversation.lookup({"nlu", "stage"});
    if (stage.has_string_value() && stage.string_value() != "rules" && !reply.intent.empty())
        std::printf("     understood by: %s (%s)\n", stage.string_value().c_str(), reply.intent.c_str());
    for (const auto& segment : reply.segments) {
        if (!segment.interruptible) std::printf("     can't be interrupted: \"%s\"\n", segment.text.c_str());
        if (!segment.voice.empty() || segment.speed > 0)
            std::printf("     in voice %s at %.2gx: \"%s\"\n", segment.voice.empty() ? "(its own)" : segment.voice.c_str(),
                        segment.speed > 0 ? static_cast<double>(segment.speed) : 1.0, segment.text.c_str());
    }
    if (!reply.choices.empty()) {
        std::string labels;
        for (const auto& choice : reply.choices) labels += (labels.empty() ? "" : " | ") + choice.label;
        std::printf("     choices: %s   (#1 taps the first)\n", labels.c_str());
    }
    using Expectation = vasdk::flow::Expectation;
    const auto& expect = reply.expectation;
    if (expect.mode() != Expectation::NONE && expect.mode() != Expectation::OPEN) {
        std::string line = Expectation::Mode_Name(expect.mode());
        if (!expect.slot().empty()) line += " " + expect.slot();
        if (expect.keyboard() != Expectation::KEYBOARD_UNSET) line += ", " + Expectation::Keyboard_Name(expect.keyboard()) + " keyboard";
        std::printf("     expects: %s\n", line.c_str());
    }
}

// The models a command was given (--llm, --engine-config), and how an agent understands with them:
// its rules (exact with a sentence encoder), the encoder, then the LLM. Tests and evals wait for
// the LLM's answer (no time limit), so results don't depend on how fast the network is.
class Models {
public:
    using Agent = std::shared_ptr<const CompiledAgent>;
    struct Settings {   // the engine config's `understanding`
        float minConfidence = 0.55f;
        float keywordWords = 6.0f;
        float chatMinShare = 0.25f;
    };

    // Takes the flags out of `arguments`. 0, or the exit code when one is wrong or a model doesn't load.
    int take(std::vector<std::string>& arguments, const engine::ProviderRegistry* providers);

    const std::shared_ptr<const llm::Completion>& completion() const { return _completion; }
    const Settings& settings() const { return _settings; }
    // What understands, for the user: "exact rules, minilm, llm; entities by gliner".
    std::string stagesText() const;

    std::shared_ptr<const nlu::NluProvider> rulesOf(const Agent& agent) const { return _encoder ? agent->exactRules() : agent->rules(); }
    // Null without a sentence encoder.
    std::shared_ptr<const nlu::EmbeddingNluProvider> embeddingsOf(const Agent& agent) const;
    // Null without an entity model.
    std::shared_ptr<const nlu::EntityExtractor> extractorOf(const Agent& agent) const;
    // The stages one after another; `asked` is the LLM, null for none.
    std::shared_ptr<const nlu::NluProvider> understander(const Agent& agent, std::shared_ptr<const nlu::EmbeddingNluProvider> embeddings,
                                                         std::shared_ptr<const llm::Completion> asked, const Settings& settings) const;
    // Gives a conversation these models; null when there are none.
    FlowTestSetup setupFor(const Agent& agent) const;

private:
    int load(const vasdk::engine::EngineConfig& config, const std::string& program, const engine::ProviderRegistry* providers);
    int loadEntityModel(const vasdk::engine::ProviderSpec& spec, const engine::ProviderContext& context,
                        const engine::ProviderRegistry* providers);

    std::shared_ptr<const llm::Completion> _completion;
    std::shared_ptr<const nlu::SentenceEncoder> _encoder;
    std::shared_ptr<const nlu::EntityExtractor> _providedExtractor;   // a provider's (gliner): every agent's
    std::string _entityModel;                                         // its id; "llm" and "tagger" need no provider
    Settings _settings;
};

// A provider the engine config names; null, with the reason on stderr, when there is none.
template <class Interface>
std::shared_ptr<const Interface> provided(const char* what, const vasdk::engine::ProviderSpec& spec, const engine::ProviderContext& context,
                                          const engine::ProviderRegistry* providers) {
    if (!providers) {
        std::fprintf(stderr, "%s %s: this tool has no providers (an app's own tool, such as garage_agentc, has them)\n", what,
                     spec.id().c_str());
        return nullptr;
    }
    std::string reason;
    auto provider = providers->create<Interface>(spec, context, &reason);
    if (!provider) std::fprintf(stderr, "%s %s: %s\n", what, spec.id().c_str(), reason.c_str());
    return provider;
}

int Models::take(std::vector<std::string>& arguments, const engine::ProviderRegistry* providers) {
    std::string error;
    _completion = takeLlmFlags(arguments, &error);
    const auto config = error.empty() ? takeEngineConfig(arguments, &error) : std::nullopt;
    if (!error.empty()) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    return config ? load(*config, arguments[0], providers) : 0;
}

int Models::load(const vasdk::engine::EngineConfig& config, const std::string& program, const engine::ProviderRegistry* providers) {
    const engine::ProviderContext context{config.models_dir().empty() ? modelsNear(program) : config.models_dir(), {}, 0, nullptr};
    if (const auto& spec = config.providers().sentence_encoder(); !spec.id().empty()) {
        _encoder = provided<nlu::SentenceEncoder>("sentence_encoder", spec, context, providers);
        if (!_encoder) return 1;
    }
    if (const int code = loadEntityModel(config.providers().entity_model(), context, providers)) return code;
    const auto& understanding = config.understanding();
    if (understanding.has_min_confidence()) _settings.minConfidence = understanding.min_confidence();
    if (understanding.has_keyword_words()) _settings.keywordWords = understanding.keyword_words();
    if (understanding.has_chat_min_share()) _settings.chatMinShare = understanding.chat_min_share();
    return 0;
}

int Models::loadEntityModel(const vasdk::engine::ProviderSpec& spec, const engine::ProviderContext& context,
                            const engine::ProviderRegistry* providers) {
    _entityModel = spec.id();
    if (_entityModel == "llm" && !_completion) {
        std::fprintf(stderr, "entity_model llm needs --llm\n");
        return 2;
    }
    if (_entityModel == "tagger" && !_encoder) {
        std::fprintf(stderr, "entity_model tagger needs a sentence_encoder\n");
        return 2;
    }
    if (_entityModel.empty() || _entityModel == "llm" || _entityModel == "tagger") return 0;
    _providedExtractor = provided<nlu::EntityExtractor>("entity_model", spec, context, providers);
    return _providedExtractor ? 0 : 1;
}

std::string Models::stagesText() const {
    std::string text = _encoder ? "exact rules, " + _encoder->name() : "rules";
    if (_completion) text += ", llm";
    if (!_entityModel.empty()) text += "; entities by " + _entityModel;
    return text;
}

std::shared_ptr<const nlu::EmbeddingNluProvider> Models::embeddingsOf(const Agent& agent) const {
    return _encoder ? std::make_shared<nlu::EmbeddingNluProvider>(_encoder, agent->definition().intents()) : nullptr;
}

std::shared_ptr<const nlu::EntityExtractor> Models::extractorOf(const Agent& agent) const {
    if (_entityModel == "llm") return std::make_shared<nlu::LlmEntityExtractor>(_completion, 0);
    if (_entityModel != "tagger") return _providedExtractor;
    std::vector<std::string> examples;
    for (const auto& intent : agent->definition().intents()) {   // at most 64 each, as a session trains it
        const auto some = plainExamples({intent.examples().begin(), intent.examples().end()}, mostEncodedExamples);
        examples.insert(examples.end(), some.begin(), some.end());
    }
    auto tagger = std::make_shared<nlu::TaggerEntityExtractor>(_encoder, agent->entities().modelLabels(), examples);
    return tagger->trained() ? tagger : nullptr;
}

std::shared_ptr<const nlu::NluProvider> Models::understander(const Agent& agent, std::shared_ptr<const nlu::EmbeddingNluProvider> embeddings,
                                                             std::shared_ptr<const llm::Completion> asked, const Settings& settings) const {
    std::vector<std::shared_ptr<const nlu::NluProvider>> stages{rulesOf(agent)};
    if (embeddings) stages.push_back(std::move(embeddings));
    if (asked) stages.push_back(std::make_shared<nlu::LlmNluProvider>(std::move(asked), agent->definition().intents(), 0));
    if (stages.size() == 1) return stages.front();
    return std::make_shared<nlu::CascadeNluProvider>(std::move(stages), settings.minConfidence, settings.keywordWords);
}

FlowTestSetup Models::setupFor(const Agent& agent) const {
    if (!_completion && !_encoder && _entityModel.empty()) return nullptr;
    const auto embeddings = embeddingsOf(agent);
    return [nlu = understander(agent, embeddings, _completion, _settings), completion = _completion, embeddings, extractor = extractorOf(agent),
            exact = _encoder != nullptr, chatMinShare = _settings.chatMinShare](FlowRuntime& conversation) {
        conversation.setNlu(nlu);
        if (completion) conversation.setLlm(completion);
        if (embeddings) conversation.setEmbeddings(embeddings);
        if (extractor) conversation.setEntityExtractor(extractor);
        conversation.setExactRules(exact);
        conversation.setChatMinShare(chatMinShare);
    };
}

// A command as it was typed: vasdk_agentc <command> <agent> <operands>.
struct CommandLine {
    std::string program;
    std::string agentPath;
    std::vector<std::string> operands;
    std::shared_ptr<const FlowRegistry> registry;
    Models models;

    std::shared_ptr<const CompiledAgent> load(bool showWarnings = false) const { return flow::load(agentPath, showWarnings, registry); }
    int usage() const { return flow::usage(program); }
};

int lintAgent(const CommandLine& line) {
    if (isPhraseSetPack(line.agentPath)) return lintPack(line.agentPath);
    const auto agent = line.load(true);
    if (!agent) return 1;
    const auto& definition = agent->definition();
    int pages = 0;
    for (const auto& flow : definition.flows()) pages += flow.pages_size();
    std::printf("%s: ok (%d flows, %d pages, %d intents, %d entities)\n", line.agentPath.c_str(), definition.flows_size(), pages,
                definition.intents_size(), definition.entity_types_size());
    return 0;
}

// The collisions among the warnings a compiled agent gave.
void printCollisions(const std::vector<std::string>& warnings) {
    int found = 0;
    for (const auto& warning : warnings) {
        if (warning.rfind("intents ", 0) != 0) continue;
        std::printf("%s\n", warning.c_str());
        ++found;
    }
    std::printf("%d collision(s)\n", found);
}

int expandExamples(const CommandLine& line) {
    std::vector<std::string> wanted;   // intents; empty for all
    bool collisions = false;
    for (const auto& operand : line.operands) {
        if (operand == "--collisions") collisions = true;
        else wanted.push_back(operand);
    }
    std::string error;
    std::vector<std::string> warnings;
    const auto agent = CompiledAgent::load(line.agentPath, &error, &warnings, line.registry);
    if (!agent) {
        std::fprintf(stderr, "%s: %s\n", line.agentPath.c_str(), error.c_str());
        return 1;
    }
    if (collisions) {
        printCollisions(warnings);
        return 0;
    }
    for (const auto& intent : agent->definition().intents()) {
        if (!wanted.empty() && std::find(wanted.begin(), wanted.end(), intent.name()) == wanted.end()) continue;
        std::printf("%s (%d)\n", intent.name().c_str(), intent.examples_size());
        for (const auto& example : intent.examples()) std::printf("  %s\n", example.c_str());
        for (const auto& example : intent.negative_examples()) std::printf("  not: %s\n", example.c_str());
    }
    return 0;
}

int runCases(const CommandLine& line) {
    if (line.operands.empty()) return line.usage();
    const auto agent = line.load();
    if (!agent) return 1;
    const auto setup = line.models.setupFor(agent);
    size_t passed = 0;
    for (const auto& path : line.operands) {
        const auto result = runFlowTestFile(agent, path, setup);
        std::printf("%s %s\n", result.passed() ? "PASS" : "FAIL", result.name.c_str());
        for (const auto& failure : result.failures) std::printf("    %s\n", failure.c_str());
        if (result.passed()) ++passed;
    }
    std::printf("%zu of %zu passed\n", passed, line.operands.size());
    return passed == line.operands.size() ? 0 : 1;
}

// An LLM asked once for each question: an evaluation asks the same ones at every setting.
class RememberedCompletion : public llm::Completion {
public:
    explicit RememberedCompletion(std::shared_ptr<const llm::Completion> asked) : _asked(std::move(asked)) {}
    std::optional<std::string> complete(const std::vector<llm::ConversationMessage>& messages) const override {
        std::string key;
        for (const auto& message : messages) key += message.content + "\n";
        const auto found = _answers.find(key);
        if (found != _answers.end()) return found->second;
        return _answers[key] = _asked->complete(messages);
    }

private:
    std::shared_ptr<const llm::Completion> _asked;
    mutable std::map<std::string, std::optional<std::string>> _answers;
};

// How well an agent understands a set of sentences: its intents at each combination of settings, and its entities.
class Evaluation {
public:
    Evaluation(const CommandLine& line, std::shared_ptr<const CompiledAgent> agent, vasdk::flow::NluEvalSet set);
    // --min-accuracy 0.8, --sweep name=0.1,0.2. 0, or the exit code when one is wrong.
    int readOptions();
    // Prints the results; 0 when the accuracy is high enough.
    int run();

private:
    struct Run {
        Models::Settings settings;
        int right = 0;
        std::vector<std::string> misses;
    };
    struct EntityCount {
        int right = 0, found = 0, expected = 0;
    };

    int readSweep(const std::string& sweep);
    // Where the entity model found entities in a sentence of the set; null without one.
    const std::vector<nlu::EntitySpan>* spansOf(const std::string& text) const;
    Run evaluate(const Models::Settings& settings) const;
    // The intent understood, "" for none.
    std::string intentOf(const vasdk::flow::NluEvalCase& item, const nlu::NluProvider& understander, float chatMinShare) const;
    std::map<std::string, EntityCount> countEntities() const;
    double accuracyOf(const Run& run) const { return _set.cases_size() ? static_cast<double>(run.right) / _set.cases_size() : 1.0; }
    void printRuns(const std::vector<Run>& runs, const Run& best) const;

    const CommandLine& _line;
    std::shared_ptr<const CompiledAgent> _agent;
    vasdk::flow::NluEvalSet _set;
    double _minAccuracy = 0;
    bool _swept = false;
    // The values each setting is tried at.
    std::vector<float> _minConfidences, _keywordWords, _chatMinShares;
    std::map<std::string, std::vector<nlu::EntitySpan>> _spans;              // by sentence, found once
    std::shared_ptr<const nlu::EmbeddingNluProvider> _embeddings;            // its vectors are kept across the settings
    std::shared_ptr<const llm::Completion> _completion;
};

Evaluation::Evaluation(const CommandLine& line, std::shared_ptr<const CompiledAgent> agent, vasdk::flow::NluEvalSet set)
    : _line(line), _agent(std::move(agent)), _set(std::move(set)), _minConfidences{line.models.settings().minConfidence},
      _keywordWords{line.models.settings().keywordWords}, _chatMinShares{line.models.settings().chatMinShare} {}

int Evaluation::readOptions() {
    const auto& options = _line.operands;   // after the set's path
    for (size_t i = 1; i + 1 < options.size(); i += 2) {
        if (options[i] == "--min-accuracy") _minAccuracy = std::atof(options[i + 1].c_str());
        else if (options[i] != "--sweep") return _line.usage();
        else if (const int code = readSweep(options[i + 1])) return code;
    }
    return 0;
}

int Evaluation::readSweep(const std::string& sweep) {
    const auto equals = sweep.find('=');
    const std::string name = sweep.substr(0, equals);
    auto* values = name == "min_confidence" ? &_minConfidences
                 : name == "keyword_words"  ? &_keywordWords
                 : name == "chat_min_share" ? &_chatMinShares
                                            : nullptr;
    if (equals == std::string::npos || equals + 1 == sweep.size() || !values) {
        std::fprintf(stderr, "--sweep %s: min_confidence, keyword_words or chat_min_share=<value>,<value>...\n", sweep.c_str());
        return 2;
    }
    values->clear();
    std::stringstream list(sweep.substr(equals + 1));
    for (std::string value; std::getline(list, value, ',');) values->push_back(static_cast<float>(std::atof(value.c_str())));
    _swept = true;
    return 0;
}

const std::vector<nlu::EntitySpan>* Evaluation::spansOf(const std::string& text) const {
    const auto found = _spans.find(text);
    return found == _spans.end() ? nullptr : &found->second;
}

std::string Evaluation::intentOf(const vasdk::flow::NluEvalCase& item, const nlu::NluProvider& understander, float chatMinShare) const {
    nlu::NluRequest request;
    request.text = item.text();
    request.mentions = [&](const std::string& name) {
        return _agent->entities().find(name, item.text(), {}, std::chrono::system_clock::now(), spansOf(item.text())).has_value();
    };
    if (!item.mid_chat()) {
        const auto understood = understander.understand(request);
        return understood.intents.empty() ? std::string() : understood.intents.front().intent;
    }
    // Mid-chat, as FlowRuntime has it: the rules only, and only intents that explain most of the words.
    for (const auto& match : _line.models.rulesOf(_agent)->understand(request).intents)
        if (!(match.explains < chatMinShare)) return match.intent;
    return {};
}

Evaluation::Run Evaluation::evaluate(const Models::Settings& settings) const {
    Run run{settings, 0, {}};
    const auto understander = _line.models.understander(_agent, _embeddings, _completion, settings);
    auto shown = [](const std::string& intent) { return intent.empty() ? std::string("(none)") : intent; };
    for (const auto& item : _set.cases()) {
        const std::string intent = intentOf(item, *understander, settings.chatMinShare);
        if (intent == item.intent()) ++run.right;
        else run.misses.push_back("\"" + item.text() + "\"" + (item.mid_chat() ? " (mid-chat)" : "") + ": " + shown(intent) + ", expected " +
                                  shown(item.intent()));
    }
    return run;
}

std::map<std::string, Evaluation::EntityCount> Evaluation::countEntities() const {
    std::map<std::string, EntityCount> counts;
    for (const auto& item : _set.cases()) {
        std::map<std::string, std::string> found;
        for (const auto& match : _agent->entities().findAll(item.text(), {}, std::chrono::system_clock::now(), spansOf(item.text())))
            found.emplace(match.entity, toText(match.value));
        for (const auto& [name, value] : found) {
            ++counts[name].found;
            const auto expected = item.entities().find(name);
            if (expected != item.entities().end() && expected->second == value) ++counts[name].right;
        }
        for (const auto& [name, value] : item.entities()) ++counts[name].expected;
    }
    return counts;
}

void Evaluation::printRuns(const std::vector<Run>& runs, const Run& best) const {
    if (!_completion && (_minConfidences.size() > 1 || _keywordWords.size() > 1))
        std::printf("(min_confidence and keyword_words only matter with a stage after the rules: --llm)\n");
    for (const auto& run : runs)
        std::printf("min_confidence %.2f  keyword_words %.1f  chat_min_share %.2f: %.1f%% (%d of %d)%s\n", run.settings.minConfidence,
                    run.settings.keywordWords, run.settings.chatMinShare, accuracyOf(run) * 100, run.right, _set.cases_size(),
                    &run == &best ? "  best" : "");
}

int Evaluation::run() {
    if (const auto extractor = _line.models.extractorOf(_agent))
        for (const auto& item : _set.cases())
            _spans.emplace(item.text(), extractor->extract(entityWords(item.text()), _agent->entities().modelLabels(), false));
    _embeddings = _line.models.embeddingsOf(_agent);
    if (_line.models.completion()) _completion = std::make_shared<RememberedCompletion>(_line.models.completion());

    std::vector<Run> runs;
    for (const float minConfidence : _minConfidences)
        for (const float keywordWords : _keywordWords)
            for (const float chatMinShare : _chatMinShares) runs.push_back(evaluate({minConfidence, keywordWords, chatMinShare}));
    const Run& best = *std::max_element(runs.begin(), runs.end(), [](const Run& a, const Run& b) { return a.right < b.right; });
    const auto counts = countEntities();

    std::printf("%s: %d utterances, stages %s\n", _line.agentPath.c_str(), _set.cases_size(), _line.models.stagesText().c_str());
    if (_swept) printRuns(runs, best);
    std::printf("intent accuracy: %.1f%% (%d of %d)%s\n", accuracyOf(best) * 100, best.right, _set.cases_size(),
                _swept ? " at the best settings" : "");
    for (const auto& [name, count] : counts) {
        const double precision = count.found ? static_cast<double>(count.right) / count.found : 1.0;
        const double recall = count.expected ? static_cast<double>(count.right) / count.expected : 1.0;
        const double f1 = precision + recall > 0 ? 2 * precision * recall / (precision + recall) : 0.0;
        std::printf("@%s  precision %.2f  recall %.2f  F1 %.2f\n", name.c_str(), precision, recall, f1);
    }
    for (const auto& miss : best.misses) std::printf("  miss %s\n", miss.c_str());
    return accuracyOf(best) + 1e-9 >= _minAccuracy ? 0 : 1;
}

int evaluateSet(const CommandLine& line) {
    if (line.operands.empty()) return line.usage();
    const auto agent = line.load();
    if (!agent) return 1;
    vasdk::flow::NluEvalSet set;
    std::string error;
    if (!engine::loadProtoFile(line.operands[0], set, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    Evaluation evaluation(line, agent, std::move(set));
    if (const int code = evaluation.readOptions()) return code;
    return evaluation.run();
}

// Where the entity model finds entities in `words`, printed too; nullopt without one.
std::optional<std::vector<nlu::EntitySpan>> findSpans(const CommandLine& line, const std::shared_ptr<const CompiledAgent>& agent,
                                                      const std::string& words) {
    const auto extractor = line.models.extractorOf(agent);
    if (!extractor) return std::nullopt;
    const auto heard = entityWords(words);
    const auto spans = extractor->extract(heard, agent->entities().modelLabels(), false);
    for (const auto& span : spans) {
        std::string said;
        for (size_t i = span.start; i < span.start + span.length && i < heard.size(); ++i) said += (said.empty() ? "" : " ") + heard[i];
        std::printf("%s: @%s \"%s\" (%.2f)\n", extractor->name().c_str(), span.entity.c_str(), said.c_str(), span.score);
    }
    return spans;
}

void printIntents(const nlu::NluResult& understood) {
    if (understood.intents.empty()) std::printf("intent: (none)\n");
    else std::printf("stage: %s\n", understood.stage.c_str());
    for (size_t i = 0; i < understood.intents.size() && i < 3; ++i) {
        const auto& match = understood.intents[i];
        std::printf("%s %s (score %.2f, confidence %.2f)\n", i == 0 ? "intent:" : "   or:", match.intent.c_str(), match.score,
                    match.confidence);
    }
}

int tryWords(const CommandLine& line) {
    std::string entity, words;
    for (size_t i = 0; i < line.operands.size(); ++i) {
        if (line.operands[i] == "--entity" && i + 1 < line.operands.size()) entity = entityName(line.operands[++i]);
        else words += (words.empty() ? "" : " ") + line.operands[i];
    }
    if (words.empty()) return line.usage();
    const auto agent = line.load();
    if (!agent) return 1;
    if (!entity.empty() && !agent->entities().knows(entity)) {
        std::fprintf(stderr, "unknown entity @%s\n", entity.c_str());
        return 1;
    }
    const auto found = findSpans(line, agent, words);   // with an entity model, misspellings count only there
    const auto* spans = found ? &*found : nullptr;
    const auto now = std::chrono::system_clock::now();
    if (!entity.empty()) {
        const auto match = agent->entities().find(entity, words, {}, now, spans);
        std::printf("%s\n", match ? describe(*match).c_str() : ("@" + entity + ": not found").c_str());
        return match ? 0 : 1;
    }
    // Among every intent: a conversation's page narrows this down.
    nlu::NluRequest request;
    request.text = words;
    request.mentions = [&](const std::string& name) { return agent->entities().find(name, words, {}, now, spans).has_value(); };
    const auto& models = line.models;
    printIntents(models.understander(agent, models.embeddingsOf(agent), models.completion(), models.settings())->understand(request));
    for (const auto& match : agent->entities().findAll(words, {}, now, spans)) std::printf("%s\n", describe(match).c_str());
    return 0;
}

// A session param as typed: true or false, a number, or else a string; the param's type converts it.
Value typedValue(const std::string& text) {
    if (text == "true" || text == "false") return boolValue(text == "true");
    char* end = nullptr;
    const double number = std::strtod(text.c_str(), &end);
    return !text.empty() && *end == '\0' ? numberValue(number) : stringValue(text);
}

// --session name=value, any number of times. 0, or the exit code when one is wrong.
int setSessionParams(FlowRuntime& conversation, const CommandLine& line) {
    for (size_t i = 0; i < line.operands.size(); i += 2) {
        if (line.operands[i] != "--session" || i + 1 >= line.operands.size()) return line.usage();
        const std::string& assignment = line.operands[i + 1];
        const auto split = assignment.find('=');
        if (split == std::string::npos) return line.usage();
        std::string error;
        if (!conversation.setSessionParam(assignment.substr(0, split), typedValue(assignment.substr(split + 1)), &error)) {
            std::fprintf(stderr, "--session %s: %s\n", assignment.c_str(), error.c_str());
            return 1;
        }
    }
    return 0;
}

// !car-ready {"car": "Golf"}: the app fires a trigger.
void fireTrigger(FlowRuntime& conversation, const std::string& typed) {
    const auto space = typed.find(' ');
    google::protobuf::Struct payload;
    if (space != std::string::npos && !google::protobuf::util::JsonStringToMessage(typed.substr(space + 1), &payload).ok()) {
        std::printf("(the payload must be a JSON object)\n");
        return;
    }
    const auto reply = conversation.fireTrigger(typed.substr(1, space == std::string::npos ? std::string::npos : space - 1), payload);
    for (const auto& trigger : reply.triggers)
        std::printf("(trigger %s: %s%s%s)\n", trigger.name.c_str(), vasdk::flow::TriggerDecision_Name(trigger.decision).c_str(),
                    trigger.reason.empty() ? "" : ", ", trigger.reason.c_str());
    if (!reply.text.empty()) print(reply, conversation);
}

int chat(const CommandLine& line) {
    const auto agent = line.load();
    if (!agent) return 1;
    FlowRuntime conversation(agent);
    if (const auto setup = line.models.setupFor(agent)) setup(conversation);
    if (const int code = setSessionParams(conversation, line)) return code;
    print(conversation.start(), conversation);
    std::string typed;
    while (std::printf("you: "), std::fflush(stdout), std::getline(std::cin, typed)) {
        if (typed.size() > 1 && typed[0] == '!') {
            fireTrigger(conversation, typed);
            continue;
        }
        const bool tap = typed.size() > 1 && typed[0] == '#' && std::isdigit(static_cast<unsigned char>(typed[1]));
        print(typed.empty() ? conversation.handleNoInput()
              : tap         ? conversation.selectChoice(std::atoi(typed.c_str() + 1) - 1)
                            : conversation.handleText(typed),
              conversation);
    }
    std::printf("\n");
    return 0;
}

// The arguments in UTF-8. On Windows, words with accents ("le 2 août") as typed, and the console in
// UTF-8 too: not the ANSI code page argv and std::cin get by default.
std::vector<std::string> utf8Arguments(int argc, char** argv) {
    std::vector<std::string> arguments(argv, argv + argc);
#ifdef _WIN32
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
    int count = 0;
    if (wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &count)) {
        if (count == argc) {
            for (int i = 0; i < count; ++i) {
                const int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
                std::string utf8(size > 0 ? static_cast<size_t>(size - 1) : 0, '\0');
                if (size > 1) WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, utf8.data(), size, nullptr, nullptr);
                arguments[static_cast<size_t>(i)] = std::move(utf8);
            }
        }
        LocalFree(wide);
    }
#endif
    return arguments;
}

} // namespace

int runAgentTool(int argc, char** argv, std::shared_ptr<const FlowRegistry> registry, const engine::ProviderRegistry* providers) {
    spdlog::set_level(spdlog::level::warn);
    CommandLine line;
    line.program = argc > 0 ? std::filesystem::path(argv[0]).filename().string() : "vasdk_agentc";
    line.registry = std::move(registry);
    auto arguments = utf8Arguments(argc, argv);
    if (const int code = line.models.take(arguments, providers)) return code;
    if (arguments.size() < 3) return line.usage();
    const std::string command = arguments[1];
    line.agentPath = arguments[2];
    line.operands.assign(arguments.begin() + 3, arguments.end());
    if (command == "lint") return lintAgent(line);
    if (command == "expand") return expandExamples(line);
    if (command == "test") return runCases(line);
    if (command == "eval") return evaluateSet(line);
    if (command == "try") return tryWords(line);
    if (command == "chat") return chat(line);
    return line.usage();
}

} // namespace flow
} // namespace va
