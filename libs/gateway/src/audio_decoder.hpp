#pragma once

#include "foundation/result.hpp"
#include "model/imodel.hpp"

#include <string_view>

namespace inferdeck::gateway {

/// <summary>Decodes WAV, MP3, or FLAC to 16 kHz mono and stops reading past <paramref name="max_seconds"/>.</summary>
foundation::Result<model::TranscriptionRequest> decode_compressed_audio(
    std::string_view content, int max_seconds = 4 * 60 * 60);

}
