#include "mobile_dns.hpp"
#include <sys/socket.h>

namespace beam::lan::dns {
namespace {
struct Invalid {};
struct Reader {
    std::span<const unsigned char> bytes;
    std::size_t pos{};
    unsigned word() {
        if (bytes.size() - pos < 2)
            throw Invalid{};
        const unsigned n = bytes[pos] * 256U + bytes[pos + 1];
        pos += 2;
        return n;
    }
    std::string name() {
        std::string result;
        auto cursor = pos;
        bool jumped = false;
        // Accept only backward compression pointers. Limit pointer chains and
        // expanded lengths even for malformed packets with overlapping labels.
        for (int steps = 0; steps < 128 && cursor < bytes.size(); ++steps) {
            auto length = bytes[cursor++];
            if (!length) {
                if (!jumped)
                    pos = cursor;
                return result;
            }
            if ((length & 192) == 192) {
                if (cursor >= bytes.size())
                    throw Invalid{};
                const auto offset = (length & 63U) * 256U + bytes[cursor++];
                if (offset < 12 || offset >= cursor - 2)
                    throw Invalid{};
                if (!jumped)
                    pos = cursor;
                jumped = true;
                cursor = offset;
                continue;
            }
            if (length > 63 || bytes.size() - cursor < length)
                throw Invalid{};
            if (!result.empty())
                result += '.';
            for (unsigned i = 0; i < length; ++i) {
                auto c = bytes[cursor++];
                if (c == '.' || !c)
                    c = 0; // Cannot match one of our host or service labels.
                result += static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c);
            }
            if (result.size() > 253)
                throw Invalid{};
        }
        throw Invalid{};
    }
};
struct Packet {
    Bytes data;
    void word(unsigned value) {
        data.push_back(static_cast<unsigned char>(value >> 8));
        data.push_back(static_cast<unsigned char>(value));
    }
    void name(std::string_view value) {
        while (!value.empty()) {
            const auto label = value.substr(0, value.find('.'));
            if (label.empty() || label.size() > 63)
                throw DiscoveryError("Invalid mDNS label");
            data.push_back(static_cast<unsigned char>(label.size()));
            data.insert(data.end(), label.begin(), label.end());
            value.remove_prefix(label.size());
            if (!value.empty())
                value.remove_prefix(1);
        }
        data.push_back(0);
    }
    void question(std::string_view host, unsigned type) {
        name(host);
        word(type);
        word(1);
    }
    void record(std::string_view host, unsigned type, std::span<const unsigned char> value,
                bool goodbye, bool unique = true) {
        name(host);
        word(type);
        word(unique ? 0x8001 : 1);
        word(0);
        word(goodbye ? 0 : 120);
        word(static_cast<unsigned>(value.size()));
        data.insert(data.end(), value.begin(), value.end());
    }
    void addresses(const std::string& host, const std::vector<Address>& local, bool goodbye,
                   bool unique) {
        for (const auto& a : local) {
            const bool v6 = a.family == AF_INET6;
            record(host, v6 ? 28 : 1, {a.bytes.data(), v6 ? 16U : 4U}, goodbye, unique);
        }
    }
};
} // namespace
Message read(std::span<const unsigned char> packet) {
    if (packet.size() < 12 || packet.size() > 9000)
        return {};
    Reader input{packet};
    Message result;
    try {
        input.word();
        const auto flags = input.word();
        if (flags & 0x780f)
            return {};
        result.response = (flags & 0x8000) != 0;
        const auto questions = input.word();
        unsigned count = questions;
        for (int i = 0; i < 3; ++i)
            count += input.word();
        if (count > 128)
            return {};
        for (unsigned i = 0; i < count; ++i) {
            auto name = input.name();
            const auto type = input.word();
            const auto group = input.word() & 0x7fff;
            std::span<const unsigned char> data;
            if (i >= questions) {
                const auto high = input.word();
                const auto low = input.word();
                const auto length = input.word();
                if (length > packet.size() - input.pos)
                    return {};
                data = packet.subspan(input.pos, length);
                input.pos += length;
                if (!high && !low)
                    continue;
            }
            if (group == 1 || (i < questions && group == 255))
                result.records.push_back({std::move(name), type, i < questions, data});
        }
    } catch (const Invalid&) {
        return {};
    }
    return result;
}
Bytes query(const std::string& host) {
    Packet p;
    p.data.resize(12);
    p.data[5] = 2;
    p.question(host, 1);
    p.question(host, 28);
    return p.data;
}
Bytes probe(const std::string& host, const std::vector<Address>& addresses) {
    Packet p;
    p.data.resize(12);
    p.data[5] = 1;
    p.data[9] = static_cast<unsigned char>(addresses.size());
    p.question(host, 255);
    p.addresses(host, addresses, false, false);
    return p.data;
}
Bytes announcement(const std::string& host, const std::vector<Address>& addresses,
                   std::uint16_t port, bool goodbye) {
    Packet p;
    p.data.resize(12);
    p.data[2] = 0x84;
    p.data[7] = static_cast<unsigned char>(addresses.size() + (port ? 3 : 0));
    p.addresses(host, addresses, goodbye, true);
    if (port) {
        const auto instance = host.substr(0, host.find('.')) + "." + std::string(service);
        Packet ptr, srv;
        ptr.name(instance);
        srv.word(0);
        srv.word(0);
        srv.word(port);
        srv.name(host);
        p.record(service, 12, ptr.data, goodbye, false);
        p.record(instance, 33, srv.data, goodbye);
        p.record(instance, 16, Bytes{3, 'v', '=', '4'}, goodbye);
    }
    return p.data;
}
} // namespace beam::lan::dns
