/// Creates the mesh, or nothing when the configuration has no `mesh` block.
std::unique_ptr<inferdeck::gateway::Mesh> create_mesh(
    const inferdeck::gateway::GatewayConfig& cfg, const inferdeck::gateway::GatewayDeps& deps,
    const inferdeck::gateway::ModelStore& model_store, const observability::GpuTelemetry& gpu,
    std::atomic<int>& responses_in_flight) {
    if (cfg.mesh.secret.empty()) return nullptr;
    inferdeck::gateway::MeshHost host;
    host.version = inferdeck::app::build_version;
    host.compatibility = cfg.openai_derivative_compatibility_enabled;
    host.stopping = [] { return g_stop.load(); };
    host.draining = [] { return g_reload.load(); };
    host.offloaded = [&model_store](const std::string& name) { return model_store.is_offloaded(name); };
    host.gpu = [&gpu] { return gpu.latest(); };
    host.track_response = [&responses_in_flight] { return std::make_shared<ResponseTracker>(responses_in_flight); };
    return std::make_unique<inferdeck::gateway::Mesh>(cfg.mesh, std::move(host), deps);
}
