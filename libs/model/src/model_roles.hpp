#pragma once

#include "model/model_info.hpp"

namespace inferdeck::model {

inline bool is_primary_model(const ModelInfo& info) {
    return info.role == ModelRole::Conversation;
}

inline bool is_priority_media_model(const ModelInfo& info) {
    return info.role == ModelRole::Media &&
        (info.supports("audio_speech") ||
         info.supports("audio_transcription"));
}

inline bool is_independent_sidecar(const ModelInfo& info) {
    return !is_primary_model(info) && info.compute == ModelCompute::Cpu;
}

}
