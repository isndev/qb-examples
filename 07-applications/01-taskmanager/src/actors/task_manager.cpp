/**
 * @file src/actors/task_manager.cpp
 * @brief TaskManager coroutine lifecycle, HTTP routing, and CRUD handlers.
 *
 * Everything that touches the network is a coroutine:
 *   • onInit()        – co_await DB connect + schema + Redis + WS subscriber
 *   • prepare_schema  – co_await CREATE TABLE + prepared statements
 *   • handle_*        – co_await DB queries + Redis cache / pub-sub
 *
 * The actor only activates once all backends are connected (discover-before-
 * activate). Inbound NewConnectionEvents that arrive during init are stashed by
 * the kernel and replayed on activation, so no request is served half-ready.
 */

#include "actors/task_manager.h"
#include <qbm/http/middleware/all.h>
#include <qb/io.h>
#include <chrono>
#include <optional>

namespace taskmanager {
namespace actors {
namespace {

constexpr std::string_view TASK_LIST_GENERATION = "tasks:list:generation";
constexpr std::string_view TASK_LIST_PREFIX     = "tasks:list:";
constexpr std::string_view CACHE_IF_CURRENT     = R"lua(
local current = redis.call('GET', KEYS[1]) or '0'
if current ~= ARGV[1] then return 0 end
redis.call('SETEX', KEYS[2], ARGV[2], ARGV[3])
return 1
)lua";

qb::io::async::task<void>
advance_task_list_generation(qb::redis::tcp::client &redis) {
    auto advanced = co_await redis.incr(std::string(TASK_LIST_GENERATION));
    if (!advanced.ok())
        qb::io::cerr() << "[TaskManager] cache generation advance failed: " << advanced.error() << '\n';
    co_return;
}

} // namespace

// ─── Constructor ──────────────────────────────────────────────────────────────

TaskManager::TaskManager(qb::io::uri pg_uri, qb::io::uri redis_uri, std::filesystem::path static_root)
    : _pg_uri(std::move(pg_uri))
    , _redis_uri(std::move(redis_uri))
    , _static_root(std::move(static_root))
    , _redis(_redis_uri)
    , _ws_handler(*this, _redis_uri) {}

// ─── Coroutine lifecycle ────────────────────────────────────────────────────────

qb::io::async::task<bool>
TaskManager::onInit() {
    // Register handlers up-front (before the first co_await) so events that arrive
    // while we are Activating are dispatched correctly once we go live.
    registerEvent<NewConnectionEvent>(*this);
    registerEvent<qb::KillEvent>(*this);
    registerEvent<qb::SignalEvent>(*this);

    // 1. PostgreSQL — connect + schema + prepared statements.
    _db = std::make_unique<qb::pg::tcp::database>();
    if (!co_await _db->connect(_pg_uri.source())) {
        qb::io::cerr() << "[TaskManager " << id() << "] DB connect failed\n";
        co_return false;
    }
    if (!co_await prepare_schema()) {
        qb::io::cerr() << "[TaskManager " << id() << "] schema/prepare failed\n";
        co_return false;
    }
    _db_ready = true;

    // 2. Redis cache + PUBLISH client.
    if (!co_await _redis.connect()) {
        qb::io::cerr() << "[TaskManager " << id() << "] Redis connect failed\n";
        co_return false;
    }
    _redis_ready = true;

    // 3. WebSocket Redis subscriber + actor-scoped consume loop.
    if (!co_await _ws_handler.connect_subscriber())
        co_return false;
    spawn([this](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
        if (ctx.cancelled())
            co_return;
        co_await _ws_handler.consume_loop(ctx.token()); // retains SUB until shutdown drain completes
    });

    // 4. HTTP routes — only now that every backend is up.
    setup_routes();
    router().compile();

    qb::io::cout() << "[TaskManager " << id() << "] ready (coroutine init) — db + redis + ws all up\n";
    co_return true;
}

void
TaskManager::on(NewConnectionEvent &ev) {
    auto *session = registerSession(std::move(ev.socket));
    if (!session) {
        qb::io::cerr() << "[TaskManager " << id() << "] HTTP session rejected (limit reached)\n";
        return;
    }
    qb::io::cout() << "[TaskManager " << id() << "] HTTP session " << session->id() << "  active=" << session_count() << '\n';
}

void
TaskManager::on(qb::SignalEvent const &ev) {
    qb::io::cout() << "[TaskManager " << id() << "] signal " << ev.signum << " – graceful shutdown\n";
    shutdown_resources();
    kill();
}

void
TaskManager::on(qb::KillEvent const &) {
    qb::io::cout() << "[TaskManager " << id() << "] shutting down\n";
    shutdown_resources();
    kill();
}

void
TaskManager::shutdown_resources() {
    _ws_handler.shutdown(); // drops the SUB link, which ends consume_loop() — see websocket_handler.h
    _redis.disconnect();
    if (_db)
        _db->disconnect();
}

void
TaskManager::disconnected(qb::uuid session_id) {
    qb::io::cout() << "[TaskManager " << id() << "] HTTP session " << session_id << " disconnected  remaining=" << (session_count() - 1)
                   << '\n';
    // ALWAYS forward to the base so the session is erased and its shared_ptr freed.
    qb::http::use<TaskManager>::io_handler<HttpSession>::disconnected(session_id);
}

// ─── Schema + prepared statements (coroutine) ──────────────────────────────────

qb::io::async::task<bool>
TaskManager::prepare_schema() {
    // Three TaskManager sessions initialize concurrently. PostgreSQL's IF NOT EXISTS does
    // not serialize catalog creation, so keep only the migration inside an advisory-locked
    // transaction. The transaction-scoped timeout bounds the lock and every DDL/catalog query.
    _db->set_timeout(std::chrono::seconds{5});
    auto migration = co_await qb::pg::with_transaction(*_db, [](auto &tr) -> qb::io::async::task<void> {
        auto locked = co_await tr.query("SELECT pg_advisory_xact_lock(190351824, 1);");
        if (!locked.ok())
            throw qb::pg::transaction_abort{locked.error()};

        auto created = co_await tr.query("CREATE TABLE IF NOT EXISTS tasks ("
                                         "  id          SERIAL PRIMARY KEY,"
                                         "  title       TEXT NOT NULL,"
                                         "  description TEXT,"
                                         "  status      TEXT DEFAULT 'pending',"
                                         "  created_at  TIMESTAMP DEFAULT CURRENT_TIMESTAMP,"
                                         "  updated_at  TIMESTAMP DEFAULT CURRENT_TIMESTAMP"
                                         ");");
        if (!created.ok())
            throw qb::pg::transaction_abort{created.error()};

        // IF NOT EXISTS accepts any pre-existing relation named tasks. Refuse to mark this
        // worker ready unless the columns, defaults and primary key the handlers rely on exist.
        auto verified =
            co_await tr.query("WITH expected(name, data_type, nullable) AS (VALUES"
                              " ('id', 'integer', 'NO'),"
                              " ('title', 'text', 'NO'),"
                              " ('description', 'text', 'YES'),"
                              " ('status', 'text', 'YES'),"
                              " ('created_at', 'timestamp without time zone', 'YES'),"
                              " ('updated_at', 'timestamp without time zone', 'YES')"
                              ")"
                              " SELECT count(c.column_name) = 6"
                              "    AND (bool_and(COALESCE(c.data_type = e.data_type AND c.is_nullable = e.nullable, FALSE)) IS TRUE)"
                              "    AND (bool_and(COALESCE(CASE e.name"
                              "          WHEN 'id' THEN COALESCE(c.column_default LIKE 'nextval(%', FALSE)"
                              "          WHEN 'status' THEN c.column_default = '''pending''::text'"
                              "          WHEN 'created_at' THEN c.column_default IS NOT NULL"
                              "          WHEN 'updated_at' THEN c.column_default IS NOT NULL"
                              "          ELSE TRUE END, FALSE)) IS TRUE)"
                              "    AND EXISTS ("
                              "      SELECT 1 FROM information_schema.table_constraints tc"
                              "      JOIN information_schema.key_column_usage kcu"
                              "        ON kcu.constraint_catalog = tc.constraint_catalog"
                              "       AND kcu.constraint_schema = tc.constraint_schema"
                              "       AND kcu.constraint_name = tc.constraint_name"
                              "       AND kcu.table_name = tc.table_name"
                              "     WHERE tc.table_schema = current_schema() AND tc.table_name = 'tasks'"
                              "       AND tc.constraint_type = 'PRIMARY KEY' AND kcu.column_name = 'id')"
                              "    AND 1 = ("
                              "      SELECT count(*) FROM information_schema.table_constraints tc"
                              "      JOIN information_schema.key_column_usage kcu"
                              "        ON kcu.constraint_catalog = tc.constraint_catalog"
                              "       AND kcu.constraint_schema = tc.constraint_schema"
                              "       AND kcu.constraint_name = tc.constraint_name"
                              "       AND kcu.table_name = tc.table_name"
                              "     WHERE tc.table_schema = current_schema() AND tc.table_name = 'tasks'"
                              "       AND tc.constraint_type = 'PRIMARY KEY') AS schema_ok"
                              " FROM expected e"
                              " LEFT JOIN information_schema.columns c"
                              "   ON c.table_schema = current_schema() AND c.table_name = 'tasks' AND c.column_name = e.name;");
        if (!verified.ok())
            throw qb::pg::transaction_abort{verified.error()};
        if (verified.result().empty() || !verified.result()[0][0].template as<bool>())
            throw qb::pg::transaction_abort{qb::pg::error::client_error{"existing tasks table is incompatible with TaskManager schema"}};
        co_return;
    });
    if (!migration.ok()) {
        qb::io::cerr() << "[TaskManager " << id() << "] schema migration failed: " << migration.error().what() << '\n';
        co_return false;
    }

    using qb::pg::oid;
    // `prep` is a named local (not a temporary): it outlives every `co_await prep(...)`
    // below, so capturing `this` by value is safe across the inner suspensions.
    const auto prep = [this](std::string_view name, std::string_view sql, qb::pg::type_oid_sequence types) -> qb::io::async::task<bool> {
        auto r = co_await _db->prepare(std::string{name}, std::string{sql}, std::move(types));
        if (!r.ok())
            qb::io::cerr() << "[TaskManager] prepare '" << name << "' failed: " << r.error().what() << '\n';
        co_return r.ok();
    };

    if (!co_await prep("insert_task",
                       "INSERT INTO tasks (title, description, status)"
                       " VALUES ($1, $2, $3) RETURNING id;",
                       qb::pg::type_oid_sequence{oid::text, oid::text, oid::text}))
        co_return false;

    // Cast the TIMESTAMP columns to text so they map cleanly to std::string in the
    // result rows (binary timestamps would otherwise come back empty).
    if (!co_await prep("select_all_tasks",
                       "SELECT id, title, description, status,"
                       "       created_at::text, updated_at::text"
                       " FROM tasks ORDER BY created_at DESC LIMIT 100;",
                       qb::pg::type_oid_sequence{}))
        co_return false;

    if (!co_await prep("select_task_by_id",
                       "SELECT id, title, description, status,"
                       "       created_at::text, updated_at::text"
                       " FROM tasks WHERE id = $1;",
                       qb::pg::type_oid_sequence{oid::int4}))
        co_return false;

    // An omitted description is bound as SQL NULL and preserves the old value;
    // a present empty string remains TEXT and deliberately clears the column.
    if (!co_await prep("update_task",
                       "UPDATE tasks SET"
                       "   title       = COALESCE(NULLIF($1,''), title),"
                       "   description = COALESCE($2, description),"
                       "   status      = COALESCE(NULLIF($3,''), status),"
                       "   updated_at  = CURRENT_TIMESTAMP"
                       " WHERE id = $4 RETURNING id;",
                       qb::pg::type_oid_sequence{oid::text, oid::text, oid::text, oid::int4}))
        co_return false;

    if (!co_await prep("delete_task", "DELETE FROM tasks WHERE id = $1 RETURNING id;", qb::pg::type_oid_sequence{oid::int4}))
        co_return false;

    co_return true;
}

// ─── Routes ─────────────────────────────────────────────────────────────────────

void
TaskManager::setup_routes() {
    router().use(qb::http::CorsMiddleware<HttpSession>::dev());

    router().use(std::make_shared<qb::http::LoggingMiddleware<HttpSession>>(
        [](qb::http::LogLevel level, const std::string &message) {
            const char *lvl = (level == qb::http::LogLevel::Error)     ? "ERROR"
                              : (level == qb::http::LogLevel::Warning) ? "WARN"
                              : (level == qb::http::LogLevel::Info)    ? "INFO"
                                                                       : "DEBUG";
            qb::io::cout() << "[HTTP:" << lvl << "] " << message << '\n';
        },
        qb::http::LogLevel::Info, qb::http::LogLevel::Debug));

    {
        qb::http::StaticFilesOptions opts(_static_root);
        opts.with_path_prefix_to_strip("/static").with_etags(true).with_last_modified(true).with_cache_control(true, "public, max-age=3600");
        router().use(qb::http::static_files_middleware<HttpSession>(std::move(opts)));
    }

    // Sync handlers (no I/O) stay plain callbacks.
    router().get("/", [](ctx_t ctx) { ctx->redirect("/static/index.html"); });

    // Coroutine member handlers registered directly — no wrapper, no session type.
    router().get("/health", this, &TaskManager::handle_health);
    router().get("/ws", this, &TaskManager::handle_ws_upgrade);

    router()
        .group("/tasks")
        ->get("", this, &TaskManager::handle_list_tasks)
        .post("", this, &TaskManager::handle_create_task)
        .get("/:id", this, &TaskManager::handle_get_task)
        .put("/:id", this, &TaskManager::handle_update_task)
        .del("/:id", this, &TaskManager::handle_delete_task);
}

// ─── Coroutine route handlers ───────────────────────────────────────────────────

qb::io::async::task<void>
TaskManager::handle_health(ctx_t ctx) {
    ctx->json({{"status", "ok"}, {"db", _db_ready}, {"redis", _redis_ready}, {"ws_clients", _ws_handler.client_count()}});
    co_return;
}

qb::io::async::task<void>
TaskManager::handle_ws_upgrade(ctx_t ctx) {
    try {
        // Reject incomplete handshakes while HTTP still owns the response pipe.
        // The WebSocket protocol checks the key itself after handoff.
        const auto &request = ctx->request();
        if (request.method() != HTTP_GET || !request.upgrade || !qb::protocol::detail::iequal_ascii(request.header("Upgrade"), "websocket")
            || !qb::protocol::detail::has_token_ci(request.header("Connection"), "Upgrade")
            || qb::protocol::detail::trim_ows(request.header("Sec-WebSocket-Key")).empty()
            || !qb::protocol::detail::iequal_ascii(qb::protocol::detail::trim_ows(request.header("Sec-WebSocket-Version")), "13")) {
            ctx->bad_request("WebSocket upgrade failed");
            co_return;
        }

        const auto session = ctx->session();
        if (!session) {
            ctx->internal_server_error("HTTP session unavailable");
            co_return;
        }

        // extractSession invokes the HTTP session's extracted event, which
        // cancels its context. Finalize it first so that event cannot send a
        // second HTTP response over the socket being transferred.
        ctx->suppress_response();
        auto [transport, ok] = this->extractSession(session->id());
        if (!ok) {
            qb::io::cerr() << "[TaskManager] WS session extraction failed\n";
            co_return;
        }
        if (!_ws_handler.upgrade_connection(std::move(transport), request, ctx->response())) {
            // The WS session answers a refused handshake and closes once the answer is
            // delivered (or registration closes the socket). Also close an unconsumed transport.
            transport.close();
            qb::io::cerr() << "[TaskManager] WS upgrade failed after handoff\n";
        }
    } catch (const std::exception &e) {
        qb::io::cerr() << "[TaskManager] WS upgrade exception: " << e.what() << '\n';
        if (!ctx->is_completed())
            ctx->internal_server_error("WebSocket upgrade error");
    }
    co_return;
}

qb::io::async::task<void>
TaskManager::handle_list_tasks(ctx_t ctx) {
    // A mutation advances the generation before publishing its notification. Cache entries
    // are generation-keyed, so an old refill can never become the current value. The Lua
    // compare-and-set closes the final GET-generation / SETEX race atomically.
    std::optional<std::string> cache_generation;
    std::string                cache_key;
    auto                       generation = co_await _redis.get(std::string(TASK_LIST_GENERATION));
    if (generation.ok()) {
        cache_generation = generation.result().value_or("0");
        cache_key        = std::string(TASK_LIST_PREFIX) + *cache_generation;
        auto cached      = co_await _redis.get(cache_key);
        if (cached.ok() && cached.result().has_value() && !cached.result()->empty()) {
            bool malformed_cache = false;
            try {
                auto json      = qb::json::parse(*cached.result());
                json["cached"] = true;
                ctx->response().add_header("X-Cache", "HIT");
                ctx->json(json);
                co_return;
            } catch (const std::exception &) {
                malformed_cache = true;
            }
            if (malformed_cache)
                (void) co_await _redis.del(cache_key); // fall through to DB
        }
    }

    // 2. Cache miss → DB, then cache for 60 s.
    auto res = co_await _db->execute("select_all_tasks", qb::pg::params{});
    if (!res.ok()) {
        ctx->internal_server_error(res.error().what());
        co_return;
    }
    auto json = models::TaskList(res.result(), false).to_json();
    if (cache_generation) {
        (void) co_await _redis.eval<long long>(std::string(CACHE_IF_CURRENT), {std::string(TASK_LIST_GENERATION), cache_key},
                                               {*cache_generation, "60", json.dump()});
    }

    ctx->response().add_header("X-Cache", "MISS");
    ctx->json(json);
    co_return;
}

qb::io::async::task<void>
TaskManager::handle_get_task(ctx_t ctx) {
    const auto task_id_opt = ctx->path_param<int32_t>("id");
    if (!task_id_opt) {
        ctx->bad_request("Invalid task ID");
        co_return;
    }
    const int32_t task_id = *task_id_opt;

    auto res = co_await _db->execute("select_task_by_id", qb::pg::params{task_id});
    if (!res.ok()) {
        ctx->internal_server_error(res.error().what());
        co_return;
    }
    if (res.result().empty()) {
        ctx->not_found("Task not found");
        co_return;
    }
    ctx->json(models::Task(res.result()[0]));
    co_return;
}

qb::io::async::task<void>
TaskManager::handle_create_task(ctx_t ctx) {
    auto data = ctx->bind<qb::json>(); // parse body once, no throw
    if (!data || !data->contains("title")) {
        ctx->bad_request("Invalid JSON – 'title' is required");
        co_return;
    }
    models::Task task;
    task.title       = data->at("title").get<std::string>();
    task.description = data->value("description", "");
    task.status      = data->value("status", "pending");

    auto res = co_await _db->execute("insert_task", qb::pg::params{task.title, task.description, task.status});
    if (!res.ok()) {
        ctx->internal_server_error(res.error().what());
        co_return;
    }
    const int32_t new_id = res.result()[0][0].as<int32_t>();

    co_await advance_task_list_generation(_redis);
    (void) co_await _redis.publish("tasks:events", qb::json(models::TaskEvent{"created", new_id, task.title}).dump()); // best-effort notify

    ctx->json({{"id", new_id}, {"status", "created"}}, qb::http::status::CREATED);
    co_return;
}

qb::io::async::task<void>
TaskManager::handle_update_task(ctx_t ctx) {
    const auto task_id_opt = ctx->path_param<int32_t>("id");
    if (!task_id_opt) {
        ctx->bad_request("Invalid task ID");
        co_return;
    }
    const int32_t task_id = *task_id_opt;

    models::Task               task;
    std::optional<std::string> description;
    try {
        auto data   = ctx->request().body().as<qb::json>();
        task.title  = data.value("title", "");
        task.status = data.value("status", "");
        if (data.contains("description"))
            description = data.at("description").get<std::string>();
    } catch (...) {
        ctx->bad_request("Invalid JSON");
        co_return;
    }

    auto res = co_await _db->execute("update_task", qb::pg::params{task.title, description, task.status, task_id});
    if (!res.ok()) {
        ctx->internal_server_error(res.error().what());
        co_return;
    }
    if (res.result().empty()) {
        ctx->not_found("Task not found");
        co_return;
    }

    co_await advance_task_list_generation(_redis);
    (void) co_await _redis.publish("tasks:events", qb::json(models::TaskEvent{"updated", task_id}).dump()); // best-effort notify

    ctx->json({{"id", task_id}, {"status", "updated"}});
    co_return;
}

qb::io::async::task<void>
TaskManager::handle_delete_task(ctx_t ctx) {
    const auto task_id_opt = ctx->path_param<int32_t>("id");
    if (!task_id_opt) {
        ctx->bad_request("Invalid task ID");
        co_return;
    }
    const int32_t task_id = *task_id_opt;

    auto res = co_await _db->execute("delete_task", qb::pg::params{task_id});
    if (!res.ok()) {
        ctx->internal_server_error(res.error().what());
        co_return;
    }
    if (res.result().empty()) {
        ctx->not_found("Task not found");
        co_return;
    }

    co_await advance_task_list_generation(_redis);
    (void) co_await _redis.publish("tasks:events", qb::json(models::TaskEvent{"deleted", task_id}).dump()); // best-effort notify

    ctx->json({{"id", task_id}, {"status", "deleted"}});
    co_return;
}

} // namespace actors
} // namespace taskmanager
