#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace ILLIXR::network {

// Size, in bytes, of the sequence-number field tcp_network_backend and
// biphony_network_backend prepend to every message's wire frame, right
// after the topic name. Always present on the wire (not gated by whether
// latency logging is enabled) so the two ends of a connection can never
// disagree about frame layout. Used only to correlate a round-trip ack back
// to its original send.
inline constexpr size_t SEQ_WIRE_SIZE = 8;

// Reserved topic name used for round-trip acknowledgments: the receiver of a
// real-topic message echoes the message's seq back on this topic so the
// original sender can compute RTT purely from its own clock (no cross-host
// clock-sync assumption).
inline const std::string LATENCY_ACK_TOPIC = "illixr_latency_ack";

// One-way delay (OWD) support. Every ack also carries three receiver-side
// timestamps, read from std::chrono::steady_clock (CLOCK_MONOTONIC on Linux):
//   arrival   -- the message came out of the transport (before any reordering)
//   delivered -- the message was handed on in order (what the consumer sees)
//   ack_sent  -- the ack itself was handed to the transport
// The sender subtracts its own send instant from the first two, and the third
// from the ack's arrival, so the OWDs are only meaningful when both processes
// read the same clock -- i.e. they run on the same machine (CLOCK_MONOTONIC is
// system-wide and shared across network namespaces, such as mahimahi's).
// Across machines the OWD columns include the clock offset; the RTT column
// stays valid.
//
// Ack payload (both backends): seq:8B | arrival_ns:8B | delivered_ns:8B |
// ack_sent_ns:8B [| topic_name (biphony only)]
inline constexpr size_t ACK_TIMESTAMPS_OFFSET = 8;
inline constexpr size_t ACK_HEADER_SIZE       = 8 + 3 * 8;

// Nanoseconds on the clock shared by both ends (see above).
inline int64_t to_shared_clock_ns(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

inline std::chrono::steady_clock::time_point from_shared_clock_ns(int64_t ns) {
    return std::chrono::steady_clock::time_point{
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds{ns})};
}

// Receiver-side timestamps carried back in an ack.
struct ack_timestamps {
    std::chrono::steady_clock::time_point arrival;
    std::chrono::steady_clock::time_point delivered;
    std::chrono::steady_clock::time_point ack_sent;
};

// Builds an ack payload: the header described above followed by `trailer`.
inline std::string make_ack_payload(uint64_t seq, std::chrono::steady_clock::time_point arrival,
                                    std::chrono::steady_clock::time_point delivered, const std::string& trailer = {}) {
    std::string payload(ACK_HEADER_SIZE + trailer.size(), '\0');
    int64_t     ts[3] = {to_shared_clock_ns(arrival), to_shared_clock_ns(delivered),
                         to_shared_clock_ns(std::chrono::steady_clock::now())};
    std::memcpy(payload.data(), &seq, 8);
    std::memcpy(payload.data() + ACK_TIMESTAMPS_OFFSET, ts, sizeof(ts));
    std::memcpy(payload.data() + ACK_HEADER_SIZE, trailer.data(), trailer.size());
    return payload;
}

// Parses an ack payload's header. Returns false if it is too short.
inline bool parse_ack_header(const char* data, size_t size, uint64_t& seq, ack_timestamps& ts) {
    if (size < ACK_HEADER_SIZE) {
        return false;
    }
    int64_t raw[3];
    std::memcpy(&seq, data, 8);
    std::memcpy(raw, data + ACK_TIMESTAMPS_OFFSET, sizeof(raw));
    ts.arrival   = from_shared_clock_ns(raw[0]);
    ts.delivered = from_shared_clock_ns(raw[1]);
    ts.ack_sent  = from_shared_clock_ns(raw[2]);
    return true;
}

// Writes one CSV row per round-trip-acked message. Disabled (every call is a
// no-op) unless constructed with a non-empty path.
//
// Must be flushed explicitly (call flush()) from the owning plugin's stop()
// -- ILLIXR's shutdown path does not reliably run object destructors
// (runtime teardown / dlclose / SIGINT only calling stop()), so relying on
// ~rtt_csv_logger() alone can silently lose buffered rows.
class rtt_csv_logger {
public:
    rtt_csv_logger() = default;

    explicit rtt_csv_logger(const std::string& path) {
        if (path.empty()) {
            return;
        }
        file_.open(path, std::ios::out | std::ios::trunc);
        if (!file_.is_open()) {
            std::cerr << "[rtt_csv_logger] failed to open CSV output at '" << path << "' -- latency logging disabled"
                      << std::endl;
            return;
        }
        file_ << "seq,topic_name,message_bytes,send_time_ms_since_start,rtt_ms,owd_ms,owd_delivered_ms,ack_owd_ms\n";
        file_.flush();
        enabled_ = true;
    }

    bool enabled() const {
        return enabled_;
    }

    // send_time_ms_since_start is the sender's send instant, relative to its
    // own process start (steady clock) -- purely for a readable x-axis, no
    // role in the rtt_ms computation itself.
    //
    // The one-way delays (see ack_timestamps; valid on one machine only):
    //   owd_ms           -- send -> message out of the peer's transport
    //   owd_delivered_ms -- send -> message delivered in order at the peer
    //                       (adds any time held for an earlier message)
    //   ack_owd_ms       -- the ack's own trip back, peer -> this process
    void log(uint64_t seq, const std::string& topic_name, size_t message_bytes, double send_time_ms_since_start, double rtt_ms,
             double owd_ms, double owd_delivered_ms, double ack_owd_ms) {
        if (!enabled_) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        file_ << seq << ',' << topic_name << ',' << message_bytes << ',' << send_time_ms_since_start << ',' << rtt_ms << ','
              << owd_ms << ',' << owd_delivered_ms << ',' << ack_owd_ms << '\n';
    }

    // Computes all the delays of one acked message and logs them.
    void log_ack(uint64_t seq, const std::string& topic_name, size_t message_bytes,
                 std::chrono::steady_clock::time_point process_start, std::chrono::steady_clock::time_point sent_at,
                 const ack_timestamps& ts, std::chrono::steady_clock::time_point ack_received) {
        auto ms = [](std::chrono::steady_clock::duration d) {
            return std::chrono::duration<double, std::milli>(d).count();
        };
        log(seq, topic_name, message_bytes, ms(sent_at - process_start), ms(ack_received - sent_at), ms(ts.arrival - sent_at),
            ms(ts.delivered - sent_at), ms(ack_received - ts.ack_sent));
    }

    void flush() {
        if (!enabled_) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        file_.flush();
    }

    ~rtt_csv_logger() {
        flush();
    }

private:
    bool          enabled_ = false;
    std::mutex    mutex_;
    std::ofstream file_;
};

// Bookkeeping for one in-flight send awaiting an RTT ack.
struct pending_send_info {
    std::chrono::steady_clock::time_point sent_at;
    std::string                           topic_name;
    size_t                                bytes = 0;
};

// Tracks sends awaiting an RTT ack, keyed by the frame's sequence number.
// Entries that never get acked are pruned so the map can't grow unboundedly
// if acks are dropped.
class pending_send_tracker {
public:
    void record(uint64_t seq, pending_send_info info) {
        std::lock_guard<std::mutex> lock(mutex_);
        prune_locked();
        pending_[seq] = std::move(info);
    }

    // On a match, fills `out` with the original send info and removes the
    // entry. Returns false if seq is unknown (already pruned, or a stray
    // ack).
    bool complete(uint64_t seq, pending_send_info& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        it = pending_.find(seq);
        if (it == pending_.end()) {
            return false;
        }
        out = std::move(it->second);
        pending_.erase(it);
        return true;
    }

private:
    static constexpr std::chrono::seconds STALE_AFTER{5};

    void prune_locked() {
        auto now = std::chrono::steady_clock::now();
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (now - it->second.sent_at > STALE_AFTER) {
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::mutex                                      mutex_;
    std::unordered_map<uint64_t, pending_send_info> pending_;
};

} // namespace ILLIXR::network
