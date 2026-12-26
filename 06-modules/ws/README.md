# QB WebSocket Chat Examples

These examples demonstrate advanced WebSocket usage with the QB Actor Framework, showcasing separated architectures,
transport extraction, and real-time communication patterns.

- **`01-chat-server.cpp`** - Chat server with HTTP/WebSocket separation
- **`02-chat-client.cpp`** - Command-line WebSocket chat client
- **`03-coro-session.cpp`** - The same server side written as ONE coroutine (`coro_session`) — see below
- **`04-coro-client.cpp`** - The client as a coroutine (`coro_client` / `coro_client_secure`) — see below

All four declare `REQUIRES ssl` and are **not created at all** in an SSL-off build: `ws/ws.h` `#error`s
without OpenSSL, because the handshake needs SHA-1 + base64.

## 🎯 Key Concepts Demonstrated

- **Responsibility Separation**: Using distinct Actors for HTTP and WebSocket concerns.
- **Transport Extraction**: Seamlessly handing off a live TCP connection from one handler to another.
- **Protocol Switching**: Dynamically upgrading a connection from HTTP to the WebSocket protocol.
- **Dual Actor Architecture**: Building complex applications by composing specialized actors.
- **Event-Driven Communication**: Using asynchronous events for inter-actor messaging.

---

## 🏗️ Server Architecture (`01-chat-server.cpp`)

This example uses a powerful pattern where the HTTP Server and WebSocket Server are two distinct actors, providing a
clean separation of concerns.

### Architectural Flow

The following diagram illustrates how a client's request to upgrade to WebSocket is handled by transferring the
connection from the `HttpServer` to the `ChatServer`.

```mermaid
sequenceDiagram
    participant Client
    participant HttpServer
    participant ChatServer
    participant ChatSession

    Client->>+HttpServer: HTTP GET /ws (Upgrade Request)
    HttpServer->>HttpServer: extractSession()
    Note right of HttpServer: IO Transport separated from HTTP session
    HttpServer->>ChatServer: push<TransferToWebSocketEvent>(transport, req, res)
    ChatServer->>+ChatSession: registerSession(transport)
    Note over ChatSession: New session created with existing connection
    ChatSession->>ChatSession: switch_protocol<ws_protocol>()
    Note over ChatSession: Handshake validated, response populated
    ChatSession-->>-Client: HTTP 101 Switching Protocols
    Client-->>ChatSession: WebSocket Frames
    ChatSession-->>Client: WebSocket Frames
```

### 1. `HttpServer`: The Public Gateway

The `HttpServer` acts as the entry point. It serves static files (the web UI) and API endpoints. When it receives a
request on `/ws`, its only job is to forward the connection to the `ChatServer`.

```cpp
class HttpServer : public qb::Actor,
                   public qb::http::use<HttpServer>::template server<HttpSession> {
private:
    qb::ActorId _chat_server_id;

public:
    // Since qb 3.0 onInit() is a COROUTINE. `bool onInit()` will not compile.
    qb::io::async::task<bool> onInit() override {
        // ... setup for static files and other routes ...

        // This route handles the WebSocket upgrade request.
        router().get("/ws", [this](auto ctx) {
            // 🔑 TRANSPORT EXTRACTION!
            // This pulls the underlying socket connection out of the HTTP session.
            auto [transport, success] = extractSession(ctx->session()->id());

            if (success) {
                // Transfer the live connection to the ChatServer via an actor event.
                auto &event = push<TransferToWebSocketEvent>(_chat_server_id);
                event.data->transport = std::move(transport);
                event.data->request = std::move(ctx->request());
                event.data->response = std::move(ctx->response());
            }
        });

        router().compile();
        listen({"tcp://0.0.0.0:" + std::to_string(_port)});
        start();
        co_return true;   // NOT `return true;`
    }
};
```

> The real definitions are `01-chat-server.cpp:370-371` and `:607-608`, and `02-chat-client.cpp:154-155` and
> `:643-644` — all four are `qb::io::async::task<bool> onInit() override`.

### 2. `ChatServer`: The WebSocket Specialist

The `ChatServer` is a pure `io_handler` that knows nothing about HTTP routing. Its sole purpose is to manage WebSocket
clients.

```cpp
class ChatServer : public qb::Actor,
                   public qb::io::use<ChatServer>::tcp::io_handler<ChatSession> {
public:
    qb::io::async::task<bool> onInit() override {
        registerEvent<TransferToWebSocketEvent>(*this);
        co_return true;
    }

    void on(TransferToWebSocketEvent& event) {
        // 🎯 RECEIVING TRANSFERRED TRANSPORT
        // registerSession returns nullptr (and closes the transport) when the
        // io_handler session limit is reached — null-check before use.
        auto* chat_session = registerSession(std::move(event.data->transport));
        if (!chat_session)
            return;

        // 🔄 PROTOCOL SWITCHING
        // switch_protocol attempts the handshake. It returns true on success
        // and populates the response object with the "101 Switching Protocols" reply.
        if (chat_session->switch_protocol<ChatSession::ws_protocol>(*chat_session, event.data->request, event.data->response)) {
            // Handshake successful, send the response to the client to finalize.
            *chat_session << event.data->response;
            chat_session->mark_connected(); // only accepted handshakes can decrement later
            ++_connected_users;
        } else {
            // Handshake refused: the response holds a 400 now. Send it, close once it is delivered.
            *chat_session << event.data->response;
            chat_session->close_after_deliver();
        }
    }
};
```

`mark_connected()` records the accepted handshake on the session. Its disconnect hook
decrements the counter only once for that accepted session; a failed upgrade does not
count as a connected user. A refused handshake is answered: `switch_protocol` leaves a `400 Bad Request`
in the response, and `close_after_deliver()` ends the session once it is written -- `disconnect()` there
would close with the answer unsent.

### 3. `ChatSession`: The Individual Connection Handler

Each connected WebSocket client is managed by a `ChatSession` instance.

```cpp
class ChatSession : public qb::io::use<ChatSession>::tcp::client<ChatServer> {
public:
    using ws_protocol = qb::http::ws::protocol<ChatSession>;

    ChatSession(ChatServer &server) : client(server) {
        init_message_handlers(); // Setup dispatch map
    }

    void on(ws_protocol::message &&event) {
        // ... process incoming WebSocket messages ...
    }

    void on(qb::io::async::event::disconnected &&) {
        // Notify peers while ChatServer still owns its session registry.
    }
};
```

The session destructor does not broadcast. Normal connection loss announces one departure
before the server removes that session; server shutdown only releases its sessions. The
`check-chat-shutdown.py` run covers 0, 1 and 2 announced clients at SIGTERM, one ordinary
departure among two clients, and a connected but unannounced client. The example writes
through `qb::io::cout()` / `qb::io::cerr()` so startup and worker output remain synchronized.

The browser chat displays each accepted message from the server's echo, including the sender's.
An optional, short `client_message_id` is echoed back so that tab can style **its own** message;
the visible username is never treated as a session identity. Two tabs named `User` therefore
both display the same broadcast exactly once. The UI keeps one reconnect timer, checks the
socket again when it fires, and ignores callbacks from an older socket; returning to a visible
tab cannot replace a connection already open or connecting.

---

## 💻 Client Architecture (`02-chat-client.cpp`)

The client uses a similar dual-actor architecture to separate network logic from UI logic.

- **`WebSocketClientActor`**: Handles the WebSocket connection, handshake, and message serialization/deserialization.
- **`CommandLineActor`**: Manages user input from `stdin` and displays messages received from the
  `WebSocketClientActor`.

`main` owns the cancellable `LineSource` and stops it after the engine joins. The command actor
only polls ready lines and terminal events every 50 ms; it never waits for `stdin` or joins the
reader on an actor core. `/quit`, EOF, input errors and signals request the same bounded actor
shutdown, even while a partial input line remains open.
An optional URL argument triggers one connection after the WebSocket actor announces its ID.
It uses the same `/connect` path as typed input; URLs over 256 bytes are rejected before the
bounded connection event is created.
The network actor resolves DNS through its actor-scoped offload pool, then connects through
the non-blocking endpoint-list connector with a five-second TCP deadline. A separate five-second
connection-intent deadline also ends a stalled DNS lookup or handshake, clears the connecting
state and permits `/connect` again; a late resolver result cannot install its old socket. Its
core can still process username and shutdown events while a resolver or peer is slow.

The command client displays a chat line only when the server echoes it, including the sender's;
an unconnected send displays an error without claiming that the message was delivered.
When the server sends Close, the manual client echoes its validated payload in a masked Close
frame. While that frame is still being written, `/connect` is refused; after the socket closes,
a later `/connect` clears the old buffers and WebSocket parser, installs a fresh HTTP parser and
handshake key, and announces the user again. A typed `/disconnect` also closes the socket first.
On `/quit`, EOF, input error, SIGINT or SIGTERM while connected, the client sends one
**masked** Close frame and waits for the peer's echo or transport teardown before ending the
actor. A two-second deadline forces teardown if the peer stays silent, so shutdown stays bounded
even when output cannot drain.
`check-chat-shutdown.py --build-dir <build>` checks the peer-initiated Close reply,
reconnect, a full send buffer before Close and the masked `/quit` Close against a loopback peer.
`check-interactive-stdin-shutdown.py --build-dir <build>` checks bounded client exit on
`/quit`, EOF and SIGTERM with an open or partial console line.

---

## 🎨 Patterns and Best Practices

### 1. Clean Message Dispatch

Using a map of function pointers is a clean and scalable way to handle different message types received from the client.

```cpp
class ChatSession {
    qb::unordered_map<std::string, std::function<void(const qb::json&)>> _handlers;

    void init_message_handlers() {
        _handlers["message"] = [this](const qb::json& msg) { /* ... */ };
        _handlers["username_update"] = [this](const qb::json& msg) { /* ... */ };
    }

    void on(ws_protocol::message &&event) {
        auto data = qb::json::parse(event.ws.data().view());
        auto type = data.value("type", "");

        if (auto it = _handlers.find(type); it != _handlers.end()) {
            it->second(data);
        } else {
            send_error("Unknown message type: " + type);
        }
    }
};
```

### 2. Efficient Broadcasting

The `io_handler` base class provides `stream_if()` to select sessions for a broadcast. It snapshots
their `shared_ptr`s so a session remains alive during iteration, and reuses snapshot storage across
broadcasts. It then writes the message to each selected session with `operator<<`: WebSocket bytes
are serialized into each recipient's own output buffer. This does not share encoded bytes or
eliminate a per-recipient copy. Measure allocations and bytes per recipient before changing that
ownership model.

```cpp
class ChatServer : public qb::io::use<ChatServer>::tcp::io_handler<ChatSession> {
    void broadcast_to_all(const std::string& message) {
        qb::http::ws::MessageText ws_msg;
        ws_msg << message;

        // Send to all connected sessions.
        stream_if([](const ChatSession& session) {
            return true;
        }, ws_msg);
    }

    void broadcast_except(const std::string& message, ChatSession* exclude) {
        qb::http::ws::MessageText ws_msg;
        ws_msg << message;

        // Send to all sessions except the excluded one.
        stream_if([exclude](const ChatSession& session) {
            return &session != exclude;
        }, ws_msg);
    }
};
```

### 3. WebSocket Frame Type Handling

Your `on(ws_protocol::message&&)` handler receives all data frames. To correctly distinguish between Text and Binary
types, you must check the opcode from the raw frame header.

```cpp
class WebSocketSession {
public:
    using ws_protocol = qb::http::ws::protocol<WebSocketSession>;

    // Handle Text and Binary messages
    void on(ws_protocol::message &&event) {
        // Mask the FIN bit to get the raw opcode.
        const auto opcode = event.ws.fin_rsv_opcode & 0x0F;

        if (opcode == qb::http::ws::opcode::_Text) { // Use the raw enum `_Text`
            handle_text_message(std::string_view(event.data, event.size));
        } else if (opcode == qb::http::ws::opcode::_Binary) {
            handle_binary_message({event.data, event.size});
        }
    }

    // Handle a close frame from the client
    void on(ws_protocol::close &&event) {
        // `CloseStatus` is a SCOPED enum (`enum class CloseStatus : std::uint16_t`,
        // qbm/http/src/qbm/http/ws/ws.h:215) — there is no implicit conversion, so the cast
        // is required. `opcode` above is a plain `enum opcode : unsigned char` (ws.h:79),
        // which is why THAT comparison needs no cast.
        uint16_t status = static_cast<uint16_t>(qb::http::ws::CloseStatus::Normal);
        std::string_view reason;

        // The status and reason are in the payload.
        if (event.size >= 2) {
            const unsigned char* payload = reinterpret_cast<const unsigned char*>(event.data);
            status = (payload[0] << 8) | payload[1];
            if (event.size > 2) {
                reason = std::string_view(event.data + 2, event.size - 2);
            }
        }
        std::cout << "Close frame received. Status: " << status << ", Reason: " << reason << std::endl;
        // The framework handles closing the connection automatically.
    }
};
```

---

## 🚀 Building and Running

### 1. Build the Examples

```bash
# From the superproject root, which force-enables QB_BUILD_EXAMPLES
cmake --preset release
cmake --build --preset release --target qb-example-modules-ws-chat-server
cmake --build --preset release --target qb-example-modules-ws-chat-client
```

### 2. Run the Server

```bash
./build/presets/release/examples/06-modules/ws/qb-example-modules-ws-chat-server --port 8080
```

No `--static-root` is needed: the build stages `resources/chat/` next to the binary and the server
resolves its default `./resources/chat` against the executable's own directory
(`qb::io::sys::resolve_resource`, `01-chat-server.cpp:779`), so it runs from any working directory.
An explicit `--static-root` is honoured and resolved the same way.

* **Web Chat**: `http://localhost:8080/`
* **WebSocket Endpoint**: `ws://localhost:8080/ws`

### 3. Run the Command-Line Client

```bash
./build/presets/release/examples/06-modules/ws/qb-example-modules-ws-chat-client
# Or connect automatically after startup:
./build/presets/release/examples/06-modules/ws/qb-example-modules-ws-chat-client ws://localhost:8080/ws
```

Then, inside the client:

```
/connect ws://localhost:8080/ws
/username MyCoolName
Hello from the command line!
/quit
```

You can run multiple clients and open the web UI to see them all communicate in real-time.

---

## 🏛️ Architecture Benefits

### **🔧 Responsibility Separation**

- **HttpServer**: Static files, API, HTTP routing
- **ChatServer**: WebSocket sessions, broadcasting
- **HttpSession**: HTTP request handling
- **ChatSession**: WebSocket connection handling

### **⚡ Performance**

- **Zero-copy** transport transfer via `extractSession()`
- **Concurrent sessions** via `io_handler<>`
- **Non-blocking I/O** throughout
- **Efficient message dispatch** with `unordered_map`

### **🧩 Modularity**

- **Easy extension** with new message types
- **Pluggable architecture** (HTTP → HTTPS, authentication, etc.)
- **Testable components** (each actor testable separately)

### **🛡️ Reliability**

- **Thread-safe by design** (actor model)
- **Graceful shutdown** handling
- **Error isolation** (actor failure doesn't affect others)

---

## 📚 Message Flow Example

```
1. Browser ──HTTP GET /ws──→ HttpServer::HttpSession
2. HttpServer ──extractSession()──→ Transport extraction  
3. HttpServer ──push<TransferEvent>()──→ ChatServer
4. ChatServer ──registerSession()──→ ChatSession created
5. ChatSession ──switch_protocol<>()──→ WebSocket upgrade
6. ChatSession ──handshake response──→ Browser
7. Browser ──WebSocket message──→ ChatSession
8. ChatSession ──parse & dispatch──→ Message handler
9. ChatSession ──broadcast via stream_if()──→ All other sessions
10. CLI Client ──receives message──→ Display in terminal
```

This architecture demonstrates **real-world patterns** for building scalable, maintainable network applications with QB!
🎉

---

## 🔗 Advanced QB Concepts Used

- **`qb::Actor`** - Actor model concurrency
- **`qb::io::use<>`** - Transport injection via CRTP
- **`qb::http::use<>`** - HTTP protocol injection
- **`extractSession()`** - Socket ownership transfer
- **`registerSession()`** - Transferred session registration
- **`switch_protocol<>()`** - Live protocol upgrade
- **`io_handler<>`** - Multi-session management
- **`stream_if()`** - Conditional broadcasting
- **`push<Event>()`** - Inter-actor messaging
- **`VirtualCore`** - Automatic CPU core distribution

---

### 3. Coroutine Session (`03-coro-session.cpp`) — **new**

* **Purpose**: the server side written as ONE coroutine. `01-chat-server` keeps the position in the
  conversation in member flags because the code cannot WAIT; `coro_session<Self, Server>` can, so the
  order becomes the control flow and the flags disappear.
* **API**: `qb::http::ws::coro_session`, `next_frame()`, `close_async()`, `set_handshake_hook()`,
  `set_pending_cap()`. The hook negotiates a subprotocol or REFUSES the upgrade by returning false.
  Its selected subprotocol must match one **whole comma-delimited token** offered by the client:
  `qb.demo.v10` and `other.qb.demo.v1` do not offer `qb.demo.v1`. Both near misses still upgrade
  successfully with no subprotocol, which the in-process client checks.
* **Three rules of the base**: `Self` must define `task<void> run()`; the base holds a `shared_ptr` for
  the coroutine's whole life, so `run()` MUST eventually return or the session leaks; and frames that
  arrive with nobody parked are buffered to `set_pending_cap()`, past which the OLDEST is dropped.
* **The fixture lives in a NAMED namespace**, and that is a rule: a framework template that spawns a
  lambda, as `coro_session` did until 3.4, gives a frame defined in a qb header a field of no-linkage
  type over an anonymous one (`-Werror=subobject-linkage` on g++, and only for some instances). It
  spawns a named coroutine since, and the convention stays: `qb/scripts/check-coro-fixture-linkage.py`
  holds it, over the test trees and `examples/`, for every template that spawns a lambda.
* **Run**: `./build/presets/release/examples/06-modules/ws/qb-example-modules-ws-coro-session`

---

### 4. Coroutine Client (`04-coro-client.cpp`) — **new**

* **Purpose**: the client side, replacing the state machine `02-chat-client` builds by hand.
* **API**: `qb::http::ws::coro_client` (and `coro_client_secure` for `wss://`), `connect`, `receive`,
  `close_async`, `set_pending_cap`, `negotiated_subprotocol`.
* **Four things that are not obvious**: `receive()` yields a TAGGED frame, and `Disconnected` is one of
  the tags — a loop that only looks at `Message` spins for ever on a dead socket. Only ONE awaiter may
  park at a time; a second throws `std::logic_error` rather than stealing the first one's frame. Frames
  arriving with nobody parked are buffered, oldest-dropped past the cap. And `connect()` on the same
  object RESETS it, so a client is reusable after a close — unlike `qb::pg::tcp::notify_co_consumer`,
  whose `receive()` channel a disconnect closes for good.
  This lesson confirms the automatic Pong at the server before judging its buffered-frame burst:
  with a cap of three, four data frames followed by Ping leave the newest two data frames and
  Ping. Its close oracle inspects the peer's actual Close code and reason; a separate raw-drop
  case shows why `close_async().ok` alone is insufficient. The one-awaiter oracle waits until
  its first receiver has reached the empty buffer, without a fixed sleep.
* **Two API notes**: `connect(std::string)` is AMBIGUOUS (`uri const&` and `string_view` overloads are
  both reachable by a user-defined conversion) — build the `qb::io::uri`. And `coro_client` is a class
  template with a defaulted transport, so a function PARAMETER of that type needs the `<>`.
* **Run**: `./build/presets/release/examples/06-modules/ws/qb-example-modules-ws-coro-client`
