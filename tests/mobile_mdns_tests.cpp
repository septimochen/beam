#include "discovery/mobile_dns.hpp"
#include <algorithm>
#include <exception>
#include <iostream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;
namespace {
void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
void unit() {
    using namespace beam::lan;
    const std::string host = "beam-test.local";
    const std::vector<Address> addresses{
        {1, AF_INET, {192, 168, 2, 5}},
        {1, AF_INET6, {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}};
    auto packet = dns::announcement(host, addresses, 4269);
    const auto parsed = dns::read(packet);
    require(parsed.response && parsed.records.size() == 5 && parsed.records[0].name == host &&
                parsed.records[0].data[3] == 5 && parsed.records[1].data.size() == 16 &&
                parsed.records[2].name == dns::service && parsed.records[3].data[4] == 16 &&
                parsed.records[3].data[5] == 173,
            "invalid service or addresses");
    for (std::size_t n = 0; n < packet.size(); ++n)
        require(dns::read({packet.data(), n}).records.empty(), "accepted a truncated packet");
    require(dns::read(dns::announcement(host, addresses, 0)).records.size() == 2,
            "alias registered a duplicate service");
    require(dns::read(dns::announcement(host, addresses, 4269, true)).records.empty(),
            "goodbye used as live record");
    const auto probe = dns::probe(host, addresses);
    require(dns::read(probe).records.size() == 3 && !dns::read(probe).response, "probe");
    packet = dns::query(host);
    auto second = packet.size() - host.size() - 6;
    packet.erase(packet.begin() + static_cast<std::ptrdiff_t>(second), packet.end() - 4);
    packet.insert(packet.begin() + static_cast<std::ptrdiff_t>(second), {192, 12});
    require(dns::read(packet).records.size() == 2 && dns::read(packet).records.back().name == host,
            "compressed question");
    packet[12] = 192;
    packet[13] = 12;
    require(dns::read(packet).records.empty(), "compression loop");
}
void live() {
    using namespace beam;
    const auto host = "beam-mobile-" + std::to_string(getpid()) + ".local";
    const auto alias = "beam-custom-" + std::to_string(getpid()) + ".local";
    const auto addresses = lan::interfaces();
    auto primary = lan::mobile_publish(host, addresses, 4269);
    auto custom = lan::mobile_publish(alias, addresses, 0);
    std::exception_ptr error;
    std::jthread worker([&](std::stop_token stop) {
        try {
            while (!stop.stop_requested()) {
                primary->process();
                custom->process();
                std::this_thread::sleep_for(40ms);
            }
        } catch (...) {
            error = std::current_exception();
        }
    });
    std::this_thread::sleep_for(1200ms);
    const auto names = discover_devices();
    const bool found = std::any_of(names.begin(), names.end(),
                                   [&](const auto& item) { return item.hostname == host + "."; });
    const auto direct = resolve_local({alias, 4269}, {});
    const auto reverse = lan::mobile_lookup({host, 4269}, {});
    worker.request_stop();
    worker.join();
    if (error)
        std::rethrow_exception(error);
    require(found, "desktop did not browse mobile service");
    require(!direct.empty(), "desktop did not resolve mobile alias");
    require(!reverse.empty(), "mobile lookup failed");
}
} // namespace
int main(int argc, char**) {
    try {
        unit();
        if (argc > 1)
            live();
        std::cout << "Mobile mDNS checks passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
