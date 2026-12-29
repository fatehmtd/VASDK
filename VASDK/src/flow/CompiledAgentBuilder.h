#pragma once

#include "AgentDefinition.h"

#include "flow/CompiledAgent.h"

#include <google/protobuf/compiler/importer.h>
#include <google/protobuf/descriptor_database.h>
#include <google/protobuf/dynamic_message.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace va {
namespace goal { struct GoalSlot; }
namespace flow {

/**
 * The types of proto_imports: the .proto files next to the agent, which may import those linked
 * into the binary (google/protobuf/... and vasdk/...).
 */
struct CompiledAgent::ImportedTypes {
    class Errors : public google::protobuf::compiler::MultiFileErrorCollector {
    public:
        void RecordError(absl::string_view file, int line, int column, absl::string_view message) override {
            text += (text.empty() ? "" : "\n") + std::string(file) + ":" + std::to_string(line + 1) + ":" +
                    std::to_string(column + 1) + ": " + std::string(message);
        }
        std::string text;
    };
    explicit ImportedTypes(const std::string& directory) : files(&sourceTree, &linked), merged(&linked, &files), pool(&merged) {
        sourceTree.MapPath("", directory.empty() ? "." : directory);
        files.RecordErrorsTo(&errors);
    }
    google::protobuf::compiler::DiskSourceTree sourceTree;
    google::protobuf::DescriptorPoolDatabase linked{*google::protobuf::DescriptorPool::generated_pool()};
    google::protobuf::compiler::SourceTreeDescriptorDatabase files;
    google::protobuf::MergedDescriptorDatabase merged;
    google::protobuf::DescriptorPool pool;
    mutable google::protobuf::DynamicMessageFactory factory{&pool};   // thread-safe; GetPrototype isn't const
    Errors errors;
};

/**
 * Checks an agent's definition and indexes it for running: CompiledAgent::build(), one thing
 * checked a method. Problems are gathered, so one load reports them all. What declares names
 * comes first (CompiledAgentBuilder.cpp), then what refers to them (CompiledAgentChecks.cpp).
 */
class CompiledAgent::Builder {
public:
    /** `intentFiles`: the file each intent came from, for messages. */
    Builder(vasdk::flow::Agent agent, std::shared_ptr<const ImportedTypes> imports, std::shared_ptr<const FlowRegistry> registry,
            std::map<std::string, std::string> intentFiles);

    /** The agent, or nullptr with every error, one a line, in `error`. */
    std::shared_ptr<const CompiledAgent> build(std::string* error, std::vector<std::string>* warnings);

private:
    using Names = google::protobuf::RepeatedPtrField<std::string>;
    using Steps = google::protobuf::RepeatedPtrField<vasdk::flow::Step>;
    using Routes = google::protobuf::RepeatedPtrField<vasdk::flow::Route>;
    using Handlers = google::protobuf::RepeatedPtrField<vasdk::flow::Handler>;
    using IntentPair = std::pair<std::string, std::string>;

    void error(const std::string& where, const std::string& message) { _errors.push_back(where + ": " + message); }
    void warn(const std::string& where, const std::string& message) { _warnings.push_back(where + ": " + message); }
    /** A name must be there, and only once: `declare` adds it, false when it was there. */
    template <typename Declare>
    bool checkName(const std::string& where, const std::string& name, Declare declare) {
        if (name.empty()) error(where, "has no name");
        else if (!declare()) error(where, "is declared twice");
        else return true;
        return false;
    }

    // What the agent declares.
    void declareIntents();
    void checkExample(const std::string& example, const std::string& where);
    void chooseLanguages();
    std::vector<std::shared_ptr<const nlu::Language>> compileLanguages();
    void declareSessionParams();
    void checkSecrets();
    void declareTools();
    void checkHttpTool(const vasdk::flow::HttpCall& http, const std::string& where);
    void declareGoals();
    void declarePageTypes();
    void buildEntities();
    void checkSessionParam(const vasdk::flow::SessionParam& param);
    void checkNumberParam(const vasdk::flow::SessionParam& param, const std::string& where);
    void checkEnumParam(const vasdk::flow::SessionParam& param, const std::string& where);
    void buildGoal(const vasdk::goal::GoalDefinition& goal);
    void checkSlot(const vasdk::goal::Slot& slot, const std::string& where);
    va::goal::GoalSlot runningSlot(const vasdk::goal::Slot& slot, const std::string& where);
    void declareFlows();
    void findStartPage();
    void declareEnvelopes();
    void checkEnvelopeChain(const vasdk::flow::Envelope& envelope);
    void indexPages();
    void indexPage(int flowIndex, const vasdk::flow::Page& page);
    void readParamsValue(const vasdk::flow::Page& page, PageExtensions& extensions);
    void applyEnvelopes(const Names& names, std::set<std::string>& seen, std::vector<Layer>& layers, PageExtensions& extensions);

    // References, expressions and texts.
    const google::protobuf::Descriptor* findType(const std::string& name) const;
    const google::protobuf::Message* readParams(const google::protobuf::Any& any, const std::string& where);
    void checkEntity(const std::string& reference, const std::string& where);
    void checkReferences(const std::vector<Path>& references, const std::string& where);
    std::string referenceProblem(const Path& path) const;
    bool referenceExists(const Path& path) const;
    bool boundExists(const vasdk::flow::SessionParam& param, const Path& path) const;
    std::shared_ptr<const Expression> compileExpression(const std::string& text, const std::string& where);
    void checkTemplate(const std::string& text, const std::string& where);
    void checkTemplates(const Names& texts, const std::string& where);
    void checkFollowUpListen(int milliseconds, const std::string& where);
    void checkExpectation(const vasdk::flow::Expectation& expect, const std::string& where);
    void checkTarget(const std::string& target, const std::string& where);
    void checkWritable(const std::string& key, const std::string& where, const std::string& label);

    // What a conversation runs.
    void checkSteps(const Steps& steps, const std::string& where);
    void checkStep(const vasdk::flow::Step& step, const std::string& where);
    void checkSay(const vasdk::flow::Say& say, const std::string& where, const std::string& kind);
    void checkAsk(const vasdk::flow::Ask& ask, const std::string& where);
    void checkAdjust(const vasdk::flow::Adjust& adjust, const std::string& where);
    void checkSwitch(const vasdk::flow::Switch& choice, const std::string& where);
    void checkClearSlot(const std::string& slot, const std::string& where);
    void checkCallTool(const vasdk::flow::CallTool& call, const std::string& where);
    void checkLlm(const vasdk::flow::Llm& step, const std::string& where);
    void checkRoutes(const Routes& routes, const std::string& where);
    void checkHandlers(const Handlers& handlers, const std::string& where);
    void checkEnvelopeNames(const Names& names, const std::string& where);
    void checkEnvelopes();
    void checkEnvelope(const vasdk::flow::Envelope& envelope);
    void checkSettings(const vasdk::flow::Settings& settings, const std::string& where);
    void checkStaysPut(const Steps& steps, const std::string& where);
    void checkPages();
    void checkPage(PageRef at);
    void checkForm(const vasdk::flow::Page& page, const std::string& where);
    void checkPageType(const vasdk::flow::Page& page, const std::string& where);
    std::string pageTypeProblem(const vasdk::flow::Page& page, bool known, const std::string& paramsType) const;
    void warnDeadEnds(const vasdk::flow::Flow& flow, const vasdk::flow::Page& page, const std::string& where);
    void checkProactivePolicy();
    void checkTriggers();
    void checkTriggerSource(const vasdk::flow::TriggerSource& source, const std::string& where);
    void checkDelivery(const vasdk::flow::Delivery& delivery, const std::string& where);
    void checkTriggerAction(const vasdk::flow::TriggerAction& action, const std::string& where);

    // What is declared but never used, or can be mistaken.
    void warnUnusedEnvelopes();
    void warnUnreachedPages();
    void warnUnusedIntents();
    void warnUnusedGoals();
    void warnSharedExamples();
    std::map<std::string, std::set<std::string>> intentsBySentence() const;
    std::set<IntentPair> competingIntents() const;
    std::set<std::string> intentsOfEnvelopes(const Names& applied) const;
    std::string intentWithFile(const std::string& intent) const;

    const vasdk::flow::PageType* declaredPageType(const std::string& name) const;

    std::shared_ptr<CompiledAgent> _compiled;
    const vasdk::flow::Agent& _definition;   // _compiled's
    std::map<std::string, std::string> _intentFiles;
    std::vector<std::string> _errors;
    std::vector<std::string> _warnings;

    std::set<std::string> _tools;                                    // declared in the agent
    std::map<std::string, const vasdk::flow::PageType*> _pageTypes;   // declared in the agent
    std::set<std::string> _usedIntents;
    std::set<std::string> _usedGoals;
    std::set<std::string> _usedEnvelopes;
    std::vector<std::vector<std::vector<PageRef>>> _leadsTo;   // per flow, per page: where it goes
    std::vector<PageRef> _reachedFromAnywhere;                 // flows an envelope or a trigger can enter

    // Where the check is: what the references there may read.
    const vasdk::goal::GoalDefinition* _formGoal = nullptr;       // whose slots $form.<slot> names
    std::string _routeEntity;                                     // the route's, which $entity reads
    const google::protobuf::Descriptor* _paramsType = nullptr;    // the page's params, which $params reads
    PageRef _here;                                                // the page being checked
    bool _inEnvelope = false;   // envelope targets can't name a page: it would differ on each page
};

} // namespace flow
} // namespace va
