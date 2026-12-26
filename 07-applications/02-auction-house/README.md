# Auction House - Real-Time Bidding System (coroutine-first)

A full-stack auction application built with the QB Framework, demonstrating real-time
bidding with WebSocket, PostgreSQL, and Redis — written **end-to-end with C++20
coroutines**.

## 🏛️ Features

- **Coroutine everything**: `onInit()` `co_await`s its DB/Redis/WS backends before
  activating (discover-before-activate); every route handler `co_await`s the database
  and Redis directly; the bid path updates the lot and records its bid in one
  database statement, so overlapping handlers cannot share a transaction;
  Redis Pub/Sub is a
  `co_await receive()` loop (`qb::redis::tcp::co_consumer`).
- **Real-Time Bidding**: Instant bid updates via WebSocket broadcast
- **Bid eligibility**: Only active lots whose start time has arrived and end time has
  not passed can receive a bid. Responses and broadcasts use the stored price.
- **Multi-Core Architecture**: TcpListener + 3 AuctionManager workers
- **Cache Strategy**: Redis cache-aside with automatic invalidation
- **Pub/Sub Events**: Redis for real-time client notifications
- **Dark Theme UI**: Modern single-page application

## 🏗️ Architecture

```
┌─────────────────────────────────────────────────────────────────┐
│                         ACTOR TOPOLOGY                           │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  Core 0    ┌──────────────────┐                                 │
│            │  TcpListener     │ ← Accept loop (0µs latency)   │
│            └────────┬─────────┘                                 │
│                     │ dispatch                                  │
│                     ▼ round-robin                               │
│  Core 1-3  ┌──────────────────┐    ┌─────────────────────┐      │
│            │ AuctionManager   │◄───│ WebSocketHandler    │      │
│            │ - HTTP API       │    │ - WS sessions       │      │
│            │ - PostgreSQL     │    │ - Redis consumer    │      │
│            │ - Redis cache    │    └─────────────────────┘      │
│            └──────────────────┘                                 │
└─────────────────────────────────────────────────────────────────┘
```

## 🚀 Quick Start

### Prerequisites

- PostgreSQL running; administrator access to create the `auction_user` role and
  `auction_house` database
- Redis running on localhost:6379 by default (`REDIS_HOST` and `REDIS_PORT` may select another IPv4 endpoint)
- QB Framework built

### Setup Database

```bash
# From the qb-dev root, create the login role before its database (as a PostgreSQL administrator).
psql -U postgres -d postgres -v ON_ERROR_STOP=1 -c "CREATE ROLE auction_user LOGIN PASSWORD 'auction_pass';"
psql -U postgres -d postgres -v ON_ERROR_STOP=1 -c "CREATE DATABASE auction_house OWNER auction_user;"

# Optional: initialize now instead of letting the server do it at startup.
# Enter auction_pass when prompted.
psql -h localhost -U auction_user -W -d auction_house -v ON_ERROR_STOP=1 \
  -f examples/07-applications/02-auction-house/resources/init_db.sql
```

### Build and Run

```bash
# From qb-dev root (examples are enabled per-example as they are ported)
cmake --preset dev
cmake --build build/presets/dev --target qb-example-applications-auction-house -j

# Run (defaults: auction_user / auction_pass / auction_house @ localhost:5432)
./build/presets/dev/examples/07-applications/02-auction-house/qb-example-applications-auction-house

# Or override the DB via env
PG_HOST=localhost PG_PORT=5432 PG_USER=auction_user PG_PASS=auction_pass PG_DB=auction_house \
    ./build/presets/dev/examples/07-applications/02-auction-house/qb-example-applications-auction-house

# Run against a separately provisioned Redis endpoint
REDIS_HOST=127.0.0.1 REDIS_PORT=16379 \
    ./build/presets/dev/examples/07-applications/02-auction-house/qb-example-applications-auction-house
```

`REDIS_PORT` must be an unsigned decimal port in `1..65535`. An empty or
malformed Redis host or port exits before database initialization. The defaults
remain `localhost:6379` when neither variable is set.

The schema is bootstrapped automatically at startup (a `run_sync` coroutine runs the
idempotent `init_db.sql`), so the DB just needs to exist and the user own its schema.

### Testing API Routes

```bash
# Run all API tests
cd scripts
./test_routes.sh

# Test against different host/port
./test_routes.sh http://localhost:9090
```

From the qb-dev root, with the application stopped and PostgreSQL/Redis running:

```bash
python3 examples/07-applications/02-auction-house/scripts/check_bid_atomicity.py --build-dir build/presets/dev
python3 examples/07-applications/02-auction-house/scripts/check_bid_reply_loss.py --build-dir build/presets/dev
```

To compare accepted-bid latency on a quiet host, run the same profile against
the control and candidate builds in separate, interleaved sessions:

```bash
python3 examples/07-applications/02-auction-house/scripts/measure_bid_path.py --self-test
python3 examples/07-applications/02-auction-house/scripts/measure_bid_path.py \
  --build-dir build/presets/release --iterations 200 --out /tmp/qb-bids.json
```

The profile verifies every response (`success`, price, bid ID and echoed request
ID) and the final PostgreSQL price and row count before writing raw per-bid
latencies. It generates UUIDs outside the timed interval. Use
`--allow-legacy-response` only for a pre-request-ID control binary, which may
omit the echoed ID; other response and database checks still apply. The
profile does not measure allocations: an allocation claim needs a separate
trace captured over its sampling interval.

With Auction House running, check the HTTP/WS handoff from the qb-dev root:

```bash
python3 examples/07-applications/scripts/test_ws_handoff.py
```

Tests cover:

- Health check
- Static file serving
- Lots API (list, get, bids)
- Bids API (place bid)
- Users API (info, stats)
- WebSocket upgrade and rejected handoff
- 404 error handling

`check_bid_atomicity.py` starts the built application, opens persistent sessions
on the same and different workers, then holds a temporary PostgreSQL row lock
until both bid requests are logged by HTTP middleware and one update is waiting
on the lock. It reads the database to assert one accepted response, one rejected
response, one bid row and the right price. The gate proves both requests reached
the server while a bid statement was blocked; it cannot inspect whether the second
handler has already entered the PostgreSQL client's internal queue. The script
also verifies rollback after a failed insert and a valid follow-up bid.
It checks cancelled and future-start lots, plus the rounded price returned for a
fractional-cent offer. It deletes its own temporary lots before exiting.
It also checks the required UUID, exact response replay after another bid and
lot expiry, and rejection of a changed payload under the same UUID.

`check_bid_reply_loss.py` forwards PostgreSQL traffic through a local protocol
proxy. It cuts the bound bid before PostgreSQL receives it or withholds the reply
through `ReadyForQuery` after the statement has committed. A third case blocks
the reconciliation connection. Each case checks the database state and retries
twice with the same UUID, once on the original worker and once after restart.
It primes the old-price Redis cache before each fault and verifies the recovered
price after confirmation, including the 503-then-201 case.

### Access

Open browser: http://localhost:8080

## 📡 API Endpoints

### Lots

- `GET /api/lots` - List active auctions
- `GET /api/lots/:id` - Get lot details
- `GET /api/lots/:id/bids` - Get bid history
- `POST /api/lots/:id/bids` - Place a bid. JSON must include `bidder_id`, `amount`, and a
  client-generated UUID `request_id` (for example, `{"bidder_id":2,"amount":5500,"request_id":"550e8400-e29b-41d4-a716-446655440000"}`).
  The 201 response and WebSocket event carry the same `bid_id`; the drawer uses it to keep one
  history row regardless of which channel arrives first. A response updates only the lot/user
  snapshot submitted with that request, even if the operator changes the open drawer meanwhile.
  Generate the UUID once per intended bid and reuse it after a timeout or 503. A missing or
  malformed key returns 400. Repeating the same key and bid returns the original 201 body,
  even after the lot price changes or closes. Reusing it for a different lot, bidder, or
  amount returns 409. A 503 means the database outcome could not be confirmed; retry with
  the same key. The browser retains an unresolved key in local storage. Bid rows and their
  keys are retained with the lot across restarts; the startup cleanup removes only expired
  lots without bids. Explicitly deleting a lot cascades to its bids and ends that replay window.
  The idempotent schema upgrade leaves historical bids with null keys; requests made before
  this contract cannot be reconciled retroactively.

### Users

- `GET /api/users/:id` - Get user info
- `GET /api/users/:id/stats` - Get user stats

### WebSocket

- `GET /ws` - WebSocket upgrade for real-time updates

Incomplete handshake headers receive HTTP 400 before socket transfer. Once
the socket leaves the HTTP pool, the HTTP context cannot send a response over it:
the WebSocket session does. A handshake the protocol refuses there (a malformed
key) receives HTTP 400 too, and the session closes once it is delivered.

## 🔌 WebSocket Messages

### Server → Client

```json
{"type": "connected", "message": "Welcome to Auction House!"}
{"type": "lot_update", "action": "bid", "lot_id": 1, "new_price": 5500, "bidder": "alice"}
```

### Client → Server

```json
{"type": "ping"}
{"type": "subscribe_lot", "lot_id": 1}
```

## 📁 Project Structure

```
02-auction-house/
├── CMakeLists.txt
├── README.md
├── resources/
│   ├── init_db.sql           # Database schema (auto-executed via execute_file())
│   └── static/
├── scripts/
│   ├── test_routes.sh        # API smoke checks
│   ├── check_bid_atomicity.py # overlapping bids and database state
│   ├── check_bid_reply_loss.py # before/after commit connection loss
│   └── measure_bid_path.py  # live accepted-bid latency comparison
├── include/auction_house/
│   ├── events.h              # NewConnectionEvent
│   ├── models/
│   │   ├── lot.h             # Lot, LotList, LotEvent
│   │   ├── bid.h             # Bid, BidHistory
│   │   └── user.h            # User, UserStats
│   └── actors/
│       ├── tcp_listener.h    # TCP acceptor
│       ├── http_session.h    # HTTP CRTP wrapper
│       ├── ws_session.h        # WebSocket CRTP wrapper
│       ├── websocket_handler.h # WS pool + Redis consumer
│       └── auction_manager.h   # Main actor
├── src/
│   ├── main.cpp              # Engine setup
│   └── actors/
│       ├── auction_manager.cpp   # HTTP handlers + DB + execute_file()
│       └── websocket_handler.cpp # WS upgrade + broadcast
└── resources/static/
    ├── index.html            # SPA
    ├── style.css             # Dark theme
    └── app.js                # Frontend JS
```

## 🎯 Key Patterns Demonstrated

1. **Coroutine `onInit`**: `co_await` DB + Redis + WS before activating (discover-before-activate)
2. **Coroutine handlers**: `task<void>(ctx)` lambdas passed directly to the router, `co_await`ing the database and Redis
3. **Atomic, replayable bid statement**: an active, started lot update guarded by end time and price feeds the bid insert;
   no transaction spans coroutine suspension. The bid row stores a unique request UUID and the
   accepted response's time-left value. A lost PostgreSQL reply is reconciled by UUID on a fresh
   connection, and a failed reconciliation returns 503 instead of claiming a price conflict.
4. **Coroutine Pub/Sub**: `qb::redis::tcp::co_consumer` retained by the receive loop; after a
   committed message resumes, the actor's cancellation token guards WebSocket broadcast.
5. **Pre-engine bootstrap**: `qb::io::async::run_sync` runs the idempotent `init_db.sql` via coroutine `execute_file()`
6. **Actor Topology**: TcpListener on dedicated core, workers distributed
7. **CRTP Sessions** + **Socket Transfer** (HTTP → WebSocket upgrade via `extractSession()`)
8. **Cache-Aside** with invalidation, and **disconnection handling** (forward to base `disconnected()`)

## 📊 Performance

- **Bid database work**: an accepted new bid still uses one prepared statement and one round trip;
  a repeat adds one indexed lookup by UUID, and a failed reply opens a fresh connection for
  reconciliation. The UUID index and nullable response snapshot add storage per new bid; old
  rows remain valid after the idempotent schema migration. Measure latency on the target host
  before assigning a throughput budget.
- **Bid response work**: successful and replayed responses build the same six-field JSON object
  and serialize it once into the owned HTTP body, retaining status 201 and
  `application/json; charset=utf-8`. The UUID remains owned across database and cache awaits
  and moves into the response model only after its final database use. This avoids initializer-list
  temporaries, an extra UUID copy and separate key/value serialization buffers.
- **Scaling**: AuctionManager workers can run on separate cores. Measure latency and connection capacity on the target host before setting a limit.

## 🛠️ Tech Stack

- **Backend**: QB Framework (C++20 coroutines)
- **HTTP**: qbm-http
- **WebSocket**: qbm-http (qb::http::ws)
- **Database**: PostgreSQL (qbm-pgsql)
- **Cache**: Redis (qbm-redis)
- **Frontend**: Vanilla JS, CSS Grid

## 📜 License

Same as QB Framework
