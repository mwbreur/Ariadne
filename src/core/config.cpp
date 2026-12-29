// src/core/config.cpp — general YAML loader -> core::Json tree + typed getters.
#include "dd/core/config.hpp"
#include "dd/core/json.hpp"
#include "dd/core/yaml.hpp"

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace dd {
namespace core {

namespace {

std::string ltrim(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}
std::string rtrim(const std::string& s) {
    size_t i = s.size();
    while (i > 0 && (s[i - 1] == ' ' || s[i - 1] == '\t' || s[i - 1] == '\r')) --i;
    return s.substr(0, i);
}
std::string trim(const std::string& s) { return rtrim(ltrim(s)); }

int leading_indent(const std::string& s) {
    int n = 0;
    for (char c : s) {
        if (c == ' ') ++n;
        else if (c == '\t') n += 2;
        else break;
    }
    return n;
}

// A quote opens a scalar only where a value starts (line start, after ": ",
// "- ", "[", "{", ","), so the ' in "it's" is text.
bool opens_quote(const std::string& s, size_t k) {
    size_t p = k;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) --p;
    if (p == 0) return true;
    const char c = s[p - 1];
    if (c == '[' || c == '{' || c == ',') return true;
    return (c == ':' || c == '-') && p < k;
}

// Quote state at end of text: 0 = balanced, else the open quote char.
int quote_state(const std::string& s) {
    int q = 0;
    for (size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if (q == 0) {
            if ((c == '"' || c == '\'') && opens_quote(s, k)) q = c;
        } else if (q == '"') {
            if (c == '\\') { ++k; }  // skip escaped char
            else if (c == '"') q = 0;
        } else {  // single quote: '' escapes a quote, backslash is literal
            if (c == '\'') {
                if (k + 1 < s.size() && s[k + 1] == '\'') ++k;
                else q = 0;
            }
        }
    }
    return q;
}

// Drop a trailing comment: '#' outside quotes, at line start or after a blank.
std::string strip_comment(const std::string& s) {
    char q = 0;
    for (size_t k = 0; k < s.size(); ++k) {
        const char c = s[k];
        if (q == '"') {
            if (c == '\\') ++k;
            else if (c == '"') q = 0;
        } else if (q == '\'') {
            if (c == '\'') {
                if (k + 1 < s.size() && s[k + 1] == '\'') ++k;
                else q = 0;
            }
        } else if ((c == '"' || c == '\'') && opens_quote(s, k)) {
            q = c;
        } else if (c == '#' && (k == 0 || s[k - 1] == ' ' || s[k - 1] == '\t')) {
            size_t e = k;
            while (e > 0 && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
            return s.substr(0, e);
        }
    }
    return s;
}

// Like strip_comment, but starts from quote state q0 — the state at the end of the text
// accumulated before a folded continuation line. A continuation belongs to whatever the
// line so far opened, so its '#' is a comment only when no quote is still open. Stripping
// in isolation (the 23b7bf6 shape) cut closing quotes; folding raw loses the tail after a
// '#' at the final strip. This is the quote-aware middle ground.
std::string strip_comment_from(const std::string& s, char q0) {
    char q = q0;
    for (size_t k = 0; k < s.size(); ++k) {
        const char c = s[k];
        if (q == '"') {
            if (c == '\\') ++k;
            else if (c == '"') q = 0;
        } else if (q == '\'') {
            if (c == '\'') {
                if (k + 1 < s.size() && s[k + 1] == '\'') ++k;
                else q = 0;
            }
        } else if ((c == '"' || c == '\'') && opens_quote(s, k)) {
            q = c;
        } else if (c == '#' && (k == 0 || s[k - 1] == ' ' || s[k - 1] == '\t')) {
            size_t e = k;
            while (e > 0 && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
            return s.substr(0, e);
        }
    }
    return s;
}

// "key: |" / "- >-" etc.: the lines under it are a block scalar's text.
bool block_indicator(const std::string& t) {
    const size_t sp = t.find_last_of(' ');
    if (sp == std::string::npos || sp == 0 || (t[sp - 1] != ':' && t[sp - 1] != '-')) return false;
    const std::string v = t.substr(sp + 1);
    return !v.empty() && (v[0] == '|' || v[0] == '>') && v.find_first_not_of("|>+-0123456789") == std::string::npos;
}

// Count trailing backslashes (odd => last one is a line-continuation escape).
int trailing_backslashes(const std::string& s) {
    int n = 0;
    for (size_t k = s.size(); k-- > 0;) {
        if (s[k] == '\\') ++n;
        else break;
    }
    return n;
}

// Net depth of inline collections outside quotes: > 0 means a `[` or `{` opened on this logical
// line has not closed, so the deeper lines after it are its continuation. Quote rules match
// split_commas: a bracket inside a quoted string is text, not a collection.
int bracket_state(const std::string& s) {
    int depth = 0;
    char q = 0;
    for (size_t k = 0; k < s.size(); ++k) {
        const char c = s[k];
        if (q == 0) {
            if (c == '[' || c == '{') ++depth;
            else if (c == ']' || c == '}') --depth;
            else if (c == '"' || c == '\'') {
                // Only open a quote at a YAML token boundary so apostrophes in prose don't break parsing.
                if (k == 0 || s[k - 1] == ' ' || s[k - 1] == '\t' || s[k - 1] == '[' ||
                    s[k - 1] == '{' || s[k - 1] == ',' || s[k - 1] == ':')
                    q = c;
            }
        } else if (q == '"' && c == '\\') {
            ++k;
        } else if (q == '\'' && c == '\'' && k + 1 < s.size() && s[k + 1] == '\'') {
            ++k;
        } else if (c == q) {
            q = 0;
        }
    }
    return depth;
}

void utf8_append(std::string& out, unsigned cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

unsigned hex4(const std::string& s, size_t& k) {
    unsigned v = 0;
    for (int i = 0; i < 4 && k < s.size(); ++i, ++k) {
        char c = s[k];
        unsigned d = 0;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        v = v * 16 + d;
    }
    return v;
}

std::string parse_dq(const std::string& s) {
    // s includes surrounding double quotes.
    std::string out;
    for (size_t k = 1; k + 1 < s.size(); ++k) {
        char c = s[k];
        if (c != '\\') { out += c; continue; }
        ++k;
        if (k >= s.size()) break;
        char e = s[k];
        switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case '0': out += '\0'; break;
            case '"': out += '"'; break;
            case '/': out += '/'; break;
            case '\\': out += '\\'; break;
            case 'u': {
                ++k;                 // move past 'u'
                unsigned cp = hex4(s, k);
                --k;                 // for-loop ++k lands on the char after the hex
                utf8_append(out, cp);
                break;
            }
            default: out += e; break;
        }
    }
    return out;
}

std::string parse_sq(const std::string& s) {
    // s includes surrounding single quotes; '' -> '.
    std::string out;
    for (size_t k = 1; k + 1 < s.size(); ++k) {
        char c = s[k];
        if (c == '\'' && k + 2 < s.size() && s[k + 1] == '\'') { out += '\''; ++k; }
        else out += c;
    }
    return out;
}

bool is_number(const std::string& s) {
    if (s.empty()) return false;
    size_t k = 0;
    if (s[k] == '+' || s[k] == '-') ++k;
    bool digits = false;
    while (k < s.size() && (s[k] >= '0' && s[k] <= '9')) { ++k; digits = true; }
    if (k < s.size() && s[k] == '.') {
        ++k;
        while (k < s.size() && (s[k] >= '0' && s[k] <= '9')) { ++k; digits = true; }
    }
    if (!digits) return false;
    if (k < s.size() && (s[k] == 'e' || s[k] == 'E')) {
        ++k;
        if (k < s.size() && (s[k] == '+' || s[k] == '-')) ++k;
        if (k >= s.size() || !(s[k] >= '0' && s[k] <= '9')) return false;
        while (k < s.size() && (s[k] >= '0' && s[k] <= '9')) ++k;
    }
    return k == s.size();
}

// ---- forward decls ----
Json parse_inline(const std::string& val);
Json parse_seq(int& idx, int indent, const std::vector<std::pair<int, std::string>>& lines);
Json parse_map(int& idx, int indent, const std::vector<std::pair<int, std::string>>& lines);
Json parse_node(int& idx, int indent, const std::vector<std::pair<int, std::string>>& lines);

bool is_list_item(const std::string& text) {
    return !text.empty() && text[0] == '-' && (text.size() == 1 || text[1] == ' ');
}

// Split "key: value" at the first ": " outside quotes (or a trailing ':').
void split_kv(const std::string& text, std::string& key, std::string& val) {
    char q = 0;
    for (size_t k = 0; k < text.size(); ++k) {
        const char c = text[k];
        if (q == 0) {
            if ((c == '"' || c == '\'') &&
                (k == 0 || text[k - 1] == ' ' || text[k - 1] == '\t' || text[k - 1] == '{' || text[k - 1] == ',')) {
                q = c;
            } else if (c == ':' && k + 1 < text.size() && text[k + 1] == ' ') {
                key = trim(text.substr(0, k));
                val = trim(text.substr(k + 2));
                return;
            }
        } else if (q == '"' && c == '\\') {
            ++k;
        } else if (q == '\'' && c == '\'' && k + 1 < text.size() && text[k + 1] == '\'') {
            ++k;
        } else if (c == q) {
            q = 0;
        }
    }
    if (!text.empty() && text.back() == ':') {
        key = trim(text.substr(0, text.size() - 1));
        val = "";
        return;
    }
    key = trim(text);
    val = "";
}

// Split an inline collection body on top-level commas (respecting quotes/brackets).
std::vector<std::string> split_commas(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    int q = 0, depth = 0;
    for (size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if (q == 0) {
            if (c == '[' || c == '{') ++depth;
            else if (c == ']' || c == '}') --depth;
            else if (c == ',' && depth == 0) { out.push_back(cur); cur.clear(); continue; }
        }
        if (q == 0 && (c == '"' || c == '\'')) q = c;
        else if (q == '"' && c == '\\') { cur += c; if (k + 1 < s.size()) cur += s[++k]; continue; }
        else if (q == '"' && c == '"') q = 0;
        else if (q == '\'' && c == '\'') {
            if (k + 1 < s.size() && s[k + 1] == '\'') { cur += c; cur += s[++k]; continue; }
            q = 0;
        }
        cur += c;
    }
    if (!trim(cur).empty()) out.push_back(cur);
    return out;
}

Json parse_inline(const std::string& raw) {
    std::string val = trim(raw);
    if (val.empty()) return json_null();
    if (val.size() >= 2 && val.front() == '[' && val.back() == ']') {
        Json a = json_arr();
        std::string inner = val.substr(1, val.size() - 2);
        for (const auto& item : split_commas(inner)) arr_push(a, parse_inline(item));
        return a;
    }
    if (val.size() >= 2 && val.front() == '{' && val.back() == '}') {
        Json o = json_obj();
        std::string inner = val.substr(1, val.size() - 2);
        for (const auto& kv : split_commas(inner)) {
            std::string k, v;
            split_kv(kv, k, v);
            obj_set(o, unquote(k), parse_inline(v));
        }
        return o;
    }
    if (val.front() == '"') return json_str(parse_dq(val));
    if (val.front() == '\'') return json_str(parse_sq(val));

    // bare scalar: strip trailing " #" comment
    size_t hash = val.find(" #");
    if (hash != std::string::npos) val = rtrim(val.substr(0, hash));
    if (val == "true" || val == "True") return json_bool(true);
    if (val == "false" || val == "False") return json_bool(false);
    if (val == "null" || val == "Null" || val == "~") return json_null();
    if (is_number(val)) {
        try { return json_num(std::stod(val)); } catch (...) { return json_str(val); }
    }
    return json_str(val);
}

Json parse_node(int& idx, int indent, const std::vector<std::pair<int, std::string>>& lines) {
    (void)indent;
    if (is_list_item(lines[idx].second)) return parse_seq(idx, lines[idx].first, lines);
    return parse_map(idx, lines[idx].first, lines);
}

Json parse_seq(int& idx, int indent, const std::vector<std::pair<int, std::string>>& lines) {
    Json s = json_arr();
    while (idx < (int)lines.size() && lines[idx].first == indent && is_list_item(lines[idx].second)) {
        std::string text = lines[idx].second;
        ++idx;
        std::string item = trim(text.size() > 1 ? text.substr(1) : "");
        Json v;
        if (item.empty()) {
            if (idx < (int)lines.size() && lines[idx].first > indent)
                v = parse_node(idx, lines[idx].first, lines);
            else
                v = json_null();
        } else {
            v = parse_inline(item);
        }
        arr_push(s, v);
    }
    return s;
}

Json parse_map(int& idx, int indent, const std::vector<std::pair<int, std::string>>& lines) {
    Json m = json_obj();
    while (idx < (int)lines.size() && lines[idx].first == indent && !is_list_item(lines[idx].second)) {
        std::string text = lines[idx].second;
        ++idx;
        std::string key, val;
        split_kv(text, key, val);
        Json value;
        if (val.empty()) {
            if (idx < (int)lines.size() && lines[idx].first > indent)
                value = parse_node(idx, lines[idx].first, lines);
            else if (idx < (int)lines.size() && lines[idx].first == indent && is_list_item(lines[idx].second))
                value = parse_seq(idx, indent, lines);
            else
                value = json_null();
        } else {
            value = parse_inline(val);
        }
        obj_set(m, unquote(key), value);
    }
    return m;
}

// ---- pre-pass: fold multi-line quoted scalars into logical lines ----
Json parse_yaml_impl(const std::string& text) {
    std::vector<std::string> raw;
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) raw.push_back(line);

    std::vector<std::pair<int, std::string>> lines;  // {indent, content}
    int block = -1;   // indent of a "key: |" line; deeper lines stay verbatim
    for (size_t i = 0; i < raw.size(); ++i) {
        std::string content = ltrim(raw[i]);
        if (content.empty() || content[0] == '#') continue;
        int indent = leading_indent(raw[i]);
        size_t start_byte = 0;
        while (start_byte < raw[i].size() && (raw[i][start_byte] == ' ' || raw[i][start_byte] == '\t')) ++start_byte;
        std::string text = raw[i].substr(start_byte);
        text = rtrim(text);
        if (block >= 0 && indent > block) {
            lines.emplace_back(indent, text);
            continue;
        }
        block = -1;
        text = strip_comment(text);
        // Fold unterminated quoted scalars.
        while (quote_state(text) != 0 && i + 1 < raw.size()) {
            ++i;
            // Raw: the continuation belongs to the quoted scalar, so a '#' in it is text,
            // not a comment. Stripping here without the accumulated quote context cut the
            // closing quote and folded the rest of the file into the scalar (23b7bf6).
            std::string cont = rtrim(ltrim(raw[i]));
            if (trailing_backslashes(text) % 2 == 1) {
                text.pop_back();  // drop the line-continuation backslash
                text += cont;     // join with no space
            } else {
                if (!text.empty()) text += ' ';
                text += cont;     // fold to a single space
            }
        }
        // Fold wrapped inline collections the same way: a `[` or `{` that has not closed by the
        // end of the logical line keeps its continuation on the next, deeper-indented lines.
        // An unterminated `[` parses as a plain string, and the deeper lines then end the
        // enclosing map early — every key written below the wrap is lost with no error at all.
        int folds = 0;
        while (bracket_state(text) > 0 && i + 1 < raw.size() && folds < 64) {
            if (leading_indent(raw[i + 1]) <= indent) break;   // a sibling key, not a continuation
            ++i;
            ++folds;
            // Quote-aware: the continuation belongs to the flow collection, so a '#' is a
            // comment only when no quote is open from earlier continuations. Stripping in
            // isolation cut closing quotes (23b7bf6); folding raw loses the tail after a '#'
            // at the final strip. Strip from the accumulated quote state instead.
            std::string cont = strip_comment_from(rtrim(ltrim(raw[i])), quote_state(text));
            if (cont.empty()) continue;   // a pure comment line: not part of the value
            if (!text.empty()) text += ' ';
            text += cont;
        }
        text = strip_comment(text);
        if (block_indicator(text)) block = indent;
        lines.emplace_back(indent, text);
    }

    int idx = 0;
    if (lines.empty()) return json_null();
    Json root = parse_node(idx, lines[0].first, lines);
    // Fail loud on unconsumed lines. The parser stops at the first line it cannot place —
    // a block scalar orphans its content, a misindented line ends the enclosing map early —
    // and silently drops the rest, so a config that should be amnesiac starts amnesiac with
    // no clue. Say which line was left over instead.
    if (idx < (int)lines.size())
        throw std::runtime_error("unconsumed YAML at logical line " + std::to_string(idx + 1) +
                                 " ('" + lines[idx].second + "') — check indentation, or replace a"
                                 " block scalar (key: | / key: >) with a quoted scalar");
    return root;
}

}  // anon

Json parse_yaml(const std::string& text) { return parse_yaml_impl(text); }

// ---- Config getters ----
const Json* Config::get(const std::string& path) const {
    const Json* cur = root.type == Json::Obj ? &root : nullptr;
    size_t pos = 0;
    while (true) {
        size_t dot = path.find('.', pos);
        std::string seg = path.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        if (!cur || cur->type != Json::Obj) return nullptr;
        const Json* next = nullptr;
        for (const auto& kv : cur->obj) {
            if (kv.first == seg) { next = kv.second.get(); break; }
        }
        cur = next;
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return cur;
}

bool Config::has(const std::string& path) const {
    const Json* n = get(path);
    return n && n->type != Json::Null;
}

std::string Config::get_string(const std::string& path) const {
    const Json* n = get(path);
    if (!n) return "";
    if (n->type == Json::Str) return n->str;
    if (n->type == Json::Null) return "";
    if (n->type == Json::Bool) return n->b ? "true" : "false";
    if (n->type == Json::Num) {
        double d = n->num;
        if (std::isfinite(d) && d >= -9.223372036854775e18 && d < 9.223372036854775e18 &&
            d == static_cast<double>(static_cast<long long>(d)))
            return std::to_string(static_cast<long long>(d));
        return std::to_string(d);
    }
    return json_dump(*n);
}

long long Config::get_int(const std::string& path) const {
    const Json* n = get(path);
    if (!n) return 0;
    if (n->type == Json::Num) {
        const double d = n->num;
        if (!std::isfinite(d) || d < -9.223372036854775e18 || d >= 9.223372036854775e18) return 0;
        return static_cast<long long>(d);
    }
    if (n->type == Json::Bool) return n->b ? 1 : 0;
    if (n->type == Json::Str) {
        try { return std::stoll(n->str); } catch (...) { return 0; }
    }
    return 0;
}

double Config::get_double(const std::string& path) const {
    const Json* n = get(path);
    if (!n) return 0.0;
    if (n->type == Json::Num) return n->num;
    if (n->type == Json::Str) {
        try { return std::stod(n->str); } catch (...) { return 0.0; }
    }
    return 0.0;
}

bool Config::get_bool(const std::string& path) const {
    const Json* n = get(path);
    if (!n) return false;
    if (n->type == Json::Bool) return n->b;
    if (n->type == Json::Num) return n->num != 0;
    if (n->type == Json::Str) {
        const std::string& s = n->str;
        return s == "true" || s == "True" || s == "yes" || s == "on";
    }
    return false;
}

const Json* Config::get_map(const std::string& path) const {
    const Json* n = get(path);
    return (n && n->type == Json::Obj) ? n : nullptr;
}

const Json* Config::get_list(const std::string& path) const {
    const Json* n = get(path);
    return (n && n->type == Json::Arr) ? n : nullptr;
}

Config load_config(const std::string& path) {
    std::ifstream f(path);
    if (!f) throw std::runtime_error("cannot open config: " + path);
    std::stringstream buf;
    buf << f.rdbuf();
    return Config(parse_yaml(buf.str()));
}

}  // namespace core
}  // namespace dd
