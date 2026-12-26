void run_image_request(const httplib::Request& req, httplib::Response& resp,
                       const GatewayDeps& deps,
                       const RequestObservation& observation,
                       nlohmann::json body,
                       std::vector<std::vector<std::byte>>* uploads);

void handle_image_generations(const httplib::Request& req, httplib::Response& resp,
                              const GatewayDeps& deps) {
    const auto observation = observe_request(
        req, resp, deps, "image_generation", false);
    if (!require_json_media_type(req, resp)) return;
    nlohmann::json body;
    try { body = nlohmann::json::parse(req.body); }
    catch (const std::exception& error) { write_error(resp, 400, "invalid_json", error.what()); return; }
    run_image_request(req, resp, deps, observation, std::move(body), nullptr);
}

void run_image_request(const httplib::Request& req, httplib::Response& resp,
                       const GatewayDeps& deps,
                       const RequestObservation& observation,
                       nlohmann::json body,
                       std::vector<std::vector<std::byte>>* uploads) {
    const bool derivative =
        deps.compatibility_profile == CompatibilityProfile::OpenAIDerivative;
    const bool inferdeck_route =
        derivative || uploads != nullptr ||
        req.path.starts_with("/api/inferdeck/v1/media/");
    if (!derivative) {
        static constexpr std::array<std::string_view, 14> supported_fields{
            "model", "prompt", "background", "moderation", "n",
            "output_compression", "output_format", "partial_images",
            "quality", "response_format", "size", "stream", "style", "user",
        };
        if (!body.is_object()) {
            write_error(resp, 400, "invalid_request_error",
                        "request body must be an object");
            return;
        }
        for (const auto& field : body.items()) {
            if (std::find(supported_fields.begin(), supported_fields.end(),
                          field.key()) == supported_fields.end() &&
                !(inferdeck_route && field.key() == "reference_images")) {
                write_error(resp, 400, "unsupported_parameter",
                            "unsupported Images parameter: " +
                                field.key(),
                            field.key());
                return;
            }
        }
        const auto validate_enum =
            [&body, &resp](std::string_view field,
                           const std::unordered_set<std::string>& values) {
            if (!body.contains(field) || body[field].is_null()) return true;
            if (!body[field].is_string() ||
                !values.contains(body[field].get<std::string>())) {
                write_error(resp, 400, "invalid_image_request",
                            std::string(field) + " has an invalid value",
                            std::string(field));
                return false;
            }
            return true;
        };
        if (!validate_enum("background", {"transparent", "opaque", "auto"}) ||
            !validate_enum("moderation", {"low", "auto"}) ||
            !validate_enum("output_format", {"png", "jpeg", "webp"}) ||
            !validate_enum("quality", {"standard", "hd", "low", "medium", "high", "auto"}) ||
            !validate_enum("response_format", {"url", "b64_json"}) ||
            !validate_enum("style", {"vivid", "natural"})) return;
        const auto require_native_default =
            [&body, &resp](std::string_view field, std::string_view value) {
            if (!body.contains(field) || body[field].is_null() ||
                (body[field].is_string() &&
                 body[field].get<std::string>() == value)) return true;
            write_error(resp, 400, "unsupported_capability",
                        "native image model does not support the requested " +
                            std::string(field), std::string(field));
            return false;
        };
        if (!require_native_default("background", "auto") ||
            !require_native_default("moderation", "auto") ||
            !require_native_default("output_format", "png") ||
            !require_native_default("quality", "auto") ||
            !require_native_default("response_format", "b64_json")) return;
        if (body.contains("style") && !body["style"].is_null()) {
            write_error(resp, 400, "unsupported_capability",
                        "style is not supported by the native image runtime",
                        "style");
            return;
        }
        if (body.contains("output_compression") &&
            !body["output_compression"].is_null()) {
            if (!body["output_compression"].is_number_integer() ||
                body["output_compression"].get<int>() < 0 ||
                body["output_compression"].get<int>() > 100) {
                write_error(resp, 400, "invalid_image_request",
                            "output_compression must be between 0 and 100",
                            "output_compression");
                return;
            }
            write_error(resp, 400, "unsupported_capability",
                        "output_compression is not supported for PNG output",
                        "output_compression");
            return;
        }
        if (body.contains("stream") && !body["stream"].is_null() &&
            !body["stream"].is_boolean()) {
            write_error(resp, 400, "invalid_image_request",
                        "stream must be a boolean", "stream");
            return;
        }
        if (body.contains("stream") && body["stream"].is_boolean() &&
            body["stream"].get<bool>()) {
            write_error(resp, 400, "unsupported_capability",
                        "streaming image generation is not supported",
                        "stream");
            return;
        }
        if (body.contains("partial_images") &&
            !body["partial_images"].is_null()) {
            if (!body["partial_images"].is_number_integer() ||
                body["partial_images"].get<int>() < 0 ||
                body["partial_images"].get<int>() > 3) {
                write_error(resp, 400, "invalid_image_request",
                            "partial_images must be between 0 and 3",
                            "partial_images");
                return;
            }
            if (body["partial_images"].get<int>() != 0) {
                write_error(resp, 400, "unsupported_capability",
                        "partial_images requires unsupported image streaming",
                        "partial_images");
                return;
            }
        }
        if (body.contains("user") &&
            (!body["user"].is_string() ||
             body["user"].get_ref<const std::string&>().size() > 64)) {
            write_error(resp, 400, "invalid_user",
                        "user must be a string of at most 64 characters",
                        "user");
            return;
        }
    }
    if (!body.is_object()) {
        write_error(resp, 400, "invalid_image_request",
                    "request body must be an object");
        return;
    }
    if (!body.contains("prompt") || !body["prompt"].is_string()) {
        write_error(resp, 400, "invalid_image_request",
                    "prompt must be a string", "prompt");
        return;
    }
    if (body.contains("model") && !body["model"].is_null() &&
        !body["model"].is_string()) {
        write_error(resp, 400, "invalid_image_request",
                    "model must be a string", "model");
        return;
    }
    if (body.contains("n") && !body["n"].is_null() &&
        !body["n"].is_number_integer()) {
        write_error(resp, 400, "invalid_image_request",
                    "n must be an integer", "n");
        return;
    }
    if (body.contains("size") && !body["size"].is_null() &&
        !body["size"].is_string()) {
        write_error(resp, 400, "invalid_image_request",
                    "size must be a string", "size");
        return;
    }
    const std::string model_name =
        body.contains("model") && !body["model"].is_null()
            ? body["model"].get<std::string>()
            : media_default_model(deps, "image");
    model::ImageGenerationRequest request;
    request.prompt = body["prompt"].get<std::string>();
    request.negative_prompt = body.value("negative_prompt", "");
    request.count = body.contains("n") && !body["n"].is_null()
        ? body["n"].get<int>() : 1;
    request.seed = body.value("seed", std::int64_t{-1});
    request.steps = body.value("steps", 0);
    request.guidance_scale = body.value("guidance_scale", -1.0f);
    if (uploads != nullptr) {
        request.reference_images = std::move(*uploads);
    } else if (body.contains("reference_images") && !body["reference_images"].is_null()) {
        const auto& references = body["reference_images"];
        if (!inferdeck_route || !references.is_array() || references.size() > 4) {
            write_error(resp, 400, "invalid_image_request",
                        "reference_images must be an array of at most 4 base64 data:image URLs",
                        "reference_images");
            return;
        }
        for (const auto& reference : references) {
            auto image = reference.is_string()
                ? parse_data_image_url(reference.get<std::string>())
                : foundation::Err<inference::ImageContent>(
                      foundation::ErrorCode::InvalidArgument,
                      "reference_images entries must be strings");
            if (!image) {
                write_error(resp, 400, "invalid_image_request",
                            image.error().message, "reference_images");
                return;
            }
            const auto probe = model::probe_image(image->bytes);
            if (!probe || !model::reference_image_within_budget(*probe)) {
                write_error(resp, 400, "invalid_image_request",
                            "reference image must be a PNG, JPEG, or BMP within 8192 pixels per side and 16 megapixels",
                            "reference_images");
                return;
            }
            request.reference_images.push_back(std::move(image->bytes));
        }
    }
    const std::string size =
        body.contains("size") && !body["size"].is_null()
            ? body["size"].get<std::string>() : "1024x1024";
    char trailing = '\0';
    if (std::sscanf(size.c_str(), "%dx%d%c", &request.width, &request.height, &trailing) != 2 ||
        model_name.empty() || request.prompt.empty() || request.prompt.size() > 32000 ||
        request.negative_prompt.size() > 32768 || request.count < 1 || request.count > 10 ||
        request.width < 256 || request.height < 256 || request.width > 2048 || request.height > 2048 ||
        request.width % 64 != 0 || request.height % 64 != 0 || request.steps < 0 || request.steps > 200 ||
        (body.contains("steps") && request.steps < 1) ||
        !std::isfinite(request.guidance_scale) || request.guidance_scale > 50.0f ||
        (body.contains("guidance_scale") && request.guidance_scale < 0.0f)) {
        write_error(resp, 400, "invalid_image_request", "invalid model, prompt, size, count, seed, steps, or guidance scale");
        return;
    }
    const auto resolved_model = resolve_model_name(deps, model_name);
    if (!resolved_model) {
        write_error(resp, 404, "model_not_found", resolved_model.error().message);
        return;
    }
    const auto info = deps.coordinator.registry().get_info_result(resolved_model->resolved);
    if (!info || !info->supports("image_generation")) {
        write_error(resp, 400, "unsupported_image_model",
                    "model does not support image generation", "model");
        return;
    }
    if (!request.reference_images.empty() && !info->supports("image_editing")) {
        write_error(resp, 400, "unsupported_image_model",
                    "model does not support image editing", "model");
        return;
    }
    auto job = begin_job(
        model_name, "image", request.prompt,
        nlohmann::json{
            {"size", size},
            {"count", request.count},
            {"seed", request.seed},
            {"steps", request.steps},
            {"guidance_scale", request.guidance_scale},
            {"reference_images", request.reference_images.size()},
        });
    if (derivative ||
        req.path.starts_with("/api/inferdeck/v1/media/")) {
        resp.set_header("X-InferDeck-Job-Id", std::to_string(job->id));
    }
    const std::string& runtime_model = resolved_model->resolved;
    auto slot = acquire_media_slot(req, deps, runtime_model, job);
    if (!slot) {
        const int status = status_for(slot.error().code);
        const int internal_status = internal_status_for(slot.error().code);
        if (!write_if_offloaded(resp, deps, runtime_model)) {
            write_error(resp, status, "image_admission_failed", slot.error().message);
        }
        record_media(deps, model_name, 0, internal_status, -1,
                     0.0, 0, observation);
        finish_job(
            job, internal_status == 499 ? "cancelled" : "failed",
            slot.error().message);
        return;
    }
    SlotGuard guard{&deps.coordinator, runtime_model, *slot};
    auto result = deps.coordinator.generate_images(runtime_model, *slot, request,
        [&req, &deps, &model_name, job](int progress) {
            if (update_job(job, progress) && deps.events) deps.events->publish("progress", nlohmann::json{{"id", job->id}, {"model", model_name}, {"modality", "image"}, {"progress", progress}}.dump());
            return !req.is_connection_closed() && !job->cancelled->load();
        });
    if (!result) {
        const bool cancelled = job->cancelled->load() ||
            result.error().code == foundation::ErrorCode::Cancelled;
        const int status = cancelled ? 408 : status_for(result.error().code);
        const int internal_status = cancelled ? 499 : status;
        write_error(resp, status, "image_generation_failed", result.error().message);
        record_media(deps, model_name, 0, internal_status, *slot,
                     0.0, 0, observation);
        finish_job(
            job, cancelled ? "cancelled" : "failed",
            result.error().message);
        return;
    }
    std::vector<PendingMediaOutput> history_outputs;
    history_outputs.reserve(result->png_images.size());
    for (const auto& image : result->png_images) {
        history_outputs.push_back(
            PendingMediaOutput{"image/png", ".png", &image});
    }
    const foundation::Result<void> stored =
        store_job_outputs(job, history_outputs);
    if (!stored) {
        foundation::LOG_WARN(
            "media_output_store_failed", "job_id={} error={}",
            job->id, stored.error().message);
    }
    nlohmann::json data = nlohmann::json::array();
    for (const auto& image : result->png_images) data.push_back({{"b64_json", base64(image)}});
    write_json(resp, 200, {{"created", std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count()},
                           {"output_format", "png"},
                           {"data", std::move(data)}});
    auto completed_observation = observation;
    completed_observation.output_image_count =
        static_cast<int>(result->png_images.size());
    record_media(deps, model_name, result->duration_ms, 200, *slot,
                 0.0, 0, completed_observation);
    finish_job(job, "completed");
}

void handle_image_edits(const httplib::Request& req, httplib::Response& resp,
                        const GatewayDeps& deps) {
    const auto observation = observe_request(
        req, resp, deps, "image_generation", false);
    if (!req.is_multipart_form_data()) {
        write_error(resp, 400, "invalid_image_request",
                    "multipart/form-data body is required");
        return;
    }
    constexpr std::size_t max_upload_bytes = 16U * 1024U * 1024U;
    constexpr std::size_t max_image_bytes = 12U * 1024U * 1024U;
    std::size_t total = 0;
    for (const auto& [_, field] : req.form.fields) total += field.content.size();
    for (const auto& [_, file] : req.form.files) total += file.content.size();
    if (total > max_upload_bytes) {
        write_error(resp, 413, "request_too_large",
                    "multipart body exceeds 16 MiB");
        return;
    }
    const auto bad = [&resp](std::string_view message, const std::string& param) {
        write_error(resp, 400, "invalid_image_request", std::string(message), param);
    };
    const auto number = [](const std::string& text, auto& out) {
        const char* last = text.data() + text.size();
#ifndef __cpp_lib_to_chars
        // Apple's libc++ parses only integers with from_chars.
        if constexpr (std::is_floating_point_v<std::remove_reference_t<decltype(out)>>) {
            if (text.find_first_not_of("0123456789.eE-") != std::string::npos) return false;
            char* end = nullptr;
            out = std::strtof(text.c_str(), &end);
            return !text.empty() && end == last;
        } else
#endif
        {
            const auto [end, error] = std::from_chars(text.data(), last, out);
            return !text.empty() && error == std::errc{} && end == last;
        }
    };
    nlohmann::json body = nlohmann::json::object();
    for (const auto& [name, field] : req.form.fields) {
        if (req.form.get_field_count(name) != 1) {
            bad(name + " must be supplied exactly once", name);
            return;
        }
        const std::string& text = field.content;
        if (name == "image" || name == "image[]") {
            bad(name + " must be a file upload", name);
            return;
        }
        if (name == "mask") {
            write_error(resp, 400, "unsupported_capability",
                        "mask is not supported by the native image runtime", name);
            return;
        }
        if (name == "reference_images") {
            write_error(resp, 400, "unsupported_parameter",
                        "unsupported Images parameter: " + name, name);
            return;
        }
        if (name == "input_fidelity") {
            if (text == "high") {
                write_error(resp, 400, "unsupported_capability",
                            "input_fidelity high is not supported by the native image runtime",
                            name);
                return;
            }
            if (!text.empty() && text != "low") {
                bad("input_fidelity must be low or high", name);
                return;
            }
            continue;
        }
        if (name == "n" || name == "output_compression" || name == "partial_images" ||
            name == "steps") {
            int value = 0;
            if (!number(text, value)) { bad(name + " must be an integer", name); return; }
            body[name] = value;
        } else if (name == "seed") {
            std::int64_t value = 0;
            if (!number(text, value)) { bad(name + " must be an integer", name); return; }
            body[name] = value;
        } else if (name == "guidance_scale") {
            float value = 0.0f;
            if (!number(text, value)) { bad(name + " must be a number", name); return; }
            body[name] = value;
        } else if (name == "stream") {
            if (text != "true" && text != "false") { bad("stream must be a boolean", name); return; }
            body[name] = text == "true";
        } else {
            body[name] = text;
        }
    }
    std::vector<std::vector<std::byte>> uploads;
    for (const auto& [name, file] : req.form.files) {
        if (name == "mask") {
            write_error(resp, 400, "unsupported_capability",
                        "mask is not supported by the native image runtime", name);
            return;
        }
        if (name != "image" && name != "image[]") {
            write_error(resp, 400, "unsupported_parameter",
                        "unsupported Images parameter: " + name, name);
            return;
        }
        if (file.content.empty() || file.content.size() > max_image_bytes) {
            bad("image must be between 1 byte and 12 MiB", name);
            return;
        }
        const auto* first = reinterpret_cast<const std::byte*>(file.content.data());
        std::vector<std::byte> bytes(first, first + file.content.size());
        const auto probe = model::probe_image(bytes);
        if (!probe) {
            bad("image must be a PNG, JPEG, or BMP file", name);
            return;
        }
        if (!model::reference_image_within_budget(*probe)) {
            bad("image exceeds 8192 pixels per side or 16 megapixels", name);
            return;
        }
        uploads.push_back(std::move(bytes));
    }
    if (uploads.empty() || uploads.size() > 4) {
        bad("between 1 and 4 image files are required", "image");
        return;
    }
    run_image_request(req, resp, deps, observation, std::move(body), &uploads);
}
