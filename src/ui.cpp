// src/ui.cpp — impl of dd/ui.hpp: cell grid, minimal-diff truecolor blit,
// skin theme, transcript cards, fixed panel layout.
#include "dd/ui.hpp"
#include "dd/core/config.hpp"
#include "dd/core/json.hpp"
#include "dd/tools/ansi_strip.hpp"
#include "dd/ui_markdown.hpp"
#include "dd/ui_simd.hpp"

#include <algorithm>
#include <clocale>
#include <cctype>
#include <cmath>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ctime>
#include <limits>
#include <thread>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace dd {
namespace ui {

namespace {

constexpr char32_t kSentinel = 0x110000;   // never a glyph: forces a repaint
// Below these a parallel region costs more than it saves (and wakes threads
// on a box whose cores belong to the model).
constexpr size_t kParCells = 1u << 15;
constexpr int kParDirty = 4096, kParBlocks = 8;

int par_threads() {
#ifdef _OPENMP
    return std::min(8, omp_get_max_threads());
#else
    return 1;
#endif
}
constexpr char32_t kSpin[] = {U'⠋', U'⠙', U'⠹', U'⠸', U'⠼', U'⠴', U'⠦', U'⠧', U'⠇', U'⠏'};

char32_t decode(const std::string& s, size_t& i) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) { ++i; return b0; }
    const int len = (b0 & 0xE0) == 0xC0 ? 2 : (b0 & 0xF0) == 0xE0 ? 3 : (b0 & 0xF8) == 0xF0 ? 4 : 0;
    if (len == 0 || i + static_cast<size_t>(len) > s.size()) { ++i; return 0xFFFD; }
    char32_t v = b0 & (0x7Fu >> len);
    for (int k = 1; k < len; ++k) {
        const unsigned char b = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
        if ((b & 0xC0) != 0x80) { ++i; return 0xFFFD; }
        v = (v << 6) | (b & 0x3Fu);
    }
    // RFC 3629: no overlongs, no surrogates, nothing past U+10FFFF (U+110000 is kSentinel: it must never be a glyph)
    const char32_t least = len == 2 ? 0x80 : len == 3 ? 0x800 : 0x10000;
    if (v < least || (v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF) { ++i; return 0xFFFD; }
    i += static_cast<size_t>(len);
    return v;
}

void encode(std::string& o, char32_t c) {
    if (c < 0x80) {
        o.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
        o.push_back(static_cast<char>(0xC0 | (c >> 6)));
        o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        o.push_back(static_cast<char>(0xE0 | (c >> 12)));
        o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else {
        o.push_back(static_cast<char>(0xF0 | (c >> 18)));
        o.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
}

// Cards with a body worth copying; notes, rules and the wire line are chrome.
bool copyable(Kind k) {
    return k == Kind::User || k == Kind::Say || k == Kind::Tool || k == Kind::Error || k == Kind::Reason ||
           k == Kind::Memory;
}

// Escapes and control bytes out, tabs to spaces.
std::string clean(const std::string& s) {
    std::string t = dd::tools::sanitize_display_text(s);
    std::string o;
    o.reserve(t.size());
    for (char c : t) {
        if (c == '\t') o += "    ";
        else o.push_back(c);
    }
    return o;
}

// Longest prefix of s that fits in w columns.
std::string cut(const std::string& s, int w) {
    int used = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = i;
        const int cw = cp_width(decode(s, j));
        if (used + cw > w) break;
        used += cw;
        i = j;
    }
    return s.substr(0, i);
}

std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(' ');
    if (b == std::string::npos) return "";
    return s.substr(b, s.find_last_not_of(' ') - b + 1);
}

// A streaming card keeps at most kLiveMax bytes; past it the oldest go (to kLiveKeep, so the cut is rare), never mid-character.
constexpr size_t kLiveMax = 512u << 10, kLiveKeep = 448u << 10;

void cap_live(std::string& t) {
    if (t.size() <= kLiveMax) return;
    size_t cut = t.size() - kLiveKeep;
    while (cut < t.size() && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) ++cut;
    t.erase(0, cut);
}

std::string hhmmss() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char b[16];
    std::strftime(b, sizeof b, "%H:%M:%S", &tm);
    return b;
}

std::string fmt_ms(double ms) {
    char b[32];
    if (ms < 1) return "<1ms";
    if (ms < 10) std::snprintf(b, sizeof b, "%.1fms", ms);
    else if (ms < 1000) std::snprintf(b, sizeof b, "%.0fms", ms);
    else if (ms < 60000) std::snprintf(b, sizeof b, "%.1fs", ms / 1000);
    else std::snprintf(b, sizeof b, "%dm%02ds", static_cast<int>(ms / 60000), static_cast<int>(std::fmod(ms / 1000, 60)));
    return b;
}

bool repdigit_six(int n) {
    if (n <= 0) return false;
    for (; n > 0; n /= 10)
        if (n % 10 != 6) return false;
    return true;
}

std::string fmt_tok(long n) {
    if (n < 1000) return std::to_string(n);
    char b[32];
    std::snprintf(b, sizeof b, "%.1fk", static_cast<double>(n) / 1000);
    return b;
}

// Tokens in one streamed delta. A delta is whatever bytes the endpoint handed over in one SSE
// chunk, so counting deltas is not counting tokens: a server that batches five tokens into one
// chunk would show 1. The estimate is the usual ~4 characters per token, charged per word-run so
// a punctuation-heavy run is not billed a token per mark. An estimate, never shown as a fact:
// `≈` while the call runs, and the endpoint's own number replaces it the moment the call ends.
static long approx_tokens(const std::string& s) {
    long t = 0;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r')) ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\n' && s[j] != '\t' && s[j] != '\r') ++j;
        if (j > i) t += static_cast<long>((j - i + 3) / 4);
        i = j;
    }
    return t;
}

std::string group(long n) {   // 1009800 -> "1,009,800"; integers, no locale involved
    const std::string d = std::to_string(n < 0 ? 0 : n);
    std::string o;
    for (size_t i = 0; i < d.size(); ++i) {
        if (i && (d.size() - i) % 3 == 0) o += ',';
        o += d[i];
    }
    return o;
}

std::string fmt_bytes(long n) {
    char b[32];
    if (n < 1024) return std::to_string(n) + " B";
    if (n < (1 << 20)) std::snprintf(b, sizeof b, "%.1f KB", static_cast<double>(n) / 1024.0);
    else std::snprintf(b, sizeof b, "%.1f MB", static_cast<double>(n) / (1024.0 * 1024.0));
    return b;
}

std::string fmt1(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", v);
    return b;
}

int to256(unsigned r, unsigned g, unsigned b) {
    auto q = [](unsigned v) { return v < 48 ? 0 : v < 115 ? 1 : static_cast<int>((v - 35) / 40); };
    return 16 + 36 * q(r) + 6 * q(g) + q(b);
}

uint32_t tri(uint32_t a, uint32_t b, uint32_t c, double t) {
    return t < 0.5 ? mix(a, b, t * 2) : mix(b, c, (t - 0.5) * 2);
}

// `key="v"  n=3` from a JSON object; anything else as given.
std::string flat_args(const std::string& raw, int val_w) {
    bool repaired = false;
    const core::Json j = core::json_parse_args(raw, repaired);
    if (j.type != core::Json::Obj) return raw;  // not an object at all: show it as given
    std::string o;
    for (const auto& [k, v] : j.obj) {
        if (!o.empty()) o += "  ";
        o += k + "=";
        if (v && v->type == core::Json::Str) o += "\"" + clip(v->str, val_w) + "\"";
        else if (v) o += clip(core::json_dump(*v), val_w);
    }
    if (o.empty()) o = "{}";
    if (repaired) o += "  …cut";  // the model stopped mid-value: no half-values shown
    return o;
}

// A shell call's command is code, not a value: run_terminal's `cmd` comes out of the key="v" row
// so the card can paint it in the shell's own grammar (echo, grep, pipes, quotes, $VARS) instead
// of one muted string. `rest` is every other argument, flattened as flat_args would. Empty when
// the call carries no string `cmd` -- the card then shows flat_args as it always did.
std::string shell_cmd(const std::string& raw, int val_w, std::string& rest) {
    rest.clear();
    bool repaired = false;
    const core::Json j = core::json_parse_args(raw, repaired);
    if (j.type != core::Json::Obj) return {};
    const core::Json* c = core::json_get(j, "cmd");
    if (!c || c->type != core::Json::Str || c->str.empty()) return {};
    for (const auto& [k, v] : j.obj) {
        if (k == "cmd" || !v) continue;
        if (!rest.empty()) rest += "  ";
        rest += k + "=";
        if (v->type == core::Json::Str) rest += "\"" + clip(v->str, val_w) + "\"";
        else rest += clip(core::json_dump(*v), val_w);
    }
    if (repaired) rest += rest.empty() ? "…cut" : "  …cut";
    return clip(c->str, val_w);
}

// What a result actually carried. The counts come from the reply's own accounting
// (tools/shell.cpp, tools/fs_tools.cpp), so a cut is reported by the tool that made
// it. Inferring one from how much the card happened to render would report the
// card's verbosity as the tool's cap -- the old claim in docs/PARITY.md.
struct ResultFacts {
    bool err = false;
    std::string body;
    long produced = 0, kept = 0, dropped = 0;   // bytes: command produced / model got / cut
    long lines_total = 0, lines_shown = 0, lines_dropped = 0, lines_cut = 0;
    long resume = 0;                            // fs next_offset: the line a continuation starts at
    bool scan_capped = false;                   // total_lines is a floor, not a fact
};

ResultFacts result_facts(const std::string& raw) {
    ResultFacts f;
    std::string s = raw;
    bool err = false;
    try {
        const core::Json j = core::json_parse(raw);
        if (j.type == core::Json::Obj) {
            const auto num = [&](const char* k) -> long {
                const core::Json* v = core::json_get(j, k);
                return v && v->type == core::Json::Num ? static_cast<long>(v->num) : 0;
            };
            const core::Json* e = core::json_get(j, "error");
            const core::Json* out = core::json_get(j, "stdout");
            const core::Json* content = core::json_get(j, "content");
            const core::Json* entries = core::json_get(j, "entries");
            const core::Json* is_err = core::json_get(j, "isError");
            if (e && e->type == core::Json::Str) {
                err = true;
                s = "error: " + e->str;
            } else if (out && out->type == core::Json::Str) {
                const core::Json* ex = core::json_get(j, "exit");
                s = "exit " + std::to_string(ex ? static_cast<long>(ex->num) : 0) + " · " + out->str;
                err = ex && ex->num != 0;
                // The budget's own split, not stdout's length: the truncation marker is
                // appended to stdout, so stdout.size() is kept + marker and would not
                // reconcile against produced - dropped.
                f.produced = num("output_bytes");
                f.dropped = num("bytes_dropped");
                f.kept = f.produced > 0 ? f.produced - f.dropped : static_cast<long>(out->str.size());
            } else if (content && content->type == core::Json::Str) {
                s = content->str;
                f.kept = static_cast<long>(content->str.size());
                f.lines_total = num("total_lines");
                f.lines_shown = num("lines");
                f.lines_dropped = num("lines_dropped");
                f.lines_cut = num("lines_cut");
                f.resume = num("next_offset");
                if (const core::Json* c = core::json_get(j, "total_lines_capped"); c && c->type == core::Json::Bool)
                    f.scan_capped = c->b;
            } else if (content && content->type == core::Json::Arr) {
                s.clear();
                for (const auto& part : content->arr)
                    if (part)
                        if (const core::Json* t = core::json_get(*part, "text"); t && t->type == core::Json::Str)
                            s += (s.empty() ? "" : "\n") + t->str;
                err = is_err && is_err->type == core::Json::Bool && is_err->b;
            } else if (entries && entries->type == core::Json::Arr) {
                s = std::to_string(entries->arr.size()) + " entries:";
                for (const auto& p : entries->arr)
                    if (p && p->type == core::Json::Str) {
                        const size_t sl = p->str.find_last_of('/');
                        s += " " + (sl == std::string::npos ? p->str : p->str.substr(sl + 1));
                    }
            } else {
                s = core::json_dump(j);
            }
        }
    } catch (...) {
    }
    std::string o;   // blank lines carry nothing in two rows
    size_t i = 0;
    while (i <= s.size()) {
        size_t nl = s.find('\n', i);
        if (nl == std::string::npos) nl = s.size();
        std::string line = s.substr(i, nl - i);
        if (line.find_first_not_of(" \t\r") != std::string::npos) o += (o.empty() ? "" : "\n") + line;
        i = nl + 1;
    }
    f.err = err;
    f.body = o;
    return f;
}

// The part of a tool result worth a glance; .first = it is an error.
std::pair<bool, std::string> preview(const std::string& raw) {
    const ResultFacts f = result_facts(raw);
    return {f.err, f.body};
}

bool failed_result(const std::string& raw) {
    return preview(raw).first;
}

// The header's truth about a result: what the tool cut, riding the status so even a
// folded card says it was cut. Forms run from most descriptive to tightest and the
// first one that fits the budget wins; empty means nothing fits, so the header keeps
// its timing and the accounting rows carry the number. A clipped "✓ done · …" is not
// a degraded datum -- it is a lie with an ellipsis.
std::string loss_datum(const ResultFacts& f, Verbosity v, int budget) {
    std::vector<std::string> forms;
    if (f.dropped > 0) {
        if (v == Verbosity::Verbose) forms.push_back(group(f.dropped) + " bytes dropped");
        forms.push_back(fmt_bytes(f.dropped) + " dropped");
        forms.push_back(fmt_bytes(f.dropped) + " cut");
    } else if (f.lines_dropped > 0) {
        forms.push_back(group(f.lines_dropped) + " lines dropped");
        forms.push_back(group(f.lines_dropped) + " lines cut");
        forms.push_back(group(f.lines_dropped) + " cut");
    } else if (f.lines_cut > 0) {
        forms.push_back(group(f.lines_cut) + " lines byte-cut");
        forms.push_back(group(f.lines_cut) + " cut");
    }
    for (const auto& form : forms)
        if (text_width(form) <= budget) return form;
    return {};
}

// The full split, verbose only: what reached the model, what the tool produced, and
// where a continuation starts. An error result gets nothing -- an error card already
// says what failed, and its bytes are not a truncated payload.
std::string result_account(const ResultFacts& f) {
    if (f.err) return {};
    std::string s;
    if (f.produced > 0)
        s = group(f.kept) + " of " + group(f.produced) + " bytes reached the model · " + group(f.dropped) + " dropped";
    else if (!f.body.empty())
        s = group(f.kept) + " bytes · whole result shown";
    else
        s = "empty result";
    if (f.lines_total > 0) {
        if (!s.empty()) s += " · ";
        s += group(f.lines_shown) + " of " + group(f.lines_total) + " lines";
        if (f.lines_dropped > 0)
            s += " · " + group(f.lines_dropped) + " dropped · continue at offset " +
                 group(f.resume > 0 ? f.resume : f.lines_shown + 1);
        if (f.lines_cut > 0) s += " · " + group(f.lines_cut) + " lines byte-cut";
        if (f.scan_capped) s += " · line total is a floor";
    }
    return s;
}

// The three-row ARIADNE mark, one column of space between letters.
const char* const kLogo[3] = {
    "╔═╗ ╔═╗ ╔═╗ ╔═╗ ╔╦╗ ╦ ╦ ╔═╗",
    "╠═╣ ╠═╝ ║║  ╠═╣  ║║ ║╱║ ║╣ ",
    "╩ ╩ ║ ╩ ╚═╝ ╩ ╩ ═╩╝ ╩ ╩ ╚═╝",
};

}  // namespace

// ---------------- text ----------------

uint32_t mix(uint32_t a, uint32_t b, double t) {
    if (a == kNone) return b;
    if (b == kNone) return a;
    t = std::clamp(t, 0.0, 1.0);
    auto ch = [&](int sh) {
        const double x = static_cast<double>((a >> sh) & 0xFF), y = static_cast<double>((b >> sh) & 0xFF);
        return static_cast<uint32_t>(std::lround(x + (y - x) * t)) << sh;
    };
    return rgb(ch(16) | ch(8) | ch(0));
}

namespace {
bool ensure_utf8_ctype() {
    static const bool ok = []() {
        if (const char* cur = std::setlocale(LC_CTYPE, nullptr); cur && (std::strstr(cur, "UTF-8") || std::strstr(cur, "utf8")))
            return true;
        if (const char* loc = std::setlocale(LC_CTYPE, ""); loc && (std::strstr(loc, "UTF-8") || std::strstr(loc, "utf8")))
            return true;
        if (std::setlocale(LC_CTYPE, "C.UTF-8")) return true;
        if (std::setlocale(LC_CTYPE, "en_US.UTF-8")) return true;
        return false;
    }();
    return ok;
}
}  // namespace

int cp_width(char32_t c) {
    if (c >= 0x20 && c < 0x7F) return 1;
    if (c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) return 0;
    // Combining marks, zero-width joiners, BiDi override/isolate controls, and variation selectors.
    if ((c >= 0x300 && c <= 0x36F) || c == 0x061C || (c >= 0x0610 && c <= 0x061A) ||
        (c >= 0x064B && c <= 0x065F) || c == 0x0670 || (c >= 0x06D6 && c <= 0x06ED) ||
        (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF) ||
        (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) ||
        (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE00 && c <= 0xFE0F) ||
        c == 0xFEFF || (c >= 0xE0100 && c <= 0xE01EF))
        return 0;
    if (ensure_utf8_ctype()) {
        const int w = ::wcwidth(static_cast<wchar_t>(c));
        if (w >= 0 && w <= 2) return w;
    }
    if ((c >= 0x1100 && c <= 0x115F) || c == 0x2329 || c == 0x232A || (c >= 0x2E80 && c <= 0x303E) ||
        (c >= 0x3041 && c <= 0x33FF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
        (c >= 0xA000 && c <= 0xA4CF) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) ||
        (c >= 0xFE10 && c <= 0xFE19) || (c >= 0xFE30 && c <= 0xFE6B) || (c >= 0xFF00 && c <= 0xFF60) ||
        (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x1F000 && c <= 0x1F6FF) || (c >= 0x1F900 && c <= 0x1FAFF) ||
        (c >= 0x20000 && c <= 0x3FFFD))
        return 2;
    return 1;
}

int text_width(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size();) {
        if (const size_t run = simd::ascii_run(s.data() + i, s.size() - i)) {
            n += simd::ascii_printable(s.data() + i, run);
            i += run;
            continue;
        }
        n += static_cast<size_t>(cp_width(decode(s, i)));
    }
    return static_cast<int>(n);
}

std::u32string from_utf8(const std::string& s) {
    std::u32string o(s.size(), U'\0');   // never more codepoints than bytes
    size_t n = 0;
    for (size_t i = 0; i < s.size();) {
        if (const size_t run = simd::ascii_run(s.data() + i, s.size() - i)) {
            simd::widen_ascii(s.data() + i, run, o.data() + n);
            i += run;
            n += run;
            continue;
        }
        o[n++] = decode(s, i);
    }
    o.resize(n);
    return o;
}

std::string to_utf8(const std::u32string& s) {
    std::string o;
    o.reserve(s.size());
    for (char32_t c : s) encode(o, c);
    return o;
}

// wrap, plus how many rows the cap did not show. One pass: wrap to full width-corrected
// rows, then take the head and mark the cut the same way wrap() does. A cap that reports
// nothing is a cap that reads as "that is the whole result".
std::vector<std::string> wrap_rows(const std::string& s, int width, int max_rows, long& hidden) {
    auto lines = wrap(s, width, 0);
    hidden = 0;
    if (max_rows > 0 && static_cast<int>(lines.size()) > max_rows) {
        hidden = static_cast<long>(lines.size()) - max_rows;
        lines.resize(static_cast<size_t>(max_rows));
        lines.back() = cut(lines.back(), std::max(1, width - 1)) + "…";
    }
    return lines;
}

std::vector<std::string> wrap(const std::string& s, int width, int max_rows) {
    width = std::max(1, width);
    std::vector<std::string> out;
    std::u32string line;
    int lw = 0, brk = -1;   // brk: index of the last space in line
    auto emit = [&] {
        std::u32string l = line;
        while (!l.empty() && l.back() == U' ') l.pop_back();
        out.push_back(to_utf8(l));
        line.clear();
        lw = 0;
        brk = -1;
    };
    for (char32_t c : from_utf8(clean(s))) {
        if (c == U'\n') { emit(); continue; }
        const int cw = cp_width(c);
        if (cw == 0) continue;
        if (lw + cw > width) {
            if (c == U' ') { emit(); continue; }
            if (brk > 0) {
                std::u32string rest = line.substr(static_cast<size_t>(brk) + 1);
                line.resize(static_cast<size_t>(brk));
                emit();
                line = rest;
                for (char32_t r : line) lw += cp_width(r);
            } else {
                emit();
            }
            if (lw + cw > width) emit();
        }
        line.push_back(c);
        lw += cw;
        if (c == U' ') brk = static_cast<int>(line.size()) - 1;
    }
    emit();
    while (out.size() > 1 && out.back().empty()) out.pop_back();
    if (max_rows > 0 && static_cast<int>(out.size()) > max_rows) {
        out.resize(static_cast<size_t>(max_rows));
        out.back() = cut(out.back(), width - 1) + "…";
    }
    return out;
}

std::string clip(const std::string& s, int width) {
    std::string one = clean(s);
    std::replace(one.begin(), one.end(), '\n', ' ');
    if (text_width(one) <= width) return one;
    if (width <= 0) return "";
    return cut(one, width - 1) + "…";
}

std::string sgr(const Style& st, bool truecolor) {
    std::string s = "\x1b[0";
    if (st.at & kBold) s += ";1";
    if (st.at & kDim) s += ";2";
    if (st.at & kItalic) s += ";3";
    if (st.at & kUnder) s += ";4";
    if (st.at & kStrike) s += ";9";
    auto col = [&](uint32_t c, bool fg) {
        if (c == kNone) return;
        const unsigned r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
        if (truecolor)
            s += std::string(fg ? ";38;2;" : ";48;2;") + std::to_string(r) + ";" + std::to_string(g) + ";" + std::to_string(b);
        else
            s += std::string(fg ? ";38;5;" : ";48;5;") + std::to_string(to256(r, g, b));
    };
    col(st.fg, true);
    col(st.bg, false);
    s += 'm';
    return s;
}

// ---------------- Canvas ----------------

Canvas::Canvas(int w, int h)
    : w_(std::max(0, w)), h_(std::max(0, h)),
      cells_(static_cast<size_t>(std::max(0, w)) * static_cast<size_t>(std::max(0, h))) {}

void Canvas::put(int x, int y, char32_t ch, Style st) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    int cw = cp_width(ch);
    if (cw == 0) return;
    if (cw == 2 && x + 1 >= w_) { ch = U' '; cw = 1; }
    Cell& c = ref(x, y);
    if (c.ch == 0 && x > 0) ref(x - 1, y).ch = U' ';                 // split a wide glyph's right half
    if (cp_width(c.ch) == 2 && x + 1 < w_) ref(x + 1, y).ch = U' ';  // overwrote its left half
    c = Cell{ch, st};
    if (cw == 2) {
        Cell& r = ref(x + 1, y);
        if (cp_width(r.ch) == 2 && x + 2 < w_) ref(x + 2, y).ch = U' ';
        r = Cell{0, st};
    }
}

int Canvas::text(int x, int y, const std::string& s, Style st, int max_w) {
    const int limit = max_w < 0 ? w_ : std::min(w_, x + max_w);
    int cx = x;
    for (size_t i = 0; i < s.size();) {
        char32_t c = decode(s, i);
        if (c == U'\t') c = U' ';
        const int cw = cp_width(c);
        if (cw == 0) continue;
        if (cx + cw > limit) break;
        put(cx, y, c, st);
        cx += cw;
    }
    return cx - x;
}

int Canvas::gradient(int x, int y, const std::string& s, uint32_t a, uint32_t b, uint32_t c, uint32_t at) {
    const int total = std::max(1, text_width(s) - 1);
    int cx = x;
    for (size_t i = 0; i < s.size();) {
        const char32_t ch = decode(s, i);
        const int cw = cp_width(ch);
        if (cw == 0) continue;
        if (cx + cw > w_) break;
        put(cx, y, ch, Style{tri(a, b, c, static_cast<double>(cx - x) / total), kNone, at});
        cx += cw;
    }
    return cx - x;
}

void Canvas::fill(int x, int y, int w, int h, Style st, char32_t ch) {
    const int x0 = std::max(0, x), x1 = std::min(w_, x + w);
    const int y0 = std::max(0, y), y1 = std::min(h_, y + h);
    if (x0 >= x1) return;
    const Cell c{ch, st};
    for (int j = y0; j < y1; ++j) {
        if (ref(x0, j).ch == 0 && x0 > 0) ref(x0 - 1, j).ch = U' ';
        if (cp_width(ref(x1 - 1, j).ch) == 2 && x1 < w_) ref(x1, j).ch = U' ';
        Cell* row = &ref(x0, j);
#pragma omp simd
        for (int i = 0; i < x1 - x0; ++i) row[i] = c;
    }
}

void Canvas::box(int x, int y, int w, int h, Style b, bool rounded) {
    if (w < 2 || h < 2) return;
    for (int i = 1; i < w - 1; ++i) {
        put(x + i, y, U'─', b);
        put(x + i, y + h - 1, U'─', b);
    }
    for (int j = 1; j < h - 1; ++j) {
        put(x, y + j, U'│', b);
        put(x + w - 1, y + j, U'│', b);
    }
    put(x, y, rounded ? U'╭' : U'┌', b);
    put(x + w - 1, y, rounded ? U'╮' : U'┐', b);
    put(x, y + h - 1, rounded ? U'╰' : U'└', b);
    put(x + w - 1, y + h - 1, rounded ? U'╯' : U'┘', b);
}

int Canvas::title(int x, int y, const std::string& label, Style label_st, Style border) {
    put(x, y, U'┤', border);
    put(x + 1, y, U' ', label_st);
    const int n = text(x + 2, y, label, label_st);
    put(x + 2 + n, y, U' ', label_st);
    put(x + 3 + n, y, U'├', border);
    return n + 4;
}

int Canvas::title_right(int right, int y, const std::string& label, Style label_st, Style border) {
    return title(right - (text_width(label) + 4), y, label, label_st, border);
}

void Canvas::blit(const Canvas& src, int sy, int dx, int dy, int rows) {
    const int sx0 = std::max(0, -dx);
    const int dx0 = std::max(0, dx);
    const int cols = std::min(src.w() - sx0, w_ - dx0);
    if (cols <= 0) return;
    for (int r = 0; r < rows; ++r) {
        const int ty = dy + r, fy = sy + r;
        if (ty < 0 || ty >= h_ || fy < 0 || fy >= src.h()) continue;
        // Clear any split wide glyph at the left or right blit edge.
        if (dx0 > 0 && cp_width(ref(dx0 - 1, ty).ch) == 2) ref(dx0 - 1, ty).ch = U' ';
        if (dx0 + cols < w_ && ref(dx0 + cols, ty).ch == 0) ref(dx0 + cols, ty).ch = U' ';
        for (int i = 0; i < cols; ++i) ref(dx0 + i, ty) = src.at(sx0 + i, fy);
        if (cp_width(ref(dx0 + cols - 1, ty).ch) == 2 && (dx0 + cols >= w_ || sx0 + cols < src.w()))
            ref(dx0 + cols - 1, ty).ch = U' ';
    }
}

std::string Canvas::row_text(int y) const {
    std::string o;
    if (y < 0 || y >= h_) return o;
    for (int x = 0; x < w_; ++x)
        if (at(x, y).ch != 0) encode(o, at(x, y).ch);
    while (!o.empty() && o.back() == ' ') o.pop_back();
    return o;
}

std::string Canvas::to_ansi(bool color, bool truecolor) const {
    std::string o;
    for (int y = 0; y < h_; ++y) {
        int end = w_;
        while (end > 0 && at(end - 1, y).ch == U' ' && at(end - 1, y).st.bg == kNone) --end;
        Style cur;
        bool styled = false;
        for (int x = 0; x < end; ++x) {
            const Cell& c = at(x, y);
            if (c.ch == 0) continue;
            if (color && (!styled || !(c.st == cur))) {
                o += sgr(c.st, truecolor);
                cur = c.st;
                styled = true;
            }
            encode(o, c.ch);
        }
        if (styled) o += "\x1b[0m";
        o += '\n';
    }
    return o;
}

// ---------------- Frame ----------------

Frame::Frame(int w, int h) : Canvas(w, h) {}

// Pass 1 diffs the grid with the widest SIMD unit; pass 2 encodes the dirty
// rows, each self-contained (own cursor move + SGR), so rows go to OpenMP
// threads when a frame is big and are joined in order.
namespace {
bool allow_complex_scripts() {
    static const bool allow = []() {
        const char* v = std::getenv("ARIADNE_ALLOW_COMPLEX_SCRIPTS");
        return v && v[0] != 0 && std::strcmp(v, "0") != 0;
    }();
    return allow;
}

bool is_complex_script(char32_t c) {
    return (c >= 0x0590 && c <= 0x109F) ||   // Hebrew, Arabic, Syriac, Indic, Thai, Lao, Tibetan, Myanmar
           (c >= 0x1780 && c <= 0x18AF) ||   // Khmer, Mongolian
           (c >= 0xFB1D && c <= 0xFDFF) ||   // Hebrew/Arabic Presentation Forms A
           (c >= 0xFE70 && c <= 0xFEFC);     // Arabic Presentation Forms B
}
}  // namespace

std::string Frame::present(bool truecolor) {
    if (w_ <= 0 || h_ <= 0) return {};
    std::string head;
    if (full_ || prev_.size() != cells_.size()) {
        prev_.assign(cells_.size(), Cell{kSentinel, Style{}});
        head = "\x1b[0m\x1b[2J";
        full_ = false;
    }
    const size_t n = cells_.size();
    std::vector<char> dirty(n);
    std::vector<int> per_row(static_cast<size_t>(h_));
    int total = 0;
#pragma omp parallel for schedule(static) reduction(+ : total) if (n >= kParCells) num_threads(par_threads())
    for (int y = 0; y < h_; ++y) {
        per_row[static_cast<size_t>(y)] = simd::diff_cells(&cells_[idx(0, y)], &prev_[idx(0, y)], w_, &dirty[idx(0, y)]);
        total += per_row[static_cast<size_t>(y)];
    }

    std::vector<std::string> rows(static_cast<size_t>(h_));
#pragma omp parallel for schedule(dynamic, 2) if (total >= kParDirty) num_threads(par_threads())
    for (int y = 0; y < h_; ++y) {
        if (per_row[static_cast<size_t>(y)] == 0) continue;
        char* d = &dirty[idx(0, y)];
        for (int x = 1; x < w_; ++x)
            if (d[x] && at(x, y).ch == 0) d[x - 1] = 1;   // a wide glyph repaints from its left half
        std::string& out = rows[static_cast<size_t>(y)];
        out.reserve(static_cast<size_t>(per_row[static_cast<size_t>(y)]) * 24);
        int cx = -1;
        Style cur;
        bool styled = false;
        for (int x = 0; x < w_; ++x) {
            if (!d[x]) continue;
            const Cell& c = at(x, y);
            if (c.ch == 0) continue;
            if (cx != x) out += "\x1b[" + std::to_string(y + 1) + ";" + std::to_string(x + 1) + "H";
            if (!styled || !(c.st == cur)) {
                out += sgr(c.st, truecolor);
                cur = c.st;
                styled = true;
            }
            const char32_t draw_ch = (!allow_complex_scripts() && is_complex_script(c.ch)) ? char32_t(0x00B7) : c.ch;
            encode(out, draw_ch);
            // Re-anchor cursor after non-ASCII (except box/block drawing) so terminal-specific
            // Unicode width or BiDi differences (CJK, Arabic, emoji) can never shift TUI borders.
            const bool fast_ascii_or_box = draw_ch < 0x80 || (draw_ch >= 0x2500 && draw_ch <= 0x259F);
            cx = fast_ascii_or_box ? (x + cp_width(draw_ch)) : -1;
            if (cx >= w_) cx = -1;   // pending wrap: position explicitly next time
        }
        if (styled) out += "\x1b[0m";
    }
    if (n > 0) std::memcpy(prev_.data(), cells_.data(), n * sizeof(Cell));

    size_t bytes = head.size();
    for (const auto& r : rows) bytes += r.size();
    std::string out;
    out.reserve(bytes);
    out += head;
    for (const auto& r : rows) out += r;
    return out;
}

// ---------------- Theme ----------------

// ---------------- Palette contrast ----------------
//
// A skin is data, and data can be wrong in a way the harness has no excuse for: #FFFFFF text on
// #FFFFFF ground paints nothing. The theme's own filled background is the only colour a skin
// claims about the terminal, so it is the ground every foreground is measured against. Hues are
// pushed away from that ground rather than replaced — the skin keeps its palette, it only stops
// being invisible. Counting what moved is the point: a reconciled palette is a fact worth saying.
double Theme::luminance(uint32_t c) {
    auto chan = [&](unsigned v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * chan((c >> 16) & 0xFF) + 0.7152 * chan((c >> 8) & 0xFF) + 0.0722 * chan(c & 0xFF);
}

double Theme::contrast(uint32_t a, uint32_t b) {
    const double la = luminance(a), lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

// Push a hue away from `ground` until it clears `floor`. The ladder moves toward whichever pole
// the ground is not, and stops at the first rung that reads — the hue survives, only its luminance
// gives way. Defined over the two measured quantities so the text floor and the stripe floor share
// one ladder instead of two copies that can drift apart.
uint32_t lift(uint32_t fg, uint32_t ground, double floor) {
    if (fg == kNone || Theme::contrast(fg, ground) >= floor) return fg;
    const uint32_t toward = Theme::luminance(ground) < 0.25 ? rgb(0xFFFFFF) : rgb(0x000000);
    for (int step = 1; step <= 24; ++step) {
        const uint32_t cand = mix(fg, toward, step / 24.0);
        if (Theme::contrast(cand, ground) >= floor) return cand;
    }
    return toward;
}

uint32_t Theme::readable(uint32_t fg) const {
    const uint32_t ground = status_bg == kNone ? rgb(0x10051C) : status_bg;
    return lift(fg, ground, 3.0);
}

Theme Theme::sable() {
    Theme t;
    t.bg = rgb(0x080609);
    t.status_bg = rgb(0x080609);
    t.select_bg = rgb(0x510A19);
    t.border = rgb(0x8F142B);
    t.title = rgb(0xD91E40);
    t.accent = rgb(0xFF3154);
    t.input_rule = rgb(0x8F142B);
    t.response = rgb(0xD91E40);
    t.session_border = rgb(0x510A19);
    t.session_label = rgb(0xFF3154);
    t.text = rgb(0xE9DADD);
    t.prompt = rgb(0xE9DADD);
    t.dim = rgb(0x6F5F65);
    t.muted = rgb(0x95858A);
    t.hot = rgb(0xFF6A45);
    t.label = rgb(0xC49A63);
    t.gold = rgb(0xC49A63);
    t.ok = rgb(0xC49A63);
    t.warn = rgb(0xFF6A45);
    t.error = rgb(0xFF3154);
    t.code_kw = rgb(0xFF3154);
    t.code_ty = rgb(0xC49A63);
    t.code_str = rgb(0xE9DADD);
    t.code_num = rgb(0xFF6A45);
    t.code_cmt = rgb(0x6F5F65);
    t.code_fn = rgb(0xD91E40);
    t.diff_add = rgb(0xC49A63);
    t.diff_del = rgb(0xFF3154);
    t.diff_hunk = rgb(0xFF6A45);
    t.diff_add_bg = rgb(0x1A140C);
    t.diff_del_bg = rgb(0x2E0A12);
    t.diff_hunk_bg = rgb(0x241009);
    t.wings = {{"⟪✠", "✠⟫"}, {"⟪◆", "◆⟫"}, {"⟪▲", "▲⟫"}, {"⟪▼", "▼⟫"}, {"⟪✚", "✚⟫"}};
    t.verbs = {"threading the dark", "lighting the lamps", "unrolling the scroll",
               "reading the margins", "keeping the watch"};
    t.response_label = "☩ ARIADNE ☩";
    t.welcome = "☩ The lamps dim. The maze remembers.";
    t.goodbye = "☩ The doors close. The lamps rest.";
    return t;
}

// ---------------- The roster ----------------
// Every entry below is a complete palette in the sable() mould: every colour role claimed,
// none left on a default it did not choose. The fields are assigned one by one for the same
// reason sable() does it: a palette is data the eye reads, and a missing field is a hue from
// another palette leaking into this one.

namespace {

// Sable fur: a warm espresso ground, structure in antiqued bronze, and the leads carry the
// coat's silvered tips. Distinct on purpose from Theme::sable(), which stays behind the egg
// door and is never handed out by name.
Theme paint_sable() {
    Theme t;
    t.bg = rgb(0x0D0906);
    t.status_bg = rgb(0x0D0906);
    t.select_bg = rgb(0x2A1F12);
    t.border = rgb(0x6E5636);
    t.title = rgb(0xC9AE7E);
    t.accent = rgb(0xE8DCC2);
    t.input_rule = rgb(0x6E5636);
    t.response = rgb(0xEFE6D2);
    t.session_border = rgb(0x3A2C1A);
    t.session_label = rgb(0xE8DCC2);
    t.text = rgb(0xE3D9C6);
    t.prompt = rgb(0xE3D9C6);
    t.dim = rgb(0x6A5B48);
    t.muted = rgb(0x9C8C74);
    t.hot = rgb(0xF7F1E3);
    t.label = rgb(0xC9AE7E);
    t.gold = rgb(0xC9AE7E);
    t.ok = rgb(0x8FB07E);
    t.warn = rgb(0xD9A45A);
    t.error = rgb(0xC97E6A);
    t.code_kw = rgb(0xE8DCC2);
    t.code_ty = rgb(0x8FB07E);
    t.code_str = rgb(0xC9AE7E);
    t.code_num = rgb(0xD9A45A);
    t.code_cmt = rgb(0x6A5B48);
    t.code_fn = rgb(0xEFE6D2);
    t.diff_add = rgb(0x8FB07E);
    t.diff_del = rgb(0xC97E6A);
    t.diff_hunk = rgb(0xD9A45A);
    t.diff_add_bg = rgb(0x141A0E);
    t.diff_del_bg = rgb(0x261612);
    t.diff_hunk_bg = rgb(0x241A0C);
    return t;
}

// Cool blue-greys on a near-black ground; one accent hue, structure carried by the greys.
Theme paint_slate() {
    Theme t;
    t.bg = rgb(0x0B0E12);
    t.status_bg = rgb(0x0B0E12);
    t.select_bg = rgb(0x1B2430);
    t.border = rgb(0x3E4E60);
    t.title = rgb(0x7FA6C9);
    t.accent = rgb(0x9CC3E5);
    t.input_rule = rgb(0x3E4E60);
    t.response = rgb(0xB8D4EC);
    t.session_border = rgb(0x24303E);
    t.session_label = rgb(0x9CC3E5);
    t.text = rgb(0xD8DEE6);
    t.prompt = rgb(0xD8DEE6);
    t.dim = rgb(0x5A6672);
    t.muted = rgb(0x8A94A0);
    t.hot = rgb(0xE8F1FA);
    t.label = rgb(0x7FA6C9);
    t.gold = rgb(0xC9B37F);
    t.ok = rgb(0x7FBF8F);
    t.warn = rgb(0xD9A65A);
    t.error = rgb(0xC97A7A);
    t.code_kw = rgb(0x9CC3E5);
    t.code_ty = rgb(0x7FBF8F);
    t.code_str = rgb(0xC9B37F);
    t.code_num = rgb(0xD9A65A);
    t.code_cmt = rgb(0x5A6672);
    t.code_fn = rgb(0xB8D4EC);
    t.diff_add = rgb(0x7FBF8F);
    t.diff_del = rgb(0xC97A7A);
    t.diff_hunk = rgb(0xD9A65A);
    t.diff_add_bg = rgb(0x12201A);
    t.diff_del_bg = rgb(0x241416);
    t.diff_hunk_bg = rgb(0x221C10);
    return t;
}

// Warm ambers on a near-black ground: one family from the ground to the leads, the way an old
// terminal renders everything it is given.
Theme paint_amber() {
    Theme t;
    t.bg = rgb(0x0C0800);
    t.status_bg = rgb(0x0C0800);
    t.select_bg = rgb(0x2A1C05);
    t.border = rgb(0x7A5A1E);
    t.title = rgb(0xE8A33D);
    t.accent = rgb(0xFFB84D);
    t.input_rule = rgb(0x7A5A1E);
    t.response = rgb(0xFFD08A);
    t.session_border = rgb(0x3A2A0C);
    t.session_label = rgb(0xFFB84D);
    t.text = rgb(0xEFD9B8);
    t.prompt = rgb(0xEFD9B8);
    t.dim = rgb(0x7A6238);
    t.muted = rgb(0xA88C5C);
    t.hot = rgb(0xFFE3B0);
    t.label = rgb(0xE8A33D);
    t.gold = rgb(0xFFD08A);
    t.ok = rgb(0xBFC97A);
    t.warn = rgb(0xFF9A3D);
    t.error = rgb(0xE86A4D);
    t.code_kw = rgb(0xFFB84D);
    t.code_ty = rgb(0xBFC97A);
    t.code_str = rgb(0xFFD08A);
    t.code_num = rgb(0xFF9A3D);
    t.code_cmt = rgb(0x7A6238);
    t.code_fn = rgb(0xE8A33D);
    t.diff_add = rgb(0xBFC97A);
    t.diff_del = rgb(0xE86A4D);
    t.diff_hunk = rgb(0xFF9A3D);
    t.diff_add_bg = rgb(0x1C2010);
    t.diff_del_bg = rgb(0x261208);
    t.diff_hunk_bg = rgb(0x261A06);
    return t;
}

// Greens on charcoal; the accent carries selection, the structure stays in the family.
Theme paint_mint() {
    Theme t;
    t.bg = rgb(0x070B08);
    t.status_bg = rgb(0x070B08);
    t.select_bg = rgb(0x12261A);
    t.border = rgb(0x2E5A3E);
    t.title = rgb(0x6FCF97);
    t.accent = rgb(0x8FE6B4);
    t.input_rule = rgb(0x2E5A3E);
    t.response = rgb(0xA8EFC6);
    t.session_border = rgb(0x1A3324);
    t.session_label = rgb(0x8FE6B4);
    t.text = rgb(0xD6E4DA);
    t.prompt = rgb(0xD6E4DA);
    t.dim = rgb(0x4E6256);
    t.muted = rgb(0x86A092);
    t.hot = rgb(0xC8F5DC);
    t.label = rgb(0x6FCF97);
    t.gold = rgb(0xC9C98A);
    t.ok = rgb(0x8FE6B4);
    t.warn = rgb(0xD9C96A);
    t.error = rgb(0xE08A7A);
    t.code_kw = rgb(0x8FE6B4);
    t.code_ty = rgb(0x7FC9E6);
    t.code_str = rgb(0xC9C98A);
    t.code_num = rgb(0xD9C96A);
    t.code_cmt = rgb(0x4E6256);
    t.code_fn = rgb(0x6FCF97);
    t.diff_add = rgb(0x8FE6B4);
    t.diff_del = rgb(0xE08A7A);
    t.diff_hunk = rgb(0xD9C96A);
    t.diff_add_bg = rgb(0x0E2016);
    t.diff_del_bg = rgb(0x241210);
    t.diff_hunk_bg = rgb(0x20200E);
    return t;
}

// No hue at all: one grey ramp, brightness doing the work a hue would do elsewhere.
Theme paint_graphite() {
    Theme t;
    t.bg = rgb(0x0A0A0A);
    t.status_bg = rgb(0x0A0A0A);
    t.select_bg = rgb(0x1E1E1E);
    t.border = rgb(0x4A4A4A);
    t.title = rgb(0xCFCFCF);
    t.accent = rgb(0xF0F0F0);
    t.input_rule = rgb(0x4A4A4A);
    t.response = rgb(0xE4E4E4);
    t.session_border = rgb(0x2A2A2A);
    t.session_label = rgb(0xF0F0F0);
    t.text = rgb(0xD4D4D4);
    t.prompt = rgb(0xD4D4D4);
    t.dim = rgb(0x5C5C5C);
    t.muted = rgb(0x8C8C8C);
    t.hot = rgb(0xFFFFFF);
    t.label = rgb(0xB8B8B8);
    t.gold = rgb(0xB8B8B8);
    t.ok = rgb(0xE8E8E8);
    t.warn = rgb(0xA8A8A8);
    t.error = rgb(0xFFFFFF);
    t.code_kw = rgb(0xF0F0F0);
    t.code_ty = rgb(0xCFCFCF);
    t.code_str = rgb(0xB8B8B8);
    t.code_num = rgb(0xA8A8A8);
    t.code_cmt = rgb(0x5C5C5C);
    t.code_fn = rgb(0xE4E4E4);
    t.diff_add = rgb(0xC8C8C8);
    t.diff_del = rgb(0xFFFFFF);
    t.diff_hunk = rgb(0x9A9A9A);
    t.diff_add_bg = rgb(0x161616);
    t.diff_del_bg = rgb(0x262626);
    t.diff_hunk_bg = rgb(0x1E1E1E);
    return t;
}

// A light ground with dark ink: the one roster entry that claims the terminal's background,
// and the one that exercises the contrast ladder against a bright ground instead of a dark one.
Theme paint_paper() {
    Theme t;
    t.bg = rgb(0xEFEAE0);
    t.status_bg = rgb(0xEFEAE0);
    t.select_bg = rgb(0xD8D0C0);
    t.border = rgb(0x8A8272);
    t.title = rgb(0x4A4238);
    t.accent = rgb(0x2E5A7A);
    t.input_rule = rgb(0x8A8272);
    t.response = rgb(0x3A342C);
    t.session_border = rgb(0xB8B0A0);
    t.session_label = rgb(0x2E5A7A);
    t.text = rgb(0x2A2622);
    t.prompt = rgb(0x2A2622);
    t.dim = rgb(0x8A8272);
    t.muted = rgb(0x5C564C);
    t.hot = rgb(0x1A1712);
    t.label = rgb(0x4A4238);
    t.gold = rgb(0x7A6232);
    t.ok = rgb(0x3A6A42);
    t.warn = rgb(0x8A5A2A);
    t.error = rgb(0x8A3A32);
    t.code_kw = rgb(0x2E5A7A);
    t.code_ty = rgb(0x3A6A42);
    t.code_str = rgb(0x7A6232);
    t.code_num = rgb(0x8A5A2A);
    t.code_cmt = rgb(0x8A8272);
    t.code_fn = rgb(0x4A4238);
    t.diff_add = rgb(0x3A6A42);
    t.diff_del = rgb(0x8A3A32);
    t.diff_hunk = rgb(0x8A5A2A);
    t.diff_add_bg = rgb(0xDCE8D8);
    t.diff_del_bg = rgb(0xEADCD8);
    t.diff_hunk_bg = rgb(0xEAE0CC);
    return t;
}

}  // namespace

bool Theme::built_in(const std::string& name, Theme* out) {
    Theme t;
    if (name == "neural") {
        // The struct defaults are the neural palette; there is nothing to paint over.
    } else if (name == "sable") t = paint_sable();
    else if (name == "slate") t = paint_slate();
    else if (name == "amber") t = paint_amber();
    else if (name == "mint") t = paint_mint();
    else if (name == "graphite") t = paint_graphite();
    else if (name == "paper") t = paint_paper();
    else return false;
    // The roster hands out measured palettes only: whatever the entry claimed, what leaves here
    // reads on this ground.
    t.reconcile();
    if (out) *out = std::move(t);
    return true;
}

const std::vector<std::string>& Theme::built_in_names() {
    static const std::vector<std::string> names = {
        "neural", "sable", "slate", "amber", "mint", "graphite", "paper"};
    return names;
}

Theme Theme::load(const std::string& path) {
    Theme t;
    core::Config c{core::Json{}};
    try {
        c = core::load_config(path);
    } catch (...) {
        // No skin file is still a palette: the struct's defaults paint this screen, and they are
        // measured against the ground they sit on exactly like a skin's claims are.
        t.reconcile();
        return t;
    }
    auto col = [&](const char* key, uint32_t& dst) {
        const std::string v = c.get_string(std::string("colors.") + key);
        if (v.size() != 7 || v[0] != '#') return;
        char* end = nullptr;
        const unsigned long hex = std::strtoul(v.c_str() + 1, &end, 16);
        if (end && *end == '\0') dst = rgb(static_cast<uint32_t>(hex));
    };
    col("banner_border", t.border);
    col("banner_title", t.title);
    col("banner_accent", t.accent);
    col("banner_dim", t.dim);
    col("banner_text", t.text);
    col("ui_accent", t.hot);
    col("ui_label", t.label);
    col("ui_ok", t.ok);
    col("ui_error", t.error);
    col("ui_warn", t.warn);
    col("ui_gold", t.gold);
    col("prompt", t.prompt);
    col("input_rule", t.input_rule);
    col("response_border", t.response);
    col("session_label", t.session_label);
    col("session_border", t.session_border);
    col("status_bar_bg", t.status_bg);
    col("completion_menu_current_bg", t.select_bg);
    col("code_keyword", t.code_kw);
    col("code_type", t.code_ty);
    col("code_string", t.code_str);
    col("code_number", t.code_num);
    col("code_comment", t.code_cmt);
    col("code_function", t.code_fn);
    col("diff_add", t.diff_add);
    col("diff_removed", t.diff_del);
    col("diff_hunk", t.diff_hunk);
    col("diff_add_bg", t.diff_add_bg);
    col("diff_removed_bg", t.diff_del_bg);
    col("diff_hunk_bg", t.diff_hunk_bg);
    t.muted = mix(t.text, t.dim, 0.55);

    if (const core::Json* w = c.get_list("spinner.wings"); w && w->type == core::Json::Arr) {
        std::vector<std::pair<std::string, std::string>> wings;
        for (const auto& p : w->arr)
            if (p && p->type == core::Json::Arr && p->arr.size() == 2 && p->arr[0] && p->arr[1])
                wings.emplace_back(p->arr[0]->str, p->arr[1]->str);
        if (!wings.empty()) t.wings = std::move(wings);
    }
    if (const core::Json* v = c.get_list("spinner.thinking_verbs"); v && v->type == core::Json::Arr) {
        std::vector<std::string> verbs;
        for (const auto& p : v->arr)
            if (p && p->type == core::Json::Str && !p->str.empty()) verbs.push_back(p->str);
        if (!verbs.empty()) t.verbs = std::move(verbs);
    }
    auto str = [&](const char* key, std::string& dst) {
        const std::string v = trim(c.get_string(std::string("branding.") + key));
        if (!v.empty()) dst = v;
    };
    str("agent_name", t.agent_name);
    str("response_label", t.response_label);
    str("welcome", t.welcome);
    str("goodbye", t.goodbye);
    if (const std::string sym = c.get_string("branding.prompt_symbol"); !sym.empty()) t.prompt_symbol = sym;

    // Which code hues the skin set itself. Presence is what matters, not value: a skin's own line
    // outranks a language file, a struct default outranks neither, and the contrast pass below
    // moves only the hues this screen is not able to show.
    static const std::pair<CodeTok, const char*> code_keys[] = {
        {CodeTok::Keyword, "code_keyword"}, {CodeTok::Type, "code_type"},
        {CodeTok::String, "code_string"},   {CodeTok::Number, "code_number"},
        {CodeTok::Comment, "code_comment"}, {CodeTok::Func, "code_function"},
    };
    for (const auto& [tok, key] : code_keys) {
        const std::string v = c.get_string(std::string("colors.") + key);
        if (v.size() == 7 && v[0] == '#') t.skin_codes.push_back(tok);
    }

    t.reconcile();
    return t;
}

// The struct's own palette is the token vocabulary: keyword, type, string, number, comment and
// function are distinctions a screen has to show, not colours a skin owns. A hue with no chroma
// has nothing left to preserve — nudging #FFFFFF toward black lands on #7F7F7F, and every kind
// a skin declared white lands on that same grey, so the block reads as one grey run, which is
// precisely what highlighting exists to prevent. An achromatic claim is therefore replaced by
// the shipped hue for that kind, reconciled against this ground; a chromatic claim keeps its
// hue and only loses luminance.
void Theme::reconcile() {
    const Theme shipped{};
    auto achromatic = [](uint32_t c) {
        return c != kNone && ((c >> 16) & 0xFF) == ((c >> 8) & 0xFF) && ((c >> 8) & 0xFF) == (c & 0xFF);
    };
    auto fix = [&](uint32_t& dst, uint32_t fallback) {
        const uint32_t got = readable(dst);
        if (got == dst) return;
        dst = achromatic(dst) ? readable(fallback) : got;
        ++palette_fixed;
    };
    fix(code_kw, shipped.code_kw); fix(code_ty, shipped.code_ty); fix(code_str, shipped.code_str);
    fix(code_num, shipped.code_num); fix(code_cmt, shipped.code_cmt); fix(code_fn, shipped.code_fn);
    fix(text, shipped.text); fix(dim, shipped.dim); fix(muted, shipped.muted);
    fix(title, shipped.title); fix(accent, shipped.accent);
    // Every hue that carries glyphs is measured, not just the body colours. The status bar paints
    // its own filled ground (`status_bar_bg`), so a skin that fills it white and asks for white
    // `ui_ok` draws a dot no terminal can show: the reconciliation that covers `text` alone leaves
    // that one run invisible. Borders stay exempt -- a rule is not text (see fix_pair below).
    fix(hot, shipped.hot); fix(label, shipped.label); fix(ok, shipped.ok);
    fix(error, shipped.error); fix(warn, shipped.warn); fix(gold, shipped.gold);
    fix(prompt, shipped.prompt); fix(session_label, shipped.session_label);
    // A border draws a rule, not a character. A quiet line against a dark ground is the skin's
    // design, and moving it buys no readability — the floor exists for text that cannot be read.
    // A stripe has a foreground AND a filled ground of the skin's own making. When they cannot
    // both be shown, the ground is dropped before the colour is: the row still reads, in the
    // colour the skin asked for, instead of being erased by a background it chose.
    auto fix_pair = [&](uint32_t& fg, uint32_t& bg, uint32_t fallback) {
        // A stripe whose ground is the colour of the ground it sits on fills nothing, so the fill is
        // dropped and the row keeps its colour: an invisible fill is a claim about the terminal that
        // the terminal cannot honour. The colour then lifts against whatever ground remains.
        if (bg != kNone && contrast(bg, status_bg) < 1.05) { bg = kNone; ++palette_fixed; }
        if (bg == kNone) { fix(fg, fallback); return; }
        if (contrast(fg, bg) >= 4.5) return;
        ++palette_fixed;
        fg = achromatic(fg) ? lift(fallback, bg, 4.5) : lift(fg, bg, 4.5);
    };
    fix_pair(diff_add, diff_add_bg, shipped.diff_add);
    fix_pair(diff_del, diff_del_bg, shipped.diff_del);
    fix_pair(diff_hunk, diff_hunk_bg, shipped.diff_hunk);
}

// ---------------- Scene: feed side (any thread) ----------------

Scene::Scene(Theme th) : th_(std::move(th)) {}

bool Theme::skin_set(CodeTok tok) const {
    return std::find(skin_codes.begin(), skin_codes.end(), tok) != skin_codes.end();
}

uint32_t Theme::code_hue(CodeTok tok) const {
    switch (tok) {
    case CodeTok::Keyword: return code_kw;
    case CodeTok::Type:    return code_ty;
    case CodeTok::Builtin: return code_ty;
    case CodeTok::Func:    return code_fn;
    case CodeTok::String:  return code_str;
    case CodeTok::Number:  return code_num;
    case CodeTok::Comment: return code_cmt;
    }
    return code_kw;
}

// The languages a fence may name, measured against the ground this skin paints before any of
// them is ever drawn: rules are data, and a hue that cannot be shown colours nothing.
void Scene::set_grammars(GrammarSet set) {
    set.reconcile(th_);
    grammars_ = std::move(set);
}

// A lifecycle event, published into a fixed slot: one release store, claimed by whoever renders.
// The stamp is taken here, not inside the ring, so it shares the counter with the stream buffers.
void Scene::post(Event e) {
    e.at = clock::now();
    e.stamp = order_.fetch_add(1, std::memory_order_relaxed) + 1;
    // A full ring means the render thread is behind, not gone: it claims everything every frame
    // (<= 120 ms). Dropping on the first refusal lost llm_end / tool_end / turn_end, which left a
    // card spinning "running" forever and the streaming pointers aimed at an old card. Wait a few
    // frames for a slot; only a ring that stays full that long refuses, and that is still counted.
    // publish_any consumes its argument only when it takes a slot, so a refused `e` is still whole.
    const auto deadline = e.at + std::chrono::milliseconds(500);
    while (!q_.publish_any(std::move(e), /*count_refusal=*/false)) {
        if (clock::now() >= deadline) {
            q_.count_refused();   // one dropped event, counted once; dropped_events() reads it
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

// The streaming thread's side. The buffer has one writer, so appending is a plain copy — no CAS,
// no node, no allocation. The one rule is ownership of bytes: a byte may be written where the
// reader cannot yet reach it, or where the reader has already passed it, never in between. Past
// that the delta is refused and counted, because silently rewriting a byte the render thread is
// reading is the bug this whole wave exists to remove.
void Scene::stream(LiveBuf& b, const std::string& delta) {
    if (delta.empty()) return;
    const uint64_t stamp = order_.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t len = b.len.load(std::memory_order_relaxed);   // ours: this thread is len's only writer
    const uint64_t read = b.read.load(std::memory_order_acquire);
    if (len - read + delta.size() > b.kCap) {
        dropped_live_.fetch_add(delta.size(), std::memory_order_relaxed);
        return;
    }
    if (len == read) {   // nothing pending: this delta starts a run, so its clock and count start here
        b.run_start.store(stamp, std::memory_order_relaxed);
        b.first_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now().time_since_epoch()).count(),
                         std::memory_order_relaxed);
        b.run_tokens.store(0, std::memory_order_relaxed);   // the count is per run; the card adds runs
    }
    const size_t head = static_cast<size_t>(len % b.kCap);
    const size_t first = std::min(delta.size(), b.kCap - head);
    std::memcpy(b.bytes.data() + head, delta.data(), first);
    if (first < delta.size()) std::memcpy(b.bytes.data(), delta.data() + first, delta.size() - first);
    b.run_tokens.fetch_add(approx_tokens(delta), std::memory_order_relaxed);
    b.run_end.store(stamp, std::memory_order_relaxed);
    b.len.store(len + delta.size(), std::memory_order_release);   // publishes the bytes, the stamps, the clock, the count
}

void Scene::set_info(const Info& info) {
    Event e;
    e.ev = Ev::Info;
    e.info = std::make_shared<const Info>(info);
    post(std::move(e));
}

void Scene::set_max_turns(int n) {
    Event e;
    e.ev = Ev::MaxTurns;
    e.token = static_cast<uint64_t>(std::max(0, n));
    post(std::move(e));
}

void Scene::user(const std::string& text) { Event e; e.ev = Ev::User; e.a = text; post(std::move(e)); }
void Scene::say(const std::string& text) { Event e; e.ev = Ev::Say; e.a = text; post(std::move(e)); }
void Scene::doc(const std::string& title, const std::string& markdown) {
    Event e;
    e.ev = Ev::Say;
    e.a = markdown;
    e.b = title.empty() ? std::string("help") : title;
    post(std::move(e));
}
void Scene::note(const std::string& text) { Event e; e.ev = Ev::Note; e.a = text; post(std::move(e)); }
void Scene::art(Painter paint) { Event e; e.ev = Ev::Art; e.art = std::make_shared<const Painter>(std::move(paint)); post(std::move(e)); }
void Scene::recalled(const RecallView& v) {
    Event e;
    e.ev = Ev::Memory;
    e.recall = std::make_shared<const RecallView>(v);
    post(std::move(e));
}
void Scene::error(const std::string& text) { Event e; e.ev = Ev::Error; e.a = text; post(std::move(e)); }
void Scene::clear() { Event e; e.ev = Ev::Clear; post(std::move(e)); }

// A new call is an event like any other. The stream buffers need no reset: a run begins when the
// buffer has been drained, and llm_begin's stamp orders itself against the runs around it. Touching
// the buffer's words from here would put a second writer on words the streaming thread owns.
void Scene::llm_begin() {
    Event e;
    e.ev = Ev::LlmBegin;
    post(std::move(e));
}
void Scene::turn_begin() { Event e; e.ev = Ev::TurnBegin; post(std::move(e)); }
void Scene::turn_end() { Event e; e.ev = Ev::TurnEnd; post(std::move(e)); }

void Scene::llm_reasoning(const std::string& delta) { stream(reason_, delta); }
void Scene::llm_content(const std::string& delta) { stream(say_, delta); }
void Scene::set_effort(const std::string& label) { Event e; e.ev = Ev::Effort; e.a = label; post(std::move(e)); }
void Scene::recall(bool active) { Event e; e.ev = Ev::Recall; e.ok = active; post(std::move(e)); }

void Scene::set_tape(const TapeView& t) {
    Event e;
    e.ev = Ev::Tape;
    e.tape = std::make_shared<const TapeView>(t);
    post(std::move(e));
}

void Scene::set_plan(const PlanView& p) {
    Event e;
    e.ev = Ev::Plan;
    e.plan = std::make_shared<const PlanView>(p);
    post(std::move(e));
}

void Scene::llm_end(const LlmStats& s) {
    Event e;
    e.ev = Ev::LlmEnd;
    e.llm = s;
    post(std::move(e));
}

void Scene::tool_call(const std::string& id, const std::string& name, const std::string& args) {
    Event e;
    e.ev = Ev::ToolCall;
    e.a = args;
    e.b = name;
    e.c = id;
    post(std::move(e));
}

uint64_t Scene::tool_begin(const std::string& name) {
    Event e;
    e.ev = Ev::ToolBegin;
    e.b = name;
    e.token = next_token_.fetch_add(1, std::memory_order_relaxed);
    const uint64_t tok = e.token;
    post(std::move(e));
    return tok;
}

void Scene::tool_end(uint64_t token, double ms, bool ok) {
    Event e;
    e.ev = Ev::ToolEnd;
    e.token = token;
    e.ms = ms;
    e.ok = ok;
    post(std::move(e));
}

void Scene::tool_result(const std::string& id, const std::string& text) {
    Event e;
    e.ev = Ev::ToolResult;
    e.a = text;
    e.c = id;
    post(std::move(e));
}

// ---------------- code colour ----------------

namespace {

bool starts_with_at(const std::string& s, size_t pos, size_t end, const std::string& p) {
    const size_t n = end - pos;
    return n >= p.size() && s.compare(pos, p.size(), p) == 0;
}

enum class DiffKind { None, Add, Del, Hunk, File, Patch };

DiffKind diff_kind_at(const std::string& s, size_t pos, size_t end) {
    auto sw = [&](const std::string& p) { return starts_with_at(s, pos, end, p); };
    if (sw("@@")) return DiffKind::Hunk;
    if (sw("--- ") || sw("+++ ") || sw("diff --git ")) return DiffKind::File;
    if (sw("*** Begin Patch") || sw("*** End Patch") || sw("*** Add File") ||
        sw("*** Update File") || sw("*** Delete File") || sw("*** Move File"))
        return DiffKind::Patch;
    if (pos < end && s[pos] == '+') return DiffKind::Add;
    if (pos < end && s[pos] == '-') return DiffKind::Del;
    return DiffKind::None;
}

DiffKind diff_kind(const std::string& row) { return diff_kind_at(row, 0, row.size()); }

bool ascii_letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
bool ascii_digit(char c) { return c >= '0' && c <= '9'; }
bool ascii_hex(char c) {
    return ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
bool ascii_ident_char(char c) { return ascii_letter(c) || ascii_digit(c); }
bool ascii_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// Membership in a language's sorted table, against a view of the row: a lookup costs no
// allocation, because colouring runs per row per frame and the row is the model's bytes.
bool has(const std::vector<std::string>& sorted, std::string_view w) {
    return std::binary_search(sorted.begin(), sorted.end(), w, std::less<>{});
}
size_t highlight_code(const std::string& row, size_t start, const Theme& th, std::vector<Span>& out,
                      const Grammar& g, CodeCtx* ctx = nullptr) {
    size_t pos = start;
    auto push = [&](size_t a, size_t b, Style st) {
        if (b > a) out.emplace_back(row.substr(a, b - a), st);
    };
    // A block the row before opened runs on until its close: all of this row, or up to the close.
    if (ctx && !ctx->carry.empty()) {
        const Style st{ctx->carry_string ? code_color(th, g, CodeTok::String, th.code_str)
                                         : code_color(th, g, CodeTok::Comment, th.code_cmt)};
        const size_t end = row.find(ctx->carry, pos);
        if (end == std::string::npos) {
            push(pos, row.size(), st);
            return row.size();
        }
        push(pos, end + ctx->carry.size(), st);
        pos = end + ctx->carry.size();
        ctx->carry.clear();
    }
    // Quote characters come from the language's own list: json has one, python and C have two,
    // and a row alone cannot tell them apart. Fixed storage, so this allocates nothing per row.
    char qv[8];
    size_t nq = 0;
    for (const std::string& s : g.quotes)
        if (!s.empty() && nq < 8) qv[nq++] = s[0];
    while (pos < row.size()) {
        const unsigned char ch = static_cast<unsigned char>(row[pos]);
        if (ascii_space(row[pos])) {
            size_t p = pos;
            while (p < row.size() && ascii_space(row[p])) ++p;
            push(pos, p, Style{th.text});
            pos = p;
            continue;
        }
        // Comments and directives are the language's rules, not two hardcoded shapes. `#` is a
        // comment in python and a directive in C, and the row alone cannot tell them apart — the
        // grammar is what does. A marker counts only at the start of a token, so `a // b` is a
        // division followed by a comment and `a//b` stays a division.
        const bool token_start = pos == start || pos == 0 || ascii_space(row[pos - 1]);
        if (token_start) {
            const uint32_t cmt = code_color(th, g, CodeTok::Comment, th.code_cmt);
            bool handled = false;
            for (const std::string& p : g.preproc) {
                if (row.compare(pos, p.size(), p) != 0) continue;
                const size_t np = pos + p.size();
                if (np < row.size() && (row[np] == '!' || row[np] == ' ' || row[np] == '\t')) {
                    push(pos, row.size(), Style{cmt});           // shebang, or a bare directive line
                    return row.size();   // the line ends here; `handled` alone left pos unmoved and the
                                         // loop matched the same word again — 2^28 spans from one row
                }
                if (np < row.size() && ascii_letter(row[np])) {   // #include, #define, #pragma
                    size_t e = np;
                    while (e < row.size() && ascii_ident_char(row[e])) ++e;
                    push(pos, e, Style{code_color(th, g, CodeTok::Keyword, th.code_kw), kNone, kBold});
                    pos = e;
                    handled = true;
                    break;
                }
            }
            if (handled) continue;
            for (const std::string& p : g.line_comment) {
                if (row.compare(pos, p.size(), p) == 0) {
                    push(pos, row.size(), Style{cmt});
                    return row.size();   // the rest of the row is comment
                }
            }
            for (const auto& bc : g.block_comment) {
                if (row.compare(pos, bc.first.size(), bc.first) != 0) continue;
                const size_t end = row.find(bc.second, pos + bc.first.size());
                const size_t p = end == std::string::npos ? row.size() : end + bc.second.size();
                push(pos, p, Style{cmt});
                if (end == std::string::npos && ctx) {   // the comment goes on below
                    ctx->carry = bc.second;
                    ctx->carry_string = false;
                }
                pos = p;
                handled = true;
                break;
            }
            if (handled) continue;
        }
        char quote = 0;
        for (size_t i = 0; i < nq; ++i)
            if (row[pos] == qv[i]) { quote = qv[i]; break; }
        if (quote && pos + 2 < row.size() && row[pos + 1] == quote && row[pos + 2] == quote) {
            // A tripled quote is a string that may run over rows: python's docstrings, and the
            // same spelling anywhere else a language allows it.
            const std::string close(3, quote);
            const size_t end = row.find(close, pos + 3);
            const size_t p = end == std::string::npos ? row.size() : end + 3;
            push(pos, p, Style{code_color(th, g, CodeTok::String, th.code_str)});
            if (end == std::string::npos && ctx) {
                ctx->carry = close;
                ctx->carry_string = true;
            }
            pos = p;
            continue;
        }
        if (quote) {
            size_t p = pos + 1;
            while (p < row.size()) {
                if (row[p] == '\\' && p + 1 < row.size()) { p += 2; continue; }
                if (row[p] == '\n') break;
                if (row[p] == quote) { ++p; break; }
                ++p;
            }
            // In json, yaml and toml the quoted word in front of a ':' is a key. Colouring it
            // like a value would claim the document has no structure, which is the bigger lie.
            size_t after = p;
            while (after < row.size() && ascii_space(row[after])) ++after;
            const bool key = g.keys_are_types && after < row.size() && row[after] == ':';
            push(pos, p, Style{code_color(th, g, key ? CodeTok::Type : CodeTok::String,
                                           key ? th.code_ty : th.code_str)});
            pos = p;
            continue;
        }
        if (g.numbers && ascii_digit(row[pos])) {
            size_t p = pos + 1;
            if (p < row.size() && (row[p] == 'x' || row[p] == 'X')) {
                ++p;
                while (p < row.size() && ascii_hex(row[p])) ++p;
            } else {
                while (p < row.size() && ascii_digit(row[p])) ++p;
                if (p < row.size() && row[p] == '.') {
                    ++p;
                    while (p < row.size() && ascii_digit(row[p])) ++p;
                }
                if (p < row.size() && (row[p] == 'e' || row[p] == 'E')) {
                    ++p;
                    if (p < row.size() && (row[p] == '+' || row[p] == '-')) ++p;
                    while (p < row.size() && ascii_digit(row[p])) ++p;
                }
            }
            push(pos, p, Style{th.code_num});
            pos = p;
            continue;
        }
        if (ch < 0x80 && ascii_letter(static_cast<char>(ch))) {
            size_t e = pos + 1;
            while (e < row.size() && ascii_ident_char(row[e])) ++e;
            size_t after = e;
            while (after < row.size() && ascii_space(row[after])) ++after;
            const bool call = after < row.size() && row[after] == '(';
            Style st{th.text};
            const std::string_view w(row.data() + pos, e - pos);
            char low_buf[64];
            std::string_view wlow = w;
            if (w.size() <= sizeof low_buf) {
                for (size_t k = 0; k < w.size(); ++k)
                    low_buf[k] = static_cast<char>(std::tolower(static_cast<unsigned char>(w[k])));
                wlow = std::string_view(low_buf, w.size());
            }
            const bool key = g.keys_are_types && after < row.size() &&
                             (row[after] == ':' || row[after] == '=');
            if (has(g.keywords, w) || has(g.keywords, wlow)) st = Style{code_color(th, g, CodeTok::Keyword, th.code_kw), kNone, kBold};
            else if (key) st = Style{code_color(th, g, CodeTok::Type, th.code_ty), kNone, kBold};
            else if (has(g.builtins, w) || has(g.builtins, wlow)) st = Style{code_color(th, g, CodeTok::Builtin, th.code_ty), kNone, kBold};
            else if (has(g.types, w) || has(g.types, wlow)) st = Style{code_color(th, g, CodeTok::Type, th.code_ty), kNone, kBold};
            else if (call) st = Style{code_color(th, g, CodeTok::Func, th.code_fn), kNone, kBold};
            else if (g.capital_is_type && e - pos > 1 && row[pos] >= 'A' && row[pos] <= 'Z')
                st = Style{code_color(th, g, CodeTok::Type, th.code_ty), kNone, kBold};
            else if (e - pos > 2 && row.compare(e - 2, 2, "_t") == 0)
                st = Style{code_color(th, g, CodeTok::Type, th.code_ty), kNone, kBold};
            push(pos, e, st);
            pos = e;
            continue;
        }
        if (ch >= 0x80) {
            size_t p = pos;
            decode(row, p);
            push(pos, p, Style{th.text});
            pos = p;
            continue;
        }
        push(pos, pos + 1, Style{th.text});
        ++pos;
    }
    return pos;
}

}  // namespace

namespace {
// Declared ahead of use: the gate below needs them, the definitions sit with the tokenizer.
bool ascii_letter(char c);
bool ascii_digit(char c);
bool ascii_space(char c);
// Whether a row's head is code rather than prose: an identifier or a number, or a line that opens
// with brackets or quotes. A model quoting a bullet list writes "- item" and "+ item"; those are
// prose, and painting them as a deletion and an addition claims a patch the reply never contained.
// Evidence that a +/- row carries code rather than prose: its head is an identifier, a number, or
// a bracket/quote, AND the row holds structural punctuation a sentence does not (`=`, `(`, `;`,
// `{`, `/`, …). "- a bullet" has neither, so a quoted bullet list stays body text; "+def load(path):"
// has both, so it reads as a patch row. The fence is the authority where it exists — this gate only
// fires on rows nobody claimed, and it is a guess that is allowed to be wrong only one way: it may
// miss a patch row, it must not invent a patch that the reply never wrote.
bool code_head(const std::string& body) {
    if (body.empty()) return false;
    const char c0 = body[0];
    const bool head_is_code = ascii_letter(c0) || ascii_digit(c0) || c0 == '{' || c0 == '(' ||
        c0 == '[' || c0 == '"' || c0 == '\'' || c0 == '#' || c0 == '@';
    if (!head_is_code) return false;
    for (char c : body) {
        if (c == '=' || c == '(' || c == ')' || c == '{' || c == '}' || c == ';' || c == '[' ||
            c == ']' || c == '/' || c == '<' || c == '>' || c == ':' || c == '"' || c == '\'' ||
            c == '#' || c == '$') return true;
    }
    return false;
}

// Whether a +/- line's head reads as prose rather than code: three or more bare words separated
// by single spaces, plus sentence punctuation, and no assignment or block delimiters. Code
// carries operators and braces; prose carries words and commas. A `-` bullet whose head is prose
// is a list item, not a deletion: code_head's punctuation-presence test alone calls
// "- The strings mem0, zep, LOCOMO appear nowhere" a deletion, and the whole Say card follows it
// into the bare-diff path and paints raw.
bool prose_head(const std::string& body) {
    if (body.size() < 8) return false;
    if (body.find('=') != std::string::npos || body.find('{') != std::string::npos) return false;
    const bool punct = body.find(", ") != std::string::npos || body.find("; ") != std::string::npos ||
        body.find(" — ") != std::string::npos || body.find(" – ") != std::string::npos ||
        body.back() == '.' || body.back() == ',' || body.back() == ':';
    if (!punct) return false;
    size_t pos = 0, words = 0;
    while (pos < body.size()) {
        while (pos < body.size() && body[pos] == ' ') ++pos;
        const size_t start = pos;
        while (pos < body.size() && body[pos] != ' ') ++pos;
        if (pos - start >= 2) {
            bool letters = true;
            for (size_t i = start; i < pos; ++i) if (!ascii_letter(body[i])) { letters = false; break; }
            if (letters && ++words >= 3) return true;
        }
    }
    return false;
}

// How many rows a hunk header claims: `@@ -a,b +c,d @@` deletes up to b lines and adds up to d,
// and a context line sits in both counts, so b + c is the ceiling on the rows that follow. A
// malformed header claims nothing rather than painting whatever comes after it.
int hunk_contract(const std::string& row) {
    size_t pos = 2;
    auto skip = [&](size_t& p) { while (p < row.size() && ascii_space(row[p])) ++p; };
    // The count is a number, not a digit count: `@@ -1,3 +1,4 @@` claims three rows and four. A
    // side with no digits at all is malformed; `-0,0` is a real new file and claims zero.
    auto number = [&](size_t& p, size_t& v) {
        if (p >= row.size() || !ascii_digit(row[p])) return false;
        v = 0;
        while (p < row.size() && ascii_digit(row[p])) {
            v = v * 10 + static_cast<size_t>(row[p] - '0');
            if (v > 4096) v = 4096;   // a claim past a card's worth of rows is capped, not trusted
            ++p;
        }
        return true;
    };
    // `@@ -start[,count] +start[,count] @@ [section]`: an omitted count is one line, and the
    // numbers sit between separators, so the separators are parsed rather than assumed.
    skip(pos);
    if (pos >= row.size() || row[pos] != '-') return 0;
    ++pos;
    size_t start = 0;
    if (!number(pos, start)) return 0;
    size_t del = 1;
    if (pos < row.size() && row[pos] == ',') { ++pos; if (!number(pos, del)) return 0; }
    skip(pos);
    if (pos >= row.size() || row[pos] != '+') return 0;
    ++pos;
    if (!number(pos, start)) return 0;
    size_t add = 1;
    if (pos < row.size() && row[pos] == ',') { ++pos; if (!number(pos, add)) return 0; }
    skip(pos);
    if (pos + 1 >= row.size() || row[pos] != '@' || row[pos + 1] != '@') return 0;
    return static_cast<int>(del + add);
}
}  // namespace

// The body-side heuristic: a row nobody claimed is read as a patch row only on evidence — a hunk
// header, a file header, a V4A marker, or a +/- whose head is code. A fence that names a patch
// language bypasses this entirely (see highlight_row): the fence is the authority, this is a guess.
// Whether the body carries markdown structure a patch never carries: an ATX heading at column
// zero, a pipe-table separator or row, **emphasis**, or a [link](url). The dispatch asks one
// question — bare patch or prose — and asks it once: a unified diff's rows begin with +, -, @,
// or a space, never with #, |, or **x, so markdown structure settles it before any +/- is read.
// Fenced code inside a markdown body is unaffected: the fence scan below owns its own rows, and
// the markdown renderer paints fences as code blocks.
bool looks_like_markdown(const std::string& body) {
    size_t pos = 0;
    while (pos < body.size()) {
        size_t end = body.find('\n', pos);
        const bool last = end == std::string::npos;
        if (last) end = body.size();
        // ATX heading at column zero. An indented `#` is a patch context line, so the column is
        // the claim: `## Heading` is markdown, ` # note` is not.
        if (end > pos && body[pos] == '#') {
            size_t p = pos;
            while (p < end && body[p] == '#') ++p;
            if (p - pos <= 6 && (p == end || ascii_space(body[p]))) return true;
        }
        // Pipe table: a separator of |, -, : and spaces carrying both a dash and a pipe, or a
        // row that opens and closes on a pipe. A patch row never begins at column zero with |.
        {
            bool has_dash = false, has_pipe = false, other = false;
            for (size_t i = pos; i < end; ++i) {
                const char c = body[i];
                if (c == '-') has_dash = true;
                else if (c == '|') has_pipe = true;
                else if (c != ':' && c != ' ') { other = true; break; }
            }
            if (!other && has_dash && has_pipe) return true;
        }
        if (end > pos + 1 && body[pos] == '|') {
            size_t q = end;
            while (q > pos && ascii_space(body[q - 1])) --q;
            if (q > pos && body[q - 1] == '|') return true;
        }
        // **emphasis**: `**` opening on a non-space and closing on a non-space, wrapping clean
        // content. `a ** b` is an exponent operator (the operator is followed by a space), and
        // `(a**b)**c` is exponentiation with parentheses: code punctuation between the markers
        // says code, so only emphasis whose content carries no `=(){};[]` counts.
        for (size_t i = pos; i + 1 < end; ++i) {
            if (body[i] != '*' || body[i + 1] != '*') continue;
            const size_t after = i + 2;
            if (after >= end || ascii_space(body[after])) continue;
            for (size_t j = after; j + 1 < end; ++j) {
                if (body[j] != '*' || body[j + 1] != '*' || j <= after || ascii_space(body[j - 1])) continue;
                bool clean = true;
                for (size_t k = after; k < j; ++k) {
                    const char c = body[k];
                    if (c == '=' || c == '(' || c == ')' || c == '{' || c == '}' || c == ';' ||
                        c == '[' || c == ']') { clean = false; break; }
                }
                if (clean) return true;
                break;   // this opening's first closer is code: this opening is not emphasis
            }
        }
        // [text](url): a link's close bracket followed by an open paren.
        for (size_t i = pos; i < end; ++i) {
            if (body[i] != '[') continue;
            const size_t close = body.find(']', i);
            if (close != std::string::npos && close < end && close + 1 < end && body[close + 1] == '(') return true;
        }
        pos = last ? body.size() : end + 1;
    }
    return false;
}

bool looks_like_diff(const std::string& body) {
    // One question, asked once: bare patch or prose. Markdown structure answers it — a diff's
    // rows begin with +, -, @ or a space, never with #, |, or **x. Without this gate a message
    // whose hyphen bullets carry code punctuation ("... appear nowhere in the results.") is
    // read as a patch, and the whole Say card paints raw.
    if (looks_like_markdown(body)) return false;
    size_t pos = 0;
    bool fenced = false;
    while (pos < body.size()) {
        size_t end = body.find('\n', pos);
        if (end == std::string::npos) end = body.size();
        if (end > pos && body[end - 1] == '\r') --end;
        // A fence claims its rows. Evidence gathered inside one belongs to that language, so a
        // hunk header in a ```diff block is not evidence that the prose after the block is a
        // patch: painting `- a prose dash` red is exactly the lie this heuristic exists to avoid.
        size_t lead = pos;
        while (lead < end && (body[lead] == ' ' || body[lead] == '\t')) ++lead;
        if (lead + 3 <= end && body.compare(lead, 3, "```") == 0) {
            size_t t = lead + 3;
            while (t < end && (body[t] == ' ' || body[t] == '\t')) ++t;
            // Same rule highlight_row uses: a tag opens the block, a bare ``` closes it.
            fenced = t < end && body[t] != '`';
            pos = end + 1;
            continue;
        }
        if (fenced) {
            pos = end + 1;
            continue;
        }
        const DiffKind k = diff_kind_at(body, pos, end);
        if (k == DiffKind::Hunk || k == DiffKind::File || k == DiffKind::Patch) return true;
        if (k == DiffKind::Add || k == DiffKind::Del) {
            size_t head = pos + 1;
            while (head < end && ascii_space(body[head])) ++head;
            const std::string head_row = body.substr(head, end - head);
            // A prose head is not evidence: the bullet is a list item, not a deletion. Fall
            // through to the row advance below -- a `continue` here skips the advance and spins
            // on the same row forever.
            if (!prose_head(head_row) && code_head(head_row)) return true;
        }
        pos = end + 1;
    }
    return false;
}

std::vector<Span> highlight_row(const std::string& row, const Theme& th, CodeCtx& ctx) {
    std::vector<Span> out;
    auto push = [&](size_t a, size_t b, Style st) {
        if (b > a) out.emplace_back(row.substr(a, b - a), st);
    };
    size_t lead = 0;
    while (lead < row.size() && (row[lead] == ' ' || row[lead] == '\t')) ++lead;
    if (lead + 3 <= row.size() && row.compare(lead, 3, "```") == 0) {
        // A fence names a language, and it is a fence whether or not the body also looks like a
        // patch: a python block pasted inside a diff is python, and a `-` inside it is a
        // subtraction. A tag re-opens the block (a model that forgets to close one does not get
        // to hold the screen open forever); a bare ``` closes it. A name no file defines colours
        // nothing at all, because guessing a language is the same lie as calling a prose '-' a
        // deletion.
        size_t t = lead + 3;
        while (t < row.size() && (row[t] == ' ' || row[t] == '\t')) ++t;
        size_t z = t;
        while (z < row.size() && row[z] != ' ' && row[z] != '\t' && row[z] != '`' && row[z] != ':')
            ++z;
        const std::string tag = row.substr(t, z - t);
        ctx.carry.clear();   // a fence row ends whatever block the last one left open
        if (tag.empty()) {
            ctx.fence = false;
            ctx.lang = nullptr;
            ctx.hunk_rows = 0;
        } else {
            ctx.fence = true;
            ctx.lang = ctx.set ? ctx.set->find(tag) : nullptr;
            ctx.hunk_rows = 0;
        }
        push(0, row.size(), Style{th.code_fn, kNone, kBold});
        return out;
    }
    const Grammar& g = ctx.lang ? *ctx.lang : generic_grammar();
    if (ctx.fence) {
        // Inside a fence the language owns the row. A language declared as a patch format colours
        // +/-/@@ by its own rules; every other language colour its tokens and leaves a '-' alone.
        if (g.diff_rules) {
            const DiffKind k = diff_kind(row);
            if (k == DiffKind::Add) {
                push(0, 1, Style{th.diff_add, th.diff_add_bg, kBold});
                highlight_code(row, 1, th, out, g, &ctx);
                return out;
            }
            if (k == DiffKind::Del) {
                push(0, 1, Style{th.diff_del, th.diff_del_bg, kBold});
                highlight_code(row, 1, th, out, g, &ctx);
                return out;
            }
            if (k == DiffKind::Hunk || k == DiffKind::File || k == DiffKind::Patch) {
                push(0, row.size(), Style{th.diff_hunk, th.diff_hunk_bg, kBold});
                return out;
            }
        }
        highlight_code(row, 0, th, out, g, &ctx);
        return out;
    }
    // Outside a fence, patch colouring is scoped to evidence, never to the body. A hunk header
    // claims a fixed number of rows and a +/- outside that claim only counts when its own head
    // reads as code, so `- a prose dash` after a patch block is prose whatever the block held —
    // a body-wide flag is the coarse version of this rule and painted bullets as deletions.
    const DiffKind k = diff_kind(row);
    auto patch_code = [&](size_t from) {
        const Grammar* diff = ctx.set ? ctx.set->find("diff") : nullptr;
        highlight_code(row, from, th, out, diff ? *diff : g);
    };
    if (ctx.hunk_rows > 0) {
        if (k == DiffKind::Add || k == DiffKind::Del) {
            --ctx.hunk_rows;
            push(0, 1, k == DiffKind::Add ? Style{th.diff_add, th.diff_add_bg, kBold}
                                          : Style{th.diff_del, th.diff_del_bg, kBold});
            patch_code(1);
            return out;
        }
        // A context row belongs to the hunk and reads as plain text. Anything else spends the
        // claim early rather than borrowing patch colour from a row the header never promised.
        if (k == DiffKind::None && !row.empty() && ascii_space(row[0])) {
            --ctx.hunk_rows;
            push(0, row.size(), Style{th.text});
            return out;
        }
        ctx.hunk_rows = 0;
    }
    if (k == DiffKind::Hunk || k == DiffKind::File || k == DiffKind::Patch) {
        if (k == DiffKind::Hunk) ctx.hunk_rows = hunk_contract(row);
        push(0, row.size(), Style{th.diff_hunk, th.diff_hunk_bg, kBold});
        return out;
    }
    if ((k == DiffKind::Add || k == DiffKind::Del) && code_head(row.substr(1))) {
        push(0, 1, k == DiffKind::Add ? Style{th.diff_add, th.diff_add_bg, kBold}
                                      : Style{th.diff_del, th.diff_del_bg, kBold});
        patch_code(1);
        return out;
    }
    push(0, row.size(), Style{th.text});
    return out;
}

int paint_row(Canvas& c, int x, int y, const std::string& row, const Theme& th, CodeCtx& ctx,
              const Style& base, int max_w) {
    auto spans = highlight_row(row, th, ctx);
    if (spans.size() == 1 && spans[0].text == row && spans[0].st == Style{th.text})
        spans[0].st = base;
    const int limit = max_w < 0 ? c.w() - x : max_w;
    const int clamped = std::max(0, limit);
    int used = 0;
    for (const Span& s : spans) {
        if (used >= clamped) break;
        const int n = c.text(x + used, y, s.text, s.st, clamped - used);
        used += n;
        if (n < text_width(s.text)) break;
    }
    // The stripe's ground comes from the spans, not from re-reading the row: highlight_row has
    // already decided whether this row is a deletion, and a `-` inside a fence of another language
    // is not one. Re-classifying here would paint a ground the colouring refused to claim.
    const uint32_t bg = spans.empty() ? kNone : spans.front().st.bg;
    if (bg != kNone && used < clamped) c.fill(x + used, y, clamped - used, 1, Style{base.fg, bg, kNone});
    return used;
}

// ---------------- Scene: render side ----------------

Entry& Scene::push(Kind k, const std::string& text) {
    if (entries_.size() >= 400) {
        // The streaming cards are raw pointers into entries_. A live card that has aged to the
        // front (its llm_end never arrived, or 400 cards pushed past it) is about to be destroyed:
        // let go of it first, or the next streamed byte is written into freed memory.
        Entry* const oldest = &entries_.front();
        if (live_reason_ == oldest) live_reason_ = nullptr;
        if (live_say_ == oldest) live_say_ = nullptr;
        entries_.pop_front();
        cache_.pop_front();
        copy_hits_.clear();   // their indices just shifted; the next paint lays them again
        flash_idx_ = -1;
        if (printed_ > 0) --printed_;
    }
    Entry e;
    e.kind = k;
    e.text = text.size() > 64000 ? text.substr(0, 64000) : text;
    e.clock = hhmmss();
    entries_.push_back(std::move(e));
    cache_.emplace_back();
    return entries_.back();
}

void Scene::apply() {
    // The two channels are merged by feed order, not drained one after the other. Draining the
    // streams last would put every streamed byte after llm_end, so a call that streamed and then
    // ended would render its reasoning as still live — exactly what the suite caught. Draining
    // first would put it before llm_begin, which closes the previous call's cards.
    for (Event& e : q_.claim_all()) {
        flush_before(e.stamp);   // every run the producer stamped before this event
        apply(e);
    }
    flush_before(std::numeric_limits<uint64_t>::max());   // whatever arrived after the last event
}

// Flush whole runs, oldest first, up to (not including) `stamp`. A run is a stretch of bytes the
// streaming thread published between two events; the render thread cannot take half of it, because
// the card's clock, token count and feed order were published with the run's last byte.
void Scene::flush_before(uint64_t stamp) {
    for (;;) {
        const uint64_t len_r = reason_.len.load(std::memory_order_acquire);
        const uint64_t len_s = say_.len.load(std::memory_order_acquire);
        const bool r = len_r > reason_.read.load(std::memory_order_relaxed);
        const bool s = len_s > say_.read.load(std::memory_order_relaxed);
        if (r && reason_.run_end.load(std::memory_order_relaxed) < stamp && (!s || reason_.run_start.load(std::memory_order_relaxed) < say_.run_start.load(std::memory_order_relaxed)))
            flush_run(reason_, Kind::Reason, live_reason_);
        else if (s && say_.run_end.load(std::memory_order_relaxed) < stamp)
            flush_run(say_, Kind::Say, live_say_);
        else return;   // nothing pending is older than the event we are about to apply
    }
}

// The render thread's side of a stream buffer: take the published bytes, append them to the card,
// then move the read cursor so the writer may reuse them. The cursor is ours to write and the
// length is ours to read, so the two threads never touch the same byte at the same time — the
// writer's guard is exactly `len - read`, and we can only grow that gap by not running.
void Scene::flush_run(LiveBuf& b, Kind kind, Entry*& live) {
    const uint64_t len = b.len.load(std::memory_order_acquire);
    const uint64_t read = b.read.load(std::memory_order_relaxed);   // ours: read's only writer
    if (len == read) return;

    const uint64_t first_ns = b.first_ns.load(std::memory_order_relaxed);
    const clock::time_point first = first_ns ? clock::time_point(std::chrono::nanoseconds(first_ns)) : clock::now();

    std::string text;
    const size_t n = static_cast<size_t>(len - read);
    const size_t head = static_cast<size_t>(read % b.kCap);
    const size_t first_run = std::min(n, b.kCap - head);
    text.assign(b.bytes.data() + head, first_run);
    if (first_run < n) text.append(b.bytes.data(), n - first_run);

    if (kind == Kind::Reason) {
        if (!live) {
            live = &push(Kind::Reason, "");
            reason_t0_ = first;
        }
        live->text += text;
        cap_live(live->text);
        live->n += static_cast<long>(b.run_tokens.load(std::memory_order_relaxed));
        ++live->ver;
        phase_ = Phase::Reasoning;
    } else {
        if (live_reason_ && !live_reason_->resolved) {   // thinking is over once the answer starts
            live_reason_->ms = std::chrono::duration<double, std::milli>(first - reason_t0_).count();
            live_reason_->resolved = true;
            ++live_reason_->ver;
        }
        if (!live) live = &push(Kind::Say, "");
        live->text += text;
        cap_live(live->text);
        live->n += static_cast<long>(b.run_tokens.load(std::memory_order_relaxed));
        ++live->ver;
        phase_ = Phase::Writing;
    }
    b.read.store(len, std::memory_order_release);
}

void Scene::apply(Event& e) {
    auto tools_back = [&](auto pred) -> Entry* {
        for (auto it = entries_.rbegin(); it != entries_.rend(); ++it)
            if (it->kind == Kind::Tool && pred(*it)) return &*it;
        return nullptr;
    };
    switch (e.ev) {
    case Ev::Info:
        if (e.info) info_ = *e.info;
        break;
    case Ev::MaxTurns:
        info_.max_turns = static_cast<int>(e.token);
        break;
    case Ev::User:
        push(Kind::User, e.a);
        break;
    case Ev::Say: {
        Entry& t = push(Kind::Say, e.a);
        t.name = e.b;                            // a doc card's title; an answer has none
        t.ms = e.b.empty() ? last_.latency_ms : 0;
        t.resolved = true;
        break;
    }
    case Ev::Effort:
        info_.effort = e.a;
        break;
    case Ev::Tape:
        if (e.tape) {
            if (e.tape->epoch != tape_.epoch && repdigit_six(e.tape->epoch)) {
                note_epoch_ = e.tape->epoch;
                note_at_ = clock::now();
            }
            tape_ = *e.tape;
        }
        break;
    case Ev::Plan:
        if (e.plan) plan_ = *e.plan;
        break;
    case Ev::Recall:
        if (e.ok) {
            phase_ = Phase::Recalling;
            phase_t0_ = e.at;
        } else if (phase_ == Phase::Recalling) {
            phase_ = Phase::Thinking;
            phase_t0_ = e.at;
        }
        break;
    case Ev::Note:
        push(Kind::Note, e.a);
        break;
    case Ev::Art: {
        Entry& t = push(Kind::Art, "");
        t.art = e.art;
        t.resolved = true;
        break;
    }
    case Ev::Memory: {
        Entry& t = push(Kind::Memory, "");
        t.recall = e.recall;
        t.resolved = true;
        break;
    }
    case Ev::Error:
        push(Kind::Error, e.a);
        break;
    case Ev::Clear:
        entries_.clear();
        cache_.clear();
        live_reason_ = live_say_ = nullptr;
        printed_ = 0;
        scroll_ = 0;
        break;
    case Ev::ToolCall: {
        Entry& t = push(Kind::Tool, e.a);
        t.name = e.b;
        t.call_id = e.c;
        break;
    }
    case Ev::ToolBegin: {
        // earliest pending call of that name in this turn
        Entry* hit = nullptr;
        for (auto it = entries_.rbegin(); it != entries_.rend() && it->kind != Kind::User; ++it)
            if (it->kind == Kind::Tool && it->name == e.b && it->run == Run::Pending && it->token == 0) hit = &*it;
        if (hit) {
            hit->run = Run::Running;
            hit->token = e.token;
            ++hit->ver;
        }
        phase_ = Phase::Tools;
        phase_t0_ = e.at;
        running_tool_ = e.b;
        break;
    }
    case Ev::ToolEnd:
        if (Entry* t = tools_back([&](const Entry& x) { return x.token == e.token; })) {
            t->run = e.ok ? Run::Ok : Run::Failed;
            t->ms = e.ms;
            ++t->ver;
        }
        ++tools_turn_;
        break;
    case Ev::ToolResult:
        if (Entry* t = tools_back([&](const Entry& x) { return x.call_id == e.c && !x.resolved; })) {
            t->result = e.a.size() > 16000 ? e.a.substr(0, 16000) : e.a;
            t->resolved = true;
            if (t->run == Run::Pending || t->run == Run::Running)
                t->run = failed_result(t->result) ? Run::Failed : Run::Ok;
            ++t->ver;
        }
        break;
    case Ev::LlmBegin:
        close_live(e.at, 0);
        phase_ = Phase::Thinking;
        phase_t0_ = e.at;
        running_tool_.clear();
        break;
    case Ev::LlmEnd:
        // The endpoint's number is the fact: it replaces the estimate on the card this call wrote,
        // and the turn keeps a running output total so a later call adds to it instead of resetting.
        if (live_say_ && e.llm.completion_tokens > 0) live_say_->n = e.llm.completion_tokens;
        turn_out_ += e.llm.completion_tokens;
        close_live(e.at, e.llm.latency_ms);
        last_ = e.llm;
        in_total_ += e.llm.prompt_tokens;
        out_total_ += e.llm.completion_tokens;
        cached_total_ += e.llm.cached_tokens;
        ++calls_total_;
        ++turn_calls_;
        if (e.llm.gen_tps > 0) {
            tps_hist_.push_back(e.llm.gen_tps);
            if (tps_hist_.size() > 24) tps_hist_.pop_front();
        }
        // Verbose keeps the wire: one line per call with what answered, what the sends cost and
        // what the prompt was made of, plus the response headers worth reading. It is pushed
        // here, on the render thread, so the mode decides whether the entry exists at all --
        // the feed side cannot read the mode without racing the operator's /verbose.
        if (verb_ == Verbosity::Verbose) {
            push(Kind::Wire, wire_line(e.llm, tape_, in_total_, out_total_, cached_total_));
            if (!e.llm.headers.empty()) push(Kind::Wire, "headers · " + e.llm.headers);
        }
        break;
    case Ev::TurnBegin:
        busy_ = true;
        ++turns_;
        turn_calls_ = tools_turn_ = 0;
        turn_out_ = 0;
        turn_t0_ = phase_t0_ = e.at;
        phase_ = Phase::Thinking;
        scroll_ = 0;
        break;
    case Ev::TurnEnd: {
        if (!busy_) break;
        busy_ = false;
        close_live(e.at, 0);   // a stream cut by an interrupt
        // calls the loop skipped (interrupt) never get a result message
        for (auto it = entries_.rbegin(); it != entries_.rend() && it->kind != Kind::User; ++it)
            if (it->kind == Kind::Tool && !it->resolved) {
                it->resolved = true;
                it->run = Run::Failed;
                it->result = "{\"error\":\"cancelled\"}";
                ++it->ver;
            }
        phase_ = Phase::Idle;
        last_turn_ms_ = std::chrono::duration<double, std::milli>(e.at - turn_t0_).count();
        std::string r = "turn " + std::to_string(turns_) + " · " + std::to_string(turn_calls_) +
                        (turn_calls_ == 1 ? " call" : " calls");
        if (tools_turn_) r += " · " + std::to_string(tools_turn_) + (tools_turn_ == 1 ? " tool" : " tools");
        push(Kind::Rule, r + " · " + fmt_ms(last_turn_ms_));
        break;
    }
    }
}

// What one call did, on one line, for /verbose verbose: every clause is a fact the call
// produced. "http 200 (first 429) · 3 sends · 1.9s waited" is a rate limit that was waited out;
// "in 4,123 (960 cached, 23%)" is a prompt the server mostly already held. The tape and the
// ledger ride along because the interesting question about a call is what history it carried.
std::string wire_line(const LlmStats& s, const TapeView& tape, long in_total, long out_total, long cached_total) {
    auto pct = [](long a, long b) {
        return b > 0 ? std::to_string(static_cast<int>(100.0 * static_cast<double>(a) / static_cast<double>(b) + 0.5)) + "%"
                     : std::string("—");
    };
    std::string w = s.status > 0 ? "http " + std::to_string(s.status) : std::string("http —");
    if (s.first_status > 0) w += " (first " + std::to_string(s.first_status) + ")";
    w += " · " + std::to_string(s.attempts) + (s.attempts == 1 ? " send" : " sends");
    if (s.waited_ms > 0) {
        w += " · " + fmt_ms(s.waited_ms) + " waited (last " + fmt_ms(s.last_wait_ms) + ")";
        if (s.retry_after_s > 0) w += ", server asked " + std::to_string(s.retry_after_s) + "s";
    }
    if (s.prompt_tokens > 0) {
        w += " · in " + group(s.prompt_tokens);
        if (s.cached_tokens > 0) w += " (" + group(s.cached_tokens) + " cached, " + pct(s.cached_tokens, s.prompt_tokens) + ")";
    }
    if (s.completion_tokens > 0) w += " · out " + group(s.completion_tokens);
    if (s.gen_tps > 0) w += " · " + fmt1(s.gen_tps) + " t/s";
    if (s.pp_tps > 0) w += " · prefill " + fmt1(s.pp_tps) + " t/s";
    if (s.latency_ms > 0) w += " · " + fmt_ms(s.latency_ms);
    if (in_total > 0) {
        w += " · session " + fmt_tok(in_total) + " in / " + fmt_tok(out_total) + " out";
        if (cached_total > 0) w += " (" + pct(cached_total, in_total) + " cached)";
    }
    if (tape.on) {
        w += " · epoch " + std::to_string(tape.epoch) + " · tape " + std::to_string(tape.tape) + "/" +
             std::to_string(tape.history) + " msgs · " + fmt_tok(tape.tokens) + " tok";
        if (tape.rebase_at > 0)   // the watermarks a rebase is cut from: high, fast layer, the point itself
            w += " · marks " + fmt_tok(tape.high_at) + "/" + fmt_tok(tape.fast_layer) + "/" + fmt_tok(tape.rebase_at);
    }
    if (tape.plan_rev > 0)
        w += " · ledger rev " + std::to_string(tape.plan_rev) + (tape.plan_anchored ? " anchor" : " delta");
    if (tape.rebases + tape.rebases_skipped > 0) {
        w += " · rebases " + std::to_string(tape.rebases);
        if (tape.rebases_skipped) w += "+" + std::to_string(tape.rebases_skipped) + " skipped";
        if (!tape.rebase_last.empty()) w += " (" + tape.rebase_last + ")";
    }
    return w;
}

void Scene::close_live(clock::time_point at, double latency_ms) {
    if (live_reason_ && !live_reason_->resolved) {
        live_reason_->ms = std::chrono::duration<double, std::milli>(at - reason_t0_).count();
        live_reason_->resolved = true;
        ++live_reason_->ver;
    }
    if (live_say_) {
        live_say_->resolved = true;
        if (latency_ms > 0) live_say_->ms = latency_ms;
        ++live_say_->ver;
    }
    live_reason_ = live_say_ = nullptr;
}

void Scene::set_input(const std::u32string& line, size_t cursor, const std::string& hint) {
    input_ = line;
    cursor_ = std::min(cursor, line.size());
    hint_ = hint;
}

void Scene::scroll(int rows) { scroll_ = std::max(0, scroll_ + rows); }

double Scene::work_ms() const {
    if (!busy_) return last_turn_ms_;
    return std::chrono::duration<double, std::milli>(clock::now() - turn_t0_).count();
}

bool Scene::stale(size_t i, int w) const {
    const Cache& c = cache_[i];
    const Entry& e = entries_[i];
    if (c.tw != static_cast<int>(e.text.size())) return true;   // streamed text grew
    const int spin = e.kind == Kind::Tool && e.run == Run::Running ? tick_ % 10 : -1;
    const int view = e.kind == Kind::Reason ? static_cast<int>(view_) : -1;
    return c.w != w || c.ver != e.ver || c.spin != spin || c.view != view || c.verb != static_cast<int>(verb_);
}

const Canvas& Scene::block(size_t i, int w) {
    Cache& c = cache_[i];
    if (stale(i, w)) {
        const Entry& e = entries_[i];
        c.spots.clear();
        c.block = render(e, w, &c.spots);
        c.w = w;
        c.tw = static_cast<int>(e.text.size());
        c.ver = e.ver;
        c.spin = e.kind == Kind::Tool && e.run == Run::Running ? tick_ % 10 : -1;
        c.view = e.kind == Kind::Reason ? static_cast<int>(view_) : -1;
        c.verb = static_cast<int>(verb_);
    }
    return c.block;
}

namespace {

// ---- what language a tool's result is written in ----
//
// A fence names its language; a tool result does not, so the call has to say it. It does when it
// read a file: the extension of read_file's path, or of the file a shell reader (cat, sed, head...)
// was pointed at. A grep's rows carry their own file each. An MCP answer that is JSON is JSON.
// Anything else -- a program's output, a build log -- stays the body's colour: colouring
// `python3 run.py`'s output as Python would be the guess highlight.yaml exists to refuse.

// The extension of a path-like word, lowercased: "tools/run.py" -> "py", "Makefile" -> "".
std::string ext_of(std::string t) {
    while (!t.empty() && std::strchr("\"'`;,)(|&<>", t.back())) t.pop_back();
    while (!t.empty() && std::strchr("\"'`(<>", t.front())) t.erase(0, 1);
    if (const size_t colon = t.find(':'); colon != std::string::npos) t = t.substr(colon + 1);   // git show rev:path
    const size_t slash = t.find_last_of('/');
    const std::string base = slash == std::string::npos ? t : t.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= base.size() || base.size() - dot - 1 > 8) return {};
    std::string e = base.substr(dot + 1);
    for (char& ch : e) {
        if (!std::isalnum(static_cast<unsigned char>(ch))) return {};
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return e;
}

// The words of a command line, quotes taken off and the shell's separators as words of their own
// ("|", ";", "&"): enough to find each program and its file operands, not a shell.
std::vector<std::string> shell_words(const std::string& cmd) {
    std::vector<std::string> out;
    std::string cur;
    bool have = false;
    char q = 0;
    auto flush = [&] {
        if (have) out.push_back(cur);
        cur.clear();
        have = false;
    };
    for (char ch : cmd) {
        if (q) {
            if (ch == q) q = 0;
            else cur += ch;
            continue;
        }
        if (ch == '\'' || ch == '"') { q = ch; have = true; continue; }
        if (ch == ' ' || ch == '\t' || ch == '\n') { flush(); continue; }
        if (ch == '|' || ch == ';' || ch == '&') {
            flush();
            if (out.empty() || out.back() != std::string(1, ch)) out.push_back(std::string(1, ch));
            continue;
        }
        cur += ch;
        have = true;
    }
    flush();
    return out;
}

struct ResultCode {
    const Grammar* lang = nullptr;   // the language the rows are in; for grep rows, the fallback
    bool grep = false;               // rows are path:line:code, each in its own file's language
};

ResultCode result_code(const std::string& tool, const std::string& args, const std::string& body, const GrammarSet& set) {
    ResultCode rc;
    core::Json a;
    try { a = core::json_parse(args); } catch (...) {}
    auto arg = [&](const char* k) {
        const core::Json* v = a.type == core::Json::Obj ? core::json_get(a, k) : nullptr;
        return v && v->type == core::Json::Str ? v->str : std::string();
    };
    if (tool == "read_file" || tool == "write_file" || tool == "edit_file") {
        if (const std::string e = ext_of(arg("path")); !e.empty()) rc.lang = set.find(e);
        return rc;
    }
    if (tool == "read_file") {   // a numbered read: the path rides the first line, "     3|const ..."
        const size_t bar = body.find('|');
        if (bar != std::string::npos && bar > 0 &&
            std::all_of(body.begin(), body.begin() + static_cast<long>(bar),
                        [](char ch) { return std::isspace(static_cast<unsigned char>(ch)) != 0; })) {
            std::string p;
            for (char ch : body.substr(0, bar)) {
                if (ch == '\n') break;
                p += ch;
            }
            if (!p.empty())
                if (const std::string e = ext_of(p); !e.empty()) rc.lang = set.find(e);
        }
        return rc;
    }
    if (tool == "run_terminal") {
        static const char* const readers[] = {"cat", "sed", "head", "tail", "nl", "bat", "batcat", "less", "more", "tac"};
        static const char* const greps[] = {"grep", "egrep", "fgrep", "rg", "ag", "ack"};
        auto in = [](const auto& list, const std::string& w) {
            return std::any_of(std::begin(list), std::end(list), [&](const char* x) { return w == x; });
        };
        bool at_cmd = true;
        std::string prog;
        for (const auto& w : shell_words(arg("cmd"))) {
            if (w == "|" || w == ";" || w == "&") { at_cmd = true; prog.clear(); continue; }
            if (at_cmd) {
                if (w.find('=') != std::string::npos && w[0] != '-') continue;   // VAR=value before a program
                if (w == "sudo" || w == "env" || w == "time" || w == "command" || w == "nice") continue;
                const size_t sl = w.find_last_of('/');
                prog = sl == std::string::npos ? w : w.substr(sl + 1);
                at_cmd = false;
                if (in(greps, prog)) rc.grep = true;
                continue;
            }
            if (prog == "git" && (w == "grep" || w == "show")) {   // git grep rows; git show rev:path
                prog = w == "grep" ? "grep" : "cat";
                if (w == "grep") rc.grep = true;
                continue;
            }
            if (w.empty() || w[0] == '-' || !(in(readers, prog) || in(greps, prog))) continue;
            if (const std::string e = ext_of(w); !e.empty())
                if (const Grammar* g = set.find(e)) rc.lang = g;   // a grep on one file prints no path: its rows are this
        }
        return rc;
    }
    const size_t i = body.find_first_not_of(" \t\r\n");
    if (i != std::string::npos && (body[i] == '{' || body[i] == '[')) rc.lang = set.find("json");
    return rc;
}

// A grep row: "path:12:code", "path:12-code" (context), "path:code" (no -n), "12:code" (one file).
struct GrepRow {
    size_t path_end = 0, num_b = 0, num_e = 0, code = 0;
    bool ok = false;
};

GrepRow grep_row(const std::string& r) {
    GrepRow g;
    const size_t colon = r.find(':');
    if (colon == std::string::npos || colon == 0) return g;
    const bool digits = std::all_of(r.begin(), r.begin() + static_cast<long>(colon),
                                    [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0; });
    if (digits) {
        g.num_b = 0, g.num_e = colon, g.code = colon + 1, g.ok = true;
        return g;
    }
    if (r.find(' ') < colon || r.find('\t') < colon) return g;   // a colon inside prose, not after a path
    g.path_end = colon;
    size_t k = colon + 1;
    while (k < r.size() && std::isdigit(static_cast<unsigned char>(r[k]))) ++k;
    if (k > colon + 1 && k < r.size() && (r[k] == ':' || r[k] == '-')) g.num_b = colon + 1, g.num_e = k, g.code = k + 1;
    else g.code = colon + 1;
    g.ok = true;
    return g;
}

// "exit 0 · " in front of a shell's first row: the harness's words, not the output's.
size_t exit_prefix(const std::string& r) {
    if (r.rfind("exit ", 0) != 0) return 0;
    const size_t dot = r.find(" · ");
    return dot == std::string::npos || dot > 16 ? 0 : dot + std::strlen(" · ");
}

}  // namespace

Canvas Scene::render(const Entry& e, int w, std::vector<CopySpot>* spots) const {
    switch (e.kind) {
    case Kind::User: {
        const auto lines = wrap(e.text, w - 3, verb_ == Verbosity::Minimal ? 4 : verb_ == Verbosity::Verbose ? 30 : 10);
        Canvas c(w, static_cast<int>(lines.size()) + 2);
        const Style bar{th_.gold};
        c.put(0, 0, U'▍', bar);
        const int n = c.text(2, 0, "you", Style{th_.gold, kNone, kBold});
        c.text(3 + n, 0, "· " + e.clock, Style{th_.muted});
        for (size_t k = 0; k < lines.size(); ++k) {
            c.put(0, static_cast<int>(k) + 1, U'▍', bar);
            c.text(2, static_cast<int>(k) + 1, lines[k], Style{th_.text});
        }
        return c;
    }
    case Kind::Say: {
        // dynamic height: the box grows with the stream as it writes (capped),
        // then shrinks to the laid-out answer once resolved.
        const int cap = e.resolved ? 0 : (verb_ == Verbosity::Minimal ? 8 : verb_ == Verbosity::Verbose ? 64 : 24);
        const Style b{th_.response};
        const auto frame = [&](Canvas& c, int h) {
            c.box(0, 0, w, h - 1, b, true);
            c.put(2, 0, U'┤', b);
            c.put(3, 0, U' ', b);
            const int n = c.gradient(4, 0, e.name.empty() ? th_.response_label : e.name, th_.title, th_.hot, th_.gold, kBold);
            c.put(4 + n, 0, U' ', b);
            c.put(5 + n, 0, U'├', b);
            if (e.ms > 0) c.title_right(w - 2, 0, fmt_ms(e.ms), Style{th_.muted}, b);
        };
        if (looks_like_diff(e.text) && e.text.find("```") == std::string::npos) {   // a bare patch keeps its rows and its +/-
            const auto lines = wrap(e.text, w - 4, cap);
            const int h = static_cast<int>(lines.size()) + 3;
            Canvas c(w, h);
            frame(c, h);
            CodeCtx ctx;
            ctx.diff_body = true;
            ctx.set = &grammars_;
            for (size_t k = 0; k < lines.size(); ++k) paint_row(c, 2, static_cast<int>(k) + 1, lines[k], th_, ctx, Style{th_.text}, w - 4);
            return c;
        }
        const MdOut md = render_markdown(e.text, w - 4, th_, &grammars_, !e.resolved, cap);
        const int h = md.canvas.h() + 3;
        Canvas c(w, h);
        frame(c, h);
        c.blit(md.canvas, 0, 2, 1, md.canvas.h());
        if (spots)
            for (const CopySpot& sp : md.spots) spots->push_back({sp.x + 2, sp.y + 1, sp.text});
        return c;
    }
    case Kind::Tool: {
        // dynamic height: arguments and result previews are capped by verbosity:
        // quiet shows a glance, verbose opens what the call actually carried. Both caps
        // announce themselves -- a card that hides its own cut tells the operator the
        // tool produced what the card shows.
        const bool verbose = verb_ == Verbosity::Verbose;
        const int aw = std::clamp(w - 4, 40, verbose ? 112 : 96);
        // flat_args first (it repairs a cut-off JSON blob into key="v" form),
        // then wrap: long args get their rows instead of one clipped line.
        const int arg_rows = verb_ == Verbosity::Minimal ? 2 : verbose ? 20 : 6;
        const int arg_w = verbose ? 240 : verb_ == Verbosity::Minimal ? 40 : 60;
        // A shell call shows its command on rows of its own, in the shell's grammar; the other
        // arguments (intent, timeout...) follow muted. No bash grammar loaded, or no cmd: as before.
        std::vector<std::string> alines;
        size_t cmd_rows = 0;
        const Grammar* const sh = e.name == "run_terminal" ? grammars_.find("bash") : nullptr;
        if (sh) {
            std::string rest;
            if (const std::string cmd = shell_cmd(e.text, arg_w, rest); !cmd.empty()) {
                alines = wrap(cmd, aw, arg_rows);
                cmd_rows = alines.size();
                if (!rest.empty())
                    for (auto& l : wrap(rest, aw, verb_ == Verbosity::Minimal ? 1 : 2)) alines.push_back(std::move(l));
            }
        }
        if (alines.empty()) {
            alines = wrap(flat_args(e.text, arg_w), aw, arg_rows);
            while (alines.size() > 1 && alines.front().empty()) alines.erase(alines.begin());
        }
        bool err = false;
        ResultFacts f;
        std::vector<std::string> rlines;
        long rows_hidden = 0, acct_hidden = 0;
        std::string acct;
        std::vector<std::string> acct_rows;
        if (e.resolved) {
            f = result_facts(e.result);
            err = f.err;
            const int res_rows = verb_ == Verbosity::Minimal ? 3 : verbose ? 48 : 12;
            rlines = wrap_rows(f.body.empty() ? std::string("(empty)") : f.body, w - 6, res_rows, rows_hidden);
            acct = verbose ? result_account(f) : std::string();
            // The account wraps rather than clips: a single row cut mid-sentence reads as
            // a complete sentence, which is exactly the claim this card exists to retract.
            if (!acct.empty()) acct_rows = wrap_rows(acct, w - 6, 2, acct_hidden);
        }
        // rows the card did not show, plus the tool's own accounting, when each has something to say
        const int extra = (rows_hidden > 0 ? 1 : 0) + static_cast<int>(acct_rows.size()) + (acct_hidden > 0 ? 1 : 0);
        const int h = static_cast<int>(alines.size()) + (e.resolved ? static_cast<int>(rlines.size()) + 1 : 1) + extra + 3;
        Canvas c(w, h);
        const uint32_t bc = e.run == Run::Failed ? th_.error : e.run == Run::Running ? th_.accent : th_.dim;
        const Style b{bc};
        c.box(0, 0, w, h - 1, b, false);
        c.put(1, 0, U' ', b);
        c.put(2, 0, U'▸', Style{th_.gold, kNone, kBold});
        c.put(3, 0, U' ', b);
        std::string st;
        Style ss{th_.muted};
        switch (e.run) {
        case Run::Pending: st = "queued"; break;
        case Run::Running: {
            std::string g;
            encode(g, kSpin[tick_ % 10]);
            st = g + " running";
            ss = Style{th_.hot};
            break;
        }
        case Run::Ok: st = "✓ " + (e.ms > 0 ? fmt_ms(e.ms) : std::string("done")); ss = Style{th_.ok}; break;
        case Run::Failed: st = "✗ " + (e.ms > 0 ? fmt_ms(e.ms) : std::string("failed")); ss = Style{th_.error}; break;
        }
        // Header budget: the status keeps its ground and the name gives way, never the
        // reverse. The old fixed name budget (w - 26) silently clipped a long status
        // onto the name, so truth lost characters first at narrow widths.
        const int max_sw = std::max(8, w - 34);
        // The tool's cut rides the status, so a folded card still says it was cut.
        if (e.resolved) {
            const std::string loss = loss_datum(f, verb_, std::max(0, max_sw - text_width(st) - 3));
            if (!loss.empty()) st += " · " + loss;
        }
        const int sw = text_width(st);   // "─ ✓ 1.2s · 978.3 KB dropped ┐"
        const int n = c.text(4, 0, e.name, Style{th_.accent, kNone, kBold}, std::max(8, w - sw - 10));
        c.put(4 + n, 0, U' ', b);
        c.put(w - sw - 3, 0, U' ', b);
        c.text(w - sw - 2, 0, st, ss);
        c.put(w - 2, 0, U' ', b);
        int ry = 1;
        CodeCtx args_ctx;
        args_ctx.diff_body = looks_like_diff(e.text);
        const bool args_code = args_ctx.diff_body || e.text.find("```") != std::string::npos;
        CodeCtx sh_ctx;   // one context across the command's rows: a quote opened on one closes on the next
        sh_ctx.fence = true;
        sh_ctx.set = &grammars_;
        sh_ctx.lang = sh;
        for (size_t k = 0; k < alines.size(); ++k, ++ry) {
            if (alines[k].empty()) continue;
            if (k < cmd_rows) paint_row(c, 2, ry, alines[k], th_, sh_ctx, Style{th_.text}, w - 4);
            else if (args_code) paint_row(c, 2, ry, alines[k], th_, args_ctx, Style{th_.muted}, w - 4);
            else c.text(2, ry, alines[k], Style{th_.muted});
        }
        if (e.resolved) {
            c.text(2, ry++, "◂", Style{err ? th_.error : th_.ok, kNone, kBold});
            CodeCtx res_ctx;
            res_ctx.diff_body = looks_like_diff(f.body);
            const bool fenced = f.body.find("```") != std::string::npos;
            const Style base{err ? th_.error : th_.text};
            // A result the call says is code (a file it read, a grep's rows, JSON) colours like a
            // fence of that language. A failed call keeps the error colour: that is its message.
            const ResultCode rc = fenced || err ? ResultCode{} : result_code(e.name, e.text, f.body, grammars_);
            // A body that carries its own fences colours them; a bare patch still keeps its rows.
            const bool res_rows = res_ctx.diff_body && !fenced;
            CodeCtx lang_ctx;
            lang_ctx.fence = true;
            lang_ctx.set = &grammars_;
            lang_ctx.lang = rc.lang;
            const Style mut{th_.muted}, sep{th_.dim};
            for (size_t k = 0; k < rlines.size(); ++k) {
                const int y = ry + static_cast<int>(k);
                if (res_rows) { paint_row(c, 4, y, rlines[k], th_, res_ctx, base, w - 8); continue; }
                if (!rc.lang && !rc.grep && !fenced) { c.text(4, y, rlines[k], base); continue; }
                std::string row = rlines[k];
                int x = 4;
                if (k == 0) {
                    if (const size_t p = exit_prefix(row)) {
                        x += c.text(x, y, row.substr(0, p), mut);
                        row = row.substr(p);
                    }
                }
                if (fenced) { paint_row(c, x, y, row, th_, res_ctx, base, std::max(0, w - 4 - x)); continue; }
                if (!rc.lang && !rc.grep) { c.text(x, y, row, base); continue; }
                if (rc.grep) {
                    if (const GrepRow g = grep_row(row); g.ok) {
                        if (g.path_end) {
                            x += c.text(x, y, row.substr(0, g.path_end), Style{th_.accent});
                            x += c.text(x, y, ":", sep);
                            const Grammar* own = grammars_.find(ext_of(row.substr(0, g.path_end)));
                            lang_ctx.lang = own ? own : rc.lang;
                        }
                        if (g.num_e > g.num_b) {
                            x += c.text(x, y, row.substr(g.num_b, g.num_e - g.num_b), Style{th_.code_num});
                            x += c.text(x, y, row.substr(g.num_e, 1), sep);
                        }
                        row = row.substr(g.code);
                    }   // a wrapped tail or a summary row keeps the language of the row before it
                    if (!lang_ctx.lang) { c.text(x, y, row, base, std::max(0, w - 4 - x)); continue; }
                }
                paint_row(c, x, y, row, th_, lang_ctx, base, std::max(0, w - 4 - x));
            }
            ry += static_cast<int>(rlines.size());
            if (!acct_rows.empty()) {
                for (size_t k = 0; k < acct_rows.size(); ++k)
                    c.text(4, ry + static_cast<int>(k), acct_rows[k], Style{th_.muted});
                ry += static_cast<int>(acct_rows.size());
                if (acct_hidden > 0)
                    c.text(4, ry++, "… +" + group(acct_hidden) + " rows of accounting not shown",
                           Style{th_.muted, kNone, kDim});
            }
            if (rows_hidden > 0) {
                const std::string t = verbose ? "… +" + group(rows_hidden) + " rows past the verbose cap"
                                             : "… +" + group(rows_hidden) + " rows not shown (verbose opens them)";
                c.text(4, ry++, t, Style{th_.muted, kNone, kDim});
            }
        } else if (e.run == Run::Running) {
            c.text(2, ry, "◂ …", Style{th_.muted});
        }
        return c;
    }
    case Kind::Note: {
        const auto lines = wrap(e.text, w - 2, verb_ == Verbosity::Minimal ? 1 : verb_ == Verbosity::Verbose ? 40 : 16);
        Canvas c(w, static_cast<int>(lines.size()));
        c.put(0, 0, U'·', Style{th_.accent});
        for (size_t k = 0; k < lines.size(); ++k) c.text(2, static_cast<int>(k), lines[k], Style{th_.muted});
        return c;
    }
    case Kind::Art: {
        const auto rows = e.art ? (*e.art)(w) : std::vector<std::vector<Span>>{};
        Canvas c(w, static_cast<int>(rows.size()));
        for (size_t y = 0; y < rows.size(); ++y) {
            int x = 0;
            for (const Span& s : rows[y]) x += c.text(x, static_cast<int>(y), s.text, s.st);
        }
        return c;
    }
    case Kind::Wire: {
        // A measurement, not part of the conversation: dim, with the wire's own mark, so a row
        // that names an HTTP status can never be read as something the model said.
        const auto lines = wrap(e.text, w - 4);
        Canvas c(w, static_cast<int>(lines.size()));
        if (!lines.empty()) c.put(0, 0, U'⟐', Style{th_.accent});
        for (size_t k = 0; k < lines.size(); ++k) c.text(2, static_cast<int>(k), lines[k], Style{th_.muted, kNone, kDim});
        return c;
    }
    case Kind::Error: {
        const auto lines = wrap(e.text, w - 4, verb_ == Verbosity::Minimal ? 3 : verb_ == Verbosity::Verbose ? 32 : 8);
        const int h = static_cast<int>(lines.size()) + 3;
        Canvas c(w, h);
        const Style b{th_.error};
        c.box(0, 0, w, h - 1, b, true);
        c.title(2, 0, "✗ error", Style{th_.error, kNone, kBold}, b);
        for (size_t k = 0; k < lines.size(); ++k) c.text(2, static_cast<int>(k) + 1, lines[k], Style{th_.error});
        return c;
    }
    case Kind::Reason: {
        // dashed, dim: thought, not output. Tail = fixed height, so a live
        // stream never moves the cards below it.
        const std::string head = e.resolved ? "◈ thought" : "◈ thinking";
        std::string meta = (e.resolved ? "" : "≈") + fmt_tok(e.n) + " tok";   // estimated until the call ends
        if (e.ms > 0) meta += " · " + fmt_ms(e.ms);
        const Style dim{th_.dim}, txt{th_.muted, kNone, kItalic};
        if (view_ == ReasonView::Hide || verb_ == Verbosity::Minimal) {
            Canvas c(w, 2);
            const int n = c.text(0, 0, head, Style{th_.accent, kNone, kItalic});
            c.text(n + 1, 0, "· " + meta + " · /reasoning show", txt);
            return c;
        }
        // dynamic height: Full shows every line; Tail grows with the stream
        // up to its cap and always keeps the NEWEST lines (cut the front).
        auto lines = wrap(e.text.empty() ? std::string("…") : e.text, w - 4);
        while (lines.size() > 1 && lines.front().empty()) lines.erase(lines.begin());
        while (lines.size() > 1 && lines.back().empty()) lines.pop_back();
        // how much the cap will hide has to be read off BEFORE the cut
        const size_t first = (view_ == ReasonView::Full || verb_ == Verbosity::Verbose || static_cast<int>(lines.size()) <= kReasonRows)
            ? 0
            : lines.size() - static_cast<size_t>(kReasonRows);
        if (first > 0) lines.erase(lines.begin(), lines.begin() + first);
        const int rows = static_cast<int>(lines.size());
        Canvas c(w, rows + 3);
        for (int i = 1; i < w - 1; ++i) {
            c.put(i, 0, U'╌', dim);
            c.put(i, rows + 1, U'╌', dim);
        }
        for (int j = 1; j <= rows; ++j) {
            c.put(0, j, U'┆', dim);
            c.put(w - 1, j, U'┆', dim);
        }
        c.put(0, 0, U'╭', dim);
        c.put(w - 1, 0, U'╮', dim);
        c.put(0, rows + 1, U'╰', dim);
        c.put(w - 1, rows + 1, U'╯', dim);
        c.title(2, 0, head, Style{th_.accent, kNone, kItalic | kBold}, dim);
        c.title_right(w - 2, 0, meta, Style{th_.muted}, dim);
        if (first > 0) c.title_right(w - 2, rows + 2, "↑ " + std::to_string(first) + " lines · /reasoning full", Style{th_.muted}, dim);
        CodeCtx ctx;
        ctx.diff_body = looks_like_diff(e.text);
        ctx.set = &grammars_;
        const bool code = ctx.diff_body || e.text.find("```") != std::string::npos;
        for (size_t k = 0; k < lines.size(); ++k) {
            if (code) paint_row(c, 2, 1 + static_cast<int>(k), lines[k], th_, ctx, txt, w - 4);
            else c.text(2, 1 + static_cast<int>(k), lines[k], txt);
        }
        return c;
    }
    case Kind::Memory: {
        // one row per memory the turn carries: what the model reads, by id
        const int kRows = verb_ == Verbosity::Minimal ? 6 : verb_ == Verbosity::Verbose ? 24 : 12;
        const RecallView empty;
        const RecallView& v = e.recall ? *e.recall : empty;
        const int extra = v.skill.empty() ? 0 : 1;
        const int shown = std::min(static_cast<int>(v.rows.size()), kRows - extra);
        const int more = static_cast<int>(v.rows.size()) - shown;
        const int h = shown + extra + (more > 0 ? 1 : 0) + 3;
        Canvas c(w, h);
        const Style b{th_.dim};
        c.box(0, 0, w, h - 1, b, true);
        const int tw = c.title(2, 0, "◈ mazemaker", Style{th_.gold, kNone, kBold}, b);
        if (const int room = w - 9 - tw; room >= 6) c.title_right(w - 2, 0, clip(v.meta, room), Style{th_.muted}, b);
        // fixed columns: glyph · #id · label · score · snippet
        int idw = 2;
        for (int k = 0; k < shown; ++k) idw = std::max(idw, 1 + static_cast<int>(std::to_string(v.rows[static_cast<size_t>(k)].id).size()));
        const int lw = std::clamp((w - 12) / 4, 10, 30);
        int y = 1;
        for (int k = 0; k < shown; ++k, ++y) {
            const MemoryRow& r = v.rows[static_cast<size_t>(k)];
            const char* glyph = r.kind == 'l' ? "↳" : r.kind == 'f' ? "∴" : r.kind == 'e' ? "⟲" : r.kind == 's' ? "⚙" : r.kind == 'c' ? "∿" : r.kind == 'p' ? "≡" : "◆";
            c.text(2, y, glyph, Style{r.kind == 'r' ? th_.gold : th_.accent, kNone, kBold});
            int x = 4;
            const std::string id = "#" + std::to_string(r.id);
            c.text(x + idw - text_width(id), y, id, Style{th_.gold});
            x += idw + 1;
            c.text(x, y, clip(r.label, lw), Style{th_.accent});
            x += lw + 1;
            if (r.score > 0) {
                char sc[16];
                std::snprintf(sc, sizeof sc, "%.2f", std::min(r.score, 9.99));
                c.text(x, y, sc, Style{th_.muted});
            }
            x += 5;
            if (x < w - 3) c.text(x, y, clip(r.text, w - 2 - x), Style{th_.text});
        }
        if (more > 0) c.text(4, y++, "+ " + std::to_string(more) + " more · /context", Style{th_.muted});
        if (extra) {
            const int n = c.text(2, y, "✦", Style{th_.gold, kNone, kBold});
            c.text(3 + n, y, clip("skill " + v.skill + " · skill_load(\"" + v.skill + "\")", w - 5 - n),
                   Style{th_.accent});
        }
        return c;
    }
    case Kind::Rule: {
        Canvas c(w, 2);
        const std::string label = " " + e.text + " ";
        c.fill(0, 0, w, 1, Style{th_.session_border}, U'─');
        c.text(std::max(0, (w - text_width(label)) / 2), 0, label, Style{th_.muted});
        return c;
    }
    }
    return Canvas(w, 1);
}

void Scene::paint_splash(Frame& f, int x, int y, int w, int h) const {
    const int logo_w = text_width(kLogo[0]);
    auto center = [&](int row, const std::string& s, Style st) {
        const std::string t = clip(s, w);
        f.text(x + std::max(0, (w - text_width(t)) / 2), row, t, st);
    };
    if (h < 10 || w < logo_w + 2) {
        center(y + h / 2, th_.welcome, Style{th_.accent, kNone, kItalic});
        return;
    }
    const int ly = y + std::max(0, (h - 10) / 2), lx = x + (w - logo_w) / 2;
    for (int r = 0; r < 3; ++r) {
        int cx = lx;
        for (size_t i = 0; kLogo[r][i];) {
            const char32_t ch = decode(kLogo[r], i);
            const double t = static_cast<double>(cx - lx) / std::max(1, logo_w - 1);
            f.put(cx++, ly + r, ch, Style{tri(th_.border, th_.title, th_.gold, t), kNone, kBold});
        }
    }
    center(ly + 4, "c++ agent harness  ·  " + (info_.model.empty() ? std::string("no model") : info_.model), Style{th_.muted});
    center(ly + 6, th_.welcome, Style{th_.accent, kNone, kItalic});
    center(ly + 8, "enter send  ·  esc interrupt  ·  ↑↓ history  ·  pgup/pgdn scroll  ·  /help", Style{th_.muted});
}

std::string Scene::entry_text(size_t i) const {
    if (i >= entries_.size()) return {};
    const Entry& e = entries_[i];
    std::string o;
    if (e.kind == Kind::Tool) {
        o = e.name;
        if (!e.text.empty()) o += " " + e.text;
        if (e.resolved && !e.result.empty()) o += "\n\n" + result_facts(e.result).body;
    } else if (e.kind == Kind::Memory) {
        if (e.recall)
            for (const MemoryRow& r : e.recall->rows)
                o += (o.empty() ? "" : "\n") + ("#" + std::to_string(r.id) + " " + r.label + "  " + r.text);
    } else {
        o = e.text;
    }
    return dd::tools::sanitize_display_text(o);
}

std::optional<std::string> Scene::copy_at(int col, int row) {
    for (const CopyHit& h : copy_hits_) {
        if (row != h.y || col < h.x - 1 || col > h.x) continue;   // the corner and the cell inside it
        flash_idx_ = static_cast<int>(h.idx);
        flash_spot_ = h.spot;
        flash_until_ = tick_ + 12;
        if (h.spot >= 0 && h.idx < cache_.size() && static_cast<size_t>(h.spot) < cache_[h.idx].spots.size())
            return cache_[h.idx].spots[static_cast<size_t>(h.spot)].text;
        return entry_text(h.idx);
    }
    return std::nullopt;
}

// ---- tabs: the main panel's top border is the tab bar ----

void Scene::paint_tabbar(Frame& f, int x, int y, int w) {
    const Style b{th_.border};
    tab_hits_.clear();
    int running = 0;
    for (const AgentLane& a : agents_)
        if (a.state == 'r') ++running;
    struct Label { Tab t; std::string text; };
    const Label labels[] = {{Tab::Chat, "⟁ ARIADNE"},
                            {Tab::Cpp, "C++"},
                            {Tab::Agents, running ? "AGENTS ●" + std::to_string(running) : std::string("AGENTS")},
                            {Tab::Options, "OPTIONS"}};
    int cx = x + 2;
    for (const Label& l : labels) {
        const int lw = text_width(l.text), tw = lw + 4;
        if (cx + tw > x + w - 2) break;
        const bool on = l.t == tab_;
        f.put(cx, y, U'┤', b);
        f.put(cx + 1, y, U' ', b);
        if (on) f.gradient(cx + 2, y, l.text, th_.border, th_.title, th_.gold, kBold);
        else f.text(cx + 2, y, l.text, Style{l.t == Tab::Agents && running ? th_.ok : th_.muted});
        f.put(cx + 2 + lw, y, U' ', b);
        f.put(cx + 3 + lw, y, U'├', b);
        tab_hits_.push_back({cx, cx + tw, l.t});
        cx += tw;
        if (cx < x + w - 2) f.put(cx++, y, U'─', b);
    }
    tab_end_ = cx;
}

void Scene::paint_epoch_note(Frame& f, int x, int y, int w) {
    if (note_epoch_ <= 0) return;
    constexpr double kHoldMs = 9000, kFadeMs = 1600, kTypeMs = 55;
    const double age = std::chrono::duration<double, std::milli>(clock::now() - note_at_).count();
    if (age >= kHoldMs) {
        note_epoch_ = 0;
        return;
    }
    const std::u32string full = from_utf8("... by three they come");
    const int total = static_cast<int>(full.size());
    const int shown = std::clamp(static_cast<int>(age / kTypeMs), 0, total);
    const double fade = age > kHoldMs - kFadeMs ? (age - (kHoldMs - kFadeMs)) / kFadeMs : 0.0;
    const bool dip = static_cast<int>(age / 110.0) % 13 == 7;
    const uint32_t col = mix(dip ? th_.dim : th_.error, th_.border, fade);
    const int slot = total + 4, x0 = x + w - 2 - slot;
    if (x0 <= tab_end_ + 1) return;
    const Style b{th_.border}, t{col, kNone, kBold};
    f.put(x0, y, U'┤', b);
    f.put(x0 + 1, y, U' ', t);
    for (int i = 0; i < total; ++i) f.put(x0 + 2 + i, y, i < shown ? full[static_cast<size_t>(i)] : U' ', t);
    f.put(x0 + 2 + total, y, U' ', t);
    f.put(x0 + 3 + total, y, U'├', b);
}

bool Scene::animating() const {
    if (note_epoch_ > 0) return true;
    if (tab_ == Tab::Agents || tab_ == Tab::Cpp)
        for (const AgentLane& a : agents_)
            if (a.state == 'r') return true;
    return false;
}

bool Scene::click(int col, int row) {
    if (row == 0)
        for (const TabHit& h : tab_hits_)
            if (col >= h.x0 && col < h.x1) {
                set_tab(h.t);
                return true;
            }
    if (tab_ == Tab::Agents) {
        for (const LaneHit& h : lane_hits_)
            if (col >= h.x && col < h.x + h.w && row >= h.y && row < h.y + h.h) {
                focus_serial_ = focus_serial_ == h.serial ? 0 : h.serial;
                return true;
            }
        if (focus_serial_) {
            focus_serial_ = 0;
            return true;
        }
    }
    if (tab_ == Tab::Options && opt_y0_ >= 0 && row >= opt_y0_ && (row - opt_y0_) % 3 < 2 && (row - opt_y0_) / 3 < opt_n_) {
        opt_sel_ = (row - opt_y0_) / 3;
        options_change(+1);
        return true;
    }
    return false;
}

bool Scene::wheel(int rows) {
    if (tab_ == Tab::Chat) return false;
    if (tab_ == Tab::Agents && !focus_serial_) agents_scroll_ = std::max(0, agents_scroll_ - (rows > 0 ? 1 : -1));
    return true;
}

namespace {
constexpr int kOptBase = 4;   // verbosity, reasoning, sidebar, agents; the skin row joins when the owner wires a roster
}

void Scene::options_move(int d) {
    const int n = kOptBase + (skin_roster_.empty() ? 0 : 1);
    opt_sel_ = ((opt_sel_ + d) % n + n) % n;
}

void Scene::options_change(int d) {
    auto step = [d](int v, int n) { return ((v + d) % n + n) % n; };
    switch (opt_sel_) {
    case 0: {
        const int i = step(verb_ == Verbosity::Minimal ? 0 : verb_ == Verbosity::Normal ? 1 : 2, 3);
        const Verbosity v = i == 0 ? Verbosity::Minimal : i == 1 ? Verbosity::Normal : Verbosity::Verbose;
        set_verbosity(v);
        if (on_verbosity) on_verbosity(v);
        break;
    }
    case 1: {
        const int i = step(view_ == ReasonView::Tail ? 0 : view_ == ReasonView::Full ? 1 : 2, 3);
        view_ = i == 0 ? ReasonView::Tail : i == 1 ? ReasonView::Full : ReasonView::Hide;
        break;
    }
    case 2:
        sidebar_off_ = !sidebar_off_;
        invalidate_all();
        break;
    case 3: agents_view_ = step(agents_view_, 2); break;
    case 4: {
        if (skin_roster_.empty()) break;
        skin_cur_ = step(skin_cur_, static_cast<int>(skin_roster_.size()));
        if (on_skin) on_skin(skin_roster_[static_cast<size_t>(skin_cur_)]);
        break;
    }
    default: break;
    }
}

void Scene::paint_options(Frame& f, int x, int y, int w, int h) const {
    const Style mut{th_.muted}, val{th_.text}, lab{th_.label};
    f.text(x, y, clip("↑↓ choose · ←→ or enter changes · click a row · alt-1…4 or F1…F4 switch tabs", w), mut);
    struct Opt { const char* name; std::vector<std::string> choices; int cur; const char* help; };
    std::vector<Opt> opts = {
        {"verbosity", {"off", "normal", "on"}, verb_ == Verbosity::Minimal ? 0 : verb_ == Verbosity::Normal ? 1 : 2,
         "cards fold to a glance · the default glance · full arguments, results and accounting (the log level follows)"},
        {"reasoning", {"tail", "full", "hide"}, view_ == ReasonView::Tail ? 0 : view_ == ReasonView::Full ? 1 : 2,
         "a live tail of the thinking · every line · one line"},
        {"sidebar", {"auto", "hidden"}, sidebar_off_ ? 1 : 0, "the session panel on the right, when the terminal is wide enough"},
        {"agents", {"tiles", "list"}, agents_view_, "the Agents tab: a wall of tiles, or one row per agent"},
    };
    if (!skin_roster_.empty())
        opts.push_back({"skin", skin_roster_, skin_cur_, "the palette, live — the switch /skin <name> makes"});
    opt_y0_ = y + 2;
    opt_n_ = static_cast<int>(opts.size());
    for (size_t i = 0; i < opts.size(); ++i) {
        const int ry = y + 2 + static_cast<int>(i) * 3;
        if (ry + 1 >= y + h) break;
        const bool sel = static_cast<int>(i) == opt_sel_;
        f.text(x, ry, sel ? "▸" : " ", Style{th_.hot, kNone, kBold});
        f.text(x + 2, ry, opts[i].name, sel ? Style{th_.text, kNone, kBold} : lab);
        int cx = x + 16;
        const std::vector<std::string>& ch = opts[i].choices;
        size_t lo = 0, hi = ch.size();
        if (ch.size() > 4) {   // a slider shows its neighbourhood, not the whole rail
            const int c = std::max(0, std::min(opts[i].cur, static_cast<int>(ch.size()) - 1));
            lo = static_cast<size_t>(c >= 2 ? c - 2 : 0);
            hi = std::min(ch.size(), lo + 4);
        }
        if (lo > 0) { f.text(cx, ry, "◂", mut); cx += 2; }
        for (size_t c = lo; c < hi; ++c) {
            const bool on = static_cast<int>(c) == opts[i].cur;
            const std::string chip = " " + ch[c] + " ";
            cx += f.text(cx, ry, chip, on ? Style{th_.status_bg, th_.accent, kBold} : mut) + 1;
        }
        if (hi < ch.size()) f.text(cx, ry, "▸", mut);
        f.text(x + 16, ry + 1, clip(opts[i].help, w - 16), Style{th_.dim});
    }
    const int ay = y + 2 + static_cast<int>(opts.size()) * 3 + 1;
    if (ay + 5 < y + h) {
        f.text(x, ay, "about", Style{th_.session_label, kNone, kBold});
        auto kv = [&](int row, const char* k, const std::string& v) {
            f.text(x + 2, row, k, lab);
            f.text(x + 12, row, clip(v, w - 12), val);
        };
        kv(ay + 1, "model", info_.model);
        kv(ay + 2, "endpoint", info_.endpoint);
        kv(ay + 3, "tools", std::to_string(info_.tools) + " · max " + std::to_string(info_.max_turns) + " turns");
        kv(ay + 4, "context", info_.n_ctx > 0 ? fmt_tok(info_.n_ctx) + " tokens" : std::string("unknown"));
    }
}

void Scene::paint_cpp(Frame& f, int x, int y, int w, int h) const {
    const Style b{th_.session_border}, lab{th_.label}, val{th_.text}, mut{th_.muted};
    const Style head{th_.session_label, kNone, kBold};
    const bool wide = w >= 84;
    const int ew = wide ? w * 3 / 5 : w;
    const int eh = wide ? h : std::max(8, h * 3 / 5);
    f.box(x, y, ew, eh, b, true);
    f.title(x + 2, y, "engine", head, b);
    if (engine_.ok && engine_.stale)
        f.title_right(x + ew - 2, y, "busy · last answer " + fmt_ms(engine_.age_s * 1000.0) + " ago", Style{th_.warn}, b);
    const int ix = x + 2, iw = ew - 4;
    auto kv = [&](int bx, int row, int bw, const std::string& k, const std::string& v, Style vs) {
        f.text(bx, row, k, lab);
        f.text(bx + 13, row, clip(v, std::max(1, bw - 13)), vs);
    };
    if (!engine_.ok) {
        f.text(ix, y + 1, clip("no answer from the engine's /slots", iw), Style{th_.warn});
        if (!engine_.error.empty()) f.text(ix, y + 2, clip(engine_.error, iw), mut);
        f.text(ix, y + 4, clip("a llama-server shaped engine (Limbo, llama.cpp) answers /slots and /metrics; a cloud endpoint does not", iw), mut);
    } else {
        int r = y + 1;
        kv(ix, r++, iw, "model", engine_.model, val);
        kv(ix, r++, iw, "build", engine_.build, val);
        kv(ix, r++, iw, "context", fmt_tok(engine_.n_ctx) + " per slot", val);
        kv(ix, r, iw, "gen", engine_.tps > 0 ? std::to_string(static_cast<long>(engine_.tps + 0.5)) + " t/s" : std::string("idle"),
           engine_.tps > 0 ? Style{th_.hot, kNone, kBold} : mut);
        if (!engine_.hist.empty()) {
            static const char32_t bars[] = {U'▁', U'▂', U'▃', U'▄', U'▅', U'▆', U'▇', U'█'};
            const int n = std::min<int>(static_cast<int>(engine_.hist.size()), std::max(1, iw - 24));
            const double mx = *std::max_element(engine_.hist.begin(), engine_.hist.end());
            for (int i = 0; i < n; ++i) {
                const double v = engine_.hist[engine_.hist.size() - static_cast<size_t>(n) + static_cast<size_t>(i)];
                const int lvl = mx > 0 ? std::clamp(static_cast<int>(v / mx * 7.0 + 0.5), 0, 7) : 0;
                f.put(ix + iw - n + i, r, bars[lvl], Style{tri(th_.dim, th_.title, th_.gold, lvl / 7.0)});
            }
        }
        ++r;
        const std::pair<const char*, long> cnt[] = {{"generated", engine_.gen_total}, {"prefilled", engine_.prompt_total},
                                                    {"requests", engine_.requests}, {"checkpoints", engine_.checkpoints},
                                                    {"adoptions", engine_.adoptions}, {"preempted", engine_.preempted}};
        const int half = iw / 2;
        for (size_t i = 0; i < 6; ++i) {
            const int cx = ix + (i % 2 ? half : 0), cr = r + static_cast<int>(i / 2);
            f.text(cx, cr, cnt[i].first, lab);
            f.text(cx + 13, cr, clip(fmt_tok(cnt[i].second), std::max(1, half - 14)), val);
        }
        r += 3;
        f.text(ix, r, clip("busy " + std::to_string(engine_.processing) + " · waiting " + std::to_string(engine_.deferred), iw), mut);
        r += 2;
        const int busy = static_cast<int>(std::count_if(engine_.slots.begin(), engine_.slots.end(), [](const EngineSlot& s) { return s.busy; }));
        f.text(ix, r++, clip("slots " + std::to_string(busy) + "/" + std::to_string(engine_.slots.size()) + " decoding", iw), head);
        const int cw = 17, cols = std::max(1, iw / cw);
        for (size_t i = 0; i < engine_.slots.size(); ++i) {
            const EngineSlot& s = engine_.slots[i];
            const int cx = ix + static_cast<int>(i % static_cast<size_t>(cols)) * cw, cr = r + static_cast<int>(i / static_cast<size_t>(cols));
            if (cr >= y + eh - 1) break;
            const double frac = s.n_ctx > 0 ? std::clamp(static_cast<double>(s.n_past) / static_cast<double>(s.n_ctx), 0.0, 1.0) : 0.0;
            const int fill = std::min(6, static_cast<int>(frac * 6) + (s.n_past > 0 ? 1 : 0));
            std::string bar;
            for (int k = 0; k < 6; ++k) bar += k < fill ? "▮" : "▯";
            char num[8];
            std::snprintf(num, sizeof num, "%02d", s.id);
            f.text(cx, cr, num, Style{s.busy ? th_.hot : th_.dim, kNone, kBold});
            f.text(cx + 3, cr, bar, Style{s.busy ? th_.gold : th_.muted});
            f.text(cx + 10, cr, clip(s.busy ? "busy" : fmt_tok(s.n_past), 6), Style{s.busy ? th_.hot : th_.muted});
        }
    }
    const int hx = wide ? x + ew : x, hy = wide ? y : y + eh, hw = wide ? w - ew : w, hh = wide ? h : h - eh;
    if (hh < 6) return;
    f.box(hx, hy, hw, hh, b, true);
    f.title(hx + 2, hy, "harness", head, b);
    const int jx = hx + 2, jw = hw - 4;
    int r = hy + 1;
    int running = 0;
    for (const AgentLane& a : agents_)
        if (a.state == 'r') ++running;
    kv(jx, r++, jw, "epoch", tape_.on ? std::to_string(tape_.epoch) : std::string("tape off"), val);
    kv(jx, r++, jw, "tape", fmt_tok(tape_.tokens) + " of " + fmt_tok(tape_.window) + " window", val);
    kv(jx, r++, jw, "rebase at", tape_.rebase_at > 0 ? fmt_tok(tape_.rebase_at) : std::string("—"), val);
    kv(jx, r++, jw, "rebases", std::to_string(tape_.rebases) + (tape_.rebases_skipped ? " (" + std::to_string(tape_.rebases_skipped) + " skipped)" : std::string()), val);
    kv(jx, r++, jw, "reused",
       tape_.prompt > 0 ? std::to_string(static_cast<int>(100.0 * static_cast<double>(tape_.reused) / static_cast<double>(tape_.prompt) + 0.5)) + "% of " + fmt_tok(tape_.prompt)
                        : std::string("—"), val);
    kv(jx, r++, jw, "calls", std::to_string(calls_total_) + " · " + std::to_string(turns_) + " turns", val);
    kv(jx, r++, jw, "agents", std::to_string(running) + " running · " + std::to_string(agents_.size()) + " in the wave", running ? Style{th_.ok, kNone, kBold} : val);
    kv(jx, r++, jw, "threads", std::to_string(par_threads()) + " (openmp)", val);
    kv(jx, r++, jw, "rings", std::to_string(dropped_events()) + " events · " + fmt_bytes(static_cast<long>(dropped_live_bytes())) + " refused",
       (dropped_events() || dropped_live_bytes()) ? Style{th_.warn} : val);
}

void Scene::paint_agents(Frame& f, int x, int y, int w, int h) {
    static const char32_t spin[] = {U'⠋', U'⠙', U'⠹', U'⠸', U'⠼', U'⠴', U'⠦', U'⠧', U'⠇', U'⠏'};
    lane_hits_.clear();
    const Style mut{th_.muted};
    int run = 0, ok = 0, bad = 0;
    long in = 0, out = 0;
    double wall = 0;
    for (const AgentLane& a : agents_) {
        (a.state == 'r' ? run : a.state == 'd' ? ok : bad) += 1;
        in += a.in_tok, out += a.out_tok;
        wall = std::max(wall, a.ms);
    }
    std::string head = std::to_string(agents_.size()) + (agents_.size() == 1 ? " agent" : " agents") + " · " + std::to_string(run) + " running · " +
                       std::to_string(ok) + " done" + (bad ? " · " + std::to_string(bad) + " failed" : std::string()) + " · ↓" + fmt_tok(in) + " ↑" +
                       fmt_tok(out) + " · " + fmt_ms(wall);
    if (engine_.ok) {
        const int busy = static_cast<int>(std::count_if(engine_.slots.begin(), engine_.slots.end(), [](const EngineSlot& s) { return s.busy; }));
        head += " · engine " + std::to_string(busy) + "/" + std::to_string(engine_.slots.size()) + " slots" + (engine_.stale ? " (busy, last answer " + fmt_ms(engine_.age_s * 1000.0) + " ago)" : std::string());
    }
    f.text(x, y, clip(head, w), run ? Style{th_.hot, kNone, kBold} : mut);
    const int by = y + 1, bh = h - 1;
    if (bh < 3) return;
    if (agents_.empty()) {
        f.text(x + 1, by + 1, clip("no agents running", w - 2), Style{th_.text, kNone, kBold});
        f.text(x + 1, by + 3, clip("delegate_task starts them: tasks=[…] runs the whole batch at once, one slot each.", w - 2), mut);
        f.text(x + 1, by + 4, clip("Every child shows here while it works, and stays until the next batch starts.", w - 2), mut);
        return;
    }
    using Glyph = std::pair<char32_t, uint32_t>;
    auto glyph = [&](const AgentLane& a) -> Glyph {
        if (a.state == 'r') return {spin[(static_cast<size_t>(tick_) / 2 + static_cast<size_t>(a.serial)) % 10], th_.accent};
        return a.state == 'd' ? Glyph{U'✓', th_.ok} : a.state == 'f' ? Glyph{U'✗', th_.error} : Glyph{U'⊘', th_.muted};
    };
    auto tile = [&](int tx, int ty, int tw, int th, const AgentLane& a, bool zoom) {
        const Glyph gl = glyph(a);
        const double pulse = 0.5 + 0.5 * std::sin(tick_ * 0.35 + static_cast<double>(a.serial));
        const Style b{a.state == 'r' ? mix(th_.dim, th_.accent, 0.35 + 0.65 * pulse) : mix(th_.dim, gl.second, 0.55)};
        f.box(tx, ty, tw, th, b, true);
        const std::string tm = fmt_ms(a.ms);
        const std::string name = "#" + std::to_string(a.task + 1) + " " + a.goal;
        f.put(tx + 2, ty, U'┤', b);
        f.put(tx + 3, ty, U' ', b);
        f.put(tx + 4, ty, gl.first, Style{gl.second, kNone, kBold});
        f.put(tx + 5, ty, U' ', b);
        const int n = f.text(tx + 6, ty, clip(name, std::max(1, tw - 10)), Style{th_.text, kNone, kBold});
        f.put(tx + 6 + n, ty, U' ', b);
        f.put(tx + 7 + n, ty, U'├', b);
        if (tw >= text_width(tm) + 8) f.title_right(tx + tw - 2, ty + th - 1, tm, Style{a.state == 'r' ? th_.hot : th_.muted}, b);
        lane_hits_.push_back({tx, ty, tw, th, a.serial});
        const int iw = tw - 4, ih = th - 2;
        if (iw < 4 || ih < 1) return;
        const std::string st = (a.depth > 1 ? "depth " + std::to_string(a.depth) + " · " : std::string()) + std::to_string(a.calls) +
                               (a.calls == 1 ? " call" : " calls") + " · ↓" + fmt_tok(a.in_tok) + " ↑" + fmt_tok(a.out_tok);
        f.text(tx + 2, ty + 1, clip(st, iw), mut);
        int row = 1;
        if (zoom || ih >= 6) {
            for (const std::string& l : wrap(a.goal, iw, zoom ? std::max(1, ih / 3) : 2))
                if (row < ih) f.text(tx + 2, ty + 1 + row++, l, Style{th_.label});
            if (row < ih) ++row;
        }
        const Style ns{a.state == 'r' ? th_.text : th_.muted};
        for (const std::string& l : wrap(a.now, iw, std::max(1, ih - row)))
            if (row < ih) f.text(tx + 2, ty + 1 + row++, l, ns);
    };
    if (focus_serial_) {
        for (const AgentLane& a : agents_)
            if (a.serial == focus_serial_) {
                tile(x, by, w, bh, a, true);
                return;
            }
        focus_serial_ = 0;
    }
    const int n = static_cast<int>(agents_.size());
    int bc = 0;
    double bs = 1e9;
    if (agents_view_ == 0)
        for (int c = 1; c <= n; ++c) {
            const int r = (n + c - 1) / c, tw = w / c, th = bh / r;
            if (tw < 24 || th < 5) continue;
            const double sc = std::fabs(std::log(static_cast<double>(tw) / (th * 2.1))) + (c * r - n) * 0.05;
            if (sc < bs) bs = sc, bc = c;
        }
    if (bc > 0) {
        const int rows = (n + bc - 1) / bc;
        for (int i = 0; i < n; ++i) {
            const int cx = i % bc, cy = i / bc;
            const int x0 = x + cx * w / bc, x1 = x + (cx + 1) * w / bc, y0 = by + cy * bh / rows, y1 = by + (cy + 1) * bh / rows;
            tile(x0, y0, x1 - x0, y1 - y0, agents_[static_cast<size_t>(i)], false);
        }
        return;
    }
    const int lc = std::max(1, std::min(3, w / 56)), cap = lc * bh;
    const int maxscroll = std::max(0, (n - cap + lc - 1) / lc);
    agents_scroll_ = std::min(agents_scroll_, maxscroll);
    const int first = agents_scroll_ * lc;
    for (int i = first; i < n && i < first + cap; ++i) {
        const AgentLane& a = agents_[static_cast<size_t>(i)];
        const int k = i - first, cx = x + (k / bh) * (w / lc), cr = by + k % bh, cw = w / lc - 1;
        const Glyph gl = glyph(a);
        f.put(cx, cr, gl.first, Style{gl.second, kNone, kBold});
        const std::string tm = fmt_ms(a.ms), no = "#" + std::to_string(a.task + 1) + " ";
        const int gw = std::max(8, cw / 3);
        f.text(cx + 2, cr, clip(no + a.goal, gw), Style{th_.text, kNone, kBold});
        const int nx = cx + 3 + gw, nw = cw - gw - 3 - text_width(tm) - 1;
        if (nw > 3) f.text(nx, cr, clip(a.now, nw), Style{a.state == 'r' ? th_.accent : th_.muted});
        f.text(cx + cw - text_width(tm), cr, tm, mut);
        lane_hits_.push_back({cx, cr, cw, 1, a.serial});
    }
    if (n > cap) f.text(std::max(x, x + w - 30), y, clip("↕ wheel · " + std::to_string(n - std::min(n, first + cap)) + " below", 30), Style{th_.warn});
}

void Scene::paint_transcript(Frame& f, int x, int y, int w, int h) {
    const Style b{th_.border};
    f.box(x, y, w, h, b, true);
    paint_tabbar(f, x, y, w);
    const int ix = x + 2, iy = y + 1, iw = w - 4, ih = h - 2;
    if (ih > 0 && iw > 4) {
        if (tab_ != Tab::Chat) copy_hits_.clear();   // no badge is on screen to be clicked
        if (tab_ != Tab::Agents) lane_hits_.clear();
        switch (tab_) {
        case Tab::Cpp: paint_cpp(f, ix, iy, iw, ih); break;
        case Tab::Agents: paint_agents(f, ix, iy, iw, ih); break;
        case Tab::Options: paint_options(f, ix, iy, iw, ih); break;
        case Tab::Chat: paint_chat(f, x, y, w, h); break;
        }
    }
    paint_epoch_note(f, x, y, w);
}

void Scene::paint_chat(Frame& f, int x, int y, int w, int h) {
    const Style b{th_.border};
    const int ix = x + 2, iy = y + 1, iw = w - 4, ih = h - 2;
    if (entries_.empty()) {
        paint_splash(f, ix, iy, iw, ih);
        return;
    }
    // cards fill the transcript box — no dead column band on wide terminals
    const int cw = std::max(40, iw);
    {   // a resize invalidates every card: wrap them on all cores
        std::vector<size_t> todo;
        for (size_t i = 0; i < entries_.size(); ++i)
            if (stale(i, cw)) todo.push_back(i);
        if (static_cast<int>(todo.size()) >= kParBlocks) {
            const long m = static_cast<long>(todo.size());
#pragma omp parallel for schedule(dynamic, 1) num_threads(par_threads())
            for (long k = 0; k < m; ++k) {
                const size_t i = todo[static_cast<size_t>(k)];
                const Entry& e = entries_[i];
                Cache& c = cache_[i];
                c.spots.clear();
                c.block = render(e, cw, &c.spots);
                c.w = cw;
                c.tw = static_cast<int>(e.text.size());
                c.ver = e.ver;
                c.spin = e.kind == Kind::Tool && e.run == Run::Running ? tick_ % 10 : -1;
                c.view = e.kind == Kind::Reason ? static_cast<int>(view_) : -1;
                c.verb = static_cast<int>(verb_);   // without it every card stays stale and block() renders it again
            }
        }
    }
    std::vector<int> hs(entries_.size());
    int total = 0;
    for (size_t i = 0; i < entries_.size(); ++i) total += hs[i] = block(i, cw).h();
    scroll_ = std::min(scroll_, std::max(0, total - ih));
    const int top = std::max(0, total - ih - scroll_);
    int acc = 0;
    copy_hits_.clear();
    for (size_t i = 0; i < entries_.size(); ++i) {
        const int bh = hs[i];
        const int a = std::max(acc, top), z = std::min(acc + bh, top + ih);
        if (z > a) f.blit(block(i, cw), a - acc, ix, iy + (a - top), z - a);
        // the badge sits on the card's top-right corner, painted over the frame (the cached card is untouched)
        const auto flashed = [&](int spot) { return flash_idx_ == static_cast<int>(i) && flash_spot_ == spot && tick_ < flash_until_; };
        if (acc >= top && acc < top + ih && cw <= iw && copyable(entries_[i].kind)) {
            const int bx = ix + cw - 1, by = iy + (acc - top);
            const bool hit = flashed(-1);
            f.put(bx, by, hit ? U'✓' : kCopyGlyph, Style{hit ? th_.ok : th_.accent, kNone, kBold});
            copy_hits_.push_back({bx, by, i, -1});
        }
        if (cw <= iw) {   // a code block's own badge, drawn by the card; only the hit and the check are laid here
            const auto& spots = cache_[i].spots;
            for (size_t k = 0; k < spots.size(); ++k) {
                const int sy = acc + spots[k].y;
                if (sy < top || sy >= top + ih || spots[k].x >= cw) continue;
                const int bx = ix + spots[k].x, by = iy + (sy - top);
                if (flashed(static_cast<int>(k))) f.put(bx, by, U'✓', Style{th_.ok, kNone, kBold});
                copy_hits_.push_back({bx, by, i, static_cast<int>(k)});
            }
        }
        acc += bh;
        if (acc >= top + ih) break;
    }
    if (total > ih) {
        const int thumb = std::max(1, ih * ih / total);
        const int pos = (ih - thumb) * top / std::max(1, total - ih);
        for (int r = 0; r < thumb; ++r) f.put(x + w - 1, iy + pos + r, U'┃', Style{th_.hot});
    }
    if (scroll_ > 0)
        f.title_right(x + w - 2, y, "↑ " + std::to_string(scroll_) + " rows · pgdn", Style{th_.warn}, b);
    else if (busy_)
        f.title_right(x + w - 2, y, "● live", Style{th_.ok}, b);
}

void Scene::paint_plan(Frame& f, int x, int py, int w, int pshown) const {
    const Style b{th_.session_border}, mut{th_.muted}, val{th_.text};
    const Style head{th_.session_label, kNone, kBold};
    f.box(x, py, w, pshown + 2, b, true);
    f.title(x + 2, py, "plan · " + std::to_string(plan_.open) + " open of " + std::to_string(plan_.total), head, b);
    if (static_cast<int>(plan_.items.size()) > pshown)
        f.title_right(x + w - 2, py, "↑ " + std::to_string(static_cast<int>(plan_.items.size()) - pshown), mut, b);
    const size_t first = plan_.items.size() - static_cast<size_t>(pshown);   // newest last, oldest folded away
    int ry = py + 1;
    for (size_t i = first; i < plan_.items.size(); ++i) {
        const auto [mk, text] = plan_.items[i];
        const char32_t g = mk == PlanView::Active ? U'▶' : mk == PlanView::Done ? U'✓' : mk == PlanView::Dropped ? U'✗' : U'○';
        const Style gs = mk == PlanView::Active ? Style{th_.hot, kNone, kBold} : mk == PlanView::Done ? Style{th_.ok}
                       : mk == PlanView::Dropped ? Style{th_.dim} : mut;
        f.put(x + 2, ry, g, gs);
        f.text(x + 4, ry++, clip(text, w - 6), mk == PlanView::Active ? val : mut);
    }
}

void Scene::paint_sidebar(Frame& f, int x, int y, int w, int h) const {
    const Style b{th_.session_border}, lab{th_.label}, val{th_.text}, mut{th_.muted};
    const Style head{th_.session_label, kNone, kBold};
    const int vx = x + 10, vw = w - 12;
    auto row = [&](int ry, const std::string& l, const std::string& v, Style vs) {
        f.text(x + 2, ry, l, lab);
        f.text(vx, ry, clip(v, vw), vs);
    };

    // verbose lowers the height gates so token, cache and epoch readouts survive
    // a short terminal; each panel needs its own box plus a border.
    const bool verbose = verb_ == Verbosity::Verbose;
    const int sh = 8;
    // a plan takes rows the moment one exists; verbose opens it wider
    const int pshown = plan_.items.empty() ? 0 : std::min<int>(static_cast<int>(plan_.items.size()), verbose ? 12 : 6);
    const int ph = plan_.items.empty() ? 0 : pshown + 2;
    const int rest = h - sh - ph;
    // Verbose opens three more rows in each panel -- the wire, the watermarks, the ledger's
    // revisions -- and pays for them in height. Where the height is not there the panel keeps
    // the rows it always had: a mode that shows more must not cost a panel that showed less.
    const bool engine_full = verbose && rest >= 19;
    const bool engine = rest >= (engine_full ? 19 : (verbose ? 15 : 20));
    const int eh = engine ? (engine_full ? 10 : 7) : 0;
    const bool tape_full = verbose && rest - eh >= 18;
    const int tph_need = tape_full ? 10 : 7;
    const bool tape = tape_.on && rest - eh >= (tape_full ? 18 : (verbose ? 8 : 21));
    const int tph = tape ? tph_need : 0;
    const int th = rest - eh - tph;

    f.box(x, y, w, sh, b, true);
    f.title(x + 2, y, "session", head, b);
    std::string server = info_.endpoint;
    if (const size_t p = server.find("://"); p != std::string::npos) server = server.substr(p + 3);
    if (server.size() > 3 && server.compare(server.size() - 3, 3, "/v1") == 0) server.resize(server.size() - 3);
    row(y + 1, "model", info_.model, val);
    row(y + 2, "server", server, val);
    row(y + 3, "effort", info_.effort + (view_ == ReasonView::Hide ? " · hidden" : view_ == ReasonView::Full ? " · full" : ""),
        info_.effort == "off" ? mut : Style{th_.accent, kNone, kBold});
    row(y + 4, "turn", std::to_string(turn_calls_) + " / " + std::to_string(info_.max_turns) + " calls", val);
    row(y + 5, "session", std::to_string(turns_) + " turns · " + std::to_string(calls_total_) + " calls", val);
    row(y + 6, "work", fmt_ms(work_ms()), busy_ ? Style{th_.hot, kNone, kBold} : val);

    if (ph > 0) paint_plan(f, x, y + sh, w, pshown);   // the todo ledger: what the model said it would do, and where it stands

    if (engine) {
        const int ey = y + sh + ph;
        f.box(x, ey, w, eh, b, true);
        f.title(x + 2, ey, "engine", head, b);
        if (calls_total_ == 0) {
            f.text(x + 2, ey + 1, clip("waiting for the first call", w - 4), mut);
        } else {
            row(ey + 1, "gen", last_.gen_tps > 0 ? fmt1(last_.gen_tps) + " t/s" : "—", val);
            if (!tps_hist_.empty()) {   // sparkline, right-aligned
                static const char32_t bars[] = {U'▁', U'▂', U'▃', U'▄', U'▅', U'▆', U'▇', U'█'};
                const double mx = *std::max_element(tps_hist_.begin(), tps_hist_.end());
                const int n = std::min<int>(10, static_cast<int>(tps_hist_.size()));
                for (int i = 0; i < n; ++i) {
                    const double v = tps_hist_[tps_hist_.size() - static_cast<size_t>(n) + static_cast<size_t>(i)];
                    const int lvl = mx > 0 ? std::clamp(static_cast<int>(v / mx * 7.0 + 0.5), 0, 7) : 0;
                    f.put(x + w - 2 - n + i, ey + 1, bars[lvl], Style{tri(th_.dim, th_.title, th_.gold, lvl / 7.0)});
                }
            }
            row(ey + 2, "prefill", last_.pp_tps > 0 ? fmt1(last_.pp_tps) + " t/s" : "—", val);
            if (info_.n_ctx > 0) {
                const double frac = std::clamp(static_cast<double>(last_.prompt_tokens) / static_cast<double>(info_.n_ctx), 0.0, 1.0);
                const std::string pct = " " + std::to_string(static_cast<int>(frac * 100 + 0.5)) + "%";
                const int bw = vw - text_width(pct);
                f.text(x + 2, ey + 3, "ctx", lab);
                const int filled = static_cast<int>(frac * bw + 0.5);
                for (int i = 0; i < bw; ++i) {
                    const double t = static_cast<double>(i) / std::max(1, bw - 1);
                    if (i < filled) f.put(vx + i, ey + 3, U'▰', Style{tri(th_.ok, th_.warn, th_.error, t)});
                    else f.put(vx + i, ey + 3, U'▱', Style{th_.dim});
                }
                f.text(vx + bw, ey + 3, pct, val);
                f.text(vx, ey + 4, clip(fmt_tok(last_.prompt_tokens) + " / " + fmt_tok(info_.n_ctx), vw), mut);
            } else {
                row(ey + 3, "ctx", fmt_tok(last_.prompt_tokens) + " tok", val);
            }
            // The value column is 22 cells, so the forms are ranked rather than
            // appended: a clipped "800 c…" or "2 se…" reports a fact without saying
            // what it was. A re-sent call is the anomaly here, so the send count is
            // never the segment that loses — the cache readout is the expendable one,
            // and the spelled-out "sent N" rides the verbose status row.
            const std::string base = fmt_tok(last_.completion_tokens) + " tok · " + fmt_ms(last_.latency_ms);
            std::vector<std::string> forms;
            if (last_.attempts > 1) {
                const std::string sends = " · ×" + std::to_string(last_.attempts);
                if (last_.cached_tokens > 0) forms.push_back(base + " · " + fmt_tok(last_.cached_tokens) + " cached" + sends);
                forms.push_back(base + sends);
                forms.push_back(base);
            } else {
                if (last_.cached_tokens > 0) forms.push_back(base + " · " + fmt_tok(last_.cached_tokens) + " cached");
                forms.push_back(base);
            }
            std::string out;
            for (const auto& form : forms)
                if (text_width(form) <= vw) { out = form; break; }
            if (out.empty()) out = forms.back();   // nothing fits: show the bare call
            row(ey + 5, "last", out, val);
            if (verbose) {
                // The wire in the open: the prompt this call carried and what of it the server
                // already held, the sends and the wall clock they cost, the status that answered,
                // and the response headers that are not transport plumbing.
                row(ey + 6, "in", last_.prompt_tokens > 0
                                  ? fmt_tok(last_.prompt_tokens) +
                                        (last_.cached_tokens > 0 ? " · " + fmt_tok(last_.cached_tokens) + " cached" : std::string())
                                  : std::string("—"),
                    val);
                std::string sends = std::to_string(last_.attempts) + (last_.attempts == 1 ? " send" : " sends");
                if (last_.waited_ms > 0) sends += " · " + fmt_ms(last_.waited_ms) + " waited";
                row(ey + 7, "sends", sends, last_.attempts > 1 ? Style{th_.warn} : val);
                std::string http = last_.status > 0 ? std::to_string(last_.status) : "—";
                if (last_.first_status > 0) http += " (first " + std::to_string(last_.first_status) + ")";
                row(ey + 8, "http", http,
                    last_.status >= 200 && last_.status < 300 ? Style{th_.ok} : val);
                row(ey + 9, "hdrs", last_.headers.empty() ? std::string("—") : last_.headers, mut);
            }
        }
    }

    if (tape) {
        const int py = y + sh + ph + eh;
        f.box(x, py, w, tph, b, true);
        f.title(x + 2, py, "tape · epoch " + std::to_string(tape_.epoch), head, b);
        if (!tape_.prep.empty())
            f.title_right(x + w - 2, py, tape_.prep == "ready" ? "next ready" : "warming",
                          Style{tape_.prep == "ready" ? th_.ok : th_.hot}, b);
        // the window against its rebase point
        if (tape_.rebase_at > 0) {
            const double frac = std::clamp(static_cast<double>(tape_.tokens) / static_cast<double>(tape_.rebase_at), 0.0, 1.0);
            const std::string tail = " " + fmt_tok(tape_.tokens) + "/" + fmt_tok(tape_.rebase_at);
            const int bw = std::max(4, vw - text_width(tail));
            f.text(x + 2, py + 1, "window", lab);
            const int filled = static_cast<int>(frac * bw + 0.5);
            for (int i = 0; i < bw; ++i) {
                const double t = static_cast<double>(i) / std::max(1, bw - 1);
                f.put(vx + i, py + 1, i < filled ? U'▰' : U'▱', i < filled ? Style{tri(th_.ok, th_.warn, th_.error, t)} : Style{th_.dim});
            }
            f.text(vx + bw, py + 1, tail, mut);
        } else {
            row(py + 1, "window", fmt_tok(tape_.tokens) + " tok · no rebase point", val);
        }
        if (tape_.prompt > 0) {
            const int pct = static_cast<int>(100.0 * static_cast<double>(tape_.reused) / static_cast<double>(tape_.prompt) + 0.5);
            row(py + 2, "reuse", std::to_string(pct) + "% of " + fmt_tok(tape_.prompt), pct >= 90 ? Style{th_.ok} : pct >= 50 ? Style{th_.warn} : Style{th_.error});
        } else {
            row(py + 2, "reuse", "—", mut);
        }
        // The sidebar's value column is 22 cells, so the widest form is the one that
        // fits — a clipped "2 s…" would report a fold without saying what it was, the
        // same lie a clipped card status was. The tape count is the expendable segment:
        // the fold count and the message count are the ones the operator reads.
        std::vector<std::string> hist_forms = {std::to_string(tape_.history) + " msgs · tape " + std::to_string(tape_.tape) +
                                               (tape_.steered ? " · " + std::to_string(tape_.steered) + " steered" : ""),
                                               std::to_string(tape_.history) + " msgs" +
                                                   (tape_.steered ? " · " + std::to_string(tape_.steered) + " steered" : ""),
                                               std::to_string(tape_.history) + " msgs"};
        std::string hist;
        for (const auto& form : hist_forms)
            if (text_width(form) <= vw) { hist = form; break; }
        row(py + 3, "history", hist, val);
        row(py + 4, "tools", std::to_string(tape_.visible) + " in · " + std::to_string(tape_.deferred) + " deferred", val);
        std::string mz = tape_.maze ? "● " : "○ down · ";
        mz += std::to_string(tape_.ledger) + " nodes · " + std::to_string(tape_.edges) + " edges";
        if (tape_.soak_queue) mz += " · " + std::to_string(tape_.soak_queue) + " writing";
        if (tape_.spooled) mz += " · " + std::to_string(tape_.spooled) + " spooled";
        // A refused out publish is the engine not draining the ring: the row is durable in the
        // graph, only this session's ledger view missed it, so the number is shown, never hidden.
        if (tape_.unledgered) mz += " · " + std::to_string(tape_.unledgered) + " unledgered";
        row(py + 5, "maze", mz, tape_.maze ? Style{th_.ok} : Style{th_.error});
        // What colours a fence, and what the skin forced us to move. A palette that had to be
        // reconciled is reported rather than quietly corrected: the operator chose those colours.
        std::string lg = std::to_string(grammars_.languages()) + " grammars";
        if (grammars_.moved_hues() + th_.palette_fixed > 0)
            lg += " · " + std::to_string(grammars_.moved_hues() + th_.palette_fixed) + " hues moved";
        row(py + 6, "code", lg, grammars_.languages() ? Style{th_.ok} : Style{th_.warn});
        if (verbose) {
            // The watermarks the rebase point is cut from, and the two decisions a run cannot
            // otherwise show: how far the ledger has been revised (and whether the newest
            // revision on the tape is the list itself), and why the last rebase ran.
            row(py + 7, "marks", tape_.rebase_at > 0
                                      ? fmt_tok(tape_.high_at) + "/" + fmt_tok(tape_.fast_layer)
                                      : std::string("—"),
                val);
            std::string rb = tape_.rebases + tape_.rebases_skipped == 0
                                 ? std::string("none yet")
                                 : std::to_string(tape_.rebases) +
                                       (tape_.rebases_skipped ? "+" + std::to_string(tape_.rebases_skipped) + " skip" : "") +
                                       (tape_.rebase_last.empty() ? std::string() : " · " + tape_.rebase_last);
            row(py + 8, "rebase", rb, tape_.rebases_skipped ? Style{th_.warn} : val);
            std::string led = tape_.plan_rev > 0
                                  ? "rev " + std::to_string(tape_.plan_rev) + (tape_.plan_anchored ? " · anchor" : " · delta")
                                  : std::string("none yet");
            row(py + 9, "ledger", led, mut);
        }
    }

    if (th < 3) return;
    // Recent turns first, because the tools box is sized around them: a session that has made many
    // calls must not squeeze the turns box out, so the turns keep their three rows (box, title,
    // one turn) and the tools box scrolls inside what is left.
    std::vector<std::string> hist;
    if (turns_ > 0)
        for (const auto& e : entries_)
            if (e.kind == Kind::Rule) hist.push_back(e.text);
    constexpr int kToolsMin = 5;   // a box and three rows
    const int turn_rows = (!hist.empty() && th - 3 >= kToolsMin) ? 3 : 0;

    std::vector<const Entry*> calls;   // newest first
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it)
        if (it->kind == Kind::Tool) calls.push_back(&*it);
    // Dynamic height: the tools panel is as tall as its content, never a stretched box.
    const int want = calls.empty() ? std::max<int>(1, static_cast<int>(info_.sources.size()) + 1)
                                   : static_cast<int>(calls.size());
    const int th2 = std::min(th - turn_rows, want + 2);
    const int ty = y + sh + ph + eh + tph;
    const int shown = th2 - 2;
    const int total = static_cast<int>(calls.size());
    tools_scroll_ = std::clamp(tools_scroll_, 0, std::max(0, total - shown));
    tools_box_ = {x, ty, w, th2};
    f.box(x, ty, w, th2, b, true);
    f.title(x + 2, ty, "tools · " + std::to_string(info_.tools), head, b);
    if (total > shown) {   // the list is longer than its box: say which way the rest lies
        const int above = tools_scroll_, below = total - tools_scroll_ - shown;
        f.title_right(x + w - 2, ty, std::string(above ? "↑ " + std::to_string(above) : "") + (above && below ? " " : "") +
                                         (below ? "↓ " + std::to_string(below) : ""), mut, b);
    }
    int ry = ty + 1;
    for (size_t i = static_cast<size_t>(tools_scroll_); i < calls.size() && ry < ty + th2 - 1; ++i) {
        const Entry& e = *calls[i];
        char32_t g = U'·';
        Style gs = mut;
        if (e.run == Run::Running) { g = kSpin[tick_ % 10]; gs = Style{th_.hot}; }
        else if (e.run == Run::Ok) { g = U'✓'; gs = Style{th_.ok}; }
        else if (e.run == Run::Failed) { g = U'✗'; gs = Style{th_.error}; }
        f.put(x + 2, ry, g, gs);
        const std::string ms = e.ms > 0 ? fmt_ms(e.ms) : "";
        f.text(x + 4, ry, clip(e.name, w - 7 - text_width(ms)), val);
        f.text(x + w - 2 - text_width(ms), ry, ms, mut);
        ++ry;
    }
    if (ry == ty + 1) {
        for (const auto& sc : info_.sources) {
            if (ry >= ty + th2 - 1) break;
            f.put(x + 2, ry, U'◇', Style{th_.accent});
            f.text(x + 4, ry++, clip(sc, w - 6), val);
        }
        if (ry < ty + th2 - 1) f.text(x + 2, ry, "no calls yet", mut);
    }

    // Recent turns, one row per turn, newest last, in whatever the tools box left.
    const int left = th - th2;
    if (left >= 3 && !hist.empty()) {
        const int cap = left - 2;
        if (static_cast<int>(hist.size()) > cap)
            hist.erase(hist.begin(), hist.end() - static_cast<size_t>(cap));
        const int py2 = ty + th2;
        f.box(x, py2, w, 2 + static_cast<int>(hist.size()), b, true);
        f.title(x + 2, py2, "turns", head, b);
        int ry2 = py2 + 1;
        for (const auto& h : hist) f.text(x + 2, ry2++, clip(h, w - 4), mut);
    }
}

void Scene::paint_prompt(Frame& f, int x, int y, int w, int& cur_x) const {
    const Style b{busy_ ? th_.dim : th_.input_rule};
    f.box(x, y, w, 3, b, true);
    f.title(x + 2, y, "you", Style{th_.gold, kNone, kBold}, b);
    if (busy_) f.title_right(x + w - 2, y, "esc interrupts", Style{th_.warn}, b);
    if (!hint_.empty()) f.title_right(x + w - 2, y + 2, clip(hint_, w - 8), Style{th_.accent}, b);
    else f.title_right(x + w - 2, y + 2, "enter send · ↑↓ history · pgup/pgdn scroll · /help", Style{th_.muted}, b);

    const int sx = x + 2;
    const int sym = f.text(sx, y + 1, th_.prompt_symbol, Style{th_.hot, kNone, kBold});
    const int vx = sx + sym, vw = x + w - 2 - vx;
    cur_x = vx;
    if (input_.empty()) {
        f.text(vx, y + 1, busy_ ? "type ahead — it lands at the next tool round" : "ask the maze…",
               Style{th_.muted, kNone, kItalic}, vw);
        return;
    }
    auto wid = [](char32_t c) { return c == U'\n' ? 1 : cp_width(c); };
    size_t start = 0;   // scroll so the cursor stays inside the row
    int before = 0;
    for (size_t i = 0; i < cursor_; ++i) before += wid(input_[i]);
    while (start < cursor_ && before > vw - 1) before -= wid(input_[start++]);
    int cx = vx;
    for (size_t i = start; i < input_.size(); ++i) {
        const char32_t c = input_[i];
        if (cx + wid(c) > vx + vw) break;
        if (c == U'\n') f.put(cx, y + 1, U'↵', Style{th_.muted});
        else f.put(cx, y + 1, c, Style{th_.prompt});
        if (i < cursor_) cur_x = cx + wid(c);
        cx += wid(c);
    }
    if (start > 0) f.put(vx, y + 1, U'…', Style{th_.muted});
}

void Scene::paint_status(Frame& f, int y, int w) const {
    const uint32_t bg = th_.status_bg;
    f.fill(0, y, w, 1, Style{th_.text, bg});
    std::string left;
    Style ls{th_.ok, bg, kBold};
    if (busy_ && phase_ == Phase::Tools) {
        left = "⚙ " + running_tool_;
        ls = Style{th_.gold, bg, kBold};
    } else if (busy_ && phase_ == Phase::Recalling) {
        const long secs = static_cast<long>(std::chrono::duration<double>(clock::now() - phase_t0_).count());
        left = "◈ recalling from mazemaker · " + std::to_string(secs) + "s";
        ls = Style{th_.accent, bg, kItalic};
    } else if (busy_ && phase_ == Phase::Reasoning) {
        const auto& wing = th_.wings[static_cast<size_t>(tick_ / 4) % th_.wings.size()];
        left = wing.first + " reasoning · ≈" + fmt_tok(live_reason_ ? live_reason_->n : 0) + " tok " + wing.second;
        ls = Style{th_.accent, bg, kItalic};
    } else if (busy_ && phase_ == Phase::Writing) {
        left = "✎ answering · " + fmt_tok(turn_out_ + (live_say_ ? live_say_->n : 0)) + " tok";
        ls = Style{th_.hot, bg, kBold};
    } else if (busy_) {
        const long secs = static_cast<long>(std::chrono::duration<double>(clock::now() - phase_t0_).count());
        const auto& wing = th_.wings[static_cast<size_t>(tick_ / 4) % th_.wings.size()];
        const std::string& verb = th_.verbs[static_cast<size_t>(turns_ * 7 + secs / 4) % th_.verbs.size()];
        left = wing.first + " " + verb + " " + wing.second;
        ls = Style{th_.title, bg, kItalic};
    } else {
        left = "● ready";
    }

    struct Seg { std::string label, value; };
    std::vector<Seg> segs = {{"work ", fmt_ms(work_ms())},
                             {"turn ", std::to_string(turn_calls_) + "/" + std::to_string(info_.max_turns)},
                             {"effort ", info_.effort}};
    if (last_.gen_tps > 0) segs.push_back({"", fmt1(last_.gen_tps) + " t/s"});
    if (info_.n_ctx > 0 && last_.prompt_tokens > 0)
        segs.push_back({"ctx ", std::to_string(static_cast<int>(100.0 * static_cast<double>(last_.prompt_tokens) /
                                                                 static_cast<double>(info_.n_ctx) + 0.5)) + "%"});
    if (tape_.on && tape_.prompt > 0)
        segs.push_back({"reuse ", std::to_string(static_cast<int>(100.0 * static_cast<double>(tape_.reused) /
                                                                   static_cast<double>(tape_.prompt) + 0.5)) + "%"});
    segs.push_back({"", std::to_string(info_.tools) + " tools"});
    if (verb_ == Verbosity::Verbose) {   // accounting only verbose asks for; a narrow row drops these first
        segs.push_back({"calls ", std::to_string(calls_total_)});
        // The turn's running output, not the newest call's: a turn is several calls, and a row
        // that shows only the last one resets the number every call.
        const long turn_out = turn_out_ + (live_say_ ? live_say_->n : 0) + (live_reason_ ? live_reason_->n : 0);
        if (turn_out > 0) segs.push_back({"out ", fmt_tok(turn_out)});
        // The prompt the call carried and how much of it the server already held: a call that
        // re-read 40k tokens and one served from cache cost the same on the wire and nothing
        // like the same in time, so both numbers are on the row.
        if (last_.prompt_tokens > 0) segs.push_back({"in ", fmt_tok(last_.prompt_tokens)});
        if (last_.cached_tokens > 0) {
            std::string cache = fmt_tok(last_.cached_tokens);
            if (last_.prompt_tokens > 0)
                cache += " (" + std::to_string(static_cast<int>(100.0 * static_cast<double>(last_.cached_tokens) /
                                                                 static_cast<double>(last_.prompt_tokens) + 0.5)) + "%)";
            segs.push_back({"cache ", cache});
        }
        // A re-send is the anomaly, and the pause is what it cost: a rate limit that cleared is
        // invisible in a row that only says ×3. The status follows, so the two read together.
        if (last_.attempts > 1) {
            std::string sends = std::to_string(last_.attempts);
            if (last_.waited_ms > 0) sends += " · " + fmt_ms(last_.waited_ms);
            segs.push_back({"sent ", sends});
        }
        if (last_.status > 0) segs.push_back({"http ", std::to_string(last_.status)});
        if (tape_.on) segs.push_back({"epoch ", std::to_string(tape_.epoch) + " · " + fmt_tok(tape_.tokens)});
        if (tape_.on && tape_.plan_rev > 0)
            segs.push_back({"rev ", std::to_string(tape_.plan_rev) + (tape_.plan_anchored ? " anchor" : " delta")});
        if (tape_.on && tape_.rebases + tape_.rebases_skipped > 0)
            segs.push_back({"rebases ", std::to_string(tape_.rebases) +
                                            (tape_.rebases_skipped ? "+" + std::to_string(tape_.rebases_skipped) : std::string())});
        if (tape_.on && tape_.deferred > 0) segs.push_back({"deferred ", std::to_string(tape_.deferred)});
        if (plan_.total > 0) segs.push_back({"plan ", std::to_string(plan_.open) + "/" + std::to_string(plan_.total)});
        segs.push_back({"mode ", "verbose"});
    }
    const std::string brand = "⟁ " + th_.agent_name;   // the skin's name, not the repo's folder

    auto width_of = [&](size_t n, bool with_brand) {
        int t = 1 + text_width(left);
        for (size_t i = 0; i < n; ++i) t += 3 + text_width(segs[i].label + segs[i].value);
        return t + (with_brand ? 2 + text_width(brand) : 0) + 1;
    };
    bool show_brand = true;
    size_t n = segs.size();
    while (width_of(n, show_brand) > w && (show_brand || n > 0)) {
        if (show_brand) show_brand = false;
        else --n;
    }
    int cx = 1 + f.text(1, y, clip(left, w - 2), ls);
    for (size_t i = 0; i < n; ++i) {
        cx += f.text(cx, y, " │ ", Style{th_.dim, bg});
        cx += f.text(cx, y, segs[i].label, Style{th_.muted, bg});
        cx += f.text(cx, y, segs[i].value, Style{th_.text, bg, kBold});
    }
    if (show_brand) f.text(w - 1 - text_width(brand), y, brand, Style{th_.muted, bg});
}

std::string Scene::present(int cols, int rows, bool truecolor) {
    apply();
    ++tick_;
    if (!frame_ || frame_->w() != cols || frame_->h() != rows) frame_ = std::make_unique<Frame>(cols, rows);
    Frame& f = *frame_;
    f.fill(0, 0, cols, rows, th_.bg == kNone ? Style{} : Style{th_.text, th_.bg});
    std::string tail = "\x1b[?25l";
    if (cols < kMinCols || rows < kMinRows) {
        const std::string msg = "⟁ " + std::to_string(cols) + "×" + std::to_string(rows) + " — dd_tui needs " +
                                std::to_string(kMinCols) + "×" + std::to_string(kMinRows);
        f.text(std::max(0, (cols - text_width(msg)) / 2), rows / 2, clip(msg, cols), Style{th_.warn});
    } else {
        const int body_h = rows - 4;
        tools_box_ = {};   // set again if the sidebar paints a tools box this frame
        const int side = cols >= 100 && !sidebar_off_ ? kSidebarW : 0;
        // No sidebar, no plan panel: a narrow terminal would never show the ledger. It rides a strip
        // above the prompt instead, as many rows as leave the transcript its reading room.
        const int strip = (side || plan_.items.empty()) ? 0
            : std::min<int>(static_cast<int>(plan_.items.size()), std::min(4, body_h - kStripKeep - 2));
        const int strip_h = strip > 0 ? strip + 2 : 0;
        paint_transcript(f, 0, 0, cols - side, body_h - strip_h);
        if (strip_h) paint_plan(f, 0, body_h - strip_h, cols, strip);
        if (side) paint_sidebar(f, cols - side, 0, side, body_h);
        int cur_x = 0;
        paint_prompt(f, 0, body_h, cols, cur_x);
        paint_status(f, rows - 1, cols);
        tail = "\x1b[" + std::to_string(body_h + 2) + ";" + std::to_string(cur_x + 1) + "H\x1b[?25h";
    }
    if (th_.bg != kNone) f.ground(th_.bg);
    std::string body = f.present(truecolor);
    if (body.empty() && tail == last_tail_) return {};
    last_tail_ = tail;
    return "\x1b[?2026h\x1b[?25l" + body + tail + "\x1b[?2026l";
}

std::string Scene::drain_inline(int width, bool color, bool truecolor) {
    apply();
    const int w = std::clamp(width, 40, kCardMaxW);
    std::string out;
    while (printed_ < entries_.size()) {
        const Entry& e = entries_[printed_];
        if ((e.kind == Kind::Tool || e.kind == Kind::Say || e.kind == Kind::Reason) && !e.resolved) break;   // cards print whole
        out += render(e, w).to_ansi(color, truecolor);
        ++printed_;
    }
    return out;
}

size_t Scene::live_text_bytes() const {
    return (live_reason_ ? live_reason_->text.size() : 0) + (live_say_ ? live_say_->text.size() : 0);
}

// What the rings refused. Both are numbers the reply names, so an over-full ring is a fact the
// operator sees rather than text that vanished.
uint64_t Scene::dropped_events() const { return q_.refused(); }
uint64_t Scene::dropped_live_bytes() const { return dropped_live_.load(std::memory_order_relaxed); }

std::string Scene::row_text(int y) const {
    return frame_ ? frame_->row_text(y) : std::string();
}

}  // namespace ui
}  // namespace dd
