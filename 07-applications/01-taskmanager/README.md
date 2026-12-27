# QB TaskManager – Expert Architecture Example (coroutine-first)

A production-grade reference project demonstrating the **QB project convention**
for building multi-actor, full-stack applications on the QB framework — written
**end-to-end with C++20 coroutines**.

Everything that touches the network is a coroutine:

- **`onInit()` is a coroutine** (`qb::io::async::task<bool>`). Each TaskManager
  `co_await`s its PostgreSQL connection, schema + prepared statements, Redis
  client, and WebSocket Redis subscriber *before activating*. While init is
  suspended the actor is **Activating**: inbound connections are stashed and
  replayed once it is fully ready — *discover-before-activate*. A failed backend
  makes `onInit` `co_return false`, so the actor never goes live half-connected.
- **Every route handler is a coroutine** (a `task<void>(ctx)` lambda passed
  directly to the router): it `co_await`s the database and Redis directly — no
  callback pyramids, no readiness flags (activation already guaranteed them).
- **Redis Pub/Sub is a coroutine loop** (`qb::redis::tcp::co_consumer`):
  `while (auto m = co_await receive()) broadcast(...)`.

---

## QB Project Convention

### The golden rule: one class = one file

Every class, actor, session type, and component lives in its own header +
optional `.cpp` file. This makes the dependency graph explicit and keeps each
translation unit focused.

---

## Directory Structure

```
01-taskmanager/
├── CMakeLists.txt
├── README.md
│
├── include/                          ← all public headers (no src pollution)
│   ├── events.h                      ← inter-actor QB events (system boundary)
│   ├── models/
│   │   └── task.h                    ← domain models: Task, TaskList, TaskEvent
│   └── actors/
│       ├── tcp_listener.h            ← TcpListener (header-only, trivial actor)
│       ├── http_session.h            ← HttpSession  (thin CRTP wrapper)
│       ├── ws_session.h              ← WsSession    (thin CRTP wrapper)
│       ├── websocket_handler.h       ← WebSocketHandler (inner component)
│       └── task_manager.h            ← TaskManager  (main actor)
│
├── src/
│   ├── main.cpp                      ← engine setup + actor topology
│   └── actors/
│       ├── task_manager.cpp          ← TaskManager lifecycle + route handlers
│       └── websocket_handler.cpp     ← WsSession + WebSocketHandler impl
│
└── resources/
    ├── init_db.sql                   ← optional schema bootstrap
    └── static/
        ├── index.html
        ├── style.css
        └── app.js
```

### File responsibility rules

| File                      | What belongs there                                           |
|---------------------------|--------------------------------------------------------------|
| `include/events.h`        | QB `struct` events crossing actor boundaries                 |
| `include/models/*.h`      | Plain data structures (serialisable, no QB deps)             |
| `include/actors/<name>.h` | Declaration only – types, method signatures, inline trivials |
| `src/actors/<name>.cpp`   | All non-trivial method bodies                                |
| `src/main.cpp`            | Engine wiring, zero business logic                           |

---

## Actor Topology

```
Core 0   TcpListener         ← dedicated accept loop
Core 1   TaskManager #0      ← HTTP io_handler + DB + Redis + WS
Core 2   TaskManager #1
Core 3   TaskManager #2
```

`src/main.cpp:59` sets `NUM_TASK_MANAGERS = 3` and `:101` places worker `i` on core `1 + (i % 4)`, so the three
managers land on cores 1, 2 and 3 — one each, no core reused. The `% 4` is the wrap-around rule and only bites at
five or more managers (`#4` would return to core 1).

```
Client TCP connect
  └─ TcpListener::on(accepted_socket)
      └─ push<NewConnectionEvent> → TaskManager (round-robin)
          └─ TaskManager::on(NewConnectionEvent)
              └─ registerSession(socket)       ← HttpSession created
                  └─ HTTP request parsed
                      └─ router().route(ctx)
                          └─ route handler     ← response sent → session closed
```

### WebSocket upgrade flow

```
GET /ws
  └─ TaskManager::handle_ws_upgrade
      ├─ reject incomplete handshake headers   ← HTTP still owns the response pipe
      └─ suppress_response + extractSession     ← transfers TCP socket from HTTP pool
          └─ WebSocketHandler::upgrade_connection(socket, req, resp)
              └─ registerSession(socket)        ← WsSession created
                  └─ switch_protocol<ws>()     ← WS handshake → 101 response, or a 400
```

Once the socket leaves the HTTP pool, the HTTP context cannot send a response over it:
the WebSocket session does. A handshake the protocol refuses there (a malformed key) is
answered with the 400, and the session closes once it is delivered.

### Real-time event flow (after a mutation)

```
POST /tasks
  └─ DB INSERT → RETURNING id
      └─ redis.incr("tasks:list:generation")  ← old cache keys become unreachable
          └─ redis.publish("tasks:events", …) ← pub/sub
              └─ co_await consumer.receive()   ← WebSocketHandler::consume_loop()
                  └─ broadcast_to_all(json)
                      └─ WsSession::send_json  × N clients
```

---

## Class Roles

### `TcpListener`  _(header-only)_

- Inherits `qb::Actor` + `qb::io::use<T>::tcp::acceptor`
- Owns the listening socket; accepts connections in a tight loop
- Round-robin dispatch via `push<NewConnectionEvent>(target_id)`
- **Never** touches HTTP; pure connection fan-out

### `HttpSession`  _(declaration only)_

- Thin CRTP wrapper: `qb::http::use<HttpSession>::session<TaskManager>`
- No application logic; the HTTP protocol machinery is in the base class
- Forward-declares `TaskManager` to break the circular dependency

### `TaskManager`  _(actor)_

- Inherits `qb::Actor` + `qb::http::use<T>::io_handler<HttpSession>`
- Owns: `qb::pg::tcp::database`, `qb::redis::tcp::client`, `WebSocketHandler`
- Registers all HTTP routes in `setup_routes()`
- **Must** call `io_handler::disconnected(id)` in its override to prevent leaks

### `WebSocketHandler`  _(inner component, not an actor)_

- Inherits `qb::io::use<T>::tcp::io_handler<WsSession>` (session pool)
- Shares ownership of a `qb::redis::tcp::co_consumer` with the receive loop (coroutine Redis SUB)
- `connect_subscriber()` is `co_await`ed from `TaskManager::onInit()`; the actor
  then spawns `consume_loop()`. `shutdown()` disconnects and closes the channel; a
  committed message can still resume after actor reap, so the loop retains the
  consumer and checks the actor's cancellation token before broadcasting.

### `WsSession`  _(declaration + impl)_

- Thin CRTP wrapper: `qb::io::use<WsSession>::tcp::client<WebSocketHandler>`
- Handles inbound frames via `on(ws_protocol::message&&)`
- Sends data via `send_json(const qb::json&)`

---

## QB Patterns Illustrated

### 1 – CRTP session types with forward declaration

```cpp
// http_session.h
class TaskManager;   // forward declaration – task_manager.h completes it

class HttpSession : public qb::http::use<HttpSession>::session<TaskManager> {
public:
    explicit HttpSession(TaskManager &mgr)
        : session(mgr) {}
};

// task_manager.h
#include "actors/http_session.h"

class TaskManager
    : public qb::Actor
    , public qb::http::use<TaskManager>::io_handler<HttpSession> {
    // ...
};
```

The base class stores `TaskManager&` (reference, not value), so a forward
declaration is enough to write `HttpSession`. It is not enough to compile it:
the constructor calls the base's, which needs `TaskManager` complete before the
end of the translation unit. Include `task_manager.h`, which defines it right
after; `http_session.h` alone is refused by the compiler.

### 2 – Inner component pattern

```cpp
// task_manager.h
class TaskManager : public qb::Actor, public qb::http::use<TaskManager>::io_handler<HttpSession> {
    // ...
    WebSocketHandler _ws_handler;   // inner component, not an actor
};
```

Components that share the same VirtualCore as their owner do **not** need to be
actors. They are plain C++ objects with QB mixin bases (io_handler, consumer).

### 3 – Session cleanup (CRITICAL)

```cpp
void TaskManager::disconnected(qb::uuid session_id) {
    // Custom logic first ...
    qb::io::cout() << "session " << session_id << " disconnected\n";

    // Then ALWAYS call the base – it erases the session from _sessions
    // and releases its shared_ptr.  Forgetting this causes a 60-second leak.
    qb::http::use<TaskManager>::io_handler<HttpSession>::disconnected(session_id);
}
```

### 4 – Coroutine DB + cache pattern

No callbacks: the handler `co_await`s Redis, then the DB on a miss, then writes
the response. A generation-keyed entry plus an atomic Lua compare-and-set prevents
an older DB snapshot from refilling the cache after a newer mutation. The following is
non-executable pseudocode: the source also handles a failed generation read by bypassing Redis,
and deletes malformed cached JSON before its PostgreSQL fallback.

```cpp
qb::io::async::task<void> TaskManager::handle_list_tasks(ctx_t ctx) {
    // 1. Read generation G, then Redis cache tasks:list:G
    auto generation_reply = co_await _redis.get(std::string(TASK_LIST_GENERATION));
    // The full handler bypasses Redis on error; abbreviated success path here.
    auto generation = generation_reply.result().value_or("0");
    auto cache_key = std::string(TASK_LIST_PREFIX) + generation;
    auto cached = co_await _redis.get(cache_key);
    if (cached.ok() && cached.result().has_value() && !cached.result()->empty()) {
        ctx->response().add_header("X-Cache", "HIT");
        auto json = qb::json::parse(*cached.result());
        json["cached"] = true;
        ctx->json(json);
        co_return;
    }

    // 2. Cache miss → DB, then cache only if generation is still G
    auto res = co_await _db->execute("select_all_tasks", qb::pg::params{});
    if (!res.ok()) { ctx->internal_server_error(res.error().what()); co_return; }

    auto json = models::TaskList(res.result(), false).to_json();
    co_await _redis.eval<long long>(std::string(CACHE_IF_CURRENT),
                                    {std::string(TASK_LIST_GENERATION), cache_key},
                                    {generation, "60", json.dump()});
    ctx->response().add_header("X-Cache", "MISS");
    ctx->json(json);
    co_return;
}
```

### 5 – Event-driven cache invalidation (coroutine)

```cpp
// After any committed mutation:
co_await _redis.incr("tasks:list:generation");             // old keys become unreachable
co_await _redis.publish("tasks:events", event_json.dump()); // notify WS clients
```

---

## Build

There is no opt-in flag. `examples/07-applications/CMakeLists.txt:43` adds this directory unconditionally, so the target exists in
any configuration of the superproject (which force-enables `QB_BUILD_EXAMPLES`). Build it by name:

```bash
# From the workspace root
cmake --preset dev
cmake --build build/presets/dev --target qb-example-applications-taskmanager -j4
```

One real gate, and it is not a flag you pass: `qb_example(... REQUIRES ssl)` (`CMakeLists.txt:56-65`). In an
SSL-off build the `qb-example-applications-taskmanager` target is **not created at all** — the WebSocket handshake needs `qb::io::crypto`
for SHA-1 + base64, so `ws/ws.h` `#error`s without it. `--target qb-example-applications-taskmanager` will then fail with "no rule to make
target", which is the symptom of an SSL-off configure, not of a missing option.

The binary is placed in `build/presets/dev/examples/07-applications/01-taskmanager/qb-example-applications-taskmanager`.
The static files are copied to `build/presets/dev/bin/qb-example-applications-taskmanager/resources/static/` — the
per-example destination `CMakeLists.txt` passes to `qb_copy_resources`, so two examples
building in parallel never stage into the same directory. (This line used to name the shared
`bin/resources/static/`, which the build stopped using when that workaround was added.)

### Prerequisites

- PostgreSQL running on `localhost:5432`
- Redis running on `localhost:6379`
- Database `taskmanager` with user `test` / password `test` — the connection URI is
  `tcp://test:test@localhost:5432[taskmanager]` (`src/main.cpp:63`)

---

## API

| Method   | Path         | Description                                                  |
|----------|--------------|--------------------------------------------------------------|
| `GET`    | `/health`    | Readiness check (DB, Redis, WS count)                        |
| `GET`    | `/tasks`     | List tasks (Redis-cached, `X-Cache` header)                  |
| `POST`   | `/tasks`     | Create task (`{"title":"…","description":"…","status":"…"}`) |
| `GET`    | `/tasks/:id` | Get single task                                              |
| `PUT`    | `/tasks/:id` | Partial update; omitted description is kept, `""` clears it |
| `DELETE` | `/tasks/:id` | Delete task                                                  |
| `GET`    | `/ws`        | WebSocket upgrade (101)                                      |
| `GET`    | `/static/*`  | Static files                                                 |
| `GET`    | `/`          | Redirect → `/static/index.html`                              |

---

## Testing

The fail-closed route smoke test checks status codes, JSON fields, cache headers, and the
distinction between an omitted and an explicitly empty description:

```bash
./scripts/test_routes.sh                    # http://localhost:8080
./scripts/test_routes.sh http://host:8080
```

Individual requests can also be explored with `curl`:

```bash
# Health
curl -s http://localhost:8080/health | jq

# List tasks
curl -s http://localhost:8080/tasks | jq

# Create
curl -s -X POST http://localhost:8080/tasks \
     -H 'Content-Type: application/json' \
     -d '{"title":"My task","description":"details","status":"pending"}' | jq

# Update
curl -s -X PUT http://localhost:8080/tasks/1 \
     -H 'Content-Type: application/json' \
     -d '{"title":"Updated","status":"in_progress"}' | jq

# Delete
curl -s -X DELETE http://localhost:8080/tasks/1 | jq

# WebSocket (requires websocat)
websocat ws://localhost:8080/ws

# HTTP response ownership and WebSocket handoff (running server required)
python3 ../scripts/test_ws_handoff.py
```
