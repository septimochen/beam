#include "beam/identity.hpp"
#include "beam/routing.hpp"
#include "beam/sync.hpp"
#include "transfer/storage.hpp"
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <iomanip>
#include <set>
#include <sstream>
#include <sys/file.h> // NOLINT(misc-include-cleaner): declares flock on macOS and Linux.
#include <sys/stat.h>
#include <unistd.h>

namespace beam {
namespace {
constexpr std::size_t max_certificate = 16384;
constexpr std::size_t max_peers = 128;
struct File {
    int descriptor;
    explicit File(int fd, const std::string& context = "open identity store") : descriptor(fd) {
        if (fd < 0)
            throw std::runtime_error(context + ": " + std::strerror(errno));
    }
    ~File() { ::close(descriptor); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};
using Certificate = std::unique_ptr<X509, decltype(&X509_free)>;
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;
void checked(bool success, const char* message) {
    if (!success)
        throw std::runtime_error(message);
}
std::string hex(const unsigned char* bytes, std::size_t count) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(count * 2);
    for (std::size_t i = 0; i < count; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}
std::string bio_text(BIO* bio) {
    char* data = nullptr;
    const auto size = BIO_get_mem_data(bio, &data);
    checked(size > 0 && data, "encode device identity failed");
    return {data, static_cast<std::size_t>(size)};
}
Certificate parse_certificate(const std::string& pem) {
    if (pem.empty() || pem.size() > max_certificate)
        throw std::runtime_error("invalid or oversized device certificate");
    Bio input(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    checked(input != nullptr, "allocate certificate reader failed");
    Certificate certificate(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr), X509_free);
    checked(certificate != nullptr, "invalid device certificate");
    return certificate;
}
DeviceIdentity describe(X509* certificate, bool check_validity = true) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned size = 0;
    checked(X509_digest(certificate, EVP_sha256(), digest.data(), &size) == 1 && size == 32,
            "fingerprint device certificate failed");
    const auto* subject = X509_get_subject_name(certificate);
    const int index = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
    checked(index >= 0 && X509_NAME_get_index_by_NID(subject, NID_commonName, index) < 0,
            "device certificate must have one Beam identity name");
    const auto* common_name = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(subject, index));
    checked(common_name && ASN1_STRING_length(common_name) == 37,
            "device certificate must have a Beam identity name");
    const std::string name(reinterpret_cast<const char*>(ASN1_STRING_get0_data(common_name)), 37);
    checked(
        name.starts_with("beam-") &&
            std::all_of(name.begin() + 5, name.end(),
                        [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) &&
            X509_check_host(certificate, name.c_str(), name.size(),
                            X509_CHECK_FLAG_NEVER_CHECK_SUBJECT, nullptr) == 1,
        "device certificate has an invalid TLS identity name");
    checked(
        X509_check_ca(certificate) == 0 &&
            X509_check_purpose(certificate, X509_PURPOSE_SSL_CLIENT, 0) == 1 &&
            X509_check_purpose(certificate, X509_PURPOSE_SSL_SERVER, 0) == 1,
        "device certificate must support client and server authentication, without CA authority");
    Key key(X509_get_pubkey(certificate), EVP_PKEY_free);
    checked(key && EVP_PKEY_security_bits(key.get()) >= 128 &&
                X509_NAME_cmp(X509_get_subject_name(certificate),
                              X509_get_issuer_name(certificate)) == 0 &&
                X509_verify(certificate, key.get()) == 1,
            "device certificate must be self-signed");
    if (check_validity) {
        std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> now(
            ASN1_TIME_set(nullptr, std::time(nullptr)), ASN1_TIME_free);
        const auto begins =
            now ? ASN1_TIME_compare(X509_get0_notBefore(certificate), now.get()) : -2;
        checked(now && (begins == -1 || begins == 0) &&
                    ASN1_TIME_compare(X509_get0_notAfter(certificate), now.get()) > 0,
                "device certificate is not currently valid");
    }
    Bio output(BIO_new(BIO_s_mem()), BIO_free);
    checked(output && PEM_write_bio_X509(output.get(), certificate) == 1,
            "encode device certificate failed");
    return {hex(digest.data(), size), name, bio_text(output.get())};
}
void extension(X509* certificate, int nid, const std::string& value) {
    X509V3_CTX context{};
    X509V3_set_ctx(&context, certificate, certificate, nullptr, nullptr, 0);
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> ext(
        X509V3_EXT_conf_nid(nullptr, &context, nid, value.c_str()), X509_EXTENSION_free);
    checked(ext && X509_add_ext(certificate, ext.get(), -1) == 1,
            "add device certificate extension failed");
}
std::string generate_identity() {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
    checked(context && EVP_PKEY_keygen_init(context.get()) == 1 &&
                EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) == 1,
            "initialize device key generation failed");
    EVP_PKEY* generated = nullptr;
    checked(EVP_PKEY_keygen(context.get(), &generated) == 1, "generate device key failed");
    Key key(generated, EVP_PKEY_free);
    Certificate certificate(X509_new(), X509_free);
    std::array<unsigned char, 16> random{};
    checked(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1,
            "generate device identity name failed");
    const auto name = "beam-" + hex(random.data(), random.size());
    checked(certificate && X509_set_version(certificate.get(), 2) == 1 &&
                ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) == 1 &&
                X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -300) &&
                X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 10L * 365 * 24 * 60 * 60) &&
                X509_set_pubkey(certificate.get(), key.get()) == 1,
            "create device certificate failed");
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subject(X509_NAME_new(), X509_NAME_free);
    checked(subject != nullptr, "allocate certificate name failed");
    checked(X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC,
                                       reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1,
                                       0) == 1 &&
                X509_set_subject_name(certificate.get(), subject.get()) == 1 &&
                X509_set_issuer_name(certificate.get(), subject.get()) == 1,
            "set device certificate name failed");
    extension(certificate.get(), NID_basic_constraints, "critical,CA:FALSE");
    extension(certificate.get(), NID_key_usage, "critical,digitalSignature");
    extension(certificate.get(), NID_ext_key_usage, "serverAuth,clientAuth");
    extension(certificate.get(), NID_subject_alt_name, "DNS:" + name);
    checked(X509_sign(certificate.get(), key.get(), EVP_sha256()) > 0,
            "sign device certificate failed");
    Bio output(BIO_new(BIO_s_mem()), BIO_free);
    checked(output && PEM_write_bio_X509(output.get(), certificate.get()) == 1 &&
                PEM_write_bio_PrivateKey(output.get(), key.get(), nullptr, nullptr, 0, nullptr,
                                         nullptr) == 1,
            "encode device credentials failed");
    return bio_text(output.get());
}
void validate_file(int fd, bool private_file) {
    struct stat status{};
    checked(
        fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_nlink == 1 &&
            (!private_file || (status.st_uid == getuid() && (status.st_mode & 0777) == 0600)),
        "identity store files must be owned by you, regular, unlinked elsewhere, and mode 0600");
}
std::string read_file(int fd, bool private_file, std::size_t limit = max_certificate) {
    validate_file(fd, private_file);
    std::string text;
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto count = read(fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR)
            continue;
        checked(count >= 0, "read identity store file failed");
        if (!count)
            break;
        text.append(buffer.data(), static_cast<std::size_t>(count));
        checked(text.size() <= limit, "identity store file is too large");
    }
    return text;
}
void validate_endpoint(const std::string& text) {
    if (text.empty())
        return;
    static_cast<void>(transfer_endpoint(text));
}
bool fingerprint_valid(std::string_view value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}
std::string peer_record(const TrustedPeer& peer) {
    const auto result = "beam-peer-v3\n" + peer.endpoint + "\n" + peer.fallback_endpoint + "\n" +
                        peer.identity.certificate_pem;
    checked(result.size() <= max_certificate, "device record is too large");
    return result;
}
std::string backup_text(const DeviceBackup& backup) {
    std::string result = "beam-devices-backup-v2\n" + backup.source_fingerprint + "\n" +
                         std::to_string(backup.peers.size()) + "\n";
    for (const auto& peer : backup.peers)
        result += peer.name + "\n" + peer.endpoint + "\n" + peer.fallback_endpoint + "\n" +
                  peer.identity.fingerprint + "\n" +
                  std::to_string(peer.identity.certificate_pem.size()) + "\n" +
                  peer.identity.certificate_pem;
    checked(result.size() <= max_device_backup_size, "device backup exceeds 2 MiB");
    return result;
}
DeviceBackup parse_backup(const std::string& contents, bool check_validity = true) {
    checked(contents.size() <= max_device_backup_size && contents.find('\0') == std::string::npos,
            "invalid device backup size or NUL byte");
    std::string_view remaining(contents);
    const auto line = [&]() {
        const auto end = remaining.find('\n');
        checked(end != std::string_view::npos && end <= max_certificate, "invalid device backup");
        std::string value(remaining.substr(0, end));
        remaining.remove_prefix(end + 1);
        return value;
    };
    const auto count = [&](std::size_t maximum) {
        const auto value = line();
        std::size_t number = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
        checked(parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() &&
                    number <= maximum,
                "invalid device backup length");
        return number;
    };
    const auto version = line();
    checked(version == "beam-devices-backup-v1" || version == "beam-devices-backup-v2",
            "unsupported device backup version");
    DeviceBackup result;
    result.source_fingerprint = line();
    checked(fingerprint_valid(result.source_fingerprint), "invalid backup source fingerprint");
    const auto size = count(max_peers);
    std::set<std::string> names, fingerprints;
    for (std::size_t i = 0; i < size; ++i) {
        TrustedPeer peer;
        peer.name = line();
        checked(is_peer_name(peer.name) && names.insert(peer.name).second,
                "invalid or duplicate device name in backup");
        peer.endpoint = line();
        peer.fallback_endpoint = line();
        validate_endpoint(peer.endpoint);
        validate_endpoint(peer.fallback_endpoint);
        const auto fingerprint = line();
        const auto length = count(max_certificate);
        checked(length > 0 && length <= remaining.size(), "truncated device backup");
        const std::string pem(remaining.substr(0, length));
        remaining.remove_prefix(length);
        checked(pem.find("PRIVATE KEY") == std::string::npos,
                "private keys are not device backups");
        auto certificate = parse_certificate(pem);
        peer.identity = describe(certificate.get(), check_validity);
        checked(peer.identity.certificate_pem == pem && peer.identity.fingerprint == fingerprint &&
                    fingerprints.insert(fingerprint).second,
                "invalid, duplicate or mismatched backup certificate");
        static_cast<void>(peer_record(peer));
        result.peers.push_back(std::move(peer));
    }
    checked(remaining.empty(), "unexpected trailing data in device backup");
    return result;
}
int open_directory(const std::filesystem::path& path, bool create) {
    if (path.empty())
        throw std::invalid_argument("state directory must not be empty");
    const auto absolute = std::filesystem::absolute(path).lexically_normal();
#ifdef __linux__
    // Android's sandbox permits ancestor traversal but forbids reading their
    // directory entries. O_PATH still enforces O_NOFOLLOW/O_DIRECTORY without
    // requiring directory-read access. Reopen only the final private directory.
    constexpr int directory_access = O_PATH;
#else
    constexpr int directory_access = O_RDONLY;
#endif
    File current(open("/", directory_access | O_DIRECTORY | O_CLOEXEC));
    int descriptor = dup(current.descriptor);
    checked(descriptor >= 0, "open state directory failed");
    try {
        for (const auto& component : absolute.relative_path()) {
            const auto name = component.string();
            int next = openat(descriptor, name.c_str(),
                              directory_access | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0 && errno == ENOENT && create) {
                if (mkdirat(descriptor, name.c_str(), 0700) != 0 && errno != EEXIST)
                    throw std::runtime_error("create private state directory failed");
                next = openat(descriptor, name.c_str(),
                              directory_access | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
            checked(next >= 0,
                    "state directory missing or contains a symlink; run beam identity init");
            close(descriptor);
            descriptor = next;
        }
#ifdef __linux__
        const auto readable = openat(descriptor, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        checked(readable >= 0, "open private state directory failed");
        close(descriptor);
        descriptor = readable;
#endif
        struct stat status{};
        checked(fstat(descriptor, &status) == 0 && status.st_uid == getuid() &&
                    (status.st_mode & 0777) == 0700,
                "state directory must be owned by you and mode 0700");
        return descriptor;
    } catch (...) {
        close(descriptor);
        throw;
    }
}
int open_lock(int directory) {
    // Create once, or open the existing inode. Never replace a lock another
    // process may already hold, and reject symlinks in either branch.
    const int created =
        openat(directory, ".lock", O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (created >= 0 || errno != EEXIST)
        return created;
    return openat(directory, ".lock", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
}
} // namespace
struct IdentityStore::Impl {
    std::filesystem::path directory;
    File root;
    File lock;
    Impl(const std::filesystem::path& path, bool create)
        : directory(std::filesystem::absolute(path).lexically_normal()),
          root(open_directory(path, create)), lock(open_lock(root.descriptor), "open state lock") {
        validate_file(lock.descriptor, true);
        checked(flock(lock.descriptor, LOCK_EX) == 0, "lock identity store failed");
        recover_devices();
    }
    std::string read(const std::string& name) const {
        File file(
            openat(root.descriptor, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC),
            "read " + name);
        return read_file(file.descriptor, true,
                         name == "devices.transaction" ? max_device_backup_size : max_certificate);
    }
    bool exists(const std::string& name) const {
        struct stat status{};
        if (fstatat(root.descriptor, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0)
            return true;
        checked(errno == ENOENT, "inspect identity store file failed");
        return false;
    }
    void write(const std::string& name, const std::string& contents, bool replace = false) const {
        checked(contents.size() <=
                    (name == "devices.transaction" ? max_device_backup_size : max_certificate),
                "identity store record is too large");
        std::array<unsigned char, 16> random{};
        checked(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1,
                "generate state temporary name failed");
        const auto temporary = ".pending-" + hex(random.data(), random.size());
        File file(openat(root.descriptor, temporary.c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        try {
            std::size_t offset = 0;
            while (offset < contents.size()) {
                const auto count =
                    ::write(file.descriptor, contents.data() + offset, contents.size() - offset);
                if (count < 0 && errno == EINTR)
                    continue;
                checked(count > 0, "write identity store file failed");
                offset += static_cast<std::size_t>(count);
            }
            checked(fsync(file.descriptor) == 0, "flush identity store file failed");
            if (replace) {
                checked(renameat(root.descriptor, temporary.c_str(), root.descriptor,
                                 name.c_str()) == 0,
                        "replace peer record failed");
            } else {
                checked(
                    storage::publish_exclusive(root.descriptor, temporary.c_str(), name.c_str()) ==
                        0,
                    "identity or peer already exists; remove peer explicitly before replacing it");
            }
            checked(fsync(root.descriptor) == 0, "flush identity store directory failed");
        } catch (...) {
            unlinkat(root.descriptor, temporary.c_str(), 0);
            throw;
        }
    }
    std::vector<std::string> records(std::string_view suffix) const {
        File cursor(openat(root.descriptor, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        const int scan = dup(cursor.descriptor);
        checked(scan >= 0, "scan devices failed");
        DIR* raw = fdopendir(scan);
        if (!raw) {
            close(scan);
            throw std::runtime_error("scan devices failed");
        }
        std::unique_ptr<DIR, decltype(&closedir)> directory(raw, closedir);
        std::vector<std::string> result;
        for (;;) {
            errno = 0;
            const auto* entry = readdir(directory.get());
            if (!entry) {
                checked(errno == 0, "scan devices failed");
                break;
            }
            const std::string name(entry->d_name);
            if (!name.ends_with(suffix))
                continue;
            checked(is_peer_name(name.substr(0, name.size() - suffix.size())) &&
                        result.size() < 256,
                    "invalid device file in store");
            static_cast<void>(read(name));
            result.push_back(name);
        }
        return result;
    }
    std::vector<std::string> device_files() const { return records(".peer"); }
    void recover_devices() const {
        if (!exists("devices.transaction"))
            return;
        // A durable desired snapshot is the commit point. Every opener completes
        // replay under the store lock before exposing any peer or credentials.
        const auto snapshot = parse_backup(read("devices.transaction"), false);
        const auto previous = device_files();
        for (const auto& peer : snapshot.peers) {
            const auto name = peer.name + ".peer";
            write(name, peer_record(peer), exists(name));
        }
        for (const auto& name : previous) {
            if (std::none_of(snapshot.peers.begin(), snapshot.peers.end(),
                             [&](const auto& peer) { return name == peer.name + ".peer"; }))
                checked(unlinkat(root.descriptor, name.c_str(), 0) == 0,
                        "remove old device failed");
        }
        checked(fsync(root.descriptor) == 0, "flush restored devices failed");
        checked(unlinkat(root.descriptor, "devices.transaction", 0) == 0 &&
                    fsync(root.descriptor) == 0,
                "finish device transaction failed");
    }
    void save_devices(const DeviceBackup& snapshot) const {
        static_cast<void>(device_files());
        write("devices.transaction", backup_text(snapshot));
        recover_devices();
    }
};
std::string read_device_backup(const std::filesystem::path& path) {
    File file(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC),
              "open device backup");
    return read_file(file.descriptor, false, max_device_backup_size);
}
void write_device_backup(const std::filesystem::path& path, const std::string& contents) {
    checked(contents.size() <= max_device_backup_size, "device backup exceeds 2 MiB");
    File file(open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600),
              "create backup (choose a new filename)");
    try {
        std::size_t offset = 0;
        while (offset < contents.size()) {
            const auto count =
                ::write(file.descriptor, contents.data() + offset, contents.size() - offset);
            if (count < 0 && errno == EINTR)
                continue;
            checked(count > 0, "write device backup failed");
            offset += static_cast<std::size_t>(count);
        }
        checked(fsync(file.descriptor) == 0, "flush device backup failed");
    } catch (...) {
        unlink(path.c_str());
        throw;
    }
}
std::filesystem::path default_state_directory() {
    if (const auto* config = std::getenv("XDG_CONFIG_HOME"); config && *config) {
        if (!std::filesystem::path(config).is_absolute())
            throw std::runtime_error("XDG_CONFIG_HOME must be an absolute path");
        return std::filesystem::path(config) / "beam";
    }
    const auto* home = std::getenv("HOME");
    if (!home || !*home || !std::filesystem::path(home).is_absolute())
        throw std::runtime_error("HOME must be an absolute path; use --state-dir");
    return std::filesystem::path(home) / ".config/beam";
}
bool is_peer_name(std::string_view name) noexcept {
    return !name.empty() && name.size() <= 63 && name.front() >= 'a' && name.front() <= 'z' &&
           std::all_of(name.begin(), name.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
           });
}
IdentityStore::IdentityStore(const std::filesystem::path& directory, bool create)
    : implementation(std::make_unique<Impl>(directory, create)) {}
IdentityStore::~IdentityStore() = default;
Hostnames IdentityStore::hostnames() {
    if (!implementation->exists("hostname")) {
        std::array<unsigned char, 6> random{};
        checked(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1,
                "generate local hostname failed");
        implementation->write("hostname", "beam-" + hex(random.data(), random.size()) + ".local\n");
    }
    return read_hostnames(implementation->directory);
}
Hostnames IdentityStore::read_hostnames(const std::filesystem::path& directory) {
    File root(open_directory(std::filesystem::absolute(directory).lexically_normal(), false));
    File file(openat(root.descriptor, "hostname", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC),
              "read hostname");
    const auto record = read_file(file.descriptor, true, 150);
    const auto split = record.find('\n');
    checked(split != record.npos, "Invalid hostname settings");
    Hostnames names{mdns_hostname(record.substr(0, split)), {}};
    if (split + 1 < record.size())
        names.alias = mdns_hostname(record.substr(split + 1));
    checked(names.alias != names.generated, "Duplicate hostname");
    return names;
}
void IdentityStore::set_hostname_alias(const std::string& alias) {
    const auto generated = hostnames().generated;
    const auto value = alias.empty() ? std::string{} : mdns_hostname(alias);
    if (value == generated)
        throw std::invalid_argument("Choose an alias different from the generated hostname");
    implementation->write("hostname", generated + "\n" + value, true);
}
DeviceIdentity IdentityStore::initialize() {
    if (!implementation->exists("identity.pem")) {
        checked(peers().empty() && !implementation->exists("pairing.journal"),
                "device identity missing from a paired store; restore it or "
                "explicitly start with a new store");
        implementation->write("identity.pem", generate_identity());
    }
    static_cast<void>(hostnames());
    return identity();
}
DeviceIdentity IdentityStore::identity() const {
    checked(implementation->exists("identity.pem"),
            "device identity missing; run beam identity init");
    const auto pem = implementation->read("identity.pem");
    auto certificate = parse_certificate(pem);
    Bio input(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    checked(input != nullptr, "allocate device key reader failed");
    Key key(PEM_read_bio_PrivateKey(
                input.get(), nullptr, +[](char*, int, int, void*) { return 0; }, nullptr),
            EVP_PKEY_free);
    checked(key && X509_check_private_key(certificate.get(), key.get()) == 1,
            "device private key does not match its certificate");
    return describe(certificate.get());
}
namespace {
TrustedPeer parse_peer_record(const std::string& name, std::string_view remaining);
}
TrustedPeer IdentityStore::peer(const std::string& name) const {
    if (!is_peer_name(name))
        throw std::invalid_argument(
            "peer name must be 1-63 lowercase letters, digits, '-' or '_', starting with a letter");
    checked(implementation->exists(name + ".peer"), ("unknown trusted peer: " + name).c_str());
    return parse_peer_record(name, implementation->read(name + ".peer"));
}
namespace {
TrustedPeer parse_peer_record(const std::string& name, std::string_view remaining) {
    const auto line = [&]() {
        const auto newline = remaining.find('\n');
        checked(newline != std::string_view::npos, "invalid peer record");
        const std::string value(remaining.substr(0, newline));
        remaining.remove_prefix(newline + 1);
        return value;
    };
    auto endpoint = line();
    std::string fallback;
    if (endpoint == "beam-peer-v2" || endpoint == "beam-peer-v3") {
        endpoint = line();
        fallback = line();
        validate_endpoint(fallback);
    }
    validate_endpoint(endpoint);
    auto certificate = parse_certificate(std::string(remaining));
    return {name, endpoint, describe(certificate.get(), false), fallback};
}
TrustedPeer parse_journal(const std::string& record) {
    const auto first = record.find('\n');
    checked(first != record.npos && is_peer_name(record.substr(0, first)),
            "Invalid pairing journal");
    const auto candidate =
        parse_peer_record(record.substr(0, first), std::string_view(record).substr(first + 1));
    const auto body = std::string_view(record).substr(first + 1);
    checked(body == peer_record(candidate) ||
                (candidate.fallback_endpoint.empty() &&
                 body == candidate.endpoint + "\n" + candidate.identity.certificate_pem),
            "Invalid pairing journal");
    return candidate;
}
} // namespace
std::vector<TrustedPeer> IdentityStore::peers() const {
    // openat creates a fresh directory cursor; dup would share a previous scan's offset.
    File cursor(openat(implementation->root.descriptor, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    const int scan = dup(cursor.descriptor);
    checked(scan >= 0, "scan trusted peers failed");
    DIR* raw = fdopendir(scan);
    if (!raw) {
        close(scan);
        throw std::runtime_error("scan trusted peers failed");
    }
    std::unique_ptr<DIR, decltype(&closedir)> directory(raw, closedir);
    std::vector<TrustedPeer> result;
    for (;;) {
        errno = 0;
        const auto* entry = readdir(directory.get());
        if (!entry) {
            checked(errno == 0, "read peer directory failed");
            break;
        }
        const std::string name(entry->d_name);
        if (!name.ends_with(".peer"))
            continue;
        checked(result.size() < max_peers, "too many trusted peers");
        result.push_back(peer(name.substr(0, name.size() - 5)));
    }
    std::sort(result.begin(), result.end(),
              [](const auto& a, const auto& b) { return a.name < b.name; });
    return result;
}
TrustedPeer IdentityStore::pair(const std::string& name,
                                const std::filesystem::path& certificate_path,
                                const std::string& verified_fingerprint,
                                const std::string& endpoint) {
    if (!is_peer_name(name))
        throw std::invalid_argument("invalid peer name; use lowercase letters, digits, '-' or '_'");
    if (verified_fingerprint.size() != 64 ||
        !std::all_of(verified_fingerprint.begin(), verified_fingerprint.end(),
                     [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
        throw std::invalid_argument(
            "fingerprint must be the full 64-character lowercase SHA-256 value");
    validate_endpoint(endpoint);
    File input(open(certificate_path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    const auto pem = read_file(input.descriptor, false);
    checked(pem.find("PRIVATE KEY") == std::string::npos,
            "pair with an exported public certificate, never a private key");
    auto certificate = parse_certificate(pem);
    const auto remote = describe(certificate.get());
    checked(remote.fingerprint == verified_fingerprint,
            "peer fingerprint mismatch; trust was not changed");
    checked(remote.fingerprint != identity().fingerprint, "cannot pair this device with itself");
    const auto current = peers();
    checked(current.size() < max_peers, "trusted peer limit reached");
    for (const auto& saved : current)
        checked(saved.name != name && saved.identity.fingerprint != remote.fingerprint,
                "peer name or identity already paired; unpair explicitly before replacing it");
    implementation->write(name + ".peer", endpoint + "\n" + remote.certificate_pem);
    return {name, endpoint, remote};
}
void IdentityStore::unpair(const std::string& name) {
    if (!is_peer_name(name))
        throw std::invalid_argument("invalid peer name");
    File file(openat(implementation->root.descriptor, (name + ".peer").c_str(),
                     O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    validate_file(file.descriptor, true);
    if (has_incomplete_pairing() &&
        implementation->read("pairing.journal").starts_with(name + "\n"))
        finish_pairing();
    checked(unlinkat(implementation->root.descriptor, (name + ".peer").c_str(), 0) == 0 &&
                fsync(implementation->root.descriptor) == 0,
            "remove trusted peer failed");
}
void IdentityStore::set_endpoint(const std::string& name, const std::string& endpoint) {
    if (endpoint.empty())
        throw std::invalid_argument("endpoint must not be empty");
    validate_endpoint(endpoint);
    const auto saved = peer(name);
    implementation->write(name + ".peer",
                          "beam-peer-v3\n" + endpoint + "\n" + saved.fallback_endpoint + "\n" +
                              saved.identity.certificate_pem,
                          true);
}
void IdentityStore::set_fallback_endpoint(const std::string& name, const std::string& endpoint) {
    validate_endpoint(endpoint);
    const auto saved = peer(name);
    implementation->write(name + ".peer",
                          "beam-peer-v3\n" + saved.endpoint + "\n" + endpoint + "\n" +
                              saved.identity.certificate_pem,
                          true);
}
TrustedPeer IdentityStore::edit_peer(const std::string& name, const PeerEdit& edit) {
    auto saved = peer(name);
    checked(edit.expected_fingerprint.empty() ||
                edit.expected_fingerprint == saved.identity.fingerprint,
            "device certificate changed since opening; refresh and try again");
    checked(!has_incomplete_pairing(),
            "finish or forget incomplete pairing before editing devices");
    const auto local = identity();
    if (edit.name)
        saved.name = *edit.name;
    checked(is_peer_name(saved.name),
            "use 1-63 lowercase letters, digits, '-' or '_', starting with a letter");
    if (edit.endpoint)
        saved.endpoint = *edit.endpoint;
    if (edit.fallback_endpoint)
        saved.fallback_endpoint = *edit.fallback_endpoint;
    validate_endpoint(saved.endpoint);
    validate_endpoint(saved.fallback_endpoint);
    if (!edit.certificate_pem.empty()) {
        saved.identity = validate_public_certificate(edit.certificate_pem);
        checked(fingerprint_valid(edit.verified_fingerprint) &&
                    saved.identity.fingerprint == edit.verified_fingerprint,
                "replacement requires the full independently verified SHA-256 fingerprint");
        checked(saved.identity.fingerprint != local.fingerprint,
                "cannot pair this device with itself");
    } else
        checked(edit.verified_fingerprint.empty(),
                "provide a public certificate with its fingerprint");
    auto current = peers();
    for (auto& peer : current) {
        if (peer.name == name)
            peer = saved;
        else
            checked(peer.name != saved.name &&
                        peer.identity.fingerprint != saved.identity.fingerprint,
                    "another device already uses that name or certificate");
    }
    implementation->save_devices({local.fingerprint, current});
    return saved;
}
std::string IdentityStore::export_devices() const {
    return backup_text({identity().fingerprint, peers()});
}
DeviceBackup IdentityStore::preview_import(const std::string& contents) const {
    auto result = parse_backup(contents);
    const auto local = identity();
    const auto current = peers();
    checked(!has_incomplete_pairing(),
            "finish or forget incomplete pairing before restoring devices");
    for (const auto& imported : result.peers) {
        checked(imported.identity.fingerprint != local.fingerprint,
                "backup contains this device's own certificate");
        bool exists = false;
        for (const auto& saved : current) {
            if (saved.name == imported.name &&
                saved.identity.fingerprint == imported.identity.fingerprint) {
                exists = true;
                continue;
            }
            checked(saved.name != imported.name &&
                        saved.identity.fingerprint != imported.identity.fingerprint,
                    ("backup conflicts with paired device " + saved.name +
                     "; rename or unpair it explicitly first")
                        .c_str());
        }
        if (exists)
            ++result.existing;
        else
            ++result.added;
    }
    checked(current.size() + result.added <= max_peers,
            "restoring backup exceeds the 128 device limit");
    return result;
}
DeviceBackup IdentityStore::import_devices(const std::string& contents) {
    const auto result = preview_import(contents);
    auto current = peers();
    for (const auto& imported : result.peers)
        if (std::none_of(current.begin(), current.end(),
                         [&](const auto& saved) { return saved.name == imported.name; }))
            current.push_back(imported);
    if (result.added)
        implementation->save_devices({identity().fingerprint, current});
    return result;
}
Credentials IdentityStore::credentials(const std::string& name) const {
    static_cast<void>(identity());
    Credentials result{
        implementation->directory / "identity.pem", implementation->directory / "identity.pem", {}};
    const auto selected = name.empty() ? peers() : std::vector{peer(name)};
    checked(!selected.empty(), "no trusted peers; pair a device before transferring");
    for (const auto& saved : selected)
        result.pinned_certificates.push_back(saved.identity.certificate_pem);
    return result;
}
DeviceIdentity IdentityStore::validate_public_certificate(const std::string& pem) {
    checked(pem.find("PRIVATE KEY") == std::string::npos,
            "pair with an exported public certificate, never a private key");
    auto certificate = parse_certificate(pem);
    const auto result = describe(certificate.get());
    checked(result.certificate_pem == pem, "noncanonical public certificate");
    return result;
}
Credentials IdentityStore::pairing_credentials(const DeviceIdentity& candidate) const {
    static_cast<void>(identity());
    const auto remote = validate_public_certificate(candidate.certificate_pem);
    checked(remote.fingerprint == candidate.fingerprint, "candidate fingerprint mismatch");
    return {implementation->directory / "identity.pem",
            implementation->directory / "identity.pem",
            {},
            {remote.certificate_pem}};
}
bool IdentityStore::has_incomplete_pairing() const {
    if (!implementation->exists("pairing.journal"))
        return false;
    static_cast<void>(implementation->read("pairing.journal"));
    return true;
}
void IdentityStore::prepare_pairing(const TrustedPeer& candidate) {
    checked(is_peer_name(candidate.name), "invalid pairing alias");
    validate_endpoint(candidate.endpoint);
    validate_endpoint(candidate.fallback_endpoint);
    const auto remote = validate_public_certificate(candidate.identity.certificate_pem);
    checked(remote.fingerprint == candidate.identity.fingerprint &&
                remote.fingerprint != identity().fingerprint,
            "invalid pairing identity");
    const auto record = candidate.name + "\n" + peer_record(candidate);
    if (has_incomplete_pairing()) {
        // Retry only the same locally approved alias and exact certificate.
        const auto previous = parse_journal(implementation->read("pairing.journal"));
        checked(previous.name == candidate.name &&
                    previous.identity.certificate_pem == remote.certificate_pem,
                "another incomplete pairing exists; forget it explicitly first");
    }
    const auto current = peers();
    checked(current.size() < max_peers || std::any_of(current.begin(), current.end(),
                                                      [&](const auto& peer) {
                                                          return peer.identity.fingerprint ==
                                                                 remote.fingerprint;
                                                      }),
            "trusted peer limit reached");
    for (const auto& peer : current) {
        checked(
            (peer.name != candidate.name && peer.identity.fingerprint != remote.fingerprint) ||
                (peer.name == candidate.name && peer.identity.fingerprint == remote.fingerprint),
            "peer name or identity already paired; unpair explicitly before replacing it");
    }
    implementation->write("pairing.journal", record, has_incomplete_pairing());
}
TrustedPeer IdentityStore::commit_pairing() {
    const auto candidate = parse_journal(implementation->read("pairing.journal"));
    // Recheck while holding the store lock; another process may have added a peer.
    prepare_pairing(candidate);
    for (const auto& saved : peers())
        if (saved.identity.fingerprint == candidate.identity.fingerprint)
            return saved;
    implementation->write(candidate.name + ".peer", peer_record(candidate));
    return candidate;
}
void IdentityStore::finish_pairing() {
    if (!has_incomplete_pairing())
        return;
    checked(unlinkat(implementation->root.descriptor, "pairing.journal", 0) == 0 &&
                fsync(implementation->root.descriptor) == 0,
            "remove pairing journal failed");
}
void IdentityStore::forget_incomplete_pairing() {
    // Explicitly discards the journal. Committed peers remain visible in the
    // normal peer list and require the existing explicit unpair action.
    finish_pairing();
}
namespace {
void validate_sync_profile(const std::string& name, const SyncProfile& profile) {
    if (!is_peer_name(name) || !is_peer_name(profile.peer) || !is_peer_name(profile.target) ||
        !profile.source.is_absolute())
        throw std::invalid_argument(
            "Folder sync needs a profile name, absolute source, peer and target");
    const auto check = [](std::string_view value, std::size_t limit) {
        if (value.empty() || value.size() > limit || value.find_first_of("\r\n\t") != value.npos ||
            value.find('\0') != value.npos)
            throw std::invalid_argument("Invalid folder sync path or filter");
    };
    check(profile.source.string(), 4096);
    if (profile.include.size() + profile.exclude.size() > 64)
        throw std::invalid_argument("Folder sync supports at most 64 filters");
    for (const auto* patterns : {&profile.include, &profile.exclude})
        for (const auto& pattern : *patterns) {
            check(pattern, 512);
            if (pattern.starts_with('/'))
                throw std::invalid_argument("Folder sync filters must be source-relative");
        }
}
} // namespace
void IdentityStore::save_sync_profile(const std::string& name, const SyncProfile& profile) {
    validate_sync_profile(name, profile);
    static_cast<void>(peer(profile.peer));
    const auto file = name + ".sync";
    if (!implementation->exists(file) && sync_profiles().size() >= 64)
        throw std::runtime_error("Folder sync supports at most 64 saved profiles");
    std::ostringstream record;
    record << "beam-sync-v1\n"
           << std::quoted(profile.source.string()) << ' ' << profile.peer << ' ' << profile.target
           << '\n';
    for (const auto& pattern : profile.include)
        record << "+ " << std::quoted(pattern) << '\n';
    for (const auto& pattern : profile.exclude)
        record << "- " << std::quoted(pattern) << '\n';
    implementation->write(file, record.str(), true);
}
SyncProfile IdentityStore::sync_profile(const std::string& name) const {
    if (!is_peer_name(name))
        throw std::invalid_argument("Invalid folder sync profile name");
    std::istringstream record(implementation->read(name + ".sync"));
    std::string version, path, pattern;
    SyncProfile profile;
    if (!(record >> version >> std::quoted(path) >> profile.peer >> profile.target) ||
        version != "beam-sync-v1")
        throw std::runtime_error("Invalid folder sync profile");
    profile.source = std::move(path);
    for (char rule; record >> rule;) {
        if ((rule != '+' && rule != '-') || !(record >> std::quoted(pattern)))
            throw std::runtime_error("Invalid folder sync profile filter");
        (rule == '+' ? profile.include : profile.exclude).push_back(pattern);
    }
    validate_sync_profile(name, profile);
    return profile;
}
std::vector<std::string> IdentityStore::sync_profiles() const {
    auto result = implementation->records(".sync");
    for (auto& name : result)
        name.resize(name.size() - 5);
    std::sort(result.begin(), result.end());
    return result;
}
} // namespace beam
