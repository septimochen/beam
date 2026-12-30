// Android's public NSD API cannot assign independent A/AAAA records. Keep the
// receiver and lookups in native workers, with one socket per link and family.
#include "mobile_dns.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace beam::lan {
namespace {
using namespace std::chrono;
struct Link {
    unsigned index;
    int family;
    int fd;
    sockaddr_storage group{};
    socklen_t size{};
    std::vector<Address> addresses;
    explicit Link(const Address& addr)
        : index(addr.index), family(addr.family), fd(socket(family, SOCK_DGRAM, 0)) {}
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;
    ~Link() {
        if (fd >= 0)
            close(fd);
    }
    template <typename T> bool option(int level, int key, const T& value) const {
        return setsockopt(fd, level, key, &value, sizeof(value)) == 0;
    }
    bool open() {
        if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
            !option(SOL_SOCKET, SO_REUSEADDR, 1))
            return false;
#ifdef __APPLE__
        if (!option(SOL_SOCKET, SO_REUSEPORT, 1))
            return false;
#endif
        if (family == AF_INET) {
            sockaddr_in any{};
            any.sin_family = AF_INET;
            any.sin_port = htons(5353);
            auto dst = any;
            inet_pton(AF_INET, "224.0.0.251", &dst.sin_addr);
            size = sizeof(dst);
            std::memcpy(&group, &dst, size);
            ip_mreq membership{};
            membership.imr_multiaddr = dst.sin_addr;
            for (const auto& a : addresses)
                if (a.family == family) {
                    std::memcpy(&membership.imr_interface, a.bytes.data(), 4);
                    break;
                }
#ifdef __APPLE__
            if (!option(IPPROTO_IP, IP_BOUND_IF, index))
                return false;
#else
            if (!option(IPPROTO_IP, IP_MULTICAST_ALL, 0))
                return false;
#endif
            return bind(fd, reinterpret_cast<sockaddr*>(&any), size) == 0 &&
                   option(IPPROTO_IP, IP_MULTICAST_IF, membership.imr_interface) &&
                   option(IPPROTO_IP, IP_MULTICAST_TTL, static_cast<unsigned char>(255)) &&
                   option(IPPROTO_IP, IP_ADD_MEMBERSHIP, membership);
        }
        sockaddr_in6 any{};
        any.sin6_family = AF_INET6;
        any.sin6_port = htons(5353);
        auto dst = any;
        dst.sin6_scope_id = index;
        inet_pton(AF_INET6, "ff02::fb", &dst.sin6_addr);
        size = sizeof(dst);
        std::memcpy(&group, &dst, size);
        ipv6_mreq membership{};
        membership.ipv6mr_multiaddr = dst.sin6_addr;
        membership.ipv6mr_interface = static_cast<decltype(membership.ipv6mr_interface)>(index);
#ifdef __APPLE__
        if (!option(IPPROTO_IPV6, IPV6_BOUND_IF, index))
            return false;
#endif
        return option(IPPROTO_IPV6, IPV6_V6ONLY, 1) &&
               bind(fd, reinterpret_cast<sockaddr*>(&any), size) == 0 &&
               option(IPPROTO_IPV6, IPV6_MULTICAST_IF, index) &&
               option(IPPROTO_IPV6, IPV6_MULTICAST_HOPS, 255) &&
               option(IPPROTO_IPV6, IPV6_JOIN_GROUP, membership);
    }
    bool send(const dns::Bytes& packet) const noexcept {
        return sendto(fd, packet.data(), packet.size(), 0,
                      reinterpret_cast<const sockaddr*>(&group),
                      size) == static_cast<ssize_t>(packet.size());
    }
    template <typename Action> void drain(Action action) const {
        std::array<unsigned char, 9001> buffer{};
        for (int i = 0; i < 12; ++i) {
            sockaddr_storage source{};
            socklen_t length = sizeof(source);
            auto n = recvfrom(fd, buffer.data(), buffer.size(), 0,
                              reinterpret_cast<sockaddr*>(&source), &length);
            if (n < 0) {
                if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)
                    return;
                throw DiscoveryError("mDNS socket read failed");
            }
            auto port = family == AF_INET ? reinterpret_cast<sockaddr_in*>(&source)->sin_port
                                          : reinterpret_cast<sockaddr_in6*>(&source)->sin6_port;
            if (port != htons(5353))
                continue;
            const auto packet = dns::read({buffer.data(), static_cast<std::size_t>(n)});
            for (const auto& r : packet.records)
                action(r, packet.response);
        }
    }
};
using Links = std::vector<std::unique_ptr<Link>>;
Links open_links(const std::vector<Address>& addresses) {
    Links result;
    for (const auto& a : addresses) {
        if (result.size() >= 16)
            break;
        if (std::any_of(result.begin(), result.end(), [&](const auto& link) {
                return link->index == a.index && link->family == a.family;
            }))
            continue;
        auto link = std::make_unique<Link>(a);
        for (const auto& addr : addresses)
            if (addr.index == a.index && link->addresses.size() < 8)
                link->addresses.push_back(addr);
        if (link->open())
            result.push_back(std::move(link));
    }
    if (result.empty())
        throw DiscoveryError("No multicast interface available for mDNS");
    return result;
}
int address_family(const dns::Record& record) {
    if (record.type == 1 && record.data.size() == 4)
        return AF_INET;
    if (record.type == 28 && record.data.size() == 16)
        return AF_INET6;
    return 0;
}
struct MobileRecords final : Records {
    std::string host, instance;
    Links links;
    std::uint16_t port;
    unsigned probes{}, announcements{};
    steady_clock::time_point next{}, last_reply{};
    bool requested{};
    MobileRecords(const std::string& name, const std::vector<Address>& addresses,
                  std::uint16_t service_port)
        : host(name), instance(name.substr(0, name.find('.')) + "." + std::string(dns::service)),
          links(open_links(addresses)), port(service_port) {}
    ~MobileRecords() override {
        if (announcements) {
            try {
                for (const auto& link : links)
                    link->send(dns::announcement(host, link->addresses, port, true));
            } catch (...) {
            } // Best-effort withdrawal if the network has already disappeared.
        }
    }
    void process() override {
        const auto now = steady_clock::now();
        for (const auto& link : links) {
            link->drain([&](const dns::Record& record, bool response) {
                if (!response && record.question) {
                    if (record.name == host ||
                        (port && (record.name == dns::service || record.name == instance)))
                        requested = true;
                }
                if (!response || record.question || record.name != host)
                    return;
                const auto family = address_family(record);
                if (family && std::none_of(link->addresses.begin(), link->addresses.end(),
                                           [&](const auto& a) {
                                               return family == a.family &&
                                                      std::equal(record.data.begin(),
                                                                 record.data.end(),
                                                                 a.bytes.begin());
                                           }))
                    throw DiscoveryError("Hostname is already used on this network");
            });
        }
        if (now < next && !(announcements && requested && now - last_reply >= seconds(1)))
            return;
        bool sent = false;
        for (const auto& link : links)
            sent |= link->send(probes < 3 ? dns::probe(host, link->addresses)
                                          : dns::announcement(host, link->addresses, port));
        if (!sent)
            throw DiscoveryError("Cannot send mDNS advertisement");
        if (probes < 3) {
            ++probes;
            next = now + milliseconds(250);
        } else {
            last_reply = now;
            requested = false;
            ++announcements;
            next = now + (announcements == 1 ? seconds(1) : seconds(90));
        }
    }
};
} // namespace
std::unique_ptr<Records> mobile_publish(const std::string& host,
                                        const std::vector<Address>& addresses, std::uint16_t port) {
    return std::make_unique<MobileRecords>(host, addresses, port);
}
std::vector<Endpoint> mobile_lookup(const Endpoint& route, const DiscoveryOptions& options) {
    auto links = open_links(interfaces());
    const auto query = dns::query(route.host);
    std::vector<pollfd> descriptors;
    for (const auto& link : links)
        descriptors.push_back({link->fd, POLLIN, 0});
    std::vector<Endpoint> result;
    const auto deadline = steady_clock::now() + options.timeout;
    auto retry = steady_clock::now();
    while (steady_clock::now() < deadline && result.empty()) {
        if (options.stop_token.stop_requested() ||
            (options.should_cancel && options.should_cancel()))
            throw DiscoveryError("mDNS lookup cancelled", true);
        if (steady_clock::now() >= retry) {
            for (const auto& link : links)
                link->send(query);
            retry = steady_clock::now() + seconds(1);
        }
        if (poll(descriptors.data(), static_cast<nfds_t>(descriptors.size()), 40) < 0) {
            if (errno == EINTR)
                continue;
            throw DiscoveryError("mDNS lookup failed");
        }
        for (const auto& link : links) {
            link->drain([&](const dns::Record& record, bool response) {
                if (!response || record.question || record.name != route.host ||
                    result.size() >= 16)
                    return;
                const auto family = address_family(record);
                if (!family)
                    return;
                const auto data = record.data;
                if (family == AF_INET && (!data[0] || data[0] == 127 || data[0] >= 224))
                    return;
                if (family == AF_INET6) {
                    in6_addr ip{};
                    std::memcpy(&ip, data.data(), 16);
                    if (IN6_IS_ADDR_UNSPECIFIED(&ip) || IN6_IS_ADDR_LOOPBACK(&ip) ||
                        IN6_IS_ADDR_MULTICAST(&ip) || IN6_IS_ADDR_V4MAPPED(&ip))
                        return;
                }
                std::array<char, INET6_ADDRSTRLEN> text{};
                if (!inet_ntop(family, data.data(), text.data(), text.size()))
                    return;
                std::string host(text.data());
                if (family == AF_INET6 && data[0] == 0xfe && (data[1] & 0xc0) == 0x80)
                    host += "%" + std::to_string(link->index);
                if (std::none_of(result.begin(), result.end(),
                                 [&](const auto& endpoint) { return endpoint.host == host; }))
                    result.push_back({host, route.port});
            });
        }
    }
    return result;
}
} // namespace beam::lan
#ifdef __ANDROID__
namespace beam {
std::unique_ptr<lan::Records>
lan::publish(const std::string& host, const std::vector<Address>& addresses, std::uint16_t port) {
    return mobile_publish(host, addresses, port);
}
std::vector<Endpoint> resolve_local(const Endpoint& route, const DiscoveryOptions& options) {
    return lan::mobile_lookup(route, options);
}
} // namespace beam
#endif
