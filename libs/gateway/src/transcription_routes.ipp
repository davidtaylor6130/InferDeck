bool has_transcribed_text(const std::string& text) {
    return std::any_of(text.begin(), text.end(), [](unsigned char character) {
        return (character >= '0' && character <= '9') ||
               (character >= 'A' && character <= 'Z') ||
               (character >= 'a' && character <= 'z') || character >= 0x80;
    });
}

void handle_audio_transcriptions(const httplib::Request& req, httplib::Response& resp,
                                 const GatewayDeps& deps) {
    const auto observation = observe_request(
        req, resp, deps, "audio_transcription", false);
    if (!req.is_multipart_form_data() || !req.form.has_file("file") || !req.form.has_field("model")) {
        write_error(resp, 400, "invalid_transcription_request",
                    "multipart file and model fields are required",
                    !req.form.has_file("file") ? "file" : "model");
        return;
    }
    const auto& file = req.form.files.find("file")->second;
    if (file.content.empty() || file.content.size() > deps.transcription_max_body_bytes) {
        write_error(resp, 400, "invalid_audio",
                    "audio must be between 1 byte and " +
                        std::to_string(deps.transcription_max_body_bytes >> 20) + " MB",
                    "file");
        return;
    }
    if (req.form.get_file_count("file") != 1 ||
        req.form.get_field_count("model") != 1) {
        write_error(resp, 400, "invalid_transcription_request",
                    "file and model must each be supplied exactly once",
                    req.form.get_file_count("file") != 1 ? "file" : "model");
        return;
    }
    static const std::unordered_set<std::string> strict_fields{
        "model", "chunking_strategy", "include", "include[]", "keywords",
        "keywords[]", "known_speaker_names", "known_speaker_names[]",
        "known_speaker_references", "known_speaker_references[]", "language",
        "languages", "languages[]", "prompt", "response_format", "stream",
        "temperature", "timestamp_granularities", "timestamp_granularities[]",
    };
    if (deps.compatibility_profile != CompatibilityProfile::OpenAIDerivative) {
        for (const auto& [name, _] : req.form.fields) {
            if (!strict_fields.contains(name)) {
                write_error(resp, 400, "unsupported_parameter",
                            "unsupported transcription parameter: " + name,
                            name);
                return;
            }
        }
        for (const auto& [name, _] : req.form.files) {
            if (name != "file") {
                write_error(resp, 400, "unsupported_parameter",
                            "unsupported transcription file parameter: " + name,
                            name);
                return;
            }
        }
    }
    const std::string model_name = req.form.get_field("model");
    if (model_name.empty()) {
        write_error(resp, 400, "invalid_transcription_request",
                    "model must not be empty", "model");
        return;
    }
    const auto single_field = [&req, &resp](const std::string& name) {
        if (req.form.get_field_count(name) > 1) {
            write_error(resp, 400, "invalid_transcription_request",
                        name + " must be supplied at most once", name);
            return false;
        }
        return true;
    };
    for (const auto& name : {"language", "prompt", "response_format", "stream",
                             "temperature", "chunking_strategy"}) {
        if (!single_field(name)) return;
    }
    const std::string format = req.form.has_field("response_format") ? req.form.get_field("response_format") : "json";
    if (format != "json" && format != "text" && format != "verbose_json" &&
        format != "srt" && format != "vtt" && format != "diarized_json") {
        write_error(resp, 400, "unsupported_response_format",
                    "response_format must be json, text, verbose_json, srt, or vtt",
                    "response_format");
        return;
    }
    std::string capability_field;
    std::string capability;
    const auto require_capability = [&](std::string field,
                                        std::string description) {
        if (capability_field.empty()) {
            capability_field = std::move(field);
            capability = std::move(description);
        }
    };
    if (format == "diarized_json")
        require_capability("response_format", "speaker diarization");
    if (req.form.has_field("stream")) {
        const auto stream = req.form.get_field("stream");
        if (stream != "true" && stream != "false") {
            write_error(resp, 400, "invalid_transcription_request",
                        "stream must be true or false", "stream");
            return;
        }
        if (stream == "true") {
            require_capability("stream", "streaming transcription");
        }
    }
    for (const auto& name : {"chunking_strategy", "include", "include[]",
                             "keywords", "keywords[]", "known_speaker_names",
                             "known_speaker_names[]", "known_speaker_references",
                             "known_speaker_references[]", "languages",
                             "languages[]"}) {
        if (req.form.has_field(name)) {
            require_capability(name, std::string{name} + " transcription");
        }
    }
    std::vector<std::string> granularities =
        req.form.get_fields("timestamp_granularities[]");
    const auto plain_granularities =
        req.form.get_fields("timestamp_granularities");
    granularities.insert(granularities.end(), plain_granularities.begin(),
                         plain_granularities.end());
    if (!granularities.empty()) {
        if (format != "verbose_json") {
            write_error(resp, 400, "invalid_transcription_request",
                        "timestamp_granularities requires verbose_json",
                        "timestamp_granularities");
            return;
        }
        for (const auto& granularity : granularities) {
            if (granularity != "word" && granularity != "segment") {
                write_error(resp, 400, "invalid_transcription_request",
                            "timestamp granularities must be word or segment",
                            "timestamp_granularities");
                return;
            }
            if (granularity == "word") {
                require_capability("timestamp_granularities",
                                   "word-level transcription timestamps");
            }
        }
    }
    auto parameters = apply_transcription_parameters(
        model::TranscriptionRequest{}, req.form);
    if (!parameters) {
        write_error(resp, 400, "invalid_transcription_request",
                    parameters.error().message);
        return;
    }
    const auto resolved_model = resolve_model_name(deps, model_name);
    if (!resolved_model) {
        write_error(resp, 404, "model_not_found", resolved_model.error().message);
        return;
    }
    const std::string& runtime_model = resolved_model->resolved;
    const auto info =
        deps.coordinator.registry().get_info_result(runtime_model);
    if (!info || !info->supports("audio_transcription")) {
        write_error(resp, 400, "unsupported_capability",
                    "model does not support audio transcription: " +
                        runtime_model);
        return;
    }
    if (!capability_field.empty()) {
        write_error(resp, 400, "unsupported_capability",
                    "model '" + runtime_model + "' does not support " +
                        capability,
                    capability_field);
        return;
    }
    VoiceSessionGuard voice_session(req, deps);
    auto job = begin_job(model_name, "audio_transcription");
    if (deps.compatibility_profile == CompatibilityProfile::OpenAIDerivative) {
        resp.set_header("X-InferDeck-Job-Id", std::to_string(job->id));
    }
    const std::chrono::milliseconds admission_timeout{deps.speech_admission_timeout_ms};
    auto decode_permit = acquire_decode_permit(req, job, admission_timeout);
    if (!decode_permit) {
        const int status = status_for(decode_permit.error().code);
        const int internal_status = internal_status_for(decode_permit.error().code);
        write_error(resp, status, "transcription_admission_failed",
                    decode_permit.error().message);
        record_media(deps, model_name, 0, internal_status, -1,
                     0.0, 0, observation);
        finish_job(job, internal_status == 499 ? "cancelled" : "failed");
        return;
    }
    auto decoded = decode_audio(file.content);
    decode_permit->release();
    if (!decoded) {
        foundation::LOG_WARN("transcription_decode_failed", "model={} bytes={} reason={}",
                             model_name, file.content.size(), decoded.error().message);
        write_error(resp, 400, "invalid_audio", decoded.error().message);
        record_media(deps, model_name, 0, 400, -1, 0.0, 0, observation);
        finish_job(job, "failed");
        return;
    }
    DecodedBudget decoded_budget(decoded->pcm.size() * sizeof(float),
                                 deps.transcription_decoded_budget_bytes);
    if (!decoded_budget.admitted()) {
        resp.set_header("Retry-After", "5");
        write_error(resp, 503, "transcription_busy",
                    "too much decoded audio is pending; retry shortly");
        record_media(deps, model_name, 0, 503, -1, 0.0, 0, observation);
        finish_job(job, "failed");
        return;
    }
    decoded->language = std::move(parameters->language);
    decoded->prompt = std::move(parameters->prompt);
    decoded->temperature = parameters->temperature;
    const double input_audio_seconds =
        static_cast<double>(decoded->pcm.size()) /
        static_cast<double>(decoded->sample_rate);
    const float peak = std::accumulate(
        decoded->pcm.begin(), decoded->pcm.end(), 0.0f,
        [](float maximum, float sample) {
            return std::max(maximum, std::abs(sample));
        });
    if (peak < 0.0001f) {
        foundation::LOG_WARN("transcription_no_audio",
                             "model={} duration_seconds={} peak={}",
                             model_name, input_audio_seconds, peak);
        write_error(resp, 422, "no_speech_detected",
                    "No audible speech detected. Check microphone input and try again.",
                    "file");
        record_media(deps, model_name, 0, 422, -1,
                     input_audio_seconds, 0, observation);
        finish_job(job, "failed");
        return;
    }
    const std::function<bool(int)> report = [&req, &deps, &model_name, job](int progress) {
        if (update_job(job, progress) && deps.events) deps.events->publish("progress", nlohmann::json{{"id", job->id}, {"model", model_name}, {"modality", "audio_transcription"}, {"progress", progress}}.dump());
        return !req.is_connection_closed() && !job->cancelled->load();
    };
    int last_slot = -1;
    int chunks_started = 0;
    bool admission_failed = false;
    auto result = transcribe_in_chunks(*decoded, 60, report,
        [&](const model::TranscriptionRequest& chunk, const std::function<bool(int)>& chunk_progress)
            -> foundation::Result<model::TranscriptionResult> {
            const bool later_chunk = chunks_started++ > 0;
            auto slot = acquire_media_slot(
                req, deps, runtime_model, job,
                later_chunk ? std::chrono::milliseconds{std::chrono::minutes{10}} : admission_timeout,
                "stt", later_chunk);
            if (!slot) {
                admission_failed = true;
                return foundation::Err<model::TranscriptionResult>(slot.error().code, slot.error().message);
            }
            last_slot = *slot;
            SlotGuard guard{&deps.coordinator, runtime_model, *slot};
            return deps.coordinator.transcribe(runtime_model, *slot, chunk, chunk_progress);
        });
    if (!result) {
        const bool cancelled = job->cancelled->load() ||
            result.error().code == foundation::ErrorCode::Cancelled;
        const int status = cancelled ? 408 : status_for(result.error().code);
        if (!admission_failed || !write_if_offloaded(resp, deps, runtime_model)) {
            write_error(resp, status,
                        admission_failed ? "transcription_admission_failed" : "transcription_failed",
                        result.error().message);
        }
        record_media(deps, model_name, 0, cancelled ? 499 : status, last_slot,
                     input_audio_seconds, 0, observation);
        finish_job(job, cancelled ? "cancelled" : "failed");
        return;
    }
    if (!has_transcribed_text(result->text)) {
        foundation::LOG_WARN("transcription_no_words",
                             "model={} duration_seconds={} peak={} output_bytes={}",
                             model_name, input_audio_seconds, peak,
                             result->text.size());
        write_error(resp, 422, "no_speech_detected",
                    "No intelligible speech detected. Check microphone input and try again.",
                    "file");
        record_media(deps, model_name, result->inference_ms, 422, last_slot,
                     input_audio_seconds, 0, observation);
        finish_job(job, "failed");
        return;
    }
    if (format == "text") {
        resp.status = 200;
        resp.set_content(result->text, "text/plain; charset=utf-8");
    } else if (format == "verbose_json") {
        write_json(resp, 200, verbose_transcription(*result, decoded->temperature));
    } else if (format == "srt") {
        resp.status = 200;
        resp.set_content(subtitles(*result, false), "application/x-subrip; charset=utf-8");
    } else if (format == "vtt") {
        resp.status = 200;
        resp.set_content(subtitles(*result, true), "text/vtt; charset=utf-8");
    } else {
        write_json(resp, 200, {{"text", result->text}});
    }
    record_media(deps, model_name, result->inference_ms, 200, last_slot,
                 input_audio_seconds, 0, observation);
    finish_job(job, "completed");
    voice_session.refresh_and_keep();
}
