#pragma once
#include "beam/sync.hpp"

namespace beam::transport {
class Connection;
}
namespace beam::sync {
bool valid_path(std::string_view path);
bool glob_matches(std::string_view pattern, std::string_view path);
SyncResult receive(transport::Connection& connection, const std::filesystem::path& staging,
                   SyncDestination& destination, const TransferOptions& options, bool& preview);
} // namespace beam::sync
