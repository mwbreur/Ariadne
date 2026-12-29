// src/know/memory_catalogue.cpp — impl of dd/know/memory_catalogue.hpp.
#include "dd/know/memory_catalogue.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <sstream>

#include "dd/core/fslock.hpp"
#include "dd/core/json.hpp"
#include "dd/core/par.hpp"
#include "dd/know/text.hpp"

namespace dd {
namespace know {

namespace {

constexpr size_t kParLines = 512;   // fewer cached rows than this are parsed in turn

std::string squash(const std::string& s) {
    std::string o;
    bool sp = false;
    for (char c : s) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            sp = !o.empty();
            continue;
        }
        if (sp) o.push_back(' ');
        sp = false;
        o.push_back(c);
    }
    return o;
}

}  // namespace

const std::vector<std::string>& MemoryCatalogue::prefixes() {
    static const std::vector<std::string> p = {"decision:", "bug:", "invariant:", "ops:", "fact:", "status:", "signal:", "feedback:", "user:", "reference:"};
    return p;
}

std::string MemoryCatalogue::gist_of_row(const std::string& content) {
    // the first paragraph that is prose: not a header line of the kind "fact: A skill was created"
    size_t pos = 0;
    while (pos < content.size()) {
        size_t e = content.find("\n\n", pos);
        if (e == std::string::npos) e = content.size();
        const std::string para = squash(content.substr(pos, e - pos));
        pos = e + 2;
        if (!para.empty()) return utf8_head(para, 400);
    }
    return "";
}

MemoryCatalogue::MemoryCatalogue(std::shared_ptr<context::Memory> mem, std::filesystem::path cache_file, size_t page_bytes)
    : mem_(std::move(mem)), cache_(std::move(cache_file)), page_bytes_(page_bytes) {}

void MemoryCatalogue::load_cache() {
    cache_loaded_ = true;
    if (cache_.empty()) return;
    std::ifstream in(cache_);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(std::move(line));
    // every line is its own JSON document: parsed on all cores, gathered in order
    std::vector<Row> parsed(lines.size());
    const long n = static_cast<long>(lines.size());
    [[maybe_unused]] const bool par = lines.size() >= kParLines;   // only the OpenMP clause reads it
#pragma omp parallel for schedule(static) num_threads(par ? core::par_threads() : 1) if (par)
    for (long i = 0; i < n; ++i) {
        try {
            const core::Json j = core::json_parse(lines[static_cast<size_t>(i)]);
            Row r;
            if (const core::Json* v = core::json_get(j, "id"); v && v->type == core::Json::Num) r.id = static_cast<long>(v->num);
            if (const core::Json* v = core::json_get(j, "label"); v && v->type == core::Json::Str) r.label = v->str;
            if (const core::Json* v = core::json_get(j, "gist"); v && v->type == core::Json::Str) r.gist = v->str;
            if (r.id > 0 && !r.label.empty()) parsed[static_cast<size_t>(i)] = std::move(r);
        } catch (...) {
        }
    }
    for (auto& r : parsed)
        if (r.id > 0) rows_[r.id] = std::move(r);
}

// The gists are the text of an encrypted store, in the clear: owner-only file in an owner-only directory, written whole.
void MemoryCatalogue::save_cache() const {
    if (cache_.empty()) return;
    std::error_code ec;
    const std::filesystem::path dir = cache_.parent_path();
    if (!dir.empty() && std::filesystem::create_directories(dir, ec))
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
    std::string text;
    for (const auto& [id, r] : rows_)
        text += core::json_dump(core::json_obj({{"id", std::make_shared<core::Json>(core::json_num(static_cast<double>(id)))},
                                                {"label", std::make_shared<core::Json>(core::json_str(r.label))},
                                                {"gist", std::make_shared<core::Json>(core::json_str(r.gist))}})) +
                "\n";
    const core::FileLock lk(core::lock_path_for(cache_));
    if (!lk.held()) return;
    const std::string tmp = cache_.string() + ".tmp-" + std::to_string(::getpid());
    ::unlink(tmp.c_str());   // a stale one from a crashed same-pid run: O_EXCL must win
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    const char* p = text.data();
    size_t left = text.size();
    bool ok = true;
    while (left > 0) {
        const ssize_t w = ::write(fd, p, left);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            ok = false;
            break;
        }
        p += w;
        left -= static_cast<size_t>(w);
    }
    ok = ok && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    if (!ok || ::rename(tmp.c_str(), cache_.c_str()) != 0) ::unlink(tmp.c_str());
}

void MemoryCatalogue::publish() {
    std::vector<Card> cards;
    auto snap = std::make_unique<Snapshot>();
    for (const auto& [id, r] : rows_) {
        Card c;
        c.uri.kind = Kind::Memory;
        c.uri.id = std::to_string(id);
        c.title = r.label;
        c.gist = r.gist;
        const size_t colon = r.label.find(':');
        c.group = colon == std::string::npos ? "other" : r.label.substr(0, colon);
        c.source = "maze";
        c.has_body = true;
        if (overlay_) {
            c.prior = overlay_->prior(c.uri);
            overlay_->learned_terms(c.uri, c.learned);
        }
        ++snap->by_group[c.group];
        cards.push_back(std::move(c));
    }
    snap->generation = gen_.fetch_add(1) + 1;
    published_overlay_v_ = overlay_ ? overlay_->version() : 0;
    snap->index = std::make_unique<Bm25f>(std::move(cards));
    snap_.publish(std::move(snap));
}

void MemoryCatalogue::preload() {
    if (cache_loaded_) return;
    load_cache();
    if (!rows_.empty()) publish();   // searchable at once, from what the last run knew
}

void MemoryCatalogue::refresh() {
    if (!mem_ || !mem_->configured()) return;
    preload();
    if (!mem_->up()) mem_->probe();

    std::map<long, std::string> live;   // id -> label, the maze now
    bool reached = true;
    size_t capped = 0;   // prefixes whose listing ran into the cap with more behind
    for (const auto& prefix : prefixes()) {
        bool complete = false;
        for (int off = 0; off < 6000; off += 200) {
            if (cancel_.load()) return;
            const auto page = mem_->labels(prefix, off, 200);
            if (page.empty() && off == 0 && !mem_->up()) {
                reached = false;
                break;
            }
            for (const auto& h : page) live[h.id] = h.label;
            if (page.size() < 200) {
                complete = true;
                break;
            }
        }
        if (!reached) break;
        if (!complete) ++capped;
    }
    if (reached) truncated_.store(capped);
    // a listing that came back far shorter than what we know is a pod that flaked mid-way, not a maze that lost its rows
    const bool short_listing = !rows_.empty() && live.size() < rows_.size() / 2;
    healthy_.store(reached && !live.empty() && !short_listing);
    if (!reached || live.empty() || short_listing) return;   // keep what we have

    bool changed = false;
    for (auto it = rows_.begin(); it != rows_.end();) {
        if (!live.count(it->first)) {
            it = rows_.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    std::vector<long> fresh;
    for (const auto& [id, label] : live)
        if (!rows_.count(id)) fresh.push_back(id);
    for (size_t i = 0; i < fresh.size(); i += 25) {
        if (cancel_.load()) break;   // what was fetched is kept and saved below
        const std::vector<long> batch(fresh.begin() + static_cast<long>(i), fresh.begin() + static_cast<long>(std::min(fresh.size(), i + 25)));
        for (const auto& h : mem_->get(batch)) {
            Row r;
            r.id = h.id;
            r.label = h.label;
            r.gist = gist_of_row(h.content);
            rows_[r.id] = std::move(r);
            changed = true;
        }
    }
    // a new overlay pass changes the priors and terms without changing a single row: the index must be rebuilt,
    // or the curated weights would sit in the overlay forever and never reach a score
    const bool overlay_moved = overlay_ && overlay_->version() != published_overlay_v_;
    if (changed || overlay_moved || snap_.empty()) {
        publish();
        if (changed) save_cache();
    }
}

uint64_t MemoryCatalogue::generation() const {
    const auto s = snap_.read();
    return s ? s->generation : 0;
}

size_t MemoryCatalogue::size() const {
    const auto s = snap_.read();
    return s ? s->index->size() : 0;
}

std::vector<Hit> MemoryCatalogue::search(const Query& q, int k) const {
    const auto s = snap_.read();
    return s ? s->index->search(q, k) : std::vector<Hit>{};
}

float MemoryCatalogue::idf(const std::string& term) const {
    const auto s = snap_.read();
    return s ? s->index->idf(term) : 0.0f;
}

std::optional<Body> MemoryCatalogue::open(const Uri& u) {
    if (u.kind != Kind::Memory || !mem_) return std::nullopt;
    long id = 0;
    try {
        id = std::stol(u.id);
    } catch (...) {
        return std::nullopt;
    }
    const auto rows = mem_->get({id});
    if (rows.empty() || rows[0].content.empty()) return std::nullopt;
    std::string text = "[" + rows[0].label + "]\n" + rows[0].content;
    return paginate(u, text, page_bytes_);
}

std::string MemoryCatalogue::map() const {
    const auto s = snap_.read();
    if (!s) return "";
    std::vector<std::pair<std::string, size_t>> groups(s->by_group.begin(), s->by_group.end());
    std::stable_sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string out = "memory " + std::to_string(s->index->size()) + " curated:";
    size_t n = 0;
    for (const auto& [g, k] : groups) {
        if (n++ == 6) break;
        out += (n == 1 ? " " : " · ") + g + " " + std::to_string(k);
    }
    return out;
}

}  // namespace know
}  // namespace dd
