#pragma once

#include <VASDK/c/vasdk.h>
#include <VASDK/engine/ProviderRegistry.h>

namespace va {
namespace thirdparty {

/**
 * Registers every VAD, STT and TTS provider built into this binary under its config id
 * (VAD: silero; STT: gradium, soniox, deepgram, cartesia, fishaudio, gladia, whistle, moonshine,
 * parakeet, cohere-transcribe, tinyasr; TTS: gradium, soniox, supertonic, deepgram, cartesia, fishaudio, moss, phonon,
 * pocket, neutts; turn: turn-1-mini, smartturn-v3; lip sync: headaudio, lipsync-net; echo cancellation: localvqe). Registration order is the default preference: a spec with an empty id gets the
 * first one built in. Options messages are in proto/vasdk/providers/options.proto.
 */
void registerAllProviders(engine::ProviderRegistry& registry);

} // namespace thirdparty
} // namespace va

#include "ProviderCatalogC.h"   // vasdk_providers_add_all, for C code
