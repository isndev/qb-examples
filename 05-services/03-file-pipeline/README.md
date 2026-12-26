# Example: Distributed File Processor (`qb-example-services-file-pipeline`)

This example implements a manager-worker file processing system with the QB C++ Actor Framework: one dispatcher, a
pool of workers spread over several cores, and a client that drives a scripted test load.

## Overview

A `ClientActor` asks for files to be written and read back. It never touches a file itself — it sends events to a
`FileManager`, which hands each request to whichever `FileWorker` is free, queueing the request if none is.

**Key Components:**

* **`FileManager` Actor (`file_manager.h`)** — core 0.
    * Receives `ReadFileRequest` / `WriteFileRequest` from clients (`file_manager.h:93`, `:125`).
    * Fills in a missing `requestor` (from `getSource()`) and a missing `request_id` from its own counter.
    * If `_available_workers` is non-empty it pops one and forwards the request to it; otherwise it queues the request
      in `_read_requests` / `_write_requests`.
    * On `WorkerAvailable` it drains the queues — **reads first**, writes second — and only marks the worker idle when
      both queues are empty (`:157-181`).
* **`FileWorker` Actor (`file_worker.h`)** — four instances, on cores `1 + (i % 3)`, i.e. 1, 2, 3, 1.
    * Performs the actual `open`/`read`/`write`/`close` with `qb::io::sys::file`.
    * Continues after short reads and rejects an EOF before the size observed by `stat` (`:117-154`).
    * Pushes the `ReadFileResponse` / `WriteFileResponse` **straight to `request.requestor`** (`:158`, `:207`), then
      clears `_is_busy` and sends `WorkerAvailable` back to the manager.
* **`ClientActor` (`main.cpp`)** — core 0.
    * 500 ms after init (`main.cpp:180`) it writes five files into this run's isolated temporary directory
      (`main.cpp:284-294`). `TestDirectory` creates that directory atomically and removes it after engine shutdown
      (`main.cpp:83-119`, `:374-379`) on normal shutdown; concurrent runs never share filenames.
    * Each `WriteFileResponse` triggers a read of the file just written (`main.cpp:238`), so the run is 5 writes then
      5 reads.
    * When `_pending_requests` reaches 0 it waits 1 s (`main.cpp:325-335`) and then `broadcast<qb::KillEvent>()` from
      the `ShutdownTick` handler (`main.cpp:190-194`).
* **Shared Events (`messages.h`)** — `ReadFileRequest`, `ReadFileResponse`, `WriteFileRequest`, `WriteFileResponse`,
  `WorkerAvailable`.

### Two things the code does that the comments do not

* **The manager's response-forwarding handlers are dead as wired.** `FileManager` registers and implements
  `on(ReadFileResponse&)` / `on(WriteFileResponse&)` (`file_manager.h:187`, `:200`), but no one ever sends it one:
  the worker pushes the response directly to `request.requestor`, which is the `ClientActor` (`file_worker.h:158`,
  `:207`), because `ClientActor` already fills that field when it creates the request (`main.cpp:308`, `:319`). The
  forwarding path is there for a design where responses come back through the manager; this program does not use it.
* **"Offload blocking I/O" is not what happens.** Both workers wrap their file work in
  `qb::io::async::callback(lambda)` with **one** argument (`file_worker.h:112`, `:176`). That overload schedules
  nothing — it calls the function **inline, synchronously**, right there in the handler
  (`qb/src/qb/io/async/io.h:1833-1835`). The `open`/`read`/`write` therefore run on the worker's own VirtualCore thread,
  inside the event handler, exactly as if the lambda had been inlined. The parallelism in this example is real, but it
  comes from having **four worker actors on three cores**, not from the callback. To actually defer to the next loop
  turn you would use `qb::io::async::defer(fn)` (`qb/src/qb/io/async/listener.h:2440-2444`); to run after a delay,
  `qb::io::async::callback(fn, duration)`.

> **`ClientActor`'s two delays are coroutines, not timers — and that is the point.**
> `main.cpp:180` (`startTests` after 500 ms) and `main.cpp:335` (broadcast the kill after 1 s) used to be
> `qb::io::async::callback([this]..., delay)`, which heap-allocates a `Timeout` owned by the **event loop**, not by the
> actor (`qb/src/qb/io/async/io.h:1668`). Nothing cancels it if the actor dies first, and the lambda then dereferences
> freed memory. Both now go through one lifetime-bound helper (`ClientActor::scheduleTick<T>`, `main.cpp:269-276`):
>
> ```cpp
> template <typename TickEvent>
> void scheduleTick(qb::duration d) {
>     spawn([d](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
>         co_await ctx.sleep(d);
>         ctx.template push<TickEvent>();
>     });
> }
> ```
>
> `spawn` is `qb/src/qb/core/Actor.h:1538-1539`; `Actor::kill()` cancels its scope at
> `qb/src/qb/core/Actor.cpp:827-848`. Never capture `this` in the coroutine — the work moves into
> `on(StartTestsTick&)` (`main.cpp:185-188`) / `on(ShutdownTick&)` (`main.cpp:190-194`), which only run on a live
> actor. Note the contrast with the workers
> above: their `callback(fn)` is the one-argument overload and runs inline, so capturing `this` there is fine.

## QB Features Demonstrated

* **Core (`qb-core`)**:
    * `qb::Actor` for all three roles; `qb::Main` for engine setup and lifecycle.
    * Multi-core deployment with `engine.addActor<T>(core_id, ...)` (`main.cpp:351`, `:357-368`).
    * Coroutine initialisation: `qb::io::async::task<bool> onInit()` with `co_return true`
      (`file_manager.h:83-87`, `file_worker.h:82-88`, `main.cpp:170-183`).
    * Custom `qb::Event` types carrying a `std::shared_ptr<std::vector<char>>` payload, so file contents cross cores
      without being copied into the event.
    * `push<Event>(dest, ...)` for every interaction; `broadcast<qb::KillEvent>()` for shutdown.
    * Manager-worker pattern with request queueing and a `std::unordered_set` of idle workers.
* **I/O (`qb-io`)**:
    * `qb::io::sys::file` — note the namespace is `qb::io::sys`, not `qb::io::system`
      (`qb/src/qb/io/system/file.h:44`).
    * `qb::io::async::callback` — see the caveat above; the one-argument form used here is synchronous.
    * Thread-safe console I/O: `qb::io::cout()`, `qb::io::cerr()`.

## How to Build and Run

1. **Build** — from the workspace root (the superproject force-enables `QB_BUILD_EXAMPLES`):
   ```bash
   cmake --preset dev
   cmake --build build/presets/dev --target qb-example-services-file-pipeline
   ```
   The executable lands in `build/presets/dev/examples/05-services/03-file-pipeline/`.

2. **Run**:
   ```bash
   ./build/presets/dev/examples/05-services/03-file-pipeline/qb-example-services-file-pipeline
   ```
   Each invocation creates its own `qb-file-pipeline-*` directory under the operating system's temporary
   directory (`main.cpp:85-106`). Files are removed after the engine joins normally (`main.cpp:373-379`).
   The program takes no command-line argument.

   Expect, in order: the manager and four workers announcing their cores, five write requests dispatched, five write
   responses each followed by a read request, five read responses printing the first 50 bytes of each file, then
   `=== All tests completed ===` and a coordinated shutdown one second later.

   A failure to remove its own temporary directory makes the program exit nonzero; the path is printed for cleanup.
