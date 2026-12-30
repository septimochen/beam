#include "beam/lan.hpp"
#include "lan.hpp"
#include <algorithm>
#include <cstring>
#include <ifaddrs.h>
#include <mutex>
#include <net/if.h>
#include <netinet/in.h>
#include <thread>

namespace beam {
std::vector<lan::Address> lan::interfaces() {
    ifaddrs* raw = nullptr;
    if (getifaddrs(&raw) != 0)
        throw DiscoveryError("Cannot read LAN interfaces");
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> list(raw, freeifaddrs);
    std::vector<Address> result;
    for (auto* item = raw; item; item = item->ifa_next) {
        if (!item->ifa_addr || !item->ifa_name || !(item->ifa_flags & IFF_UP) ||
            !(item->ifa_flags & IFF_MULTICAST) ||
            (item->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)))
            continue;
        const std::string_view device(item->ifa_name);
        if (device.starts_with("awdl") || device.starts_with("llw") || device.starts_with("utun"))
            continue;
#ifdef __ANDROID__
        if (!device.starts_with("wlan") && !device.starts_with("eth") && !device.starts_with("ap"))
            continue;
#endif
        Address addr{if_nametoindex(item->ifa_name), item->ifa_addr->sa_family};
        if (!addr.index)
            continue;
        if (addr.family == AF_INET) {
            std::memcpy(addr.bytes.data(),
                        &reinterpret_cast<sockaddr_in*>(item->ifa_addr)->sin_addr, 4);
            if (!addr.bytes[0] || addr.bytes[0] == 127 || addr.bytes[0] >= 224)
                continue;
        } else if (addr.family == AF_INET6) {
            const auto& ip = reinterpret_cast<sockaddr_in6*>(item->ifa_addr)->sin6_addr;
            if (IN6_IS_ADDR_MULTICAST(&ip) || IN6_IS_ADDR_UNSPECIFIED(&ip) ||
                IN6_IS_ADDR_LOOPBACK(&ip))
                continue;
            std::memcpy(addr.bytes.data(), &ip, 16);
        } else
            continue;
        result.push_back(addr);
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}
struct LanAdvertisement::Impl {
    std::string label;
    mutable std::mutex mutex;
    std::string warning;
#ifdef BEAM_HAS_DISCOVERY
    std::unique_ptr<ReceiverAdvertisement> service;
#endif
    std::jthread worker;
    void warn(const std::string& message) {
        std::lock_guard lock(mutex);
        warning = message;
    }
    void run(std::stop_token stop, const std::filesystem::path& state, Hostnames names,
             std::uint16_t port) {
        using namespace std::chrono;
        std::vector<lan::Address> addresses;
        std::unique_ptr<lan::Records> primary, alias;
        auto refresh = steady_clock::now();
        auto update = [&](auto& registration, const auto& host, std::uint16_t service_port,
                          bool changed) {
            try {
                if (changed) {
                    registration.reset();
                    if (!host.empty() && !addresses.empty())
                        registration = lan::publish(host, addresses, service_port);
                }
                if (registration)
                    registration->process();
            } catch (const std::exception& error) {
                registration.reset();
                warn(host + ": " + error.what());
            }
        };
        while (!stop.stop_requested()) {
            bool network_changed = false, alias_changed = false;
            if (steady_clock::now() >= refresh) {
                refresh = steady_clock::now() + seconds(2);
                auto current = lan::interfaces();
                network_changed = current != addresses;
                addresses = std::move(current);
                const auto configured = IdentityStore::read_hostnames(state);
                if (configured.generated != names.generated)
                    throw DiscoveryError("Local hostname changed. Restart receiving.");
                alias_changed = names.alias != configured.alias;
                names.alias = configured.alias;
            }
            update(primary, names.generated, port, network_changed);
            update(alias, names.alias, 0, network_changed || alias_changed);
            std::this_thread::sleep_for(milliseconds(40));
        }
    }
};
LanAdvertisement::LanAdvertisement(const std::filesystem::path& state, std::uint16_t port,
                                   const std::string& label, const DiscoveryOptions& options)
    : impl(std::make_unique<Impl>()) {
    try {
        const auto names = IdentityStore(state, true).hostnames();
        impl->label = label;
#ifdef BEAM_HAS_DISCOVERY
        auto discovery = options;
        discovery.registration_host = names.generated + ".";
        impl->service = std::make_unique<ReceiverAdvertisement>(port, label, discovery);
        impl->label = impl->service->name();
#else
        (void)options;
#endif
        impl->worker = std::jthread([self = impl.get(), state, names, port](std::stop_token stop) {
            try {
                self->run(stop, state, names, port);
            } catch (const std::exception& e) {
                self->warn(e.what());
            }
        });
    } catch (const DiscoveryError&) {
        throw;
    } catch (const std::exception& e) {
        throw DiscoveryError(e.what());
    }
}
LanAdvertisement::~LanAdvertisement() = default;
std::string LanAdvertisement::name() const { return impl->label; }
std::string LanAdvertisement::take_warning() {
    std::lock_guard lock(impl->mutex);
    std::string result;
    result.swap(impl->warning);
    return result;
}
void LanAdvertisement::check() const {
#ifdef BEAM_HAS_DISCOVERY
    impl->service->check();
#endif
}
} // namespace beam
