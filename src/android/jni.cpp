#include "session.hpp"
#include <array>
#include <initializer_list>
#include <jni.h>
#include <memory>

namespace {
using beam::android::Session;
std::string bytes(JNIEnv* env, jbyteArray value, std::size_t limit = beam::max_text_size) {
    if (!value)
        throw std::invalid_argument("Missing Android argument");
    const auto size = env->GetArrayLength(value);
    if (size > static_cast<jsize>(limit))
        throw std::invalid_argument("Android argument exceeds bounds");
    std::string result(static_cast<std::size_t>(size), '\0');
    env->GetByteArrayRegion(value, 0, size, reinterpret_cast<jbyte*>(result.data()));
    if (env->ExceptionCheck())
        throw std::runtime_error("Read Android argument failed");
    return result;
}
class AndroidDestination final : public beam::SyncDestination {
    JavaVM* vm{};
    jobject receiver{};
    jmethodID dispatch{};
    std::stop_token stop;

    struct Environment {
        JavaVM* vm;
        JNIEnv* env{};
        bool attached{};
        explicit Environment(JavaVM* machine) : vm(machine) {
            void* current = nullptr;
            const auto status = vm->GetEnv(&current, JNI_VERSION_1_6);
            env = static_cast<JNIEnv*>(current);
            if (status == JNI_EDETACHED)
                attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
        }
        ~Environment() {
            if (attached)
                vm->DetachCurrentThread();
        }
    };

    std::string call(jint operation, std::initializer_list<std::string_view> arguments) {
        Environment thread(vm);
        auto* env = thread.env;
        if (!env || env->PushLocalFrame(16) != JNI_OK) {
            if (env)
                env->ExceptionClear();
            throw std::runtime_error("Cannot enter Android folder storage");
        }
        struct Frame {
            JNIEnv* env;
            ~Frame() { env->PopLocalFrame(nullptr); }
        } frame{env};
        const auto check = [&] {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                throw std::runtime_error("Android folder storage callback failed");
            }
        };
        const auto type = env->FindClass("[B");
        check();
        const auto args = env->NewObjectArray(static_cast<jsize>(arguments.size()), type, nullptr);
        check();
        jsize index = 0;
        for (const auto value : arguments) {
            const auto size = static_cast<jsize>(value.size());
            const auto argument = env->NewByteArray(size);
            check();
            env->SetByteArrayRegion(argument, 0, size,
                                    reinterpret_cast<const jbyte*>(value.data()));
            check();
            env->SetObjectArrayElement(args, index++, argument);
            check();
        }
        const auto token = static_cast<jlong>(reinterpret_cast<std::uintptr_t>(&stop));
        const auto result = static_cast<jbyteArray>(
            env->CallObjectMethod(receiver, dispatch, operation, args, token));
        check();
        auto response = bytes(env, result, 2048);
        if (stop.stop_requested())
            throw beam::TransferError(beam::TransferErrorCode::cancelled, "Folder sync cancelled");
        if (response.starts_with("!"))
            throw beam::TransferError(operation == 0 ? beam::TransferErrorCode::rejected
                                                     : beam::TransferErrorCode::io,
                                      response.substr(1));
        return response;
    }
    static std::string hash(const beam::SyncEntry& entry) {
        std::string text;
        for (const auto value : entry.digest) {
            const auto byte = std::to_integer<unsigned>(value);
            text += "0123456789abcdef"[byte >> 4U];
            text += "0123456789abcdef"[byte & 15U];
        }
        return text;
    }

  public:
    AndroidDestination(JNIEnv* env, jobject callback) {
        const auto type = env->GetObjectClass(callback);
        if (type)
            dispatch = env->GetMethodID(type, "dispatch", "(I[[BJ)[B");
        if (!dispatch || env->GetJavaVM(&vm) != JNI_OK || !(receiver = env->NewGlobalRef(callback)))
            throw std::runtime_error("Cannot initialize Android folder storage callback");
    }
    ~AndroidDestination() override {
        Environment thread(vm);
        if (thread.env)
            thread.env->DeleteGlobalRef(receiver);
    }
    void begin(std::string_view target, std::string_view fingerprint, bool preview,
               std::stop_token token) override {
        stop = token;
        call(0, {target, fingerprint, preview ? "1" : "0"});
    }
    void validate_path(std::string_view path) override { call(1, {path}); }
    beam::SyncAction inspect(const beam::SyncEntry& entry, bool preview) override {
        const auto action =
            call(2, {entry.path, hash(entry), std::to_string(entry.size), preview ? "1" : "0"});
        if (action.size() != 1 || action[0] < '1' || action[0] > '4')
            throw std::logic_error("Invalid folder storage decision");
        return static_cast<beam::SyncAction>(action[0] - '0');
    }
    bool publish(const beam::SyncEntry& entry, beam::SyncAction action,
                 const std::filesystem::path& file, std::stop_token) override {
        return call(3, {entry.path, hash(entry), std::to_string(entry.size),
                        std::to_string(static_cast<unsigned>(action)), file.string()}) == "1";
    }
};
void fail(JNIEnv* env, const char* message) noexcept {
    if (!env->ExceptionCheck()) {
        // Exceptions use an ASCII description. User content crosses JNI only as
        // UTF-8 byte arrays, never JNI's incompatible modified UTF-8 strings.
        const auto type = env->FindClass("java/lang/IllegalStateException");
        if (type) {
            std::array<char, 1024> ascii{};
            for (std::size_t i = 0; i + 1 < ascii.size() && message[i]; ++i)
                ascii[i] = static_cast<unsigned char>(message[i]) >= 128 ? '?' : message[i];
            env->ThrowNew(type, ascii.data());
            env->DeleteLocalRef(type);
        }
    }
}
Session& session(jlong handle) {
    if (!handle)
        throw std::logic_error("Android session is closed");
    return *reinterpret_cast<Session*>(static_cast<std::uintptr_t>(handle));
}
} // namespace
extern "C" JNIEXPORT jlong JNICALL Java_org_beam_android_Native_create(JNIEnv* env, jobject,
                                                                       jbyteArray directory,
                                                                       jint port, jint timeout,
                                                                       jobject destination,
                                                                       jboolean advertise) {
    try {
        if (port < 1 || port > 65535 || timeout < 1 || timeout > 86400000)
            throw std::invalid_argument("Invalid Android port or timeout");
        return static_cast<jlong>(reinterpret_cast<std::uintptr_t>(new Session(
            bytes(env, directory), static_cast<std::uint16_t>(port),
            std::chrono::milliseconds(timeout),
            destination ? std::make_shared<AndroidDestination>(env, destination) : nullptr,
            advertise == JNI_TRUE)));
    } catch (const std::exception& error) {
        fail(env, error.what());
    } catch (...) {
        fail(env, "Create native session failed");
    }
    return 0;
}
extern "C" JNIEXPORT jboolean JNICALL Java_org_beam_android_Native_syncCancelled(JNIEnv*, jobject,
                                                                                 jlong token) {
    return reinterpret_cast<const std::stop_token*>(static_cast<std::uintptr_t>(token))
        ->stop_requested();
}
extern "C" JNIEXPORT void JNICALL Java_org_beam_android_Native_destroy(JNIEnv*, jobject,
                                                                       jlong handle) {
    delete reinterpret_cast<Session*>(static_cast<std::uintptr_t>(handle));
}
extern "C" JNIEXPORT jobjectArray JNICALL Java_org_beam_android_Native_call(
    JNIEnv* env, jobject, jlong handle, jint command, jobjectArray arguments) {
    try {
        if (!arguments || env->GetArrayLength(arguments) > 7)
            throw std::invalid_argument("Invalid Android argument count");
        std::vector<std::string> input;
        for (jsize i = 0; i < env->GetArrayLength(arguments); ++i) {
            auto value = static_cast<jbyteArray>(env->GetObjectArrayElement(arguments, i));
            try {
                const bool backup =
                    command == static_cast<jint>(beam::android::Command::preview_devices) ||
                    command == static_cast<jint>(beam::android::Command::import_devices);
                input.push_back(
                    bytes(env, value, backup ? beam::max_device_backup_size : beam::max_text_size));
            } catch (...) {
                env->DeleteLocalRef(value);
                throw;
            }
            env->DeleteLocalRef(value);
        }
        const auto output =
            session(handle).call(static_cast<beam::android::Command>(command), input);
        const auto type = env->FindClass("[B");
        if (!type)
            return nullptr;
        const auto result = env->NewObjectArray(static_cast<jsize>(output.size()), type, nullptr);
        env->DeleteLocalRef(type);
        if (!result)
            return nullptr;
        for (std::size_t i = 0; i < output.size(); ++i) {
            const auto size = static_cast<jsize>(output[i].size());
            const auto value = env->NewByteArray(size);
            if (!value)
                return nullptr;
            env->SetByteArrayRegion(value, 0, size,
                                    reinterpret_cast<const jbyte*>(output[i].data()));
            env->SetObjectArrayElement(result, static_cast<jsize>(i), value);
            env->DeleteLocalRef(value);
            if (env->ExceptionCheck())
                return nullptr;
        }
        return result;
    } catch (const std::exception& error) {
        fail(env, error.what());
    } catch (...) {
        fail(env, "Native operation failed");
    }
    return nullptr;
}
