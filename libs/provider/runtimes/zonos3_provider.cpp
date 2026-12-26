#include "llama.h"
#include "model/ibackend.hpp"
#include "mtmd-helper.h"
#include "provider/native_log.hpp"
#include "provider/sdk.hpp"

namespace inferdeck::native_runtimes {
std::unique_ptr<model::IBackend> make_zonos3_backend(const model::ModelInfo& info);
foundation::Result<nlohmann::json> zonos3_embed_speaker(const nlohmann::json& request);
}

namespace {

void forward_log(ggml_log_level level, const char* text, void*)
{
    inferdeck::provider::forward_native_log(static_cast<int>(level), text);
}

inferdeck::provider::sdk::Definition define()
{
    return {inferdeck::provider::sdk::contract_manifest("zonos3", INFERDECK_PROVIDER_VERSION),
            [](const inferdeck::model::ModelInfo& info, const nlohmann::json&)
            {
                return inferdeck::native_runtimes::make_zonos3_backend(info);
            },
            [](const nlohmann::json&) -> inferdeck::foundation::Result<void>
            {
                llama_log_set(forward_log, nullptr);
                mtmd_helper_log_set(forward_log, nullptr);
                llama_backend_init();
                return inferdeck::foundation::Ok();
            },
            [] { llama_backend_free(); },
            [](const std::string& name, const nlohmann::json& request) -> inferdeck::foundation::Result<nlohmann::json>
            {
                if (name != "embed_speaker")
                {
                    return inferdeck::foundation::Err<nlohmann::json>(
                        inferdeck::foundation::ErrorCode::Unavailable, "zonos3 has no operation " + name);
                }
                return inferdeck::native_runtimes::zonos3_embed_speaker(request);
            }};
}

}

INFERDECK_PROVIDER_SDK(define)
