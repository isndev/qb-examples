/**
 * @file src/actors/websocket_handler.cpp
 * @brief WebSocketHandler (coroutine Redis Pub/Sub) + WsSession implementations.
 */

#include "actors/websocket_handler.h"
#include <qb/io.h>
#include <qb/system/time.h>
#include "actors/task_manager.h"

namespace taskmanager {
namespace actors {

// ─── WsSession ────────────────────────────────────────────────────────────────

/**
 * Parses the inbound WebSocket text frame as JSON and replies with an ACK.
 * Malformed payloads are silently discarded (closing the socket is the only way
 * to signal a protocol error over WS, which would be too aggressive here).
 */
void
WsSession::on(ws_protocol::message &&msg) {
    try {
        auto json = qb::json::parse(msg.ws.data().view());
        qb::io::cout() << "[WsSession " << id() << "] rx type=" << json.value("type", "unknown") << '\n';

        send_json({{"type", "ack"}, {"received", json.value("type", "unknown")}, {"timestamp", qb::unix_nanos(qb::wall_now())}});
    } catch (const std::exception &e) {
        qb::io::cerr() << "[WsSession " << id() << "] parse error: " << e.what() << '\n';
    }
}

/** Serialises @p msg to a JSON string and sends it as a WebSocket text frame. */
void
WsSession::send_json(const qb::json &msg) {
    qb::http::ws::MessageText text;
    text << msg.dump();
    *this << text;
}

// ─── WebSocketHandler ─────────────────────────────────────────────────────────

WebSocketHandler::WebSocketHandler(TaskManager &manager, qb::io::uri redis_uri)
    : _manager(manager)
    , _redis_uri(std::move(redis_uri))
    , _sub(std::make_shared<qb::redis::tcp::co_consumer>(_redis_uri)) {}

/**
 * Connect the coroutine subscriber and subscribe to `tasks:events`.
 * Awaited from TaskManager::onInit() — a failure aborts the actor's activation.
 */
qb::io::async::task<bool>
WebSocketHandler::connect_subscriber() {
    if (!co_await _sub->connect()) {
        qb::io::cerr() << "[WebSocketHandler] Redis SUB connect failed\n";
        co_return false;
    }
    auto sub = co_await _sub->subscribe(std::string{"tasks:events"});
    if (!sub.ok()) {
        qb::io::cerr() << "[WebSocketHandler] subscribe failed: " << sub.error() << '\n';
        co_return false;
    }
    qb::io::cout() << "[WebSocketHandler] subscribed to tasks:events\n";
    co_return true;
}

namespace {
qb::io::async::task<void>
consume_messages(WebSocketHandler *handler, std::shared_ptr<qb::redis::tcp::co_consumer> sub, qb::io::async::cancellation_token stop) {
    while (auto msg = co_await sub->receive()) {
        if (stop.is_cancelled())
            break;
        if (msg->is_gap()) { // a full queue (or a reconnection) dropped events: clients re-read state on their own
            qb::io::cerr() << "[WebSocketHandler] Redis events lost (" << qb::io::gap_reason_name(msg->gap.reason) << ", " << msg->gap.lost
                           << " dropped)\n";
            continue;
        }
        try {
            auto data = qb::json::parse(msg->payload);
            qb::io::cout() << "[WebSocketHandler] broadcast action=" << data.value("action", "?") << "  clients=" << handler->client_count()
                           << '\n';
            handler->broadcast_to_all(data);
        } catch (const std::exception &e) {
            qb::io::cerr() << "[WebSocketHandler] malformed payload: " << e.what() << '\n';
        }
    }
    // A channel awaiter may return an already committed value even after its channel dies.
    // Keep this tail independent of WebSocketHandler: the owning actor may be gone.
    qb::io::cout() << "[WebSocketHandler] consume loop ended\n";
}
} // namespace

/** Copy the subscriber into the coroutine frame while this component is alive. */
qb::io::async::task<void>
WebSocketHandler::consume_loop(qb::io::async::cancellation_token stop) {
    return consume_messages(this, _sub, std::move(stop));
}

/** Drop the subscriber link, which ends consume_loop() — see the loop's tail. */
void
WebSocketHandler::shutdown() {
    _sub->disconnect();
}

/** Called by io_handler whenever a new WsSession becomes fully active. */
void
WebSocketHandler::on(WsSession &session) {
    qb::io::cout() << "[WebSocketHandler] WS session active: " << session.id() << "  total=" << client_count() << '\n';
}

/**
 * Performs the HTTP → WebSocket protocol upgrade on the extracted socket:
 * register the socket as a WsSession, run the WS handshake (filling the 101
 * response), and write it on the wire. On a bad handshake the response is a 400:
 * it is written too, and the session closes once it is delivered.
 */
bool
WebSocketHandler::upgrade_connection(qb::io::tcp::socket &&sock, const qb::http::Request &request, qb::http::Response &response) {
    auto *ws_session = registerSession(std::move(sock));
    if (!ws_session) {
        qb::io::cerr() << "[WebSocketHandler] upgrade failed (the session limit, or on(WsSession&) threw)\n";
        return false;
    }

    try {
        if (ws_session->switch_protocol<WsSession::ws_protocol>(*ws_session, request, response)) {
            *ws_session << response;
            qb::io::cout() << "[WebSocketHandler] upgrade OK: " << ws_session->id() << '\n';
            return true;
        }
        // Refused: switch_protocol() left a 400 in the response. The client reads why, then the session closes.
        *ws_session << response;
        ws_session->close_after_deliver();
    } catch (...) {
        ws_session->disconnect();
        throw;
    }

    qb::io::cerr() << "[WebSocketHandler] upgrade failed (bad handshake)\n";
    return false;
}

/**
 * Serialises @p data once and streams it as a text frame to every WsSession.
 * `stream()` comes solely from the io_handler base now (the Redis subscriber is a
 * member, not a base), so there is no ambiguity.
 */
void
WebSocketHandler::broadcast_to_all(const qb::json &data) {
    qb::http::ws::MessageText text;
    text << data.dump();
    this->stream(text);
}

} // namespace actors
} // namespace taskmanager
