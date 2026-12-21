/*
    OscTap no-exceptions test: the whole library, sockets included (POSIX).

    Built with -fno-exceptions -fno-rtti (see CMake option OSCTAP_FREESTANDING
    and the `freestanding` CI job). OscFreestandingTest covers the
    parse/serialize core in the freestanding profile; this test covers
    everything else -- it includes every public header, so the socket backends
    and listeners must compile without exceptions or RTTI, and it checks the
    behaviour that makes such a build usable on a network:

      * OscPacketListener::ProcessPacket drops a malformed packet (via the
        non-throwing TryValidatePacket gate) instead of reaching OSCTAP_THROW's
        fatal handler -- so one bad datagram cannot abort the process;
      * the same holds end to end through real UDP and TCP loopback sockets;
      * the UDP layer's std::nothrow constructors and Try*() methods report setup
        failures (busy port, bad multicast group, descriptor exhaustion, a
        descriptor too large for select()) as returned errors, never fatally;
      * TryRunInBackground() starts the receive loop on a thread without
        std::thread, reports a thread that cannot be created as an error, and
        StopBackground() / the destructor stop and join it;
      * a std::nothrow OutboundPacketStream records overflow and misuse
        (Error(), IsReady() false) instead of reaching the fatal handler;
      * MessageMappingOscPacketListener dispatches without RTTI;
      * TcpTransmitSocket::TrySend reports a disconnected peer as an error
        instead of aborting, and refuses further sends on the broken stream;
      * the TCP sockets' std::nothrow constructors, TryRun() and
        TryRunInBackground() report setup failures (busy port, refused connect,
        descriptor exhaustion, a descriptor too large for select()) as returned
        errors, and the TCP loop runs on a background thread without std::thread.

    OSCTAP_FATAL_HANDLER is routed to TestFatal() below. A fatal error while the
    main thread is setting up or using a socket means the environment forbids
    loopback networking: the test SKIPs (exit code 77, ctest SKIP_RETURN_CODE),
    as the hosted socket tests do. Any other fatal error -- notably one raised
    while a packet is being parsed -- FAILs the test.
*/

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {
    // Set on the main thread around socket setup/sends only; the receive threads
    // never set it, so a parse-time fatal error on them is always a failure.
    thread_local bool t_inSocketSetup = false;

    [[noreturn]] void TestFatal(const char* what) {
        if (t_inSocketSetup) {
            std::printf("OscNoExceptionsTest: SKIP (loopback networking unavailable: %s)\n", what);
            std::fflush(stdout);
            std::_Exit(77);
        }
        std::printf("FAIL: OSCTAP_THROW fatal handler reached: %s\n", what);
        std::fflush(stdout);
        std::_Exit(1);
    }

    // Loopback networking is unavailable in this environment (seen through the
    // non-throwing API): SKIP, as the hosted socket tests do.
    [[noreturn]] void Skip(const char* why) {
        std::printf("OscNoExceptionsTest: SKIP (loopback networking unavailable: %s)\n", why);
        std::fflush(stdout);
        std::_Exit(77);
    }
} // namespace

// Must be defined before any OscTap header is included.
#define OSCTAP_FATAL_HANDLER(whatCStr) TestFatal(whatCStr)

#include <chrono>
#include <cstring>
#include <new> // std::nothrow
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

// Every public header, so all of them are compile-checked under -fno-exceptions.
#include "osctap/ip/IpEndpointName.h"
#include "osctap/ip/NetworkingUtils.h"
#include "osctap/ip/PacketListener.h"
#include "osctap/ip/TcpSocket.h"
#include "osctap/ip/TimerListener.h"
#include "osctap/ip/UdpSocket.h"
#include "osctap/osc/MessageMappingOscPacketListener.h"
#include "osctap/osc/OscOutboundPacketStream.h"
#include "osctap/osc/OscPacketListener.h"
#include "osctap/osc/OscPrintReceivedElements.h"
#include "osctap/osc/OscReceivedElements.h"
#include "osctap/osc/OscStreamFraming.h"

#if OSCTAP_HAS_EXCEPTIONS
#error "OscNoExceptionsTest must be built with exceptions disabled (-fno-exceptions)"
#endif

namespace {

    int failures = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

    // Counts delivered messages and sums their (type-checked) int32 arguments.
    class CountingListener : public osctap::OscPacketListener {
      public:
        std::atomic<int> count{0};
        std::atomic<int> sum{0};

      protected:
        void ProcessMessage(const osctap::ReceivedMessage& m, const osctap::IpEndpointName&) override {
            auto a = m.ArgumentsBegin();
            if (a != m.ArgumentsEnd() && a->IsInt32())
                sum.fetch_add(a->AsInt32Unchecked(), std::memory_order_relaxed);
            count.fetch_add(1, std::memory_order_relaxed);
        }
    };

    // Malformed packets, each of which makes ReceivedPacket/ReceivedMessage/
    // ReceivedBundle construction or iteration reach OSCTAP_THROW.
    struct Malformed {
        const char* name;
        char        data[32];
        int         size;
    };

    // clang-format off
    const Malformed kMalformed[] = {
        {"empty packet",                 {0},                                                   0},
        {"size not a multiple of 4",     {'/', 'a', 0},                                         3},
        {"unterminated address",         {'/', 'a', 'b', 'c'},                                  4},
        {"int32 tag, missing argument",  {'/', 'a', 0, 0, ',', 'i', 0, 0},                      8},
        {"bundle element overruns",      {'#', 'b', 'u', 'n', 'd', 'l', 'e', 0,
                                          0, 0, 0, 0, 0, 0, 0, 1,
                                          0x7f, 0, 0, 0},                                       20},
        {"bundle with malformed element", {'#', 'b', 'u', 'n', 'd', 'l', 'e', 0,
                                           0, 0, 0, 0, 0, 0, 0, 1,
                                           0, 0, 0, 4, '/', 'a', 'b', 'c'},                     24},
    };
    // clang-format on

    const osctap::IpEndpointName kAnyEndpoint;

    // --- ProcessPacket directly: the validation gate --------------------------
    void TestListenerGate() {
        CountingListener listener;

        for (const Malformed& bad : kMalformed) {
            listener.ProcessPacket(bad.data, bad.size, kAnyEndpoint); // must return, not abort
            if (listener.count.load() != 0)
                std::printf("  malformed case delivered a message: %s\n", bad.name);
        }
        CHECK(listener.count.load() == 0);

        char buf[512];
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/ok") << (int32_t)7 << osctap::EndMessage();
            listener.ProcessPacket(p.Data(), (int)p.Size(), kAnyEndpoint);
        }
        CHECK(listener.count.load() == 1 && listener.sum.load() == 7);

        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginBundleImmediate() << osctap::BeginMessage("/a") << (int32_t)10 << osctap::EndMessage()
              << osctap::BeginMessage("/b") << (int32_t)20 << osctap::EndMessage() << osctap::EndBundle();
            listener.ProcessPacket(p.Data(), (int)p.Size(), kAnyEndpoint);
        }
        CHECK(listener.count.load() == 3 && listener.sum.load() == 37);

        // Nesting bound: a bundle nested no deeper than the limit is delivered;
        // one nested deeper is dropped whole (it is never parsed at all).
        listener.SetMaxBundleNestingDepth(2);
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginBundleImmediate() << osctap::BeginBundleImmediate() << osctap::BeginMessage("/2deep")
              << (int32_t)100 << osctap::EndMessage() << osctap::EndBundle() << osctap::EndBundle();
            listener.ProcessPacket(p.Data(), (int)p.Size(), kAnyEndpoint);
        }
        CHECK(listener.count.load() == 4 && listener.sum.load() == 137);
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginBundleImmediate() << osctap::BeginBundleImmediate() << osctap::BeginBundleImmediate()
              << osctap::BeginMessage("/3deep") << (int32_t)1000 << osctap::EndMessage() << osctap::EndBundle()
              << osctap::EndBundle() << osctap::EndBundle();
            listener.ProcessPacket(p.Data(), (int)p.Size(), kAnyEndpoint);
        }
        CHECK(listener.count.load() == 4 && listener.sum.load() == 137);
    }

    // --- MessageMappingOscPacketListener: CRTP dispatch without RTTI -----------
    class Mapper : public osctap::MessageMappingOscPacketListener<Mapper> {
      public:
        int hits = 0;
        Mapper() { RegisterMessageFunction("/mapped", &Mapper::OnMapped); }

      private:
        void OnMapped(const osctap::ReceivedMessage&, const osctap::IpEndpointName&) { ++hits; }
    };

    void TestMessageMapping() {
        Mapper mapper;
        char   buf[64];
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/mapped") << osctap::EndMessage();
            mapper.ProcessPacket(p.Data(), (int)p.Size(), kAnyEndpoint);
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/unmapped") << osctap::EndMessage();
            mapper.ProcessPacket(p.Data(), (int)p.Size(), kAnyEndpoint);
        }
        CHECK(mapper.hits == 1);
    }

    bool WaitForCount(const CountingListener& listener, int n) {
        for (int i = 0; i < 500 && listener.count.load() < n; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return listener.count.load() >= n;
    }

    // --- UDP loopback: malformed datagrams arrive before a valid one ----------
    void TestUdpLoopback() {
        CountingListener listener;

        // The std::nothrow constructors: a networking failure is a returned error,
        // never the fatal handler.
        osctap::UdpListeningReceiveSocket receiver(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        if (const char* err = receiver.OpenError())
            Skip(err);
        osctap::UdpTransmitSocket sender(osctap::IpEndpointName(127, 0, 0, 1, receiver.LocalPort()), std::nothrow);
        if (const char* err = sender.OpenError())
            Skip(err);

        const char* runResult = "TryRun() did not return";
        std::thread runner([&] { runResult = receiver.TryRun(); });

        char                         buf[256];
        osctap::OutboundPacketStream p(buf, sizeof(buf));
        p << osctap::BeginMessage("/udp") << (int32_t)42 << osctap::EndMessage();

        for (const Malformed& bad : kMalformed)
            if (bad.size > 0) // a zero-length datagram is not delivered to the listener
                sender.Send(bad.data, (std::size_t)bad.size);
        sender.Send(p.Data(), p.Size());

        CHECK(WaitForCount(listener, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(20)); // nothing else may arrive

        receiver.AsynchronousBreak();
        runner.join();

        CHECK(runResult == nullptr); // stopped by AsynchronousBreak(), not by an error
        CHECK(listener.count.load() == 1 && listener.sum.load() == 42);
    }

    // --- UDP setup failures are returned, not fatal ----------------------------
    void TestUdpBindConflict() {
        CountingListener         listener;
        osctap::UdpReceiveSocket holder(osctap::IpEndpointName(127, 0, 0, 1, 0), std::nothrow);
        if (const char* err = holder.OpenError())
            Skip(err);
        const osctap::IpEndpointName busy(127, 0, 0, 1, holder.LocalPort());

        osctap::UdpReceiveSocket second(busy, std::nothrow); // port already bound (no SO_REUSEADDR)
        CHECK(second.OpenError() != nullptr && std::strcmp(second.OpenError(), "unable to bind udp socket") == 0);
        CHECK(!second.IsBound());

        osctap::UdpListeningReceiveSocket listening(busy, &listener, std::nothrow);
        CHECK(listening.OpenError() != nullptr);
        // TryRun() reports the setup error at once instead of running an unbound socket.
        CHECK(listening.TryRun() == listening.OpenError());

        // Try* methods on a socket that is open but failed to bind still work.
        CHECK(second.TryBind(osctap::IpEndpointName(127, 0, 0, 1, 0)) == nullptr);
        CHECK(second.IsBound() && second.LocalPort() != 0);
    }

    void TestUdpMulticastErrors() {
        osctap::UdpReceiveSocket s(osctap::IpEndpointName(osctap::IpEndpointName::ANY_ADDRESS, 0), std::nothrow);
        if (const char* err = s.OpenError())
            Skip(err);
        // 127.0.0.1 is not a multicast group: IP_ADD_MEMBERSHIP fails (EINVAL).
        CHECK(s.TryJoinMulticastGroup(osctap::IpEndpointName(127, 0, 0, 1, 0)) != nullptr);
        // Leaving a group that was never joined fails too (EADDRNOTAVAIL).
        CHECK(s.TryLeaveMulticastGroup(osctap::IpEndpointName(239, 255, 0, 77, 0)) != nullptr);
    }

    // Opens /dev/null until the descriptor table is full (or `upTo` is reached), so
    // the next socket()/pipe() fails or lands on a known descriptor number.
    struct DescriptorFiller {
        std::vector<int> fds;
        void             FillUntil(int upTo) {
            for (;;) {
                int fd = ::open("/dev/null", O_RDONLY);
                if (fd < 0)
                    return; // EMFILE: table full
                fds.push_back(fd);
                if (fd >= upTo)
                    return;
            }
        }
        ~DescriptorFiller() {
            for (int fd : fds)
                ::close(fd);
        }
    };

    struct ScopedNoFileLimit {
        struct rlimit saved {};
        bool          ok = false;
        explicit ScopedNoFileLimit(rlim_t soft) {
            if (getrlimit(RLIMIT_NOFILE, &saved) != 0)
                return;
            if (saved.rlim_max != RLIM_INFINITY && soft > saved.rlim_max)
                return;
            struct rlimit lowered = saved;
            lowered.rlim_cur      = soft;
            ok                    = setrlimit(RLIMIT_NOFILE, &lowered) == 0;
        }
        ~ScopedNoFileLimit() {
            if (ok)
                setrlimit(RLIMIT_NOFILE, &saved);
        }
    };

    // Descriptor exhaustion: socket() and pipe() fail. Every std::nothrow
    // constructor reports it; every Try*() on the dead socket returns that error.
    void TestUdpDescriptorExhaustion() {
        CountingListener  listener;
        ScopedNoFileLimit limit(64);
        if (!limit.ok) {
            std::printf("  (descriptor-exhaustion check skipped: cannot set RLIMIT_NOFILE)\n");
            return;
        }
        DescriptorFiller filler;
        filler.FillUntil(1 << 30);

        osctap::UdpTransmitSocket tx(osctap::IpEndpointName(127, 0, 0, 1, 9), std::nothrow);
        CHECK(tx.OpenError() != nullptr && std::strcmp(tx.OpenError(), "unable to create udp socket") == 0);
        CHECK(tx.TryBind(osctap::IpEndpointName(127, 0, 0, 1, 0)) == tx.OpenError());
        CHECK(tx.TryConnect(osctap::IpEndpointName(127, 0, 0, 1, 9)) == tx.OpenError());
        CHECK(tx.TryJoinMulticastGroup(osctap::IpEndpointName(239, 255, 0, 77, 0)) == tx.OpenError());

        osctap::detail::SocketReceiveMultiplexer<osctap::detail::Implementation> mux(std::nothrow);
        CHECK(mux.OpenError() != nullptr
              && std::strcmp(mux.OpenError(), "creation of asynchronous break pipes failed") == 0);
        CHECK(mux.TryRun() == mux.OpenError());
        mux.AsynchronousBreak(); // no pipe to write to -- must not crash

        osctap::UdpListeningReceiveSocket rx(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        CHECK(rx.OpenError() != nullptr);
        CHECK(rx.TryRun() == rx.OpenError());
    }

    // A socket whose descriptor is >= FD_SETSIZE cannot go in select()'s fd_set:
    // FD_SET on it writes out of bounds. TryRun() must refuse it.
    void TestUdpDescriptorAboveFdSetSize() {
        CountingListener  listener;
        ScopedNoFileLimit limit(FD_SETSIZE + 64);
        if (!limit.ok) {
            std::printf("  (FD_SETSIZE check skipped: cannot raise RLIMIT_NOFILE above FD_SETSIZE)\n");
            return;
        }
        DescriptorFiller filler;
        filler.FillUntil(FD_SETSIZE - 1); // the next descriptor is >= FD_SETSIZE

        osctap::UdpListeningReceiveSocket rx(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        if (const char* err = rx.OpenError()) {
            std::printf("  (FD_SETSIZE check skipped: %s)\n", err);
            return;
        }
        const char* err = rx.TryRun(); // must return at once, not block or corrupt memory
        CHECK(err != nullptr && std::strstr(err, "FD_SETSIZE") != nullptr);
        // The background form reports it synchronously and starts no thread.
        CHECK(rx.TryRunInBackground() == err && !rx.IsRunningInBackground());
    }

    // --- Receive loop on a background thread, without std::thread -------------
    void TestUdpBackgroundRun() {
        CountingListener                  listener;
        osctap::UdpListeningReceiveSocket rx(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        if (const char* err = rx.OpenError())
            Skip(err);
        osctap::UdpTransmitSocket tx(osctap::IpEndpointName(127, 0, 0, 1, rx.LocalPort()), std::nothrow);
        if (const char* err = tx.OpenError())
            Skip(err);

        char                         buf[64];
        osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
        p << osctap::BeginMessage("/bg") << (int32_t)5 << osctap::EndMessage();
        CHECK(p.Error() == nullptr && p.IsReady());

        // Start, receive, stop -- twice, so a stop leaves no stray stop request behind.
        for (int round = 1; round <= 2; ++round) {
            CHECK(rx.TryRunInBackground() == nullptr);
            CHECK(rx.IsRunningInBackground());
            CHECK(rx.TryRunInBackground() != nullptr); // already running
            tx.Send(p.Data(), p.Size());
            CHECK(WaitForCount(listener, round));
            CHECK(rx.StopBackground() == nullptr); // stopped normally
            CHECK(!rx.IsRunningInBackground());
        }
        CHECK(rx.StopBackground() == nullptr); // nothing running: a no-op
        CHECK(listener.count.load() == 2 && listener.sum.load() == 10);

        // Setup errors are reported synchronously, with no thread started.
        osctap::UdpListeningReceiveSocket busy(osctap::IpEndpointName(127, 0, 0, 1, rx.LocalPort()), &listener,
                                               std::nothrow);
        CHECK(busy.OpenError() != nullptr);
        CHECK(busy.TryRunInBackground() == busy.OpenError() && !busy.IsRunningInBackground());

        // Destroying a socket whose loop is still running stops and joins it first.
        {
            osctap::UdpListeningReceiveSocket scoped(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
            CHECK(scoped.OpenError() == nullptr && scoped.TryRunInBackground() == nullptr);
        } // must not hang or crash
    }

#if defined(__linux__)
    // A thread that cannot be created is a returned error, not an abort (std::thread
    // would throw, and under -fno-exceptions abort). Forced by capping the address
    // space below what a new thread's stack needs.
    void TestUdpBackgroundThreadStartFailure() {
        CountingListener                  listener;
        osctap::UdpListeningReceiveSocket rx(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        if (const char* err = rx.OpenError())
            Skip(err);

        long  pages = 0;
        FILE* statm = std::fopen("/proc/self/statm", "r");
        if (!statm || std::fscanf(statm, "%ld", &pages) != 1) {
            if (statm)
                std::fclose(statm);
            std::printf("  (thread-start failure check skipped: cannot read /proc/self/statm)\n");
            return;
        }
        std::fclose(statm);
        const rlim_t inUse = (rlim_t)pages * (rlim_t)sysconf(_SC_PAGESIZE);

        struct rlimit saved {};
        getrlimit(RLIMIT_AS, &saved);
        struct rlimit capped = saved;
        capped.rlim_cur      = inUse + 256 * 1024; // far less than a default thread stack
        if (setrlimit(RLIMIT_AS, &capped) != 0) {
            std::printf("  (thread-start failure check skipped: cannot set RLIMIT_AS)\n");
            return;
        }
        const char* err = rx.TryRunInBackground();
        setrlimit(RLIMIT_AS, &saved);

        if (err == nullptr) { // the platform found room after all: not a library failure
            rx.StopBackground();
            std::printf("  (thread-start failure check skipped: thread started despite RLIMIT_AS)\n");
            return;
        }
        CHECK(std::strcmp(err, "unable to start background thread") == 0);
        CHECK(!rx.IsRunningInBackground());
        CHECK(rx.StopBackground() == nullptr);
        // Once resources are back, the same socket starts normally.
        CHECK(rx.TryRunInBackground() == nullptr);
        CHECK(rx.StopBackground() == nullptr);
    }
#endif

    // --- Packet writer: overflow and misuse are recorded, not fatal -------------
    void TestNothrowPacketWriter() {
        char buf[32];
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
            p << osctap::BeginMessage("/overflow") << (int32_t)1 << (int32_t)2 << (int32_t)3 << (int32_t)4
              << osctap::EndMessage();
            CHECK(p.Error() != nullptr && std::strcmp(p.Error(), "out of buffer memory") == 0);
            CHECK(!p.IsReady()); // a partly written packet is never "ready"
            const std::size_t sizeAtError = p.Size();
            p << (int32_t)5 << osctap::EndMessage() << osctap::BeginBundleImmediate();
            CHECK(p.Size() == sizeAtError); // writes after the error are ignored

            p.Clear(); // resets the error; the stream is usable again
            CHECK(p.Error() == nullptr);
            p << osctap::BeginMessage("/ok") << (int32_t)1 << osctap::EndMessage();
            CHECK(p.Error() == nullptr && p.IsReady());

            osctap::ReceivedMessage m(osctap::ReceivedPacket(p.Data(), (osctap::osc_bundle_element_size_t)p.Size()));
            CHECK(std::strcmp(m.AddressPattern(), "/ok") == 0 && m.ArgumentsBegin()->AsInt32Unchecked() == 1);
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
            p << osctap::EndMessage(); // EndMessage with no message in progress
            CHECK(p.Error() != nullptr && std::strstr(p.Error(), "EndMessage") != nullptr);
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
            p << osctap::BeginMessage("/a") << osctap::BeginMessage("/b"); // nested message
            CHECK(p.Error() != nullptr && !p.IsReady());
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
            p << osctap::EndBundle(); // no bundle in progress
            CHECK(p.Error() != nullptr);
        }
        {
            char                         tiny[8];
            osctap::OutboundPacketStream p(tiny, sizeof(tiny), std::nothrow);
            p << osctap::BeginBundleImmediate(); // a bundle header alone needs 16 bytes
            CHECK(p.Error() != nullptr && !p.IsReady());
        }
    }

    // --- TCP loopback: malformed frames on the stream before a valid one ------
    void TestTcpLoopback() {
        CountingListener listener;

        t_inSocketSetup = true;
        osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
        const int                         port = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        t_inSocketSetup                        = false;

        std::thread runner([&] { server.Run(); });

        char                         buf[256];
        osctap::OutboundPacketStream p(buf, sizeof(buf));
        p << osctap::BeginMessage("/tcp") << (int32_t)43 << osctap::EndMessage();

        {
            t_inSocketSetup = true;
            osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port));
            for (const Malformed& bad : kMalformed)
                if (bad.size > 0)
                    client.Send(bad.data, (std::size_t)bad.size);
            client.Send(p.Data(), p.Size());
            t_inSocketSetup = false;

            CHECK(WaitForCount(listener, 1));
        }

        server.AsynchronousBreak();
        runner.join();

        CHECK(listener.count.load() == 1 && listener.sum.load() == 43);
    }

    // --- TCP TrySend: a peer that goes away is an error, not a fatal abort ------
    void TestTcpTrySendAfterPeerCloses() {
        CountingListener             listener;
        char                         buf[64];
        osctap::OutboundPacketStream p(buf, sizeof(buf));
        p << osctap::BeginMessage("/try") << (int32_t)1 << osctap::EndMessage();

        t_inSocketSetup  = true;
        auto*     server = new osctap::TcpListeningReceiveSocket(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
        const int port   = server->LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port));
        t_inSocketSetup = false;

        std::thread runner([&] { server->Run(); });
        CHECK(client.TrySend(p.Data(), p.Size()) == nullptr);
        CHECK(WaitForCount(listener, 1));
        server->AsynchronousBreak();
        runner.join();
        delete server; // closes the accepted connection: the peer is gone

        // The first send after the peer closed may still be buffered by the kernel;
        // a later one fails (RST / EPIPE). MSG_NOSIGNAL keeps SIGPIPE away.
        const char* err = nullptr;
        for (int i = 0; i < 200 && err == nullptr; ++i) {
            err = client.TrySend(p.Data(), p.Size());
            if (err == nullptr)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(err != nullptr);

        // The stream may now hold a partial frame: every later send is refused.
        CHECK(client.TrySend(p.Data(), p.Size()) != nullptr);
    }

    // --- TCP without exceptions: setup errors returned, loop on a background thread
    void TestTcpNothrow() {
        CountingListener                  listener;
        osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        if (const char* err = server.OpenError())
            Skip(err);
        const int port = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;

        // A second server on the same port: the error is returned, not fatal.
        {
            osctap::TcpListeningReceiveSocket busy(osctap::IpEndpointName(127, 0, 0, 1, port), &listener, std::nothrow);
            CHECK(busy.OpenError() != nullptr && std::strcmp(busy.OpenError(), "unable to bind tcp socket") == 0);
            CHECK(busy.TryRun() == busy.OpenError()); // returns at once
            CHECK(busy.TryRunInBackground() == busy.OpenError() && !busy.IsRunningInBackground());
        }

        // Connecting to a port nobody listens on (a server's port, once it is gone).
        int freePort = 0;
        {
            osctap::TcpListeningReceiveSocket gone(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
            CHECK(gone.OpenError() == nullptr);
            freePort = gone.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        }
        {
            osctap::TcpTransmitSocket refused(osctap::IpEndpointName(127, 0, 0, 1, freePort), std::nothrow);
            CHECK(refused.OpenError() != nullptr
                  && std::strcmp(refused.OpenError(), "unable to connect tcp socket") == 0);
            char buf[4] = {0};
            CHECK(refused.TrySend(buf, sizeof(buf)) == refused.OpenError());
        }

        char                         buf[64];
        osctap::OutboundPacketStream p(buf, sizeof(buf), std::nothrow);
        p << osctap::BeginMessage("/tcpbg") << (int32_t)7 << osctap::EndMessage();
        CHECK(p.IsReady());

        // Start, receive, stop -- twice, so a stop leaves no stray stop request behind.
        for (int round = 1; round <= 2; ++round) {
            CHECK(server.TryRunInBackground() == nullptr);
            CHECK(server.IsRunningInBackground());
            CHECK(server.TryRunInBackground() != nullptr); // already running
            osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port), std::nothrow);
            if (const char* err = client.OpenError())
                Skip(err);
            CHECK(client.TrySend(p.Data(), p.Size()) == nullptr);
            CHECK(WaitForCount(listener, round));
            CHECK(server.StopBackground() == nullptr); // stopped normally
            CHECK(!server.IsRunningInBackground());
        }
        CHECK(server.StopBackground() == nullptr); // nothing running: a no-op
        CHECK(listener.count.load() == 2 && listener.sum.load() == 14);

        // Destroying a server whose loop is still running stops and joins it first.
        {
            osctap::TcpListeningReceiveSocket scoped(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
            CHECK(scoped.OpenError() == nullptr && scoped.TryRunInBackground() == nullptr);
        } // must not hang or crash
    }

    // Descriptor exhaustion: every TCP std::nothrow constructor reports it.
    void TestTcpDescriptorExhaustion() {
        CountingListener  listener;
        ScopedNoFileLimit limit(64);
        if (!limit.ok) {
            std::printf("  (TCP descriptor-exhaustion check skipped: cannot set RLIMIT_NOFILE)\n");
            return;
        }
        DescriptorFiller filler;
        filler.FillUntil(1 << 30);

        osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        CHECK(server.OpenError() != nullptr
              && std::strcmp(server.OpenError(), "creation of asynchronous break pipes failed") == 0);
        CHECK(server.TryRun() == server.OpenError());
        CHECK(server.TryRunInBackground() == server.OpenError());
        server.AsynchronousBreak(); // no pipe to write to -- must not crash

        osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, 9), std::nothrow);
        CHECK(client.OpenError() != nullptr && std::strcmp(client.OpenError(), "unable to create tcp socket") == 0);

        // Room for the break pipe but not the listening socket: the pipe is released.
        if (filler.fds.size() >= 2) {
            ::close(filler.fds.back());
            filler.fds.pop_back();
            ::close(filler.fds.back());
            filler.fds.pop_back();
            osctap::TcpListeningReceiveSocket partial(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
            CHECK(partial.OpenError() != nullptr
                  && std::strcmp(partial.OpenError(), "unable to create tcp socket") == 0);
            // Both pipe descriptors were closed again: exactly two can be opened.
            const std::size_t before = filler.fds.size();
            filler.FillUntil(1 << 30);
            CHECK(filler.fds.size() == before + 2);
        }
    }

    // A listening socket select() cannot watch: refused, not overrun.
    void TestTcpDescriptorAboveFdSetSize() {
        CountingListener  listener;
        ScopedNoFileLimit limit(FD_SETSIZE + 64);
        if (!limit.ok) {
            std::printf("  (TCP FD_SETSIZE check skipped: cannot raise RLIMIT_NOFILE above FD_SETSIZE)\n");
            return;
        }
        DescriptorFiller filler;
        filler.FillUntil(FD_SETSIZE - 1);

        osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener, std::nothrow);
        if (const char* err = server.OpenError()) {
            std::printf("  (TCP FD_SETSIZE check skipped: %s)\n", err);
            return;
        }
        const char* err = server.TryRun(); // must return at once, not block or corrupt memory
        CHECK(err != nullptr && std::strstr(err, "FD_SETSIZE") != nullptr);
        CHECK(server.TryRunInBackground() == err && !server.IsRunningInBackground());
    }

} // namespace

int main() {
#if defined(__linux__)
    // First, before any thread exists: glibc caches the stacks of joined threads,
    // and a cached stack would let pthread_create() succeed despite the cap.
    TestUdpBackgroundThreadStartFailure();
#endif
    TestListenerGate();
    TestUdpLoopback();
    TestTcpLoopback();
    TestUdpBindConflict();
    TestUdpMulticastErrors();
    TestUdpDescriptorExhaustion();
    TestUdpDescriptorAboveFdSetSize();
    TestUdpBackgroundRun();
    TestNothrowPacketWriter();
    TestMessageMapping();
    TestTcpTrySendAfterPeerCloses();
    TestTcpNothrow();
    TestTcpDescriptorExhaustion();
    TestTcpDescriptorAboveFdSetSize();

    if (failures == 0)
        std::printf("OscNoExceptionsTest: OK (malformed packets dropped directly and over UDP/TCP; "
                    "RTTI-free mapping; TrySend survives a closed peer; nothrow UDP and TCP setup, "
                    "background threads and packet writer)\n");
    return failures == 0 ? 0 : 1;
}
