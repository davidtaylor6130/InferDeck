    // Stored voices for zonos3 cloning. These are control-plane routes; see docs/zonos3.md.
    const auto voice_directories = [](model::BackendCoordinator& coordinator) {
        std::set<std::filesystem::path> directories;
        for (const std::string& name : coordinator.registry().list()) {
            const auto info = coordinator.registry().get_info_result(name);
            if (!info || info->runtime != "zonos3") continue;
            const auto found = info->artifacts.find("voices");
            if (found != info->artifacts.end() && !found->second.empty()) directories.insert(found->second);
        }
        return directories;
    };
    const auto voice_json = [](const nlohmann::json& voice) {
        return nlohmann::json{{"id", voice.at("id")}, {"object", "audio.voice"}, {"type", "audio_sample"},
                              {"name", voice.at("name")}, {"created_at", voice.at("created_at")}};
    };
    const auto stored_voice_ids = [](const std::filesystem::path& directory) {
        std::vector<std::string> ids;
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
            if (entry.path().extension() != ".json") continue;
            std::string id = entry.path().stem().string();
            if (foundation::is_voice_id(id)) ids.push_back(std::move(id));
        }
        return ids;
    };

    server.Post(R"(^/api/inferdeck/v1/voices$)", wrap([deps, stored_voice_ids, voice_json](
            const httplib::Request& req, httplib::Response& resp) {
        static constexpr std::string_view consent_statement =
            "I own this voice or have its owner's permission to create a synthetic copy of it.";
        constexpr std::size_t max_file_bytes = 10ULL * 1024ULL * 1024ULL;
        constexpr std::size_t sample_rate = 16000;
        constexpr std::size_t max_voices = 100;
        const auto reject = [&resp](const std::string& message, const std::string& param) {
            write_error(resp, 400, "invalid_voice_request", message, param);
        };
        if (!req.is_multipart_form_data()) return reject("request must be multipart/form-data", "audio_sample");
        for (const auto& [field, _] : req.form.fields) {
            if (field != "model" && field != "name" && field != "consent") {
                return reject("unsupported voice parameter: " + field, field);
            }
        }
        for (const auto& [field, _] : req.form.files) {
            if (field != "audio_sample") return reject("unsupported voice file parameter: " + field, field);
        }
        for (const std::string field : {"model", "name", "consent"}) {
            if (req.form.get_field_count(field) != 1) {
                return reject(field + " must be supplied exactly once", field);
            }
        }
        if (req.form.get_file_count("audio_sample") != 1) {
            return reject("audio_sample must be supplied exactly once", "audio_sample");
        }
        if (req.form.get_field("consent") != consent_statement) {
            return reject("consent must be exactly: " + std::string(consent_statement), "consent");
        }
        const std::string name = req.form.get_field("name");
        std::size_t characters = 0;
        bool printable = true;
        for (std::size_t index = 0; index < name.size(); ++index) {
            const auto byte = static_cast<unsigned char>(name[index]);
            const bool c1_control = byte == 0xc2 && index + 1 < name.size() &&
                                    static_cast<unsigned char>(name[index + 1]) < 0xa0;
            if (byte < 0x20 || byte == 0x7f || c1_control) printable = false;
            if ((byte & 0xc0) != 0x80) ++characters;
        }
        try {
            (void)nlohmann::json(name).dump();
        } catch (const nlohmann::json::type_error&) {
            printable = false;
        }
        if (!printable || characters < 1 || characters > 256) {
            return reject("name must be 1 to 256 characters without control characters", "name");
        }
        auto& registry = deps.gw.coordinator.registry();
        const auto resolved = registry.resolve(req.form.get_field("model"));
        const auto info = registry.get_info_result(resolved ? *resolved : req.form.get_field("model"));
        if (!info) {
            write_error(resp, 404, "model_not_found", "model was not found", "model");
            return;
        }
        const auto encoder = info->artifacts.find("speaker_encoder");
        const auto voices = info->artifacts.find("voices");
        if (info->runtime != "zonos3" || encoder == info->artifacts.end() || encoder->second.empty() ||
            voices == info->artifacts.end() || voices->second.empty()) {
            write_error(resp, 400, "unsupported_capability", "model does not support voice cloning", "model");
            return;
        }
        const auto& file = req.form.files.find("audio_sample")->second;
        if (file.content.empty() || file.content.size() > max_file_bytes) {
            return reject("audio_sample must be between 1 byte and 10 MB", "audio_sample");
        }
        const auto audio = decode_compressed_audio(file.content, 60);
        if (!audio) return reject(audio.error().message, "audio_sample");
        if (audio->pcm.size() < 5 * sample_rate) {
            return reject("audio_sample must be at least 5 seconds long", "audio_sample");
        }
        double energy = 0.0;
        for (const float sample : audio->pcm) energy += static_cast<double>(sample) * sample;
        if (std::sqrt(energy / static_cast<double>(audio->pcm.size())) < 0.001) {
            return reject("audio_sample is silent or nearly silent", "audio_sample");
        }

        static std::mutex store_mutex;
        std::lock_guard lock(store_mutex);
        const std::filesystem::path directory = voices->second;
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            write_error(resp, 500, "voice_store_failed", "voice directory is unavailable");
            return;
        }
        if (stored_voice_ids(directory).size() >= max_voices) {
            write_error(resp, 409, "voice_limit_reached", "delete a voice before adding another");
            return;
        }
        std::vector<int> samples;
        samples.reserve(audio->pcm.size());
        for (const float sample : audio->pcm) {
            samples.push_back(static_cast<int>(std::lround(std::clamp(sample, -1.0f, 1.0f) * 32767.0f)));
        }
        const auto encoded = model::invoke_provider_operation(
            "zonos3", "embed_speaker",
            nlohmann::json{{"encoder", encoder->second}, {"samples", std::move(samples)}}.dump());
        if (!encoded) {
            const int status = encoded.error().code == foundation::ErrorCode::InvalidArgument ? 400 :
                               encoded.error().code == foundation::ErrorCode::Unavailable ? 503 : 500;
            write_error(resp, status, "voice_encoding_failed", encoded.error().message);
            return;
        }
        const auto reply = nlohmann::json::parse(*encoded, nullptr, false);
        const auto identifier = random_hex(16);
        if (!reply.is_object() || !reply.contains("row") || !reply["row"].is_array() ||
            reply["row"].size() != foundation::kVoiceRowSize || !identifier) {
            write_error(resp, 500, "voice_encoding_failed", "voice could not be created");
            return;
        }
        const std::string id = "voice_" + *identifier;
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const nlohmann::json record{
            {"id", id}, {"name", name}, {"created_at", now},
            {"consent", {{"statement", consent_statement}, {"accepted_at", now}}},
            {"row", reply["row"]}};
        const std::filesystem::path target = directory / (id + ".json");
        const std::filesystem::path temporary = directory / (id + ".json.tmp");
        std::ofstream output(temporary, std::ios::binary);
        output << record.dump();
        output.close();
        if (output) std::filesystem::rename(temporary, target, error);
        if (!output || error || !foundation::read_voice_row(directory, id)) {
            std::filesystem::remove(temporary, error);
            std::filesystem::remove(target, error);
            write_error(resp, 500, "voice_store_failed", "voice could not be saved");
            return;
        }
        foundation::LOG_INFO("voice_created", "id={}", id);
        write_json(resp, 201, voice_json(record));
    }));

    server.Get(R"(^/api/inferdeck/v1/voices$)", wrap([deps, voice_directories, stored_voice_ids, voice_json](
            const httplib::Request&, httplib::Response& resp) {
        nlohmann::json voices = nlohmann::json::array();
        for (const std::filesystem::path& directory : voice_directories(deps.gw.coordinator)) {
            for (const std::string& id : stored_voice_ids(directory)) {
                const auto voice = foundation::read_voice_file(directory, id);
                if (voice) voices.push_back(voice_json(*voice));
            }
        }
        const auto artifact = [](const model::ModelInfo& info, const char* key) {
            const auto found = info.artifacts.find(key);
            return found == info.artifacts.end() ? std::string{} : found->second;
        };
        nlohmann::json models = nlohmann::json::array();
        for (const std::string& name : deps.gw.coordinator.registry().list()) {
            const auto info = deps.gw.coordinator.registry().get_info_result(name);
            if (!info || info->runtime != "zonos3") continue;
            models.push_back({{"name", name}, {"voice", artifact(*info, "voice")},
                              {"cloning", !artifact(*info, "speaker_encoder").empty() && !artifact(*info, "voices").empty()}});
        }
        write_json(resp, 200, {{"object", "list"}, {"data", std::move(voices)}, {"models", std::move(models)}});
    }));

    server.Delete(R"(^/api/inferdeck/v1/voices/([^/]+)$)", wrap([deps, voice_directories](
            const httplib::Request& req, httplib::Response& resp) {
        const std::string id = req.matches[1].str();
        if (foundation::is_voice_id(id)) {
            for (const std::filesystem::path& directory : voice_directories(deps.gw.coordinator)) {
                std::error_code error;
                const bool removed = std::filesystem::remove(directory / (id + ".json"), error);
                if (error) {
                    write_error(resp, 500, "voice_store_failed", "voice could not be deleted");
                    return;
                }
                if (removed) {
                    foundation::LOG_INFO("voice_deleted", "id={}", id);
                    write_json(resp, 200, {{"id", id}, {"object", "audio.voice"}, {"deleted", true}});
                    return;
                }
            }
        }
        write_error(resp, 404, "voice_not_found", "voice was not found");
    }));
