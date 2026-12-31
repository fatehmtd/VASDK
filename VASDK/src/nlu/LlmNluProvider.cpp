#include "nlu/LlmNluProvider.h"

#include "flow/ExamplePattern.h"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>

namespace va {
namespace nlu {
namespace {

/** The reply's confidence, 0 to 1: small models quote the number now and then ("0.95"). 0 without one. */
float confidenceIn(const nlohmann::json& answer) {
    auto confidence = answer.value("confidence", nlohmann::json());
    if (confidence.is_string()) confidence = nlohmann::json::parse(confidence.get<std::string>(), nullptr, false);
    return confidence.is_number() ? std::clamp(confidence.get<float>(), 0.0f, 1.0f) : 0.0f;
}

} // namespace

LlmNluProvider::LlmNluProvider(std::shared_ptr<const llm::Completion> completion,
                               const google::protobuf::RepeatedPtrField<vasdk::flow::Intent>& intents, int timeLimitMs)
    : _completion(std::move(completion)), _timeLimitMs(timeLimitMs) {
    for (const auto& intent : intents)   // a few of each: patterns may spell hundreds
        _intents.emplace_back(intent.name(), flow::plainExamples({intent.examples().begin(), intent.examples().end()},
                                                                  flow::mostPromptedExamples));
}

NluResult LlmNluProvider::understand(const NluRequest& request) const {
    NluResult result;
    result.stage = name();
    if (!_completion || request.sensitive || request.text.find_first_not_of(" \t\n") == std::string::npos) return result;

    std::vector<std::string> names;
    std::string listing;
    for (const auto& [intent, examples] : _intents) {
        if (!request.candidates.empty() &&
            std::find(request.candidates.begin(), request.candidates.end(), intent) == request.candidates.end())
            continue;
        names.push_back(intent);
        listing += "- " + intent;
        for (size_t i = 0; i < examples.size() && i < 6; ++i) listing += (i ? "; " : ": ") + examples[i];
        listing += "\n";
    }
    if (names.empty()) return result;

    // Not "<0 to 1>": a small model copies the 0, and its right answer is dropped.
    const std::string instructions =
        "You find what a user of a voice assistant means. The intents, with example phrasings "
        "(@name stands for a value of that kind):\n" + listing +
        "Reply with only a JSON object: {\"intent\": \"<one of the intent names, or none>\", "
        "\"confidence\": <how sure you are, from 0.0 to 1.0>}. Say none when the words mean none of them.";
    const auto reply = _completion->completeWithin({{llm::MessageRole::SYSTEM, instructions, 0},
                                                    {llm::MessageRole::USER, request.text, 0}}, _timeLimitMs);
    if (!reply) {
        spdlog::info("[LlmNlu] no answer (failed, or not within {} ms): the earlier stages' guess stands", _timeLimitMs);
        return result;
    }
    try {
        const auto answer = nlohmann::json::parse(llm::jsonObjectIn(*reply));
        const auto intent = answer.value("intent", std::string());
        const float confidence = confidenceIn(answer);
        if (std::find(names.begin(), names.end(), intent) != names.end()) {
            if (confidence > 0) result.intents.push_back({intent, confidence, confidence});
            else spdlog::info("[LlmNlu] ignored \"{}\": no confidence in it", intent);
        } else if (intent == "none")
            result.noneMeant = true;
        else if (!intent.empty())
            spdlog::info("[LlmNlu] ignored \"{}\": not an intent of the agent", intent);
    } catch (const std::exception&) {
        spdlog::warn("[LlmNlu] unreadable reply: {}", reply->substr(0, 200));
    }
    return result;
}

} // namespace nlu
} // namespace va
