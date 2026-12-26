#include "gateway/mesh_exchange.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <string_view>

#include <nlohmann/json.hpp>

#include "foundation/logging.hpp"
#include "gateway/routes.hpp"

namespace inferdeck::gateway {
namespace {

constexpr std::chrono::seconds peer_silence_limit{30};
constexpr std::size_t max_pending_bytes = 1024 * 1024;
constexpr std::string_view sequence_key = "\"sequence_number\":";

bool forwarded_header(const std::string& name) {
    std::string lower = name;
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower == "content-disposition" || lower == "retry-after" || lower == "cache-control" ||
        (lower.starts_with("x-inferdeck-") && lower != "x-inferdeck-job-id" && lower != "x-inferdeck-mesh");
}

}

MeshExchange::MeshExchange(std::unique_ptr<httplib::SSLClient> client, httplib::Request request,
                           std::function<clock::time_point()> peer_seen)
    : client_(std::move(client)), request_(std::move(request)), peer_seen_(std::move(peer_seen)) {
    client_->set_read_timeout(std::chrono::hours{24});
    // The peer decides on the headers alone, so a refused upload is never sent.
    request_.set_header("Expect", "100-continue");
    request_.set_header("Accept-Encoding", "identity");
    request_.response_handler = [this](const httplib::Response& response) {
        const std::lock_guard<std::mutex> lock(mutex_);
        status_ = response.status;
        headers_ = response.headers;
        streaming_ = response.get_header_value("Transfer-Encoding") == "chunked";
        last_byte_ = clock::now();
        changed_.notify_all();
        return !cancelled_;
    };
    request_.content_receiver = [this](const char* data, std::size_t size, std::size_t, std::size_t) {
        std::unique_lock<std::mutex> lock(mutex_);
        last_byte_ = clock::now();
        changed_.wait(lock, [this] { return cancelled_ || !streaming_ || pending_bytes_ < max_pending_bytes; });
        chunks_.emplace_back(data, size);
        pending_bytes_ += size;
        changed_.notify_all();
        return !cancelled_;
    };
    worker_ = std::thread([this] {
        httplib::Response response;
        httplib::Error error = httplib::Error::Success;
        bool sent = false;
        try {
            sent = client_->send(request_, response, error);
        } catch (const std::exception& exception) {
            foundation::LOG_ERROR("mesh_exchange_failed", "error={}", exception.what());
            error = httplib::Error::Unknown;
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        complete_ = sent;
        error_ = error;
        finished_ = true;
        changed_.notify_all();
    });
}

MeshExchange::~MeshExchange() {
    cancel();
    worker_.join();
}

/// <summary>Closes the connection without a TLS goodbye, which the peer could mistake for a living client.
/// stop() has no effect before the connection exists, so it is repeated until the worker has ended.</summary>
void MeshExchange::cancel() {
    std::unique_lock<std::mutex> lock(mutex_);
    cancelled_ = true;
    changed_.notify_all();
    while (!finished_) {
        lock.unlock();
        client_->stop();
        lock.lock();
        changed_.wait_for(lock, std::chrono::milliseconds{20}, [this] { return finished_; });
    }
}

bool MeshExchange::silent_locked() const {
    return clock::now() - std::max(last_byte_, peer_seen_()) > peer_silence_limit;
}

MeshExchange::Outcome MeshExchange::wait(const std::function<bool()>& abandoned) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!finished_ && !(status_ != 0 && streaming_)) {
        changed_.wait_for(lock, std::chrono::milliseconds{100});
        if (finished_) break;
        if (silent_locked()) return Outcome::Lost;
        lock.unlock();
        const bool gone = abandoned();
        lock.lock();
        if (gone) return Outcome::Abandoned;
    }
    if (finished_ && !complete_) {
        const bool connected = error_ != httplib::Error::Connection &&
            error_ != httplib::Error::ConnectionTimeout && error_ != httplib::Error::SSLConnection;
        return connected ? Outcome::Lost : Outcome::NotStarted;
    }
    const auto mesh = headers_.find("X-InferDeck-Mesh");
    return status_ == 503 && mesh != headers_.end() && mesh->second == "refused" ? Outcome::Refused
                                                                                   : Outcome::Answered;
}

void MeshExchange::answer(const std::shared_ptr<MeshExchange>& exchange, httplib::Response& response) {
    const std::lock_guard<std::mutex> lock(exchange->mutex_);
    response.status = exchange->status_;
    for (const auto& [name, value] : exchange->headers_) {
        if (forwarded_header(name)) response.set_header(name, value);
    }
    const auto type = exchange->headers_.find("Content-Type");
    const std::string content_type = type == exchange->headers_.end() ? "application/octet-stream" : type->second;
    if (!exchange->streaming_) {
        std::string body;
        for (const std::string& chunk : exchange->chunks_) body += chunk;
        response.set_content(std::move(body), content_type);
        return;
    }
    response.set_chunked_content_provider(
        content_type, [exchange](std::size_t, httplib::DataSink& sink) { return exchange->forward(sink); });
}

/// <summary>Passes the next part of a stream to the client. Events are written only when complete, and a lost peer
/// ends an event stream with an error event. Other streams end without the final chunk.</summary>
bool MeshExchange::forward(httplib::DataSink& sink) {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait_for(lock, std::chrono::milliseconds{500}, [this] { return finished_ || !chunks_.empty(); });
    const auto type = headers_.find("Content-Type");
    const bool events = type != headers_.end() && type->second.starts_with("text/event-stream");
    if (!chunks_.empty()) {
        std::string bytes;
        for (const std::string& chunk : chunks_) bytes += chunk;
        chunks_.clear();
        pending_bytes_ = 0;
        changed_.notify_all();
        lock.unlock();
        return events ? write_events(sink, bytes) : sink.write(bytes.data(), bytes.size());
    }
    const bool lost = (finished_ && !complete_) || (!finished_ && silent_locked());
    if (!finished_ && !lost) return true;
    lock.unlock();
    if (lost && (!events || !write_lost_event(sink))) return false;
    sink.done();
    return true;
}

bool MeshExchange::write_events(httplib::DataSink& sink, const std::string& bytes) {
    partial_event_ += bytes;
    const std::size_t end = partial_event_.rfind("\n\n");
    if (end == std::string::npos) return true;
    const std::string complete = partial_event_.substr(0, end + 2);
    partial_event_.erase(0, end + 2);
    const std::size_t sequence = complete.rfind(sequence_key);
    if (sequence != std::string::npos) {
        std::int64_t value = 0;
        const char* begin = complete.data() + sequence + sequence_key.size();
        if (std::from_chars(begin, complete.data() + complete.size(), value).ec == std::errc{}) {
            next_sequence_ = value + 1;
        }
    }
    return sink.write(complete.data(), complete.size());
}

bool MeshExchange::write_lost_event(httplib::DataSink& sink) {
    const std::string code = "mesh_peer_lost";
    const std::string message = "the machine that ran this request stopped answering";
    std::string text;
    if (request_.path.ends_with("/responses")) {
        const nlohmann::json event = {{"type", "error"},
                                      {"code", code},
                                      {"message", message},
                                      {"param", nullptr},
                                      {"sequence_number", next_sequence_}};
        text = "event: error\ndata: " + event.dump() + "\n\n";
    } else {
        text = "data: " + make_error_json(503, code, message).dump() + "\n\ndata: [DONE]\n\n";
    }
    return sink.write(text.data(), text.size());
}

}
