#pragma once
#include "lan.hpp"
#include <span>

namespace beam::lan::dns {
using Bytes = std::vector<unsigned char>;
struct Record {
    std::string name;
    unsigned type;
    bool question;
    std::span<const unsigned char> data;
};
struct Message {
    bool response{};
    std::vector<Record> records;
};
// Record views borrow the packet. Ignore malformed or oversized messages.
Message read(std::span<const unsigned char> packet);
Bytes query(const std::string& host);
Bytes announcement(const std::string& host, const std::vector<Address>& addresses,
                   std::uint16_t port, bool goodbye = false);
Bytes probe(const std::string& host, const std::vector<Address>& addresses);
inline constexpr std::string_view service = "_beam._udp.local";
} // namespace beam::lan::dns
