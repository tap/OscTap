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
#ifndef INCLUDED_OSCTAP_UDPSOCKET_H
#define INCLUDED_OSCTAP_UDPSOCKET_H

#include <cstring> // size_t
#include <new>     // std::nothrow_t
#include <stdexcept>

#include "osctap/ip/IpEndpointName.h"
#include "osctap/ip/NetworkingUtils.h"
#include "osctap/osc/OscConfig.h" // OSCTAP_THROW

// Error handling
// --------------
// Every operation that can fail comes in two forms, sharing one implementation:
//
//   * the oscpack-compatible form (constructors, Bind(), Connect(), Run(), ...)
//     throws std::runtime_error -- or, on a -fno-exceptions build, calls
//     OSCTAP_THROW's fatal handler (std::abort() by default);
//   * a non-throwing form for code that must handle failure without exceptions:
//     the Try*() methods return nullptr on success or a static error string, and
//     the std::nothrow constructors never throw -- check OpenError() afterwards.
//
//       tap::osc::UdpListeningReceiveSocket rx(endpoint, &listener, std::nothrow);
//       if (const char* err = rx.OpenError()) { /* port busy, no descriptors, ... */ }
//       else if (const char* err = rx.TryRun()) { /* the receive loop failed */ }
//
//   To receive on a background thread, use TryRunInBackground() / StopBackground()
//   rather than std::thread, whose constructor throws (or, built with exceptions
//   disabled, aborts) when no thread can be created:
//
//       if (const char* err = rx.TryRunInBackground()) { /* not running: why */ }
//       ...
//       if (const char* err = rx.StopBackground()) { /* the loop failed */ }
//
// The two forms report the same conditions with the same strings. Send(),
// SendTo() and ReceiveFrom() never throw in either form (errors are ignored, as
// in oscpack); SetEnableBroadcast() and SetAllowReuse() likewise.

namespace tap::osc {
    class PacketListener;
    class TimerListener;

    namespace detail {
        inline void ThrowIfSocketError(const char* error) {
            if (error)
                OSCTAP_THROW(std::runtime_error(error));
        }

        template <typename Impl_T>
        class SocketReceiveMultiplexer {
            typename Impl_T::socket_multiplexer_t impl_;
            typename Impl_T::background_thread_t  thread_;
            const char*                           backgroundResult_ = nullptr; // written by thread_, read after Join

            static void RunOnBackgroundThread(void* self) {
                SocketReceiveMultiplexer* mux = static_cast<SocketReceiveMultiplexer*>(self);
                mux->backgroundResult_        = mux->impl_.TryRun();
            }

          public:
            using implementation_t = Impl_T;
            using udp_socket_t     = typename Impl_T::udp_socket_t;

            // Throws if the multiplexer's wake-up mechanism (a pipe / an event) cannot be
            // created. The std::nothrow form never throws: check OpenError().
            SocketReceiveMultiplexer() { ThrowIfSocketError(impl_.OpenError()); }
            explicit SocketReceiveMultiplexer(std::nothrow_t) {}

            // A loop still running in the background is stopped and joined first.
            ~SocketReceiveMultiplexer() { StopBackground(); }

            // nullptr if the multiplexer is ready, else why it could not be created.
            const char* OpenError() const { return impl_.OpenError(); }

            // only call the attach/detach methods _before_ calling Run

            // only one listener per socket, each socket at most once
            void AttachSocketListener(udp_socket_t* socket, PacketListener* listener) {
                impl_.AttachSocketListener(socket, listener);
            }
            void DetachSocketListener(udp_socket_t* socket, PacketListener* listener) {
                impl_.DetachSocketListener(socket, listener);
            }

            void AttachPeriodicTimerListener(int periodMilliseconds, TimerListener* listener) {
                impl_.AttachPeriodicTimerListener(periodMilliseconds, listener);
            }
            void AttachPeriodicTimerListener(int initialDelayMilliseconds, int periodMilliseconds,
                                             TimerListener* listener) {
                impl_.AttachPeriodicTimerListener(initialDelayMilliseconds, periodMilliseconds, listener);
            }
            void DetachPeriodicTimerListener(TimerListener* listener) { impl_.DetachPeriodicTimerListener(listener); }

            // Loop and block processing messages until Break()/AsynchronousBreak().
            // TryRun() returns nullptr when stopped that way, or an error string if the
            // loop could not start or failed (setup errors are reported before a pending
            // Break() is consumed). Run() throws instead.
            const char* TryRun() { return impl_.TryRun(); }
            void        Run() { ThrowIfSocketError(impl_.TryRun()); }
            void        Break() { impl_.Break(); } // call this from a listener to exit once the listener returns
            void        AsynchronousBreak() {
                impl_.AsynchronousBreak();
            } // call this from another thread or signal handler to exit the Run() state

            // Run the loop on a background thread that this object owns. Unlike starting
            // std::thread yourself -- which throws, or with exceptions disabled aborts,
            // when no thread can be created -- TryRunInBackground() reports that as an
            // error. Every condition TryRun() checks before looping is checked here too,
            // synchronously, so nullptr means the loop really is running. Errors that end
            // the loop later are returned by StopBackground().
            //
            // Listeners then run on that thread (they must not let an exception escape,
            // just as with std::thread). Attach/detach only while it is not running.
            const char* TryRunInBackground() {
                if (thread_.IsRunning())
                    return "background thread already running";
                if (const char* err = impl_.RunPreconditionError())
                    return err;
                backgroundResult_ = nullptr;
                return thread_.TryStart(&RunOnBackgroundThread, this);
            }
            void RunInBackground() { ThrowIfSocketError(TryRunInBackground()); }
            bool IsRunningInBackground() const { return thread_.IsRunning(); }

            // Stop the background loop and wait for its thread to finish. Returns the
            // loop's result: nullptr if it was stopped normally (or none was running),
            // else the error that ended it. Leaves no stop request pending, so a later
            // Run()/TryRunInBackground() starts normally. Never throws.
            const char* StopBackground() {
                if (!thread_.IsRunning())
                    return nullptr;
                impl_.AsynchronousBreak();
                thread_.Join();
                impl_.ClearBreak(); // in case the loop had already exited on its own
                return backgroundResult_;
            }
        };

        template <typename Impl_T>
        class UdpSocket {
          protected:
            typename Impl_T::udp_socket_t impl_;
            const char*                   setupError_ = nullptr; // set by the nothrow convenience ctors

          public:
            using implementation_t = typename Impl_T::udp_socket_t;

            // Throws std::runtime_error if the socket cannot be created (see "Error
            // handling" above). The std::nothrow form never throws: check OpenError().
            UdpSocket() { ThrowIfSocketError(impl_.OpenError()); }
            explicit UdpSocket(std::nothrow_t) {}

            // nullptr if the socket is ready; otherwise why the socket could not be
            // created -- or, for the std::nothrow constructors of the convenience classes
            // below, why it could not be bound/connected. Every Try*() on a socket that
            // could not be created returns the same string.
            const char* OpenError() const {
                if (const char* err = impl_.OpenError())
                    return err;
                return setupError_;
            }

            int LocalPort() const { return impl_.LocalPort(); }

            // Enable broadcast addresses (e.g. x.x.x.255)
            // Sets SO_BROADCAST socket option.
            void SetEnableBroadcast(bool enableBroadcast) { impl_.SetEnableBroadcast(enableBroadcast); }

            // Enable multiple listeners for a single port on same
            // network interface*
            // Sets SO_REUSEADDR (also SO_REUSEPORT on OS X).
            // [*] The exact behavior of SO_REUSEADDR and
            // SO_REUSEPORT is undefined for some common cases
            // and may have drastically different behavior on different
            // operating systems.
            void SetAllowReuse(bool allowReuse) { impl_.SetAllowReuse(allowReuse); }

            // Join (or later leave) an IPv4 multicast group on this socket so it receives
            // datagrams sent to that group address (224.0.0.0 .. 239.255.255.255). Bind()
            // the socket to the listening port first; the group is taken from the
            // IpEndpointName and the default interface is used. Closing the socket leaves
            // any joined groups automatically, so LeaveMulticastGroup() is only needed to
            // stop receiving a group while keeping the socket open.
            const char* TryJoinMulticastGroup(const IpEndpointName& multicastGroup) {
                return impl_.TryJoinMulticastGroup(multicastGroup);
            }
            const char* TryLeaveMulticastGroup(const IpEndpointName& multicastGroup) {
                return impl_.TryLeaveMulticastGroup(multicastGroup);
            }
            void JoinMulticastGroup(const IpEndpointName& multicastGroup) {
                ThrowIfSocketError(TryJoinMulticastGroup(multicastGroup));
            }
            void LeaveMulticastGroup(const IpEndpointName& multicastGroup) {
                ThrowIfSocketError(TryLeaveMulticastGroup(multicastGroup));
            }

            // The socket is created in an unbound, unconnected state
            // such a socket can only be used to send to an arbitrary
            // address using SendTo(). To use Send() you need to first
            // connect to a remote endpoint using Connect(). To use
            // ReceiveFrom you need to first bind to a local endpoint
            // using Bind().

            // Retrieve the local endpoint name when sending to 'to'
            const char* TryLocalEndpointFor(const IpEndpointName& remoteEndpoint, IpEndpointName& localEndpoint) const {
                return impl_.TryLocalEndpointFor(remoteEndpoint, localEndpoint);
            }
            IpEndpointName LocalEndpointFor(const IpEndpointName& remoteEndpoint) const {
                IpEndpointName localEndpoint;
                ThrowIfSocketError(TryLocalEndpointFor(remoteEndpoint, localEndpoint));
                return localEndpoint;
            }

            // Connect to a remote endpoint which is used as the target
            // for calls to Send()
            const char* TryConnect(const IpEndpointName& remoteEndpoint) { return impl_.TryConnect(remoteEndpoint); }
            void Connect(const IpEndpointName& remoteEndpoint) { ThrowIfSocketError(TryConnect(remoteEndpoint)); }
            void Send(const char* data, std::size_t size) { impl_.Send(data, size); }
            void SendTo(const IpEndpointName& remoteEndpoint, const char* data, std::size_t size) {
                impl_.SendTo(remoteEndpoint, data, size);
            }

            // Bind a local endpoint to receive incoming data. Endpoint
            // can be 'any' for the system to choose an endpoint
            const char* TryBind(const IpEndpointName& localEndpoint) { return impl_.TryBind(localEndpoint); }
            void        Bind(const IpEndpointName& localEndpoint) { ThrowIfSocketError(TryBind(localEndpoint)); }
            bool        IsBound() const { return impl_.IsBound(); }

            std::size_t ReceiveFrom(IpEndpointName& remoteEndpoint, char* data, std::size_t size) {
                return impl_.ReceiveFrom(remoteEndpoint, data, size);
            }
        };

        // convenience classes for transmitting and receiving
        // they just call Connect and/or Bind in the ctor.
        // note that you can still use a receive socket
        // for transmitting etc
        //
        // Each has a std::nothrow constructor that never throws: if the socket cannot
        // be created or connected/bound, OpenError() says why.
        template <typename Impl_T>
        class UdpTransmitSocket : public UdpSocket<Impl_T> {
          public:
            UdpTransmitSocket(const IpEndpointName& remoteEndpoint) { this->Connect(remoteEndpoint); }
            UdpTransmitSocket(const IpEndpointName& remoteEndpoint, std::nothrow_t)
                : UdpSocket<Impl_T>(std::nothrow) {
                this->setupError_ = this->TryConnect(remoteEndpoint);
            }
        };

        template <typename Impl_T>
        class UdpReceiveSocket : public UdpSocket<Impl_T> {
          public:
            UdpReceiveSocket(const IpEndpointName& localEndpoint) { this->Bind(localEndpoint); }
            UdpReceiveSocket(const IpEndpointName& localEndpoint, std::nothrow_t)
                : UdpSocket<Impl_T>(std::nothrow) {
                this->setupError_ = this->TryBind(localEndpoint);
            }
        };

        // UdpListeningReceiveSocket provides a simple way to bind one listener
        // to a single socket without having to manually set up a SocketReceiveMultiplexer

        template <typename Impl_T>
        class UdpListeningReceiveSocket : public UdpSocket<Impl_T> {
            SocketReceiveMultiplexer<Impl_T> mux_;
            PacketListener*                  listener_;

          public:
            UdpListeningReceiveSocket(const IpEndpointName& localEndpoint, PacketListener* listener)
                : listener_(listener) {
                this->Bind(localEndpoint);
                mux_.AttachSocketListener(&this->impl_, listener_);
            }

            // Never throws. OpenError() reports a failure to create the socket or the
            // multiplexer, or to bind; TryRun() then returns that error without running.
            UdpListeningReceiveSocket(const IpEndpointName& localEndpoint, PacketListener* listener, std::nothrow_t)
                : UdpSocket<Impl_T>(std::nothrow)
                , mux_(std::nothrow)
                , listener_(listener) {
                this->setupError_ = mux_.OpenError();
                if (!this->setupError_)
                    this->setupError_ = this->TryBind(localEndpoint);
                mux_.AttachSocketListener(&this->impl_, listener_);
            }

            ~UdpListeningReceiveSocket() {
                mux_.StopBackground(); // before detaching: the loop iterates the listeners
                mux_.DetachSocketListener(&this->impl_, listener_);
            }

            // see SocketReceiveMultiplexer above for the behaviour of these methods...
            const char* TryRun() {
                if (const char* err = this->OpenError())
                    return err;
                return mux_.TryRun();
            }
            const char* TryRunInBackground() {
                if (const char* err = this->OpenError())
                    return err;
                return mux_.TryRunInBackground();
            }
            void        RunInBackground() { ThrowIfSocketError(TryRunInBackground()); }
            bool        IsRunningInBackground() const { return mux_.IsRunningInBackground(); }
            const char* StopBackground() { return mux_.StopBackground(); }
            void        Run() { ThrowIfSocketError(TryRun()); }
            void        Break() { mux_.Break(); }
            void        AsynchronousBreak() { mux_.AsynchronousBreak(); }
        };

    } // namespace detail

} // namespace tap::osc

// Backwards-compatibility aliases: the canonical namespace is tap::osc.
// The former names (osctap, and oscpack before it) keep compiling.
namespace osctap  = tap::osc;
namespace oscpack = tap::osc;

#endif /* INCLUDED_OSCTAP_UDPSOCKET_H */
