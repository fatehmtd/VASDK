#pragma once

#include "vasdk/flow/agent.pb.h"
#include "vasdk/goal/goal.pb.h"

#include <string>

// What loading an agent and running it both read in its definition.
namespace va {
namespace flow {

/** A name as messages show it: in quotes. */
inline std::string quoted(const std::string& name) { return "\"" + name + "\""; }

/** An Any's type, by its full name: "type.googleapis.com/acme.Points" → "acme.Points". */
inline std::string typeName(const google::protobuf::Any& any) {
    const auto slash = any.type_url().rfind('/');
    return slash == std::string::npos ? any.type_url() : any.type_url().substr(slash + 1);
}

/** The slot of a goal by its name; nullptr when it has none. */
inline const vasdk::goal::Slot* findSlot(const vasdk::goal::GoalDefinition& goal, const std::string& name) {
    for (const auto& slot : goal.slots())
        if (slot.name() == name) return &slot;
    return nullptr;
}

/** The fields of $form that aren't slots: how far the form is. */
inline bool isFormStatus(const std::string& field) { return field == "complete" || field == "confirmed" || field == "failed"; }

} // namespace flow
} // namespace va
