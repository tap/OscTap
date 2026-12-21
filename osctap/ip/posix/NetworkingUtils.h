#pragma once
#include <cstdint>
#include <cstring>

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
namespace tap::osc {
    // in general NetworkInitializer is only used internally, but if you're
    // application creates multiple sockets from different threads at runtime you
    // should instantiate one of these in main just to make sure the networking
    // layer is initialized.
    class NetworkInitializer {
      public:
        NetworkInitializer() {}
        ~NetworkInitializer() {}
    };

    // return ip address of host name in host byte order
    inline unsigned long GetHostByName(const char* name) {
        unsigned long result = 0;

        addrinfo hints    = {};
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        hints.ai_protocol = IPPROTO_UDP;

        addrinfo* ai{};
        const int err = getaddrinfo(name, nullptr, &hints, &ai);

        if (err != 0) {
            // ai is unspecified on failure; freeaddrinfo(nullptr) crashes on musl.
            if (ai)
                freeaddrinfo(ai);
            return 0;
        }

        if (ai) {
            auto remote = reinterpret_cast<struct sockaddr_in*>(ai->ai_addr);
            // s_addr is a 32-bit network-order address; ntohl takes/returns uint32_t.
            result = ntohl(static_cast<uint32_t>(remote->sin_addr.s_addr));

            freeaddrinfo(ai);
        }
        return result;
    }
} // namespace tap::osc

// Backwards-compatibility aliases: the canonical namespace is tap::osc.
// The former names (osctap, and oscpack before it) keep compiling.
namespace osctap  = tap::osc;
namespace oscpack = tap::osc;
