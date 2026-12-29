// src/limbo/tune.cpp — `ariadne limbo tune`: stack.conf sized for this card by measuring it.
// Replaces the external llama-specbench sweep and mazemaker's stack-size.py (see tune.hpp).
#include "dd/limbo/tune.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include "dd/core/json.hpp"
#include "dd/limbo/afe.hpp"
#include "dd/limbo/bench.hpp"

namespace fs = std::filesystem;

namespace dd {
namespace limbo {
namespace tune {

using core::Json;

namespace {

std::optional<long> key_long(const Keys& k, const std::string& key) {
    const auto it = k.find(key);
    if (it == k.end() || it->second.empty()) return std::nullopt;
    char* end = nullptr;
    const long v = std::strtol(it->second.c_str(), &end, 10);
    if (end == it->second.c_str()) return std::nullopt;
    return v;
}

std::string why_nothing(const std::vector<Row>& rows, const Budget& b) {
    bool any_ok = false;
    std::optional<long> least;
    for (const auto& r : rows) {
        if (!r.ok) continue;
        any_ok = true;
        if (r.vram_used_mib && (!least || *r.vram_used_mib < *least)) least = r.vram_used_mib;
    }
    if (rows.empty()) return "nothing was measured";
    if (!any_ok) return "no candidate loaded — the last one said: " + rows.back().err;
    std::ostringstream o;
    o << "every candidate that loaded exceeds the card: " << b.card_mib << " MiB, " << b.others_mib
      << " MiB already in use, " << b.reserve_mib << " MiB reserved";
    if (least) o << "; the smallest took " << *least << " MiB";
    return o.str();
}

}  // namespace

std::vector<long> ctx_ladder(long top, long floor) {
    std::vector<long> out;
    if (top > 0) floor = std::min(floor, top);   // a context set below the floor on purpose is not raised
    long v = std::max(top, floor);
    bool first = true;
    while (v > floor) {
        out.push_back(first ? v : (v / 1024) * 1024);
        first = false;
        v /= 2;
    }
    out.push_back(floor);
    return out;
}

bool fits(const Row& r, const Budget& b) {
    if (!r.ok) return false;
    if (b.card_mib < 0 || !r.vram_used_mib) return true;
    return *r.vram_used_mib + b.others_mib + b.reserve_mib <= b.card_mib;
}

std::optional<size_t> choose_main(const std::vector<Row>& rows, const Budget& b, std::string& why) {
    std::optional<long> best_ctx;
    for (const auto& r : rows) {
        if (!fits(r, b)) continue;
        const auto ctx = key_long(r.keys, "MAIN_CTX");
        if (ctx && (!best_ctx || *ctx > *best_ctx)) best_ctx = ctx;
    }
    if (!best_ctx) { why = why_nothing(rows, b); return std::nullopt; }
    std::optional<size_t> pick;
    for (size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        if (!fits(r, b) || key_long(r.keys, "MAIN_CTX") != best_ctx) continue;
        if (!pick) { pick = i; continue; }
        const auto have = rows[*pick].decode_tps, cand = r.decode_tps;
        if (cand && (!have || *cand > *have)) pick = i;
    }
    return pick;
}

std::optional<size_t> choose_afe(const std::vector<Row>& rows, const Budget& b, std::string& why) {
    std::optional<size_t> pick;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!fits(rows[i], b)) continue;
        const auto n = key_long(rows[i].keys, "AFE_N_CPU_MOE");
        if (!n) continue;
        if (!pick || *n < *key_long(rows[*pick].keys, "AFE_N_CPU_MOE")) pick = i;
    }
    if (!pick) why = why_nothing(rows, b);
    return pick;
}

Keys derive_main(const Row& w) {
    Keys k = w.keys;
    // A context this small needs no KV staging, and an empty MAIN_KV_POOL is what turns it off;
    // a pool left over from a larger context would page a server that fits.
    if (const auto ctx = key_long(k, "MAIN_CTX"); ctx && *ctx <= 32768 && !k.count("MAIN_KV_POOL")) k["MAIN_KV_POOL"] = "";
    return k;
}

Keys derive_afe(const Row& w, const Budget& b) {
    Keys k;
    if (const auto it = w.keys.find("AFE_N_CPU_MOE"); it != w.keys.end()) k["AFE_N_CPU_MOE"] = it->second;
    // AFE refuses to start while more than this is in use: what the card holds beside it.
    if (b.card_mib > 0 && w.vram_used_mib) {
        const long block = b.card_mib - *w.vram_used_mib - b.reserve_mib;
        if (block > 0) k["AFE_VRAM_BLOCK_MIB"] = std::to_string(block);
    }
    return k;
}

std::string apply(const std::string& text, const Keys& keys, bool& changed) {
    auto line_for = [](const std::string& key, const std::string& value) {
        const bool quote = value.find_first_of(" \t#\"'") != std::string::npos;
        return key + "=" + (quote ? "\"" + value + "\"" : value);
    };
    std::istringstream in(text);
    std::string line, out;
    std::map<std::string, bool> seen;
    while (std::getline(in, line)) {
        size_t i = line.find_first_not_of(" \t");
        std::string body = i == std::string::npos ? "" : line.substr(i);
        if (body.rfind("export ", 0) == 0) body = body.substr(7);
        const size_t eq = body.find('=');
        if (!body.empty() && body[0] != '#' && eq != std::string::npos) {
            const std::string key = body.substr(0, eq);
            if (const auto it = keys.find(key); it != keys.end()) {
                out += line_for(key, it->second) + "\n";
                seen[key] = true;
                continue;
            }
        }
        out += line + "\n";
    }
    bool header = false;
    for (const auto& [key, value] : keys) {
        if (seen.count(key)) continue;
        if (!header) { out += "\n# sized for this card by `ariadne limbo tune`\n"; header = true; }
        out += line_for(key, value) + "\n";
    }
    // text without a trailing newline keeps none
    if (!text.empty() && text.back() != '\n' && !out.empty() && !header) out.pop_back();
    changed = out != text;
    return out;
}

std::vector<Row> search_main(const Runner& run, const std::vector<long>& ctxs, const std::vector<long>& n_maxes,
                             const Budget& b, bool has_draft, long current_n_max) {
    std::vector<Row> rows;
    std::optional<long> chosen;
    for (const long ctx : ctxs) {
        rows.push_back(run({{"MAIN_CTX", std::to_string(ctx)}}));
        if (fits(rows.back(), b)) { chosen = ctx; break; }
    }
    if (!chosen || !has_draft) return rows;
    for (const long n : n_maxes) {
        if (n == current_n_max) continue;   // the context's own row ran it
        rows.push_back(run({{"MAIN_CTX", std::to_string(*chosen)}, {"MAIN_DRAFT_N_MAX", std::to_string(n)}}));
    }
    return rows;
}

std::vector<Row> search_afe(const Runner& run, long max, const Budget& b) {
    std::vector<Row> rows;
    auto at = [&](long n) {
        rows.push_back(run({{"AFE_N_CPU_MOE", std::to_string(n)}}));
        return fits(rows.back(), b);
    };
    long hi = std::max(0L, max - max % 2);
    if (!at(hi)) return rows;           // everything on the CPU does not fit either: nothing will
    long lo = 0;                        // invariant: hi fits; nothing below lo is known to
    while (lo < hi) {
        long mid = (lo + hi) / 2;
        mid -= mid % 2;
        if (mid >= hi) break;
        if (at(mid)) hi = mid;
        else lo = mid + 2;
    }
    return rows;
}

// ---- the command ----------------------------------------------------------------------

namespace {

StackConf with(const StackConf& c, const Keys& k) {
    Values v = c.values();
    for (const auto& [key, value] : k) v[key] = value;
    return StackConf(v);
}

long card_total_mib() {
    if (which("nvidia-smi").empty()) return -1;
    std::string out;
    if (run_capture({"nvidia-smi", "--query-gpu=memory.total", "--format=csv,noheader,nounits"}, out, 10) != 0) return -1;
    return std::atol(out.c_str());
}

std::string gpu_label() {
    if (which("nvidia-smi").empty()) return "no NVIDIA GPU";
    std::string out;
    if (run_capture({"nvidia-smi", "--query-gpu=name", "--format=csv,noheader"}, out, 5) != 0) return "unknown GPU";
    out = out.substr(0, out.find('\n'));
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string keys_label(const Keys& k) {
    std::string s;
    for (const auto& [key, value] : k) s += (s.empty() ? "" : " ") + key + "=" + value;
    return s;
}

void fill_from(Row& r, const bench::Digest& d, long before) {
    if (d.ok && d.decode_tps) {
        r.ok = true;
        r.decode_tps = d.decode_tps;
        r.ttft_s = d.ttft_s;
        if (d.drafts_offered && *d.drafts_offered > 0 && d.drafts_accepted)
            r.accept_pct = 100.0 * *d.drafts_accepted / *d.drafts_offered;
    } else {
        r.err = d.err.empty() ? "it loaded but produced nothing" : d.err;
    }
    const long after = afe::vram_used_mib();
    if (before >= 0 && after >= 0) r.vram_used_mib = std::max(0L, after - before);
}

void report(const Stack& s, const Row& r) {
    std::ostringstream o;
    o << "  " << keys_label(r.keys) << "  ";
    if (!r.ok) {
        s.out().warn(o.str() + "did not run", "— " + r.err);
        return;
    }
    char buf[160];
    std::snprintf(buf, sizeof buf, "%.1f tok/s", *r.decode_tps);
    o << buf;
    if (r.vram_used_mib) o << ", " << *r.vram_used_mib << " MiB";
    if (r.accept_pct) { std::snprintf(buf, sizeof buf, ", draft accepted %.0f%%", *r.accept_pct); o << buf; }
    s.out().line(o.str());
}

Json row_json(const Row& r) {
    Json j = core::json_obj();
    Json k = core::json_obj();
    for (const auto& [key, value] : r.keys) core::obj_set(k, key, core::json_str(value));
    core::obj_set(j, "keys", k);
    core::obj_set(j, "ok", core::json_bool(r.ok));
    if (!r.err.empty()) core::obj_set(j, "error", core::json_str(r.err));
    if (r.decode_tps) core::obj_set(j, "decode_tps", core::json_num(*r.decode_tps));
    if (r.ttft_s) core::obj_set(j, "ttft_s", core::json_num(*r.ttft_s));
    if (r.accept_pct) core::obj_set(j, "draft_accept_pct", core::json_num(*r.accept_pct));
    if (r.vram_used_mib) core::obj_set(j, "vram_used_mib", core::json_num(static_cast<double>(*r.vram_used_mib)));
    return j;
}

// The last line the server wrote: "CUDA error: out of memory (ctx-size=262144)" says more than
// "it died".
std::string last_log_line(const std::string& path) {
    std::ifstream in(path);
    std::string line, last;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) last = line;
    }
    return last.size() > 200 ? last.substr(0, 200) + "…" : last;
}

std::string stamp() {
    char buf[32];
    const std::time_t t = std::time(nullptr);
    std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", std::localtime(&t));
    return buf;
}

}  // namespace

int cmd_tune(const Stack& s, const Options& o) {
    if (o.target != "main" && o.target != "afe") {
        s.out().bad("tune what? '" + o.target + "'", "— ariadne limbo tune [main|afe]");
        return 2;
    }
    const StackConf c = s.conf(true, false);

    // Never two models: a measurement beside another server measures both.
    std::vector<std::string> up = afe::stack_serving(s, c);
    if (afe::serving(s, c)) up.push_back("afe");
    if (!up.empty()) {
        std::string list;
        for (const auto& u : up) list += (list.empty() ? "" : ", ") + u;
        s.out().bad("something is serving: " + list,
                    "— tune starts the model itself, once per candidate; stop it first: ariadne limbo stop"
                    + std::string(afe::serving(s, c) ? " / ariadne limbo afe stop" : ""));
        return 1;
    }

    Budget b;
    b.reserve_mib = std::max(0L, o.reserve_mib);
    b.card_mib = card_total_mib();
    const long before = afe::vram_used_mib();
    b.others_mib = std::max(0L, before);

    Out quiet;
    quiet.quiet = true;
    const Stack qs(s.paths(), quiet);   // builds launch lines without repeating their notes per candidate
    const char* key_env = std::getenv("ARIADNE_BENCH_API_KEY");
    const std::string bench_key = key_env ? key_env : "";

    std::vector<Row> rows;
    std::optional<size_t> win;
    std::string why;
    Keys write;

    if (o.target == "main") {
        const std::string profile = o.profile.empty() ? s.default_profile(c) : o.profile;
        if (profile != "dense") {
            s.out().bad("tune sizes the dense profile (llama-server)",
                        "— '" + profile + "' keeps its own settings; pass --profile dense, or set MAIN_PROFILE=dense");
            return 1;
        }
        if (qs.main_launch(c, profile).model.empty()) {
            s.out().bad("the main model is not on disk", "— ariadne limbo setup");
            return 1;
        }
        const auto [host, port] = c.host_port("main");
        const std::string url = "http://" + probe_addr(host) + ":" + std::to_string(port);
        const bool has_draft = !c.str("MAIN_DRAFT_FILE").empty()
                               && !model_path(c.str("MAIN_DRAFT_REPO"), c.str("MAIN_DRAFT_FILE"), s.paths()).empty();
        const std::vector<long> ctxs = o.ctx.empty() ? ctx_ladder(c.integer("MAIN_CTX", 131072)) : o.ctx;
        s.out().section("Tuning main (" + gpu_label() + ")");
        if (b.card_mib > 0)
            s.out().dim("  card " + std::to_string(b.card_mib) + " MiB, " + std::to_string(b.others_mib) + " MiB in use, "
                        + std::to_string(b.reserve_mib) + " MiB reserved");
        else
            s.out().warn("no nvidia-smi", "— VRAM is not measured; a context that loads counts as fitting");
        s.out().dim("  one load per candidate; interrupted, it may leave main running: ariadne limbo stop");
        const Runner run = [&](const Keys& k) {
            Row r;
            r.keys = k;
            const StackConf cc = with(c, k);
            const Launch l = qs.main_launch(cc, profile);
            s.out().dim("  loading " + keys_label(k) + " …");
            if (!qs.start_one("main", l)) { r.err = "failed to launch"; report(s, r); return r; }
            if (!qs.wait_ready("main", host, port, 900)) {
                const bool died = !pid_alive(qs.pid_of("main"));
                const std::string said = last_log_line(qs.log_file("main"));
                r.err = (died ? "the server exited while loading" : "not ready within 15 minutes")
                        + std::string(said.empty() ? "" : ": " + said) + " (ariadne limbo logs main)";
                qs.stop_one("main");
                report(s, r);
                return r;
            }
            fill_from(r, bench::probe(url, bench_key, "ariadne", 256, 600000), before);
            qs.stop_one("main");
            report(s, r);
            return r;
        };
        rows = search_main(run, ctxs, {1, 2, 3, 4}, b, has_draft, c.integer("MAIN_DRAFT_N_MAX", 2));
        win = choose_main(rows, b, why);
        if (win) {
            write = derive_main(rows[*win]);
            if (rows[*win].accept_pct && *rows[*win].accept_pct < 40.0)
                s.out().warn("the draft accepted only " + std::to_string(static_cast<int>(*rows[*win].accept_pct)) + "% of its tokens",
                             "— it costs nearly what it saves on this card");
        }
    } else {
        if (afe::model(c, s.paths()).empty()) {
            s.out().bad("the AFE model is not on disk", "— ariadne limbo afe fetch");
            return 1;
        }
        const auto [ah, ap] = afe::host_port(c);
        const std::string url = "http://" + afe::probe_host(c) + ":" + std::to_string(ap);
        const long max = std::max(2L, c.integer("AFE_TUNE_MAX_CPU_MOE", 64));
        s.out().section("Tuning the AFE model (" + gpu_label() + ")");
        if (b.card_mib > 0)
            s.out().dim("  card " + std::to_string(b.card_mib) + " MiB, " + std::to_string(b.others_mib) + " MiB in use, "
                        + std::to_string(b.reserve_mib) + " MiB reserved");
        else
            s.out().warn("no nvidia-smi", "— VRAM is not measured; the fewest CPU layers that load count as fitting");
        s.out().dim("  one load per candidate; interrupted, it may leave the AFE model running: ariadne limbo afe stop");
        const Runner run = [&](const Keys& k) {
            Row r;
            r.keys = k;
            Keys kk = k;
            kk["AFE_VRAM_BLOCK_MIB"] = "0";   // the block is what this sizes: not consulted while measuring
            const StackConf cc = with(c, kk);
            s.out().dim("  loading " + keys_label(k) + " …");
            const auto [ok, reason] = afe::start(qs, cc, 900);
            if (!ok) {
                const std::string said = last_log_line(qs.log_file(afe::kName));
                r.err = reason + (said.empty() ? "" : ": " + said);
                qs.stop_one(afe::kName);
                report(s, r);
                return r;
            }
            fill_from(r, bench::probe(url, afe::api_key(), afe::get(cc, "AFE_ALIAS"), 256, 600000), before);
            qs.stop_one(afe::kName);
            report(s, r);
            return r;
        };
        rows = search_afe(run, max, b);
        win = choose_afe(rows, b, why);
        if (win) write = derive_afe(rows[*win], b);
    }

    // the measurements, whatever came of them
    std::error_code ec;
    const fs::path dir = s.paths().home / "bench";
    fs::create_directories(dir, ec);
    const fs::path out = dir / ("tune-" + o.target + "-" + stamp() + ".json");
    {
        Json doc = core::json_obj();
        core::obj_set(doc, "target", core::json_str(o.target));
        core::obj_set(doc, "gpu", core::json_str(gpu_label()));
        core::obj_set(doc, "card_mib", core::json_num(static_cast<double>(b.card_mib)));
        core::obj_set(doc, "others_mib", core::json_num(static_cast<double>(b.others_mib)));
        core::obj_set(doc, "reserve_mib", core::json_num(static_cast<double>(b.reserve_mib)));
        Json arr = core::json_arr();
        for (const auto& r : rows) core::arr_push(arr, row_json(r));
        core::obj_set(doc, "rows", arr);
        if (win) core::obj_set(doc, "winner", core::json_num(static_cast<double>(*win)));
        std::ofstream(out, std::ios::trunc) << core::json_dump(doc) << "\n";
    }
    s.out().dim("  measurements: " + out.string());

    if (!win) {
        s.out().bad("nothing to write", "— " + why);
        return 1;
    }
    s.out().ok("winner: " + keys_label(rows[*win].keys));
    std::ifstream in(s.paths().conf());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    bool changed = false;
    const std::string next = apply(text, write, changed);
    if (!changed) {
        s.out().ok("stack.conf already holds it");
        return 0;
    }
    if (o.dry_run) {
        s.out().note("--dry-run: stack.conf left as it is; it would get " + keys_label(write));
        return 0;
    }
    const fs::path bak = s.paths().conf().string() + ".bak-" + stamp();
    fs::copy_file(s.paths().conf(), bak, fs::copy_options::overwrite_existing, ec);
    if (ec) { s.out().bad("could not keep a copy of stack.conf", "— " + ec.message() + "; nothing written"); return 1; }
    const fs::path tmp = s.paths().conf().string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << next;
        f.flush();
        if (!f) {
            std::error_code rec;
            fs::remove(tmp, rec);
            s.out().bad("could not write stack.conf");
            return 1;
        }
    }
    fs::rename(tmp, s.paths().conf(), ec);
    if (ec) {
        std::error_code rec;
        fs::remove(tmp, rec);
        s.out().bad("could not write stack.conf", "— " + ec.message());
        return 1;
    }
    s.out().ok("stack.conf sized for this card", "— " + keys_label(write) + " (before: " + bak.filename().string() + ")");
    return 0;
}

}  // namespace tune
}  // namespace limbo
}  // namespace dd
