#include "provider/sdk.hpp"
#include "radiance_wrapper/radiance_model.hpp"

namespace {

inferdeck::provider::sdk::Definition define()
{
    return {inferdeck::provider::sdk::contract_manifest("radiance", INFERDECK_PROVIDER_VERSION),
            [](const inferdeck::model::ModelInfo& info, const nlohmann::json&)
            {
                return std::make_unique<inferdeck::radiance_wrapper::RadianceModel>(info);
            }};
}

}

INFERDECK_PROVIDER_SDK(define)
