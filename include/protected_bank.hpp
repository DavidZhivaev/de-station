#pragma once
#include <nlohmann/json.hpp>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <openssl/crypto.h>

namespace de::vault {
using Json = nlohmann::json;
struct Bytes : std::vector<unsigned char> {
    using std::vector<unsigned char>::vector;
    Bytes(const Bytes&) = default;
    Bytes(Bytes&&) = default;
    Bytes& operator=(const Bytes&) = default;
    Bytes& operator=(Bytes&&) = default;
    ~Bytes() { if (!empty()) OPENSSL_cleanse(data(),size()); }
};
void protect_process();
bool usb_mount(const std::filesystem::path& path);
std::string hash(const std::string& value);
std::string fingerprint(const Json& identity);
Json merge(const Json& base, const Json& local, const Json& remote);
bool verify(const Json& identity, const std::string& message, const std::string& signature);
std::string revision_hash(const Json& revision);
class KeyProvider {
public:
    virtual ~KeyProvider() = default;
    virtual Json public_identity() const = 0;
    virtual std::string sign(const std::string& message) = 0;
    virtual Bytes open_key(const std::string& wrapped) = 0;
    virtual bool present() const = 0;
    virtual bool unlocked() const = 0;
    virtual void lock() = 0;
};
class Token {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    static Json provision(const std::filesystem::path& root, const std::string& id, const std::string& user, const std::string& retired = "");
    static Json activate(const std::filesystem::path& root, const std::string& password, const std::string& user);
    static Json create(const std::filesystem::path& root, const std::string& password, const std::string& user, KeyProvider* provider = nullptr);
    Token(const std::filesystem::path& root, const std::string& password, std::unique_ptr<KeyProvider> provider = {});
    Token(const std::filesystem::path& root, const Json& sealed, const Bytes& session_key);
    Json seal_session(const Bytes& session_key);
    ~Token();
    Token(const Token&) = delete;
    Token& operator=(const Token&) = delete;
    Json public_identity() const;
    Json prove(const Json& challenge);
    Json sign_action(const Json& payload);
    void reattach(const std::filesystem::path& mount);
    bool present() const;
    void lock();
    bool unlocked() const;
    void trust(const Json& card, const std::string& verified_fingerprint);
    void anchor(const std::string& bank, int version, const std::string& head, const std::string& verified_owner);
    Json create_bank(const Json& contents, const std::vector<Json>& editors, const Json& school_recovery);
    Json edit(const Json& revision, const Json& contents);
    Json change_access(const Json& revision, const std::vector<Json>& recipients, const std::string& operation = "grant", const std::string& new_owner = "");
    void read(const Json& revision, const std::function<void(const Json&)>& visitor);
    void merge_edits(const std::vector<Json>& history, const Json& branch, const std::function<void(const Json&)>& visitor);
    Json resolve(const std::vector<Json>& history, const Json& branch, const Json& contents);
    void read_version(const std::vector<Json>& chain, const std::function<void(const Json&)>& visitor);
    void accept(const std::vector<Json>& history);
};
class Session {
    std::unique_ptr<Token> token;
    std::jthread watcher;
    std::mutex mutex;
    std::chrono::steady_clock::time_point activity;
    std::chrono::seconds idle;
    std::function<void()> on_lock;
public:
    Session(std::unique_ptr<Token> token, std::chrono::seconds idle = std::chrono::minutes(5), std::function<void()> on_lock = {});
    ~Session();
    void use(const std::function<void(Token&)>& action, bool user_activity = true);
    void lock();
};
class Synchronizer {
    std::jthread worker;
public:
    Synchronizer(Session& session, std::function<std::vector<Json>()> fetch, std::function<void(Token&)> flush, std::function<void(const std::string&)> status);
};
class CipherOutbox {
    std::filesystem::path root;
public:
    explicit CipherOutbox(std::filesystem::path root);
    void enqueue(const Json& revision);
    Json flush(const std::function<Json(const Json&)>& send);
};
enum class CaptureProtection { unsupported, advisory, enforced };
CaptureProtection capture_protection(bool enable, const std::function<bool(bool)>& platform = {});
}
