#pragma once

#include <llama.h>

#include <memory>

namespace va::thirdparty::llm {

struct LlamaBatchDeleter {
    void operator()(llama_batch_ext* batch) const { llama_batch_ext_free(batch); }
};
/** A reusable llama.cpp batch, tied to the context it was made for: freed before it. */
using LlamaBatch = std::unique_ptr<llama_batch_ext, LlamaBatchDeleter>;

/** Decodes `count` tokens (at most the context's n_batch) from `position` on, in sequence 0.
 *  `logits`: the last one's logits are wanted, to sample from. False when llama.cpp refuses them. */
inline bool decodeTokens(llama_context* context, llama_batch_ext* batch, const llama_token* tokens, int count,
                         llama_pos position, bool logits) {
    llama_batch_ext_clear(batch);
    for (int i = 0; i < count; ++i) {
        const int32_t index = llama_batch_ext_add_token(batch, 0, tokens[i]);
        const llama_pos at = position + i;
        if (index < 0 || !llama_batch_ext_set_pos(batch, index, &at)) return false;
        if (logits && i == count - 1 && !llama_batch_ext_set_output_logits(batch, index, true)) return false;
    }
    return llama_process(context, LLAMA_PROCESS_TYPE_DECODE, batch) == 0;
}

} // namespace va::thirdparty::llm
