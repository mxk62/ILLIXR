#pragma once

#include "illixr/diag_stats.hpp"
#include "illixr/network/latency_instrumentation.hpp"
#include "illixr/network/network_backend.hpp"
#include "illixr/network/topic_config.hpp"
#include "illixr/plugin.hpp"
#include "illixr/switchboard.hpp"

#include <atomic>
#include <biphony.hpp>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ILLIXR {

/**
 * Implements network::network_backend on top of Biphony, a QUIC-based
 * multipath transport, as a drop-in alternative transport to
 * tcp_network_backend. Registered in the phonebook as network::biphony_backend,
 * so topics select it with topic_config::TransportMethod::BIPHONY.
 */
class MY_EXPORT_API biphony_network_backend
    : public plugin
    , public network::biphony_backend {
public:
    explicit biphony_network_backend(const std::string& name_, phonebook* pb_);
    ~biphony_network_backend() override;

    void topic_create(std::string topic_name, network::topic_config& config) override;
    bool is_topic_networked(std::string topic_name) override;
    void topic_send(std::string topic_name, std::string&& message) override;
    // seq: the message's per-topic sequence number, echoed back in its RTT ack.
    // arrival: when the message came out of Biphony, reported in that ack for
    // the sender's one-way delay.
    void topic_receive(const std::string& topic_name, std::vector<char>& message, uint64_t seq,
                       std::chrono::steady_clock::time_point arrival);
    void start_client() override;
    void start_server() override;
    void stop() override;

    network::topic_config::TransportMethod transport_method() const override {
        return network::topic_config::TransportMethod::BIPHONY;
    }

    bool client;

private:
    template<typename Engine>
    void run_read_loop(Engine& engine);

    // track_rtt: record the send in pending_sends_ so an RTT ack for it can be
    // matched (only topic_send() sets it, and only when rtt_logger_ is enabled).
    template<typename Engine>
    bool send_raw(Engine& engine, uint64_t peer_client_id, const std::string& topic_name, const std::string& message,
                  uint8_t biphony_priority, bool track_rtt = false);

    void send_to_peer(const std::string& topic_name, std::string&& message, network::topic_config::priority_type priority,
                      bool track_rtt = false);

    // Handles a message on network::LATENCY_ACK_TOPIC (which came out of
    // Biphony at `arrival`): logs the RTT and one-way delays of the send it
    // acknowledges.
    void handle_latency_ack(const std::vector<char>& message, std::chrono::steady_clock::time_point arrival);

    // Returns the RTT tracker for one topic, creating it on first use.
    network::pending_send_tracker& pending_sends_for(const std::string& topic_name);

    // Delivers a topic's messages to topic_receive() in sender seq order.
    void deliver_in_order(const std::string& topic_name, uint64_t seq, std::vector<char>&& message,
                          std::chrono::steady_clock::time_point arrival);

    // A message held for an earlier one, with its arrival instant.
    struct held_message {
        std::vector<char>                     data;
        std::chrono::steady_clock::time_point arrival;
    };

    // Per-topic receive-side reorder buffer; touched only by the read thread.
    struct reorder_state {
        uint64_t                         next_seq = 0;
        std::map<uint64_t, held_message> held;
    };

    std::unordered_map<std::string, reorder_state> reorder_;

    // Maps ILLIXR's topic_config::priority_type (higher enum value = more
    // urgent) onto Biphony/QUIC's HTTP/3 extensible-priority "urgency"
    // (RFC 9218, forwarded directly to quiche::Connection::stream_priority),
    // where LOWER numeric value = more urgent. The scale must be inverted, or
    // low-priority traffic would silently be sent ahead of high-priority
    // traffic.
    static uint8_t map_priority(network::topic_config::priority_type p);

    // Non-locking helper: callable both from the public, locking
    // is_topic_networked() and from topic_send() while topics_mutex_ is
    // already held (std::mutex is not recursive).
    bool is_topic_networked_locked(const std::string& topic_name);

    std::shared_ptr<switchboard> switchboard_;
    std::atomic<bool>            running_{true};

    // biphony::Server's constructor only blocks until its socket is bound,
    // not until a peer connects, and its try_send() silently drops (without
    // an error) any message addressed to a client_id with no live
    // connection. Since topic_create() fires immediately at construction
    // time on both roles, the server must wait for an explicit handshake
    // message from the client before sending its own first message, or its
    // initial "illixr_control" messages can be lost permanently.
    std::atomic<bool> peer_connected_{false};

    std::unique_ptr<biphony::Client> client_engine_;
    std::unique_ptr<biphony::Server> server_engine_;
    std::thread                      read_thread_;

    // Fresh stream id per outgoing message (never reused): client seeds 0
    // (client-initiated bidi streams: 0, 4, 8, ...), server seeds 1
    // (server-initiated bidi streams: 1, 5, 9, ...). Every topic_send() is a
    // one-shot, fire-and-forget push sent with fin=true immediately, so a
    // fresh stream id per message sidesteps Biphony's hard constraint that
    // reusing a stream_id before its prior message completes aborts the
    // engine thread.
    std::atomic<uint64_t> next_stream_id_{0};

    // Server hands out client_id sequentially starting at 0 per new
    // connection; this backend is strictly 1:1 (no multi-client support, matching
    // tcp_network_backend's single-peer design), so the server side can
    // hardcode the peer's client_id.
    static constexpr uint64_t SERVER_CLIENT_ID = 0;

    static const std::string CONTROL_TOPIC;
    static const std::string DELIMITER;

    std::mutex                                             topics_mutex_;
    std::vector<std::string>                               networked_topics_;
    std::unordered_map<std::string, network::topic_config> networked_topics_configs_;

    // Round-trip network latency instrumentation (see ILLIXR_LATENCY_CSV in
    // docs/docs/plugin_README/README_network_backends.md). rtt_logger_ is
    // disabled (all calls no-op) unless that env var is set.
    //
    // Sends are correlated with their acks by the per-topic seq already in
    // the wire frame (the one deliver_in_order uses), so the ack carries the
    // topic name as well as the seq and pending sends are tracked per topic.
    // std::map: trackers are not movable, and references must stay valid
    // after pending_mutex_ is released.
    network::rtt_csv_logger                              rtt_logger_;
    std::mutex                                           pending_mutex_;
    std::map<std::string, network::pending_send_tracker> pending_sends_;
    std::chrono::steady_clock::time_point                start_time_;

    // env-derived configuration
    bool is_client_ = false;
    // Bare "ip:port" of the server, used by both roles: the server binds to
    // it directly, and the client wraps it into a connect URL
    // ("https://<server_address_>/") since biphony::ClientConfig expects a
    // URL rather than a bare socket address.
    std::string server_address_;
    std::string cert_path_;
    std::string key_path_;
    bool        no_verify_ = false;
    std::string steering_scheme_;
    // Only call biphony::{Client,Server}Config::initial_max_path_id() when
    // this is > 0. Biphony's multipath transport-parameter negotiation
    // (quiche's set_initial_max_path_id) checks only for the *presence* of a
    // value on both peers, not whether it's positive -- so calling it with 0
    // still negotiates the multipath extension on ("capped" at path 0 in
    // theory), rather than leaving multipath off entirely. The only way to
    // get genuinely single-path behavior with this API is to never call the
    // setter at all (leave the transport parameter unset on both sides), so
    // 0 here must mean "don't call it", not "call it with 0".
    uint64_t initial_max_path_id_ = 0;

    // Server-only: turn off UDP GSO in Biphony's server engine, so it sends
    // one datagram per system call (as the client engine always does). With
    // GSO on, Biphony up to issue #40 hands bursts over 64 KB to a single GSO
    // sendmsg(), which Linux refuses with EMSGSIZE; the engine thread then
    // exits and the connection stalls. Parsed from ILLIXR_BIPHONY_DISABLE_GSO.
    bool disable_gso_ = false;

    // Extra local source addresses to bind for additional multipath QUIC
    // paths (client-only; mirrors the repeatable `-A`/`--address` CLI flag
    // of the Biphony example clients and biphony::ClientConfig::address()).
    // Parsed from a comma-separated ILLIXR_BIPHONY_CLIENT_ADDRESSES env var.
    std::vector<std::string> client_addresses_;

    // ---- Diagnostics ----
    // Per-topic counters, printed once per second by diag_reporter_.
    struct topic_stats {
        uint64_t sent           = 0; // try_send() accepted
        uint64_t refused        = 0; // try_send() returned false
        uint64_t bytes_sent     = 0;
        uint64_t received       = 0; // framed messages received for this topic
        uint64_t bytes_received = 0;
        uint64_t out_of_order   = 0; // seq lower than the highest seq already received
        uint64_t duplicate      = 0; // seq equal to the highest seq already received
        uint64_t missing        = 0; // sum of gaps in seq (seq > highest + 1)
        uint64_t no_topic       = 0; // dropped: local switchboard topic does not exist
        uint64_t next_send_seq  = 0;
        int64_t  highest_seq    = -1;
        uint64_t awaiting_seq   = 0; // next seq the receiver will deliver
        uint64_t held           = 0; // received but waiting for an earlier seq
    };

    void diag_report();

    std::mutex                         stats_mutex_;
    std::map<std::string, topic_stats> stats_;
    uint64_t                           recv_calls_ok_   = 0; // recv() returned BIPHONY_OK
    uint64_t                           recv_not_fin_    = 0; // delivered with fin == false
    uint64_t                           recv_empty_      = 0; // zero-byte messages (peer stream retirement)
    uint64_t                           recv_malformed_  = 0; // too short to hold our framing
    uint64_t                           recv_other_rc_   = 0; // recv() returned something other than OK/DISCONNECTED
    uint64_t                           last_client_id_  = 0;
    uint64_t                           client_id_flips_ = 0; // received client_id differs from previous message
    std::atomic<uint64_t>              peer_wait_ms_{0};     // total time send_to_peer waited for the hello
    diag::periodic_reporter            diag_reporter_;
};

} // namespace ILLIXR
