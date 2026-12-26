#include "gateway/inference_routes.hpp"

#include "gateway/media_routes.hpp"
#include "gateway/openai_routes.hpp"
#include "gateway/route_manifest.hpp"

namespace inferdeck::gateway {

const std::vector<InferenceRoute>& inference_routes() {
    const auto openai = [](StrictOpenAIRoute route) { return std::string(strict_openai_route(route).path); };
    const auto derivative = [](OpenAIDerivativeRoute route) {
        return std::string(openai_derivative_route(route).path);
    };
    static const std::vector<InferenceRoute> routes{
        {openai(StrictOpenAIRoute::ChatCompletions), handle_chat_completions, "chat_completions"},
        {openai(StrictOpenAIRoute::Responses), handle_responses, "responses"},
        {openai(StrictOpenAIRoute::Embeddings), handle_embeddings, "embeddings"},
        {openai(StrictOpenAIRoute::Decisions), handle_decisions, "decisions"},
        {openai(StrictOpenAIRoute::ImageGenerations), handle_image_generations, "image_generation"},
        {"/v1/images/edits", handle_image_edits, "image_editing"},
        {openai(StrictOpenAIRoute::AudioSpeech), handle_audio_speech, "audio_speech"},
        {openai(StrictOpenAIRoute::AudioTranscriptions), handle_audio_transcriptions, "audio_transcription"},
        {control_api_path("/audio/generations"), handle_audio_generations, "audio_generation"},
        {std::string(inferdeck_route(InferDeckRoute::VideoGenerations).path), handle_video_generations,
         "video_generation"},
        {derivative(OpenAIDerivativeRoute::ChatCompletions), handle_chat_completions, "chat_completions", true},
        {derivative(OpenAIDerivativeRoute::Responses), handle_responses, "responses", true},
        {derivative(OpenAIDerivativeRoute::Embeddings), handle_embeddings, "embeddings", true},
        {derivative(OpenAIDerivativeRoute::ImageGenerations), handle_image_generations, "image_generation", true},
    };
    return routes;
}

void register_inference_routes(httplib::Server& server, const RouteWrapper& wrap, const GatewayDeps& deps,
                               const GatewayDeps* derivative_deps) {
    for (const InferenceRoute& route : inference_routes()) {
        const GatewayDeps* route_deps = route.derivative ? derivative_deps : &deps;
        if (!route_deps) continue;
        server.Post("^" + route.path + "$",
                    wrap([route_deps, handler = route.handler](const httplib::Request& req, httplib::Response& resp) {
            handler(req, resp, *route_deps);
        }));
    }
}

}
