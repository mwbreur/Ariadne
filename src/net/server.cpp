// src/net/server.cpp — impl of dd/net/server.hpp.

#include "dd/net/server.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef DD_NO_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

namespace dd {
namespace net {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

}  // namespace

const char* reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "Status";
    }
}

std::string Request::header(std::string_view name) const {
    for (const auto& [k, v] : headers)
        if (k == name) return v;
    return "";
}

Parse parse_request(std::string_view raw, Request& out, size_t max_body) {
    const size_t head_end = raw.find("\r\n\r\n");
    if (head_end == std::string_view::npos) return raw.size() > (64u << 10) ? Parse::Bad : Parse::Incomplete;
    std::string_view head = raw.substr(0, head_end);

    const size_t line_end = head.find("\r\n");
    std::string_view line = head.substr(0, line_end);
    const size_t sp1 = line.find(' ');
    const size_t sp2 = sp1 == std::string_view::npos ? sp1 : line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) return Parse::Bad;
    Request r;
    r.method = std::string(line.substr(0, sp1));
    r.target = std::string(line.substr(sp1 + 1, sp2 - sp1 - 1));
    if (line.substr(sp2 + 1).rfind("HTTP/1.", 0) != 0 || r.target.empty() || r.target[0] != '/') return Parse::Bad;
    const size_t q = r.target.find('?');
    r.path = r.target.substr(0, q);
    if (q != std::string::npos) r.query = r.target.substr(q + 1);

    size_t content_length = 0;
    std::string_view rest = line_end == std::string_view::npos ? std::string_view{} : head.substr(line_end + 2);
    while (!rest.empty()) {
        const size_t e = rest.find("\r\n");
        std::string_view h = rest.substr(0, e);
        rest = e == std::string_view::npos ? std::string_view{} : rest.substr(e + 2);
        const size_t colon = h.find(':');
        if (colon == std::string_view::npos || colon == 0) return Parse::Bad;
        std::string name = lower(trim(h.substr(0, colon)));
        std::string value(trim(h.substr(colon + 1)));
        if (name == "content-length") {
            if (value.empty() || value.size() > 12) return Parse::Bad;
            for (char c : value)
                if (!std::isdigit(static_cast<unsigned char>(c))) return Parse::Bad;
            content_length = std::stoull(value);
        } else if (name == "transfer-encoding") {
            return Parse::Bad;   // chunked request bodies: no agent client sends them
        }
        r.headers.emplace_back(std::move(name), std::move(value));
    }
    if (content_length > max_body) return Parse::TooLarge;
    const size_t body_at = head_end + 4;
    if (raw.size() < body_at + content_length) return Parse::Incomplete;
    r.body = std::string(raw.substr(body_at, content_length));
    out = std::move(r);
    return Parse::Done;
}

Conn::~Conn() {
#ifndef DD_NO_TLS
    if (ssl_) {
        SSL_shutdown(static_cast<SSL*>(ssl_));   // close_notify; the peer may already be gone
        SSL_free(static_cast<SSL*>(ssl_));
    }
#endif
    if (fd_ >= 0) {
        ::shutdown(fd_, SHUT_WR);
        ::close(fd_);
    }
}

bool Conn::write_all(std::string_view bytes) {
    while (ok_ && !bytes.empty()) {
#ifndef DD_NO_TLS
        if (ssl_) {
            const int n = SSL_write(static_cast<SSL*>(ssl_), bytes.data(), static_cast<int>(std::min<size_t>(bytes.size(), 1u << 30)));
            if (n <= 0) { ok_ = false; break; }
            bytes.remove_prefix(static_cast<size_t>(n));
            continue;
        }
#endif
        const ssize_t n = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok_ = false; break; }
        bytes.remove_prefix(static_cast<size_t>(n));
    }
    return ok_;
}

bool Conn::respond(int status, std::string_view content_type, std::string_view body) {
    if (headers_sent_) return false;
    headers_sent_ = true;
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) + "\r\n";
    head += "Content-Type: " + std::string(content_type) + "\r\n";
    head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    head += "Connection: close\r\n\r\n";
    return write_all(head) && write_all(body);
}

bool Conn::sse_begin() {
    if (headers_sent_) return false;
    headers_sent_ = true;
    return write_all("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                     "Cache-Control: no-cache\r\nConnection: close\r\n\r\n");
}

bool Conn::stream_begin(int status, std::string_view content_type) {
    if (headers_sent_) return false;
    headers_sent_ = true;
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) + "\r\n";
    head += "Content-Type: " + std::string(content_type) + "\r\n";
    head += "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
    return write_all(head);
}

bool Conn::sse_data(std::string_view data) {
    std::string ev;
    ev.reserve(data.size() + 8);
    ev += "data: ";
    ev += data;
    ev += "\n\n";
    return write_all(ev);
}

Server::Server(std::string host, int port, Handler handler, size_t max_body)
    // Not make_shared: Rig is a private nested type, so std::construct_at -- instantiated
    // outside Server -- cannot reach its constructor and the translation unit fails to
    // compile. `new Rig{…}` is constructed here, inside Server, and shared_ptr owns it.
    : host_(std::move(host)), port_(port),
      rig_(std::shared_ptr<Rig>(new Rig{std::move(handler), max_body, nullptr})) {}

Server::~Server() {
    if (listen_fd_ >= 0) ::close(listen_fd_);
}

bool Server::listen(std::string& error) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    addrinfo* res = nullptr;
    const std::string port = std::to_string(port_);
    if (const int rc = ::getaddrinfo(host_.c_str(), port.c_str(), &hints, &res); rc != 0) {
        error = std::string("resolve ") + host_ + ": " + gai_strerror(rc);
        return false;
    }
    for (addrinfo* a = res; a; a = a->ai_next) {
        const int fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (::bind(fd, a->ai_addr, a->ai_addrlen) == 0 && ::listen(fd, 16) == 0) {
            listen_fd_ = fd;
            sockaddr_storage bound{};
            socklen_t len = sizeof bound;
            if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &len) == 0)
                port_ = ntohs(bound.ss_family == AF_INET6
                                  ? reinterpret_cast<sockaddr_in6*>(&bound)->sin6_port
                                  : reinterpret_cast<sockaddr_in*>(&bound)->sin_port);
            break;
        }
        error = std::string("bind ") + host_ + ":" + port + ": " + std::strerror(errno);
        ::close(fd);
    }
    ::freeaddrinfo(res);
    if (listen_fd_ < 0 && error.empty()) error = "no address to bind for " + host_;
    return listen_fd_ >= 0;
}

bool Server::set_tls(void* ssl_ctx) {
#ifndef DD_NO_TLS
    // OpenSSL writes through the socket's write(), which MSG_NOSIGNAL never reaches: a peer
    // that hangs up after its handshake (the app's certificate fetch does exactly that) would
    // raise SIGPIPE and end the whole process. Ignored, a dead peer is a failed write instead.
    std::signal(SIGPIPE, SIG_IGN);
    rig_->tls = ssl_ctx;
    return ssl_ctx != nullptr;
#else
    (void)ssl_ctx;
    return false;
#endif
}

void Server::serve(const std::atomic<int>& stop) {
    while (stop.load(std::memory_order_relaxed) == 0) {
        pollfd p{listen_fd_, POLLIN, 0};
        const int rc = ::poll(&p, 1, 200);
        if (rc <= 0 || !(p.revents & POLLIN)) continue;
        sockaddr_storage from{};
        socklen_t from_len = sizeof from;
        const int fd = ::accept4(listen_fd_, reinterpret_cast<sockaddr*>(&from), &from_len, SOCK_CLOEXEC);
        if (fd < 0) continue;
        char text[INET6_ADDRSTRLEN] = "";
        if (from.ss_family == AF_INET)
            ::inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&from)->sin_addr, text, sizeof text);
        else if (from.ss_family == AF_INET6)
            ::inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(&from)->sin6_addr, text, sizeof text);
        std::string peer = text;
        if (peer.rfind("::ffff:", 0) == 0) peer = peer.substr(7);   // a v4 client on a dual-stack socket
        constexpr int kMaxConcurrentConns = 128;
        if (rig_->live.load(std::memory_order_acquire) >= kMaxConcurrentConns) {
            ::close(fd);
            continue;
        }
        rig_->live.fetch_add(1, std::memory_order_acq_rel);
        try {
            std::thread([fd, peer = std::move(peer), rig = rig_] {
                try {
                    handle(fd, peer, rig);
                } catch (...) {}
                rig->live.fetch_sub(1, std::memory_order_acq_rel);
            }).detach();
        } catch (...) {
            rig_->live.fetch_sub(1, std::memory_order_acq_rel);
            ::close(fd);
        }
    }
    // A connection still streaming a turn ends when the turn does; the owner
    // interrupts the agent before it sets `stop`. That is the contract, but a handler
    // that ignores it must not be able to hold the process open forever.
    const auto grace = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (rig_->live.load(std::memory_order_acquire) > 0 && std::chrono::steady_clock::now() < grace)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (rig_->live.load(std::memory_order_acquire) > 0)
        std::fprintf(stderr, "ariadne serve: %d connection(s) still open after 5s; exiting with them\n",
                     rig_->live.load(std::memory_order_acquire));
}

std::atomic<uint64_t>& tls_handshake_fails() {
    static std::atomic<uint64_t> n{0};
    return n;
}

void Server::handle(int fd, const std::string& peer, std::shared_ptr<Rig> rig) {
    timeval tv{30, 0};   // a client that stops sending mid-request (or mid-handshake) does not hold a thread
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    // The same bound on writing: a peer that stops reading would otherwise park this
    // thread in send() for as long as it likes, `stop` notwithstanding.
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    void* ssl = nullptr;
#ifndef DD_NO_TLS
    if (rig->tls) {
        SSL* s = SSL_new(static_cast<SSL_CTX*>(rig->tls));
        if (!s) { ::close(fd); return; }
        SSL_set_fd(s, fd);
        if (SSL_accept(s) != 1) {   // a scanner, a client that does not pin us, plain HTTP on the TLS port
            ERR_clear_error();
            // W13: never silent. A phone holding a stale pin fails here exactly
            // like a port scanner — before, both vanished with the socket. Count
            // every failure (surfaced unauthenticated on the gateway's /health);
            // log at most one line per 10 s so a scan cannot flood the journal.
            const auto hs_n = tls_handshake_fails().fetch_add(1, std::memory_order_relaxed) + 1;
            static std::atomic<int64_t> last_hs_log{0};
            const int64_t now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
            int64_t prev = last_hs_log.load(std::memory_order_relaxed);
            if (now_ns - prev > 10'000'000'000LL && last_hs_log.compare_exchange_strong(prev, now_ns))
                std::fprintf(stderr,
                             "ariadne serve: TLS handshake failed from %s — peer does not trust this "
                             "certificate (%llu since start; stale pin on a phone? run: mazemaker chain-doctor)\n",
                             peer.c_str(), static_cast<unsigned long long>(hs_n));
            SSL_free(s);
            ::close(fd);
            return;
        }
        ssl = s;
    }
#endif
    Conn conn(fd, ssl);
    std::string raw;
    char buf[16384];
    Request req;
    for (;;) {
        ssize_t n;
#ifndef DD_NO_TLS
        if (ssl) n = SSL_read(static_cast<SSL*>(ssl), buf, sizeof buf);
        else
#endif
            n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR && !ssl) continue;
        if (n <= 0) return;
        raw.append(buf, static_cast<size_t>(n));
        switch (parse_request(raw, req, rig->max_body)) {
            case Parse::Incomplete: continue;
            case Parse::Bad: conn.json(400, R"({"error":{"message":"malformed request"}})"); return;
            case Parse::TooLarge: conn.json(413, R"({"error":{"message":"request body too large"}})"); return;
            case Parse::Done: break;
        }
        break;
    }
    req.peer = peer;
    req.tls = ssl != nullptr;
    try {
        rig->handler(req, conn);
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "ariadne serve: %s %s: %s\n", req.method.c_str(), req.path.c_str(), ex.what());
        conn.json(500, R"({"error":{"message":"internal error, see the server log"}})");
    }
}

}  // namespace net
}  // namespace dd
