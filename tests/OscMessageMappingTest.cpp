/*
    OscTap MessageMappingOscPacketListener compatibility test (RTTI on).

    oscpack dispatched mapped handlers through dynamic_cast<T*>(this), so with
    RTTI it supports more than the plain CRTP shape: T may be a sibling base of
    the most-derived class, or derive from the listener virtually. OscTap keeps
    that (see MessageMappingOscPacketListener::Self()); this test pins all three
    shapes so they keep compiling and dispatching. The RTTI-free static_cast path
    (plain CRTP only) is covered by OscNoExceptionsTest, built with -fno-rtti.
*/

#include <cstdio>
#include <initializer_list>

#include "osctap/ip/IpEndpointName.h"
#include "osctap/osc/MessageMappingOscPacketListener.h"
#include "osctap/osc/OscOutboundPacketStream.h"

#if !OSCTAP_HAS_RTTI
#error "OscMessageMappingTest checks the RTTI (dynamic_cast) path; build it with RTTI enabled"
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

    // 1. Plain CRTP: T derives directly and non-virtually from the listener.
    class Plain : public osctap::MessageMappingOscPacketListener<Plain> {
      public:
        int hits = 0;
        Plain() { RegisterMessageFunction("/x", &Plain::On); }

      private:
        void On(const osctap::ReceivedMessage&, const osctap::IpEndpointName&) { ++hits; }
    };

    // 2. Sibling handler class: the handlers live in a separate base, reached by
    //    a cross-cast from the listener base.
    class Handlers {
      public:
        virtual ~Handlers() = default;
        int  hits           = 0;
        void On(const osctap::ReceivedMessage&, const osctap::IpEndpointName&) { ++hits; }
    };

    class Sibling : public osctap::MessageMappingOscPacketListener<Handlers>, public Handlers {
      public:
        Sibling() { RegisterMessageFunction("/x", &Handlers::On); }
    };

    // 3. Virtual base: a downcast from a virtual base needs dynamic_cast.
    class VirtualBase : public virtual osctap::MessageMappingOscPacketListener<VirtualBase> {
      public:
        int hits = 0;
        VirtualBase() { RegisterMessageFunction("/x", &VirtualBase::On); }

      private:
        void On(const osctap::ReceivedMessage&, const osctap::IpEndpointName&) { ++hits; }
    };

    // Sends "/x" (mapped) and "/y" (unmapped); exactly one dispatch is expected.
    template <class Listener>
    int Dispatch(Listener& listener) {
        char                         buf[64];
        const osctap::IpEndpointName from;
        for (const char* address : {"/x", "/y"}) {
            osctap::OutboundPacketStream p(buf, sizeof(buf));
            p << osctap::BeginMessage(address) << osctap::EndMessage();
            listener.ProcessPacket(p.Data(), (int)p.Size(), from);
        }
        return listener.hits;
    }

} // namespace

int main() {
    Plain       plain;
    Sibling     sibling;
    VirtualBase virtualBase;

    CHECK(Dispatch(plain) == 1);
    CHECK(Dispatch(sibling) == 1);
    CHECK(Dispatch(virtualBase) == 1);

    if (failures == 0)
        std::printf("OscMessageMappingTest: OK (plain CRTP, sibling handlers, virtual base)\n");
    return failures == 0 ? 0 : 1;
}
