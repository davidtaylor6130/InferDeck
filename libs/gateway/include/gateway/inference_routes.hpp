#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <httplib.h>

#include "gateway/dashboard_routes.hpp"
#include "gateway/routes.hpp"

namespace inferdeck::gateway {

using InferenceHandler = void (*)(const httplib::Request&, httplib::Response&, const GatewayDeps&);

/// <summary>A route that runs a model for API clients. Dashboard media routes are not listed.</summary>
struct InferenceRoute {
    std::string path;
    InferenceHandler handler{nullptr};
    std::string_view capability;
    bool derivative{false};
};

const std::vector<InferenceRoute>& inference_routes();

/// <summary>Registers every inference route. `derivative_deps` is null when the compatibility profile is off.</summary>
void register_inference_routes(httplib::Server& server, const RouteWrapper& wrap, const GatewayDeps& deps,
                               const GatewayDeps* derivative_deps);

}
