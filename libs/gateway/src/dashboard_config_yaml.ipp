std::string read_text(const std::filesystem::path& path);

nlohmann::json alias_json(const model::ModelAlias& alias) {
    return {
        {"name", alias.name},
        {"target", alias.target},
        {"requiredContextSize", alias.required_context_size},
        {"requiredCapabilities", alias.required_capabilities},
        {"fallbacks", alias.fallbacks},
    };
}

std::string replace_top_level_yaml_section(
    std::string text, const std::string& key, const std::string& value) {
    const std::string marker = key + ":";
    std::size_t start = std::string::npos;
    std::size_t end = text.size();
    std::size_t line_start = 0;
    while (line_start < text.size()) {
        const auto line_end = text.find('\n', line_start);
        const auto length = (line_end == std::string::npos ? text.size() : line_end) - line_start;
        const auto line = text.substr(line_start, length);
        if (start == std::string::npos && line.starts_with(marker)) {
            start = line_start;
        } else if (start != std::string::npos && !line.empty() &&
                   line.front() != ' ' && line.front() != '\t' &&
                   line.front() != '\r' &&
                   line != "-" && !line.starts_with("- ")) {
            end = line_start;
            break;
        }
        if (line_end == std::string::npos) break;
        line_start = line_end + 1;
    }
    std::string block = marker;
    if (value == "[]") {
        block += " []\n";
    } else {
        block += "\n";
        std::size_t value_start = 0;
        while (value_start <= value.size()) {
            const auto value_end = value.find('\n', value_start);
            block += "  " + value.substr(
                value_start, value_end == std::string::npos
                    ? std::string::npos : value_end - value_start) + "\n";
            if (value_end == std::string::npos) break;
            value_start = value_end + 1;
        }
    }
    if (start == std::string::npos) {
        if (!text.empty() && text.back() != '\n') text += '\n';
        if (!text.empty()) text += '\n';
        text += block;
        return text;
    }
    text.replace(start, end - start, block);
    return text;
}

/// <summary>Where the model_registry list sits in a configuration text, found line by line.</summary>
struct RegistrySection {
    std::size_t start{std::string::npos};
    std::size_t end{0};
    /// <summary>Leading spaces of the list items ("" or "  "); empty list keeps the default.</summary>
    std::string indent{"  "};
    /// <summary>Offset of every line that opens a list item.</summary>
    std::vector<std::size_t> entries;
};

/// <summary>
/// Scans for the top-level model_registry key and its block list. Items may be
/// written at column 0 or indented; the first item sets the indentation.
/// </summary>
RegistrySection find_registry_section(const std::string& text) {
    RegistrySection section;
    section.end = text.size();
    bool indent_known = false;
    std::size_t line_start = 0;
    while (line_start < text.size()) {
        const auto newline = text.find('\n', line_start);
        const auto line_end = newline == std::string::npos ? text.size() : newline;
        const auto line = std::string_view{text}.substr(line_start, line_end - line_start);
        if (section.start == std::string::npos) {
            if (line.starts_with("model_registry:")) section.start = line_start;
        } else {
            const auto first = line.find_first_not_of(' ');
            const bool item = first != std::string_view::npos && line[first] == '-' &&
                              (line.size() == first + 1 || line[first + 1] == ' ' || line[first + 1] == '\r');
            if (!line.empty() && line.front() != ' ' && line.front() != '\t' &&
                line.front() != '\r' && line.front() != '#' && !item) {
                section.end = line_start;
                break;
            }
            if (item && (!indent_known || line.substr(0, first) == section.indent)) {
                if (!indent_known) {
                    section.indent = std::string(first, ' ');
                    indent_known = true;
                }
                section.entries.push_back(line_start);
            }
        }
        if (newline == std::string::npos) break;
        line_start = newline + 1;
    }
    return section;
}

/// <summary>
/// Start of the comment lines that trail a registry entry, or its end when the
/// entry ends with a setting. Comments between two settings are part of the entry.
/// </summary>
std::size_t trailing_comment_start(const std::string& text, std::size_t begin, std::size_t end) {
    std::size_t comment_start = end;
    std::size_t line_start = begin;
    while (line_start < end) {
        const auto newline = text.find('\n', line_start);
        const auto line_end = newline == std::string::npos ? end : newline;
        const auto line = std::string_view{text}.substr(line_start, line_end - line_start);
        const auto first = line.find_first_not_of(" \t\r");
        if (first != std::string_view::npos) {
            if (line[first] != '#') comment_start = end;
            else if (comment_start == end) comment_start = line_start;
        }
        if (newline == std::string::npos) break;
        line_start = newline + 1;
    }
    return comment_start;
}

/// <summary>
/// True when updated parses to the same configuration as original without the
/// first model_registry entry of that name.
/// </summary>
bool only_registry_entry_removed(
    const std::string& original, const std::string& updated, const std::string& name) {
    const auto settings = [&name](const std::string& text, bool skip_entry) {
        std::vector<std::string> parts;
        const auto root = YAML::Load(text);
        for (const auto& field : root) {
            const auto key = field.first.as<std::string>();
            if (key != "model_registry") {
                parts.push_back(key + ": " + YAML::Dump(field.second));
                continue;
            }
            for (const auto& entry : field.second) {
                if (skip_entry && entry["name"] && entry["name"].as<std::string>() == name) {
                    skip_entry = false;
                    continue;
                }
                parts.push_back(YAML::Dump(entry));
            }
        }
        return parts;
    };
    try {
        return settings(original, true) == settings(updated, false);
    } catch (const std::exception&) {
        return false;
    }
}

/// <summary>
/// Removes the named model_registry entry and leaves every other line untouched.
/// Comment lines that trail the entry stay, as they belong to the next one. Fails
/// when the edit would change any other setting.
/// </summary>
foundation::Result<std::string> remove_model_registry_entry(
    const std::string& text, const std::string& name) {
    const auto root = YAML::Load(text);
    const auto models = root["model_registry"];
    if (!models || !models.IsSequence()) {
        return foundation::Err<std::string>(
            foundation::ErrorCode::NotFound, "model registry is missing");
    }
    bool configured = false;
    for (const auto& entry : models) {
        if (entry["name"] && entry["name"].as<std::string>() == name) {
            configured = true;
            break;
        }
    }
    if (!configured) {
        return foundation::Err<std::string>(
            foundation::ErrorCode::NotFound, "configured model not found: " + name);
    }
    const RegistrySection section = find_registry_section(text);
    for (std::size_t index = 0; index < section.entries.size(); ++index) {
        const auto begin = section.entries[index];
        const auto end = index + 1 < section.entries.size() ? section.entries[index + 1] : section.end;
        const auto block = text.substr(begin, end - begin);
        try {
            const auto parsed = YAML::Load("model_registry:\n" + block);
            const auto entry = parsed["model_registry"];
            if (entry && entry.IsSequence() && entry.size() == 1 &&
                entry[0]["name"] && entry[0]["name"].as<std::string>() == name) {
                std::string updated = text;
                updated.erase(begin, trailing_comment_start(text, begin, end) - begin);
                if (!only_registry_entry_removed(text, updated, name)) {
                    return foundation::Err<std::string>(
                        foundation::ErrorCode::ParseError,
                        "removing " + name + " would change other settings; edit the configuration by hand");
                }
                return foundation::Ok(std::move(updated));
            }
        } catch (const std::exception&) {
        }
    }
    return foundation::Err<std::string>(
        foundation::ErrorCode::ParseError,
        "could not locate the configured model block without rewriting the configuration");
}

/// <summary>
/// Appends one model_registry entry, matching the indentation of the existing
/// items, and leaves every other line, comments included, untouched. Fails when
/// a model of that name is already configured. Used to bring a Model Store
/// install under the configuration so its settings can be edited.
/// </summary>
foundation::Result<std::string> append_model_registry_entry(
    const std::string& text, const YAML::Node& entry) {
    const std::string name = entry["name"].as<std::string>();
    const auto root = YAML::Load(text);
    const auto models = root["model_registry"];
    if (models && !models.IsSequence()) {
        return foundation::Err<std::string>(
            foundation::ErrorCode::ParseError, "model_registry must be a list");
    }
    if (models) {
        for (const auto& existing : models) {
            if (existing["name"] && existing["name"].as<std::string>() == name) {
                return foundation::Err<std::string>(
                    foundation::ErrorCode::AlreadyExists, "model is already configured: " + name);
            }
        }
    }
    YAML::Node list(YAML::NodeType::Sequence);
    list.push_back(entry);
    YAML::Emitter emitter;
    emitter << list;
    if (!emitter.good()) {
        return foundation::Err<std::string>(foundation::ErrorCode::ParseError,
                                            emitter.GetLastError());
    }
    const std::string emitted = emitter.c_str();
    if (!models || models.size() == 0) {
        return foundation::Ok(replace_top_level_yaml_section(text, "model_registry", emitted));
    }
    const RegistrySection section = find_registry_section(text);
    if (section.entries.empty()) {
        return foundation::Err<std::string>(
            foundation::ErrorCode::ParseError,
            "model_registry is written as an inline list; rewrite it as a block list to add models");
    }
    std::string block;
    std::size_t start = 0;
    while (start < emitted.size()) {
        const auto newline = emitted.find('\n', start);
        block += section.indent + emitted.substr(
            start, newline == std::string::npos ? std::string::npos : newline - start) + "\n";
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    std::string updated = text;
    std::size_t insert_at = section.end;
    if (insert_at == updated.size() && !updated.empty() && updated.back() != '\n') {
        updated += '\n';
        insert_at = updated.size();
    }
    updated.insert(insert_at, block);
    return foundation::Ok(std::move(updated));
}

foundation::Result<std::string> render_aliases(
    const std::string& text, const std::vector<model::ModelAlias>& aliases) {
    try {
        YAML::Load(text);
        YAML::Node entries(YAML::NodeType::Sequence);
        for (const auto& alias : aliases) {
            YAML::Node entry;
            entry["name"] = alias.name;
            entry["target"] = alias.target;
            entry["required_context_size"] = alias.required_context_size;
            for (const auto& capability : alias.required_capabilities) {
                entry["required_capabilities"].push_back(capability);
            }
            for (const auto& fallback : alias.fallbacks) {
                entry["fallbacks"].push_back(fallback);
            }
            entries.push_back(entry);
        }
        YAML::Emitter emitter;
        emitter << entries;
        if (!emitter.good()) {
            return foundation::Err<std::string>(foundation::ErrorCode::ParseError,
                                                emitter.GetLastError());
        }
        return foundation::Ok(replace_top_level_yaml_section(
            text, "model_aliases", emitter.c_str()));
    } catch (const std::exception& error) {
        return foundation::Err<std::string>(
            foundation::ErrorCode::ParseError, error.what());
    }
}

foundation::Result<std::string> render_public_data_plane_access(
    const std::string& text, bool allow_public_traffic) {
    try {
        const auto root = YAML::Load(text);
        YAML::Node auth = root["auth"]
            ? YAML::Clone(root["auth"])
            : YAML::Node(YAML::NodeType::Map);
        if (!auth.IsMap()) {
            return foundation::Err<std::string>(
                foundation::ErrorCode::ParseError,
                "auth must be a mapping");
        }
        auth["required"] = !allow_public_traffic;
        YAML::Emitter emitter;
        emitter << auth;
        if (!emitter.good()) {
            return foundation::Err<std::string>(
                foundation::ErrorCode::ParseError,
                emitter.GetLastError());
        }
        return foundation::Ok(replace_top_level_yaml_section(
            text, "auth", emitter.c_str()));
    } catch (const std::exception& error) {
        return foundation::Err<std::string>(
            foundation::ErrorCode::ParseError, error.what());
    }
}
