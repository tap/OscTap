# OscTap API reference

A curated reference of the public surface, grouped by header. Everything lives in
namespace `osctap` (the `oscpack` alias is retained, deprecated). This is a
hand-written overview — the headers themselves are the authoritative source.

New here? Start with [Getting Started](GETTING_STARTED.md).

Conventions:
- **(RT)** = realtime-safe (allocation-/exception-free; annotated `OSCTAP_REALTIME`).
- **(throws)** = validates and may throw on bad input / state.

---

## Building OSC — `osc/OscOutboundPacketStream.h`

### `OutboundPacketStream`
Serializes OSC into a caller-owned buffer (no heap).

| Member | Notes |
|--------|-------|
| `OutboundPacketStream(char* buf, size_t capacity)` | wrap a buffer |
| `OutboundPacketStream(char* buf, size_t capacity, std::nothrow)` | never throws: errors are recorded (below) |
| `const char* Error() const` | `std::nothrow` streams: `nullptr`, or the first error |
| `const char* Data() const` · `size_t Size() const` | the framed bytes so far |
| `size_t Capacity() const` | buffer size |
| `void Clear()` | reset to empty (and clear `Error()`) |
| `bool IsReady() const` | all messages/bundles closed, and no `Error()` |
| `bool IsMessageInProgress() const` · `bool IsBundleInProgress() const` | |
| `operator<<( T )` | append a value or manipulator (below) |

Streamed value types: `bool` (→`T`/`F`), `int32_t`, `int64_t`, `float`, `double`,
`char`, `const char*` / `std::string` / `string_view` (→ string), `Blob`,
`Symbol`, `TimeTag`, `MidiMessage`, `RgbaColor`. Overflowing the buffer throws
`OutOfBufferMemoryException`; misordered Begin/End manipulators throw the exceptions below.
With exceptions disabled, those go to the `OSCTAP_THROW` fatal handler.

**Without exceptions**, construct with `std::nothrow`. The first overflow or misuse is
recorded instead: `Error()` returns the text the exception would have carried (e.g.
`"out of buffer memory"`), every later write is ignored, and `IsReady()` is `false`, so a
partly written packet is never mistaken for a complete one. `Clear()` resets the stream.

```cpp
osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
p << osctap::BeginMessage("/level") << level << osctap::EndMessage();
if (p.IsReady()) socket.Send(p.Data(), p.Size());
else             report(p.Error());   // e.g. "out of buffer memory"
```

### Manipulators & types — `osc/OscTypes.h`
`BeginMessage(addr)` · `EndMessage()` · `BeginBundle(timeTag=1)` ·
`BeginBundleImmediate()` · `EndBundle()` · `BeginArray()` · `EndArray()` ·
`OscNil()` · `Infinitum()`. Value wrappers: `Blob(ptr, size)`, `Symbol(s)`,
`TimeTag(v)`, `MidiMessage(v)`, `RgbaColor(v)`.

### Exceptions
`OutOfBufferMemoryException`, `MessageInProgressException`,
`MessageNotInProgressException`, `BundleNotInProgressException` — all derive from
`osctap::Exception`.

---

## Parsing OSC — `osc/OscReceivedElements.h`

### `ReceivedPacket`
| Member | Notes |
|--------|-------|
| `ReceivedPacket(const char* data, size_t size)` | (throws) validates size |
| `bool IsBundle() const` · `bool IsMessage() const` | |
| `const char* Contents() const` · `osc_bundle_element_size_t Size() const` | |
| `static const char* ValidateSizeNoThrow(size)` | non-throwing size check (`nullptr` = ok) |

### `ReceivedMessage`
| Member | Notes |
|--------|-------|
| `ReceivedMessage(const ReceivedPacket&)` / `(const ReceivedBundleElement&)` | (throws) |
| `ReceivedMessage()` + `const char* TryInit(data, size)` | **non-throwing** parse (`nullptr` = ok) |
| `static const char* Validate(data, size)` | non-throwing structural check |
| `const char* AddressPattern() const` | (RT) |
| `uint32_t ArgumentCount() const` · `const char* TypeTags() const` | (RT) |
| `const_iterator ArgumentsBegin() / ArgumentsEnd() const` | (RT) |
| `ReceivedMessageArgumentStream ArgumentStream() const` | for `>>` reads |

### `ReceivedMessageArgument`
Type tests (all `bool`, RT): `IsBool IsInt32 IsInt64 IsFloat IsDouble IsChar
IsString IsSymbol IsBlob IsRgbaColor IsMidiMessage IsTimeTag IsNil IsInfinitum
IsArrayBegin IsArrayEnd`.

Accessors — checked (throw `WrongArgumentTypeException`) and `*Unchecked` (RT):
`AsBool AsInt32 AsInt64 AsFloat AsDouble AsChar AsString AsSymbol AsRgbaColor
AsMidiMessage AsTimeTag` (+ `…Unchecked`). Blobs:
`void AsBlob(const void*& data, osc_bundle_element_size_t& size)` (+ `Unchecked`).

`char TypeTag() const` (RT) returns the raw tag. Iterate with
`ReceivedMessageArgumentIterator`, or read positionally with
`ReceivedMessageArgumentStream`: `args >> b >> i >> f >> endTag;` (where `endTag`
is a `MessageTerminator` lvalue; an over-read throws `ExcessArgumentException`).

### `ReceivedBundle`
`TimeTag()`, `ElementCount()`, `ElementsBegin()/ElementsEnd()`, plus the same
non-throwing `TryInit` / `static Validate` pair as `ReceivedMessage`. Iterate with
`ReceivedBundleElementIterator`; each element is a `ReceivedBundleElement` you
construct a `ReceivedMessage`/`ReceivedBundle` from.

### Non-throwing whole-packet gate
```cpp
const char* TryValidatePacket(const char* data, osc_bundle_element_size_t size,
                              unsigned int maxBundleNestingDepth = 64);
```
Returns `nullptr` iff the packet (message, or bundle whose elements are all
well-formed, recursively) is safe to construct **and read in full** without any
throw/abort. The gate to use for untrusted input on a no-exceptions build.

### Exceptions
`MalformedPacketException`, `MalformedMessageException`, `MalformedBundleException`,
`WrongArgumentTypeException`, `MissingArgumentException`, `ExcessArgumentException`.

---

## Dispatch — `osc/OscPacketListener.h`
`OscPacketListener : public PacketListener` — unpacks bundles (depth-bounded) and
calls your `ProcessMessage`.
- `virtual void ProcessMessage(const ReceivedMessage&, const IpEndpointName&)` — override this.
- `virtual void ProcessBundle(...)` — override to handle time tags.
- `void SetMaxBundleNestingDepth(unsigned)` (default 64).
- With exceptions disabled, `ProcessPacket` first runs `TryValidatePacket()` (with the
  same nesting bound) and silently drops a malformed packet instead of aborting. That
  covers structure only: in `ProcessMessage`, test argument types (`IsFloat()`, …)
  before using checked accessors, since a type mismatch still reaches the fatal handler.

## Pretty-printing — `osc/OscPrintReceivedElements.h`
`std::ostream& operator<<(std::ostream&, const ReceivedPacket& | ReceivedMessage&
| ReceivedBundle& | ReceivedMessageArgument&)` — human-readable dump (see `OscDump`).

---

## Stream framing (OSC over TCP) — `osc/OscStreamFraming.h`
- `void WriteOscStreamFrameHeader(char header[4], uint32_t packetSize)` — length prefix.
- `size_t FrameOscPacket(const char* pkt, uint32_t size, char* out, size_t cap)` — frame into one buffer (`0` if it doesn't fit).
- `class OscStreamDeframer` — `explicit OscStreamDeframer(uint32_t maxFrameSize = 65536)`; `bool Consume(const char* data, size_t size, Sink&& sink)` (calls `sink(packet, size)` per complete packet; returns `false` on an over-cap frame); `void Reset()`; `uint32_t MaxFrameSize() const`. See [OSC over TCP](OSC_OVER_TCP.md).

---

## Networking — `ip/`

### `IpEndpointName` (`ip/IpEndpointName.h`)
Ctors: `(const char* host, int port)`, `(uint32_t ip, int port)`,
`(a,b,c,d, port)`, `(int port)`. Constants `ANY_ADDRESS`, `ANY_PORT`. Helpers
`AddressAsString(char*)`, `AddressAndPortAsString(char*)`, `IsMulticastAddress()`.

### `PacketListener` (`ip/PacketListener.h`)
Abstract base: `virtual void ProcessPacket(const char* data, int size, const IpEndpointName& from)`.

### UDP (`ip/UdpSocket.h`)
- `UdpTransmitSocket(const IpEndpointName& remote)` — `Send(data, size)`, `SendTo(to, data, size)`.
- `UdpReceiveSocket`, and `UdpListeningReceiveSocket(local, PacketListener*)` —
  `Run()` (blocks), `Break()`, `AsynchronousBreak()`, `int LocalPort()`.
- **Multicast** (any UDP socket, after `Bind()`): `JoinMulticastGroup(const IpEndpointName&)`
  / `LeaveMulticastGroup(...)` — IP_ADD/DROP_MEMBERSHIP for an IPv4 group
  (224.0.0.0–239.255.255.255). Closing the socket leaves joined groups automatically.
- `SocketReceiveMultiplexer` — multiple sockets/timers in one `Run()` loop
  (`AttachSocketListener`, `AttachPeriodicTimerListener`, …).
- **Without exceptions** — every UDP class has a `std::nothrow` constructor that never
  throws; check `const char* OpenError()` afterwards (`nullptr` = ready; otherwise why the
  socket/multiplexer could not be created, bound or connected). Each throwing method has a
  `const char*` twin returning `nullptr` on success: `TryBind`, `TryConnect`,
  `TryJoinMulticastGroup`, `TryLeaveMulticastGroup`, `TryLocalEndpointFor(remote, local&)`
  and `TryRun()` (`nullptr` when stopped by a break, else the error that ended or
  prevented the loop). Both forms share one implementation and report the same strings.
  Don't `Send()` on a socket whose `OpenError()` is set (it asserts it is connected).

  ```cpp
  tap::osc::UdpListeningReceiveSocket rx(endpoint, &listener, std::nothrow);
  if (const char* err = rx.OpenError()) { /* port busy, out of descriptors, ... */ }
  else if (const char* err = rx.TryRun()) { /* the receive loop failed */ }
  ```
- **Receiving on a background thread** (`UdpListeningReceiveSocket` and
  `SocketReceiveMultiplexer`): `TryRunInBackground()` starts the loop on a thread the
  object owns (`pthread_create` / `CreateThread`). It returns an error, instead of
  throwing or aborting as `std::thread` does when no thread can be created, and it
  checks every setup condition synchronously, so `nullptr` means the loop is running.
  `StopBackground()` breaks the loop, joins the thread and returns the loop's result
  (`nullptr` if stopped normally); it leaves no stop request pending, so the loop can be
  started again. The destructor stops and joins a loop that is still running.
  `RunInBackground()` is the throwing form; `IsRunningInBackground()` reports the state.
  Listeners then run on that thread and must not let exceptions escape.

  ```cpp
  if (const char* err = rx.TryRunInBackground()) { /* not running: why */ }
  // ... the loop receives on its own thread ...
  if (const char* err = rx.StopBackground())     { /* the loop had failed */ }
  ```
- **Errors** (UDP and TCP alike): the throwing forms throw `std::runtime_error`; with
  exceptions disabled they go to the `OSCTAP_THROW` fatal handler instead (default
  `std::abort()`), so a no-exceptions program uses the `std::nothrow` / `Try*()` forms.
- **Stopping `Run()`** (UDP and TCP alike): `Break()` from a listener/timer callback on the
  `Run()` thread; `AsynchronousBreak()` from another thread or a signal handler. A single
  call is enough. A break requested *before* `Run()` starts is honoured too — the next
  `Run()` returns immediately — so "`AsynchronousBreak()` then `join()`" is race-free even
  if the receive thread hasn't reached `Run()` yet. The stop request is consumed when
  `Run()` returns, so a later `Run()` blocks normally.

### TCP (`ip/TcpSocket.h`)
- `TcpTransmitSocket(const IpEndpointName& remote)` — `Send(data, size)` (length-prefixed; `TCP_NODELAY` on).
  `const char* TrySend(data, size)` is the non-throwing form: `nullptr` on success, else a
  static error string (e.g. the peer disconnected). A failed send may leave a partial frame,
  so the socket is then marked broken and every later send fails; reconnect with a new socket.
- `TcpListeningReceiveSocket(local, PacketListener*, uint32_t maxFrameSize = 65536)` —
  `Run()`, `Break()`, `AsynchronousBreak()`, `IpEndpointName LocalEndpointFor(requested)`.
  Accepts multiple clients, each deframed independently.
- **Without exceptions** — the same shape as UDP. `TcpTransmitSocket(remote, std::nothrow)`
  and `TcpListeningReceiveSocket(local, listener, std::nothrow, maxFrameSize = 65536)` never
  throw; check `const char* OpenError()` (`nullptr` = connected / listening). On a socket
  that failed to open, `TrySend()` and `TryRun()` return that error at once. `TryRun()`
  returns `nullptr` when stopped by a break, else the error that ended or prevented the
  loop. The server also has `TryRunInBackground()`, `RunInBackground()`,
  `IsRunningInBackground()` and `StopBackground()`, which behave as the UDP ones (above).

  ```cpp
  tap::osc::TcpListeningReceiveSocket server(endpoint, &listener, std::nothrow);
  if (const char* err = server.OpenError())          { /* port busy, out of descriptors, ... */ }
  else if (const char* err = server.TryRunInBackground()) { /* not running: why */ }
  ```
- **Limits**: a connection the `select()` loop cannot watch is accepted and closed at once
  (POSIX: descriptor number at or above `FD_SETSIZE`; Windows: more than Winsock's
  `FD_SETSIZE` sockets). When the process runs out of descriptors, the server refuses a
  pending connection through a spare descriptor it keeps for that, or, if it has none,
  pauses for 100 ms between attempts rather than spinning; the client is served once
  descriptors are free.

---

## Build-configuration seam — `osc/OscConfig.h`
- `OSCTAP_HAS_EXCEPTIONS` — auto-detected (0 under `-fno-exceptions`).
- `OSCTAP_HAS_RTTI` — auto-detected (0 under `-fno-rtti` / `/GR-`). Without RTTI,
  `MessageMappingOscPacketListener<T>` requires `T` to derive from it directly and
  non-virtually (plain CRTP); with RTTI it also accepts the sibling-handler and
  virtual-base shapes oscpack supported.
- `OSCTAP_FREESTANDING` — define to drop hosted-only facilities (`<iostream>`,
  `std::vector` `OwnedMessage`, `std::string operator<<`).
- `OSCTAP_THROW(EXC)` — `throw` when exceptions are on; otherwise a non-returning
  fatal handler.
- `OSCTAP_FATAL_HANDLER(whatCStr)` — pre-define to route the no-exceptions failure
  path (default `std::abort()`). See [Embedded (Pico 2W)](EMBEDDED_PICO2W.md).

## Base exception — `osc/OscException.h`
`class Exception : public std::exception` — base of every OscTap exception;
`const char* what() const noexcept`.
