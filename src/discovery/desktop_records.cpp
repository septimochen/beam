#include "lan.hpp"
#include <sys/socket.h>
#ifdef __APPLE__
#include <dns_sd.h>
#include <poll.h>
#else
#include <avahi-client/client.h>
#include <avahi-client/publish.h>
#include <avahi-common/simple-watch.h>
#include <cstring>
#endif

namespace beam::lan {
namespace {
#ifdef __APPLE__
struct DesktopRecords final : Records {
    DNSServiceRef connection{};
    bool failed{};
    ~DesktopRecords() override {
        if (connection)
            DNSServiceRefDeallocate(connection);
    }
    static void DNSSD_API reply(DNSServiceRef, DNSRecordRef, DNSServiceFlags,
                                DNSServiceErrorType error, void* context) noexcept {
        if (error)
            static_cast<DesktopRecords*>(context)->failed = true;
    }
    void start(const std::string& host, const std::vector<Address>& addresses) {
        if (DNSServiceCreateConnection(&connection))
            throw DiscoveryError("Bonjour connection failed");
        const auto name = host + ".";
        for (const auto& addr : addresses) {
            DNSRecordRef record{};
            const bool v6 = addr.family == AF_INET6;
            if (DNSServiceRegisterRecord(
                    connection, &record, kDNSServiceFlagsUnique, addr.index, name.c_str(),
                    v6 ? kDNSServiceType_AAAA : kDNSServiceType_A, kDNSServiceClass_IN, v6 ? 16 : 4,
                    addr.bytes.data(), 120, reply, this))
                throw DiscoveryError("Bonjour hostname registration failed");
        }
    }
    void process() override {
        pollfd fd{DNSServiceRefSockFD(connection), POLLIN, 0};
        if (fd.fd < 0 ||
            (poll(&fd, 1, 0) > 0 &&
             (!(fd.revents & POLLIN) || DNSServiceProcessResult(connection))) ||
            failed)
            throw DiscoveryError("Hostname conflict or Bonjour registration failure");
    }
};
#else
struct DesktopRecords final : Records {
    std::unique_ptr<AvahiSimplePoll, decltype(&avahi_simple_poll_free)> loop{
        avahi_simple_poll_new(), avahi_simple_poll_free};
    std::unique_ptr<AvahiClient, decltype(&avahi_client_free)> client{nullptr, avahi_client_free};
    bool failed{};
    static void reply(AvahiEntryGroup*, AvahiEntryGroupState state, void* context) noexcept {
        if (state == AVAHI_ENTRY_GROUP_COLLISION || state == AVAHI_ENTRY_GROUP_FAILURE)
            static_cast<DesktopRecords*>(context)->failed = true;
    }
    void start(const std::string& host, const std::vector<Address>& addresses) {
        if (loop)
            client.reset(avahi_client_new(avahi_simple_poll_get(loop.get()),
                                          static_cast<AvahiClientFlags>(0), nullptr, nullptr,
                                          nullptr));
        if (!client)
            throw DiscoveryError("Avahi connection failed");
        auto* group = avahi_entry_group_new(client.get(), reply, this);
        if (!group)
            throw DiscoveryError("Avahi registration failed");
        for (const auto& addr : addresses) {
            AvahiAddress ip{};
            ip.proto = addr.family == AF_INET6 ? AVAHI_PROTO_INET6 : AVAHI_PROTO_INET;
            std::memcpy(&ip.data, addr.bytes.data(), addr.family == AF_INET6 ? 16U : 4U);
            if (avahi_entry_group_add_address(group, static_cast<int>(addr.index),
                                              AVAHI_PROTO_UNSPEC, AVAHI_PUBLISH_NO_REVERSE,
                                              host.c_str(), &ip) < 0)
                throw DiscoveryError("Avahi hostname registration failed");
        }
        if (avahi_entry_group_commit(group) < 0)
            throw DiscoveryError("Avahi hostname commit failed");
    }
    void process() override {
        if (avahi_simple_poll_iterate(loop.get(), 0) < 0 || failed ||
            avahi_client_get_state(client.get()) == AVAHI_CLIENT_FAILURE)
            throw DiscoveryError("Hostname conflict or Avahi registration failure");
    }
};
#endif
} // namespace
std::unique_ptr<Records> publish(const std::string& host, const std::vector<Address>& addresses,
                                 std::uint16_t) {
    auto records = std::make_unique<DesktopRecords>();
    records->start(host, addresses);
    return records;
}
} // namespace beam::lan
