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
#ifndef INCLUDED_OSCTAP_POSIX_TCPSOCKET_H
#define INCLUDED_OSCTAP_POSIX_TCPSOCKET_H

// Reuse the posix socket includes and the SockaddrFromIpEndpointName /
// IpEndpointNameFromSockaddr helpers defined in the UDP backend.
#include <atomic>
#include <cerrno> // errno (don't rely on transitive includes)
#include <map>
#include <new> // std::nothrow_t
#include <stdexcept>
#include <vector>

#include <fcntl.h>       // open, O_CLOEXEC (the spare descriptor)
#include <netinet/tcp.h> // TCP_NODELAY

#include "osctap/ip/IpEndpointName.h" // complete type before the helpers below use it
#include "osctap/ip/PacketListener.h"
#include "osctap/ip/posix/UdpSocket.h"
#include "osctap/osc/OscConfig.h" // OSCTAP_THROW
#include "osctap/osc/OscStreamFraming.h"

namespace tap::osc {
    namespace posix {

        // ---------------------------------------------------------------------------
        // TcpTransmitSocket -- connect to a remote OSC-over-TCP server and send packets.
        //
        // Each Send() writes one length-prefixed frame (4-byte big-endian count +
        // payload), looping over partial writes (a TCP send() may transfer fewer bytes
        // than requested). TCP_NODELAY is enabled (Nagle off) -- OSC over TCP without it
        // is a classic latency footgun.
        //
        // Two ways to handle a failure to create or connect the socket: the plain
        // constructor throws std::runtime_error (or, with exceptions disabled, reaches
        // OSCTAP_THROW's fatal handler); the std::nothrow constructor never throws and
        // reports it through OpenError(), which every TrySend() then returns.
        // ---------------------------------------------------------------------------
        class TcpTransmitSocket {
          public:
            explicit TcpTransmitSocket(const IpEndpointName& remoteEndpoint) {
                if (const char* err = Open(remoteEndpoint))
                    OSCTAP_THROW(std::runtime_error(err));
            }

            TcpTransmitSocket(const IpEndpointName& remoteEndpoint, std::nothrow_t) { (void)Open(remoteEndpoint); }

            ~TcpTransmitSocket() {
                if (socket_ != -1)
                    ::close(socket_);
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

            int Socket() const { return socket_; }

          private:
            const char* Open(const IpEndpointName& remoteEndpoint) {
                socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
                if (socket_ == -1)
                    return openError_ = "unable to create tcp socket";

#ifdef SO_NOSIGPIPE
                int noSigpipe = 1; // macOS / BSD: suppress SIGPIPE on send to a closed peer
                setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &noSigpipe, sizeof(noSigpipe));
#endif
                int one = 1;
                setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

                struct sockaddr_in addr;
                SockaddrFromIpEndpointName(addr, remoteEndpoint);
                if (::connect(socket_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
                    ::close(socket_);
                    socket_           = -1;
                    return openError_ = "unable to connect tcp socket";
                }
                return nullptr;
            }

            bool SendAll(const char* p, std::size_t n) {
#ifdef MSG_NOSIGNAL
                const int flags = MSG_NOSIGNAL; // Linux: don't raise SIGPIPE
#else
                const int flags = 0;
#endif
                std::size_t sent = 0;
                while (sent < n) {
                    ssize_t r = ::send(socket_, p + sent, n - sent, flags);
                    if (r < 0) {
                        if (errno == EINTR)
                            continue;
                        return false;
                    }
                    sent += (std::size_t)r;
                }
                return true;
            }

            int         socket_    = -1;
            bool        broken_    = false;
            const char* openError_ = nullptr;
        };

        // ---------------------------------------------------------------------------
        // TcpListeningReceiveSocket -- accept OSC-over-TCP clients and dispatch each
        // complete packet to a PacketListener.
        //
        // Single-threaded, select()-based, and connection-aware: it accept()s any number
        // of clients and keeps a per-connection OscStreamDeframer (each connection's byte
        // stream reassembles independently). Run() blocks; Break()/AsynchronousBreak()
        // stop it (the latter via a self-pipe, so it works from another thread or a
        // signal handler -- mirroring the UDP multiplexer).
        //
        // Errors, like the UDP sockets: the plain constructor and Run() throw
        // std::runtime_error (or reach OSCTAP_THROW's fatal handler with exceptions
        // disabled); the std::nothrow constructor, OpenError() and TryRun() never throw
        // and return nullptr or a static error string. TryRunInBackground() /
        // StopBackground() run the loop on a thread the socket owns (pthread_create), so
        // a thread that cannot be created is a returned error too.
        // ---------------------------------------------------------------------------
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
                StopBackground(); // before Cleanup(): the loop uses the descriptors
                Cleanup();
            }

            TcpListeningReceiveSocket(const TcpListeningReceiveSocket&)            = delete;
            TcpListeningReceiveSocket& operator=(const TcpListeningReceiveSocket&) = delete;

            // nullptr if the server is listening, else why it could not be set up.
            const char* OpenError() const { return openError_; }

            // The bound local endpoint (resolves the OS-assigned port when bound to 0).
            IpEndpointName LocalEndpointFor(const IpEndpointName& requested) const {
                struct sockaddr_in addr;
                socklen_t          len = sizeof(addr);
                if (getsockname(listenSocket_, (struct sockaddr*)&addr, &len) == 0)
                    return IpEndpointName(requested.address, ntohs(addr.sin_port));
                return requested;
            }

            // Runs the receive loop until Break()/AsynchronousBreak(). Returns nullptr
            // when stopped by a break, else a static error string (an open error, a
            // descriptor select() cannot watch, or a failing select()).
            const char* TryRun() {
                // Checked before the break flag is touched, so a pending Break() survives
                // these errors (see issue #30).
                if (const char* err = RunPreconditionError())
                    return err;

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
                    FD_SET(breakPipe_[0], &readfds);
                    int fdmax = listenSocket_ > breakPipe_[0] ? listenSocket_ : breakPipe_[0];
                    for (const auto& kv : connections_) {
                        FD_SET(kv.first, &readfds);
                        if (kv.first > fdmax)
                            fdmax = kv.first;
                    }

                    // While accept() is failing, wait a little before trying again instead
                    // of spinning on a listening socket that stays readable.
                    struct timeval retry = {0, kAcceptRetryMicroseconds};
                    const int      r     = select(fdmax + 1, &readfds, 0, 0, acceptPaused ? &retry : 0);
                    acceptPaused         = false;
                    if (r < 0) {
                        if (break_)
                            break;
                        if (errno == EINTR)
                            continue;
                        return "select failed";
                    }

                    if (FD_ISSET(breakPipe_[0], &readfds)) {
                        char    c;
                        ssize_t n = read(breakPipe_[0], &c, 1);
                        (void)n;
                    }
                    if (break_)
                        break;

                    if (FD_ISSET(listenSocket_, &readfds))
                        acceptPaused = !AcceptConnection();

                    // Collect ready connection fds first; processing may erase entries.
                    std::vector<int> ready;
                    for (const auto& kv : connections_)
                        if (FD_ISSET(kv.first, &readfds))
                            ready.push_back(kv.first);

                    for (int fd : ready) {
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

            // Runs the receive loop on a thread this socket owns. Returns nullptr once the
            // loop is running, else why it is not (setup errors are checked first, then
            // thread creation -- where std::thread would throw, or abort without
            // exceptions). Listeners then run on that thread. Never throws.
            const char* TryRunInBackground() {
                if (thread_.IsRunning())
                    return "background thread already running";
                if (const char* err = RunPreconditionError())
                    return err;
                backgroundResult_ = nullptr;
                return thread_.TryStart(&RunOnBackgroundThread, this);
            }
            void RunInBackground() {
                if (const char* err = TryRunInBackground())
                    OSCTAP_THROW(std::runtime_error(err));
            }
            bool IsRunningInBackground() const { return thread_.IsRunning(); }

            // Stops a loop started by TryRunInBackground() and joins its thread. Returns
            // the loop's result (nullptr if it was stopped normally, or if none was
            // running) and leaves no stop request pending, so the loop can be started
            // again. The destructor calls it. Never throws.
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
                if (breakPipe_[1] != -1) {
                    ssize_t r = write(breakPipe_[1], "!", 1);
                    (void)r;
                }
            }

            int Socket() const { return listenSocket_; }

          private:
            // How long the loop stops watching the listening socket after accept() fails
            // with an error that would otherwise repeat at once (e.g. out of memory).
            static constexpr long kAcceptRetryMicroseconds = 100000;

            const char* Open(const IpEndpointName& localEndpoint) {
                if (pipe(breakPipe_) != 0) {
                    breakPipe_[0] = breakPipe_[1] = -1;
                    return openError_             = "creation of asynchronous break pipes failed";
                }

                listenSocket_ = ::socket(AF_INET, SOCK_STREAM, 0);
                if (listenSocket_ == -1) {
                    Cleanup();
                    return openError_ = "unable to create tcp socket";
                }

                int reuse = 1;
                setsockopt(listenSocket_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

                struct sockaddr_in addr;
                SockaddrFromIpEndpointName(addr, localEndpoint);
                if (::bind(listenSocket_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
                    Cleanup();
                    return openError_ = "unable to bind tcp socket";
                }
                if (::listen(listenSocket_, SOMAXCONN) < 0) {
                    Cleanup();
                    return openError_ = "unable to listen on tcp socket";
                }
                // Non-blocking, so accept() never waits: a connection select() reported
                // can be gone by the time accept() runs (the client reset it, or -- on
                // macOS/BSD -- the kernel dropped it when an earlier accept() ran out of
                // descriptors). A blocking accept() would then wait for, and in
                // RefusePendingConnection() discard, the next client.
                const int listenFlags = fcntl(listenSocket_, F_GETFL, 0);
                if (listenFlags == -1 || fcntl(listenSocket_, F_SETFL, listenFlags | O_NONBLOCK) == -1) {
                    Cleanup();
                    return openError_ = "unable to set up tcp socket";
                }

                // A spare descriptor, given up for a moment when the process runs out of
                // descriptors so a pending connection can be accepted and refused (see
                // RefusePendingConnection). Optional: without it the loop pauses instead.
                reserveFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                return nullptr;
            }

            const char* RunPreconditionError() const {
                if (openError_)
                    return openError_;
                // select() only handles descriptors below FD_SETSIZE: FD_SET on a larger
                // one writes past the fd_set.
                if (listenSocket_ >= FD_SETSIZE || breakPipe_[0] >= FD_SETSIZE)
                    return "descriptor too large for select() (FD_SETSIZE)";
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
                int                conn = ::accept(listenSocket_, (struct sockaddr*)&peerAddr, &len);
                if (conn == -1) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED)
                        return true; // transient, or that client already gave up
                    // Out of descriptors: the connection stays queued and the listening
                    // socket stays readable, so select() would return at once, forever.
                    if ((errno == EMFILE || errno == ENFILE) && RefusePendingConnection())
                        return true;
                    return false;
                }

                // select() can only watch descriptors below FD_SETSIZE (typically 1024):
                // FD_SET on a larger one writes past the fd_set. The descriptor number
                // depends on how many files the whole process has open, and any client
                // can connect, so refuse the connection (close it) instead -- the server
                // keeps serving the connections it has. (The win32 backend applies the
                // same policy to Winsock's FD_SETSIZE, which bounds the connection count.)
                if (conn >= FD_SETSIZE) {
                    ::close(conn);
                    return true;
                }

                // macOS/BSD hand the listening socket's O_NONBLOCK on to accepted sockets
                // (Linux does not): keep connections blocking everywhere.
                const int connFlags = fcntl(conn, F_GETFL, 0);
                if (connFlags != -1 && (connFlags & O_NONBLOCK))
                    fcntl(conn, F_SETFL, connFlags & ~O_NONBLOCK);

                int one = 1;
                setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                connections_.emplace(std::piecewise_construct, std::forward_as_tuple(conn),
                                     std::forward_as_tuple(IpEndpointNameFromSockaddr(peerAddr), maxFrameSize_));
                return true;
            }

            // With no descriptor free, frees the spare one, accepts the pending connection
            // and closes it at once (the client sees it refused), then takes the spare
            // back. Returns false if there is no spare or the accept still failed. (On
            // macOS/BSD the kernel has already dropped the connection whose accept() ran
            // out of descriptors; the queue may then be empty, and the non-blocking
            // accept() returns EAGAIN -- nothing is pending, so nothing can spin.)
            bool RefusePendingConnection() {
                if (reserveFd_ == -1)
                    return false;
                ::close(reserveFd_);
                const int  conn  = ::accept(listenSocket_, 0, 0);
                const int  err   = errno;
                const bool empty = conn == -1 && (err == EAGAIN || err == EWOULDBLOCK);
                if (conn != -1)
                    ::close(conn);
                reserveFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                return conn != -1 || empty;
            }

            void ServiceConnection(int fd, char* buf, std::size_t bufSize) {
                auto it = connections_.find(fd);
                if (it == connections_.end())
                    return;

                ssize_t n = ::recv(fd, buf, bufSize, 0);
                if (n <= 0) { // 0 = peer closed; <0 = error -> drop the connection
                    CloseConnection(it);
                    return;
                }

                // Reassemble and dispatch every complete packet in this read. The sink
                // runs synchronously, so `it` (and its peer) stays valid throughout.
                const bool ok =
                    it->second.deframer.Consume(buf, (std::size_t)n, [&](const char* packet, uint32_t size) {
                        listener_->ProcessPacket(packet, (int)size, it->second.peer);
                    });

                if (!ok) // a frame exceeded maxFrameSize -> protocol violation
                    CloseConnection(it);
            }

            void CloseConnection(std::map<int, Connection>::iterator it) {
                ::close(it->first);
                connections_.erase(it);
            }

            void Cleanup() {
                for (auto& kv : connections_)
                    ::close(kv.first);
                connections_.clear();
                if (listenSocket_ != -1) {
                    ::close(listenSocket_);
                    listenSocket_ = -1;
                }
                for (int& fd : breakPipe_) {
                    if (fd != -1) {
                        ::close(fd);
                        fd = -1;
                    }
                }
                if (reserveFd_ != -1) {
                    ::close(reserveFd_);
                    reserveFd_ = -1;
                }
            }

            int                       listenSocket_ = -1;
            int                       reserveFd_    = -1;
            PacketListener*           listener_;
            uint32_t                  maxFrameSize_;
            std::atomic_bool          break_{false};
            int                       breakPipe_[2] = {-1, -1};
            std::map<int, Connection> connections_;
            const char*               openError_ = nullptr;
            BackgroundThread          thread_;
            const char*               backgroundResult_ = nullptr; // written by thread_, read after Join
        };

    } // namespace posix
} // namespace tap::osc

#endif /* INCLUDED_OSCTAP_POSIX_TCPSOCKET_H */
