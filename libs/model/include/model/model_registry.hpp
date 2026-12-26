#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "model/ibackend.hpp"

namespace inferdeck::model {

class ModelRegistry {
public:
    using BackendFactory = std::function<std::unique_ptr<IBackend>(const ModelInfo&)>;
    using ModelFactory = BackendFactory;

    ModelRegistry() = default;
    ModelRegistry(const ModelRegistry&) = delete;
    ModelRegistry& operator=(const ModelRegistry&) = delete;
    ModelRegistry(ModelRegistry&& other) noexcept;
    ModelRegistry& operator=(ModelRegistry&& other) noexcept;

    void set_factory(ModelFactory factory);
    void register_factory(std::string runtime, BackendFactory factory);
    [[nodiscard]] bool has_factory(const std::string& runtime) const;
    void register_model(ModelInfo info);
    void unregister_model(const std::string& name);

    [[nodiscard]] bool has(const std::string& name) const;
    [[nodiscard]] ModelInfo get_info(const std::string& name) const;
    [[nodiscard]] std::vector<std::string> list() const;
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] foundation::Result<ModelAlias> set_alias(ModelAlias alias);
    [[nodiscard]] foundation::Result<void> remove_alias(const std::string& name);
    [[nodiscard]] foundation::Result<std::string> resolve(
        const std::string& name,
        const std::function<bool(const std::string&)>& prefer = {}) const;
    [[nodiscard]] std::vector<ModelAlias> aliases() const;
    [[nodiscard]] bool has_alias(const std::string& name) const;

    [[nodiscard]] std::unique_ptr<IBackend> create(const std::string& name) const;
    [[nodiscard]] foundation::Result<std::unique_ptr<IBackend>> create_result(
        const std::string& name, const std::optional<std::string>& device = std::nullopt) const;

    [[nodiscard]] foundation::Result<ModelInfo> get_info_result(const std::string& name) const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, BackendFactory> factories_;
    std::unordered_map<std::string, ModelInfo> entries_;
    std::unordered_map<std::string, ModelAlias> aliases_;
};

} // namespace inferdeck::model
