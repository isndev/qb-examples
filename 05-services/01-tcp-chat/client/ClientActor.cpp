/**
 * @file examples/05-services/01-tcp-chat/client/ClientActor.cpp
 * @example TCP Chat Client - Client Network Actor Implementation
 * @brief Implements the `ClientActor` class, which handles network communication
 * for the TCP chat client.
 *
 * @details
 * This file provides the implementation for `ClientActor`. Its responsibilities include:
 * - Constructor initialization.
 * - `onInit()`: Registers event handlers and initiates the first connection attempt.
 * - `on(const chat::Message&)`: Processes messages received from the server via the `ChatProtocol`,
 *   displaying chat messages, authentication responses, and errors.
 * - `on(qb::io::async::event::disconnected const&)`: Handles disconnections and schedules
 *   reconnection attempts via `scheduleReconnect()`.
 * - `connect()`: Uses `qb::io::async::tcp::connect` to establish a connection to the server.
 * - `onConnected()`: Configures the transport and protocol upon successful connection and triggers authentication.
 * - `onConnectionFailed()`: Handles connection failures and schedules retries.
 * - `authenticate()`: Sends an authentication request to the server.
 * - `sendChat(const std::string&)`: Sends a chat message if connected and authenticated.
 * - `disconnect()`: Initiates a clean disconnection.
 * - `on(const ChatInputEvent&)`: Receives input from the `InputActor` and calls `sendChat()`.
 *
 * QB Features Demonstrated (in context of this implementation):
 * - `qb::Actor` methods: `onInit()`, `on(...)` handlers, `id()`.
 * - `qb::io::use<ClientActor>::tcp::client<>` inherited methods: `transport()`, `in()`, `out()`, `switch_protocol()`, `start()`.
 * - `qb::io::async::tcp::connect`: For initiating non-blocking TCP connections.
 * - `spawn(...)` + `co_await ctx.sleep(d)`: For scheduling delayed actions (reconnection) with a
 *   timer the actor's cancellation scope owns.
 * - `qb::io::cout`, `qb::io::cerr`: Thread-safe console output.
 * - Event-driven logic for network events and inter-actor communication.
 */

#include "ClientActor.h"

/**
 * @brief Constructs client actor with required configuration
 *
 * Initializes the actor with immutable configuration:
 * - Username for authentication
 * - Input actor for UI integration
 * - Server URI for connection
 */
ClientActor::ClientActor(std::string username, qb::ActorId input_actor, qb::io::uri server_uri)
    : _username(std::move(username))
    , _input_actor(input_actor)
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
    registerEvent<ChatInputEvent>(*this);
    registerEvent<ReconnectTickEvent>(*this);
    registerEvent<ConnectedEvent>(*this);
    connect();
    co_return true;
}

/**
 * @brief Processes incoming server messages
 *
 * Message handling by type:
 * - AUTH_RESPONSE: Updates authentication state
 * - CHAT_MESSAGE: Displays chat content
 * - ERROR: Shows error notifications
 *
 * All messages are displayed to the user with appropriate formatting.
 *
 * @param msg The received protocol message
 */
void
ClientActor::on(const chat::Message &msg) {
    switch (msg.type) {
        case chat::MessageType::AUTH_RESPONSE:
            qb::io::cout() << "Server: " << msg.payload << std::endl;
            _authenticated = true;
            break;

        case chat::MessageType::CHAT_MESSAGE:
            qb::io::cout() << msg.payload << std::endl;
            break;

        case chat::MessageType::ERROR:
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
 * 2. Resets authentication
 * 3. Notifies user
 * 4. Initiates reconnection if enabled
 */
void
ClientActor::on(qb::io::async::event::disconnected const &) {
    qb::io::cout() << "Disconnected from server" << std::endl;
    _connected     = false;
    _authenticated = false;

    if (_should_reconnect) {
        scheduleReconnect();
    }
}

/**
 * @brief Runs one reconnection attempt once the delay has elapsed
 *
 * This is an ordinary event handler, so it runs on the actor's own thread and only while the
 * actor is alive — which is the whole reason the delay is served by a coroutine that pushes
 * an event rather than by a timer that calls back into `this`.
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
 * actor is killed, so it fires against a destroyed object — and a `if (!is_alive()) return;`
 * guard does not save it, because reading `is_alive()` is already the read of freed memory.
 * AddressSanitizer reports it as `heap-use-after-free` when the timing lines up, and says
 * nothing at all when it does not, which is why the shape survived so long.
 *
 * `spawn()` runs the body inside this actor's cancellation scope, and `ctx.sleep(d)` routes that
 * scope's token — so killing the actor cancels the sleep and unwinds the coroutine instead of
 * leaving a timer pointed at a corpse. The body captures the delay BY VALUE and touches no actor
 * state; `ctx.push` addresses the actor by id, which is safe whether or not it still exists.
 */
void
ClientActor::scheduleReconnect() {
    spawn([delay = std::chrono::duration_cast<qb::duration>(RECONNECT_DELAY)](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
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
    const auto timeout = std::chrono::duration_cast<qb::duration>(CONNECT_TIMEOUT);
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
 * 4. Starts authentication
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

    // Begin authentication sequence
    authenticate();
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
 * @brief Sends authentication request
 *
 * Creates and sends AUTH_REQUEST message with:
 * - Client username
 * - Protocol formatting
 * - QB's message routing
 */
void
ClientActor::authenticate() {
    chat::Message auth;
    auth.type    = chat::MessageType::AUTH_REQUEST;
    auth.payload = _username;
    *this << auth;
}

/**
 * @brief Sends chat message to server
 *
 * Message processing:
 * 1. Validates connection state
 * 2. Checks authentication
 * 3. Creates protocol message
 * 4. Routes to server
 *
 * @param message Content to send
 */
void
ClientActor::sendChat(const std::string &message) {
    if (!_connected) {
        qb::io::cout() << "Not connected to server. Message discarded." << std::endl;
        return;
    }

    if (!_authenticated) {
        qb::io::cout() << "Not authenticated. Message discarded." << std::endl;
        return;
    }

    chat::Message msg;
    msg.type    = chat::MessageType::CHAT_MESSAGE;
    msg.payload = message;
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
 * Converts ChatInputEvent to protocol message and:
 * 1. Validates states
 * 2. Formats message
 * 3. Sends to server
 *
 * @param evt The input event from InputActor
 */
void
ClientActor::on(const ChatInputEvent &evt) {
    sendChat(evt.message);
}