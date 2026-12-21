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

    And running out of descriptors: a pending connection that accept() cannot take
    is refused through the server's spare descriptor, or, without one, the loop
    pauses instead of spinning on the listening socket, and serves the client once
    descriptors are free again. Both run the loop with RunInBackground().
*/

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new> // std::nothrow
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32 // the FD_SETSIZE check is POSIX-only (the win32 job also builds this file)
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <time.h>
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

    std::size_t BuildMessage(char* buf, std::size_t cap, const char* address) {
        osctap::OutboundPacketStream p(buf, cap);
        p << osctap::BeginMessage(address) << (int32_t)1 << osctap::EndMessage();
        return p.Size();
    }

    // Both ways of handling a setup error report the same text.
    void TestThrowingMatchesNothrow() {
        RecordingListener listener;
        int               freePort = 0;
        {
            osctap::TcpListeningReceiveSocket gone(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
            freePort = gone.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        }
        osctap::TcpTransmitSocket quiet(osctap::IpEndpointName(127, 0, 0, 1, freePort), std::nothrow);
        CHECK(quiet.OpenError() != nullptr);
        bool same = false;
        try {
            osctap::TcpTransmitSocket loud(osctap::IpEndpointName(127, 0, 0, 1, freePort));
        }
        catch (const std::runtime_error& e) {
            same = quiet.OpenError() && std::strcmp(e.what(), quiet.OpenError()) == 0;
        }
        CHECK(same);
    }

    // The receive loop on a thread the server owns (pthread_create / CreateThread):
    // start, receive, stop -- twice -- and destroy a server whose loop is running.
    void TestBackgroundRun() {
        RecordingListener                 listener;
        osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
        const int                         port = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
        char                              buf[64];
        for (int round = 1; round <= 2; ++round) {
            server.RunInBackground();
            CHECK(server.IsRunningInBackground());
            bool threw = false;
            try {
                server.RunInBackground(); // already running
            }
            catch (const std::runtime_error&) {
                threw = true;
            }
            CHECK(threw);
            osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port));
            client.Send(buf, BuildMessage(buf, sizeof(buf), "/bg"));
            for (int i = 0; i < 500 && listener.count.load() < round; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            CHECK(server.StopBackground() == nullptr);
            CHECK(!server.IsRunningInBackground());
        }
        CHECK(listener.count.load() == 2);
        {
            RecordingListener                 other;
            osctap::TcpListeningReceiveSocket scoped(osctap::IpEndpointName(127, 0, 0, 1, 0), &other);
            scoped.RunInBackground();
        } // must stop and join, not hang or crash
    }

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

    double ProcessCpuSeconds() {
        struct timespec ts;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
        return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    }

    // CPU the whole process uses while the main thread sleeps for `seconds`: about
    // zero if the receive loop waits, about `seconds` if it spins.
    double CpuWhileIdle(double seconds) {
        const double start = ProcessCpuSeconds();
        std::this_thread::sleep_for(std::chrono::milliseconds((int)(seconds * 1000)));
        return ProcessCpuSeconds() - start;
    }

    void CloseOne(DescriptorFiller& filler) {
        ::close(filler.fds.back());
        filler.fds.pop_back();
    }

    // With every descriptor in use, accept() fails (EMFILE) but the connection stays
    // queued, so the listening socket stays readable. The loop used to call select()
    // and accept() again at once, forever, at 100% CPU.
    void TestOutOfDescriptors() {
        ScopedNoFileLimit limit(128);
        if (!limit.ok) {
            std::printf("  (out-of-descriptors check skipped: cannot set RLIMIT_NOFILE)\n");
            return;
        }
        char        buf[64];
        std::size_t n;

        // 1. The server holds a spare descriptor: it gives it up for a moment to accept
        //    the pending connection and refuse it, and keeps serving.
        {
            RecordingListener                 listener;
            osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
            const int port = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
            server.RunInBackground();

            DescriptorFiller filler;
            filler.FillUntil(1 << 30);
            CloseOne(filler); // room for the client's socket only
            {
                osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port), std::nothrow);
                CHECK(client.OpenError() == nullptr);
                n           = BuildMessage(buf, sizeof(buf), "/refused");
                bool failed = false;
                for (int i = 0; i < 400 && !failed; ++i) {
                    failed = client.TrySend(buf, n) != nullptr;
                    if (!failed)
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                CHECK(failed); // refused, not left queued
            }
            filler.Release();

            osctap::TcpTransmitSocket ok(osctap::IpEndpointName(127, 0, 0, 1, port));
            n = BuildMessage(buf, sizeof(buf), "/served");
            ok.Send(buf, n);
            for (int i = 0; i < 500 && listener.count.load() < 1; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            CHECK(server.StopBackground() == nullptr);
            CHECK(listener.addresses.size() == 1 && listener.addresses[0] == "/served");
        }

        // 2. No spare descriptor (none was free when the server was set up): the loop
        //    pauses between attempts instead of spinning, and serves clients again once
        //    descriptors are free. On Linux the kernel keeps the queued connection, so
        //    its message is delivered then; macOS/BSD drop a connection whose accept()
        //    ran out of descriptors (that client sees a reset), so there only the
        //    new client is checked.
        {
            RecordingListener listener;
            DescriptorFiller  filler;
            filler.FillUntil(1 << 30);
            CloseOne(filler); // the break pipe ...
            CloseOne(filler);
            CloseOne(filler); // ... and the listening socket; nothing left for the spare
            osctap::TcpListeningReceiveSocket server(osctap::IpEndpointName(127, 0, 0, 1, 0), &listener);
            const int port = server.LocalEndpointFor(osctap::IpEndpointName(127, 0, 0, 1, 0)).port;
            server.RunInBackground();

            CloseOne(filler); // room for the client's socket only
            osctap::TcpTransmitSocket client(osctap::IpEndpointName(127, 0, 0, 1, port), std::nothrow);
            CHECK(client.OpenError() == nullptr);
            n = BuildMessage(buf, sizeof(buf), "/queued");
            CHECK(client.TrySend(buf, n) == nullptr); // buffered until the server accepts

            const double cpu = CpuWhileIdle(0.5);
            CHECK(cpu < 0.15); // a spinning loop uses about 0.5 s here
            if (cpu >= 0.15)
                std::printf("  receive loop used %.3f s of CPU in 0.5 s while out of descriptors\n", cpu);

            filler.Release();
#if defined(__linux__)
            for (int i = 0; i < 500 && listener.count.load() < 1; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            CHECK(listener.count.load() == 1);
#endif
            const int before = listener.count.load();
            {
                osctap::TcpTransmitSocket fresh(osctap::IpEndpointName(127, 0, 0, 1, port));
                n = BuildMessage(buf, sizeof(buf), "/fresh");
                fresh.Send(buf, n);
                for (int i = 0; i < 500 && listener.count.load() < before + 1; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(server.StopBackground() == nullptr);
            CHECK(!listener.addresses.empty() && listener.addresses.back() == "/fresh");
#if defined(__linux__)
            CHECK(listener.addresses.size() == 2 && listener.addresses[0] == "/queued");
#endif
        }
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
    TestOutOfDescriptors();
#endif
    TestThrowingMatchesNothrow();
    TestBackgroundRun();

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
                    "; FD_SETSIZE connections refused; no spin when out of descriptors"
#endif
                    ")\n");
    return failures == 0 ? 0 : 1;
}
