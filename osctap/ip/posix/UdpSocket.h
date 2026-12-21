#pragma once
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

/*
    The text above constitutes the entire oscpack license; however,
    the oscpack developer(s) also make the following non-binding requests:

    Any person wishing to distribute modifications to the Software is
    requested to send the modifications to the original developer so that
    they can be incorporated into the canonical version. It is also
    requested that these non-binding requests be included whenever the
    above license is reproduced.
*/
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring> // for memset
#include <stdexcept>
#include <vector>

#include <errno.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h> // for sockaddr_in
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "osctap/ip/AbstractUdpSocket.h"
#include "osctap/ip/PacketListener.h"
#include "osctap/ip/TimerListener.h"

namespace tap::osc {

    namespace posix {

        inline void SockaddrFromIpEndpointName(struct sockaddr_in& sockAddr, const IpEndpointName& endpoint) {
            std::memset((char*)&sockAddr, 0, sizeof(sockAddr));
            sockAddr.sin_family = AF_INET;

            sockAddr.sin_addr.s_addr =
                (endpoint.address == IpEndpointName::ANY_ADDRESS) ? INADDR_ANY : htonl(endpoint.address);

            sockAddr.sin_port = (endpoint.port == IpEndpointName::ANY_PORT) ? 0 : htons(endpoint.port);
        }

        inline IpEndpointName IpEndpointNameFromSockaddr(const struct sockaddr_in& sockAddr) {
            return IpEndpointName((sockAddr.sin_addr.s_addr == INADDR_ANY) ? IpEndpointName::ANY_ADDRESS
                                                                           : ntohl(sockAddr.sin_addr.s_addr),
                                  (sockAddr.sin_port == 0) ? IpEndpointName::ANY_PORT : ntohs(sockAddr.sin_port));
        }

        // Never throws: a failure to create the socket is recorded (OpenError()) and
        // every setup operation returns nullptr on success or a static error string.
        // The throwing API is layered on top in ip/AbstractUdpSocket.h.
        class UdpSocketImplementation {
            bool isBound_{};
            bool isConnected_{};

            int                socket_{};
            struct sockaddr_in connectedAddr_;
            struct sockaddr_in sendToAddr_;
            int                localPort_{};
            const char*        openError_ = nullptr;

            const char* NotOpenError() const { return openError_ ? openError_ : "udp socket not open"; }

          public:
            UdpSocketImplementation()
                : isBound_(false)
                , isConnected_(false)
                , socket_(-1) {
                std::memset(&sendToAddr_, 0, sizeof(sendToAddr_));
                sendToAddr_.sin_family = AF_INET;

                if ((socket_ = socket(AF_INET, SOCK_DGRAM, 0)) == -1) {
                    openError_ = "unable to create udp socket";
                    return;
                }

#ifdef SO_NOSIGPIPE
                // macOS / BSD: a send() to an unreachable destination (e.g. an unrouted
                // multicast group) raises SIGPIPE and would kill the process. Suppress it
                // so send() returns an error instead, mirroring the TCP backend.
                int noSigpipe = 1;
                setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &noSigpipe, sizeof(noSigpipe));
#endif
            }

            ~UdpSocketImplementation() {
                if (socket_ != -1)
                    close(socket_);
            }

            const char* OpenError() const { return openError_; }

            void SetEnableBroadcast(bool enableBroadcast) {
                int broadcast = (enableBroadcast) ? 1 : 0; // int on posix
                setsockopt(socket_, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
            }

            void SetAllowReuse(bool allowReuse) {
                int reuseAddr = (allowReuse) ? 1 : 0; // int on posix
                setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, &reuseAddr, sizeof(reuseAddr));

#ifdef __APPLE__
                // needed also for OS X - enable multiple listeners for a single port on same network interface
                int reusePort = (allowReuse) ? 1 : 0; // int on posix
                setsockopt(socket_, SOL_SOCKET, SO_REUSEPORT, &reusePort, sizeof(reusePort));
#endif
            }

            const char* TryJoinMulticastGroup(const IpEndpointName& multicastGroup) {
                if (socket_ == -1)
                    return NotOpenError();
                struct ip_mreq mreq;
                std::memset(&mreq, 0, sizeof(mreq));
                mreq.imr_multiaddr.s_addr = htonl(multicastGroup.address);
                mreq.imr_interface.s_addr = INADDR_ANY; // default interface
                if (setsockopt(socket_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0)
                    return "unable to join multicast group";
                return nullptr;
            }

            const char* TryLeaveMulticastGroup(const IpEndpointName& multicastGroup) {
                if (socket_ == -1)
                    return NotOpenError();
                struct ip_mreq mreq;
                std::memset(&mreq, 0, sizeof(mreq));
                mreq.imr_multiaddr.s_addr = htonl(multicastGroup.address);
                mreq.imr_interface.s_addr = INADDR_ANY;
                if (setsockopt(socket_, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq)) < 0)
                    return "unable to leave multicast group";
                return nullptr;
            }

            const char* TryLocalEndpointFor(const IpEndpointName& remoteEndpoint, IpEndpointName& localEndpoint) const {
                assert(isBound_);
                if (socket_ == -1)
                    return NotOpenError();

                // first connect the socket to the remote server

                struct sockaddr_in connectSockAddr;
                SockaddrFromIpEndpointName(connectSockAddr, remoteEndpoint);

                if (connect(socket_, (struct sockaddr*)&connectSockAddr, sizeof(connectSockAddr)) < 0)
                    return "unable to connect udp socket";

                // get the address

                struct sockaddr_in sockAddr;
                std::memset((char*)&sockAddr, 0, sizeof(sockAddr));
                socklen_t length = sizeof(sockAddr);
                if (getsockname(socket_, (struct sockaddr*)&sockAddr, &length) < 0)
                    return "unable to getsockname";

                if (isConnected_) {
                    // reconnect to the connected address

                    if (connect(socket_, (struct sockaddr*)&connectedAddr_, sizeof(connectedAddr_)) < 0)
                        return "unable to connect udp socket";
                }
                else {
                    // unconnect from the remote address

                    struct sockaddr_in unconnectSockAddr;
                    std::memset((char*)&unconnectSockAddr, 0, sizeof(unconnectSockAddr));
                    unconnectSockAddr.sin_family = AF_UNSPEC;
                    // address fields are zero
                    int connectResult =
                        connect(socket_, (struct sockaddr*)&unconnectSockAddr, sizeof(unconnectSockAddr));
                    if (connectResult < 0 && errno != EAFNOSUPPORT)
                        return "unable to un-connect udp socket";
                }

                localEndpoint = IpEndpointNameFromSockaddr(sockAddr);
                return nullptr;
            }

            const char* TryConnect(const IpEndpointName& remoteEndpoint) {
                if (socket_ == -1)
                    return NotOpenError();
                SockaddrFromIpEndpointName(connectedAddr_, remoteEndpoint);

                if (connect(socket_, (struct sockaddr*)&connectedAddr_, sizeof(connectedAddr_)) < 0)
                    return "unable to connect udp socket";
                sockaddr_in local_sock;
                socklen_t   len = sizeof(local_sock);
                getsockname(socket_, (struct sockaddr*)&local_sock, &len);
                if (len == sizeof(local_sock))
                    localPort_ = ntohs(local_sock.sin_port);

                isConnected_ = true;
                return nullptr;
            }

            int LocalPort() const { return localPort_; }

            void Send(const char* data, std::size_t size) {
                assert(isConnected_);

                send(socket_, data, size, 0);
            }

            void SendTo(const IpEndpointName& remoteEndpoint, const char* data, std::size_t size) {
                sendToAddr_.sin_addr.s_addr = htonl(remoteEndpoint.address);
                sendToAddr_.sin_port        = htons(remoteEndpoint.port);

                sendto(socket_, data, size, 0, (sockaddr*)&sendToAddr_, sizeof(sendToAddr_));
            }

            const char* TryBind(const IpEndpointName& localEndpoint) {
                if (socket_ == -1)
                    return NotOpenError();
                struct sockaddr_in bindSockAddr;
                SockaddrFromIpEndpointName(bindSockAddr, localEndpoint);

                if (::bind(socket_, (struct sockaddr*)&bindSockAddr, sizeof(bindSockAddr)) < 0)
                    return "unable to bind udp socket";

                isBound_ = true;

                // Read back the actual local port. When the caller binds to port 0 the OS
                // assigns one; without this LocalPort() would still report 0 (so a sender
                // using LocalPort() would target port 0 and nothing would be delivered).
                struct sockaddr_in boundAddr;
                socklen_t          boundLen = sizeof(boundAddr);
                if (getsockname(socket_, (struct sockaddr*)&boundAddr, &boundLen) == 0)
                    localPort_ = ntohs(boundAddr.sin_port);
                return nullptr;
            }

            bool IsBound() const { return isBound_; }

            std::size_t ReceiveFrom(IpEndpointName& remoteEndpoint, char* data, std::size_t size) {
                assert(isBound_);

                struct sockaddr_in fromAddr;
                socklen_t          fromAddrLen = sizeof(fromAddr);

                ssize_t result =
                    recvfrom(socket_, data, size, 0, (struct sockaddr*)&fromAddr, (socklen_t*)&fromAddrLen);
                if (result < 0)
                    return 0;

                remoteEndpoint.address = ntohl(fromAddr.sin_addr.s_addr);
                remoteEndpoint.port    = ntohs(fromAddr.sin_port);

                return (std::size_t)result;
            }

            int Socket() { return socket_; }
        };

        struct AttachedTimerListener {
            AttachedTimerListener(int id, int p, TimerListener* tl)
                : initialDelayMs(id)
                , periodMs(p)
                , listener(tl) {}
            int            initialDelayMs;
            int            periodMs;
            TimerListener* listener;
        };

        inline bool CompareScheduledTimerCalls(const std::pair<double, AttachedTimerListener>& lhs,
                                               const std::pair<double, AttachedTimerListener>& rhs) {
            return lhs.first < rhs.first;
        }

        template <typename UdpSocket_T>
        class SocketReceiveMultiplexerImplementation {
            std::vector<std::pair<PacketListener*, UdpSocket_T*>> socketListeners_;
            std::vector<AttachedTimerListener>                    timerListeners_;

            std::atomic_bool break_{false};
            int              breakPipe_[2] = {-1, -1}; // [0] is the reader descriptor and [1] the writer
            const char*      openError_    = nullptr;

            double GetCurrentTimeMs() const {
                using namespace std::chrono;
                using clk = steady_clock;
                return duration_cast<milliseconds>(clk::now().time_since_epoch()).count();
            }

          public:
            // Never throws: a pipe() failure is recorded and reported by OpenError()/TryRun().
            SocketReceiveMultiplexerImplementation() {
                if (pipe(breakPipe_) != 0) {
                    breakPipe_[0] = breakPipe_[1] = -1;
                    openError_                    = "creation of asynchronous break pipes failed";
                }
            }

            ~SocketReceiveMultiplexerImplementation() {
                if (breakPipe_[0] != -1)
                    close(breakPipe_[0]);
                if (breakPipe_[1] != -1)
                    close(breakPipe_[1]);
            }

            const char* OpenError() const { return openError_; }

            void AttachSocketListener(UdpSocket_T* socket, PacketListener* listener) {
                assert(std::find(socketListeners_.begin(), socketListeners_.end(), std::make_pair(listener, socket))
                       == socketListeners_.end());
                // we don't check that the same socket has been added multiple times, even though this is an error
                socketListeners_.push_back(std::make_pair(listener, socket));
            }

            void DetachSocketListener(UdpSocket_T* socket, PacketListener* listener) {
                auto i = std::find(socketListeners_.begin(), socketListeners_.end(), std::make_pair(listener, socket));
                assert(i != socketListeners_.end());

                socketListeners_.erase(i);
            }

            void AttachPeriodicTimerListener(int periodMilliseconds, TimerListener* listener) {
                timerListeners_.push_back(AttachedTimerListener(periodMilliseconds, periodMilliseconds, listener));
            }

            void AttachPeriodicTimerListener(int initialDelayMilliseconds, int periodMilliseconds,
                                             TimerListener* listener) {
                timerListeners_.push_back(
                    AttachedTimerListener(initialDelayMilliseconds, periodMilliseconds, listener));
            }

            void DetachPeriodicTimerListener(TimerListener* listener) {
                std::vector<AttachedTimerListener>::iterator i = timerListeners_.begin();
                while (i != timerListeners_.end()) {
                    if (i->listener == listener)
                        break;
                    ++i;
                }

                assert(i != timerListeners_.end());

                timerListeners_.erase(i);
            }

            // Returns nullptr when stopped by Break()/AsynchronousBreak(), else a static error
            // string. Setup problems are reported before the loop starts (and before the
            // stop request is consumed, so a pending Break() still applies to the next run).
            // Everything TryRun() checks before it starts looping; nullptr if it can run.
            const char* RunPreconditionError() {
                if (openError_)
                    return openError_;
                // select() only handles descriptors below FD_SETSIZE: FD_SET on a larger one
                // writes past the fd_set. Refuse rather than corrupt memory.
                if (breakPipe_[0] >= FD_SETSIZE)
                    return "descriptor too large for select() (FD_SETSIZE)";
                for (auto i = socketListeners_.begin(); i != socketListeners_.end(); ++i) {
                    if (i->second->Socket() < 0)
                        return "udp socket not open";
                    if (i->second->Socket() >= FD_SETSIZE)
                        return "descriptor too large for select() (FD_SETSIZE)";
                }
                return nullptr;
            }

            const char* TryRun() {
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

                {
                    // configure the master fd_set for select()

                    fd_set masterfds, tempfds;
                    FD_ZERO(&masterfds);
                    FD_ZERO(&tempfds);

                    // in addition to listening to the inbound sockets we
                    // also listen to the asynchronous break pipe, so that AsynchronousBreak()
                    // can break us out of select() from another thread.
                    FD_SET(breakPipe_[0], &masterfds);
                    int fdmax = breakPipe_[0];

                    for (auto i = socketListeners_.begin(); i != socketListeners_.end(); ++i) {
                        if (fdmax < i->second->Socket())
                            fdmax = i->second->Socket();
                        FD_SET(i->second->Socket(), &masterfds);
                    }

                    // configure the timer queue
                    double currentTimeMs = GetCurrentTimeMs();

                    // expiry time ms, listener
                    std::vector<std::pair<double, AttachedTimerListener>> timerQueue_;
                    for (auto i = timerListeners_.begin(); i != timerListeners_.end(); ++i)
                        timerQueue_.push_back(std::make_pair(currentTimeMs + i->initialDelayMs, *i));
                    std::sort(timerQueue_.begin(), timerQueue_.end(), CompareScheduledTimerCalls);

                    const int MAX_BUFFER_SIZE = 4098;
                    // Owned by RAII (not new[]/delete[] + catch(...)), so the loop
                    // needs no try/catch and builds under -fno-exceptions.
                    std::vector<char> buffer(MAX_BUFFER_SIZE);
                    char*             data = buffer.data();
                    IpEndpointName    remoteEndpoint;

                    struct timeval timeout;

                    while (!break_) {
                        tempfds = masterfds;

                        struct timeval* timeoutPtr = 0;
                        if (!timerQueue_.empty()) {
                            double timeoutMs = timerQueue_.front().first - GetCurrentTimeMs();
                            if (timeoutMs < 0)
                                timeoutMs = 0;

                            long timoutSecondsPart = (long)(timeoutMs * .001);
                            timeout.tv_sec         = (time_t)timoutSecondsPart;
                            // 1000000 microseconds in a second
                            timeout.tv_usec = (suseconds_t)((timeoutMs - (timoutSecondsPart * 1000)) * 1000);
                            timeoutPtr      = &timeout;
                        }

                        if (select(fdmax + 1, &tempfds, 0, 0, timeoutPtr) < 0) {
                            if (break_) {
                                break;
                            }
                            else if (errno == EINTR) {
                                // on returning an error, select() doesn't clear tempfds.
                                // so tempfds would remain all set, which would cause read( breakPipe_[0]...
                                // below to block indefinitely. therefore if select returns EINTR we restart
                                // the while() loop instead of continuing on to below.
                                continue;
                            }
                            else {
                                return "select failed";
                            }
                        }

                        if (FD_ISSET(breakPipe_[0], &tempfds)) {
                            // clear pending data from the asynchronous break pipe
                            char c;
                            read(breakPipe_[0], &c, 1);
                        }

                        if (break_)
                            break;

                        for (auto i = socketListeners_.begin(); i != socketListeners_.end(); ++i) {
                            if (FD_ISSET(i->second->Socket(), &tempfds)) {
                                std::size_t size = i->second->ReceiveFrom(remoteEndpoint, data, MAX_BUFFER_SIZE);

                                if (size > 0) {
                                    i->first->ProcessPacket(data, (int)size, remoteEndpoint);
                                    if (break_)
                                        break;
                                }
                            }
                        }

                        // execute any expired timers
                        currentTimeMs = GetCurrentTimeMs();
                        bool resort   = false;
                        for (std::vector<std::pair<double, AttachedTimerListener>>::iterator i = timerQueue_.begin();
                             i != timerQueue_.end() && i->first <= currentTimeMs; ++i) {
                            i->second.listener->TimerExpired();
                            if (break_)
                                break;

                            i->first += i->second.periodMs;
                            resort = true;
                        }
                        if (resort)
                            std::sort(timerQueue_.begin(), timerQueue_.end(), CompareScheduledTimerCalls);
                    }
                }
                return nullptr;
            }

            void Break() { break_ = true; }

            // Drop a stop request that no running loop consumed (see
            // SocketReceiveMultiplexer::StopBackground). A leftover wake-up byte in the
            // pipe is harmless: the loop drains it and carries on while break_ is false.
            void ClearBreak() { break_ = false; }

            void AsynchronousBreak() {
                break_ = true;

                // Send a termination message to the asynchronous break pipe, so select() will return
                if (breakPipe_[1] != -1)
                    write(breakPipe_[1], "!", 1);
            }
        };

        // A joinable thread started without exceptions: pthread_create() reports failure
        // as a return code, where std::thread would throw (and, built with
        // -fno-exceptions, abort). Used by SocketReceiveMultiplexer::TryRunInBackground().
        class BackgroundThread {
            pthread_t thread_{};
            bool      running_ = false;
            void (*fn_)(void*) = nullptr;
            void* arg_         = nullptr;

            static void* Entry(void* self) {
                BackgroundThread* t = static_cast<BackgroundThread*>(self);
                t->fn_(t->arg_);
                return nullptr;
            }

          public:
            BackgroundThread()                                   = default;
            BackgroundThread(const BackgroundThread&)            = delete;
            BackgroundThread& operator=(const BackgroundThread&) = delete;
            ~BackgroundThread() { Join(); }

            // Runs fn(arg) on a new thread; nullptr on success, else a static error string.
            const char* TryStart(void (*fn)(void*), void* arg) {
                if (running_)
                    return "background thread already running";
                fn_  = fn;
                arg_ = arg;
                if (pthread_create(&thread_, nullptr, &Entry, this) != 0)
                    return "unable to start background thread";
                running_ = true;
                return nullptr;
            }

            bool IsRunning() const { return running_; }

            void Join() {
                if (running_) {
                    pthread_join(thread_, nullptr);
                    running_ = false;
                }
            }
        };

        struct Implementation {
            using udp_socket_t         = tap::osc::posix::UdpSocketImplementation;
            using socket_multiplexer_t = tap::osc::posix::SocketReceiveMultiplexerImplementation<udp_socket_t>;
            using background_thread_t  = tap::osc::posix::BackgroundThread;
        };
    } // namespace posix

} // namespace tap::osc

// Backwards-compatibility aliases: the canonical namespace is tap::osc.
// The former names (osctap, and oscpack before it) keep compiling.
namespace osctap  = tap::osc;
namespace oscpack = tap::osc;
