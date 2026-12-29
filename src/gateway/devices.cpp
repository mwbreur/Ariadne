// src/gateway/devices.cpp — impl of dd/gateway/devices.hpp.

#include "dd/gateway/devices.hpp"

#include "dd/core/json.hpp"
#include "dd/gateway/crypto.hpp"

#include <sys/stat.h>

#include <sys/file.h>
#include <fcntl.h>   // ::open, O_* (glibc pulls it in through other headers; musl does not)
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <fstream>
#include <sstream>

namespace dd {
namespace gateway {

namespace fs = std::filesystem;
using core::Json;

bool Device::has(std::string_view scope) const {
    return std::find(scopes.begin(), scopes.end(), scope) != scopes.end();
}

const std::vector<std::string>& Devices::default_scopes() {
    static const std::vector<std::string> s{"chat", "memory", "tools"};
    return s;
}

bool Devices::known_scope(std::string_view scope) {
    return scope == "chat" || scope == "memory" || scope == "tools" || scope == "admin";
}

namespace {
// One writer at a time, across processes. `pair`, `revoke` and `--gateway-adopt` can run
// at once -- two shells, or the CLI while the gateway adopts -- and each reads the whole
// file, edits it, writes it. Without a lock the last writer overwrites the other's rows
// and a paired phone's token silently disappears.
struct FileLock {
    explicit FileLock(const fs::path& file) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        fd_ = ::open((file.string() + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ >= 0) ::flock(fd_, LOCK_EX);
    }
    ~FileLock() {
        if (fd_ >= 0) ::close(fd_);   // closing releases the lock
    }
    bool ok() const { return fd_ >= 0; }
    int fd_ = -1;
};
}  // namespace

std::vector<Device> Devices::list() const {
    std::vector<Device> out;
    std::ifstream f(file_);
    if (!f) return out;
    std::ostringstream s;
    s << f.rdbuf();
    Json doc;
    try { doc = core::json_parse(s.str()); } catch (const std::exception&) { return out; }
    const Json* arr = core::json_get(doc, "devices");
    if (!arr || arr->type != Json::Arr) return out;
    for (const auto& e : arr->arr) {
        if (!e || e->type != Json::Obj) continue;
        auto str = [&](const char* k) {
            const Json* v = core::json_get(*e, k);
            return v && v->type == Json::Str ? v->str : std::string();
        };
        Device d;
        d.id = str("id");
        d.name = str("name");
        d.token_sha256 = str("token_sha256");
        if (const Json* c = core::json_get(*e, "created"); c && c->type == Json::Num) d.created = static_cast<long long>(c->num);
        if (const Json* sc = core::json_get(*e, "scopes"); sc && sc->type == Json::Arr)
            for (const auto& x : sc->arr)
                if (x && x->type == Json::Str) d.scopes.push_back(x->str);
        if (!d.id.empty() && d.token_sha256.size() == 64) out.push_back(std::move(d));
    }
    return out;
}

std::optional<Device> Devices::by_token(std::string_view token) const {
    if (token.empty()) return std::nullopt;
    const std::string want = crypto::hex(crypto::sha256(token));
    std::optional<Device> hit;
    for (auto& d : list())
        if (crypto::equal(d.token_sha256, want) && !hit) hit = d;   // compare every row: no early exit to time
    return hit;
}

std::optional<Device> Devices::by_id(std::string_view id) const {
    for (auto& d : list())
        if (d.id == id) return d;
    return std::nullopt;
}

bool Devices::save(const std::vector<Device>& all, std::string& error) const {
    Json arr = core::json_arr();
    for (const auto& d : all) {
        Json sc = core::json_arr();
        for (const auto& s : d.scopes) core::arr_push(sc, core::json_str(s));
        Json o = core::json_obj();
        core::obj_set(o, "id", core::json_str(d.id));
        core::obj_set(o, "name", core::json_str(d.name));
        core::obj_set(o, "token_sha256", core::json_str(d.token_sha256));
        core::obj_set(o, "scopes", sc);
        core::obj_set(o, "created", core::json_num(static_cast<double>(d.created)));
        core::arr_push(arr, o);
    }
    Json doc = core::json_obj();
    core::obj_set(doc, "devices", arr);
    std::error_code ec;
    fs::create_directories(file_.parent_path(), ec);
    ::chmod(file_.parent_path().c_str(), 0700);
    // Two writers must not rename over each other's half-written temp.
    const fs::path tmp = file_.string() + ".tmp-" + std::to_string(::getpid()) + "-" +
                         crypto::hex(crypto::random_bytes(4));
    const std::string payload = core::json_dump(doc) + "\n";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { error = "cannot write " + tmp.string(); return false; }
    size_t off = 0;
    bool ok = true;
    while (off < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + off, payload.size() - off);
        if (n < 0) { if (errno == EINTR) continue; ok = false; break; }
        off += static_cast<size_t>(n);
    }
    if (ok) ok = ::fsync(fd) == 0;
    if (::close(fd) != 0) ok = false;
    if (!ok) { ::unlink(tmp.c_str()); error = "cannot write " + tmp.string(); return false; }
    fs::rename(tmp, file_, ec);
    if (ec) { ::unlink(tmp.c_str()); error = "cannot place " + file_.string() + ": " + ec.message(); return false; }
    return true;
}

std::optional<Device> Devices::add(const std::string& name, const std::vector<std::string>& scopes, std::string& token,
                                   std::string& error) {
    for (const auto& s : scopes)
        if (!known_scope(s)) { error = "unknown scope '" + s + "' (chat, memory, tools, admin)"; return std::nullopt; }
    if (token.empty()) token = crypto::hex(crypto::random_bytes(32));
    // Read, edit and write as one critical section: a row another process added just now
    // is in `all`, and ours cannot evict it.
    FileLock lock(file_);
    if (!lock.ok()) { error = "cannot lock " + file_.string() + ".lock"; return std::nullopt; }
    auto all = list();
    const std::string hash = crypto::hex(crypto::sha256(token));
    for (const auto& d : all)
        if (d.token_sha256 == hash) { error = "that token already belongs to device " + d.id; return std::nullopt; }
    Device d;
    d.id = "dev-" + crypto::hex(crypto::random_bytes(4));
    d.name = name.empty() ? d.id : name;
    d.token_sha256 = hash;
    d.scopes = scopes.empty() ? default_scopes() : scopes;
    d.created = static_cast<long long>(std::time(nullptr));
    all.push_back(d);
    if (!save(all, error)) return std::nullopt;
    return d;
}

namespace {
constexpr const char* kPairingName = "mazemaker pairing";
}

    std::optional<std::string> Devices::pairing_token(bool create, std::string& error) {
    // The read and the write are one critical section: two processes that both see an
    // empty pairing file each mint a token, and the file ends up naming whichever wrote
    // last -- the other QR code is a token whose row exists but is no longer advertised.
    FileLock lock(pairing_file());
    if (!lock.ok()) { error = "cannot lock " + pairing_file().string() + ".lock"; return std::nullopt; }
    {
        std::ifstream f(pairing_file());
        std::string token;
        std::getline(f, token);
        while (!token.empty() && (token.back() == '\r' || token.back() == ' ')) token.pop_back();
        if (!token.empty()) {
            if (by_token(token)) return token;
            // The file outlived its row (revoked): it is no longer a pairing token.
            if (!create) { error = "the pairing token was revoked; a new one is minted on the next /pair"; return std::nullopt; }
        } else if (!create) {
            error = "no pairing token yet";
            return std::nullopt;
        }
    }
    std::string token;
    if (!add(kPairingName, default_scopes(), token, error)) return std::nullopt;
    if (!set_pairing_token(token, error)) return std::nullopt;
    return token;
}

bool Devices::set_pairing_token(const std::string& token, std::string& error) {
    if (!by_token(token)) {
        std::string t = token;
        if (!add(kPairingName, default_scopes(), t, error)) return false;
    }
    std::error_code ec;
    fs::create_directories(pairing_file().parent_path(), ec);
    ::chmod(pairing_file().parent_path().c_str(), 0700);
    // Same rule as save(): a fixed temp name lets two writers rename over each other's
    // half-written file, and one rename then moves the other's bytes into place.
    const fs::path tmp = pairing_file().string() + ".tmp-" + std::to_string(::getpid()) + "-" +
                         crypto::hex(crypto::random_bytes(4));
    const std::string payload = token + "\n";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { error = "cannot write " + tmp.string(); return false; }
    size_t off = 0;
    bool ok = true;
    while (off < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + off, payload.size() - off);
        if (n < 0) { if (errno == EINTR) continue; ok = false; break; }
        off += static_cast<size_t>(n);
    }
    if (ok) ok = ::fsync(fd) == 0;
    if (::close(fd) != 0) ok = false;
    if (!ok) { ::unlink(tmp.c_str()); error = "cannot write " + tmp.string(); return false; }
    fs::rename(tmp, pairing_file(), ec);
    if (ec) { ::unlink(tmp.c_str()); error = "cannot place " + pairing_file().string() + ": " + ec.message(); return false; }
    return true;
}

bool Devices::revoke(std::string_view id, std::string& error) {
    // Same critical section as add: revoking must not clobber a row added concurrently.
    FileLock lock(file_);
    if (!lock.ok()) { error = "cannot lock " + file_.string() + ".lock"; return false; }
    auto all = list();
    // erase/remove_if, in that order: remove_if returns the first slot past the survivors,
    // which is NOT an end() iterator when something matched, so comparing it to end() is
    // undefined behaviour -- the size has already shrunk. Erasing the range from a
    // find_if hit to end() is worse: revoking the first device deletes every device after
    // it. Only rows with this id go; a miss is detected by the size, not the iterator.
    const size_t before = all.size();
    all.erase(std::remove_if(all.begin(), all.end(), [&](const Device& d) { return d.id == id; }), all.end());
    if (all.size() == before) { error = "no device " + std::string(id); return false; }
    return save(all, error);
}

}  // namespace gateway
}  // namespace dd
