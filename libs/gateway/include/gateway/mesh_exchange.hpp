#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <httplib.h>

namespace inferdeck::gateway {

/// <summary>
/// One request sent to a peer. A worker thread reads the answer, so the caller can watch its own client. Destroying
/// the object closes the connection, which frees the peer's slot.
/// </summary>
class MeshExchange {
public:
    using clock = std::chrono::steady_clock;
    enum class Outcome {
        Answered,
        NotStarted,
        Refused,
        Lost,
        Abandoned,
    };

    /// <summary>`peer_seen` returns when the peer last reported its status.</summary>
    MeshExchange(std::unique_ptr<httplib::SSLClient> client, httplib::Request request,
                 std::function<clock::time_point()> peer_seen);
    ~MeshExchange();
    MeshExchange(const MeshExchange&) = delete;
    MeshExchange& operator=(const MeshExchange&) = delete;

    /// <summary>Waits for the start of a stream or for a complete answer. `abandoned` ends the wait.</summary>
    Outcome wait(const std::function<bool()>& abandoned);
    /// <summary>Copies status, headers and body to the client, or connects the stream.</summary>
    static void answer(const std::shared_ptr<MeshExchange>& exchange, httplib::Response& response);

private:
    bool forward(httplib::DataSink& sink);
    bool write_events(httplib::DataSink& sink, const std::string& bytes);
    bool write_lost_event(httplib::DataSink& sink);
    bool silent_locked() const;
    void cancel();

    std::unique_ptr<httplib::SSLClient> client_;
    httplib::Request request_;
    std::function<clock::time_point()> peer_seen_;
    std::mutex mutex_;
    std::condition_variable changed_;
    int status_{0};
    httplib::Headers headers_;
    bool streaming_{false};
    std::deque<std::string> chunks_;
    std::size_t pending_bytes_{0};
    clock::time_point last_byte_{clock::now()};
    bool cancelled_{false};
    bool finished_{false};
    bool complete_{false};
    httplib::Error error_{httplib::Error::Success};
    std::string partial_event_;
    std::int64_t next_sequence_{0};
    std::thread worker_;
};

}
