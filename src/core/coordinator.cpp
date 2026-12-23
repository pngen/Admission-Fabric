#include "admission_fabric/coordinator.hpp"
#include "admission_fabric/codec.hpp"

#include <algorithm>
#include <chrono>
#include <system_error>
#include <thread>

namespace admission_fabric {

Coordinator::Coordinator() { NetSocket::ensure_winsock(); }
Coordinator::~Coordinator() { stop(); }

Status Coordinator::bind(const std::string& host, std::uint16_t port) {
    return listener_.bind_listen(host, port);
}

CoordinatorEpoch Coordinator::next_epoch_() { return epoch_.next(); }

void Coordinator::stop() {
    std::list<ConnThread> threads;
    {
        std::unique_lock<std::mutex> lk(conn_mu_);
        stopping_ = true;
        running_ = false;
        // A connection thread may be blocked in a receive on a peer that stays
        // silent. End that receive, or the join below would wait on the peer.
        for (NetSocket* live : live_conns_) live->interrupt();
        accepting_done_.wait(lk, [&] { return accepting_ == 0; });
        listener_.close();
        threads.swap(conn_threads_);
    }
    for (ConnThread& t : threads) {
        if (t.thread.joinable()) t.thread.join();
    }
    if (accept_thread_.joinable()) accept_thread_.join();
}

void Coordinator::reap_finished_locked() {
    for (auto it = conn_threads_.begin(); it != conn_threads_.end();) {
        if (it->done.load()) {
            it->thread.join();
            it = conn_threads_.erase(it);
        } else {
            ++it;
        }
    }
}

void Coordinator::serve(NetSocket& conn) {
    {
        std::lock_guard<std::mutex> lk(conn_mu_);
        if (stopping_) return;
        live_conns_.push_back(&conn);
    }
    dispatch(conn);
    std::lock_guard<std::mutex> lk(conn_mu_);
    live_conns_.erase(std::find(live_conns_.begin(), live_conns_.end(), &conn));
}

bool Coordinator::next_connection(NetSocket& conn, Status& error) {
    {
        std::lock_guard<std::mutex> lk(conn_mu_);
        if (stopping_) return false;
        ++accepting_;
    }
    bool got = false;
    error = Status::success();
    if (!listener_.valid()) error = Status::failure(ErrorCode::SocketError, "not listening");
    while (error.ok() && !stopping_ && !got) {
        // A connection that is gone before it was accepted concerns nobody else.
        if (!listener_.wait_connection(50)) continue;
        got = listener_.accept(conn).ok();
        if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::lock_guard<std::mutex> lk(conn_mu_);
    --accepting_;
    accepting_done_.notify_all();
    return got;
}

Status Coordinator::run() {
    Status error;
    for (;;) {
        NetSocket conn;
        running_ = !stopping_;
        if (!next_connection(conn, error)) break;
        std::lock_guard<std::mutex> lk(conn_mu_);
        if (stopping_) break;
        reap_finished_locked();
        if (conn_threads_.size() >= kMaxConnections) continue;   // refused: the socket closes
        conn_threads_.emplace_back();
        ConnThread& slot = conn_threads_.back();
        try {
            slot.thread = std::thread([this, &slot, c = std::move(conn)]() mutable {
                serve(c);
                slot.done = true;
            });
        } catch (const std::system_error&) {
            conn_threads_.pop_back();   // no thread to be had: this peer is dropped
        }
    }
    running_ = false;
    return error;
}

Status Coordinator::accept_and_handle_once() {
    NetSocket conn;
    Status error;
    if (!next_connection(conn, error)) return error.ok() ? Status::failure(ErrorCode::SocketError, "stopped") : error;
    serve(conn);
    return Status::success();
}

std::size_t Coordinator::agent_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return agents_.size();
}

void Coordinator::dispatch(NetSocket& conn) {
    FrameHeader hdr;
    std::vector<std::uint8_t> payload;
    Status s = conn.recv_frame(hdr, payload);
    if (!s.ok()) return;
    if (hdr.type == static_cast<std::uint16_t>(WireType::RegisterAgent)) {
        AgentId id; AgentBootId boot; Capabilities caps; ResourceVector inv;
        std::string dev; std::uint32_t idx = 0;
        ByteReader r(payload);
        Status ds = decode_register(r, id, boot, caps, inv, dev, idx);
        if (!ds.ok()) return;
        auto ctx = std::make_shared<AgentConn>();
        ctx->id = id; ctx->boot = boot; ctx->sock = &conn;
        ctx->registered = true; ctx->alive = true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = agents_.find(id);
            if (it != agents_.end() && it->second->alive && it->second->boot != boot) {
                // A live agent claiming a different boot identity is stale.
                ByteWriter w; encode_error_response(w, ErrorCode::AgentBootMismatch, "stale or mismatched agent boot identity");
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                return;
            }
            // The generations of one boot go on across its connections.
            if (it != agents_.end() && it->second->boot == boot) ctx->capacity_generation = it->second->capacity_generation;
            if (it == agents_.end() && agents_.size() >= kMaxAgents) {
                std::erase_if(agents_, [](const auto& entry) { return !entry.second->alive; });
                if (agents_.size() >= kMaxAgents) {
                    ByteWriter w; encode_error_response(w, ErrorCode::OperationNotPermitted, "too many agents");
                    admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                    return;
                }
            }
            agents_[id] = ctx;   // replaces a dead (fenced) agent with a fresh boot
        }
        ByteWriter w;
        w.u64(epoch().value());
        admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::AgentRegistered), hdr.correlation, w.data());
        handle_agent(*ctx);
        // The agent's entry stays in the table after its connection has ended;
        // the socket does not.
        std::lock_guard<std::mutex> lk(mu_);
        ctx->sock = nullptr;
    } else {
        // Client/control connection: re-dispatch the first frame then loop.
        handle_client_frame(conn, hdr, payload);
    }
}

void Coordinator::handle_agent(AgentConn& ctx) {
    NetSocket& sock = *ctx.sock;
    for (;;) {
        FrameHeader hdr;
        std::vector<std::uint8_t> payload;
        Status s = sock.recv_frame(hdr, payload);
        if (!s.ok()) { on_agent_loss(ctx); return; }
        if (hdr.type == static_cast<std::uint16_t>(WireType::Heartbeat)) {
            ByteWriter w; w.u64(epoch().value());
            admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::Heartbeat), hdr.correlation, w.data());
            continue;
        }
        if (hdr.type == static_cast<std::uint16_t>(WireType::CapacityUpdate)) {
            ByteReader r(payload);
            std::uint64_t epoch_val = r.u64();
            ResourceSnapshot snap;
            Status ds = decode_capacity_update(r, snap);
            if (!ds.ok()) {
                ByteWriter w; encode_error_response(w, ErrorCode::MalformedFrame, "bad capacity update");
                admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                continue;
            }
            // Authority: epoch must be current, boot must match the registered agent.
            if (epoch_val != epoch().value()) {
                ByteWriter w; encode_error_response(w, ErrorCode::StaleEpoch, "stale coordinator epoch");
                admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                continue;
            }
            if (snap.boot_id != ctx.boot || snap.agent_id != ctx.id) {
                ByteWriter w; encode_error_response(w, ErrorCode::StaleBootIdentity, "stale agent boot identity");
                admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                continue;
            }
            if (ctx.capacity_generation != 0 && snap.generation.value() <= ctx.capacity_generation) {
                ByteWriter w; encode_error_response(w, ErrorCode::StaleSnapshotGeneration, "stale resource snapshot generation");
                admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                continue;
            }
            {
                // Client threads read this snapshot through choose_snapshot().
                std::lock_guard<std::mutex> lk(mu_);
                ctx.snapshot = snap;
                // Age counts from the receipt when the agent's clock is ahead.
                ctx.snapshot.timestamp = (std::min)(snap.timestamp, TimePoint(SystemClock::now()));
                ctx.has_snapshot = true;
                ctx.capacity_generation = snap.generation.value();
            }
            ByteWriter w; w.u64(snap.generation.value());
            admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::CapacityAccepted), hdr.correlation, w.data());
            continue;
        }
        // Unknown message from an agent.
        ByteWriter w; encode_error_response(w, ErrorCode::UnknownMessage, wire_type_name(static_cast<WireType>(hdr.type)));
        admission_fabric::send_frame(sock, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
    }
}

void Coordinator::handle_client_frame(NetSocket& conn, FrameHeader hdr, std::vector<std::uint8_t> payload) {
    for (;;) {
        switch (static_cast<WireType>(hdr.type)) {
            case WireType::EvaluateRequest: {
                ByteReader r(payload);
                AdmissionDescriptor d;
                Status ds = decode_evaluate_request(r, d);
                if (!ds.ok()) {
                    ByteWriter w; encode_error_response(w, ErrorCode::MalformedFrame, "bad evaluate request");
                    admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                    break;
                }
                // Read before the capacity view: when an agent is lost in between,
                // the decision counts as made before that and cannot be committed.
                const CoordinatorEpoch decided_under = epoch();
                const std::optional<ResourceSnapshot> snap = choose_snapshot(d);
                ResourceSnapshot empty;
                if (!snap.has_value()) {
                    // No live agent with the required capability: engine defers.
                    empty.generation = ResourceSnapshotGeneration(epoch().value());
                    empty.timestamp = SystemClock::now();
                    for (auto& p : empty.provenance) p = Provenance::Unavailable;
                }
                ByteWriter w;
                {
                    // Choosing the capacity view and deciding against it is one
                    // step: no other connection may change the engine in between.
                    std::lock_guard<std::mutex> elk(engine_mu_);
                    engine_.set_snapshot(snap.has_value() ? *snap : empty);
                    auto rr = engine_.evaluate(d, decided_under);
                    if (rr.has_value()) {
                        encode_evaluate_response(w, rr.value(), 0);
                    } else {
                        AdmissionDecision dec;
                        encode_evaluate_response(w, dec, static_cast<std::int32_t>(rr.code()));
                    }
                }
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::EvaluateResponse), hdr.correlation, w.data());
                break;
            }
            case WireType::CommitRequest: {
                AdmissionRequestId id; AdmissionGeneration gen;
                ByteReader r(payload);
                Status ds = decode_commit_request(r, id, gen);
                if (!ds.ok()) {
                    ByteWriter w; encode_error_response(w, ErrorCode::MalformedFrame, "bad commit request");
                    admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                    break;
                }
                Status cs = Status::success();
                const CoordinatorEpoch now_under = epoch();
                { std::lock_guard<std::mutex> elk(engine_mu_); cs = engine_.commit_admission(id, gen, now_under); }
                ByteWriter w; w.i32(static_cast<std::int32_t>(cs.code()));
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::CommitResponse), hdr.correlation, w.data());
                break;
            }
            case WireType::ReleaseRequest: {
                ReservationId id;
                ByteReader r(payload);
                Status ds = decode_release_request(r, id);
                if (!ds.ok()) {
                    ByteWriter w; encode_error_response(w, ErrorCode::MalformedFrame, "bad release request");
                    admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                    break;
                }
                Status rs = Status::success();
                { std::lock_guard<std::mutex> elk(engine_mu_); rs = engine_.release_reservation(id); }
                ByteWriter w; w.i32(static_cast<std::int32_t>(rs.code()));
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ReleaseResponse), hdr.correlation, w.data());
                break;
            }
            case WireType::ObservationSubmit: {
                Observation o;
                ByteReader r(payload);
                Status ds = decode_observation_submit(r, o);
                if (!ds.ok()) {
                    ByteWriter w; encode_error_response(w, ErrorCode::MalformedFrame, "bad observation");
                    admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                    break;
                }
                { std::lock_guard<std::mutex> elk(engine_mu_); engine_.observe(o); }
                ByteWriter w; w.i32(0);
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ObservationAck), hdr.correlation, w.data());
                break;
            }
            case WireType::Shutdown: {
                ByteWriter w; w.i32(0);
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::Shutdown), hdr.correlation, w.data());
                return;
            }
            default: {
                ByteWriter w; encode_error_response(w, ErrorCode::UnknownMessage, wire_type_name(static_cast<WireType>(hdr.type)));
                admission_fabric::send_frame(conn, static_cast<std::uint16_t>(WireType::ErrorResponse), hdr.correlation, w.data());
                break;
            }
        }
        FrameHeader nh;
        Status s = conn.recv_frame(nh, payload);
        if (!s.ok()) return;
        hdr = nh;
    }
}

std::optional<ResourceSnapshot> Coordinator::choose_snapshot(const AdmissionDescriptor& d) const {
    std::lock_guard<std::mutex> lk(mu_);
    const ResourceSnapshot* best = nullptr;
    std::uint64_t best_free = 0;
    for (auto& [id, a] : agents_) {
        if (!a->alive || !a->has_snapshot || !a->snapshot.healthy) continue;
        Capabilities req;
        if (!d.backend.empty()) req.add(Capabilities::backend(d.backend));
        if (!d.dtype.empty()) req.add(Capabilities::dtype(d.dtype));
        if (!d.quantization.empty()) req.add(Capabilities::quantization(d.quantization));
        if (!a->snapshot.capabilities.contains_all(req)) continue;
        std::uint64_t free = a->snapshot.headroom().get(ResourceId::AcceleratorMemory);
        if (!best || free > best_free) { best = &a->snapshot; best_free = free; }
    }
    // The agent's connection thread may replace its snapshot as soon as mu_ is
    // released, so the caller gets a copy, never a pointer into the table.
    if (best == nullptr) return std::nullopt;
    return *best;
}

void Coordinator::on_agent_loss(const AgentConn& ctx) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = agents_.find(ctx.id);
    // Only the agent's current registration is fenced. A connection that was
    // already replaced by a newer registration of the same agent is stale: its
    // loss must not take the live registration down with it.
    if (it == agents_.end() || it->second.get() != &ctx || !it->second->alive) return;
    it->second->alive = false;   // fence this agent's capacity generation
    // Roll coordinator epoch so any pre-loss authority is invalidated.
    epoch_ = epoch_.next();
}

} // namespace admission_fabric
