# QB Framework — the example corpus

The corpus is organised **by level** — the order in which a person should read it — rather than by
which library a program links. The filesystem sorts, so the reading order is visible without
opening anything; the topic is in the filename, so the tree is still greppable for someone who
arrived with a task rather than a curriculum.


> **Which example demonstrates what?** [Capability index](CAPABILITY-INDEX.md) is generated from every program's
> `@demonstrates` block and gated byte-exact, so it cannot drift from the corpus it describes.

An example's CMake **target** and **binary** are *derived* from its path
(`examples/cmake/qbExample.cmake`) and never written by hand:

    02-io/03-tcp.cpp                     ->  qb-example-io-tcp
    06-modules/http/02-routing.cpp       ->  qb-example-modules-http-routing
    05-services/01-tcp-chat/ + ROLE server ->  qb-example-services-tcp-chat-server

Every program also carries a header block — `@teaches`, `@demonstrates`, `@prerequisites`,
`@expect` — and `dev/agent/check-example-headers.py` asserts that every `@demonstrates` name really
occurs in that file's **code**. A name that is not true of the file under it is the corpus's
recurring defect, and that is the guard against it.

**An `@expect` line is an assertion, not a label.** Wherever a program can measure the thing it
teaches, it prints a WHOLE sentence chosen by that measurement rather than splicing a value into
one — so `dev/agent/run-examples.py` failing to find the line means the behaviour changed, not
that the wording did.

## The tiers

| Tier | What it teaches | Prerequisite |
|---|---|---|
| [`01-actors/`](./01-actors/README.md) | The actor model: actors, events, cores, lifetime, state machines, service actors, actor trees, signals, the hot path, the boundary with threads the engine does not own (`qb::lockfree` spsc/mpsc + `SpinLock`), and death watch. Thirteen programs, no gaps. | none |
| [`02-io/`](./02-io/README.md) | `qb-io` **standalone** — an event loop, files, TCP, UDP, a hand-written wire protocol, the shipped framing toolbox, TLS, the timer/watcher contracts, the drain vocabulary, crypto and compression, the logger, QUIC, and a TLS certificate renewed while serving. Thirteen programs, no gaps. | none, deliberately |
| [`03-coroutines/`](./03-coroutines/README.md) | The 3.0 concurrency model: `task<T>`, `run_sync`, coroutines spawned from inside an actor, an `onInit` that really awaits, `qb::ask`, the combinators and cancellation — then the whole structured-concurrency surface in `07`–`14`: scopes and their exit policies, bounded fan-out, channels + `select`, generators, async streams, the six sync primitives, retry + `shared_task`, and awaiting a raw handle or a callback — and in `15` a call that blocks, moved off the loop with `offload`. Fifteen programs. | 01, 02/01 |
| [`04-patterns/`](./04-patterns/README.md) | The twelve shipped `qb/core/patterns/` headers — pub/sub, supervisor, worker pool, `qb::ask` + scatter/gather, resilience, streaming, saga, batching + idempotency, discovery, run-time spawn on another core. Ten programs; before them the whole directory had **zero** demonstrators and `qb::ask` had zero call sites. | 01, 03 |
| [`05-services/`](./05-services/) | Actors **plus** `qb-io`: the architecture of a real server — a TCP chat, a pub/sub broker, a file pipeline, a shutdown that stops accepting, drains, flushes and exits with an honest code, and one listener per core on one port with the accept sharded by the kernel. Five projects, no gaps. | 01–04 |
| [`06-modules/`](./06-modules/README.md) | The qbm modules: [`http/`](./06-modules/http/README.md) (16), [`ws/`](./06-modules/ws/README.md) (4), [`pgsql/`](./06-modules/pgsql/README.md) (11), [`redis/`](./06-modules/redis/README.md) (15). Each group covers both halves of its client's API — the `co_await` one and the callback one — and, for pgsql and redis, the command families that ship with a readme page. | 01, 03 (+ 02 for the protocol tiers) |
| [`07-applications/`](./07-applications/) | Full-stack projects: [taskmanager](./07-applications/01-taskmanager/README.md), [auction-house](./07-applications/02-auction-house/README.md), [market-data-hub](./07-applications/03-market-data-hub/README.md) — the one with no HTTP and no SQL — and [observability](./07-applications/04-observability/README.md) — per-core metrics registries scraped over HTTP, with the PostgreSQL and Redis clients they measure. | everything |

**No tier has a gap in its numbering today, and one that appears is deliberate**: a program still to
write, named in that tier's `CMakeLists.txt`. Closing it would renumber every later file, and every
citation of it, the day the program is written.

## Start here

`01-actors/01-hello-actor.cpp` is the first program: two actors, one event, one core, and the
`@expect` line it prints when it works. Read its header block before its code — every program's
header says what it teaches and what it prints, and the corpus runner asserts the latter.

The five pre-3.0 holding directories (`core/`, `core_io/`, `qbm/`, `coroutine/`, `all/`) were
retired in 3.0; what replaced each program is recorded under `[3.0.0]` in [CHANGELOG.md](./CHANGELOG.md).

## Building and running

The [public build driver](.github/ci/superbuild/CMakeLists.txt) loads qb's build helpers, then the
three modules and this tree. Resource staging lives in `cmake/qbExampleResources.cmake` here.
From a workspace with matching checkouts in `qb/`, `qbm/{http,pgsql,redis}/` and `examples/`,
build the first example with CMake 3.25 or newer.

```bash
cmake -S examples/.github/ci/superbuild -B build/presets/release -DCMAKE_BUILD_TYPE=Release -DQB_EXAMPLES_CI_QB_DIR="$PWD/qb" -DQB_EXAMPLES_CI_QBM_DIR="$PWD/qbm" -DQB_EXAMPLES_CI_EXAMPLES_DIR="$PWD/examples"
cmake --build build/presets/release --target qb-example-actors-hello-actor
./build/presets/release/examples/01-actors/qb-example-actors-hello-actor
```

Examples that read assets (`resources/...`) have them staged next to the binary. Programs that
resolve those paths through `qb::io::sys::resolve_resource` can run from another working directory;
programs that intentionally pass a relative path to the API they demonstrate must be launched from
the binary directory. See the tier guides and individual service and application READMEs
for the working directory and arguments each program needs.
