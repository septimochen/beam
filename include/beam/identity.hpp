#pragma once

#include "beam/sync.hpp"
#include "beam/transfer.hpp"
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace beam {
struct Hostnames {
    std::string generated, alias;
    bool operator==(const Hostnames&) const = default;
};
struct DeviceIdentity {
    std::string fingerprint;
    std::string tls_name;
    std::string certificate_pem;
};
struct TrustedPeer {
    std::string name;
    std::string endpoint;
    DeviceIdentity identity;
    std::string fallback_endpoint{};
};
struct PeerEdit {
    std::optional<std::string> name, endpoint, fallback_endpoint;
    std::string certificate_pem, verified_fingerprint, expected_fingerprint;
};
struct DeviceBackup {
    std::string source_fingerprint;
    std::vector<TrustedPeer> peers;
    std::size_t added{}, existing{};
};
inline constexpr std::size_t max_device_backup_size = 2 * 1024 * 1024;
// Public certificates only. Export creates a new file and never overwrites one.
[[nodiscard]] std::string read_device_backup(const std::filesystem::path& path);
void write_device_backup(const std::filesystem::path& path, const std::string& contents);
[[nodiscard]] std::filesystem::path default_state_directory();
[[nodiscard]] bool is_peer_name(std::string_view name) noexcept;
// The private store is locked for this object's lifetime. Pairing requires the
// full SHA-256 certificate fingerprint verified through an independent channel.
class IdentityStore {
    struct Impl;
    std::unique_ptr<Impl> implementation;

  public:
    explicit IdentityStore(const std::filesystem::path& directory, bool create = false);
    ~IdentityStore();
    IdentityStore(const IdentityStore&) = delete;
    IdentityStore& operator=(const IdentityStore&) = delete;
    DeviceIdentity initialize();
    [[nodiscard]] Hostnames hostnames();
    // Read the atomically published snapshot without taking the writer lock on a worker.
    [[nodiscard]] static Hostnames read_hostnames(const std::filesystem::path& directory);
    void set_hostname_alias(const std::string& alias);
    [[nodiscard]] DeviceIdentity identity() const;
    TrustedPeer pair(const std::string& name, const std::filesystem::path& certificate,
                     const std::string& verified_fingerprint, const std::string& endpoint = {});
    // Network pairing calls these only after authenticated certificate exchange,
    // private-key proof, and reciprocal approval. Journals never grant trust.
    static DeviceIdentity validate_public_certificate(const std::string& pem);
    [[nodiscard]] Credentials pairing_credentials(const DeviceIdentity& candidate) const;
    void prepare_pairing(const TrustedPeer& candidate);
    TrustedPeer commit_pairing();
    void finish_pairing();
    [[nodiscard]] bool has_incomplete_pairing() const;
    void forget_incomplete_pairing();
    [[nodiscard]] std::vector<TrustedPeer> peers() const;
    [[nodiscard]] TrustedPeer peer(const std::string& name) const;
    void unpair(const std::string& name);
    void set_endpoint(const std::string& name, const std::string& endpoint);
    // An empty string explicitly removes the optional fallback endpoint.
    void set_fallback_endpoint(const std::string& name, const std::string& endpoint);
    TrustedPeer edit_peer(const std::string& name, const PeerEdit& edit);
    [[nodiscard]] std::string export_devices() const;
    [[nodiscard]] DeviceBackup preview_import(const std::string& contents) const;
    DeviceBackup import_devices(const std::string& contents);
    // Empty name authorizes all currently paired peers (receiver); a sender
    // authorizes exactly one peer. An empty trust set always fails closed.
    [[nodiscard]] Credentials credentials(const std::string& name = {}) const;
    void save_sync_profile(const std::string& name, const SyncProfile& profile);
    [[nodiscard]] SyncProfile sync_profile(const std::string& name) const;
    [[nodiscard]] std::vector<std::string> sync_profiles() const;
};
} // namespace beam
