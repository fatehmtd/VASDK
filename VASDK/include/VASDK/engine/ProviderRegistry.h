#pragma once

#include <VASDK/AudioRingBuffer.h>
#include <VASDK/CommonAudioUtils.h>
#include <vasdk/engine/engine_config.pb.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <any>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <typeindex>
#include <vector>

namespace va {
namespace engine {

/** What every provider factory receives besides its own options. */
struct ProviderContext {
    std::string modelsDir;
    audio::AudioConfig audio{};
    int frameSize = 0;   // samples per pipeline frame
    std::shared_ptr<AudioRingBuffer> ringBuffer;   // mic audio, for providers that read it directly
    int ttsPrebufferMs = -1;   // audio.tts_prebuffer_ms, for a TTS; -1: unset, the voice's own default
};

/**
 * Maps provider ids ("parakeet", "soniox", ...) to factories, per provider interface
 * (GenericTranscriptionProvider, GenericVoiceSynthesisProvider, VADProvider, ...).
 * Fill it once at startup, then create providers from a vasdk.engine.ProviderSpec.
 * Not thread-safe while providers are being added.
 */
class ProviderRegistry {
public:
    /** Factory with a typed options message; the spec's `options` must hold an `Options`. */
    template <class Interface, class Options>
    void add(const std::string& id,
             std::function<std::shared_ptr<Interface>(const Options&, const ProviderContext&)> factory) {
        entries<Interface>().push_back({id,
            [id, factory](const google::protobuf::Any& any, const ProviderContext& context,
                          std::string& error) -> std::shared_ptr<Interface> {
                Options options;
                if (!any.type_url().empty() && (!any.template Is<Options>() || !any.UnpackTo(&options))) {
                    error = id + ": options must be " + std::string(Options::descriptor()->full_name())
                            + ", got " + any.type_url();
                    return nullptr;
                }
                return factory(options, context);
            }});
    }

    /**
     * Factory with its own options message that also takes an older, shared one (a config written
     * before the provider had its own message): a `Shared` is turned into an `Options` by
     * `fromShared`, then given to the factory. Any other type is an error naming both.
     */
    template <class Interface, class Options, class Shared>
    void add(const std::string& id,
             std::function<std::shared_ptr<Interface>(const Options&, const ProviderContext&)> factory,
             std::function<Options(const Shared&)> fromShared) {
        entries<Interface>().push_back({id,
            [id, factory, fromShared](const google::protobuf::Any& any, const ProviderContext& context,
                                      std::string& error) -> std::shared_ptr<Interface> {
                Options options;
                if (any.type_url().empty() || (any.template Is<Options>() && any.UnpackTo(&options)))
                    return factory(options, context);
                Shared shared;
                if (any.template Is<Shared>() && any.UnpackTo(&shared)) return factory(fromShared(shared), context);
                error = id + ": options must be " + std::string(Options::descriptor()->full_name()) + " (or "
                        + std::string(Shared::descriptor()->full_name()) + "), got " + any.type_url();
                return nullptr;
            }});
    }

    /** Factory without options; a spec that sets `options` for it is an error. */
    template <class Interface>
    void add(const std::string& id,
             std::function<std::shared_ptr<Interface>(const ProviderContext&)> factory) {
        entries<Interface>().push_back({id,
            [id, factory](const google::protobuf::Any& any, const ProviderContext& context,
                          std::string& error) -> std::shared_ptr<Interface> {
                if (!any.type_url().empty()) { error = id + ": takes no options"; return nullptr; }
                return factory(context);
            }});
    }

    /**
     * Creates `spec.id` (the first registered provider when empty), then each `spec.fallback`
     * in order until one is created. A spec that names nothing at all (no id, options or
     * fallback) tries every registered provider, in registration order. `spec.options` apply to
     * `spec.id`; a fallback gets its `fallback_options` entry, or its defaults.
     * Returns nullptr with `error` listing why each candidate was skipped. `chosen`: the id created.
     * `after`: only the candidates after this id, for when it was created but then didn't start
     * (many load their model only then).
     */
    template <class Interface>
    std::shared_ptr<Interface> create(const vasdk::engine::ProviderSpec& spec, const ProviderContext& context,
                                      std::string* error = nullptr, std::string* chosen = nullptr,
                                      const std::string& after = {}) const {
        const auto* registered = find<Interface>();
        const auto candidates = candidatesFor(spec, ids<Interface>());
        size_t first = 0;
        if (!after.empty())
            first = std::min<size_t>(std::find(candidates.begin(), candidates.end(), after) - candidates.begin() + 1, candidates.size());

        std::string reasons = after.empty() ? "" : after + ": failed to start";
        for (size_t i = first; i < candidates.size(); ++i) {
            std::string reason;
            const Entry<Interface>* entry = nullptr;
            if (registered)
                for (const auto& e : *registered) if (e.id == candidates[i]) { entry = &e; break; }
            if (!entry) {
                reason = candidates[i] + ": not built into this binary";
            } else if (auto provider = entry->create(optionsFor(spec, i, candidates[i]), context, reason)) {
                if (i > 0) spdlog::warn("[ProviderRegistry] using fallback '{}' ({})", candidates[i], reasons);
                else spdlog::info("[ProviderRegistry] using '{}'", candidates[i]);
                if (chosen) *chosen = candidates[i];
                return provider;
            } else if (reason.empty()) {
                reason = candidates[i] + ": failed to start";
            }
            spdlog::warn("[ProviderRegistry] {}", reason);
            reasons += (reasons.empty() ? "" : "; ") + reason;
        }
        if (error) *error = candidates.empty() ? "no provider registered" : reasons;
        return nullptr;
    }

    /** Registered ids in registration order. */
    template <class Interface>
    std::vector<std::string> ids() const {
        std::vector<std::string> result;
        if (const auto* registered = find<Interface>())
            for (const auto& e : *registered) result.push_back(e.id);
        return result;
    }

private:
    /** The ids to try, in order, each once: `after` in create() finds its place by id. */
    static std::vector<std::string> candidatesFor(const vasdk::engine::ProviderSpec& spec, std::vector<std::string> registered) {
        if (spec.id().empty() && !spec.has_options() && spec.fallback().empty()) return registered;
        std::vector<std::string> candidates;
        if (!spec.id().empty()) candidates.push_back(spec.id());
        else if (!registered.empty()) candidates.push_back(registered.front());
        for (const auto& id : spec.fallback())
            if (std::find(candidates.begin(), candidates.end(), id) == candidates.end()) candidates.push_back(id);
        return candidates;
    }

    static google::protobuf::Any optionsFor(const vasdk::engine::ProviderSpec& spec, size_t candidate, const std::string& id) {
        if (candidate == 0) return spec.options();
        const auto found = spec.fallback_options().find(id);
        return found == spec.fallback_options().end() ? google::protobuf::Any() : found->second;
    }

    template <class Interface>
    struct Entry {
        std::string id;
        std::function<std::shared_ptr<Interface>(const google::protobuf::Any&, const ProviderContext&,
                                                 std::string&)> create;
    };

    template <class Interface>
    std::vector<Entry<Interface>>& entries() {
        auto& slot = _entries[std::type_index(typeid(Interface))];
        if (!slot.has_value()) slot = std::vector<Entry<Interface>>();
        return std::any_cast<std::vector<Entry<Interface>>&>(slot);
    }

    template <class Interface>
    const std::vector<Entry<Interface>>* find() const {
        auto it = _entries.find(std::type_index(typeid(Interface)));
        return it == _entries.end() ? nullptr : std::any_cast<std::vector<Entry<Interface>>>(&it->second);
    }

    std::map<std::type_index, std::any> _entries;
};

} // namespace engine
} // namespace va
