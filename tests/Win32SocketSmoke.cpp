/*
    OscTap win32 socket-backend compile/link smoke (Windows-only).

    The win32 socket backend (ip/win32/UdpSocket.h, NetworkingUtils.h) had no compiled
    coverage: the POSIX demos/tests are gated off Windows, and nothing else pulled
    the win32 sockets into a build. This TU closes that gap. It is built by the
    existing windows-latest CI legs via the WIN32-gated CMake target, so the
    getaddrinfo port and the rest of the win32 backend now actually compile + link
    on every push.

    It is a *compile/link* smoke, not a runtime network test: the socket paths are
    instantiated and linked (so a hard error or missing symbol fails the build) but
    are guarded behind a condition that is never taken, so CI needs no live network.
    Only IpEndpointName string formatting actually runs.
*/

#include <cstdio>
#include <new> // std::nothrow

#include "osctap/ip/IpEndpointName.h"
#include "osctap/ip/PacketListener.h"
#include "osctap/ip/TcpSocket.h"
#include "osctap/ip/UdpSocket.h"
#include "osctap/osc/OscOutboundPacketStream.h"

namespace {

    class NullListener : public osctap::PacketListener {
      public:
        void ProcessPacket(const char*, int, const osctap::IpEndpointName&) override {}
    };

    // Defined and ODR-used (its address is taken below) but never executed on CI.
    // Forces the win32 UdpSocket / SocketReceiveMultiplexer template members -- the
    // ctor, Bind/SendTo/Send, Run/AsynchronousBreak, and the getaddrinfo-based
    // GetHostByName -- to compile and link.
    void exercise_win32_backend() {
        osctap::IpEndpointName ep("127.0.0.1", 9000); // -> GetHostByName -> getaddrinfo

        osctap::UdpTransmitSocket tx(ep);
        char                      buf[8] = {0};
        tx.Send(buf, sizeof(buf));

        NullListener                      listener;
        osctap::UdpListeningReceiveSocket rx(osctap::IpEndpointName(osctap::IpEndpointName::ANY_ADDRESS, 9000),
                                             &listener);
        rx.AsynchronousBreak();

        // Non-throwing UDP API (std::nothrow constructors + Try*()), also usable with
        // exceptions disabled.
        osctap::UdpListeningReceiveSocket quietRx(osctap::IpEndpointName(osctap::IpEndpointName::ANY_ADDRESS, 9002),
                                                  &listener, std::nothrow);
        if (quietRx.OpenError() == nullptr && quietRx.TryRun() == nullptr) {
            osctap::UdpTransmitSocket quietTx(ep, std::nothrow);
            osctap::IpEndpointName    local;
            (void)quietTx.TryLocalEndpointFor(ep, local);
            (void)quietTx.TryJoinMulticastGroup(osctap::IpEndpointName(239, 255, 0, 1, 0));
            (void)quietTx.TryLeaveMulticastGroup(osctap::IpEndpointName(239, 255, 0, 1, 0));
        }
        // Receive loop on a socket-owned thread (CreateThread), errors returned.
        if (quietRx.TryRunInBackground() == nullptr && quietRx.IsRunningInBackground()) {
            (void)quietRx.StopBackground();
        }
        osctap::detail::SocketReceiveMultiplexer<osctap::detail::Implementation> quietMux(std::nothrow);
        if (quietMux.OpenError() == nullptr) {
            (void)quietMux.TryRunInBackground(); // no sockets: waits only for the break
            (void)quietMux.StopBackground();
        }
        rx.RunInBackground();
        rx.StopBackground();

        // TCP backend (ip/win32/TcpSocket.h): client Send + connection-aware server.
        osctap::TcpTransmitSocket tcpTx(ep);
        tcpTx.Send(buf, sizeof(buf));

        osctap::TcpListeningReceiveSocket tcpRx(osctap::IpEndpointName(osctap::IpEndpointName::ANY_ADDRESS, 9001),
                                                &listener);
        tcpRx.Run();
        tcpRx.AsynchronousBreak();
        tcpRx.RunInBackground();
        tcpRx.StopBackground();

        // Non-throwing TCP API.
        osctap::TcpTransmitSocket quietTcpTx(ep, std::nothrow);
        if (quietTcpTx.OpenError() == nullptr)
            (void)quietTcpTx.TrySend(buf, sizeof(buf));
        osctap::TcpListeningReceiveSocket quietTcpRx(osctap::IpEndpointName(osctap::IpEndpointName::ANY_ADDRESS, 9003),
                                                     &listener, std::nothrow);
        if (quietTcpRx.OpenError() == nullptr && quietTcpRx.TryRunInBackground() == nullptr
            && quietTcpRx.IsRunningInBackground())
            (void)quietTcpRx.StopBackground();
        (void)quietTcpRx.TryRun();
    }

} // namespace

int main(int argc, char** /*argv*/) {
    // Actually runs (no network): exercise IpEndpointName formatting.
    char s[osctap::IpEndpointName::ADDRESS_AND_PORT_STRING_LENGTH];
    osctap::IpEndpointName(127, 0, 0, 1, 9000).AddressAndPortAsString(s);
    std::printf("win32 socket smoke: %s\n", s);

    // ODR-use the socket exercise so it links, but never call it on CI.
    void (*fn)() = &exercise_win32_backend;
    if (argc == 0x7fffffff) // never true; opaque to the optimiser
        fn();

    return 0;
}
