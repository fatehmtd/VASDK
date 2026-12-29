#pragma once

#include "flow/ExamplePattern.h"
#include "vasdk/flow/agent.pb.h"

#include <google/protobuf/descriptor.h>

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

// Reading an agent's files into one definition, for CompiledAgent to check.
namespace va {
namespace flow {

/** What expanding the example patterns of an agent's files gathers. */
struct PatternExpansion {
    std::map<std::string, std::shared_ptr<const PhraseScope>> packs;   // by path: a pack several files use is read once
    std::map<std::string, std::string> intentFiles;                    // which file declared each intent
    std::vector<std::string> warnings;
    std::string error;   // why it stopped
};

/**
 * Expands one file's examples (its intents', and its knowledge questions) in its own scope: the
 * intent's phrase sets, the file's, then the packs it uses. Its sets are then cleared: no other
 * file sees them. `directory` is where its phrase_set_files are; nullptr for an agent built in
 * code. False, with expansion.error set, for a mistake.
 */
bool expandFilePatterns(vasdk::flow::Agent& part, const std::filesystem::path* directory, const std::string& file,
                        PatternExpansion& expansion);

/** An agent file's proto_imports, read before the file itself can be: its params' types may be in them. */
std::vector<std::string> readProtoImports(const std::string& path);

/**
 * Brings what an agent file names into its definition: its examples expanded, its goal, entity and
 * language files, and the files it includes, each read the same way and merged in.
 */
class AgentFileReader {
public:
    /** `types`: where params' types are looked up (proto_imports); nullptr: those linked into the binary. */
    AgentFileReader(const std::string& path, const google::protobuf::DescriptorPool* types);

    /** False, with error() set, for a file that can't be read or a mistake in one. */
    bool complete(vasdk::flow::Agent& agent);

    const std::string& error() const { return _expansion.error; }
    PatternExpansion& expansion() { return _expansion; }

private:
    // One file being read.
    struct Source {
        std::filesystem::path directory;   // what the files it names are relative to
        std::string where;                 // how messages say it was included; empty for the main file
        std::string label;                 // its own name in messages
    };
    bool complete(vasdk::flow::Agent& part, const Source& source);
    bool addGoals(vasdk::flow::Agent& part, const Source& source);
    bool addEntities(vasdk::flow::Agent& part, const Source& source);
    bool addLanguages(vasdk::flow::Agent& part, const Source& source);
    bool addIncluded(vasdk::flow::Agent& part, const Source& source, const std::string& file);
    std::string labelOf(const std::filesystem::path& file) const;
    bool fail(const std::string& message);

    std::filesystem::path _directory;                // the main file's
    const google::protobuf::DescriptorPool* _types;
    std::vector<std::filesystem::path> _including;   // the main file, then each include down to the one being read
    PatternExpansion _expansion;
};

} // namespace flow
} // namespace va
