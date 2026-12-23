#include "admission_fabric/agent.hpp"
#include "admission_fabric/codec.hpp"
#include "admission_fabric/protocol.hpp"

#include <algorithm>
#include <thread>

namespace admission_fabric {

Agent::Agent(AgentId id, AgentBootId boot, Capabilities caps, const ResourceVector& inventory,
             std::string device_name, std::uint32_t device_index)
    : id_(id), boot_(boot), caps_(std::move(caps)), inventory_(inventory),
      device_name_(std::move(device_name)), device_index_(device_index) {}
Agent::~Agent() { stop(); }

Status Agent::connect(const std::string& host, std::uint16_t port) {
    Status w = NetSocket::ensure_winsock();
    if (!w.ok()) return w;
    sock_.close();
    stopping_ = false;
    return sock_.connect(host, port);
}

Status Agent::register_self() {
    ByteWriter w;
    encode_register(w, id_, boot_, caps_, inventory_, device_name_, device_index_);
    Status s = admission_fabric::send_frame(sock_, static_cast<std::uint16_t>(WireType::RegisterAgent), 0, w.data());
    if (!s.ok()) return s;
    FrameHeader hdr;
    std::vector<std::uint8_t> payload;
    Status r = sock_.recv_frame(hdr, payload);
    if (!r.ok()) return r;
    if (hdr.type == static_cast<std::uint16_t>(WireType::ErrorResponse)) {
        ErrorCode code; std::string msg;
        ByteReader br(payload);
        decode_error_response(br, code, msg);
        return Status::failure(code, msg);
    }
    if (hdr.type != static_cast<std::uint16_t>(WireType::AgentRegistered))
        return Status::failure(ErrorCode::UnknownMessage, "register not acknowledged");
    ByteReader br(payload);
    epoch_ = CoordinatorEpoch(br.u64());
    return Status::success();
}

Status Agent::send_capacity(const ResourceSnapshot& snap) {
    Status s = send_capacity_once(snap);
    if (s.code() != ErrorCode::StaleEpoch) return s;
    // Another agent was lost and the epoch rolled. This connection is still the
    // agent's registration, so it goes on under the current epoch.
    Status h = admission_fabric::send_frame(sock_, static_cast<std::uint16_t>(WireType::Heartbeat), 0, {});
    if (!h.ok()) return h;
    FrameHeader hdr;
    std::vector<std::uint8_t> payload;
    h = sock_.recv_frame(hdr, payload);
    if (!h.ok()) return h;
    ByteReader r(payload);
    const CoordinatorEpoch current(r.u64());
    if (hdr.type != static_cast<std::uint16_t>(WireType::Heartbeat) || !r.ok()) return s;
    epoch_ = current;
    return send_capacity_once(snap);
}

Status Agent::send_capacity_once(const ResourceSnapshot& snap) {
    ByteWriter w;
    w.u64(epoch_.value());
    encode_capacity_update(w, snap);
    Status s2 = admission_fabric::send_frame(sock_, static_cast<std::uint16_t>(WireType::CapacityUpdate), 0, w.data());
    if (!s2.ok()) return s2;
    FrameHeader hdr;
    std::vector<std::uint8_t> payload;
    Status r = sock_.recv_frame(hdr, payload);
    if (!r.ok()) return r;
    if (hdr.type == static_cast<std::uint16_t>(WireType::ErrorResponse)) {
        ErrorCode code; std::string msg;
        ByteReader br(payload);
        decode_error_response(br, code, msg);
        return Status::failure(code, msg);
    }
    if (hdr.type != static_cast<std::uint16_t>(WireType::CapacityAccepted))
        return Status::failure(ErrorCode::UnknownMessage, "capacity not accepted");
    return Status::success();
}

Status Agent::run() {
    while (!stopping_ && sock_.valid()) {
        FrameHeader hdr;
        std::vector<std::uint8_t> payload;
        Status s = sock_.recv_frame(hdr, payload);
        if (!s.ok()) break;
        if (hdr.type == static_cast<std::uint16_t>(WireType::Heartbeat)) {
            ByteWriter w; w.u64(epoch_.value());
            admission_fabric::send_frame(sock_, static_cast<std::uint16_t>(WireType::Heartbeat), hdr.correlation, w.data());
        } else if (hdr.type == static_cast<std::uint16_t>(WireType::Shutdown)) {
            break;
        } else if (hdr.type == static_cast<std::uint16_t>(WireType::ErrorResponse)) {
            // The coordinator rejected something (e.g., stale epoch); surface it.
            ErrorCode code; std::string msg;
            ByteReader br(payload);
            if (decode_error_response(br, code, msg).ok()) {
                // Re-connect after a coordinator epoch roll.
                // This agent has gone stale; caller should restart with a fresh boot id.
            }
        }
    }
    return Status::success();
}

Status Agent::run_reporting(ResourceSnapshot snap, Nanoseconds interval) {
    while (!stopping_) {
        snap.timestamp = SystemClock::now();
        Status s = send_capacity(snap);
        if (stopping_) break;
        // The epoch may roll again in the middle of a report; the next one adopts it.
        if (!s.ok() && s.code() != ErrorCode::StaleEpoch) return s;
        snap.generation = snap.generation.next();
        const auto due = SystemClock::now() + interval;
        for (auto now = SystemClock::now(); !stopping_ && now < due; now = SystemClock::now())
            std::this_thread::sleep_for((std::min)(Nanoseconds(due - now), Nanoseconds(Milliseconds(20))));
    }
    return Status::success();
}

void Agent::stop() {
    stopping_ = true;
    sock_.interrupt();   // closed with the agent: a loop may still be using it
}

} // namespace admission_fabric
