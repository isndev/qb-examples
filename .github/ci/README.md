# `.github/ci/` — how this repository builds its corpus in CI

`isndev/qb-examples` ships [`.github/workflows/build.yml`](../workflows/build.yml). It assembles
qb, the three qbm repositories and this repository, then builds the corpus through the superbuild
driver in this directory. This page records why that shape is necessary, what the lane proves and
what still belongs to the private superproject's runtime gate.

## 1. This tree cannot be configured on its own — and it fails *quietly*

The examples use `qb_status_message()` from `qb/cmake/qbConfig.cmake` and `qb_add_executable()` from `qb/cmake/qbFunctions.cmake`.
An installed qb package omits those build helpers. The examples define `qb_example()` and
`qb_stage_example_resources()` in `cmake/qbExample.cmake` and `cmake/qbExampleResources.cmake`.
The repository contains no `.gitmodules`, qb checkout or module checkout.
The build driver assembles them as described below.

The dangerous part is the failure mode. `examples/CMakeLists.txt` opens with

```cmake
if (NOT QB_BUILD_EXAMPLES)
    return()
endif ()
```

so a standalone `cmake -S . -B build` can succeed without defining any example targets.
A successful build alone would then prove nothing. The public workflow checks the
generated example roster and requires a minimum number of compiled translation
units to catch an empty build.

## 2. The public lane assembles five repositories

It is not impossible, and it should not be described that way. What this tree needs is not an
installed qb but a **root that `add_subdirectory()`s a qb source tree first** — the same insight
that let `isndev/qbm-{http,pgsql,redis}` start gating their own pull requests (each of them carries
`.github/ci/superbuild/CMakeLists.txt` for exactly that).

The examples build uses **five** repositories. The driver calls `qb_load_modules()` on
the directory containing the three modules, then adds the examples. WebSocket support
comes from qbm-http. The `ws/` directory under `06-modules/` contains example programs.
The workflow uses this layout.

```
<workspace>/qb          isndev/qb
<workspace>/qbm/http    isndev/qbm-http
<workspace>/qbm/pgsql   isndev/qbm-pgsql
<workspace>/qbm/redis   isndev/qbm-redis
<workspace>/examples    this repository
```

The workflow selects the same-named qb/qbm branch as the examples change (or an explicit manual
ref), refuses a missing companion ref, and feeds those five paths to
`.github/ci/superbuild/CMakeLists.txt`.

## 3. What the public lane proves

On pushes, pull requests, nightly runs and manual dispatches, `build.yml`:

1. configures the five-repository superbuild with pinned Clang;
2. builds the corpus and requires a non-vacuous translation-unit floor;
3. checks the generated roster's built/gated floor and every built binary's existence;
4. permits only the exact QUIC and HTTP/3 gated rows, and requires each one gated exactly when the
   capability the configure step printed (`QUIC/libngtcp2: TRUE|FALSE`, `HTTP/3 support
   enabled|disabled`) says it is missing -- a log that states either capability other than once is
   refused, never guessed: the hosted image decides which (Ubuntu 24.04 carried no ngtcp2 crypto
   helper and gated both, 26.04 builds QUIC) -- and rejects a planted false QUIC row with the same
   predicate;
5. smoke-runs one named self-contained example; and
6. runs the PostgreSQL ownership checks in a disposable cluster.

It does not replace `dev/agent/run-examples.py` in the private **`qb-dev`** superproject. That
runner judges every program's ending and `@expect` output, probes live services, and verifies
server second-instance behavior. Run the affected programs from their binary directories
and check their `@expect` lines locally. Maintainers also run the private suite.
