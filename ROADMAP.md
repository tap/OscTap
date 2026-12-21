# OscTap Roadmap

OscTap is the actively-maintained, security-hardened, modern-C++ continuation of
**oscpack**, Ross Bencina's long-standing Open Sound Control (OSC) library. This
document is the source of truth for the rebrand and the work plan. See
[`docs/HERITAGE.md`](docs/HERITAGE.md) for lineage and credits.

> Status: Phase 0 and Phase 1 complete. Phase 2 ("Reach") well underway — freestanding
> profile + non-throwing validation, aarch64/Pi 5 CI, OSC-over-TCP (v1), win32 runtime
> testing (Wine), code-coverage gate, and the Pi 5 ⇄ Pico 2W ⇄ Android integration have
> landed (see Phase 2 below). Remaining: multicast, armv7, a full Android sample app,
> and OSS-Fuzz submission (#7, a Phase 1 tail).

## Why OscTap exists

oscpack is stable and battle-tested but effectively frozen upstream (last release
v1.1.0 in April 2013; last commit September 2014; 13 open issues / 6 open PRs
unmerged). The OSC 1.0 protocol itself is frozen, so the codebase is an asset, not
a liability — what it lacks is an active maintainer, a security posture, modern C++,
documentation, and CI. OscTap supplies those while preserving drop-in compatibility
with the enormous existing oscpack install base.

### What OscTap competes on (the moat)

1. **A credible, active maintainer** in the OSC/audio community.
2. **A security/safety posture** — continuous fuzzing, memory-safety, sanitizer CI.
3. **Drop-in migration** — existing `oscpack` include paths and namespace remain
   available as a deprecated compatibility alias. This compatibility is the moat;
   protect it deliberately.
4. **Documentation + curated heritage** — something oscpack never had.

Non-goal: "winning a market." OSC is niche and frozen. The realistic, worthy goal is
to be the obvious library people are pointed to when they ask "is oscpack maintained?"

## Key decisions (locked)

| Decision | Choice | Rationale |
|----------|--------|-----------|
| Name | **OscTap**, C++ namespace `osctap` | maintainer identity; `oscpack` kept as deprecated alias |
| Compatibility | Keep `oscpack` namespace + include paths as a deprecated shim | inherit oscpack's install base; the migration path is the moat |
| Language floor | **C++17 floor, C++20 baseline target** | C++20 on modern desktop toolchains; C++17 keeps embedded/older-NDK cross-compilers viable |
| C++20 feature discipline | Use `bit_cast`, `concepts`, `span`, `constexpr`, `[[likely]]`; **avoid** modules, `std::format`, heavy `<ranges>` in the core | embedded/QEMU/Android matrix must stay green; core stays freestanding-friendly |
| Layout | Header-only core, dependency-free, freestanding-friendly | realtime-safety + embedded reach |
| GitHub identity | **Detach fork from `RossBencina/oscpack` network, then rename** to `osctap` | standalone root-repo identity + search visibility, while preserving history, stars, and URL redirects |
| Plan storage | In-repo docs (this file + HERITAGE.md) **+** GitHub milestones/issues | version-controlled source of truth, decomposed for execution tracking |
| Benchmarks / RT-safety | Enforce **realtime-safety** primarily via **RTSan** (`[[clang::nonblocking]]` on hot paths), not hand-rolled allocation benchmarks; measure worst-case latency as a secondary signal | a compiler-checked guarantee beats an eyeballed benchmark; it's what the audio community cares about |
| Realtime contract | Hot path = parsing/serializing a *known-valid* message (allocation- and exception-free, RTSan-clean). Validation may `throw` and is **not** part of the RT contract — it runs off the realtime thread | `throw` allocates (`__cxa_allocate_exception`); drawing the boundary explicitly is what makes the RT claim honest |
| Heritage | Preserve Ross Bencina's copyright headers; credit CNMAT, jcelerier/ossia, contributors; seek Ross's blessing | turns "yet another fork" into "sanctioned successor" |

## Security audit findings (initial Phase 0 work list)

From the review of the current codebase (see git history of this branch):

| # | Severity | Issue | Location |
|---|----------|-------|----------|
| 1 | 🔴 Critical | Blob size validation `throw` missing → remote out-of-bounds read | `osc/OscReceivedElements.h` (blob case in `ReceivedMessage::Init`) |
| 2 | 🟠 High | Remote `__stop_` magic string can shut down the receive loop | `ip/posix/UdpSocket.h` |
| 3 | 🟡 Medium | `RoundUp4` integer overflow for sizes near `UINT32_MAX` | `osc/OscUtilities.h` |
| 4 | 🟡 Medium | 32-bit pointer-overflow in bundle/blob length walk | `osc/OscReceivedElements.h` |
| 5 | 🟡 Medium | Unbounded recursion on nested bundles (stack exhaustion) | `osc/OscPacketListener.h` |
| 6 | 🟢 Low | array-level underflow, union type-punning UB, signed blob sizes, empty `SmallString.h`, unfinished `OwnedMessage`, etc. | various |

## Phased plan

### Phase 0 — Credibility core (current)
- [x] Commit ROADMAP.md + HERITAGE.md.
- [x] Land audit fix #1 (critical blob OOB read) plus #4 (overflow-safe bundle/blob
      size checks) and the array-level-underflow guard.
- [x] Land remaining security fixes: #2 (`__stop_` remote shutdown) and #5 (bundle
      nesting recursion bound).
- [x] Malformed-input test suite (oversized/out-of-range blob, truncated string,
      unterminated type tags, bad bundle sizes, array under/overflow).
- [x] libFuzzer harness + seed corpus under `fuzz/` (with a standalone g++/ASan
      driver for runtimes without libFuzzer; verified it catches the pre-fix bug).
- [x] Rename to `osctap` namespace; keep `oscpack` as a deprecated alias.
- [x] GitHub Actions: Linux/macOS/Windows × GCC/Clang/MSVC, C++17 and C++20,
      plus ASan/UBSan and a standalone-fuzzer smoke-test job.
- [x] Docs skeleton (README.md front page + ROADMAP/HERITAGE/fuzz docs).
- [x] oscpack-compatibility shim verified against existing call sites (tests and
      examples still use `oscpack::` and compile against the alias).

**Phase 0 complete.** The C++ namespace was renamed; the on-disk directory/include
layout was intentionally left at `oscpack/` to keep that step low-risk. The layout
rename is the first item of Phase 1, below.

### Phase 1 — Hardening & modernization
- [x] **Directory/include-path rename** `oscpack/` → `osctap/`. Public headers now live
      under `osctap/` and use the `<osctap/...>` prefix; the old `<oscpack/...>` paths are
      preserved by a redirect shim tree under `oscpack/` (each header forwards to its
      `<osctap/...>` counterpart). `tests/CompatIncludeShim.cpp` is the CI-built guard for
      both the include-path shim and the `oscpack::` namespace alias. (The cosmetic
      `INCLUDED_OSCPACK_*` include guards were later renamed to `INCLUDED_OSCTAP_*`.)
- [x] **ClusterFuzzLite** — in-repo continuous fuzzing (OSS-Fuzz's CI-driven sibling).
      `.clusterfuzzlite/` (Dockerfile + build.sh over the existing `fuzz/` harness + seed
      corpus) plus two workflows: per-PR code-change fuzzing (`cflite_pr.yml`) and a daily
      batch campaign (`cflite_batch.yml`), each across ASan and UBSan. The layout doubles as
      the basis for an OSS-Fuzz `projects/osctap` integration.
      Deferred — **OSS-Fuzz submission**: the upstream PR to `google/oss-fuzz` (external) and,
      optionally, a `storage-repo` so ClusterFuzzLite accumulates a corpus / dedupes crashes.
- [x] Replace union type-punning with `std::bit_cast` / `memcpy`; `constexpr` parsing.
      `OscUtilities.h` now does all int/float (de)serialization through endian-agnostic
      big-endian byte assembly (no `#ifdef OSC_HOST_*_ENDIAN`) plus a `BitCast` helper
      (`std::bit_cast` on C++20, `memcpy` fallback on C++17) — removing the union
      type-punning and `reinterpret_cast` aliasing UB flagged in audit finding #6, including
      the outbound stream's `elementSizePtr_` (now a `char*` + byte helpers). The integer
      load/store helpers are `constexpr` (signed/float too, on C++20); `OscUnitTests.cpp`
      has `static_assert`s proving it. Verified clean under ASan/UBSan and RTSan, and the
      RT read accessors stay `[[clang::nonblocking]]` (memcpy is a safe builtin there).
- [x] Clean up compiler warnings across MSVC/GCC/Clang (size_t→uint32_t narrowing,
      `strcpy`/`gethostbyname`/`ctime` deprecations, shadowing, `(char)0xFF` constant
      truncation), **then** enable `-Werror`/`/WX` in CI via the opt-in
      `OSCTAP_WARNINGS_AS_ERRORS` option (default OFF so downstream consumers of the
      INTERFACE library are not forced onto our warning bar). The Clang warning flags now
      match GCC's, and the win32 `GetHostByName` was ported to `getaddrinfo` (mirroring the
      posix backend). The `ip/*/UdpSocket.h` socket backends have since entered the compiled
      CI surface (demos + win32 smoke/Wine) and are `-Werror`/`/W4`-clean; no `strcpy`/
      `gethostbyname` remain.
- [x] **RTSan**: the read/dispatch hot path (iterating and reading a known-valid message
      via the throw-free `*Unchecked` accessors) is annotated `OSCTAP_REALTIME`
      (`noexcept [[clang::nonblocking]]` on Clang ≥ 20). A dedicated Clang-20 CI job builds
      `tests/OscRealtimeTest.cpp` with `-fsanitize=realtime` (runtime) **and**
      `-Wfunction-effects -Werror` (static), so the contract is enforced both ways. The
      validating/throwing surface (message construction/`Init()`, the checked accessors,
      and serialization's overflow check) is deliberately left off the contract — it runs
      off the audio thread. **Every `*Unchecked` read accessor is now throw-free and on the
      contract**, including `AsBoolUnchecked` and the blob accessor `AsBlobUnchecked` (they
      trust the validation done at construction). Worst-case parse/serialize latency is
      recorded by `tests/OscLatencyBench.cpp` — the secondary signal the strategy calls for,
      run (informationally) in the RTSan CI job.
- [x] **TSan**: `tests/OscConcurrencyTest.cpp` runs `SocketReceiveMultiplexer::Run()` on
      one thread and stops it via a single `AsynchronousBreak()` from another (race-free
      since #30: `Run()` consumes the break flag on exit instead of resetting it on entry;
      `tests/OscBreakBeforeRunTest.cpp` is the deterministic regression test), plus a
      best-effort loopback packet so `ProcessPacket()` runs concurrently. A dedicated GCC TSan CI job
      (`-DOSCTAP_TSAN=ON`, `-fsanitize=thread`, `halt_on_error=1`) vets it; it also runs as
      a plain functional test on the POSIX matrix legs. TSan is clean, as expected — the
      value is the standing guard for the only real concurrency in the library.

See [Sanitizer strategy](#sanitizer-strategy) for scope and rationale.

## Sanitizer strategy

| Sanitizer | Scope | Phase | Notes |
|-----------|-------|-------|-------|
| ASan + UBSan | full test suite + fuzzer | 0 | passing; the critical-fix commit is clean under it |
| RTSan | annotated read/dispatch hot path (`-fsanitize=realtime` + `-Wfunction-effects`) | 1 | **landed** — read path marked `OSCTAP_REALTIME`; dedicated Clang-20 job enforces it at runtime *and* statically. Turns the RT-safety claim into a compiler-checked guarantee. Defines the realtime contract above. |
| TSan | networking / `SocketReceiveMultiplexer` only | 1 | **landed** — `OscConcurrencyTest` exercises `Run()` vs `AsynchronousBreak()`; dedicated GCC TSan job. The parser is single-threaded by design, so this is the only real concurrency. Clean, as expected. |
| MSan | optional | later | catches uninitialized-memory reads (cf. the past "uninitialized OSC address bytes" fix); high setup friction (instrumented libc++), so not a standing job. |

### Phase 2 — Reach (only as demand appears)
- [x] **Freestanding/embedded profile (no exceptions/RTTI option)** — *groundwork
      landed.* A single build seam (`osc/OscConfig.h`) auto-detects
      `OSCTAP_HAS_EXCEPTIONS` and routes every core `throw` through `OSCTAP_THROW`
      (a plain `throw` when exceptions are on; a non-returning, user-overridable
      fatal handler — `OSCTAP_FATAL_HANDLER`, default `std::abort()` — when they are
      off). `OSCTAP_FREESTANDING` drops the hosted-only facilities (`<iostream>`, the
      `std::vector`-backed `OwnedMessage`, the `std::string` `operator<<`). The
      `OSCTAP_FREESTANDING` CMake option builds `tests/OscFreestandingTest.cpp` with
      `-fno-exceptions -fno-rtti`; a `freestanding` CI job (GCC + Clang) keeps it
      green. Hosted builds are byte-for-byte unchanged. **Demand signal: Raspberry
      Pi Pico 2W (RP2350)** — see [`docs/EMBEDDED_PICO2W.md`](docs/EMBEDDED_PICO2W.md).
      **Non-throwing `TryInit`/validate landed**: `ReceivedMessage::TryInit` /
      `ReceivedBundle::TryInit` and the recursive `TryValidatePacket()` gate return a
      status (static error string, `nullptr` == valid) instead of throwing, so a
      no-exceptions build can *reject* untrusted packets rather than abort. Built from
      a single source of truth — the throwing constructors delegate to the same
      validators — and guarded by `OscValidateTest` (differential vs. the throwing
      path) plus a freestanding-build check that malformed input returns instead of
      aborting.
      **Whole library builds with `-fno-exceptions`**: the socket backends route
      their errors through `OSCTAP_THROW` too, and `OscPacketListener::ProcessPacket`
      gates on `TryValidatePacket()` when exceptions are off, so a malformed datagram
      is dropped rather than aborting the process. `OscNoExceptionsTest` (in the
      `freestanding` job) checks this directly and over UDP/TCP loopback, and builds
      with `-fno-rtti` too: `MessageMappingOscPacketListener` keeps oscpack's
      `dynamic_cast` when RTTI is on (so sibling-handler and virtual-base shapes keep
      working; `OscMessageMappingTest`) and uses `static_cast` (plain CRTP only) when
      `OSCTAP_HAS_RTTI` is 0. `TcpTransmitSocket::TrySend()` reports a disconnected peer as
      an error string instead of throwing, so the routine runtime failure is
      recoverable on any build.
- [x] **Non-throwing UDP socket setup** — *landed.* The posix and win32 UDP backends
      never throw: they record a failure to create the socket / multiplexer and return
      `nullptr` or a static error string from every setup operation. The public
      wrapper (`ip/AbstractUdpSocket.h`) is the only layer that throws, so the
      oscpack-compatible constructors and methods are unchanged, and adds the
      non-throwing forms: `std::nothrow` constructors + `OpenError()`, and `TryBind` /
      `TryConnect` / `TryJoinMulticastGroup` / `TryLeaveMulticastGroup` /
      `TryLocalEndpointFor` / `TryRun`. `TryRun()` also refuses descriptors at or above
      `FD_SETSIZE` (posix `select()`), which previously overflowed the `fd_set`, and
      the win32 loop now handles `WAIT_FAILED` instead of indexing out of range.
      `TryRunInBackground()` / `StopBackground()` run the loop on a thread the socket
      owns (`pthread_create` / `CreateThread`), so thread startup is a returned error
      too, where `std::thread` would throw or, without exceptions, abort.
      `OutboundPacketStream` has the matching `std::nothrow` mode: overflow and misuse
      are recorded (`Error()`, `IsReady()` false) instead of reaching the fatal handler.
      Covered by `OscNoExceptionsTest` (busy port, bad multicast group, descriptor
      exhaustion, descriptor above `FD_SETSIZE`, background start/stop/restart, a
      thread that cannot be created, writer overflow and misuse) and `OscUdpTest` (same
      strings from both forms; background loop under TSan).
- [x] **Non-throwing TCP socket setup** — *landed.* `TcpTransmitSocket` and
      `TcpListeningReceiveSocket` have the same shape as UDP: `std::nothrow`
      constructors + `OpenError()`, `TryRun()`, and `TryRunInBackground()` /
      `StopBackground()` on a socket-owned thread; the throwing forms are built on
      them and report the same strings. The posix server also refuses connections
      whose descriptor is at or above `FD_SETSIZE` (previously a remotely triggerable
      `fd_set` overflow), and no longer spins at 100% CPU when the process runs out of
      descriptors: it refuses the pending connection through a spare descriptor, or
      pauses between `accept()` attempts. Covered by `OscNoExceptionsTest` (busy
      port, refused connect, descriptor exhaustion, `FD_SETSIZE`, background loop) and
      `OscTcpTest` (`FD_SETSIZE` refusal, out-of-descriptors CPU check, background
      loop under TSan and Wine).
- [x] **aarch64 (Raspberry Pi 5) CI under QEMU** — *landed.* The `aarch64-qemu` CI
      job cross-compiles the suite with `aarch64-linux-gnu-g++` and runs it under
      `qemu-user` (via `CMAKE_CROSSCOMPILING_EMULATOR`), proving the Pi-5-class build
      green on every push and exercising the endian-agnostic (de)serialization on a
      non-x86 ISA. `OscConcurrencyTest` is excluded from the emulated run (real
      threads + loopback sockets are flaky under `qemu-user`; the native TSan/POSIX
      legs cover it). Deferred: **armv7** (32-bit) and **real-hardware** runners.
- [x] **Android NDK build** — *groundwork landed.* A JNI bridge (`android/osctap_jni.cpp`)
      exposes the header-only core to Kotlin (`buildMessage`/`describe`), with an NDK
      `android/CMakeLists.txt` and a `android/OscTap.kt` facade (JVM UDP transport).
      The bridge is compile-verified against `jni.h` + the core. Deferred: a full
      Gradle sample app and optional NDK CI (needs the NDK image; weigh against the
      standing-surface caution).
- [x] **Pi 5 ⇄ Pico 2W ⇄ Android integration** — runnable Pi 5 hub/router + CLI
      sender demos (`demos/`, `OSCTAP_BUILD_DEMOS`, POSIX sockets — the first
      compiled coverage of the `ip/` layer) and an end-to-end tutorial
      ([`docs/INTEGRATION_PI5_PICO_ANDROID.md`](docs/INTEGRATION_PI5_PICO_ANDROID.md))
      tying all three nodes together over OSC/UDP.
- [x] **OSC over TCP (issue #14)** — *v1 landed.* Length-prefix framing
      (`osc/OscStreamFraming.h`: encoder + bounded streaming deframer with a
      frame-size cap, fuzzed via `fuzz/fuzz_deframe.cpp`), and public TCP socket
      types (`ip/TcpSocket.h`): `TcpTransmitSocket` (client, `TCP_NODELAY`,
      partial-write loop) and a single-threaded, multi-connection
      `TcpListeningReceiveSocket` (per-connection deframer → `PacketListener`).
      POSIX backend is runtime-tested (`OscTcpTest`, a real loopback incl. a
      segment-spanning message; ASan/UBSan/TSan-clean); the win32 backend mirrors it
      and is **runtime-tested under Wine** (the `win32-wine` CI job cross-compiles
      `OscUdpTest`/`OscTcpTest` with MinGW and runs them under Wine). See
      [`docs/OSC_OVER_TCP.md`](docs/OSC_OVER_TCP.md). Deferred: SLIP framing, TLS,
      WebSocket, and `epoll`.
- [x] **Multicast receive** — `UdpSocket::JoinMulticastGroup()` /
      `LeaveMulticastGroup()` (IP_ADD/DROP_MEMBERSHIP) on both the posix and win32
      backends, exposed on any UDP receive socket. `tests/OscMulticastTest.cpp` is a
      real loopback test (join a group, send OSC to it, receive — skip-resilient),
      ASan/UBSan-clean and also runtime-tested on win32 under Wine.

## Milestones → GitHub

- **Milestone: Phase 0 — Credibility core** ⇒ audit-fix issues #1–#6, fuzzer, CI, docs.
- **Milestone: Phase 1 — Hardening & modernization**
- **Milestone: Phase 2 — Reach**

## Primary risk

**Sustainability**, not feasibility. A large CI matrix + benchmarks + docs + fuzzing
is significant ongoing surface for a niche, single-maintainer library — the graveyard
of 100+ abandoned oscpack forks is the cautionary tale. Scope each phase to what can be
kept green indefinitely; grow the matrix only as real users request targets.

## Repository identity migration (owner actions)

1. Confirm `github.com/tap/osctap` is free.
2. Open a GitHub Support request to **detach** `tap/oscpack` from the
   `RossBencina/oscpack` fork network (preserves history, stars, redirects; becomes a
   root repo). Draft text tracked with this rebrand.
3. **Settings → General → Rename** `oscpack` → `osctap`. Old URLs auto-redirect.
4. Update local remotes: `git remote set-url origin <new-url>`.
5. Update README, package metadata, include paths, and CI references to `osctap`.
