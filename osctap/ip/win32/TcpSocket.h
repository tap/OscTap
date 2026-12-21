/*
  oscpack -- Open Sound Control (OSC) packet manipulation library
    http://www.rossbencina.com/code/oscpack

    Copyright (c) 2004-2013 Ross Bencina <rossb@audiomulch.com>

  Permission is hereby granted, free of charge, to any person obtaining
  a copy of this software and associated documentation files
  (the "Software"), to deal in the Software without restriction,
  including without limitation the rights to use, copy, modify, merge,
  publish, distribute, sublicense, and/or sell copies of the Software,
  and to permit persons to whom the Software is furnished to do so,
  subject to the following conditions:

  The above copyright notice and this permission notice shall be
  included in all copies or substantial portions of the Software.

  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR
  ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
  CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
  WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/
#ifndef INCLUDED_OSCTAP_WIN32_TCPSOCKET_H
#define INCLUDED_OSCTAP_WIN32_TCPSOCKET_H

// Reuse the win32 socket includes, NetworkInitializer (WSAStartup), and the
// SockaddrFromIpEndpointName / IpEndpointNameFromSockaddr helpers from the UDP
// backend.
#include <atomic>
#include <cstring> // std::memset
#include <map>
#include <new> // std::nothrow_t
#include <stdexcept>
#include <vector>

#include <ws2tcpip.h> // TCP_NODELAY, IPPROTO_TCP

#include "osctap/ip/IpEndpointName.h" // complete type before the helpers below use it
#include "osctap/ip/PacketListener.h"
#include "osctap/ip/win32/UdpSocket.h"
#include "osctap/osc/OscConfig.h" // OSCTAP_THROW
#include "osctap/osc/OscStreamFraming.h"

namespace tap::osc {
    namespace win32 {

        // Mirrors ip/posix/TcpSocket.h on Winsock. The connection-aware server uses
        // select() (Winsock supports select() over SOCKETs) with a self-connected UDP
        // "break" socket standing in for the posix self-pipe, so AsynchronousBreak()
        // works from another thread / signal handler.
        //
        // Errors are handled the same two ways as on posix: plain constructors, Send()
        // and Run() throw std::runtime_error (or reach OSCTAP_THROW's fatal handler with
        // exceptions disabled); std::nothrow constructors, OpenError(), TrySend(),
        // TryRun() and TryRunInBackground() never throw.
        //
        // Runtime-tested by the win32-wine CI job (MinGW cross-compile + Wine) and
        // compiled by the windows-latest legs; the posix backend is the reference.

        class TcpTransmitSocket {
          public:
            explicit TcpTransmitSocket(const IpEndpointName& remoteEndpoint) {
                if (const char* err = Open(remoteEndpoint))
                    OSCTAP_THROW(std::runtime_error(err));
            }

            TcpTransmitSocket(const IpEndpointName& remoteEndpoint, std::nothrow_t) { (void)Open(remoteEndpoint); }

            ~TcpTransmitSocket() {
                if (socket_ != INVALID_SOCKET)
                    closesocket(socket_);
            }

            TcpTransmitSocket(const TcpTransmitSocket&)            = delete;
            TcpTransmitSocket& operator=(const TcpTransmitSocket&) = delete;

            // nullptr if the socket is connected, else why it could not be.
            const char* OpenError() const { return openError_; }

            // Send one complete OSC packet, length-prefixed. Blocks until fully written.
            // Returns nullptr on success, else a static error string -- never throws, so a
            // peer that disconnects is an ordinary, recoverable result (also on a
            // -fno-exceptions build, where Send() would hit the fatal handler).
            //
            // A failed send may have written part of a frame, which desynchronizes the
            // stream's framing for good: the socket is then marked broken and every later
            // TrySend()/Send() fails at once. Reconnect with a new TcpTransmitSocket.
            const char* TrySend(const char* data, std::size_t size) {
                if (openError_)
                    return openError_;
                if (broken_)
                    return "tcp connection broken by an earlier send failure";
                char header[OSC_STREAM_FRAME_HEADER_SIZE];
                WriteOscStreamFrameHeader(header, (uint32_t)size);
                if (!SendAll(header, OSC_STREAM_FRAME_HEADER_SIZE) || !SendAll(data, size)) {
                    broken_ = true;
                    return "tcp send failed";
                }
                return nullptr;
            }

            // Throwing form of TrySend(): throws std::runtime_error on failure (or, with
            // exceptions disabled, reaches OSCTAP_THROW's fatal handler).
            void Send(const char* data, std::size_t size) {
                if (const char* err = TrySend(data, size))
                    OSCTAP_THROW(std::runtime_error(err));
            }

            SOCKET Socket() const { return socket_; }

          private:
            const char* Open(const IpEndpointName& remoteEndpoint) {
                NetworkInitializer::instance();

                socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
                if (socket_ == INVALID_SOCKET)
                    return openError_ = "unable to create tcp socket";

                int one = 1;
                setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));

                struct sockaddr_in addr;
                SockaddrFromIpEndpointName(addr, remoteEndpoint);
                if (::connect(socket_, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
                    closesocket(socket_);
                    socket_           = INVALID_SOCKET;
                    return openError_ = "unable to connect tcp socket";
                }
                return nullptr;
            }

            bool SendAll(const char* p, std::size_t n) {
                std::size_t sent = 0;
                while (sent < n) {
                    int r = ::send(socket_, p + sent, (int)(n - sent), 0);
                    if (r == SOCKET_ERROR)
                        return false;
                    sent += (std::size_t)r;
                }
                return true;
            }

            SOCKET      socket_    = INVALID_SOCKET;
            bool        broken_    = false;
            const char* openError_ = nullptr;
        };

        class TcpListeningReceiveSocket {
            struct Connection {
                IpEndpointName    peer;
                OscStreamDeframer deframer;
                Connection(const IpEndpointName& p, uint32_t maxFrame)
                    : peer(p)
                    , deframer(maxFrame) {}
            };

          public:
            TcpListeningReceiveSocket(const IpEndpointName& localEndpoint, PacketListener* listener,
                                      uint32_t maxFrameSize = OSC_DEFAULT_MAX_FRAME_SIZE)
                : listener_(listener)
                , maxFrameSize_(maxFrameSize) {
                if (const char* err = Open(localEndpoint))
                    OSCTAP_THROW(std::runtime_error(err));
            }

            TcpListeningReceiveSocket(const IpEndpointName& localEndpoint, PacketListener* listener, std::nothrow_t,
                                      uint32_t maxFrameSize = OSC_DEFAULT_MAX_FRAME_SIZE)
                : listener_(listener)
                , maxFrameSize_(maxFrameSize) {
                (void)Open(localEndpoint);
            }

            ~TcpListeningReceiveSocket() {
                StopBackground(); // before Cleanup(): the loop uses the sockets
                Cleanup();
            }

            TcpListeningReceiveSocket(const TcpListeningReceiveSocket&)            = delete;
            TcpListeningReceiveSocket& operator=(const TcpListeningReceiveSocket&) = delete;

            // nullptr if the server is listening, else why it could not be set up.
            const char* OpenError() const { return openError_; }

            IpEndpointName LocalEndpointFor(const IpEndpointName& requested) const {
                struct sockaddr_in addr;
                socklen_t          len = sizeof(addr);
                if (getsockname(listenSocket_, (struct sockaddr*)&addr, &len) == 0)
                    return IpEndpointName(requested.address, ntohs(addr.sin_port));
                return requested;
            }

            // Runs the receive loop until Break()/AsynchronousBreak(). Returns nullptr
            // when stopped by a break, else a static error string.
            const char* TryRun() {
                // Checked before the break flag is touched, so a pending Break() survives
                // it (see issue #30).
                if (openError_)
                    return openError_;

                // Consume the stop request on exit rather than discarding it on entry, so a
                // Break()/AsynchronousBreak() that lands before Run() starts is still honoured
                // (otherwise the request is lost and Run() blocks forever -- see issue #30).
                // A scope guard also clears the flag if Run() leaves by exception.
                struct ClearBreakOnExit {
                    std::atomic_bool& flag;
                    ~ClearBreakOnExit() { flag = false; }
                } clearBreakOnExit{break_};
                char buf[4096];
                bool acceptPaused = false;

                while (!break_) {
                    fd_set readfds;
                    FD_ZERO(&readfds);
                    if (!acceptPaused)
                        FD_SET(listenSocket_, &readfds);
                    FD_SET(breakSocket_, &readfds);
                    for (const auto& kv : connections_)
                        FD_SET(kv.first, &readfds);

                    // While accept() is failing, wait a little before trying again instead
                    // of spinning on a listening socket that stays readable.
                    TIMEVAL   retry = {0, kAcceptRetryMicroseconds};
                    const int r     = select(0, &readfds, 0, 0, acceptPaused ? &retry : 0);
                    acceptPaused    = false;
                    if (r == SOCKET_ERROR) {
                        if (break_)
                            break;
                        return "select failed";
                    }

                    if (FD_ISSET(breakSocket_, &readfds)) {
                        char c;
                        recv(breakSocket_, &c, 1, 0);
                    }
                    if (break_)
                        break;

                    if (FD_ISSET(listenSocket_, &readfds))
                        acceptPaused = !AcceptConnection();

                    std::vector<SOCKET> ready;
                    for (const auto& kv : connections_)
                        if (FD_ISSET(kv.first, &readfds))
                            ready.push_back(kv.first);

                    for (SOCKET fd : ready) {
                        ServiceConnection(fd, buf, sizeof(buf));
                        if (break_)
                            break;
                    }
                }
                return nullptr;
            }

            // Throwing form of TryRun().
            void Run() {
                if (const char* err = TryRun())
                    OSCTAP_THROW(std::runtime_error(err));
            }

            // Runs the receive loop on a thread this socket owns (CreateThread). Returns
            // nullptr once the loop is running, else why it is not. Never throws.
            const char* TryRunInBackground() {
                if (thread_.IsRunning())
                    return "background thread already running";
                if (openError_)
                    return openError_;
                backgroundResult_ = nullptr;
                return thread_.TryStart(&RunOnBackgroundThread, this);
            }
            void RunInBackground() {
                if (const char* err = TryRunInBackground())
                    OSCTAP_THROW(std::runtime_error(err));
            }
            bool IsRunningInBackground() const { return thread_.IsRunning(); }

            // Stops a loop started by TryRunInBackground(), joins its thread and returns
            // the loop's result (nullptr if stopped normally or not running), leaving no
            // stop request pending. The destructor calls it. Never throws.
            const char* StopBackground() {
                if (!thread_.IsRunning())
                    return nullptr;
                AsynchronousBreak();
                thread_.Join();
                break_ = false; // in case the loop had already exited on its own
                return backgroundResult_;
            }

            void Break() { break_ = true; }

            void AsynchronousBreak() {
                break_ = true;
                if (breakSocket_ != INVALID_SOCKET)
                    send(breakSocket_, "!", 1, 0); // wake select()
            }

            SOCKET Socket() const { return listenSocket_; }

          private:
            // How long the loop stops watching the listening socket after accept() fails
            // with an error that would otherwise repeat at once (e.g. WSAENOBUFS).
            static constexpr long kAcceptRetryMicroseconds = 100000;

            const char* Open(const IpEndpointName& localEndpoint) {
                NetworkInitializer::instance();
                if (const char* err = CreateBreakSocket())
                    return openError_ = err;

                listenSocket_ = ::socket(AF_INET, SOCK_STREAM, 0);
                if (listenSocket_ == INVALID_SOCKET) {
                    Cleanup();
                    return openError_ = "unable to create tcp socket";
                }

                int reuse = 1;
                setsockopt(listenSocket_, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

                struct sockaddr_in addr;
                SockaddrFromIpEndpointName(addr, localEndpoint);
                if (::bind(listenSocket_, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
                    Cleanup();
                    return openError_ = "unable to bind tcp socket";
                }
                if (::listen(listenSocket_, SOMAXCONN) == SOCKET_ERROR) {
                    Cleanup();
                    return openError_ = "unable to listen on tcp socket";
                }
                return nullptr;
            }

            const char* CreateBreakSocket() {
                // A loopback UDP socket connected to itself: writing a byte to it wakes the
                // select() loop (the Winsock analogue of the posix self-pipe).
                breakSocket_ = ::socket(AF_INET, SOCK_DGRAM, 0);
                if (breakSocket_ == INVALID_SOCKET)
                    return "creation of asynchronous break socket failed";

                struct sockaddr_in addr;
                std::memset(&addr, 0, sizeof(addr));
                addr.sin_family      = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                addr.sin_port        = 0;

                // bind -> read back the assigned port -> connect to self. If any step
                // fails, AsynchronousBreak() could never wake Run() (it would hang in
                // select()), so the server cannot be used.
                socklen_t len = sizeof(addr);
                if (bind(breakSocket_, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR
                    || getsockname(breakSocket_, (struct sockaddr*)&addr, &len) == SOCKET_ERROR
                    || connect(breakSocket_, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
                    closesocket(breakSocket_);
                    breakSocket_ = INVALID_SOCKET;
                    return "setup of asynchronous break socket failed";
                }
                return nullptr;
            }

            static void RunOnBackgroundThread(void* self) {
                TcpListeningReceiveSocket* s = static_cast<TcpListeningReceiveSocket*>(self);
                s->backgroundResult_         = s->TryRun();
            }

            // Returns false when accept() failed in a way that would repeat at once, so the
            // caller pauses before trying again.
            bool AcceptConnection() {
                struct sockaddr_in peerAddr;
                socklen_t          len  = sizeof(peerAddr);
                SOCKET             conn = ::accept(listenSocket_, (struct sockaddr*)&peerAddr, &len);
                if (conn == INVALID_SOCKET) {
                    const int err = WSAGetLastError();
                    // Transient, or that client already gave up.
                    return err == WSAEWOULDBLOCK || err == WSAEINTR || err == WSAECONNRESET;
                }

                // Winsock select() works over an fd_set array bounded by FD_SETSIZE
                // (default 64). Beyond it, FD_SET silently drops sockets and those
                // connections would stall forever -- so refuse new connections at the
                // limit instead. (v1 targets a handful of connections; high connection
                // counts are a future poll/epoll concern -- see issue #14.)
                if (connections_.size() + 2 >= FD_SETSIZE) {
                    closesocket(conn);
                    return true;
                }

                int one = 1;
                setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
                connections_.emplace(std::piecewise_construct, std::forward_as_tuple(conn),
                                     std::forward_as_tuple(IpEndpointNameFromSockaddr(peerAddr), maxFrameSize_));
                return true;
            }

            void ServiceConnection(SOCKET fd, char* buf, std::size_t bufSize) {
                auto it = connections_.find(fd);
                if (it == connections_.end())
                    return;

                int n = ::recv(fd, buf, (int)bufSize, 0);
                if (n <= 0) { // 0 = peer closed; SOCKET_ERROR -> drop
                    CloseConnection(it);
                    return;
                }

                const bool ok =
                    it->second.deframer.Consume(buf, (std::size_t)n, [&](const char* packet, uint32_t size) {
                        listener_->ProcessPacket(packet, (int)size, it->second.peer);
                    });

                if (!ok)
                    CloseConnection(it);
            }

            void CloseConnection(std::map<SOCKET, Connection>::iterator it) {
                closesocket(it->first);
                connections_.erase(it);
            }

            void Cleanup() {
                for (auto& kv : connections_)
                    closesocket(kv.first);
                connections_.clear();
                if (listenSocket_ != INVALID_SOCKET) {
                    closesocket(listenSocket_);
                    listenSocket_ = INVALID_SOCKET;
                }
                if (breakSocket_ != INVALID_SOCKET) {
                    closesocket(breakSocket_);
                    breakSocket_ = INVALID_SOCKET;
                }
            }

            SOCKET                       listenSocket_ = INVALID_SOCKET;
            SOCKET                       breakSocket_  = INVALID_SOCKET;
            PacketListener*              listener_;
            uint32_t                     maxFrameSize_;
            std::atomic_bool             break_{false};
            std::map<SOCKET, Connection> connections_;
            const char*                  openError_ = nullptr;
            BackgroundThread             thread_;
            const char*                  backgroundResult_ = nullptr; // written by thread_, read after Join
        };

    } // namespace win32
} // namespace tap::osc

#endif /* INCLUDED_OSCTAP_WIN32_TCPSOCKET_H */
