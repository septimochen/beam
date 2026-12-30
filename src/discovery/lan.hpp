#pragma once
#include "beam/discovery.hpp"
#include "beam/identity.hpp"
#include <array>

namespace beam::lan {
struct Address {
    unsigned index{};
    int family{};
    std::array<unsigned char, 16> bytes{};
    auto operator<=>(const Address&) const = default;
};
std::vector<Address> interfaces();
// All backend callbacks and address changes are confined to one worker.
class Records {
  public:
    virtual ~Records() = default;
    virtual void process() = 0;
};
std::unique_ptr<Records> mobile_publish(const std::string& host,
                                        const std::vector<Address>& addresses, std::uint16_t port);
std::vector<Endpoint> mobile_lookup(const Endpoint& route, const DiscoveryOptions& options);
std::unique_ptr<Records> publish(const std::string& host, const std::vector<Address>& addresses,
                                 std::uint16_t service_port);
} // namespace beam::lan
