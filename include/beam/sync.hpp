#pragma once
#include "beam/transfer.hpp"
#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace beam {
struct SyncProfile {
    std::filesystem::path source;
    std::string peer, target;
    std::vector<std::string> include, exclude;
};
enum class SyncAction : std::uint8_t { create = 1, update, unchanged, conflict };
struct SyncEntry {
    std::string path;
    std::uint64_t size{};
    std::array<std::byte, 32> digest{};
};
struct SyncResult {
    std::size_t created{}, updated{}, unchanged{}, conflicts{};
    std::uint64_t bytes{};
    std::vector<std::string> conflict_paths;
};
std::string sync_summary(const SyncResult& result, bool preview);

class SyncDestination {
  public:
    virtual ~SyncDestination() = default;
    virtual void begin(std::string_view target, std::string_view fingerprint, bool preview,
                       std::stop_token stop) = 0;
    // Called for every manifest path before inspecting or publishing any file.
    virtual void validate_path(std::string_view path) = 0;
    virtual SyncAction inspect(const SyncEntry& file, bool preview) = 0;
    // Return conflict if the destination changed after inspection.
    virtual bool publish(const SyncEntry& file, SyncAction action,
                         const std::filesystem::path& verified_file, std::stop_token stop) = 0;
};

SyncResult run_sync(const std::filesystem::path& state, const SyncProfile& profile, bool preview,
                    TransferOptions options);
} // namespace beam
