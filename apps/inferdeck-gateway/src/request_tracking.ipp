constexpr std::chrono::seconds reload_drain_limit{120};
constexpr std::string_view response_tracker_key = "inferdeck.response";

/// Counts one response from its first handler until httplib has sent the last
/// byte. Held in Response::user_data, which lives as long as the response.
struct ResponseTracker {
    explicit ResponseTracker(std::atomic<int>& responses) : responses(responses) { responses.fetch_add(1); }
    ~ResponseTracker() { responses.fetch_sub(1); }
    ResponseTracker(const ResponseTracker&) = delete;
    ResponseTracker& operator=(const ResponseTracker&) = delete;
    std::atomic<int>& responses;
};

/// Waits before a reload until every tracked response is sent, the limit
/// passes, or `stop_waiting` returns true.
template <typename StopWaiting>
void drain_responses(const std::atomic<int>& responses, StopWaiting stop_waiting) {
    const auto deadline = std::chrono::steady_clock::now() + reload_drain_limit;
    while (!stop_waiting() && responses.load() > 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    if (const int remaining = responses.load(); remaining > 0) {
        inferdeck::foundation::LOG_WARN("reload_drain_incomplete", "responses={}", remaining);
    }
}

/// The dashboard polls these every few seconds, so successful requests are
/// logged at debug. A request that carries its own X-Request-Id is being traced
/// by the client and always stays in the log.
bool is_routine_poll(const httplib::Request& req) {
    using namespace inferdeck::gateway;
    static const std::set<std::string> polled{
        std::string(strict_openai_route(StrictOpenAIRoute::Models).path),
        control_api_path("/status"), control_api_path("/jobs"),
        control_api_path("/health"), control_api_path("/pricing"),
        control_api_path("/swap/status"), control_api_path("/metrics")};
    return req.method == "GET" && polled.contains(req.path) && !req.has_header("X-Request-Id");
}

void log_request_begin(const httplib::Request& req, const std::string& id) {
    if (is_routine_poll(req)) {
        inferdeck::foundation::LOG_DEBUG("http_request_begin", "request_id={} method={} path={}", id, req.method, req.path);
    } else {
        inferdeck::foundation::LOG_INFO("http_request_begin", "request_id={} method={} path={}", id, req.method, req.path);
    }
}

void log_response_committed(const httplib::Request& req, const std::string& id, int status) {
    if (status < 400 && is_routine_poll(req)) {
        inferdeck::foundation::LOG_DEBUG("http_response_committed", "request_id={} method={} path={} status={}",
                  id, req.method, req.path, status);
    } else {
        inferdeck::foundation::LOG_INFO("http_response_committed", "request_id={} method={} path={} status={}",
                 id, req.method, req.path, status);
    }
}
