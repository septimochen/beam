#pragma once
#include "beam/discovery.hpp"

namespace beam {
// Owns the service and the two independent address registrations. The listener
// must be bound before construction and outlive this object.
class LanAdvertisement {
    struct Impl;
    std::unique_ptr<Impl> impl;

  public:
    LanAdvertisement(const std::filesystem::path& state, std::uint16_t port,
                     const std::string& label, const DiscoveryOptions& options);
    ~LanAdvertisement();
    [[nodiscard]] std::string name() const;
    [[nodiscard]] std::string take_warning();
    void check() const;
};
} // namespace beam
