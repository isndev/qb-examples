/**
 * @file examples/05-services/02-pubsub-broker/client/ClientActor.cpp
 * @example Message Broker Client - Client Network Actor Implementation
 * @brief Implements the `ClientActor` for the message broker client, handling
 *        network interactions and command processing.
 *
 * @details
 * This file provides the `ClientActor` implementation.
 * - `onInit()`: Registers for `BrokerInputEvent` and initiates server connection.
 * - `on(const broker::Message&)`: Processes messages from the server (responses, published messages,
 *   errors) parsed by `BrokerProtocol`, and displays them.
 * - `on(qb::io::async::event::disconnected const&)`: Handles disconnections, scheduling reconnection.
 * - `connect()`, `onConnected()`, `onConnectionFailed()`: Manage the TCP connection lifecycle
 *   using `qb::io::async::tcp::connect`.
 * - `sendSubscribe()`, `sendUnsubscribe()`, `sendPublish()`: Methods to construct and send
 *   protocol messages to the server for the respective operations.
 * - `disconnect()`: Initiates a clean client-side disconnection.
 * - `on(const BrokerInputEvent&)`: Receives raw command strings from `InputActor` and calls
 *   `processCommand()`.
 * - `processCommand()`: Parses the command string (e.g., "SUB topic", "PUB topic message")
 *   and invokes the appropriate send method (e.g., `sendSubscribe()`).
 *
 * QB Features Demonstrated (in context of this implementation):
 * - `qb::Actor` methods for event handling and state.
 * - `qb::io::use<ClientActor>::tcp::client<>` for TCP operations.
 * - `qb::io::async::tcp::connect` for non-blocking connection.
 * - `spawn(...)` + `co_await ctx.sleep(d)` for scheduling reconnections with a timer the actor's
 *   cancellation scope owns.
 * - `qb::io::cout`, `qb::io::cerr` for output.
 * - Sending messages via custom protocol: `*this << broker_message_object;`.
 */

#include "ClientActor.h"
#include <cctype>
#include <chrono>
#include <iostream>
#include <sstream>

/**
 * @brief Constructs client actor with required configuration
 *
 * Initializes the actor with immutable configuration:
 * - Input actor for UI integration
 * - Server URI for connection
 */
ClientActor::ClientActor(qb::ActorId input_actor, qb::io::uri server_uri)
    : _input_actor(input_actor)
    , _server_uri(std::move(server_uri)) {}

/**
 * @brief Initializes the client actor system
 *
 * Setup sequence:
 * 1. Registers the event handlers
 * 2. Initiates server connection
 */
qb::io::async::task<bool>
ClientActor::onInit() {
    qb::io::cout() << "ClientActor initialized with ID: " << id() << std::endl;
    registerEvent<BrokerInputEvent>(*this);
    registerEvent<ReconnectTickEvent>(*this);
    registerEvent<ConnectedEvent>(*this);
    connect();
    co_return true;
}

/**
 * @brief Processes incoming server messages
 *
 * Message handling by type:
 * - RESPONSE: Command responses
 * - MESSAGE: Topic messages from subscriptions
 * - ERROR: Error notifications
 *
 * All messages are displayed to the user with appropriate formatting.
 *
 * @param msg The received protocol message
 */
void
ClientActor::on(const broker::Message &msg) {
    switch (msg.type) {
        case broker::MessageType::RESPONSE:
            qb::io::cout() << "Server: " << msg.payload << std::endl;
            break;

        case broker::MessageType::MESSAGE:
            qb::io::cout() << "Message: " << msg.payload << std::endl;
            break;

        case broker::MessageType::ERROR:
            qb::io::cerr() << "Error: " << msg.payload << std::endl;
            break;

        default:
            qb::io::cerr() << "Unknown message type: " << static_cast<int>(msg.type) << std::endl;
            break;
    }
}

/**
 * @brief Handles connection loss events
 *
 * Recovery process:
 * 1. Updates connection state
 * 2. Notifies user
 * 3. Initiates reconnection if enabled
 */
void
ClientActor::on(qb::io::async::event::disconnected const &) {
    qb::io::cout() << "Disconnected from server" << std::endl;
    _connected = false;

    if (_should_reconnect) {
        scheduleReconnect();
    }
}

/**
 * @brief Runs one reconnection attempt once the delay has elapsed
 *
 * This is an ordinary event handler, so it runs on the actor's own thread and only while the
 * actor is alive — which is the whole reason the delay is served by a coroutine that pushes an
 * event rather than by a timer that calls back into `this`.
 */
void
ClientActor::on(const ReconnectTickEvent &) {
    if (!_should_reconnect)
        return;

    qb::io::cout() << "Attempting to reconnect..." << std::endl;
    connect();
}

/**
 * @brief Waits RECONNECT_DELAY, then wakes this actor with a ReconnectTickEvent
 *
 * WHY NOT `qb::io::async::callback([this]{ connect(); }, RECONNECT_DELAY)`. That overload heap-
 * allocates a `Timeout` owned by the event loop, NOT by the actor. Nothing cancels it when the
 * actor is killed, so it fires against a destroyed object — and an `if (!is_alive()) return;`
 * guard does not save it, because reading `is_alive()` is already the read of freed memory.
 *
 * `spawn()` runs the body inside this actor's cancellation scope and `ctx.sleep(d)` routes that
 * scope's token, so killing the actor cancels the sleep and unwinds the coroutine. The body
 * captures the delay BY VALUE and touches no actor state; `ctx.push` addresses the actor by id,
 * which is safe whether or not it still exists.
 */
void
ClientActor::scheduleReconnect() {
    spawn([delay = std::chrono::duration_cast<qb::duration>(std::chrono::duration<double>(RECONNECT_DELAY))](
              qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
        co_await ctx.sleep(delay);
        ctx.template push<ReconnectTickEvent>();
    });
}

/**
 * @brief Initiates server connection
 *
 * WHY NOT `connect(uri, [this](qb::io::tcp::socket socket) { ... }, CONNECT_TIMEOUT)`. That overload
 * hands the callback to a connector the event loop owns, NOT the actor. An actor killed during the
 * attempt is destroyed at once; the callback still runs, up to CONNECT_TIMEOUT later, on what it was.
 *
 * The attempt is awaited in a coroutine instead. It holds values only, and its outcome comes back as
 * a `ConnectedEvent`, which only a live actor receives.
 */
void
ClientActor::connect() {
    const auto timeout = std::chrono::duration_cast<qb::duration>(std::chrono::duration<double>(CONNECT_TIMEOUT));
    spawn([uri = _server_uri, timeout](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
        auto socket = co_await qb::io::async::tcp::connect<qb::io::transport::tcp>(uri, timeout);
        if (ctx.cancelled())
            co_return; // the actor is gone; the socket, if there is one, closes here
        ctx.push<ConnectedEvent>(socket ? std::make_shared<qb::io::tcp::socket>(std::move(*socket)) : nullptr);
    });
}

/**
 * @brief Takes the outcome of a connection attempt
 *
 * An ordinary event handler: it runs on the actor's own thread and only while the actor is alive.
 */
void
ClientActor::on(const ConnectedEvent &event) {
    if (event.socket) {
        onConnected(std::move(*event.socket));
    } else {
        onConnectionFailed();
    }
}

/**
 * @brief Sets up successful connection
 *
 * Setup sequence:
 * 1. Updates connection state
 * 2. Configures transport
 * 3. Initializes protocol
 *
 * @param socket The connected socket from QB framework
 */
void
ClientActor::onConnected(qb::io::tcp::socket &&socket) {
    qb::io::cout() << "Connected to server" << std::endl;
    _connected = true;

    // Configure the connection
    this->transport().close();
    this->in().reset();
    this->out().reset();
    this->transport() = std::move(socket);
    this->template switch_protocol<Protocol>(*this);
    this->start();
}

/**
 * @brief Handles connection failures
 *
 * Recovery process:
 * 1. Notifies user
 * 2. Schedules reconnection if enabled
 */
void
ClientActor::onConnectionFailed() {
    qb::io::cout() << "Connection failed" << std::endl;
    if (_should_reconnect) {
        scheduleReconnect();
    }
}

/**
 * @brief Sends a subscribe message to the server
 *
 * Message processing:
 * 1. Validates connection state
 * 2. Creates protocol message
 * 3. Routes to server
 *
 * @param topic Topic to subscribe to
 */
void
ClientActor::sendSubscribe(const std::string &topic) {
    if (!_connected) {
        qb::io::cout() << "Not connected to server. Command discarded." << std::endl;
        return;
    }

    broker::Message msg;
    msg.type    = broker::MessageType::SUBSCRIBE;
    msg.payload = topic;
    *this << msg;
}

/**
 * @brief Sends an unsubscribe message to the server
 *
 * Message processing:
 * 1. Validates connection state
 * 2. Creates protocol message
 * 3. Routes to server
 *
 * @param topic Topic to unsubscribe from
 */
void
ClientActor::sendUnsubscribe(const std::string &topic) {
    if (!_connected) {
        qb::io::cout() << "Not connected to server. Command discarded." << std::endl;
        return;
    }

    broker::Message msg;
    msg.type    = broker::MessageType::UNSUBSCRIBE;
    msg.payload = topic;
    *this << msg;
}

/**
 * @brief Sends a publish message to the server
 *
 * Message processing:
 * 1. Validates connection state
 * 2. Creates protocol message
 * 3. Routes to server
 *
 * @param topic Topic to publish to
 * @param message Message content
 */
void
ClientActor::sendPublish(const std::string &topic, const std::string &message) {
    if (!_connected) {
        qb::io::cout() << "Not connected to server. Command discarded." << std::endl;
        return;
    }

    broker::Message msg;
    msg.type    = broker::MessageType::PUBLISH;
    msg.payload = topic + " " + message;
    *this << msg;
}

/**
 * @brief Initiates clean disconnection
 *
 * Shutdown sequence:
 * 1. Disables reconnection
 * 2. Ends the active connection
 * 3. State cleanup handled by the disconnected event
 */
void
ClientActor::disconnect() {
    _should_reconnect = false;
    // The I/O object's own disconnect(), which this method hides: the object ends, and on(disconnected) is told.
    // transport().close() called here would close the socket and tell the object nothing.
    if (_connected)
        qb::io::use<ClientActor>::tcp::client<>::disconnect();
}

/**
 * @brief Processes user input events
 *
 * Command parsing:
 * 1. Extracts command type
 * 2. Routes to appropriate handler
 * 3. Provides feedback
 *
 * @param evt The input event from InputActor
 */
void
ClientActor::on(const BrokerInputEvent &evt) {
    processCommand(evt.command);
}

/**
 * @brief Parses and handles user commands
 *
 * Command format:
 * - SUB <topic> - Subscribe to a topic
 * - UNSUB <topic> - Unsubscribe from a topic
 * - PUB <topic> <message> - Publish to a topic
 *
 * @param command The command string to process
 */
void
ClientActor::processCommand(const std::string &command) {
    std::istringstream iss(command);
    std::string        cmd, topic, message_part;

    // Read command type (SUB, UNSUB, PUB)
    if (!(iss >> cmd)) {
        qb::io::cerr() << "Invalid command format" << std::endl;
        return;
    }

    // Convert to uppercase for case-insensitive comparison
    for (auto &c : cmd)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    // Handle command based on type
    if (cmd == "SUB" || cmd == "SUBSCRIBE") {
        if (!(iss >> topic)) {
            qb::io::cerr() << "Missing topic. Format: SUB <topic>" << std::endl;
            return;
        }
        sendSubscribe(topic);
    } else if (cmd == "UNSUB" || cmd == "UNSUBSCRIBE") {
        if (!(iss >> topic)) {
            qb::io::cerr() << "Missing topic. Format: UNSUB <topic>" << std::endl;
            return;
        }
        sendUnsubscribe(topic);
    } else if (cmd == "PUB" || cmd == "PUBLISH") {
        if (!(iss >> topic)) {
            qb::io::cerr() << "Missing topic. Format: PUB <topic> <message>" << std::endl;
            return;
        }

        // Read the rest of the line as message
        std::string message;
        std::getline(iss >> std::ws, message);

        if (message.empty()) {
            qb::io::cerr() << "Missing message. Format: PUB <topic> <message>" << std::endl;
            return;
        }

        sendPublish(topic, message);
    } else {
        qb::io::cerr() << "Unknown command. Valid commands: SUB, UNSUB, PUB" << std::endl;
    }
}
