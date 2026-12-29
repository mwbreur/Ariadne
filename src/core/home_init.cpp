// dd::core::init_config — a fresh home gets a config.yaml (the embedded reference, or a copy of one).
#include "dd/core/home.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

namespace dd {
namespace core {

bool init_config(const Home& h, const std::string& from, std::string* why) {
    std::error_code ec;
    if (std::filesystem::exists(h.config(), ec)) {
        if (why) *why = h.config().string() + " exists";
        return false;
    }
    std::string text;
    if (!from.empty()) {
        std::ifstream in(from, std::ios::binary);
        if (!in) {
            if (why) *why = "cannot read " + from;
            return false;
        }
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } else {
        text = default_config();
    }
    std::filesystem::create_directories(h.root, ec);
    if (ec) {
        if (why) *why = "cannot create " + h.root.string() + ": " + ec.message();
        return false;
    }
    const std::string tmpl = (h.root / ".config.yaml.tmp-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = ::mkstemp(buf.data());
    if (fd < 0) {
        if (why) *why = "cannot write " + h.config().string();
        return false;
    }
    size_t off = 0;
    while (off < text.size()) {
        const ssize_t n = ::write(fd, text.data() + off, text.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(buf.data());
            if (why) *why = "cannot write " + h.config().string();
            return false;
        }
        off += static_cast<size_t>(n);
    }
    const bool synced = ::fsync(fd) == 0;
    const bool closed = ::close(fd) == 0;
    if (!synced || !closed) {
        ::unlink(buf.data());
        if (why) *why = "cannot write " + h.config().string();
        return false;
    }
    std::error_code rec;
    std::filesystem::rename(buf.data(), h.config(), rec);
    if (rec) {
        ::unlink(buf.data());
        if (why) *why = "cannot install " + h.config().string() + ": " + rec.message();
        return false;
    }
    return true;
}

}  // namespace core
}  // namespace dd
