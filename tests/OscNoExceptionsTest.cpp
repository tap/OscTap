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
      * MessageMappingOscPacketListener dispatches without RTTI;
      * TcpTransmitSocket::TrySend reports a disconnected peer as an error
        instead of aborting, and refuses further sends on the broken stream.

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
} // namespace

// Must be defined before any OscTap header is included.
#define OSCTAP_FATAL_HANDLER(whatCStr) TestFatal(whatCStr)

#include <chrono>
#include <cstring>
#include <thread>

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

        t_inSocketSetup = true;
        osctap::UdpListeningReceiveSocket receiver(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
        osctap::UdpTransmitSocket         sender(osctap::IpEndpointName(127, 0, 0, 1, receiver.LocalPort()));
        t_inSocketSetup = false;

        std::thread runner([&] { receiver.Run(); });

        char                         buf[256];
        osctap::OutboundPacketStream p(buf, sizeof(buf));
        p << osctap::BeginMessage("/udp") << (int32_t)42 << osctap::EndMessage();

        t_inSocketSetup = true;
        for (const Malformed& bad : kMalformed)
            if (bad.size > 0) // a zero-length datagram is not delivered to the listener
                sender.Send(bad.data, (std::size_t)bad.size);
        sender.Send(p.Data(), p.Size());
        t_inSocketSetup = false;

        CHECK(WaitForCount(listener, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(20)); // nothing else may arrive

        receiver.AsynchronousBreak();
        runner.join();

        CHECK(listener.count.load() == 1 && listener.sum.load() == 42);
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

} // namespace

int main() {
    TestListenerGate();
    TestUdpLoopback();
    TestTcpLoopback();
    TestMessageMapping();
    TestTcpTrySendAfterPeerCloses();

    if (failures == 0)
        std::printf("OscNoExceptionsTest: OK (malformed packets dropped directly and over UDP/TCP; "
                    "RTTI-free mapping; TrySend survives a closed peer)\n");
    return failures == 0 ? 0 : 1;
}
