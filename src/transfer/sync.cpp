#include "sync.hpp"
#include "beam/identity.hpp"
#include "beam/routing.hpp"
#include "files.hpp"
#include "protocol/codec.hpp"
#include "transport/transport.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace beam {
namespace {
constexpr std::size_t max_entries = 50000, max_manifest = 16 * 1024 * 1024, max_path = 1024;
constexpr std::uint64_t max_file = 4ULL * 1024 * 1024 * 1024;
constexpr unsigned ready = 1, file_done = 2;
using transport::Stream;

[[noreturn]] void invalid(const char* message) {
    throw TransferError(TransferErrorCode::protocol, message);
}
[[noreturn]] void io_error(const char* message) {
    throw TransferError(TransferErrorCode::io, std::string(message) + ": " + std::strerror(errno));
}
std::vector<std::string_view> components(std::string_view path) {
    std::vector<std::string_view> result;
    for (;;) {
        const auto separator = path.find('/');
        result.push_back(path.substr(0, separator));
        if (separator == std::string_view::npos)
            return result;
        path.remove_prefix(separator + 1);
    }
}
bool matches(const std::vector<std::string>& patterns, std::string_view path) {
    return std::any_of(patterns.begin(), patterns.end(),
                       [&](const auto& pattern) { return sync::glob_matches(pattern, path); });
}
class Directory {
  public:
    int fd;
    Directory(int parent, const char* name)
        : fd(openat(parent, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY)) {
        if (fd < 0)
            io_error("open source directory");
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    ~Directory() { close(fd); }
};
using Buffer = std::array<std::byte, 65536>;
SyncEntry fingerprint(transfer::Source& file, std::string path, const TransferOptions& options) {
    if (file.size > max_file)
        throw TransferError(TransferErrorCode::size, "Folder sync supports files up to 4 GiB");
    transfer::Hash sha;
    Buffer buffer{};
    std::uint64_t total = 0;
    for (;;) {
        transport::check_cancel(options);
        const auto count = file.read(buffer);
        if (!count)
            break;
        total += count;
        if (total > file.size)
            throw TransferError(TransferErrorCode::source_changed, "Source grew during scan");
        sha.update(std::span{buffer}.first(count));
    }
    if (total != file.size)
        throw TransferError(TransferErrorCode::source_changed, "Source shrank during scan");
    return {std::move(path), total, sha.finish()};
}
void account(std::size_t count, std::size_t& bytes, const SyncEntry& entry) {
    bytes += entry.path.size() + 48;
    if (count > max_entries || bytes > max_manifest)
        throw TransferError(TransferErrorCode::size, "Folder sync manifest exceeds its size limit");
}
void scan(const Directory& directory, const std::string& prefix, const SyncProfile& profile,
          std::vector<SyncEntry>& entries, std::size_t& bytes, const TransferOptions& options) {
    const int descriptor = dup(directory.fd);
    if (descriptor < 0)
        io_error("retain source directory");
    std::unique_ptr<DIR, decltype(&closedir)> names(fdopendir(descriptor), closedir);
    if (!names) {
        close(descriptor);
        io_error("scan source directory");
    }
    for (;;) {
        transport::check_cancel(options);
        errno = 0;
        const auto* item = readdir(names.get());
        if (!item) {
            if (errno)
                io_error("read source directory");
            return;
        }
        const std::string name(item->d_name);
        if (name == "." || name == "..")
            continue;
        const auto path = prefix + name;
        if (matches(profile.exclude, path))
            continue;
        struct stat status{};
        if (fstatat(directory.fd, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0)
            io_error("inspect source entry");
        if (S_ISDIR(status.st_mode)) {
            if (name == ".git")
                continue;
            if (!sync::valid_path(path))
                throw std::invalid_argument("Unsupported source folder name: " + path);
            scan(Directory(directory.fd, name.c_str()), path + "/", profile, entries, bytes,
                 options);
        } else if (S_ISREG(status.st_mode) &&
                   (profile.include.empty() || matches(profile.include, path))) {
            if (!sync::valid_path(path))
                throw std::invalid_argument("Unsupported source filename: " + path);
            if (options.on_progress)
                options.on_progress({TransferStage::hashing, path, 0, 0});
            transfer::Source file(directory.fd, name);
            entries.push_back(fingerprint(file, path, options));
            account(entries.size(), bytes, entries.back());
        }
    }
}
void write_number(Stream& stream, std::uint64_t value) { stream.send(protocol::encode_id(value)); }
std::uint64_t read_number(Stream& stream) {
    std::array<std::byte, 8> bytes{};
    transport::read_exact(stream, bytes);
    return protocol::decode_id(bytes);
}
void write_byte(Stream& stream, unsigned value) {
    const std::array bytes{static_cast<std::byte>(value)};
    stream.send(bytes);
}
unsigned read_byte(Stream& stream) {
    std::array<std::byte, 1> bytes{};
    transport::read_exact(stream, bytes);
    return std::to_integer<unsigned>(bytes.front());
}
void write_text(Stream& stream, std::string_view value) {
    write_number(stream, value.size());
    stream.send(std::as_bytes(std::span{value.data(), value.size()}));
}
std::string read_text(Stream& stream, std::size_t limit) {
    const auto count = read_number(stream);
    if (!count || count > limit)
        invalid("Invalid folder sync field length");
    std::string value(static_cast<std::size_t>(count), '\0');
    transport::read_exact(stream, std::as_writable_bytes(std::span{value.data(), value.size()}));
    return value;
}
void expect_eof(Stream& stream) {
    std::array<std::byte, 1> bytes{};
    if (stream.read(bytes) != 0)
        invalid("Unexpected data at the end of folder sync");
}
void payload_progress(const TransferOptions& options, const SyncEntry& entry, std::uint64_t bytes,
                      std::chrono::steady_clock::time_point start) {
    transport::check_cancel(options);
    if (options.on_progress) {
        const auto seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        options.on_progress({TransferStage::transferring, entry.path, bytes, entry.size,
                             seconds > 0 ? static_cast<double>(bytes) / seconds : 0});
    }
}
void send_file(Stream& stream, int directory, const SyncEntry& entry, std::string_view path,
               const TransferOptions& options) {
    const auto separator = path.find('/');
    if (separator != std::string_view::npos) {
        const auto name = std::string(path.substr(0, separator));
        send_file(stream, Directory(directory, name.c_str()).fd, entry, path.substr(separator + 1),
                  options);
        return;
    }
    transfer::Source file(directory, std::string(path));
    if (file.size != entry.size)
        throw TransferError(TransferErrorCode::source_changed, "File changed after scan");
    Buffer buffer{};
    transfer::Hash sha;
    const auto start = std::chrono::steady_clock::now();
    std::uint64_t total = 0;
    payload_progress(options, entry, total, start);
    while (const auto count = file.read(buffer)) {
        if (count > entry.size - total)
            throw TransferError(TransferErrorCode::source_changed, "Source grew after scan");
        const auto chunk = std::span{buffer}.first(count);
        sha.update(chunk);
        stream.send(chunk);
        total += count;
        payload_progress(options, entry, total, start);
    }
    if (total != entry.size || sha.finish() != entry.digest)
        throw TransferError(TransferErrorCode::source_changed, "File changed after scan");
    write_byte(stream, file_done);
}
bool receive_file(Stream& stream, const std::filesystem::path& staging, const SyncEntry& entry,
                  SyncDestination& destination, SyncAction action, const TransferOptions& options) {
    const auto name = "sync-" + std::to_string(transfer::random_id());
    const auto path = staging / name;
    struct Cleanup {
        const std::filesystem::path& path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    } cleanup{path};
    transfer::Destination file(staging, name);
    Buffer buffer{};
    transfer::Hash sha;
    const auto start = std::chrono::steady_clock::now();
    std::uint64_t total = 0;
    payload_progress(options, entry, total, start);
    while (total < entry.size) {
        auto chunk = std::span{buffer}.first(
            static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), entry.size - total)));
        transport::read_exact(stream, chunk);
        sha.update(chunk);
        file.write(chunk);
        total += chunk.size();
        payload_progress(options, entry, total, start);
    }
    if (read_byte(stream) != file_done)
        invalid("Missing folder file completion marker");
    if (sha.finish() != entry.digest)
        throw TransferError(TransferErrorCode::integrity, "Folder file SHA-256 mismatch");
    if (options.on_progress)
        options.on_progress({TransferStage::verifying, entry.path, total, entry.size});
    transport::check_cancel(options);
    file.commit();
    return destination.publish(entry, action, path, options.stop_token);
}
bool needs_payload(SyncAction action) {
    return action == SyncAction::create || action == SyncAction::update;
}
SyncAction read_action(Stream& stream) {
    const auto value = read_byte(stream);
    if (value < static_cast<unsigned>(SyncAction::create) ||
        value > static_cast<unsigned>(SyncAction::conflict))
        invalid("Invalid folder sync action");
    return static_cast<SyncAction>(value);
}
void record(SyncResult& result, const SyncEntry& entry, SyncAction action) {
    switch (action) {
    case SyncAction::create:
        ++result.created;
        break;
    case SyncAction::update:
        ++result.updated;
        break;
    case SyncAction::unchanged:
        ++result.unchanged;
        break;
    case SyncAction::conflict:
        ++result.conflicts;
        if (result.conflict_paths.size() < 100)
            result.conflict_paths.push_back(entry.path);
        break;
    }
}
} // namespace

bool sync::valid_path(std::string_view path) {
    if (path.empty() || path.size() > max_path ||
        path.find_first_of("\\:*?\"<>|\t\r\n") != path.npos)
        return false;
    try {
        validate_content(ContentKind::text, path);
    } catch (const std::invalid_argument&) {
        return false;
    }
    const auto parts = components(path);
    return parts.size() <= 64 && std::all_of(parts.begin(), parts.end(), [](auto name) {
               return !name.empty() && name.size() <= 255 && name != "." && name != ".." &&
                      name.back() != '.' && name.back() != ' ' && !name.starts_with(".beam-sync-");
           });
}

bool sync::glob_matches(std::string_view pattern, std::string_view path) {
    std::string expanded(pattern);
    if (expanded.ends_with('/'))
        expanded += "**";
    const auto glob = components(expanded);
    const auto names = components(path);
    std::vector<bool> match(names.size() + 1);
    match[0] = true;
    for (auto segment : glob) {
        if (segment == "**") {
            for (std::size_t index = 1; index < match.size(); ++index)
                match[index] = match[index] || match[index - 1];
        } else {
            const std::string part(segment);
            for (auto index = names.size(); index > 0; --index)
                match[index] =
                    match[index - 1] &&
                    fnmatch(part.c_str(), std::string(names[index - 1]).c_str(), FNM_NOESCAPE) == 0;
            match[0] = false;
        }
    }
    return match.back();
}

std::string sync_summary(const SyncResult& result, bool preview) {
    auto text = std::string(preview ? "Preview: " : "Folder sync: ") +
                std::to_string(result.created) + " new, " + std::to_string(result.updated) +
                " updated, " + std::to_string(result.unchanged) + " unchanged, " +
                std::to_string(result.conflicts) + " conflicts";
    for (const auto& path : result.conflict_paths)
        text += "\n" + path;
    if (result.conflicts > result.conflict_paths.size())
        text += "\nAdditional conflicts omitted";
    return text;
}

SyncResult run_sync(const std::filesystem::path& state, const SyncProfile& profile, bool preview,
                    TransferOptions options) {
    if (!profile.source.is_absolute() || !is_peer_name(profile.peer) ||
        !is_peer_name(profile.target))
        throw std::invalid_argument("Choose an absolute source folder, paired peer and target");
    TrustedPeer peer;
    {
        const IdentityStore store(state);
        peer = store.peer(profile.peer);
        options.credentials = store.credentials(profile.peer);
    }
    const auto endpoints = peer_endpoints(peer);
    if (endpoints.empty())
        throw std::invalid_argument("Peer has no saved endpoint");
    options.fallback_endpoints.assign(endpoints.begin() + 1, endpoints.end());
    if (endpoints.size() > 1)
        options.connect_timeout = std::min(options.timeout, std::chrono::milliseconds(3000));

    const auto root = profile.source.lexically_normal();
    auto directory = std::make_unique<Directory>(AT_FDCWD, "/");
    for (const auto& component : root.relative_path()) {
        if (!component.empty())
            directory = std::make_unique<Directory>(directory->fd, component.c_str());
    }
    std::vector<SyncEntry> entries;
    std::size_t bytes = 0;
    scan(*directory, "", profile, entries, bytes, options);
    std::sort(entries.begin(), entries.end(),
              [](const auto& left, const auto& right) { return left.path < right.path; });
    if (options.on_progress)
        options.on_progress({TransferStage::connecting, profile.target, 0, 0});
    auto connection = transport::connect_routed(endpoints.front(), peer.identity.tls_name, options,
                                                transport::Protocol::folder);
    std::unique_ptr<Stream> stream;
    bool accepted = false;
    try {
        stream = connection->open(false);
        write_byte(*stream, preview ? 1U : 0U);
        write_text(*stream, profile.target);
        if (read_byte(*stream) != ready)
            invalid("Folder destination did not accept the request");
        accepted = true;
        write_number(*stream, entries.size());
        for (const auto& entry : entries) {
            write_text(*stream, entry.path);
            write_number(*stream, entry.size);
            stream->send(entry.digest);
        }
        SyncResult result;
        for (const auto& entry : entries) {
            auto action = read_action(*stream);
            if (!preview && needs_payload(action)) {
                send_file(*stream, directory->fd, entry, entry.path, options);
                result.bytes += entry.size;
                const auto applied = read_action(*stream);
                if (applied != action && applied != SyncAction::conflict)
                    invalid("Invalid folder sync publication result");
                action = applied;
            }
            record(result, entry, action);
        }
        stream->finish();
        expect_eof(*stream);
        return result;
    } catch (const TransferError& error) {
        connection->abort(error.code);
        if (!accepted && error.remote && error.code == TransferErrorCode::rejected)
            throw TransferError(error.code,
                                "Android rejected the folder request. Check the destination name, "
                                "authorized device and folder access in Beam settings.",
                                true);
        throw;
    } catch (...) {
        connection->abort(TransferErrorCode::io);
        throw;
    }
}

SyncResult sync::receive(transport::Connection& connection, const std::filesystem::path& staging,
                         SyncDestination& destination, const TransferOptions& options,
                         bool& preview) {
    std::unique_ptr<Stream> stream;
    try {
        stream = connection.accept(false);
        const auto mode = read_byte(*stream);
        const auto target = read_text(*stream, 63);
        if (mode > 1 || !is_peer_name(target))
            invalid("Invalid folder sync request");
        const auto fingerprint = connection.peer_fingerprint();
        if (fingerprint.empty())
            throw TransferError(TransferErrorCode::rejected, "Folder sync requires pairing");
        preview = mode == 1;
        destination.begin(target, fingerprint, preview, options.stop_token);
        write_byte(*stream, ready);
        const auto count = read_number(*stream);
        if (count > max_entries)
            invalid("Folder sync manifest has too many entries");
        std::vector<SyncEntry> entries;
        entries.reserve(static_cast<std::size_t>(count));
        std::set<std::string> paths;
        std::size_t bytes = 0;
        for (std::uint64_t index = 0; index < count; ++index) {
            SyncEntry entry;
            entry.path = read_text(*stream, max_path);
            entry.size = read_number(*stream);
            transport::read_exact(*stream, entry.digest);
            if (!valid_path(entry.path) || entry.size > max_file ||
                !paths.insert(entry.path).second)
                invalid("Invalid or duplicate folder sync path or size");
            account(entries.size() + 1, bytes, entry);
            entries.push_back(std::move(entry));
        }
        for (const auto& entry : entries) {
            transport::check_cancel(options);
            for (auto slash = entry.path.find('/'); slash != entry.path.npos;
                 slash = entry.path.find('/', slash + 1)) {
                if (paths.contains(entry.path.substr(0, slash)))
                    invalid("Folder sync file is also a directory");
            }
            destination.validate_path(entry.path);
        }
        SyncResult result;
        for (const auto& entry : entries) {
            transport::check_cancel(options);
            auto action = destination.inspect(entry, preview);
            write_byte(*stream, static_cast<unsigned>(action));
            if (!preview && needs_payload(action)) {
                if (!receive_file(*stream, staging, entry, destination, action, options))
                    action = SyncAction::conflict;
                result.bytes += entry.size;
                write_byte(*stream, static_cast<unsigned>(action));
            }
            record(result, entry, action);
        }
        expect_eof(*stream);
        stream->finish();
        return result;
    } catch (const TransferError& error) {
        connection.abort(error.code);
        throw;
    } catch (...) {
        connection.abort(TransferErrorCode::io);
        throw;
    }
}
} // namespace beam
