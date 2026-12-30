#include "android/session.hpp"
#include "beam/sync.hpp"
#include "transfer/sync.hpp"
#include <fstream>
#include <iostream>
#include <map>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using beam::android::Command;
using beam::android::Session;
void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}
template <typename Action> void rejects(Action action) {
    try {
        action();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("Invalid Android operation accepted");
}
struct Temporary {
    std::filesystem::path root;
    Temporary() {
        auto pattern = (std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                        "beam-android-XXXXXX")
                           .string();
        const auto created = mkdtemp(pattern.data());
        require(created != nullptr, "Cannot create Android fixture");
        root = created;
    }
    ~Temporary() { std::filesystem::remove_all(root); }
};
std::uint16_t port() {
    const auto fd = socket(AF_INET, SOCK_DGRAM, 0);
    require(fd >= 0, "Cannot create test socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto bound = bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    socklen_t length = sizeof(address);
    const auto named = getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
    close(fd);
    require(bound == 0 && named == 0, "Cannot reserve Android test port");
    return ntohs(address.sin_port);
}
std::vector<std::string> await(Session& session, int direction, int kind) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto events = session.call(Command::events, {});
        require(events.size() % 11 == 0, "Malformed Android event rows");
        for (std::size_t i = 0; i < events.size(); i += 11) {
            if (events[i] == std::to_string(direction) && events[i + 1] == std::to_string(kind))
                return {events.begin() + static_cast<std::ptrdiff_t>(i),
                        events.begin() + static_cast<std::ptrdiff_t>(i + 11)};
            if (events[i + 1] == "3")
                throw std::runtime_error(events[i + 2]);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("Android session event timed out");
}
void idle(Session& session) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (session.call(Command::busy, {}) != std::vector<std::string>{"0", "0", "0"}) {
        require(std::chrono::steady_clock::now() < deadline, "Android worker did not stop");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
std::string read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
class FolderTarget final : public beam::SyncDestination {
    using Digest = decltype(beam::SyncEntry::digest);

  public:
    std::string authorized;
    std::map<std::string, Digest> baseline;
    std::map<std::string, Digest> hashes;
    std::map<std::string, std::string> files;
    bool collision_on_publish{};
    std::string interrupt_path;
    void begin(std::string_view name, std::string_view peer, bool, std::stop_token) override {
        if (name != "vault" || peer != authorized)
            throw beam::TransferError(beam::TransferErrorCode::rejected, "Unknown target");
    }
    void validate_path(std::string_view path) override {
        require(beam::sync::valid_path(path), "Invalid folder path");
    }
    beam::SyncAction inspect(const beam::SyncEntry& entry, bool preview) override {
        using beam::SyncAction;
        const auto current = hashes.find(entry.path);
        const auto previous = baseline.find(entry.path);
        if (current != hashes.end() && current->second == entry.digest) {
            if (!preview)
                baseline[entry.path] = entry.digest;
            return SyncAction::unchanged;
        }
        if (current == hashes.end() && previous == baseline.end())
            return SyncAction::create;
        if (current != hashes.end() && previous != baseline.end() &&
            current->second == previous->second)
            return SyncAction::update;
        return SyncAction::conflict;
    }
    bool publish(const beam::SyncEntry& entry, beam::SyncAction,
                 const std::filesystem::path& verified, std::stop_token) override {
        if (entry.path == interrupt_path)
            throw beam::TransferError(beam::TransferErrorCode::cancelled, "Interrupted test run");
        if (collision_on_publish)
            return false;
        files[entry.path] = read(verified);
        hashes[entry.path] = entry.digest;
        baseline[entry.path] = entry.digest;
        return true;
    }
};

void folder_tests() {
    using beam::sync::glob_matches;
    using beam::sync::valid_path;
    require(glob_matches("**/*.md", "note.md") && glob_matches("**/*.md", "docs/é/note.md") &&
                !glob_matches("*.md", "docs/note.md") && glob_matches("docs/", "docs") &&
                glob_matches("docs/", "docs/notes/a.md") && !glob_matches("docs/", "docsa.md"),
            "Invalid folder glob matching");
    require(valid_path("nested/空间/é.md") && !valid_path("../escape") &&
                !valid_path("/absolute") && !valid_path("dir//filename") &&
                !valid_path("space/dir/..") && !valid_path("dir/.beam-sync-file"),
            "Invalid folder path checking");

    const Temporary fixture;
    const auto udp = port();
    const auto destination = std::make_shared<FolderTarget>();
    const auto receiver_state = fixture.root / "phone";
    const auto sender_state = fixture.root / "mac";
    Session phone(receiver_state, udp, std::chrono::seconds(4), destination), mac(sender_state);
    const auto phone_id = phone.call(Command::identity, {});
    const auto mac_id = mac.call(Command::identity, {});
    destination->authorized = mac_id[0];
    const auto phone_cert = fixture.root / "phone.pem", mac_cert = fixture.root / "mac.pem";
    std::ofstream(phone_cert) << phone_id[2];
    std::ofstream(mac_cert) << mac_id[2];
    mac.call(Command::pair,
             {"phone", phone_cert.string(), phone_id[0], "127.0.0.1:" + std::to_string(udp)});
    phone.call(Command::pair, {"mac", mac_cert.string(), mac_id[0], ""});
    const auto source = fixture.root / "Test Vault";
    const auto inbox = fixture.root / "inbox";
    const auto staging = fixture.root / "sync-incoming";
    std::filesystem::create_directories(source / ".git");
    std::filesystem::create_directories(source / "nested" / ".git");
    std::filesystem::create_directories(source / ".obsidian");
    std::filesystem::create_directory(inbox);
    std::filesystem::create_directory(staging);
    std::ofstream(source / "root.md") << "hello";
    std::ofstream(source / "nested" / "note.md") << "nested";
    std::ofstream(source / ".git" / "metadata.md") << "root repository metadata";
    std::ofstream(source / "nested" / ".git" / "metadata.md") << "nested repository metadata";
    std::ofstream(source / ".obsidian" / "settings.md") << "excluded";
    std::ofstream(source / "attachment.pdf") << "not on allowlist";
    std::filesystem::create_symlink(source / "root.md", source / "link.md");
    const beam::SyncProfile profile{source, "phone", "vault", {"**/*.md"}, {".obsidian/"}};
    {
        beam::IdentityStore store(sender_state);
        store.save_sync_profile("notes", profile);
        const auto saved = store.sync_profile("notes");
        require(store.sync_profiles() == std::vector<std::string>{"notes"} &&
                    saved.source == source && saved.include == profile.include &&
                    saved.exclude == profile.exclude,
                "Shared folder profile did not round-trip");
    }
    const auto transfer = [&](bool preview) {
        phone.call(Command::receive, {inbox.string()});
        await(phone, 1, 0);
        beam::TransferOptions options;
        options.timeout = std::chrono::seconds(4);
        const auto result = beam::run_sync(sender_state, profile, preview, options);
        require(await(phone, 1, 2)[9] == "folder", "Receive did not report folder completion");
        phone.call(Command::stop, {});
        idle(phone);
        phone.call(Command::events, {});
        require(std::filesystem::is_empty(staging), "Folder staging was not cleaned");
        return result;
    };
    const auto preview = transfer(true);
    require(preview.created == 2 && preview.bytes == 0 && destination->files.empty(),
            "Preview wrote files or ignored incorrect paths");
    require(transfer(false).created == 2 && destination->files.at("nested/note.md") == "nested" &&
                destination->files.at("root.md") == "hello",
            "First folder sync lost content or hierarchy");
    const auto unchanged = transfer(false);
    require(unchanged.unchanged == 2 && unchanged.bytes == 0, "Identical files were resent");
    std::ofstream(source / "root.md") << "updated";
    const auto update = transfer(false);
    require(update.updated == 1 && update.bytes == 7 &&
                destination->files.at("root.md") == "updated",
            "Changed file was not incrementally updated");
    destination->hashes["nested/note.md"] = {};
    destination->files["nested/note.md"] = "Android edit";
    std::filesystem::remove(source / "root.md");
    std::ofstream(source / "new.md") << "new";
    destination->collision_on_publish = true;
    const auto raced = transfer(false);
    require(raced.conflicts == 2 && !destination->files.contains("new.md"),
            "A conflict during publication was treated as success");
    destination->collision_on_publish = false;
    const auto retry = transfer(false);
    require(retry.created == 1 && retry.conflicts == 1 &&
                destination->files.at("nested/note.md") == "Android edit" &&
                destination->files.at("root.md") == "updated",
            "Folder retry lost an Android edit or removed a file");
    destination->hashes.erase("new.md");
    destination->files.erase("new.md");
    require(transfer(false).conflicts == 2 && !destination->files.contains("new.md"),
            "Locally deleted file was recreated");

    std::ofstream(source / "a-first.md") << "this file finishes";
    std::ofstream(source / "b-interrupted.md") << "this file needs retry";
    destination->interrupt_path = "b-interrupted.md";
    phone.call(Command::receive, {inbox.string()});
    await(phone, 1, 0);
    rejects([&] { beam::run_sync(sender_state, profile, false, {}); });
    phone.call(Command::stop, {});
    idle(phone);
    phone.call(Command::events, {});
    require(destination->files.contains("a-first.md") &&
                !destination->files.contains("b-interrupted.md") &&
                std::filesystem::is_empty(staging),
            "Interrupted sync lost verified work or retained staging");
    destination->interrupt_path.clear();
    const auto resumed = transfer(false);
    require(resumed.created == 1 && resumed.unchanged == 1 &&
                destination->files.at("b-interrupted.md") == "this file needs retry",
            "Re-running after interruption resent already-verified files");

    phone.call(Command::receive, {inbox.string()});
    await(phone, 1, 0);
    auto wrong_target = profile;
    wrong_target.target = "other";
    rejects([&] { beam::run_sync(sender_state, wrong_target, false, {}); });
    phone.call(Command::stop, {});
    idle(phone);
    phone.call(Command::events, {});
    phone.call(Command::receive, {inbox.string()});
    await(phone, 1, 0);
    mac.call(Command::send, {"phone", "text", "", "legacy transfer"});
    const auto legacy = await(phone, 1, 2);
    require(legacy[9] == "2" && legacy[10] == "legacy transfer",
            "The dual-protocol listener lost v4 compatibility");
    await(mac, 0, 2);
}
void tests() {
    Temporary fixture;
    const auto receiver_port = port();
    Session android(fixture.root / "android", receiver_port), desktop(fixture.root / "desktop");
    // Removed command IDs stay invalid; later JNI commands keep their values.
    static_assert(static_cast<int>(Command::pairing_approve) == 15);
    static_assert(static_cast<int>(Command::pairing_cancel) == 18);
    static_assert(static_cast<int>(Command::import_devices) == 25);
    const auto names = android.call(Command::hostnames, {});
    android.call(Command::set_hostname_alias, {"Pixel.local"});
    require(android.call(Command::hostnames, {}) ==
                std::vector<std::string>{names.at(0), "pixel.local"},
            "Android alias update");
    rejects([&] { android.call(Command::set_hostname_alias, {"bad.domain"}); });
    rejects([&] { android.call(static_cast<Command>(14), {}); });
    rejects([&] { android.call(static_cast<Command>(17), {}); });
    const auto phone = android.call(Command::identity, {}),
               laptop = desktop.call(Command::identity, {});
    const auto phone_cert = fixture.root / "phone.pem", laptop_cert = fixture.root / "laptop.pem";
    std::ofstream(phone_cert) << phone[2];
    std::ofstream(laptop_cert) << laptop[2];
    rejects([&] { android.call(Command::pair, {"laptop", laptop_cert.string(), phone[0], ""}); });
    rejects(
        [&] { android.call(Command::pair, {"bad/name", laptop_cert.string(), laptop[0], ""}); });
    android.call(Command::pair, {"laptop", laptop_cert.string(), laptop[0], "127.0.0.1:4269"});
    desktop.call(Command::pair, {"phone", phone_cert.string(), phone[0],
                                 "127.0.0.1:" + std::to_string(receiver_port)});
    require(android.call(Command::peers, {})[2] == laptop[0], "Android trust not retained");
    const auto backup = android.call(Command::export_devices, {})[0];
    require(android.call(Command::preview_devices, {backup})[2] == "1",
            "Android backup preview failed");
    android.call(Command::edit_device,
                 {"laptop", "work-mac", "[::1]:5000", "100.64.0.1:5000", "", "", laptop[0]});
    require(android.call(Command::device_details, {})[0] == "work-mac", "Android rename failed");
    rejects([&] { android.call(Command::import_devices, {backup}); });
    android.call(Command::unpair, {"work-mac"});
    require(android.call(Command::import_devices, {backup})[1] == "1",
            "Android backup restore failed");
    rejects([&] { android.call(Command::send, {"laptop", "unknown", "", ""}); });
    rejects([&] { android.call(Command::send, {"laptop", "text", "", std::string(65537, 'a')}); });
    rejects([&] { android.call(Command::send, {"laptop", "text", "", std::string("a\0b", 3)}); });
    rejects([&] { android.call(Command::identity, {"extra"}); });
    rejects([&] { android.call(static_cast<Command>(99), {}); });
    rejects([&] { android.call(Command::send, {"laptop", "url", "", "file:///private"}); });
    const auto output = fixture.root / "received";
    std::filesystem::create_directory(output);
    for (const auto& kind : {"text", "file"}) {
        const std::string content =
            kind == std::string("url") ? "https://example.com/a%20b" : "hello 🌍\n世界";
        const auto source = fixture.root / "source.txt";
        std::ofstream(source) << content;
        android.call(Command::receive, {output.string()});
        await(android, 1, 0);
        rejects([&] { android.call(Command::endpoint, {"laptop", "127.0.0.1:4269"}); });
        desktop.call(Command::send,
                     {"phone", kind, kind == std::string("file") ? source.string() : "",
                      kind == std::string("file") ? "" : content});
        const auto event = await(android, 1, 2);
        await(desktop, 0, 2);
        require((kind == std::string("file") ? read(output / event[3]) : event[10]) == content,
                "Android received bytes changed");
        android.call(Command::stop, {});
        idle(android);
        idle(desktop);
        android.call(Command::events, {});
    }
    android.call(Command::receive, {output.string()});
    await(android, 1, 0);
    rejects([&] { android.call(Command::unpair, {"missing"}); });
    require(android.call(Command::busy, {})[1] == "1", "invalid unpair stopped reception");
    android.call(Command::unpair, {"laptop"});
    require(android.call(Command::busy, {}) == std::vector<std::string>{"0", "0", "0"},
            "Android unpair retained a worker using revoked trust");
    require(android.call(Command::peers, {}).empty(), "Android revocation failed");
    Session reopened(fixture.root / "android");
    require(reopened.call(Command::identity, {}) == phone,
            "Android identity changed after restart");
}
} // namespace
int main() {
    try {
        tests();
        folder_tests();
        std::cout << "Android session tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
