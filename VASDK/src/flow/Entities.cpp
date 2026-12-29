#include "flow/Entities.h"
#include "flow/FlowRegistry.h"
#include "nlu/Language.h"
#include "nlu/NluProvider.h"

#include <algorithm>
#include <sstream>
#include <regex>
#include <cctype>
#include <cstdlib>
#include <set>
#include <spdlog/spdlog.h>

namespace va {
namespace flow {

namespace {

std::string inQuotes(const std::string& text) { return "\"" + text + "\""; }

// How alike a word must be to a value's, inside a span an entity model marked as that entity,
// unless the entity sets its own min_similarity.
constexpr float defaultInSpanSimilarity = 0.6f;

bool isDigits(const std::string& word, bool decimals) {
    bool digit = false, point = false;
    for (const char c : word) {
        if (std::isdigit(static_cast<unsigned char>(c))) digit = true;
        else if (c == '.' && decimals && !point) point = true;
        else return false;
    }
    return digit;
}

EntityMatch matchOf(const std::string& entity, Value value, const std::vector<std::string>& words, size_t start,
                    size_t length) {
    EntityMatch match;
    match.entity = entity;
    match.spoken = toText(value);
    match.value = std::move(value);
    for (size_t i = start; i < start + length; ++i) match.raw += (i > start ? " " : "") + words[i];
    match.start = start;
    match.length = length;
    return match;
}

// What a language found, as matches of `entity`: text, a number, or yes/no.
enum class Kind { Text, Number, YesNo };
std::vector<EntityMatch> converted(const std::string& entity, const std::vector<nlu::Found>& found,
                                   const std::vector<std::string>& words, Kind kind) {
    std::vector<EntityMatch> matches;
    for (const auto& value : found) {
        const Value said = kind == Kind::Number ? numberValue(std::stod(value.value))
                         : kind == Kind::YesNo  ? boolValue(value.value == "true")
                                                : stringValue(value.value);
        auto match = matchOf(entity, said, words, value.start, value.length);
        match.spoken = value.spoken;
        matches.push_back(std::move(match));
    }
    return matches;
}

// The words with a space between them.
std::string joined(const std::vector<std::string>& words) {
    std::string text;
    for (const auto& word : words) text += (text.empty() ? "" : " ") + word;
    return text;
}

// A composite's template, split at its spaces: "from", "@city:origin".
std::vector<std::string> tokensOf(const std::string& text) {
    std::istringstream split(text);
    std::vector<std::string> tokens;
    for (std::string token; split >> token;) tokens.push_back(token);
    return tokens;
}

// "@city:origin" → "city", "origin"; "@city" has no field.
std::pair<std::string, std::string> partAndField(const std::string& token) {
    const auto colon = token.find(':');
    if (colon == std::string::npos) return {token.substr(1), {}};
    return {token.substr(1, colon - 1), token.substr(colon + 1)};
}

std::string upper(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return text;
}

bool isSystem(const std::string& name) {
    return std::any_of(std::begin(systemEntities), std::end(systemEntities), [&](const char* system) { return name == system; });
}

// Whether an entity model marked these words as `entity`; anywhere, when no model ran.
bool inSpan(const std::vector<nlu::EntitySpan>* spans, const std::string& entity, size_t start, size_t length) {
    return spans == nullptr || std::any_of(spans->begin(), spans->end(), [&](const nlu::EntitySpan& span) {
        return span.entity == entity && start >= span.start && start + length <= span.start + span.length;
    });
}

// Where `phrase` is said word for word by sound (Double Metaphone), for names STT spells its own way.
std::vector<std::pair<size_t, float>> findBySound(const std::vector<std::string>& words, const std::vector<std::string>& phrase) {
    auto alike = [](const std::string& heard, const std::string& expected) {
        // 3 letters or more: "all" isn't the name "Al"
        return heard == expected || (heard.size() >= 3 && expected.size() >= 3 && nlu::soundsAlike(heard, expected));
    };
    std::vector<std::pair<size_t, float>> spots;
    for (size_t start = 0; start + phrase.size() <= words.size(); ++start)
        if (std::equal(phrase.begin(), phrase.end(), words.begin() + static_cast<long>(start),
                       [&](const std::string& expected, const std::string& heard) { return alike(heard, expected); }))
            spots.emplace_back(start, static_cast<float>(phrase.size()));
    return spots;
}

std::string withoutAt(const std::string& reference) { return !reference.empty() && reference[0] == '@' ? reference.substr(1) : reference; }

} // namespace

std::vector<std::string> entityWords(const std::string& said) {
    const std::string text = nlu::foldedText(said);
    std::vector<std::string> words;
    std::string word;
    for (size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        // A written email stays one word: "john.doe@gmail.com".
        if (word.empty() && (i == 0 || std::isspace(static_cast<unsigned char>(text[i - 1])))) {
            static const std::regex email("^[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\\.[A-Za-z]{2,}");
            std::smatch found;
            const std::string rest = text.substr(i, text.find_first_of(" \t\r\n", i) - i);
            if (std::regex_search(rest, found, email)) {
                std::string address = found[0].str();
                std::transform(address.begin(), address.end(), address.begin(), [](unsigned char c) { return std::tolower(c); });
                words.push_back(std::move(address));
                i += found[0].length() - 1;
                continue;
            }
        }
        if (std::isalnum(byte) || text[i] == '\'' || byte >= 0x80) {
            word += static_cast<char>(std::tolower(byte));
        } else if ((text[i] == '.' || text[i] == ':') && !word.empty() && std::isdigit(static_cast<unsigned char>(word.back())) &&
                   i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]))) {
            word += text[i];   // "2.5", "3:30"
        } else if (!word.empty()) {
            words.push_back(std::move(word));
            word.clear();
        }
    }
    if (!word.empty()) words.push_back(std::move(word));
    return words;
}

EntityCatalog::EntityCatalog() : _languages(std::make_shared<const nlu::Languages>()) {}

EntityCatalog::EntityCatalog(std::shared_ptr<const nlu::Languages> languages)
    : _languages(languages ? std::move(languages) : std::make_shared<const nlu::Languages>()) {}

void EntityCatalog::build(const google::protobuf::RepeatedPtrField<vasdk::nlu::EntityType>& types,
                          std::vector<std::string>& errors, std::shared_ptr<const FlowRegistry> registry) {
    _registry = std::move(registry);
    auto errorsOf = [&errors](const std::string& entity) -> Problem {
        return [&errors, entity](const std::string& message) { errors.push_back("entity " + entity + ": " + message); };
    };
    for (int i = 0; i < types.size(); ++i) {
        const auto& type = types.Get(i);
        declare(type, errorsOf(type.name().empty() ? std::to_string(i + 1) : inQuotes(type.name())));
    }
    // These read other entities: checked once every name is known.
    for (const auto& name : _order)
        if (const auto& type = _types.at(name); type.has_composite()) checkComposite(type.composite(), errorsOf(inQuotes(name)));
    for (const auto& name : _order)
        if (const auto& type = _types.at(name); type.has_derived()) compileDerived(name, type.derived(), errorsOf(inQuotes(name)));
}

void EntityCatalog::declare(const vasdk::nlu::EntityType& type, const Problem& problem) {
    if (type.name().empty()) return problem("has no name");
    if (type.name().rfind("sys.", 0) == 0) return problem("names starting with sys. are reserved");
    if (!_types.emplace(type.name(), type).second) return problem("is declared twice");
    _order.push_back(type.name());
    if (type.dynamic() && !type.has_list()) problem("only list entities can be dynamic");
    switch (type.kind_case()) {
    case vasdk::nlu::EntityType::kList:
        checkList(type, problem);
        break;
    case vasdk::nlu::EntityType::kPattern:
        compilePattern(type, problem);
        break;
    case vasdk::nlu::EntityType::kCode:
        if (type.code().extractor().empty()) problem("code needs an extractor");
        else if (!_registry || !_registry->entityExtractor(type.code().extractor()))
            problem("extractor " + inQuotes(type.code().extractor()) + " isn't registered (FlowRegistry::addEntityExtractor)");
        break;
    case vasdk::nlu::EntityType::kDerived:
    case vasdk::nlu::EntityType::kComposite:
        break;   // build() checks them last
    case vasdk::nlu::EntityType::KIND_NOT_SET:
        problem("needs a list, pattern, derived, composite or code kind");
        break;
    }
}

void EntityCatalog::checkList(const vasdk::nlu::EntityType& type, const Problem& problem) const {
    std::map<std::string, std::string> phrases;   // phrase → the value it belongs to
    for (const auto& value : type.list().values()) {
        if (value.value().empty()) problem("a value is empty");
        std::vector<std::string> said(value.synonyms().begin(), value.synonyms().end());
        said.push_back(value.value());
        for (const auto& phrase : said) {
            const auto [at, added] = phrases.emplace(joined(entityWords(phrase)), value.value());
            if (!added && at->second != value.value())
                problem(inQuotes(phrase) + " is a synonym of both " + inQuotes(at->second) + " and " + inQuotes(value.value()));
        }
    }
    if (type.list().values().empty() && !type.dynamic()) problem("has no values");
}

void EntityCatalog::compilePattern(const vasdk::nlu::EntityType& type, const Problem& problem) {
    const auto& regex = type.pattern().regex();
    try {
        _patterns[type.name()] = std::make_shared<std::regex>(regex, std::regex::ECMAScript | std::regex::icase);
    } catch (const std::regex_error& error) {
        problem("regex " + inQuotes(regex) + ": " + error.what());
    }
    if (regex.empty()) problem("pattern has no regex");
}

void EntityCatalog::checkComposite(const vasdk::nlu::CompositeEntity& composite, const Problem& problem) const {
    if (composite.templates().empty()) problem("composite has no templates");
    for (const auto& text : composite.templates()) {
        const std::string where = "template " + inQuotes(text);
        std::set<std::string> fields;
        bool anyPart = false;
        for (const auto& token : tokensOf(text)) {
            if (token[0] != '@') continue;
            anyPart = true;
            const auto [part, field] = partAndField(token);
            const auto partType = _types.find(part);
            if (!isSystem(part) && (partType == _types.end() || partType->second.has_composite()))
                problem(where + ": @" + part + " must be a system, list, pattern or derived entity");
            if (field.empty()) problem(where + ": @" + part + " needs a field: @" + part + ":<field>");
            else if (!fields.insert(field).second) problem(where + " fills " + inQuotes(field) + " twice");
        }
        if (!anyPart) problem(where + " has no @entity parts");
    }
}

void EntityCatalog::compileDerived(const std::string& name, const vasdk::nlu::DerivedEntity& derived, const Problem& problem) {
    const std::string base = withoutAt(derived.base());
    const auto baseType = _types.find(base);
    if (!isSystem(base) && (baseType == _types.end() || baseType->second.has_derived()))
        problem("base " + inQuotes(derived.base()) +
                " must be @sys.integer, @sys.number, @sys.phone, @sys.digits, @sys.yes_no or a list or pattern entity");
    if (derived.condition().empty()) return;
    std::string parseError;
    auto condition = Expression::parse(derived.condition(), &parseError);
    if (!condition) return problem("condition " + inQuotes(derived.condition()) + ": " + parseError);
    for (const auto& path : condition->references())
        if (path[0] != "value") problem("condition reads " + pathText(path) + "; it can read only $value");
    _conditions[name] = std::move(condition);
}

bool EntityCatalog::knows(const std::string& name) const { return isSystem(name) || _types.count(name); }

const vasdk::nlu::EntityType* EntityCatalog::type(const std::string& name) const {
    const auto found = _types.find(name);
    return found == _types.end() ? nullptr : &found->second;
}

const std::vector<vasdk::nlu::EntityValue>* EntityCatalog::listValues(const std::string& name,
                                                                      const DynamicEntityValues& dynamic,
                                                                      std::vector<vasdk::nlu::EntityValue>& declared) const {
    const auto* entity = type(name);
    if (!entity || !entity->has_list()) return nullptr;
    const auto replaced = dynamic.find(name);
    if (entity->dynamic() && replaced != dynamic.end()) return &replaced->second;
    declared.assign(entity->list().values().begin(), entity->list().values().end());
    return &declared;
}

int EntityCatalog::kindRank(const std::string& name) const {
    const auto* entity = type(name);
    if (!entity) return 4;
    return entity->has_pattern() ? 0 : entity->has_list() || entity->has_code() ? 1 : entity->has_derived() ? 2 : 3;
}

std::vector<EntityMatch> EntityCatalog::matches(const std::string& name, const Search& search) const {
    if (name.rfind("sys.", 0) == 0) return systemMatches(name, search);
    const auto* entity = type(name);
    if (!entity) return {};
    switch (entity->kind_case()) {
    case vasdk::nlu::EntityType::kList: return listMatches(*entity, search);
    case vasdk::nlu::EntityType::kPattern: return patternMatches(*entity, search);
    case vasdk::nlu::EntityType::kCode: return codeMatches(*entity, search);
    case vasdk::nlu::EntityType::kComposite: return compositeMatches(*entity, search);
    case vasdk::nlu::EntityType::kDerived: return derivedMatches(*entity, search);
    case vasdk::nlu::EntityType::KIND_NOT_SET: break;
    }
    return {};
}

std::vector<EntityMatch> EntityCatalog::systemMatches(const std::string& name, const Search& search) const {
    const auto& words = search.words;
    const auto today = nlu::dateAt(search.now);
    using nlu::Language;
    auto system = [&](auto find, Kind kind) { return converted(name, _languages->each(find), words, kind); };
    if (name == "sys.date") return system([&](const Language& language) { return language.dates(words, today); }, Kind::Text);
    if (name == "sys.time") return system([&](const Language& language) { return language.times(words); }, Kind::Text);
    if (name == "sys.datetime") return system([&](const Language& language) { return language.dateTimes(words, today); }, Kind::Text);
    if (name == "sys.duration") return system([&](const Language& language) { return language.durations(words); }, Kind::Text);
    if (name == "sys.email") return system([&](const Language& language) { return language.emails(words); }, Kind::Text);
    if (name == "sys.ordinal") return system([&](const Language& language) { return language.ordinals(words); }, Kind::Number);
    if (name == "sys.integer") return system([&](const Language& language) { return language.numbers(words, false); }, Kind::Number);
    if (name == "sys.number") return system([&](const Language& language) { return language.numbers(words, true); }, Kind::Number);
    if (name == "sys.phone") return system([&](const Language& language) { return language.digitRuns(words, 7, 11); }, Kind::Text);
    if (name == "sys.digits")
        return system([&](const Language& language) { return language.digitRuns(words, 1, std::string::npos); }, Kind::Text);
    if (name == "sys.yes_no") return system([&](const Language& language) { return language.yesNo(words); }, Kind::YesNo);
    return {};
}

std::vector<EntityMatch> EntityCatalog::listMatches(const vasdk::nlu::EntityType& entity, const Search& search) const {
    std::vector<EntityMatch> found;
    std::vector<vasdk::nlu::EntityValue> declared;
    for (const auto& value : *listValues(entity.name(), search.dynamic, declared)) {
        std::vector<std::string> said(value.synonyms().begin(), value.synonyms().end());
        said.push_back(value.value());
        if (!value.spoken().empty()) said.push_back(value.spoken());
        for (const auto& phrase : said) {
            const auto phraseWords = entityWords(phrase);
            if (phraseWords.empty()) continue;
            for (const size_t start : phraseStarts(entity, phraseWords, search)) {
                auto match = matchOf(entity.name(), stringValue(value.value()), search.words, start, phraseWords.size());
                match.spoken = value.spoken().empty() ? value.value() : value.spoken();
                match.attributes = value.attributes();
                found.push_back(std::move(match));
            }
        }
    }
    return found;
}

std::vector<size_t> EntityCatalog::phraseStarts(const vasdk::nlu::EntityType& entity, const std::vector<std::string>& phrase,
                                                const Search& search) const {
    // Misspelled words match too ("tyres"), unless the entity says otherwise. With an entity
    // model, only inside the words it marked as this entity: "times" isn't "tires" anywhere else.
    const auto& matching = entity.matching();
    const float minSimilarity = matching.has_fuzzy() && !matching.fuzzy() ? 1.0f
                              : matching.has_min_similarity()           ? matching.min_similarity()
                                                                        : 0.8f;
    std::vector<size_t> starts;
    for (const auto& spot : nlu::findPhrase(search.words, phrase, search.spans ? 1.0f : minSimilarity)) starts.push_back(spot.first);
    auto addInSpan = [&](const std::vector<std::pair<size_t, float>>& spots) {
        for (const auto& spot : spots)
            if (inSpan(search.spans, entity.name(), spot.first, phrase.size()) &&
                std::find(starts.begin(), starts.end(), spot.first) == starts.end())
                starts.push_back(spot.first);
    };
    // Inside the model's span the words are this entity: only which value is left to decide, so a
    // looser likeness does ("tyers" for "tyres"), fuzzy off excepted. An entity's own min_similarity
    // holds there too: a name the model marks that isn't a contact ("jimmy") mustn't become the
    // nearest one ("mommy").
    const float inSpanSimilarity = matching.has_min_similarity() ? minSimilarity : std::min(minSimilarity, defaultInSpanSimilarity);
    if (search.spans && minSimilarity < 1.0f) addInSpan(nlu::findPhrase(search.words, phrase, inSpanSimilarity));
    if (matching.phonetic()) addInSpan(findBySound(search.words, phrase));   // "Catherine" for "Katherine", "Schmidt" for "Smith"
    return starts;
}

std::vector<EntityMatch> EntityCatalog::patternMatches(const vasdk::nlu::EntityType& entity, const Search& search) const {
    const auto regex = _patterns.find(entity.name());
    if (regex == _patterns.end()) return {};
    const auto& pattern = entity.pattern();
    const auto& words = search.words;
    constexpr size_t maxWords = 16;
    std::vector<EntityMatch> found;
    for (size_t start = 0; start < words.size(); ++start) {
        std::string candidate;
        std::optional<EntityMatch> longest;
        for (size_t length = 1; length <= maxWords && start + length <= words.size(); ++length) {
            const auto& word = words[start + length - 1];
            if (pattern.spelled()) {
                const auto letters = spelledLetter(word);
                if (!letters) break;
                candidate += *letters;
            } else {
                candidate += (length > 1 && !pattern.strip_spaces() ? " " : "") + word;
            }
            if (std::regex_match(candidate, *regex->second))
                longest = matchOf(entity.name(), stringValue(pattern.uppercase() ? upper(candidate) : candidate), words, start, length);
        }
        if (longest) found.push_back(std::move(*longest));
    }
    return found;
}

std::optional<std::string> EntityCatalog::spelledLetter(const std::string& word) const {
    for (const auto& language : _languages->all())
        if (auto letter = language->spelledLetter(word)) return letter;
    return std::nullopt;
}

std::vector<EntityMatch> EntityCatalog::codeMatches(const vasdk::nlu::EntityType& entity, const Search& search) const {
    const auto* extractor = _registry ? _registry->entityExtractor(entity.code().extractor()) : nullptr;
    if (!extractor) return {};
    std::vector<FlowRegistry::EntityFound> values;
    try {
        values = (*extractor)(FlowRegistry::EntityRequest{search.words, joined(search.words)});
    } catch (const std::exception& failure) {
        spdlog::warn("[Entities] extractor \"{}\" failed: {}", entity.code().extractor(), failure.what());
    }
    std::vector<EntityMatch> found;
    for (auto& value : values) {
        if (value.length == 0 || value.start + value.length > search.words.size()) continue;   // outside the words
        auto match = matchOf(entity.name(), value.value, search.words, value.start, value.length);
        match.spoken = value.spoken.empty() ? toText(value.value) : value.spoken;
        match.attributes = std::move(value.attributes);
        found.push_back(std::move(match));
    }
    return found;
}

std::vector<EntityMatch> EntityCatalog::compositeMatches(const vasdk::nlu::EntityType& entity, const Search& search) const {
    std::vector<EntityMatch> found;
    for (const auto& text : entity.composite().templates()) {
        const auto tokens = tokensOf(text);
        for (size_t start = 0; start < search.words.size(); ++start)
            if (auto match = templateMatch(entity.name(), tokens, start, search)) found.push_back(std::move(*match));
    }
    return found;
}

std::optional<EntityMatch> EntityCatalog::templateMatch(const std::string& name, const std::vector<std::string>& tokens, size_t start,
                                                        const Search& search) const {
    const auto& words = search.words;
    size_t cursor = start;
    Value value;
    auto& fields = *value.mutable_struct_value()->mutable_fields();
    std::string spoken;
    auto say = [&spoken](const std::string& text) { spoken += (spoken.empty() ? "" : " ") + text; };
    for (const auto& token : tokens) {
        if (token[0] != '@') {
            for (const auto& literal : entityWords(token)) {
                if (cursor >= words.size() || nlu::wordMatch(words[cursor], literal, 0.8f) == 0.0f) return std::nullopt;
                say(words[cursor++]);
            }
            continue;
        }
        const auto [part, field] = partAndField(token);
        std::optional<EntityMatch> best;   // the longest that starts right here
        for (auto& candidate : matches(part, search))
            if (candidate.start == cursor && (!best || candidate.length > best->length)) best = std::move(candidate);
        if (!best) return std::nullopt;
        fields[field] = best->value;
        say(best->spoken);
        cursor += best->length;
    }
    if (cursor == start) return std::nullopt;
    auto match = matchOf(name, std::move(value), words, start, cursor - start);
    match.spoken = spoken;
    return match;
}

std::vector<EntityMatch> EntityCatalog::derivedMatches(const vasdk::nlu::EntityType& entity, const Search& search) const {
    const auto& derived = entity.derived();
    const auto condition = _conditions.find(entity.name());
    const std::string base = withoutAt(derived.base());
    auto candidates = matches(base, search);
    if ((base == "sys.integer" || base == "sys.number") && derived.min() >= 1000) {   // a year: "twenty twelve"
        auto pairs = converted(base, _languages->each([&](const nlu::Language& language) { return language.pairedNumbers(search.words); }),
                               search.words, Kind::Number);
        candidates.insert(candidates.end(), std::make_move_iterator(pairs.begin()), std::make_move_iterator(pairs.end()));
    }
    std::vector<EntityMatch> found;
    for (auto& match : candidates) {
        if (match.value.kind_case() == Value::kNumberValue) {
            if (derived.has_min() && match.value.number_value() < derived.min()) continue;
            if (derived.has_max() && match.value.number_value() > derived.max()) continue;
        }
        if (condition != _conditions.end() &&
            !condition->second->test([&](const Path& path) { return valueAt(match.value, path, 1); }, search.now))
            continue;
        match.entity = entity.name();
        found.push_back(std::move(match));
    }
    return found;
}

std::optional<EntityMatch> EntityCatalog::find(const std::string& name, const std::string& text,
                                               const DynamicEntityValues& dynamic, std::chrono::system_clock::time_point now,
                                               const std::vector<nlu::EntitySpan>* spans) const {
    std::optional<EntityMatch> best;
    for (auto& match : matches(name, Search{entityWords(text), dynamic, now, spans}))
        if (!best || match.length > best->length || (match.length == best->length && match.start < best->start))
            best = std::move(match);
    return best;
}

std::vector<EntityMatch> EntityCatalog::findAll(const std::string& text, const DynamicEntityValues& dynamic,
                                                std::chrono::system_clock::time_point now,
                                                const std::vector<nlu::EntitySpan>* spans) const {
    const Search search{entityWords(text), dynamic, now, spans};
    std::vector<std::pair<size_t, EntityMatch>> candidates;   // declaration index, match
    for (size_t i = 0; i < _order.size(); ++i)
        for (auto& match : matches(_order[i], search)) candidates.emplace_back(i, std::move(match));
    std::stable_sort(candidates.begin(), candidates.end(), [this](const auto& left, const auto& right) {
        if (left.second.length != right.second.length) return left.second.length > right.second.length;
        const int leftRank = kindRank(left.second.entity), rightRank = kindRank(right.second.entity);
        if (leftRank != rightRank) return leftRank < rightRank;
        return left.first < right.first;
    });
    std::vector<EntityMatch> accepted;
    std::vector<bool> taken(search.words.size(), false);
    for (auto& [index, match] : candidates) {
        const bool free = std::none_of(taken.begin() + static_cast<long>(match.start),
                                       taken.begin() + static_cast<long>(match.start + match.length), [](bool used) { return used; });
        if (!free) continue;
        std::fill(taken.begin() + static_cast<long>(match.start), taken.begin() + static_cast<long>(match.start + match.length), true);
        accepted.push_back(std::move(match));
    }
    std::sort(accepted.begin(), accepted.end(), [](const auto& left, const auto& right) { return left.start < right.start; });
    return accepted;
}

std::vector<nlu::EntityLabel> EntityCatalog::modelLabels() const {
    std::vector<nlu::EntityLabel> labels;
    for (const auto& name : _order) {
        const auto& type = _types.at(name);
        if (!type.has_list()) continue;
        nlu::EntityLabel label{name, type.matching().label(), type.description(), {}};
        if (label.label.empty()) {
            label.label = name;
            std::replace(label.label.begin(), label.label.end(), '_', ' ');
        }
        for (const auto& value : type.list().values()) {   // a few, as they're said
            if (label.examples.size() >= 12) break;
            label.examples.push_back(value.spoken().empty() ? value.value() : value.spoken());
            for (const auto& synonym : value.synonyms())
                if (label.examples.size() < 12) label.examples.push_back(synonym);
        }
        labels.push_back(std::move(label));
    }
    return labels;
}

EntityMatch EntityCatalog::describe(const std::string& name, const Value& value, const DynamicEntityValues& dynamic) const {
    EntityMatch match;
    match.entity = name;
    match.value = value;
    match.spoken = toText(value);
    std::vector<vasdk::nlu::EntityValue> declared;
    const auto* entity = type(name);
    const std::string base = entity && entity->has_derived() ? withoutAt(entity->derived().base()) : name;
    // A system value as a reply says it, in the agent's language: "Tuesday, November 10th", not 2026-11-10.
    if (value.kind_case() == Value::kStringValue && !_languages->empty()) {
        const auto& text = value.string_value();
        const auto& language = _languages->speaking();
        if (base == "sys.date") match.spoken = language.spokenDate(text);
        else if (base == "sys.time") match.spoken = language.spokenTime(text);
        else if (base == "sys.duration") match.spoken = language.spokenDuration(text);
        else if (base == "sys.datetime") match.spoken = language.spokenDateTime(text);
        else if (base == "sys.yes_no") match.spoken = text;
        if (match.spoken.empty()) match.spoken = text;
    } else if (value.kind_case() == Value::kBoolValue && base == "sys.yes_no" && !_languages->empty()) {
        const auto& pack = _languages->speaking().pack();   // as it was said: "yes"
        const auto& words = value.bool_value() ? pack.yes() : pack.no();
        if (!words.empty()) match.spoken = words.Get(0);
    }
    if (const auto* values = listValues(base, dynamic, declared)) {
        for (const auto& candidate : *values) {
            if (candidate.value() != toText(value)) continue;
            if (!candidate.spoken().empty()) match.spoken = candidate.spoken();
            match.attributes = candidate.attributes();
            break;
        }
    }
    return match;
}

std::vector<vasdk::nlu::EntityValue> EntityCatalog::values(const std::string& name, const DynamicEntityValues& dynamic) const {
    std::vector<vasdk::nlu::EntityValue> declared;
    const auto* values = listValues(name, dynamic, declared);
    return values ? *values : std::vector<vasdk::nlu::EntityValue>();
}

std::vector<std::string> EntityCatalog::spokenValues(const std::string& name, const DynamicEntityValues& dynamic) const {
    std::vector<vasdk::nlu::EntityValue> declared;
    std::vector<std::string> spoken;
    if (const auto* values = listValues(name, dynamic, declared))
        for (const auto& value : *values) spoken.push_back(value.spoken().empty() ? value.value() : value.spoken());
    return spoken;
}

Value entityField(const EntityMatch& match, const Path& path, size_t rest, bool spoken) {
    if (rest >= path.size()) return spoken ? stringValue(match.spoken) : match.value;
    const auto& field = path[rest];
    if (field == "value") return valueAt(match.value, path, rest + 1);
    if (field == "spoken") return stringValue(match.spoken);
    if (field == "raw") return stringValue(match.raw);
    if (field == "entity") return stringValue(match.entity);
    const auto attribute = match.attributes.fields().find(field);
    return attribute == match.attributes.fields().end() ? nullValue() : valueAt(attribute->second, path, rest + 1);
}

} // namespace flow
} // namespace va
