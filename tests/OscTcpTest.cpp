/*
    OscTap OSC-over-TCP loopback test (POSIX).

    Drives the real TcpListeningReceiveSocket / TcpTransmitSocket over loopback:
    a server runs on one thread; a client connects and sends several OSC messages,
    including a large one that spans multiple TCP segments (exercising the
    per-connection deframer's reassembly through actual sockets, not just a unit
    test). Verifies every packet arrives intact and in order, then stops the
    server with AsynchronousBreak() from the main thread.

    Also checks the select() limit: a connection accepted on a descriptor at or
    above FD_SETSIZE is refused (closed) while the server keeps serving, and Run()
    refuses a listening socket above the limit instead of overflowing the fd_set.
*/

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32 // the FD_SETSIZE check is POSIX-only (the win32 job also builds this file)
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <unistd.h>
#endif

#include "osctap/ip/IpEndpointName.h"
#include "osctap/ip/TcpSocket.h"
#include "osctap/osc/OscOutboundPacketStream.h"
#include "osctap/osc/OscPacketListener.h"

namespace {

    class RecordingListener : public osctap::OscPacketListener {
      public:
        std::atomic<int>         count{0};
        std::vector<std::string> addresses; // written by server thread, read after join
        std::vector<int>         sizes;     // payload size hint per message

      protected:
        void ProcessMessage(const osctap::ReceivedMessage& m, const osctap::IpEndpointName&) override {
            addresses.emplace_back(m.AddressPattern());
            int  sz = 0;
            auto a  = m.ArgumentsBegin();
            if (a != m.ArgumentsEnd()) {
                if (a->IsInt32())
                    sz = a->AsInt32Unchecked();
                else if (a->IsString())
                    sz = (int)std::strlen(a->AsStringUnchecked());
            }
            sizes.push_back(sz);
            count.fetch_add(1, std::memory_order_relaxed);
        }
    };

    int failures = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

#ifndef _WIN32
    // Opens /dev/null until a descriptor >= `upTo` is open, so the next socket
    // lands at a known number (or until the table is full).
    struct DescriptorFiller {
        std::vector<int> fds;
        void             FillUntil(int upTo) {
            for (;;) {
                int fd = ::open("/dev/null", O_RDONLY);
                if (fd < 0)
                    return;
                fds.push_back(fd);
                if (fd >= upTo)
                    return;
            }
        }
        void Release() {
            for (int fd : fds)
                ::close(fd);
            fds.clear();
        }
        ~DescriptorFiller() { Release(); }
    };

    struct ScopedNoFileLimit {
        struct rlimit saved {};
        bool          ok = false;
        explicit ScopedNoFileLimit(rlim_t soft) {
            if (getrlimit(RLIMIT_NOFILE, &saved) != 0)
                return;
            if (saved.rlim_max != RLIM_INFINITY && soft > saved.rlim_max)
                return;
            struct rlimit raised = saved;
            raised.rlim_cur      = soft;
            ok                   = setrlimit(RLIMIT_NOFILE, &raised) == 0;
        }
        ~ScopedNoFileLimit() {
            if (ok)
                setrlimit(RLIMIT_NOFILE, &saved);
        }
    };

    std::size_t BuildMessage(char* buf, std::size_t cap, const char* address) {
        osctap::OutboundPacketStream p(buf, cap);
        p << osctap::BeginMessage(address) << (int32_t)1 << osctap::EndMessage();
        return p.Size();
    }

    // A client can make the server accept() onto a descriptor >= FD_SETSIZE just by
    // connecting while the process has many files open. FD_SET on that descriptor
    // used to write past the fd_set. The server must refuse that connection and keep
    // serving others.
    void TestDescriptorAboveFdSetSize() {
        ScopedNoFileLimit limit(FD_SETSIZE + 64);
        if (!limit.ok) {
            std::printf("  (FD_SETSIZE check skipped: cannot raise RLIMIT_NOFILE above FD_SETSIZE)\n");
            return;
        }

        RecordingListener                 listener;
        osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
        const int                         port = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        std::thread                       serverThread([&] { server.Run(); });

        char        buf[64];
        std::size_t n;

        // The client socket and the accepted one both land at or above FD_SETSIZE.
        DescriptorFiller filler;
        filler.FillUntil(FD_SETSIZE - 1);
        {
            osctap::TcpTransmitSocket refused(osctap::IpEndpointName(127, 0, 0, 1, port));
            CHECK(refused.Socket() >= FD_SETSIZE);
            n = BuildMessage(buf, sizeof(buf), "/refused");
            // The server closes the connection on accept: the first send may still be
            // buffered by the kernel, a later one fails once the reset arrives.
            bool failed = false;
            for (int i = 0; i < 400 && !failed; ++i) {
                failed = refused.TrySend(buf, n) != nullptr;
                if (!failed)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            CHECK(failed);
        }

        // Run() refuses a listening socket it could not put in the fd_set.
        {
            RecordingListener                 unused;
            osctap::TcpListeningReceiveSocket high(osctap::IpEndpointName(127, 0, 0, 1, 0), &unused);
            CHECK(high.Socket() >= FD_SETSIZE);
            bool threw = false;
            try {
                high.Run(); // must return at once, not block or corrupt memory
            }
            catch (const std::runtime_error& e) {
                threw = std::strstr(e.what(), "FD_SETSIZE") != nullptr;
            }
            CHECK(threw);
        }
        filler.Release();

        // The server is still running and serves a new connection.
        {
            osctap::TcpTransmitSocket ok(osctap::IpEndpointName(127, 0, 0, 1, port));
            n = BuildMessage(buf, sizeof(buf), "/after");
            CHECK(ok.TrySend(buf, n) == nullptr);
            for (int i = 0; i < 500 && listener.count.load() < 1; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        server.AsynchronousBreak();
        serverThread.join();
        CHECK(listener.count.load() == 1);
        CHECK(listener.addresses.size() == 1 && listener.addresses[0] == "/after");
    }
#endif // !_WIN32

} // namespace

int main() {
    RecordingListener listener;

    // Bind the server to an OS-assigned loopback port, then discover it. A bind
    // failure means the environment forbids loopback networking (some sandboxed
    // CI) -> skip rather than fail, matching OscUdpTest / OscConcurrencyTest.
    osctap::TcpListeningReceiveSocket* serverPtr = nullptr;
    try {
        serverPtr = new osctap::TcpListeningReceiveSocket(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
    }
    catch (const std::exception& e) {
        std::printf("OscTcpTest: SKIP (cannot bind loopback TCP: %s)\n", e.what());
        return 0;
    }
    osctap::TcpListeningReceiveSocket& server = *serverPtr;
    const int                          port   = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
    CHECK(port > 0);

    std::thread serverThread([&] { server.Run(); });

    // Client: connect and send four messages. The last is large enough to be
    // split across TCP segments, forcing the server-side deframer to reassemble.
    const std::string big(4000, 'x');
    bool              sent = false;
    try {
        osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port));
        char                      buf[8192];
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/m1") << (int32_t)11 << osctap::EndMessage();
            client.Send(p.Data(), p.Size());
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/m2") << (int32_t)22 << osctap::EndMessage();
            client.Send(p.Data(), p.Size());
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/m3") << "hello" << osctap::EndMessage();
            client.Send(p.Data(), p.Size());
        }
        {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage("/big") << big.c_str() << osctap::EndMessage();
            client.Send(p.Data(), p.Size());
        }
        sent = true;
    }
    catch (const std::exception& e) {
        // Connect/send denied by the environment -> skip (not a library failure).
        std::printf("OscTcpTest: SKIP (loopback TCP send unavailable: %s)\n", e.what());
    }

    // Wait (bounded) for all four to arrive, then stop the server.
    if (sent) {
        for (int i = 0; i < 500 && listener.count.load() < 4; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    server.AsynchronousBreak();
    serverThread.join();
    delete serverPtr;

    if (!sent)
        return 0; // skipped: send path unavailable in this environment

    // Send() after the peer has gone: built on TrySend(), it must still report the
    // failure by throwing std::runtime_error (the kernel may buffer the first send).
    {
        RecordingListener lonely;
        auto*             srv = new osctap::TcpListeningReceiveSocket(osctap::IpEndpointName(127, 0, 0, 1, 0), &lonely);
        const int         prt = srv->LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        auto*             cli = new osctap::TcpTransmitSocket(osctap::IpEndpointName(127, 0, 0, 1, prt));
        std::thread       t([&] { srv->Run(); });
        srv->AsynchronousBreak();
        t.join();
        delete srv; // the peer is gone (accepted or not, its connection is closed/reset)

        char                         buf[64];
        osctap::OutboundPacketStream p(buf, sizeof(buf));
        p << osctap::BeginMessage("/gone") << osctap::EndMessage();
        bool threw = false;
        for (int i = 0; i < 200 && !threw; ++i) {
            try {
                cli->Send(p.Data(), p.Size());
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            catch (const std::runtime_error&) {
                threw = true;
            }
        }
        CHECK(threw);
        delete cli;
    }

#ifndef _WIN32
    TestDescriptorAboveFdSetSize();
#endif

    CHECK(listener.count.load() == 4);
    if (listener.addresses.size() == 4) {
        CHECK(listener.addresses[0] == "/m1" && listener.sizes[0] == 11);
        CHECK(listener.addresses[1] == "/m2" && listener.sizes[1] == 22);
        CHECK(listener.addresses[2] == "/m3" && listener.sizes[2] == 5);     // strlen("hello")
        CHECK(listener.addresses[3] == "/big" && listener.sizes[3] == 4000); // reassembled
    }

    if (failures == 0)
        std::printf("OscTcpTest: OK (4 packets over TCP, incl. a reassembled 4000-byte message"
#ifndef _WIN32
                    "; FD_SETSIZE connections refused"
#endif
                    ")\n");
    return failures == 0 ? 0 : 1;
}
