// dd/agent/tape_window.cpp — one agent's tape window: the transcript it sends,
// and the direct adjustment that keeps it inside the server's window.
#include "dd/agent/tape_window.hpp"

#include <cctype>
#include <cstdlib>
#include <algorithm>

#include "dd/core/message.hpp"

namespace dd::agent {

namespace {
// The error text with its line breaks folded: the parser reads numbers, not layout.
std::string squash(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    bool space = false;
    for (const char c : s) {
        const bool ws = c == '\n' || c == '\r' || c == '\t' || c == ' ';
        if (ws) { if (!space && !o.empty()) o += ' '; space = true; }
        else { o += c; space = false; }
    }
    return o;
}
std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

long parse_pos_after(const std::string& t, const std::string& key, size_t from = 0) {
    const size_t k = t.find(key, from);
    if (k == std::string::npos) return -1;
    const size_t b = k + key.size();
    size_t e = b;
    while (e < t.size() && std::isdigit(static_cast<unsigned char>(t[e]))) ++e;
    if (e == b) return -1;
    char* end = nullptr;
    const long v = std::strtol(t.substr(b, e - b).c_str(), &end, 10);
    return (end && *end == '\0' && v >= 0) ? v : -1;
}

constexpr const char* kCollapseMarker = " — the tape window was adjusted directly; the steps above collapsed.";

bool is_collapse_note(const core::Message& m) {
    return m.role == "user" && m.content.find(kCollapseMarker) != std::string::npos;
}
}  // namespace

// ---- the server's refusal for the window ----
// One parser for the shapes the servers and proxies emit. The engine's compaction
// and this window read the same numbers, so they live in one place.
bool parse_window_refusal(const std::string& what, long* prompt, long* window) {
    const std::string t = to_lower(squash(what));
    if (t.empty()) return false;
    long p = -1, w = -1;

    // limbo's K/V pool: "the prompt needs 5888 positions, the K/V pool holds 4096
    // positions in all and the other slots take 1024 of them"
    if (t.find("the prompt needs ") != std::string::npos && t.find("positions") != std::string::npos &&
        t.find("holds ") != std::string::npos) {
        p = parse_pos_after(t, "the prompt needs ");
        const long total = parse_pos_after(t, "k/v pool holds ");
        w = total >= 0 ? total : parse_pos_after(t, "holds ");
        if (p > 0 && w > 0) {
            if (prompt) *prompt = p;
            if (window) *window = w;
            return true;
        }
    }

    // limbo's window refusal: "the prompt has 16384 tokens, the context holds 8192"
    {
        p = parse_pos_after(t, "the prompt has ");
        w = parse_pos_after(t, "context holds ");
        if (p > 0 && w > 0) {
            if (prompt) *prompt = p;
            if (window) *window = w;
            return true;
        }
    }

    // A provider's: "request exceeds the context window: prompt (N tokens) ... in
    // the context (M)".
    if (t.find("exceeds the context window") != std::string::npos ||
        t.find("maximum context length") != std::string::npos ||
        t.find("too long") != std::string::npos ||
        t.find("too large") != std::string::npos ||
        (t.find("context window") != std::string::npos && t.find("token") != std::string::npos)) {
        p = parse_pos_after(t, "prompt (");
        if (p < 0) p = parse_pos_after(t, "request (");
        if (p < 0) p = parse_pos_after(t, "prompt is ");
        w = parse_pos_after(t, "in the context (");
        if (w < 0) w = parse_pos_after(t, "context size (");
        if (w < 0) w = parse_pos_after(t, "context is ");
        if (p >= 0 && w > 0) {
            if (prompt) *prompt = p;
            if (window) *window = w;
            return true;
        }
    }
    return false;
}

// ---- the window ----
void TapeWindow::push(core::Message m) { items_.push_back(std::move(m)); }

long TapeWindow::estimate() const {
    long n = 0;
    for (const auto& m : items_) {
        n += static_cast<long>(m.content.size() + m.reasoning.size()) / 4 + 4;
        for (const auto& tc : m.tool_calls)
            n += static_cast<long>(tc.name.size() + tc.arguments.size()) / 4 + 8;
        n += static_cast<long>(m.images.size()) * 256;
    }
    return n;
}

long TapeWindow::limit() const {
    // A refusal at the edge means the prompt left the answer no room, so a sized
    // window aims under the server's by a margin rather than at it. The next
    // refusal re-sizes and adjusts again; the margin is self-correcting.
    return window_ > 0 ? std::max(0L, window_ - 1024) : 0;
}

bool TapeWindow::on_refusal(const std::string& what) {
    long p = 0, w = 0;
    if (!parse_window_refusal(what, &p, &w)) return false;
    prompt_seen_ = p;
    window_ = w;
    return true;
}

bool TapeWindow::adjust() {
    const size_t n = items_.size();
    if (n < 2) return false;

    // The live tail: the tool results of the group in flight, and the assistant
    // call that opened it. Everything before is history the window may collapse.
    size_t tail = n;
    while (tail > 1 && items_[tail - 1].role == "tool") --tail;
    if (tail > 1 && items_[tail - 1].role == "assistant" && items_[tail - 1].has_tool_calls()) --tail;

    // The floor: the standing prompt (the first message), every anchor (a user
    // message -- the question, or the request a refusal must not erase), and the
    // live tail.
    std::vector<std::string> gone_names;
    std::size_t steps = 0;
    std::size_t prior_steps = 0;
    for (size_t i = 1; i < tail; ++i) {
        if (is_collapse_note(items_[i])) {
            const long prev = parse_pos_after(items_[i].content, "The session ran ");
            if (prev > 0) prior_steps += static_cast<size_t>(prev);
            continue;
        }
        if (items_[i].role == "user") continue;
        if (items_[i].role == "assistant")
            for (const auto& tc : items_[i].tool_calls) gone_names.push_back(tc.name);
        ++steps;
    }
    if (steps == 0) return false;
    const std::size_t total_steps = prior_steps + steps;

    // The line that names what ran: merges any prior collapse note into one line so notes never stack.
    std::string line = "The session ran " + std::to_string(total_steps) + " step";
    if (total_steps != 1) line += "s";
    if (!gone_names.empty()) {
        line += " (tools: ";
        for (size_t i = 0; i < gone_names.size(); ++i) {
            if (i) line += ", ";
            line += gone_names[i];
        }
        line += ")";
    }
    line += kCollapseMarker;

    std::vector<core::Message> next;
    next.reserve(n - steps + 1);
    next.push_back(items_[0]);
    core::Message note;
    note.role = "user";
    note.content = std::move(line);
    next.push_back(std::move(note));
    for (size_t i = 1; i < tail; ++i)
        if (items_[i].role == "user" && !is_collapse_note(items_[i])) next.push_back(items_[i]);
    for (size_t i = tail; i < n; ++i) next.push_back(items_[i]);
    items_ = std::move(next);
    return true;
}

bool TapeWindow::keep_within() {
    if (window_ <= 0) return false;
    if (estimate() <= limit()) return false;
    return adjust();
}

}  // namespace dd::agent