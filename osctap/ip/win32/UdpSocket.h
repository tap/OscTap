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
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
// clang-format off
// Winsock ordering is load-bearing: winsock2.h must precede windows.h, and
// mmsystem.h needs windows.h first. Guarded so include-regroup can't sort it.
#include <winsock2.h>   // this must come first to prevent errors with MSVC7
#include <windows.h>
#include <mmsystem.h>   // for timeGetTime()
// clang-format on

#ifndef WINCE
#include <signal.h>
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>  // steady_clock for GetCurrentTimeMs()
#include <cstring> // for memset
#include <stdexcept>
#include <vector>

#include "osctap/ip/NetworkingUtils.h"
#include "osctap/ip/PacketListener.h"
#include "osctap/ip/TimerListener.h"

typedef int socklen_t;

namespace tap::osc {
    namespace win32 {
        static void SockaddrFromIpEndpointName(struct sockaddr_in& sockAddr, const IpEndpointName& endpoint) {
            std::memset((char*)&sockAddr, 0, sizeof(sockAddr));
            sockAddr.sin_family = AF_INET;

            sockAddr.sin_addr.s_addr =
                (endpoint.address == IpEndpointName::ANY_ADDRESS) ? INADDR_ANY : htonl(endpoint.address);

            sockAddr.sin_port = (endpoint.port == IpEndpointName::ANY_PORT) ? (short)0 : htons((short)endpoint.port);
        }

        static IpEndpointName IpEndpointNameFromSockaddr(const struct sockaddr_in& sockAddr) {
            return IpEndpointName((sockAddr.sin_addr.s_addr == INADDR_ANY) ? IpEndpointName::ANY_ADDRESS
                                                                           : ntohl(sockAddr.sin_addr.s_addr),
                                  (sockAddr.sin_port == 0) ? IpEndpointName::ANY_PORT : ntohs(sockAddr.sin_port));
        }

        // Never throws: a failure to create the socket is recorded (OpenError()) and
        // every setup operation returns nullptr on success or a static error string.
        // The throwing API is layered on top in ip/AbstractUdpSocket.h.
        class UdpSocketImplementation {
            bool isBound_;
            bool isConnected_;

            SOCKET             socket_;
            struct sockaddr_in connectedAddr_;
            struct sockaddr_in sendToAddr_;
            int                localPort_{};
            const char*        openError_ = nullptr;

            const char* NotOpenError() const { return openError_ ? openError_ : "udp socket not open"; }

          public:
            UdpSocketImplementation()
                : isBound_(false)
                , isConnected_(false)
                , socket_(INVALID_SOCKET) {
                std::memset(&sendToAddr_, 0, sizeof(sendToAddr_));
                sendToAddr_.sin_family = AF_INET;

                NetworkInitializer::instance();
                if ((socket_ = socket(AF_INET, SOCK_DGRAM, 0)) == INVALID_SOCKET)
                    openError_ = "unable to create udp socket";
            }

            const char* OpenError() const { return openError_; }

            ~UdpSocketImplementation() {
                if (socket_ != INVALID_SOCKET)
                    closesocket(socket_);
            }

            void SetEnableBroadcast(bool enableBroadcast) {
                char broadcast = (char)((enableBroadcast) ? 1 : 0); // char on win32
                setsockopt(socket_, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
            }

            void SetAllowReuse(bool allowReuse) {
                // Note: SO_REUSEADDR is non-deterministic for listening sockets on Win32. See MSDN article:
                // "Using SO_REUSEADDR and SO_EXCLUSIVEADDRUSE"
                // http://msdn.microsoft.com/en-us/library/ms740621%28VS.85%29.aspx

                char reuseAddr = (char)((allowReuse) ? 1 : 0); // char on win32
                setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, &reuseAddr, sizeof(reuseAddr));
            }

            const char* TryJoinMulticastGroup(const IpEndpointName& multicastGroup) {
                if (socket_ == INVALID_SOCKET)
                    return NotOpenError();
                struct ip_mreq mreq;
                std::memset(&mreq, 0, sizeof(mreq));
                mreq.imr_multiaddr.s_addr = htonl(multicastGroup.address);
                mreq.imr_interface.s_addr = INADDR_ANY; // default interface
                if (setsockopt(socket_, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq))
                    == SOCKET_ERROR)
                    return "unable to join multicast group";
                return nullptr;
            }

            const char* TryLeaveMulticastGroup(const IpEndpointName& multicastGroup) {
                if (socket_ == INVALID_SOCKET)
                    return NotOpenError();
                struct ip_mreq mreq;
                std::memset(&mreq, 0, sizeof(mreq));
                mreq.imr_multiaddr.s_addr = htonl(multicastGroup.address);
                mreq.imr_interface.s_addr = INADDR_ANY;
                if (setsockopt(socket_, IPPROTO_IP, IP_DROP_MEMBERSHIP, (const char*)&mreq, sizeof(mreq))
                    == SOCKET_ERROR)
                    return "unable to leave multicast group";
                return nullptr;
            }

            const char* TryLocalEndpointFor(const IpEndpointName& remoteEndpoint, IpEndpointName& localEndpoint) const {
                assert(isBound_);
                if (socket_ == INVALID_SOCKET)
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
                    SockaddrFromIpEndpointName(unconnectSockAddr, IpEndpointName());

                    if (connect(socket_, (struct sockaddr*)&unconnectSockAddr, sizeof(unconnectSockAddr)) < 0
                        && WSAGetLastError() != WSAEADDRNOTAVAIL)
                        return "unable to un-connect udp socket";
                }

                localEndpoint = IpEndpointNameFromSockaddr(sockAddr);
                return nullptr;
            }

            const char* TryConnect(const IpEndpointName& remoteEndpoint) {
                if (socket_ == INVALID_SOCKET)
                    return NotOpenError();
                SockaddrFromIpEndpointName(connectedAddr_, remoteEndpoint);

                if (connect(socket_, (struct sockaddr*)&connectedAddr_, sizeof(connectedAddr_)) < 0)
                    return "unable to connect udp socket";

                sockaddr_in local_sock;
                int         len = sizeof(local_sock);
                getsockname(socket_, (struct sockaddr*)&local_sock, &len);
                if (len == sizeof(local_sock))
                    localPort_ = ntohs(local_sock.sin_port);

                isConnected_ = true;
                return nullptr;
            }

            int LocalPort() const { return localPort_; }

            void Send(const char* data, std::size_t size) {
                assert(isConnected_);

                send(socket_, data, (int)size, 0);
            }

            void SendTo(const IpEndpointName& remoteEndpoint, const char* data, std::size_t size) {
                sendToAddr_.sin_addr.s_addr = htonl(remoteEndpoint.address);
                sendToAddr_.sin_port        = htons((short)remoteEndpoint.port);

                sendto(socket_, data, (int)size, 0, (sockaddr*)&sendToAddr_, sizeof(sendToAddr_));
            }

            const char* TryBind(const IpEndpointName& localEndpoint) {
                if (socket_ == INVALID_SOCKET)
                    return NotOpenError();
                struct sockaddr_in bindSockAddr;
                SockaddrFromIpEndpointName(bindSockAddr, localEndpoint);

                if (::bind(socket_, (struct sockaddr*)&bindSockAddr, sizeof(bindSockAddr)) < 0)
                    return "unable to bind udp socket";

                isBound_ = true;

                // Read back the actual local port (resolves an OS-assigned port when the
                // caller binds to port 0; otherwise LocalPort() would still report 0).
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

                int result =
                    recvfrom(socket_, data, (int)size, 0, (struct sockaddr*)&fromAddr, (socklen_t*)&fromAddrLen);
                if (result < 0)
                    return 0;

                remoteEndpoint.address = ntohl(fromAddr.sin_addr.s_addr);
                remoteEndpoint.port    = ntohs(fromAddr.sin_port);

                return result;
            }

            SOCKET& Socket() { return socket_; }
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

        // inline (not static) to match the posix backend: a static function is internal
        // to each TU and trips MSVC C4505 in translation units that include this header
        // but never instantiate the multiplexer's timer sort (e.g. a transmit-only TU).
        inline bool CompareScheduledTimerCalls(const std::pair<double, AttachedTimerListener>& lhs,
                                               const std::pair<double, AttachedTimerListener>& rhs) {
            return lhs.first < rhs.first;
        }

        template <typename UdpSocket_T>
        class SocketReceiveMultiplexerImplementation {
            std::vector<std::pair<PacketListener*, UdpSocket_T*>> socketListeners_;
            std::vector<AttachedTimerListener>                    timerListeners_;

            std::atomic_bool break_{false}; // atomic (not volatile): written cross-thread by AsynchronousBreak()
            HANDLE           breakEvent_ = NULL;
            const char*      openError_  = nullptr;

            double GetCurrentTimeMs() const {
                // std::chrono::steady_clock (matches the posix backend): monotonic and 64-bit,
                // so unlike the old timeGetTime() it does not wrap after ~49 days.
                using namespace std::chrono;
                return (double)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
            }

          public:
            // Never throws: a CreateEvent() failure is recorded and reported by
            // OpenError()/TryRun().
            SocketReceiveMultiplexerImplementation() {
                NetworkInitializer::instance();
                breakEvent_ = CreateEvent(NULL, FALSE, FALSE, NULL);
                if (breakEvent_ == NULL)
                    openError_ = "creation of asynchronous break event failed";
            }

            ~SocketReceiveMultiplexerImplementation() {
                if (breakEvent_ != NULL)
                    CloseHandle(breakEvent_);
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
                for (auto i = socketListeners_.begin(); i != socketListeners_.end(); ++i)
                    if (i->second->Socket() == INVALID_SOCKET)
                        return "udp socket not open";
                // WaitForMultipleObjects() waits on one event per socket plus the break event.
                if (socketListeners_.size() + 1 > MAXIMUM_WAIT_OBJECTS)
                    return "too many sockets for WaitForMultipleObjects (MAXIMUM_WAIT_OBJECTS)";
                return nullptr;
            }

            const char* TryRun() {
                if (const char* err = RunPreconditionError())
                    return err;

                const char* error = nullptr;

                // Consume the stop request on exit rather than discarding it on entry, so a
                // Break()/AsynchronousBreak() that lands before Run() starts is still honoured
                // (otherwise the request is lost and Run() blocks forever -- see issue #30).
                // A scope guard also clears the flag if Run() leaves by exception.
                struct ClearBreakOnExit {
                    std::atomic_bool& flag;
                    ~ClearBreakOnExit() { flag = false; }
                } clearBreakOnExit{break_};

                // prepare the window events which we use to wake up on incoming data
                // we use this instead of select() primarily to support the AsyncBreak()
                // mechanism.

                std::vector<HANDLE> events(socketListeners_.size() + 1, 0);
                int                 j = 0;
                for (auto i = socketListeners_.begin(); i != socketListeners_.end(); ++i, ++j) {
                    HANDLE event = CreateEvent(NULL, FALSE, FALSE, NULL);
                    WSAEventSelect(i->second->Socket(), event,
                                   FD_READ); // note that this makes the socket non-blocking which is why we can safely
                                             // call RecieveFrom() on all sockets below
                    events[j] = event;
                }

                events[socketListeners_.size()] = breakEvent_; // last event in the collection is the break event

                // configure the timer queue
                double currentTimeMs = GetCurrentTimeMs();

                // expiry time ms, listener
                std::vector<std::pair<double, AttachedTimerListener>> timerQueue_;
                for (std::vector<AttachedTimerListener>::iterator i = timerListeners_.begin();
                     i != timerListeners_.end(); ++i)
                    timerQueue_.push_back(std::make_pair(currentTimeMs + i->initialDelayMs, *i));
                std::sort(timerQueue_.begin(), timerQueue_.end(), CompareScheduledTimerCalls);

                const int         MAX_BUFFER_SIZE = 4098;
                std::vector<char> buffer(MAX_BUFFER_SIZE); // RAII: no leak if a listener throws
                char*             data = buffer.data();
                IpEndpointName    remoteEndpoint;

                while (!break_) {
                    currentTimeMs = GetCurrentTimeMs(); // reuse outer (avoid MSVC C4456 shadow)

                    DWORD waitTime = INFINITE;
                    if (!timerQueue_.empty()) {
                        waitTime = (DWORD)(timerQueue_.front().first >= currentTimeMs
                                               ? timerQueue_.front().first - currentTimeMs
                                               : 0);
                    }

                    DWORD waitResult =
                        WaitForMultipleObjects((DWORD)socketListeners_.size() + 1, &events[0], FALSE, waitTime);
                    if (break_)
                        break;
                    if (waitResult == WAIT_FAILED) {
                        // Without this, waitResult - WAIT_OBJECT_0 would index socketListeners_
                        // out of range below.
                        error = "wait for socket events failed";
                        break;
                    }

                    if (waitResult != WAIT_TIMEOUT) {
                        for (int i = waitResult - WAIT_OBJECT_0; i < (int)socketListeners_.size(); ++i) {
                            std::size_t size =
                                socketListeners_[i].second->ReceiveFrom(remoteEndpoint, data, MAX_BUFFER_SIZE);

                            if (size > 0) {
                                if (break_)
                                    break;
                                socketListeners_[i].first->ProcessPacket(data, (int)size, remoteEndpoint);
                                if (break_)
                                    break;
                            }
                        }
                    }

                    if (break_)
                        break;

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

                // free events
                j = 0;
                for (auto i = socketListeners_.begin(); i != socketListeners_.end(); ++i, ++j) {
                    WSAEventSelect(i->second->Socket(), events[j], 0); // remove association between socket and event
                    CloseHandle(events[j]);
                    unsigned long enableNonblocking = 0;
                    ioctlsocket(i->second->Socket(), FIONBIO, &enableNonblocking); // make the socket blocking again
                }
                return error;
            }

            void Break() { break_ = true; }

            // Drop a stop request that no running loop consumed (see
            // SocketReceiveMultiplexer::StopBackground). A leftover signalled break event
            // is harmless: the loop wakes, sees break_ is false, and carries on.
            void ClearBreak() { break_ = false; }

            void AsynchronousBreak() {
                break_ = true;
                if (breakEvent_ != NULL)
                    SetEvent(breakEvent_);
            }
        };

        // A joinable thread started without exceptions: CreateThread() reports failure
        // as a return value, where std::thread would throw (and, built with exceptions
        // disabled, abort). Used by SocketReceiveMultiplexer::TryRunInBackground().
        class BackgroundThread {
            HANDLE thread_     = NULL;
            void (*fn_)(void*) = nullptr;
            void* arg_         = nullptr;

            static DWORD WINAPI Entry(LPVOID self) {
                BackgroundThread* t = static_cast<BackgroundThread*>(self);
                t->fn_(t->arg_);
                return 0;
            }

          public:
            BackgroundThread()                                   = default;
            BackgroundThread(const BackgroundThread&)            = delete;
            BackgroundThread& operator=(const BackgroundThread&) = delete;
            ~BackgroundThread() { Join(); }

            // Runs fn(arg) on a new thread; nullptr on success, else a static error string.
            const char* TryStart(void (*fn)(void*), void* arg) {
                if (thread_ != NULL)
                    return "background thread already running";
                fn_     = fn;
                arg_    = arg;
                thread_ = CreateThread(NULL, 0, &Entry, this, 0, NULL);
                if (thread_ == NULL)
                    return "unable to start background thread";
                return nullptr;
            }

            bool IsRunning() const { return thread_ != NULL; }

            void Join() {
                if (thread_ != NULL) {
                    WaitForSingleObject(thread_, INFINITE);
                    CloseHandle(thread_);
                    thread_ = NULL;
                }
            }
        };

        struct Implementation {
            using udp_socket_t         = tap::osc::win32::UdpSocketImplementation;
            using socket_multiplexer_t = tap::osc::win32::SocketReceiveMultiplexerImplementation<udp_socket_t>;
            using background_thread_t  = tap::osc::win32::BackgroundThread;
        };
    } // namespace win32
} // namespace tap::osc

// Backwards-compatibility aliases: the canonical namespace is tap::osc.
// The former names (osctap, and oscpack before it) keep compiling.
namespace osctap  = tap::osc;
namespace oscpack = tap::osc;
