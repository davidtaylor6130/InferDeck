    server.Get(R"(^/api/inferdeck/v1/model-store/search$)", wrap([deps](const httplib::Request& req,
                                                            httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        const std::string query = req.has_param("q") ? req.get_param_value("q") : "";
        const std::string runtime = req.has_param("runtime") ? req.get_param_value("runtime") : "";
        const std::string modality = req.has_param("modality") ? req.get_param_value("modality") : "";
        const std::string sort = req.has_param("sort") ? req.get_param_value("sort") : "trending";
        bool include_gated = false;
        if (req.has_param("includeGated")) {
            const std::string value = req.get_param_value("includeGated");
            if (value != "true" && value != "false") {
                write_error(resp, 400, "invalid_model_search",
                            "includeGated must be true or false");
                return;
            }
            include_gated = value == "true";
        }
        int limit = 20;
        if (req.has_param("limit")) {
            try {
                limit = std::clamp(std::stoi(req.get_param_value("limit")), 1, 100);
            } catch (...) {
                write_error(resp, 400, "invalid_model_search", "limit must be an integer");
                return;
            }
        }
        auto result = deps.model_store->search(
            query, runtime, modality, limit, sort, include_gated);
        if (!result) {
            write_error(resp, result.error().code == foundation::ErrorCode::InvalidArgument ? 400 : 502,
                        "model_search_failed", result.error().message);
            return;
        }
        write_json(resp, 200, {{"models", std::move(*result)}});
    }));
    server.Get(R"(^/api/inferdeck/v1/model-store/inspect$)", wrap([deps](const httplib::Request& req,
                                                             httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        const std::string repo = req.has_param("repo") ? req.get_param_value("repo") : "";
        auto result = deps.model_store->inspect(repo);
        if (!result) {
            const int status = result.error().code == foundation::ErrorCode::InvalidArgument ? 400 :
                               result.error().code == foundation::ErrorCode::NotFound ? 404 : 502;
            write_error(resp, status, "model_inspect_failed", result.error().message);
            return;
        }
        write_json(resp, 200, std::move(*result));
    }));
    server.Get(R"(^/api/inferdeck/v1/model-store/bundles$)", wrap([deps](const httplib::Request&,
                                                             httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        auto result = deps.model_store->bundles();
        if (!result) {
            LOG_WARN("model_bundles_invalid", "error={}", result.error().message);
            write_error(resp, 500, "model_bundles_invalid", result.error().message);
            return;
        }
        write_json(resp, 200, {{"bundles", std::move(*result)}});
    }));

    server.Get(R"(^/api/inferdeck/v1/model-store/downloads$)", wrap([deps](const httplib::Request&,
                                                               httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        nlohmann::json downloads = nlohmann::json::array();
        for (const auto& download : deps.model_store->downloads()) downloads.push_back(to_json(download));
        write_json(resp, 200, {{"downloads", std::move(downloads)},
                               {"installed", deps.model_store->installed()},
                               {"library", deps.model_store->library()}});
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/downloads$)", wrap([deps](const httplib::Request& req,
                                                                httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        try {
            const auto body = nlohmann::json::parse(req.body);
            auto result = body.contains("bundle")
                ? deps.model_store->install_bundle(body.value("bundle", ""), body.value("modelName", ""))
                : deps.model_store->install(
                      body.value("repo", ""), body.value("filename", ""),
                      body.value("runtime", ""), body.value("modality", ""),
                      body.value("modelName", ""));
            if (!result) {
                const int status = result.error().code == foundation::ErrorCode::AlreadyExists ? 409 : 400;
                write_error(resp, status, "model_install_failed", result.error().message);
                return;
            }
            write_json(resp, 202, {{"id", *result}, {"state", "queued"}});
        } catch (const std::exception& error) {
            write_error(resp, 400, "invalid_model_install", error.what());
        }
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/downloads/([0-9]+)/(cancel|resume)$)",
                wrap([deps](const httplib::Request& req, httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        const auto id = static_cast<std::uint64_t>(std::stoull(req.matches[1].str()));
        auto result = req.matches[2].str() == "cancel" ? deps.model_store->cancel(id) :
                                                        deps.model_store->resume(id);
        if (!result) {
            write_error(resp, result.error().code == foundation::ErrorCode::NotFound ? 404 : 409,
                        "download_control_failed", result.error().message);
            return;
        }
        write_json(resp, 200, {{"ok", true}});
    }));

    const auto default_model_names = [deps] {
        std::unordered_set<std::string> names;
        const auto keep = [&](const std::string& name) {
            const auto resolved = resolve_model_name(deps.gw, name);
            names.insert(resolved ? resolved->resolved : name);
        };
        keep(deps.gw.default_model);
        for (const auto& [_, name] : deps.gw.media_default_models) keep(name);
        return names;
    };

    server.Get(R"(^/api/inferdeck/v1/model-store/storage$)", wrap([deps, default_model_names](
                                                                const httplib::Request&, httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        nlohmann::json body = deps.model_store->storage(default_model_names());
        std::unordered_map<std::string, observability::ModelRecentUsage> usage;
        if (deps.gw.stats_db) {
            const std::int64_t month_ago = std::chrono::duration_cast<std::chrono::milliseconds>(
                (std::chrono::system_clock::now() - std::chrono::days{30}).time_since_epoch()).count();
            for (const auto& row : deps.gw.stats_db->model_usage_since(month_ago)) usage[row.model] = row;
        }
        nlohmann::json& models = body["models"];
        for (nlohmann::json& entry : models) {
            const observability::ModelRecentUsage& row = usage[entry.value("name", "")];
            entry["requests30d"] = row.requests;
            entry["lastUsedUnixMs"] = row.last_used_unix_ms;
        }
        std::sort(models.begin(), models.end(), [](const nlohmann::json& left, const nlohmann::json& right) {
            return std::pair(left.value("requests30d", std::int64_t{0}), left.value("lastUsedUnixMs", std::int64_t{0})) <
                   std::pair(right.value("requests30d", std::int64_t{0}), right.value("lastUsedUnixMs", std::int64_t{0}));
        });
        write_json(resp, 200, std::move(body));
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/nas$)", wrap([deps](const httplib::Request& req,
                                                          httplib::Response& resp) {
        if (!deps.model_store || !deps.config_repository) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        std::string root;
        std::string username;
        std::string password;
        try {
            const auto body = nlohmann::json::parse(req.body);
            root = body.at("root").get<std::string>();
            username = body.value("username", "");
            password = body.value("password", "");
        } catch (const std::exception&) {
            // The parser's message can quote the body, which holds the password.
            write_error(resp, 400, "invalid_nas_folder", "root, username and password must be text");
            return;
        }
        if (password == "__INFERDECK_SECRET__") password = deps.model_store->offload_password();
        if (const std::string reason = deps.model_store->offload_root_change_reason(root); !reason.empty()) {
            write_error(resp, 409, "nas_in_use", reason);
            return;
        }
        if (root.empty()) {
            username.clear();
            password.clear();
        } else {
            if (!std::filesystem::path(root).is_absolute()) {
                write_error(resp, 400, "invalid_nas_folder", "enter a full path, such as \\\\server\\share\\folder");
                return;
            }
            const auto checked = check_nas_folder(root, username, password);
            if (!checked) {
                foundation::LOG_WARN("nas_folder_refused", "root={} reason={}", root, checked.error().message);
                write_error(resp, 409, "nas_unavailable", checked.error().message);
                return;
            }
        }
        const auto snapshot = deps.config_repository->snapshot();
        if (!snapshot) {
            write_error(resp, 500, "config_read_failed", snapshot.error().message);
            return;
        }
        const auto written = deps.config_repository->transact_active(
            snapshot->active_revision,
            [&](const ConfigSnapshot& current) -> foundation::Result<std::string> {
                const std::string& text = current.has_active ? current.active : current.base;
                const YAML::Node document = YAML::Load(text);
                YAML::Node store = document["model_store"] && document["model_store"].IsMap()
                    ? YAML::Clone(document["model_store"]) : YAML::Node(YAML::NodeType::Map);
                store["offload_root"] = root;
                if (username.empty()) store.remove("offload_username");
                else store["offload_username"] = username;
                if (password.empty()) store.remove("offload_password");
                else store["offload_password"] = password;
                YAML::Emitter emitter;
                emitter << store;
                if (!emitter.good()) {
                    return foundation::Err<std::string>(foundation::ErrorCode::ParseError, emitter.GetLastError());
                }
                return foundation::Ok(replace_top_level_yaml_section(text, "model_store", emitter.c_str()));
            },
            [] {}, ConfigRepository::ReloadPolicy::Skip);
        if (!written) {
            write_error(resp, written.error().code == foundation::ErrorCode::AlreadyExists ? 409 : 500,
                        "nas_save_failed", written.error().message);
            return;
        }
        deps.config_repository->mark_applied(snapshot->active_revision, written->revision);
        deps.model_store->set_offload_root(root, username, password);
        foundation::LOG_INFO("nas_folder_set", "root={} user={}", root, username);
        write_json(resp, 200, {{"ok", true}, {"root", root}, {"username", username}});
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/(offload|restore)$)", wrap([deps](
                                                                const httplib::Request& req, httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        const bool offload = req.matches[1].str() == "offload";
        if (offload && maintenance_mode_active(deps.gw)) {
            write_error(resp, 409, "maintenance_mode",
                        "models cannot change during quantization or benchmarking; try again when it finishes");
            return;
        }
        try {
            const auto models = nlohmann::json::parse(req.body).at("models").get<std::vector<std::string>>();
            const auto result = offload ? deps.model_store->offload(models)
                                        : deps.model_store->restore(models);
            if (!result) {
                const auto code = result.error().code;
                write_error(resp, code == foundation::ErrorCode::NotFound ? 404
                                : code == foundation::ErrorCode::InvalidArgument ? 400 : 409,
                            "model_transfer_refused", result.error().message);
                return;
            }
            write_json(resp, 202, {{"id", *result}, {"state", "queued"}});
        } catch (const std::exception& error) {
            write_error(resp, 400, "invalid_model_transfer", error.what());
        }
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/transfers/([0-9]{1,18})/cancel$)",
                wrap([deps](const httplib::Request& req, httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        const auto result = deps.model_store->cancel_transfer(std::stoull(req.matches[1].str()));
        if (!result) {
            write_error(resp, result.error().code == foundation::ErrorCode::NotFound ? 404 : 409,
                        "transfer_control_failed", result.error().message);
            return;
        }
        write_json(resp, 200, {{"ok", true}});
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/(remove|archive)$)", wrap([deps](const httplib::Request& req,
                                                             httplib::Response& resp) {
        if (!deps.model_store) {
            write_error(resp, 503, "model_store_unavailable", "model store is unavailable");
            return;
        }
        if (maintenance_mode_active(deps.gw)) {
            write_error(resp, 409, "maintenance_mode",
                        "models cannot change during quantization or benchmarking; try again when it finishes");
            return;
        }
        try {
            const auto body = nlohmann::json::parse(req.body);
            const std::string name = body.value("model", "");
            if (!deps.model_store->installed().contains(name)) {
                write_error(resp, 404, "model_retire_failed", "model is not installed: " + name);
                return;
            }
            // A store model brought under the configuration must leave it too,
            // or the next start would register an entry whose files are gone.
            // The entry is restored when the store refuses the removal, and the
            // reload waits until the store has accepted it.
            std::function<void()> restore_config;
            if (deps.config_repository) {
                const auto snapshot = deps.config_repository->snapshot();
                if (!snapshot) {
                    write_error(resp, 500, "config_read_failed", snapshot.error().message);
                    return;
                }
                const auto& current = snapshot->has_active ? snapshot->active : snapshot->base;
                const auto stripped = remove_model_registry_entry(current, name);
                if (!stripped && stripped.error().code != foundation::ErrorCode::NotFound) {
                    write_error(resp, 500, "model_retire_failed", stripped.error().message);
                    return;
                }
                if (stripped) {
                    const auto written = deps.config_repository->transact_active(
                        snapshot->active_revision,
                        [&](const ConfigSnapshot&) -> foundation::Result<std::string> { return stripped; },
                        [] {}, ConfigRepository::ReloadPolicy::Skip);
                    if (!written) {
                        write_error(resp, written.error().code == foundation::ErrorCode::AlreadyExists ? 409 : 500,
                                    "model_retire_failed", written.error().message);
                        return;
                    }
                    restore_config = [&deps, revision = written->revision, original = current,
                                      had_active = snapshot->has_active] {
                        const auto restored = had_active
                            ? deps.config_repository->transact_active(
                                  revision,
                                  [&](const ConfigSnapshot&) -> foundation::Result<std::string> {
                                      return foundation::Ok(original);
                                  },
                                  [] {}, ConfigRepository::ReloadPolicy::Skip)
                            : deps.config_repository->reset_active(
                                  revision, ConfigRepository::ReloadPolicy::Skip);
                        if (!restored) {
                            foundation::LOG_ERROR("model_retire_config_restore_failed", "error={}",
                                                  restored.error().message);
                        }
                    };
                }
            }
            auto result = req.matches[1].str() == "archive"
                ? deps.model_store->archive(name)
                : deps.model_store->remove(name);
            if (!result) {
                if (restore_config) restore_config();
                const int status = result.error().code == foundation::ErrorCode::NotFound ? 404 : 409;
                write_error(resp, status, "model_retire_failed", result.error().message);
                return;
            }
            if (restore_config && deps.request_config_reload) {
                const auto reloaded = deps.request_config_reload();
                if (!reloaded) {
                    foundation::LOG_WARN("model_retire_reload_failed", "error={}", reloaded.error().message);
                }
            }
            write_json(resp, 200, {{"ok", true}});
        } catch (const std::exception& error) {
            write_error(resp, 400, "invalid_model_retire", error.what());
        }
    }));

    // Copies a Model Store install into model_registry of the active profile so the
    // Settings dialog can edit it. The configured entry then wins over the store
    // manifest (ModelStore::load_manifest skips names the registry already has).
    server.Post(R"(^/api/inferdeck/v1/model-store/configure$)", wrap([deps](const httplib::Request& req,
                                                               httplib::Response& resp) {
        if (!deps.config_repository || !deps.model_store) {
            write_error(resp, 503, "config_unavailable", "configuration repository is unavailable");
            return;
        }
        if (maintenance_mode_active(deps.gw)) {
            write_error(resp, 409, "maintenance_mode",
                        "models cannot change during quantization or benchmarking; try again when it finishes");
            return;
        }
        try {
            const auto body = nlohmann::json::parse(req.body);
            const std::string name = body.value("model", "");
            if (name.empty() || !body.contains("revision") || !body["revision"].is_string()) {
                write_error(resp, 400, "invalid_model_configure", "model and revision are required");
                return;
            }
            if (!deps.model_store->installed().contains(name)) {
                write_error(resp, 404, "model_not_found", "not a Model Store install: " + name);
                return;
            }
            const auto info = deps.gw.coordinator.registry().get_info_result(name);
            if (!info) {
                write_error(resp, 404, "model_not_found", info.error().message);
                return;
            }
            YAML::Node entry;
            entry["name"] = info->name;
            entry["family"] = info->family;
            entry["runtime"] = info->runtime;
            entry["modality"] = info->modality;
            for (const auto& capability : info->capabilities) entry["capabilities"].push_back(capability);
            if (!info->gguf_path.empty()) entry["gguf_path"] = info->gguf_path;
            for (const auto& [key, path] : info->artifacts) entry["artifacts"][key] = path;
            if (!info->mmproj_path.empty()) entry["mmproj_path"] = info->mmproj_path;
            if (info->has_vision) entry["has_vision"] = true;
            entry["n_slots"] = info->n_slots;
            if (info->vram_required_mb > 0) entry["vram_required_mb"] = info->vram_required_mb;
            if (body.contains("settings")) {
                const auto& settings = body["settings"];
                // Identity and file keys come from the store install; settings only tune it.
                static const std::array<std::string_view, 8> kLockedKeys = {
                    "name", "runtime", "modality", "family", "capabilities", "gguf_path", "mmproj_path", "artifacts"};
                const bool locked = settings.is_object() && std::any_of(kLockedKeys.begin(), kLockedKeys.end(),
                    [&](std::string_view key) { return settings.contains(std::string(key)); });
                if (!settings.is_object() || locked) {
                    write_error(resp, 400, "invalid_model_configure",
                                "settings must be an object and cannot change the model's name, runtime or files");
                    return;
                }
                // Merged into the entry so the first save of a store model costs one reload.
                std::function<YAML::Node(const nlohmann::json&)> to_yaml = [&](const nlohmann::json& value)
                {
                    YAML::Node node;
                    if (value.is_object()) {
                        node = YAML::Node(YAML::NodeType::Map);
                        for (const auto& [key, child] : value.items()) node[key] = to_yaml(child);
                    }
                    else if (value.is_array()) {
                        node = YAML::Node(YAML::NodeType::Sequence);
                        for (const auto& child : value) node.push_back(to_yaml(child));
                    }
                    else if (value.is_boolean()) node = value.get<bool>();
                    else if (value.is_number_integer()) node = value.get<std::int64_t>();
                    else if (value.is_number()) node = value.get<double>();
                    else if (value.is_string()) node = value.get<std::string>();
                    return node;
                };
                for (const auto& [key, value] : settings.items()) entry[key] = to_yaml(value);
            }
            const auto written = deps.config_repository->transact_active(
                body["revision"].get<std::string>(),
                [&](const ConfigSnapshot& snapshot) -> foundation::Result<std::string> {
                    return append_model_registry_entry(
                        snapshot.has_active ? snapshot.active : snapshot.base, entry);
                },
                [] {});
            if (!written) {
                const int status = written.error().code == foundation::ErrorCode::AlreadyExists ? 409 : 500;
                write_error(resp, status, "model_configure_failed", written.error().message);
                return;
            }
            write_json(resp, 200, {{"ok", true}, {"activeRevision", written->revision}, {"applyScheduled", true}});
        } catch (const std::exception& error) {
            write_error(resp, 400, "invalid_model_configure", error.what());
        }
    }));

    server.Post(R"(^/api/inferdeck/v1/model-store/unregister$)", wrap([deps](const httplib::Request& req,
                                                                httplib::Response& resp) {
        if (!deps.config_repository) {
            write_error(resp, 503, "config_unavailable", "configuration repository is unavailable");
            return;
        }
        if (maintenance_mode_active(deps.gw)) {
            write_error(resp, 409, "maintenance_mode",
                        "models cannot change during quantization or benchmarking; try again when it finishes");
            return;
        }
        try {
            const auto body = nlohmann::json::parse(req.body);
            const std::string name = body.value("model", "");
            if (name.empty()) {
                write_error(resp, 400, "missing_model", "request body must include model");
                return;
            }
            if (!body.contains("revision") || !body["revision"].is_string()) {
                write_error(resp, 400, "invalid_model_unregister", "revision is required");
                return;
            }
            const auto info = deps.gw.coordinator.registry().get_info_result(name);
            if (!info) {
                write_error(resp, 404, "model_not_found", info.error().message);
                return;
            }
            if (deps.model_store && deps.model_store->on_nas_or_moving(name)) {
                write_error(resp, 409, "model_on_nas", "model is on the NAS or moving, bring it back first");
                return;
            }
            bool unregistered = false;
            const auto written = deps.config_repository->transact_active(
                body["revision"].get<std::string>(),
                [&](const ConfigSnapshot& snapshot) -> foundation::Result<std::string> {
                    const auto& original = snapshot.has_active ? snapshot.active : snapshot.base;
                    const auto root = YAML::Load(original);
                    if (root["default_model"] &&
                        root["default_model"].as<std::string>() == name) {
                        return foundation::Err<std::string>(
                            foundation::ErrorCode::AlreadyExists,
                            "change the default model before removing " + name);
                    }
                    for (const auto& alias : deps.gw.coordinator.registry().aliases()) {
                        if (alias.target == name) return foundation::Err<std::string>(
                            foundation::ErrorCode::AlreadyExists,
                            "remove or retarget alias " + alias.name + " first");
                    }
                    auto updated = remove_model_registry_entry(original, name);
                    if (!updated) return updated;
                    const auto removed = deps.gw.coordinator.unregister(name);
                    if (!removed) return foundation::Err<std::string>(
                        removed.error().code, removed.error().message);
                    unregistered = true;
                    return updated;
                },
                [&] {
                    if (unregistered) deps.gw.coordinator.registry().register_model(*info);
                });
            if (!written) {
                const int status = written.error().code == foundation::ErrorCode::AlreadyExists
                    ? 409 : written.error().code == foundation::ErrorCode::NotFound ? 404 : 500;
                write_error(resp, status, "model_unregister_persist_failed",
                            written.error().message);
                return;
            }
            write_json(resp, 200, {
                {"ok", true},
                {"filesDeleted", false},
                {"restartRequired", false},
                {"revision", written->revision},
            });
        } catch (const std::exception& error) {
            write_error(resp, 400, "invalid_model_unregister", error.what());
        }
    }));
