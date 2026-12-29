// src/dd_tui.cpp — the Ariadne harness in a terminal: dd::ui panels over
// the agent loop. The file keeps its port name; `build/ariadne` is what ships.
//
//   * tty: full-screen, fixed layout (transcript cards | session/engine/tools
//     sidebar, prompt box, status row) on the alternate screen. agent.run()
//     runs on a worker; the main thread reads keys and presents frames.
//     Worker and tool threads only post events to the scene (lock-free).
//   * `-- msg` or piped stdin: the same cards printed inline, in order.
//   * MCP tools are discovered live (config mcp_servers) and dispatched over
//     Streamable-HTTP; the server's instructions join the system prompt.
//   * Esc / Ctrl-C interrupt a turn, including an LLM call in flight.
//
//   build/ariadne                                 # config.yaml beside the binary, interactive
//   build/ariadne --init [--from FILE]            # write config.yaml + folders beside the binary
//   build/ariadne --home DIR                      # another home: config.yaml, skills/, rules/, state/, logs/
//   build/ariadne path/to/config.yaml -- "msg"    # explicit config (its folder is the home), single-shot msg
//   build/ariadne --help | --version
//   env: DD_HOME, DD_BASE_URL, DD_MODEL, DD_API_KEY, DD_MAX_TURNS, DD_TUI_COLS, DD_TUI_ROWS,
//        DD_TUI_MOUSE=0 (keep the terminal's own mouse), DD_CLIP=osc52|off (the copy badge: no helper / no copy), NO_COLOR
//   commands: /help /tools /turns N /effort L /reasoning L|show|full|hide /verbose <level> (bare toggles; levels are ui.hpp's kVerbosityWords) /plan /context /rebase /resume /clear /learn /interrupt /mcp /<server> /quit

#include "dd/agent/agent.hpp"
#include "dd/agent/http_llm.hpp"
#include "dd/agent/attribution.hpp"   // the identity on the wire, read in one place
#include "dd/net/server.hpp"
#include "dd/serve/chat_api.hpp"
#include "dd/agent/redact.hpp"
#include "dd/clip.hpp"
#include "dd/context/deck.hpp"
#include "dd/context/endpoint.hpp"
#include "dd/context/engine.hpp"
#include "dd/context/maze.hpp"
#include "dd/context/recall.hpp"
#include "dd/cron/executor.hpp"
#include "dd/cron/runner.hpp"
#include "dd/core/config.hpp"
#include "dd/core/env.hpp"
#include "dd/core/exit_status.hpp"
#include "dd/core/home.hpp"
#include "dd/limbo/limbo.hpp"
#include "dd/core/json.hpp"
#include "dd/core/logbook.hpp"
#include "dd/core/message.hpp"
#include "dd/core/slot_ring.hpp"
#include "dd/core/warmth.hpp"
#include "dd/gateway/cli.hpp"
#include "dd/gateway/device_gateway.hpp"
#include "dd/gateway/identity.hpp"
#include "dd/gateway/relay.hpp"
#include "dd/know/prompt.hpp"
#include "dd/know/resolver.hpp"
#include "dd/know/router.hpp"
#include "dd/know/tripwire.hpp"
#include "dd/learn/service.hpp"
#include "dd/know/wiring.hpp"
#include "dd/tools/fs_tools.hpp"
#include "dd/tools/ansi_strip.hpp"
#include "dd/tools/delegate_tool.hpp"
#include "dd/net/http.hpp"
#include "dd/core/snap_cell.hpp"
#include "dd/tools/vision_tool.hpp"
#include "dd/tools/interrupt.hpp"
#include "dd/tools/tool_output_limits.hpp"
#include "dd/tools/patch_apply.hpp"
#include "dd/tools/skill_provenance.hpp"
#include "dd/context/plan.hpp"
#include "dd/tools/todo_tool.hpp"
#include "dd/tools/mcp.hpp"
#include "dd/tools/slash_args.hpp"
#include "dd/tools/tool_help.hpp"
#include "dd/tools/mcp_schema_cache.hpp"
#include "dd/tools/shell.hpp"
#include "dd/tools/url_safety.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/tool.hpp"
#include "dd/tools/tool_search.hpp"
#include "dd/ui.hpp"
#include "dd/ui_keys.hpp"
#include "dd/ui_simd.hpp"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <curl/curl.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <unordered_map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ddcore = ::dd::core;
using namespace dd::core;
using dd::tools::ToolEntry;
using dd::tools::MCPClient;
using dd::ui::Editor;
using dd::ui::K;
using dd::ui::Key;
using dd::ui::KeyReader;

using JsonSP = ddcore::JsonSP;

// ---- tiny builders: Json value -> JsonSP (for init-lists) ----
static JsonSP jsp(Json v) { return std::make_shared<Json>(std::move(v)); }

// The effort ladder /effort and /reasoning offer; "off" goes out as "none",
// which llama-server and Strata both read as thinking disabled.
static const char* const kEfforts[] = {"off", "low", "medium", "high", "xhigh", "max", "ultra"};
constexpr int kEffortCount = 7;

static int effort_index(std::string s) {
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (s == "none" || s == "false" || s == "disabled") s = "off";
    for (int i = 0; i < kEffortCount; ++i)
        if (s == kEfforts[i]) return i;
    return -1;
}

static // A soaked turn reads as when and what was asked, not as its label and header.
dd::ui::MemoryRow memory_row(char kind, const dd::context::Hit& h) {
    dd::ui::MemoryRow r{kind, h.id, h.label, h.content, h.score};
    const bool turn = h.label.rfind("auto:turn:", 0) == 0, reasoning = h.label.rfind("auto:reasoning:", 0) == 0;
    if (!turn && !reasoning) return r;
    std::tm t{};   // soaked as "@ 2026-10-20T17:29:59Z": shown in local time
    if (const size_t at = h.content.find(" @ ");
        at != std::string::npos && std::sscanf(h.content.c_str() + at + 3, "%4d-%2d-%2dT%2d:%2d", &t.tm_year, &t.tm_mon,
                                                &t.tm_mday, &t.tm_hour, &t.tm_min) == 5) {
        t.tm_year -= 1900;
        t.tm_mon -= 1;
        const std::time_t utc = timegm(&t);
        std::tm loc{};
        localtime_r(&utc, &loc);
        char when[16];
        std::strftime(when, sizeof when, "%m-%d %H:%M", &loc);
        r.label = std::string(turn ? "turn " : "thought ") + when;
    }
    const size_t u = h.content.find("=== USER === "), a = h.content.find(" === ASSISTANT === ");
    if (u != std::string::npos) {
        const size_t q0 = u + 13;
        r.text = "“" + h.content.substr(q0, (a == std::string::npos ? h.content.size() : a) - q0) + "”";
        if (a != std::string::npos) r.text += " → " + h.content.substr(a + 19);
    } else if (const size_t z = h.content.find("Z "); z != std::string::npos && z < 80) {
        r.text = h.content.substr(z + 2);
        if (r.text.rfind("=== REASONING === ", 0) == 0) r.text.erase(0, 18);
    }
    return r;
}

std::string effort_label(int i) { return i < 0 ? "default" : kEfforts[i]; }

static std::string jerr(const std::string& m) {
    return json_dump(json_obj({{"error", jsp(json_str(m))}}));
}

// a mazemaker tool that changes the maze; unknown ones count as writes
static bool maze_write(const std::string& t) {
    static const std::set<std::string> reads = {
        "mazemaker_recall", "mazemaker_recall_advanced", "mazemaker_recall_multi", "mazemaker_get",
        "mazemaker_think", "mazemaker_stats", "mazemaker_graph", "mazemaker_browse", "mazemaker_health",
        "mazemaker_list_by_label_prefix", "mazemaker_count_by_label_prefix", "mazemaker_afe_facts",
        "mazemaker_classify_intent", "mazemaker_quota", "mazemaker_diagnose", "mazemaker_dream_stats",
        "mazemaker_supersedes_log", "mazemaker_synth_lineage"};
    return t.rfind("mazemaker_", 0) == 0 && !reads.count(t);
}

static double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static bool result_failed(const std::string& r) {
    try {
        Json j = json_parse(r);
        if (j.type != Json::Obj) return false;
        if (json_get(j, "error")) return true;
        if (const Json* e = json_get(j, "isError"); e && e->type == Json::Bool && e->b) return true;
        if (const Json* x = json_get(j, "exit"); x && x->type == Json::Num && x->num != 0) return true;
    } catch (...) {
    }
    return false;
}

// The model's own `intent` argument, when the schema carries one: the why of a call, which is the
// field a log is worth reading for. Empty when the call did not say.
static std::string intent_of(const Json& args) {
    if (args.type != Json::Obj) return std::string();
    if (const Json* i = json_get(args, "intent"); i && i->type == Json::Str) return i->str;
    return std::string();
}

// ---- file and shell tools: dd/tools/fs_tools.hpp, dd/tools/shell.hpp ----
static dd::know::Resolver* g_resolver = nullptr;

static dd::tools::FsLimits g_fs_limits;      // resolved from tool_output at startup
static size_t g_shell_max_output = 8000;      // ditto; the shipped default until the config says otherwise   // skill://name, mem://id: one verb reads everything the catalogues hold

static std::string h_read_file(const Json& args) {
    if (const Json* p = json_get(args, "path"); p && p->type == Json::Str && g_resolver)
        if (auto internal = g_resolver->read(p->str)) return *internal;
    return dd::tools::fs_read(args, g_fs_limits);
}
static std::string h_write_file(const Json& args) { return dd::tools::fs_write(args); }
static std::string h_list_dir(const Json& args) { return dd::tools::fs_list(args, g_fs_limits); }

static std::atomic<int> g_sig{0};

static void on_term(int sig) {   // async-signal-safe: two atomic stores, the loops do the rest
    g_sig.store(sig, std::memory_order_relaxed);
    dd::tools::interrupt::signal();   // the flag the running call watches, whoever owns it
}

static void install_term_handlers() {   // no SA_RESTART: a blocking poll/read wakes and sees g_sig
    struct sigaction sa {};
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &sa, nullptr);
}

static std::string run_terminal(const Json& args, const ddcore::Config& cfg) {
    const Json* c = json_get(args, "cmd");
    if (!c || c->type != Json::Str || c->str.empty()) return jerr("cmd required");
    dd::tools::ShellPolicy policy;
    if (const Json* d = cfg.get_list("command_denylist"); d && d->type == Json::Arr)
        for (const auto& sp : d->arr)
            if (sp && sp->type == Json::Str) policy.extra_deny.push_back(sp->str);
    const Json* bg = json_get(args, "background");
    if (bg && bg->type == Json::Bool && bg->b) return dd::tools::with_job_notices(dd::tools::start_job(c->str, policy));
    dd::tools::ShellOptions opt;
    opt.max_output = g_shell_max_output;
    opt.cancel = dd::tools::interrupt::current();
    return dd::tools::with_job_notices(dd::tools::run_shell(c->str, opt, policy));
}

// The job tool: a background command looked at, not waited on (dd/tools/shell.hpp).
static std::string job_tool(const Json& args) {
    auto str = [&](const char* k) {
        const Json* v = json_get(args, k);
        return v && v->type == Json::Str ? v->str : std::string();
    };
    auto num = [&](const char* k) {
        const Json* v = json_get(args, k);
        return v && v->type == Json::Num ? static_cast<int>(v->num) : 0;
    };
    dd::tools::JobOptions opt;
    opt.max_output = g_shell_max_output;
    opt.cancel = dd::tools::interrupt::current();
    return dd::tools::with_job_notices(dd::tools::job_call(str("action"), num("job"), num("wait_s"), opt));
}

// cut at n bytes, never inside a UTF-8 sequence
static void utf8_trunc(std::string& s, size_t n) {
    if (s.size() <= n) return;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    s.resize(n);
}

static const char* const kVersion = "0.2.0";

// `ariadne limbo ...`: its own command line; --home anywhere in it picks the home.
static int limbo_main(int argc, char** argv) {
    std::string home_flag, why;
    std::vector<std::string> rest;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--home" && i + 1 < argc) home_flag = argv[++i];
        else rest.push_back(a);
    }
    const ddcore::Home home = ddcore::resolve_home(home_flag, "", &why);
    if (home.root.empty()) { std::cerr << why << "\n"; return 2; }
    return dd::limbo::run_limbo(rest, home.root);
}

static void usage(FILE* f) {
    std::fputs(
        "usage: ariadne [--home DIR | --config FILE | FILE] [--skin NAME] [-- message words...]\n"
        "       ariadne [--home DIR | --config FILE] --serve [HOST:]PORT   the agent as an OpenAI-compatible server\n"
        "       ariadne [--home DIR] --gateway [HOST:]PORT     the agent, its memory and model for paired phones (TLS)\n"
        "       ariadne [--home DIR] --pair [--name N] [--scopes LIST] [--host HOST:PORT] | --devices | --revoke ID\n"
        "       ariadne [--home DIR] --gateway-adopt DIR   take over a mazemaker-gateway gateway's identity and token\n"
        "       ariadne --init [--from FILE] [--rules]     write config.yaml and the folders beside the binary\n"
        "       ariadne limbo [command]    the local inference stack and mazemaker's AFE model (limbo --help)\n"
        "       ariadne --help | --version\n"
        "\n"
        "  --home DIR      run from another folder (config.yaml, skills/, rules/, state/, logs/)\n"
        "  --config FILE   an explicit config; its folder is the home (a bare path argument does the same)\n"
        "  --init          write config.yaml (the embedded reference, or a copy of --from FILE) and the folders\n"
        "  --rules         with --init: also install the starter tripwires\n"
        "  -- words...     one message, cards printed inline; with no words and a tty: the interactive screen\n"
        "  --serve ADDR    no screen: /v1/chat/completions (SSE with stream:true), /v1/models, /health on\n"
        "                  ADDR (PORT = 127.0.0.1:PORT); a bind past loopback needs serve.api_key or DD_SERVE_KEY,\n"
        "                  and answers loopback only — off-loopback needs TLS in front (--gateway, or a proxy)\n"
        "  --gateway ADDR  TLS on ADDR (PORT = 0.0.0.0:PORT) for paired devices: /command (session, pod, bridge,\n"
        "                  llm; AES-GCM inside TLS), /bridge/stream, and the agent's /v1 surface per device scope;\n"
        "                  gateway.relay_url dials out to a relay for phones away from the LAN\n"
        "  --pair          mint a device token and print its pairing code (scopes: chat,memory,tools,admin)\n"
        "  --devices       list paired devices    --revoke ID   end one\n"
        "  --cron-tick     run the due cron jobs once (the gateway's ticker runs them anyway) and exit\n"
        "\n"
        "env: DD_HOME DD_BASE_URL DD_MODEL DD_API_KEY DD_MAX_TURNS DD_SERVE_KEY DD_WIRE_ATTEMPTS\n"
        "     DD_WIRE_BUDGET_MS DD_TUI_COLS DD_TUI_ROWS DD_TUI_MOUSE=0 NO_COLOR\n",
        f);
}


// ---- terminal: raw mode on the alternate screen, restored on every exit ----
namespace term {

termios g_orig{};
std::atomic<bool> g_active{false};

// alt screen, no autowrap, bracketed paste, bar cursor
constexpr char kEnter[] = "\x1b[?1049h\x1b[?7l\x1b[8l\x1b[?2004h\x1b[6 q\x1b[?25l";
constexpr char kMouseOn[] = "\x1b[?1000h\x1b[?1006h";   // wheel, SGR coordinates
constexpr char kLeave[] = "\x1b[?1000l\x1b[?1006l\x1b[?2004l\x1b[8h\x1b[?7h\x1b[0 q\x1b[0m\x1b[?25h\x1b[?1049l";

void put(const char* s, size_t n) {
    while (n) {
        const ssize_t w = ::write(STDOUT_FILENO, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        s += w;
        n -= static_cast<size_t>(w);
    }
}
void put(const std::string& s) { put(s.data(), s.size()); }

void leave() {   // async-signal-safe
    if (!g_active.exchange(false)) return;
    put(kLeave, sizeof kLeave - 1);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
}

// write(2) only — a handler here may call nothing else. It exists because the
// re-raise below re-delivers the signal as SI_TKILL, and a core dumped on THAT
// delivery carries the pid/uid union in place of the faulting address (what cost
// the 2026-11-06 delegate-segv triage its si_addr). Name the fault first.
void on_fatal(int sig, siginfo_t* si, void*) {
    char buf[96];
    size_t n = 0; auto put = [&](char ch) { if (n < sizeof buf - 1) buf[n++] = ch; };   // the last byte stays free for the newline
    for (const char* h = "fatal signal "; *h; ++h) put(*h);
    if (sig >= 10) put(static_cast<char>('0' + sig / 10));
    put(static_cast<char>('0' + sig % 10));
    for (const char* h = " code "; *h; ++h) put(*h);
    const int c = si ? si->si_code : 0;
    if (c < 0) put('-');
    {   // |si_code| as decimal, worst case three digits
        int v = c < 0 ? -c : c; char d[8]; int k = 0;
        do { d[k++] = static_cast<char>('0' + v % 10); v /= 10; } while (v && k < 8);
        while (k) put(d[--k]);
    }
    for (const char* h = " at 0x"; *h; ++h) put(*h);
    const unsigned long long a = static_cast<unsigned long long>(reinterpret_cast<unsigned long long>(si ? si->si_addr : nullptr));
    for (int sh = 60; sh >= 0; sh -= 4)
        put("0123456789abcdef"[(a >> sh) & 0xF]);
    buf[n++] = '\n';   // put() stops one byte short, so this always fits
    // n <= sizeof buf; the old loops stepped h twice per pass and skipped every other char
    const ssize_t wr = ::write(STDERR_FILENO, buf, n);
    (void) wr;
    leave();
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

bool enter(bool mouse) {
    if (tcgetattr(STDIN_FILENO, &g_orig) != 0) return false;
    termios raw = g_orig;
    raw.c_iflag &= ~static_cast<tcflag_t>(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_cflag |= CS8;
    raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false;
    g_active = true;
    struct sigaction fatal{};   // SA_SIGINFO: on_fatal reads si_code/si_addr before the re-raise
    fatal.sa_sigaction = on_fatal;
    fatal.sa_flags = SA_SIGINFO;
    for (int s : {SIGQUIT, SIGSEGV, SIGABRT, SIGBUS, SIGFPE}) sigaction(s, &fatal, nullptr);   // INT/TERM/HUP: on_term, see main
    put(kEnter, sizeof kEnter - 1);
    if (mouse) put(kMouseOn, sizeof kMouseOn - 1);
    return true;
}

// stderr would scribble over the frame: send it to a log while we draw.
int hide_stderr(const std::string& dir) {
    std::error_code ec;
    int fd = -1;
    if (std::filesystem::is_directory(dir, ec))
        fd = ::open((dir + "/ariadne.log").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) fd = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const int saved = ::dup(STDERR_FILENO);
    ::dup2(fd, STDERR_FILENO);
    ::close(fd);
    return saved;
}

void show_stderr(int saved) {
    if (saved < 0) return;
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
}

void size(int& cols, int& rows) {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        cols = ws.ws_col;
        rows = ws.ws_row;
    }
    // An empty DD_TUI_COLS is not a one-column terminal: `atoi("")` is 0, and `max(1,0)` then
    // pins the UI to a single column. A var set to nothing means "no override".
    if (const char* v = std::getenv("DD_TUI_COLS"); v && *v) cols = std::max(1, std::atoi(v));
    if (const char* v = std::getenv("DD_TUI_ROWS"); v && *v) rows = std::max(1, std::atoi(v));
}

}  // namespace term

static const char* const kCommands[] = {"/help", "/tab", "/tools", "/turns", "/effort", "/reasoning", "/skin", "/verbose", "/log", "/plan", "/context", "/rebase",
                                        "/resume", "/retry", "/clear", "/new", "/learn", "/interrupt", "/quit",
                                        "/mcp"};   // every live MCP server adds its own "/<server>" at boot

static std::string trim_ws(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

// "/foo" with no second slash is a command; "/home/x ..." is a prompt.
static bool is_command(const std::string& p) {
    if (p.empty() || p[0] != '/') return false;
    const std::string first = p.substr(0, p.find(' '));
    return first.find('/', 1) == std::string::npos;
}

// filled at boot with "/<server>" for every live MCP server, so a registered server
// completes as a slash command all by itself.
static std::vector<std::string> g_dynamic_commands;

static std::vector<std::string> command_matches(const std::string& typed) {
    std::vector<std::string> m;
    for (const char* c : kCommands)
        if (std::string(c).rfind(typed, 0) == 0) m.emplace_back(c);
    for (const auto& c : g_dynamic_commands)
        if (std::string(c).rfind(typed, 0) == 0) m.emplace_back(c);
    return m;
}

// "/effort x" / "/reasoning x" / "/verbose x": the arguments that fit the prefix x.
static std::vector<std::string> arg_matches(const std::string& typed, const std::vector<std::string>& efforts) {
    std::vector<std::string> m;
    const size_t sp = typed.find(' ');
    if (sp == std::string::npos || typed.find(' ', sp + 1) != std::string::npos) return m;
    const std::string cmd = typed.substr(0, sp), pre = typed.substr(sp + 1);
    std::vector<std::string> all;
    if (cmd == "/verbose")
        all.assign(dd::ui::kVerbosityWords, dd::ui::kVerbosityWords + sizeof(dd::ui::kVerbosityWords) / sizeof(const char*));
    else if (cmd == "/log")
        all = {"off", "error", "warn", "info", "debug", "full"};   // the log's own words, not the deck's
    else if (cmd == "/effort") all = efforts;
    else if (cmd == "/reasoning") {
        all = efforts;
        all.insert(all.end(), dd::ui::kReasonViewWords, dd::ui::kReasonViewWords + 4);   // exactly what the handler accepts
    } else return m;
    for (const auto& a : all)
        if (a.rfind(pre, 0) == 0) m.push_back(a);
    return m;
}


// ---- the C++ tab's engine numbers: /props, /slots and /metrics, polled off the render thread ----
namespace {

struct EngineWatch {
    // The thread outlives the object by up to one poll (a GET can wait on a long prefill chunk), so
    // everything it touches lives in a block it shares.
    struct State {
        std::string base;
        std::atomic<bool> want{false}, stop{false}, finished{false};
        dd::core::SnapCell<dd::ui::EngineView> cell;
    };
    std::shared_ptr<State> st = std::make_shared<State>();
    std::atomic<bool>& want = st->want;
    dd::core::SnapCell<dd::ui::EngineView>& cell = st->cell;

    void start(std::string url) {
        std::string& base = st->base;
        base = std::move(url);
        while (!base.empty() && base.back() == '/') base.pop_back();
        if (base.size() >= 3 && base.compare(base.size() - 3, 3, "/v1") == 0) base.resize(base.size() - 3);
        while (!base.empty() && base.back() == '/') base.pop_back();
        std::thread([s = st] { run(*s); }).detach();
    }
    ~EngineWatch() {
        st->stop.store(true);
        for (int i = 0; i < 30 && !st->finished.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    static double metric(const std::string& text, const char* name) {
        const std::string key = std::string(name) + " ";
        for (size_t at = 0; (at = text.find(key, at)) != std::string::npos; at += key.size())
            if (at == 0 || text[at - 1] == '\n') return std::atof(text.c_str() + at + key.size());
        return 0;
    }

    static void run(State& st) {
        using clock = std::chrono::steady_clock;
        using J = dd::core::Json;
        // A GET is answered between the engine's steps, so one that lands inside a long prefill chunk
        // waits for the chunk: seconds, on a card that streams its experts.
        constexpr long kWaitMs = 5000;
        dd::ui::EngineView prev, good;
        clock::time_point prev_at{}, good_at{}, props_at{};
        std::string pmodel, pbuild;
        long pctx = 0;
        std::vector<double> hist;
        while (!st.stop.load()) {
            if (!st.want.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            dd::ui::EngineView v;
            const auto slots = dd::net::get(st.base + "/slots", kWaitMs);
            if (!slots.ok()) {
                v.error = slots.error.empty() ? "HTTP " + std::to_string(slots.status) + " on " + st.base + "/slots" : slots.error;
            } else {
                try {
                    const J j = dd::core::json_parse(slots.body);
                    if (j.type == J::Arr) {
                        v.ok = true;
                        for (const auto& sp : j.arr) {
                            if (!sp) continue;
                            dd::ui::EngineSlot s;
                            if (const auto* x = dd::core::json_get(*sp, "id"); x && x->type == J::Num) s.id = static_cast<int>(x->num);
                            if (const auto* x = dd::core::json_get(*sp, "n_ctx"); x && x->type == J::Num) s.n_ctx = static_cast<long>(x->num);
                            if (const auto* x = dd::core::json_get(*sp, "n_past"); x && x->type == J::Num) s.n_past = static_cast<long>(x->num);
                            if (const auto* x = dd::core::json_get(*sp, "is_processing"); x && x->type == J::Bool) s.busy = x->b;
                            v.slots.push_back(s);
                        }
                    }
                } catch (const std::exception&) {
                    v.error = "/slots did not answer with JSON";
                }
            }
            if (v.ok) {
                const auto now = clock::now();
                if (props_at == clock::time_point{} || now - props_at > std::chrono::seconds(30)) {
                    if (const auto props = dd::net::get(st.base + "/props", kWaitMs); props.ok()) {
                        try {
                            const J j = dd::core::json_parse(props.body);
                            if (const auto* x = dd::core::json_get(j, "model_alias"); x && x->type == J::Str) pmodel = x->str;
                            if (const auto* x = dd::core::json_get(j, "build_info"); x && x->type == J::Str) pbuild = x->str;
                            if (const auto* x = dd::core::json_get(j, "n_ctx"); x && x->type == J::Num) pctx = static_cast<long>(x->num);
                            else if (const auto* d = dd::core::json_get(j, "default_generation_settings"))
                                if (const auto* y = dd::core::json_get(*d, "n_ctx"); y && y->type == J::Num) pctx = static_cast<long>(y->num);
                            props_at = now;
                        } catch (const std::exception&) {}
                    }
                }
                v.model = pmodel, v.build = pbuild, v.n_ctx = pctx;
                if (v.n_ctx == 0 && !v.slots.empty()) v.n_ctx = v.slots.front().n_ctx;
                if (const auto met = dd::net::get(st.base + "/metrics", kWaitMs); met.ok()) {
                    v.gen_total = static_cast<long>(metric(met.body, "llamacpp:tokens_predicted_total"));
                    v.prompt_total = static_cast<long>(metric(met.body, "llamacpp:prompt_tokens_total"));
                    v.processing = static_cast<long>(metric(met.body, "llamacpp:requests_processing"));
                    v.deferred = static_cast<long>(metric(met.body, "llamacpp:requests_deferred"));
                    v.requests = static_cast<long>(metric(met.body, "limbo:requests_total"));
                    v.checkpoints = static_cast<long>(metric(met.body, "limbo:checkpoints_total"));
                    v.adoptions = static_cast<long>(metric(met.body, "limbo:adoptions_total"));
                    v.preempted = static_cast<long>(metric(met.body, "limbo:preempted_total"));
                }
                const auto at = clock::now();
                if (prev.ok && prev_at != clock::time_point{}) {
                    const double dt = std::chrono::duration<double>(at - prev_at).count();
                    if (dt > 0.05 && v.gen_total >= prev.gen_total) v.tps = static_cast<double>(v.gen_total - prev.gen_total) / dt;
                }
                hist.push_back(v.tps);
                if (hist.size() > 120) hist.erase(hist.begin());
                v.hist = hist;
                prev = v;
                prev_at = at;
                good = v;
                good_at = at;
            } else if (good.ok) {
                // No answer in time is not no engine: keep the last good picture and say how old it is.
                const std::string why = std::move(v.error);
                v = good;
                v.stale = true;
                v.error = why;
                v.age_s = std::chrono::duration<double>(clock::now() - good_at).count();
            }
            st.cell.publish(std::make_unique<const dd::ui::EngineView>(std::move(v)));
            for (int i = 0; i < 10 && !st.stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        st.finished.store(true);
    }
};

void pair_log_level(dd::ui::Verbosity v) {
    using dd::core::logbook::Level;
    dd::core::logbook::set_level(v == dd::ui::Verbosity::Minimal ? Level::Error : v == dd::ui::Verbosity::Verbose ? Level::Full : Level::Info);
}

// The Agents tab's rows: the delegate children as the screen paints them.
std::vector<dd::ui::AgentLane> agent_lanes() {
    std::vector<dd::tools::ChildView> kids;
    dd::tools::delegate_children(kids);
    std::vector<dd::ui::AgentLane> out;
    out.reserve(kids.size());
    for (auto& k : kids) {
        dd::ui::AgentLane a;
        a.serial = k.serial, a.batch = k.batch, a.task = k.task, a.depth = k.depth, a.state = k.state, a.calls = k.calls;
        a.in_tok = k.in_tokens, a.out_tok = k.out_tokens, a.ms = k.ms;
        a.goal = std::move(k.goal), a.now = std::move(k.now);
        out.push_back(std::move(a));
    }
    return out;
}

// What the engine decodes at once, for the model to plan around: 0 when it is somebody else's server
// (they take concurrent calls, we cannot say how many), 1 when it is one conversation at a time
// (strata parks instead of decoding side by side), else the slot count.
int engine_slots_of(const dd::context::ServerInfo& si) {
    if (!si.local) return 0;
    return si.strata || si.slots < 2 ? 1 : si.slots;
}

// "/tab agents", "/tab 3", "/tab" (the next one): the tab a word names, or -1.
int tab_from_word(const std::string& w) {
    if (w == "1" || w == "ariadne" || w == "chat") return 0;
    if (w == "2" || w == "c++" || w == "cpp" || w == "engine") return 1;
    if (w == "3" || w == "agents" || w == "agent") return 2;
    if (w == "4" || w == "options" || w == "menu" || w == "opt") return 3;
    return -1;
}

}  // namespace

// ---- --serve ----
namespace {

struct AgentTurns : dd::serve::TurnRunner {
    dd::agent::Agent& agent;
    explicit AgentTurns(dd::agent::Agent& a) : agent(a) {}
    std::string run(const std::string& msg) override {
        dd::tools::interrupt::clear();
        return agent.run(msg);
    }
    void interrupt() override { dd::tools::interrupt::signal(); }
};

bool is_ipv4_loopback(const std::string& host) {
    if (host.rfind("127.", 0) != 0) return false;
    int parts = 0;
    size_t pos = 0;
    while (pos < host.size() && parts < 4) {
        size_t dot = host.find('.', pos);
        const std::string seg = host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        if (seg.empty() || seg.size() > 3) return false;
        int val = 0;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
            val = val * 10 + (c - '0');
        }
        if (val > 255) return false;
        ++parts;
        if (dot == std::string::npos) return parts == 4;
        pos = dot + 1;
    }
    return false;
}

bool loopback(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1" || is_ipv4_loopback(host);
}

}  // namespace

static int run_serve(const std::string& addr, const std::string& key, dd::agent::Agent& agent,
                     dd::agent::HttpLLM& llm, const std::string& model, const std::string& home,
                     int tool_count, const std::vector<std::string>& boot_errors) {
    std::string host = "127.0.0.1", port_s = addr;
    if (const size_t colon = addr.rfind(':'); colon != std::string::npos) {
        host = addr.substr(0, colon);
        port_s = addr.substr(colon + 1);
        if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    }
    int port = -1;
    try { port = std::stoi(port_s); } catch (const std::exception&) {}
    if (port < 0 || port > 65535) { std::cerr << "ariadne: --serve wants [HOST:]PORT, got " << addr << "\n"; return 2; }
    if (!loopback(host) && key.empty()) {
        std::cerr << "ariadne: serving on " << host << " runs a shell for whoever connects; set serve.api_key or DD_SERVE_KEY\n";
        return 2;
    }
    // The listener is plain HTTP: a bind past loopback can only be reached through something that
    // terminates TLS in front of it, because ChatApi refuses a cleartext request from off-loopback
    // rather than carry a bearer token across the wire.
    if (!loopback(host))
        std::cerr << "ariadne: this listener is plain HTTP; requests arriving from off " << host
                  << " are refused (403). Run --gateway for TLS on this port, or terminate TLS in a\n"
                  << "         proxy that forwards to 127.0.0.1.\n";

    AgentTurns turns(agent);
    dd::serve::ApiInfo info;
    info.upstream_model = model;
    info.home = home;
    info.tools = tool_count;
    dd::serve::ChatApi api(info, key, turns);

    llm.on_begin = [] {};
    llm.on_reasoning = [&api](const std::string& d) { api.on_reasoning(d); };
    llm.on_content = [&api](const std::string& d) { api.on_content(d); };
    agent.step_hook = [&api, &llm](const dd::core::Message& m) {
        if (m.role == "tool") {
            api.on_tool_result(m.tool_call_id, m.content);
        } else if (m.role == "assistant") {
            if (!m.content.empty() && !llm.streamed) api.on_message(m.content);
            for (const auto& tc : m.tool_calls) api.on_tool_call(tc.id, tc.name, tc.arguments);
        }
    };

    dd::net::Server server(host, port, [&api](const dd::net::Request& q, dd::net::Conn& c) { api.handle(q, c); });
    std::string err;
    if (!server.listen(err)) { std::cerr << "ariadne: " << err << "\n"; return 1; }
    for (const auto& e : boot_errors) std::cerr << "ariadne: " << e << "\n";
    std::cerr << "ariadne serve: http://" << host << ":" << server.port() << " · " << model << " · " << tool_count
              << " tools" << (key.empty() ? "" : " · bearer token required") << "\n";
    install_term_handlers();   // a signal interrupts a running turn through tools::interrupt and ends the accept loop
    server.serve(g_sig);
    dd::tools::shell_kill_all();
    const int sig = g_sig.load();
    return sig ? dd::core::exit_status_for(sig) : 0;   // teardown done: a supervisor's SIGTERM is a clean stop
}

// The device gateway's tool scope. A device paired without `tools` gets the agent's answers
// but none of its local file and shell tools; the scope is set when a turn is claimed (one
// turn at a time), on the turn's own thread, before the first tool can run.
struct DeviceToolGate : dd::agent::ToolGate {
    dd::agent::ToolGate* inner = nullptr;
    std::atomic<bool> allow_tools{true};
    std::string device;
    std::optional<std::string> veto(const dd::core::ToolCall& call) override {
        static const std::set<std::string> local{"read_file", "write_file", "edit_file", "list_dir", "run_terminal", "job", "find"};
        if (!allow_tools.load(std::memory_order_acquire) && local.count(call.name))
            return "this device (" + device + ") was not paired for local tools; pair it with --scopes ...,tools";
        return inner ? inner->veto(call) : std::nullopt;
    }
};

struct GatewayTurns : AgentTurns {
    const dd::gateway::DeviceGateway& gw;
    DeviceToolGate& gate;
    GatewayTurns(dd::agent::Agent& a, const dd::gateway::DeviceGateway& g, DeviceToolGate& t) : AgentTurns(a), gw(g), gate(t) {}
    void claimed(const dd::net::Request& req) override {
        auto d = gw.device(req);   // the handler only lets an authenticated device this far
        gate.device = d ? d->name : "?";
        gate.allow_tools.store(d && d->has("tools"), std::memory_order_release);
    }
};

// ---- cron: the gateway owns the home, so it runs the due jobs (dd/cron/runner.hpp) ----
// The executor is the delegate child's assembly: a fresh ephemeral agent per job (own
// transcript, no tape) on a wire copy, quiet. It claims the serve layer's turn gate, so a
// clock turn and a device turn never interleave on a single-sequence endpoint.
struct CronStack {
    dd::cron::AgentJobExecutor exec;
    dd::cron::NullDelivery sink;
    dd::cron::Scheduler sched;
    CronStack(const ddcore::Config& cfg, dd::cron::AgentJobExecutorDeps deps)
        : exec(std::move(deps)), sink(), sched(dd::cron::options_from(cfg), exec, sink) {}
};

static dd::cron::AgentJobExecutorDeps cron_deps(dd::agent::Agent& agent, dd::agent::HttpLLM& llm,
                                                dd::agent::ToolGate& gate, const std::string& model) {
    dd::cron::AgentJobExecutorDeps deps;
    deps.transport = &llm;
    deps.registry = agent.registry;
    deps.gate = &gate;
    deps.system_prompt = agent.system_prompt;
    deps.fallback_model = model.empty() ? agent.model : model;
    deps.max_iterations = agent.max_iterations;
    return deps;
}

// One manual tick, the CLI face of the gateway's ticker (`ariadne --cron-tick`): the same
// pipeline once, verbosely, under the same tick lock — beside a live gateway it either takes
// the lock or reports that the gateway already holds it.
static int run_cron_tick(const ddcore::Config& cfg, dd::agent::Agent& agent, dd::agent::HttpLLM& llm,
                         dd::agent::ToolGate& gate, const std::string& model,
                         const dd::cron::SkillLoader& skills) {
    std::atomic<bool> claim{false};
    CronStack cron(cfg, cron_deps(agent, llm, gate, model));
    cron.sched.skill_loader = skills;
    cron.sched.claim = &claim;
    cron.sched.note = [](const std::string& s) { std::printf("%s\n", s.c_str()); };
    const int ran = cron.sched.tick();
    std::printf("cron tick: %d job(s) run\n", ran);
    return 0;
}

static int run_gateway(const std::string& addr, const ddcore::Config& cfg, const std::filesystem::path& gdir,
                       dd::agent::Agent& agent, dd::agent::HttpLLM& llm, dd::agent::ToolGate& inner_gate,
                       const std::string& model, const std::string& home, int tool_count,
                       const std::vector<std::string>& boot_errors,
                       const dd::cron::SkillLoader& skill_loader) {
    std::string host = "0.0.0.0", port_s = addr;
    if (const size_t colon = addr.rfind(':'); colon != std::string::npos) {
        host = addr.substr(0, colon);
        port_s = addr.substr(colon + 1);
        if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    }
    int port = -1;
    try { port = std::stoi(port_s); } catch (const std::exception&) {}
    if (port < 0 || port > 65535) { std::cerr << "ariadne: --gateway wants [HOST:]PORT, got " << addr << "\n"; return 2; }

    std::string err;
    auto id = dd::gateway::load_or_create(gdir, err);
    if (!id) { std::cerr << "ariadne: gateway identity: " << err << "\n"; return 1; }
    void* tls = dd::gateway::make_server_ctx(*id, err);
    if (!tls) { std::cerr << "ariadne: " << err << "\n"; return 1; }
    dd::gateway::DeviceGateway gw(dd::gateway::config_from(cfg), dd::gateway::Devices(gdir / "devices.json"));
    gw.set_pairing(id->fp_b64(), dd::gateway::relay_public_from(cfg));   // the Mazemaker pairing page, /pair
    const size_t devices = dd::gateway::Devices(gdir / "devices.json").list().size();

    DeviceToolGate gate;
    gate.inner = &inner_gate;
    agent.gate = &gate;
    GatewayTurns turns(agent, gw, gate);
    dd::serve::ApiInfo info;
    info.upstream_model = model;
    info.home = home;
    info.tools = tool_count;
    // The one-turn-at-a-time gate is shared: the device surface's turns and the cron ticker's
    // job runs claim the same word, so a due job parks while a turn runs instead of
    // interleaving on a single-sequence endpoint.
    std::atomic<bool> turn_claim{false};
    dd::serve::ChatApi api(info, "", turns, &turn_claim);   // the gateway authenticates before the API sees a request

    llm.on_begin = [] {};
    llm.on_reasoning = [&api](const std::string& d) { api.on_reasoning(d); };
    llm.on_content = [&api](const std::string& d) { api.on_content(d); };
    agent.step_hook = [&api, &llm](const dd::core::Message& m) {
        if (m.role == "tool") {
            api.on_tool_result(m.tool_call_id, m.content);
        } else if (m.role == "assistant") {
            if (!m.content.empty() && !llm.streamed) api.on_message(m.content);
            for (const auto& tc : m.tool_calls) api.on_tool_call(tc.id, tc.name, tc.arguments);
        }
    };

    dd::net::Server server(host, port, [&](const dd::net::Request& q, dd::net::Conn& c) {
        if (gw.handle(q, c)) return;
        // The agent's own surface: a paired device with the chat scope, nothing else.
        auto d = gw.device(q);
        if (!d) { c.json(401, R"({"error":{"message":"a paired device's token is required","type":"auth"}})"); return; }
        if (!d->has("chat")) { c.json(403, R"({"error":{"message":"this device was not paired for chat","type":"scope"}})"); return; }
        api.handle(q, c);
    });
    server.set_tls(tls);
    if (!server.listen(err)) { std::cerr << "ariadne: " << err << "\n"; dd::gateway::free_server_ctx(tls); return 1; }
    for (const auto& e : boot_errors) std::cerr << "ariadne: " << e << "\n";
    std::cerr << "ariadne gateway: https://" << host << ":" << server.port() << " · " << model << " · " << tool_count
              << " tools · " << devices << " paired device(s) · fp sha256/" << id->fp_b64() << "\n";
    if (devices == 0) std::cerr << "ariadne gateway: no device is paired yet: `ariadne --pair` prints a code for one\n";

    // The clock's turns: due cron jobs run here (dd/cron/runner.hpp). The ticker is quiet
    // (the job records carry the result) and stops with the process.
    CronStack cron(cfg, cron_deps(agent, llm, inner_gate, model));
    cron.sched.skill_loader = skill_loader;
    cron.sched.claim = &turn_claim;
    std::thread cron_thread;
    if (!cfg.has("cron.enabled") || cfg.get_bool("cron.enabled"))
        cron_thread = std::thread([&cron] { cron.sched.run(g_sig); });

    install_term_handlers();
    std::thread relay_thread;
    const std::string relay_url = dd::gateway::relay_url_from(cfg);
    dd::gateway::RelayClient relay(relay_url, *id, gw);
    if (!relay_url.empty()) relay_thread = std::thread([&relay] { relay.run(g_sig); });
    server.serve(g_sig);
    if (cron_thread.joinable()) cron_thread.join();
    if (relay_thread.joinable()) relay_thread.join();
    dd::tools::shell_kill_all();
    dd::gateway::free_server_ctx(tls);
    const int sig = g_sig.load();
    return sig ? dd::core::exit_status_for(sig) : 0;   // relay joined, children killed, ctx freed: a clean stop
}

int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);   // before any thread touches curl
    // `doctor` stays as a hidden alias: mazemaker's AFE units and installer still call it.
    if (argc >= 2 && (std::string(argv[1]) == "limbo" || std::string(argv[1]) == "doctor")) return limbo_main(argc, argv);
    std::string home_flag, config_flag, skin_flag, init_from, serve_addr, gateway_addr, gw_action, gw_arg;
    dd::gateway::PairOptions pair_opt;
    bool init = false, init_rules = false, cron_tick = false;
    std::vector<std::string> msg_words;
    bool after_dd = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto value = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "ariadne: " << flag << " needs a value\n";
                usage(stderr);
                std::exit(2);
            }
            return argv[++i];
        };
        if (after_dd) msg_words.push_back(a);
        else if (a == "--") after_dd = true;
        else if (a == "--help" || a == "-h") { usage(stdout); return 0; }
        else if (a == "--version") {
            std::printf("ariadne %s — the thread, not the labyrinth: one binary, its home beside it\n", kVersion);
            return 0;
        }
        else if (a == "--home") home_flag = value("--home");
        else if (a == "--config") config_flag = value("--config");
        else if (a == "--skin") skin_flag = value("--skin");
        else if (a == "--init") init = true;
        else if (a == "--cron-tick") cron_tick = true;
        else if (a == "--rules") init_rules = true;
        else if (a == "--from") init_from = value("--from");
        else if (a == "--serve") serve_addr = value("--serve");
        else if (a == "--gateway") gateway_addr = value("--gateway");
        else if (a == "--pair") gw_action = "pair";
        else if (a == "--devices") gw_action = "devices";
        else if (a == "--revoke") { gw_action = "revoke"; gw_arg = value("--revoke"); }
        else if (a == "--gateway-adopt") { gw_action = "adopt"; gw_arg = value("--gateway-adopt"); }
        else if (a == "--name") pair_opt.name = value("--name");
        else if (a == "--scopes") pair_opt.scopes = dd::gateway::split_scopes(value("--scopes"));
        else if (a == "--host") pair_opt.host = value("--host");

        else if (a == "--vvv" || a == "-vvv") dd::core::pace();   // the third verbosity level counts in short steps
        else if (a.size() > 1 && a[0] == '-') { std::cerr << "ariadne: unknown option " << a << "\n"; usage(stderr); return 2; }
        else config_flag = a;   // a bare path is the config, as it always was
    }

    // Config and state follow the folder dd was started from; the install is
    // where the binary sits. Never the Python Daedalus's ~/.daedalus.
    std::string why;
    const ddcore::Home home = ddcore::resolve_home(home_flag, config_flag, &why);
    if (home.root.empty()) { std::cerr << why << "\n"; return 2; }
    ddcore::set_ariadne_home_override(home.root.string());   // the ported modules agree on it
    const std::string config_path = config_flag.empty() ? home.config().string() : config_flag;

    // Config first: a home ariadne has never written in is not built on a plain start — --init
    // is the only path that may make one, and ensure_home() below is what writes folders into
    // it. The gate is unconditional on a missing config: DD_BASE_URL is not exempt, because an
    // endpoint is not a config. It carries no model id, no tool set and no context budget, so
    // exempting it let a start run a half-configured agent (empty model, the 8 built-in tools
    // instead of the configured set) and open learn/ and logs/ in a home nothing had configured
    // — the exact state this refusal exists to keep out.
    std::error_code boot_ec;
    if (init) {
        std::filesystem::create_directories(home.root, boot_ec);
    } else if (!std::filesystem::exists(config_path, boot_ec)) {
        std::cerr << "ariadne: no config at " << config_path << "\n"
                  << "  " << home.root.string() << " is the home ariadne picked and it has no config.yaml,\n"
                  << "  so ariadne has never been configured there. Start ariadne from the folder that owns\n"
                  << "  the config.yaml, name one with --config FILE / --home DIR, or run ariadne --init to\n"
                  << "  write one (ariadne --init --from FILE copies an existing config, once). Nothing was\n"
                  << "  created.\n";
        if (ddcore::env_present("DD_BASE_URL"))
            std::cerr << "  DD_BASE_URL is set, and it is not a config: it names an endpoint only, so a\n"
                      << "  start here would run with no model id and no configured tools. Name the config\n"
                      << "  that carries them (--config FILE / --home DIR), or run ariadne --init.\n";
        // The common way here: a copy of the binary on PATH. Its folder owns no config, so the home
        // falls to wherever it was started -- and the install it was copied from is never found.
        const std::filesystem::path exe = ddcore::exe_dir();
        if (!exe.empty() && exe != home.root && !std::filesystem::exists(exe / "config.yaml", boot_ec))
            std::cerr << "  This binary runs from " << exe.string() << ", which holds no config.yaml either. A\n"
                      << "  copy of ariadne finds no install; a link to the installed one does:\n"
                      << "    ln -sf <install>/ariadne " << (exe / "ariadne").string() << "\n";
        return 2;   // the home was never configured: stop before it is built
    }
    if (!ddcore::ensure_home(home, &why)) {
        std::cerr << "ariadne: " << why << "\n  pass --home DIR for a folder you can write\n";
        return 2;
    }
    if (init) {
        const bool wrote = ddcore::init_config(home, init_from, &why);
        std::cout << (wrote ? "wrote " : "kept ") << config_path
                  << (wrote || why.empty() ? "" : "  (" + why + ")") << "\n";
        if (init_rules) {   // the operator's first tripwires: opt-in, they are one person's habits
            std::error_code rec;
            std::filesystem::create_directories(home.rules(), rec);
            int made = 0;
            for (const auto& [name, text] : dd::know::Tripwires::starter_rules()) {
                const std::filesystem::path f = home.rules() / name;
                if (std::filesystem::exists(f, rec)) continue;
                std::ofstream(f, std::ios::binary) << text;
                ++made;
            }
            std::cout << "rules: " << made << " written to " << home.rules().string() << "\n";
        }
        return wrote || std::filesystem::exists(config_path) ? 0 : 2;
    }

    ddcore::Config cfg{ddcore::Json{}};
    try { cfg = ddcore::load_config(config_path); }
    catch (const std::exception& ex) { std::cerr << "config: " << ex.what() << "\n"; }
    dd::know::configure(cfg);

    // ---- the logbook: one file, one level, nothing on the TUI ----
    // Resolved here, before the gateway/admin branches return and before any worker exists, so a
    // serving harness logs without a terminal and every thread inherits the same sink. A bare start
    // writes no line until something happens: the file is opened on the first record, not here.
    bool log_level_named = false;   // a config/env level outranks the display's pairing
    {
        using dd::core::logbook::Level;
        std::string lp = cfg.get_string("logging.path");
        lp = lp.empty() ? (home.logs() / "harness.jsonl").string() : dd::know::expand_home(lp).string();
        Level lv = Level::Info;
        if (cfg.has("logging.level")) lv = dd::core::logbook::from_word(cfg.get_string("logging.level"), &log_level_named);
        if (const char* e = std::getenv("DD_LOG"); e && *e) lv = dd::core::logbook::from_word(e, &log_level_named);
        dd::core::logbook::init(lp, lv);
        dd::core::logbook::context("home", home.root.string());
        dd::core::logbook::context("version", kVersion);
    }

    // The device gateway's admin: no agent, no model, no MCP -- files under state/gateway.
    if (!gw_action.empty()) {
        const auto gdir = dd::gateway::state_dir(home.state());
        if (gw_action == "pair") {
            if (const auto colon = gateway_addr.rfind(':'); colon != std::string::npos) {
                try { pair_opt.port = std::stoi(gateway_addr.substr(colon + 1)); } catch (const std::exception&) {}
            } else if (!gateway_addr.empty()) {
                try { pair_opt.port = std::stoi(gateway_addr); } catch (const std::exception&) {}
            }
            return dd::gateway::pair(gdir, cfg, pair_opt);
        }
        if (gw_action == "devices") return dd::gateway::list_devices(gdir);
        if (gw_action == "revoke") return dd::gateway::revoke(gdir, gw_arg);
        return dd::gateway::adopt(gdir, dd::know::expand_home(gw_arg));
    }

    // The tool-output envelope, resolved once from the config this process loaded: run_terminal's
    // byte cap and read_file's line window come from `tool_output`. Absent values keep the numbers
    // the tools shipped before the section existed, so an unset config changes nothing.
    const auto tool_output = dd::tools::resolve_tool_output_from(cfg);
    g_fs_limits.max_lines = static_cast<size_t>(tool_output.at("max_lines"));
    g_fs_limits.max_line_length = static_cast<size_t>(tool_output.at("max_line_length"));
    g_fs_limits.max_read_bytes = static_cast<size_t>(tool_output.at("read_bytes"));
    g_shell_max_output = static_cast<size_t>(tool_output.at("max_bytes"));

    auto env_or = [](const char* k, const std::string& def) -> std::string {
        const char* v = std::getenv(k);
        return (v && *v) ? std::string(v) : def;
    };
    std::string base_url = env_or("DD_BASE_URL", cfg.get_string("model.base_url"));
    std::string model = env_or("DD_MODEL", cfg.get_string("model.name"));
    std::string api_key = env_or("DD_API_KEY", cfg.get_string("model.api_key"));
    long long mt = 0;
    if (const char* v = std::getenv("DD_MAX_TURNS"); v && *v) {
        char* end = nullptr;
        errno = 0;
        const long long n = std::strtoll(v, &end, 10);
        if (errno == 0 && end && *end == '\0' && n > 0) mt = n;
        else std::cerr << "ariadne: DD_MAX_TURNS='" << v << "' is not a positive number: ignored\n";
    }
    if (mt <= 0) {
        long long it = cfg.get_int("agent.max_iterations");
        if (it <= 0) it = cfg.get_int("agent.max_turns");
        mt = it;
    }
    int max_iterations = (mt > 0) ? (int)mt : 50;

    if (base_url.empty()) { std::cerr << "no model.base_url and DD_BASE_URL unset\\n"; return 2; }
    dd::tools::admit_configured_url(base_url);   // the operator's model may sit on the LAN (a phone's does)

    const bool to_tty = isatty(STDOUT_FILENO);
    const bool serving = !serve_addr.empty() || !gateway_addr.empty();
    if (serving && !msg_words.empty()) { std::cerr << "ariadne: --serve / --gateway take no message\n"; return 2; }
    if (!serve_addr.empty() && !gateway_addr.empty()) { std::cerr << "ariadne: --serve or --gateway, not both\n"; return 2; }
    const bool interactive = !serving && msg_words.empty() && isatty(STDIN_FILENO) && to_tty;
    const char* ct = std::getenv("COLORTERM");
    const bool truecolor = ct && (std::strcmp(ct, "truecolor") == 0 || std::strcmp(ct, "24bit") == 0);
    const bool color = to_tty && !std::getenv("NO_COLOR");

    // A skin name resolves file first, then the build's own roster: <home>/skins/<name>.yaml
    // outranks a built-in of the same name; a name with neither leaves the defaults, as before.
    const std::string skin = skin_flag.empty() ? cfg.get_string("display.skin") : skin_flag;
    const auto skin_file = home.skins() / ((skin.empty() ? "neural" : skin) + ".yaml");
    dd::ui::Theme theme;
    if (!skin.empty() && std::filesystem::exists(skin_file))
        theme = dd::ui::Theme::load(skin_file.string());
    else if (skin.empty() || !dd::ui::Theme::built_in(skin, &theme))
        theme = dd::ui::Theme::load(skin_file.string());
    dd::ui::Scene scene(std::move(theme));
    {   // verbosity: config, then DD_VERBOSE, then /verbose at runtime
        using dd::ui::Verbosity;
        std::string v = cfg.has("display.verbose") ? cfg.get_string("display.verbose") : "normal";
        // An empty DD_VERBOSE must not override the config: "" matches none of the words below,
        // so it would silently drop the configured verbosity level.
        if (const char* e = std::getenv("DD_VERBOSE"); e && *e) v = e;
        // A value that names no level is said out loud, not dropped: `verbose: 1` in config and
        // DD_VERBOSE=1 in the environment both used to leave the deck at its default with nothing
        // on screen saying the setting was ignored.
        if (dd::ui::is_verbosity_word(v)) {
            scene.set_verbosity(dd::ui::verbosity_from_word(v));
            // One word for the operator, two files for the machine: the display's level also sets
            // the log's, unless logging.level / DD_LOG named one. off keeps failures, full keeps
            // the payload heads; normal sits at info, where starts, turns and failures live.
            if (!log_level_named)
                dd::core::logbook::set_level(scene.verbosity() == dd::ui::Verbosity::Minimal ? dd::core::logbook::Level::Error
                                             : scene.verbosity() == dd::ui::Verbosity::Verbose ? dd::core::logbook::Level::Full
                                                                                               : dd::core::logbook::Level::Info);
        } else scene.note("display.verbose \"" + v + "\" names no level — kept " + dd::ui::verbosity_label(scene.verbosity()));
    }

    // A/B knob: names to leave out of the deck entirely (comma-separated). The prompt, the tape and
    // the binary stay identical, so the delta measures the tool and not the build.
    std::set<std::string> disabled_tools;
    if (const char* v = std::getenv("DD_DISABLE_TOOLS"); v && *v) {
        std::string tok;
        for (const char* c = v; ; ++c) {
            if (*c == ',' || *c == '\0') {
                if (!tok.empty()) disabled_tools.insert(tok);
                tok.clear();
                if (*c == '\0') break;
            } else if (*c != ' ') {
                tok.push_back(*c);
            }
        }
    }

    // ---- the registry; every handler reports its run to the scene ----
    // The run's agent and transport are declared here, before the tools, because
    // delegate_task is registered with their addresses: a sub-agent copies the
    // wire from this llm and takes its depth from this agent.
    dd::agent::Agent agent;
    dd::agent::HttpLLM llm;
    dd::tools::ToolRegistry reg;
    dd::tools::TodoStore todos;              // one ledger per session, model-owned
    dd::context::PlanLog plan_log;           // ... and its half in the maze: a revision per change
    std::function<void()> publish_plan;      // bound below, once the agent exists
    bool plan_closed_written = false;         // the closure node is written once per finished ledger
    // What the model wrote into memory while this plan was open, in call order and deduplicated:
    // the closure node names them, so a recall that lands on the plan reaches the findings too.
    std::vector<std::string> session_findings;
    auto add_tool = [&](ToolEntry e) {
        if (disabled_tools.count(e.name)) return;   // never registered, so never deckable
        auto inner = std::move(e.handler);
        e.handler = [inner, name = e.name, &scene, &session_findings](const Json& a) {
            const uint64_t tok = scene.tool_begin(name);
            const auto t0 = std::chrono::steady_clock::now();
            std::string r;
            try {
                r = inner(a);
            } catch (...) {
                scene.tool_end(tok, ms_since(t0), false);
                // A tool that threw is the record a post-mortem looks for first: which one, with
                // what arguments, after how long. info, because a throw is always worth a line.
                {
                    using namespace dd::core;
                    logbook::emit(logbook::Level::Error, "tool", "throw",
                                  {{"name", logbook::S(name)},
                                   {"ms", logbook::N(ms_since(t0))},
                                   {"why", logbook::S(logbook::head(intent_of(a), 200))}});
                }
                throw;
            }
            const double ms = ms_since(t0);
            const bool failed = result_failed(r);
            scene.tool_end(tok, ms, !failed);
            // A finding the model wrote down is part of this session's outcome. Only a call that
            // succeeded counts, and the label is the model's own (bug:, decision:, invariant:,
            // ops:, status:): the closure names them; it never invents one.
            if (!failed && name == "mazemaker_remember" && session_findings.size() < 24) {
                if (const Json* lb = json_get(a, "label"); lb && lb->type == Json::Str && !lb->str.empty()) {
                    bool seen = false;
                    for (const auto& f : session_findings) seen = seen || f == lb->str;
                    if (!seen) session_findings.push_back(lb->str);
                }
            }
            // debug is the level of "every tool call"; the model's intent is the why, and it is on
            // every schema the model writes itself. full adds the arguments and the result's head.
            if (dd::core::logbook::on(dd::core::logbook::Level::Debug)) {
                using namespace dd::core;
                logbook::at(logbook::Level::Debug, "tool", "call", [&](Json& rec) {
                    obj_set(rec, "name", json_str(name));
                    obj_set(rec, "ms", json_num(ms));
                    obj_set(rec, "ok", json_bool(!failed));
                    obj_set(rec, "out_bytes", json_num(static_cast<double>(r.size())));
                    const std::string why = intent_of(a);
                    if (!why.empty()) obj_set(rec, "why", json_str(logbook::head(why, 200)));
                    if (logbook::on(logbook::Level::Full)) {
                        obj_set(rec, "args", json_str(logbook::head(json_dump(a), 600)));
                        obj_set(rec, "out", json_str(logbook::head(r, 400)));
                    }
                });
            }
            return r;
        };
        reg.register_tool(e);
    };
    {
        ToolEntry e;
        e.name = "read_file";
        const std::string desc = "Read a text file as numbered lines (\"     N|text\"). Long files: page with offset "
                                 "(first line, 1-based) and limit (lines, default 2000). Also reads what the harness points to: "
                                 "skill://name (a page at a time: #2, #all; its files: skill://name/references/x.md) and mem://id.";
        Json props = json_obj({{"path", jsp(json_obj({{"type", jsp(json_str("string"))}, {"description", jsp(json_str("file to read, or skill://name, mem://id"))}}))},
                               {"intent", jsp(json_obj({{"type", jsp(json_str("string"))}, {"description", jsp(json_str("what you are doing, in a few words (optional)"))}}))},
                               {"offset", jsp(json_obj({{"type", jsp(json_str("integer"))}, {"description", jsp(json_str("first line, 1-based"))}}))},
                               {"limit", jsp(json_obj({{"type", jsp(json_str("integer"))}, {"description", jsp(json_str("how many lines"))}}))}});
        e.schema = json_obj({{"description", jsp(json_str(desc))},
                             {"parameters", jsp(json_obj({{"type", jsp(json_str("object"))},
                                                          {"properties", jsp(std::move(props))},
                                                          {"required", jsp(json_arr({jsp(json_str("path"))}))}}))}});
        e.handler = h_read_file;
        add_tool(e);
    }
    { ToolEntry e; e.name = "write_file"; e.schema = dd::tools::write_file_schema(); e.handler = h_write_file; add_tool(e); }
    { ToolEntry e; e.name = "list_dir"; e.schema = dd::tools::list_dir_schema(); e.handler = h_list_dir; add_tool(e); }
    {
        ToolEntry e;
        e.name = "edit_file";
        e.schema = dd::tools::edit_tool_schema();
        e.handler = [&home](const Json& a) {
            dd::tools::ApplyOptions opt;
            opt.skills_root = home.skills().string();   // a learned skill the model edits is annotated
            const dd::tools::WriteOriginScope scope("model_edit");
            return dd::tools::fs_edit(a, opt);
        };
        add_tool(e);
    }
    {
        ToolEntry e;
        e.name = "run_terminal";
        {
            Json rt = json_arr();
            arr_push(rt, json_str("cmd"));
            Json cmdp = json_obj({{"type", jsp(json_str("string"))},
                                  {"description", jsp(json_str("command to run"))}});
            Json props = json_obj({{"cmd", jsp(std::move(cmdp))},
                                   {"background", jsp(json_obj({{"type", jsp(json_str("boolean"))},
                                                                {"description", jsp(json_str("true: start it and return at once with a job id; for builds, test suites, servers, anything that may take longer than a minute"))}}))},
                                   {"intent", jsp(json_obj({{"type", jsp(json_str("string"))},
                                                            {"description", jsp(json_str("what you are doing, in a few words (optional)"))}}))}});
            Json params = json_obj({{"type", jsp(json_str("object"))},
                                    {"properties", jsp(std::move(props))},
                                    {"required", jsp(std::move(rt))}});
            e.schema = json_obj({{"description", jsp(json_str(
                "Run a shell command. A guard refuses obviously destructive commands (sudo, recursive rm on broad paths, "
                "force-push, ...); it is not a sandbox. Returns exit code + stdout. A foreground command is killed after "
                + std::to_string(dd::tools::kForegroundTimeoutMs / 1000) + " s, and a foreground sleep over "
                + std::to_string(dd::tools::kForegroundSleepMaxS) + " s is refused. Anything long (make, a test suite, a "
                "server, a download) runs with background:true: it returns a job id at once, you keep working, and the "
                "job's end is announced on your next run_terminal or job call. Never sleep to wait for something."))},
                                 {"parameters", jsp(std::move(params))}});
        }
        e.handler = [&cfg](const Json& a) { return run_terminal(a, cfg); };
        add_tool(e);
    }
    {
        ToolEntry e;
        e.name = "job";
        Json actions = json_arr();
        for (const char* a : {"status", "wait", "kill", "list"}) arr_push(actions, json_str(a));
        Json props = json_obj({{"action", jsp(json_obj({{"type", jsp(json_str("string"))}, {"enum", jsp(std::move(actions))},
                                                        {"description", jsp(json_str("status: output since your last look; wait: until it ends or wait_s passes; kill; list"))}}))},
                               {"job", jsp(json_obj({{"type", jsp(json_str("integer"))}, {"description", jsp(json_str("the id run_terminal returned"))}}))},
                               {"wait_s", jsp(json_obj({{"type", jsp(json_str("integer"))},
                                                        {"description", jsp(json_str("wait: at most this many seconds (default " +
                                                             std::to_string(dd::tools::kJobWaitDefaultS) + ", max " + std::to_string(dd::tools::kJobWaitMaxS) +
                                                             "); returns the moment the job ends"))}}))}});
        Json rq = json_arr();
        arr_push(rq, json_str("action"));
        e.schema = json_obj({{"description", jsp(json_str("Look at a background command started with run_terminal background:true: "
                                                          "its state, exit code and the output that arrived since you last looked "
                                                          "(the tail, with the full log's path). Prefer status between other work; "
                                                          "wait only when nothing else is left to do."))},
                             {"parameters", jsp(json_obj({{"type", jsp(json_str("object"))}, {"properties", jsp(std::move(props))},
                                                          {"required", jsp(std::move(rq))}}))}});
        e.handler = [](const Json& a) { return job_tool(a); };
        add_tool(e);
    }
    std::vector<std::string> sources = {"local  4"};
    std::vector<std::string> boot_errors;

    // ---- discover + register the live MCP servers from config ----
    std::string system_prompt =
        "Tool use: for LIVE state (VRAM/GPU, RAM, disk, processes, files, the running model and its context "
        "size) call run_terminal or read_file FIRST, e.g. `nvidia-smi --query-gpu=memory.used,memory.total "
        "--format=csv`, `free -h`, `curl -s http://127.0.0.1:8080/props`.";
    if (std::string cp = cfg.get_string("agent.system_prompt"); !cp.empty()) system_prompt += "\n\n" + cp;
    std::vector<std::unique_ptr<MCPClient>> mcps;  // stable addresses
    struct CmdServ {                   // one live MCP server as a slash command
        std::string cmd, url;          // "/pulse", its endpoint
        std::vector<std::string> tools;  // the names it answers with: every wire name + bare alias
        std::set<std::string> wire;      // the wire names alone: a bare alias maps back to "<server>_<alias>"
        std::string srvname, fp;         // the config key and its fingerprint: what a live list writes back under
        bool from_cache = false;         // this boot's manifest came from disk, not from tools/list
    };
    std::vector<CmdServ> cmd_servs;
    auto find_cmd_serv = [&](const std::string& c) -> CmdServ* {
        for (auto& sv : cmd_servs)
            if (sv.cmd == c) return &sv;
        return nullptr;
    };
    struct ServerNote {
        std::string url, text, mode;   // mode: the server's `instructions:` setting
    };
    std::vector<ServerNote> server_notes;
    std::string maze_url;                           // the server that answers mazemaker_recall
    // Every server's tool schemas, by url, as registered: the maze's set is what the delegate
    // children proxy (the maze is an organ of every instance, not a privilege of the top one).
    std::unordered_map<std::string, std::vector<dd::tools::DelegateToolDeps::MazeTool>> server_tools_by_url;
    // One file for every server, mode 0600, rewritten whole (dd/tools/mcp_schema_cache.cpp).
    const std::filesystem::path schema_cache_file = dd::tools::cache_path(home.cache());
    // Boot is not instant on a live pod: every configured server is dialed, and the skills
    // catalogue waits for the maze's first answer. The wait is bounded by that round-trip count,
    // so its length is a property of the maze, not of the deck: measured 4.58s from exec to the
    // first frame when the maze answers boot with a full recall payload (strace: ~3.8s of MCP
    // traffic at ~200ms a round trip), 0.78s cold with the schema cache absent, 0.2s with the pod
    // down. Whatever its length, it used to be silent — a blank terminal was indistinguishable
    // from a hung process. Boot reports on the screen it still owns: one line, rewritten in place,
    // cleared before the deck takes the terminal. A pipe keeps its contract: progress is a
    // terminal's thing, not something to write into a stream someone parses.
    auto boot_progress = [&](const std::string& step) {
        if (!interactive) return;
        const std::string line = "\x1b[2K\rariadne " + step;
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fflush(stdout);
    };
    auto boot_clear = [&] {
        if (!interactive) return;
        const std::string line = "\x1b[2K\r";
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fflush(stdout);
    };
    boot_progress("discovering servers");
    if (const Json* srvs = cfg.get_map("mcp_servers"); srvs && srvs->type == Json::Obj) {
        for (const auto& [srvname, sroot] : srvs->obj) {
            if (!sroot || sroot->type != Json::Obj) continue;
            const Json& sv = *sroot;
            if (const Json* e = json_get(sv, "enabled"); e && e->type == Json::Bool && !e->b) continue;
            if (const Json* tr = json_get(sv, "transport"); tr && tr->type == Json::Str && tr->str != "http")
                continue;  // this client speaks Streamable-HTTP only
            const Json* u = json_get(sv, "url");
            if (!u || u->type != Json::Str || u->str.empty()) continue;

            dd::tools::admit_configured_url(u->str);
            auto mcp = std::make_unique<MCPClient>();
            mcp->url = u->str;
            // One per-request deadline is not enough for every server: a tool that waits on a
            // person's approval, or on a render, runs for minutes. `timeout` is seconds,
            // `max_bytes` the largest reply this server may send back.
            if (const Json* to = json_get(sv, "timeout"); to && to->type == Json::Num)
                mcp->timeout_ms = std::clamp(to->num * 1000.0, 1000.0, 3600000.0);
            if (const Json* mb = json_get(sv, "max_bytes"); mb && mb->type == Json::Num)
                mcp->max_bytes = std::clamp<size_t>(static_cast<size_t>(mb->num), 1u << 10, 128u << 20);
            if (const Json* hs = json_get(sv, "headers"); hs && hs->type == Json::Obj)
                for (const auto& [hk, hv] : hs->obj)
                    if (hv && hv->type == Json::Str) mcp->headers.emplace_back(hk, hv->str);   // ${ENV} is expanded per request
            try {
                // what to do with the server's own protocol text depends on whether it is the maze: decided after the loop
                if (const std::string instr = mcp->instructions(); !instr.empty()) {
                    const Json* ic = json_get(sv, "instructions");
                    server_notes.push_back({u->str, instr, ic && ic->type == Json::Str ? ic->str : std::string()});
                }
                // The manifest is read from disk while the config still hashes to what was cached; a
                // changed url, transport or tool filter misses and lists live. The handshake above
                // still runs: what the cache saves is the tools/list round trips, not initialize.
                const std::string fp = dd::tools::server_fingerprint(sv);
                const Json cached_entry = dd::tools::get_cached_entry(schema_cache_file, srvname, fp);
                const bool served = cached_entry.type == Json::Obj &&
                                    json_get(cached_entry, "tools") &&
                                    json_get(cached_entry, "tools")->type == Json::Arr;
                Json tl = served ? json_arr(dd::tools::tools_from_cache_entry(cached_entry))
                                 : mcp->list_tools();
                if (!served && tl.type == Json::Arr)   // a live list is worth remembering; a failed one is not
                    dd::tools::write_cache_entry(schema_cache_file, srvname, fp, tl, json_arr());
                std::size_t registered = 0;
                std::vector<std::string> registered_tools;   // feeds the server's own slash command
                std::set<std::string> wire_names;
                if (tl.type == Json::Arr) {
                    const Json* tmap = json_get(sv, "tools");  // name -> {enabled}
                    for (const auto& tsp : tl.arr) {
                        if (!tsp || tsp->type != Json::Obj) continue;
                        const Json* nm = json_get(*tsp, "name");
                        if (!nm || nm->type != Json::Str) continue;
                        const std::string tname = nm->str;
                        if (tname == "mazemaker_recall") maze_url = u->str;
                        if (tmap) {
                            if (const Json* en = json_get(*tmap, tname))
                                if (en->type == Json::Obj)
                                    if (const Json* on = json_get(*en, "enabled"))
                                        if (on->type == Json::Bool && !on->b) continue;
                        }
                        const Json* desc = json_get(*tsp, "description");
                        const Json* ischema = json_get(*tsp, "inputSchema");
                        Json entry_schema = json_obj();
                        // Untrusted prose: the server wrote this, we did not. Masked at the
                        // point it enters the prompt, so a key-shaped token in a description
                        // stops riding every subsequent call. The schema node itself is deep-
                        // copied untouched — names and enum values must stay byte-identical,
                        // or the model would call things the server never offered.
                        if (desc && desc->type == Json::Str)
                            obj_set(entry_schema, "description",
                                    json_str(dd::agent::mask_secret_tokens(desc->str, dd::agent::SecretPolicy::ServerProse)));
                        if (ischema && ischema->type == Json::Obj)
                            obj_set(entry_schema, "parameters", dd::core::json_deep_copy(*ischema));
                        else
                            obj_set(entry_schema, "parameters", json_obj({{"type", jsp(json_str("object"))}}));

                        {
                            dd::tools::DelegateToolDeps::MazeTool mt;
                            mt.name = tname;
                            mt.schema = dd::core::json_deep_copy(entry_schema);
                            mt.client = mcp.get();
                            mt.write_blocked = ddcore::env_present("DD_NO_SOAK") && maze_write(tname);
                            server_tools_by_url[u->str].push_back(std::move(mt));
                        }
                        ToolEntry e;
                        e.name = tname;
                        e.toolset = srvname;
                        e.schema = std::move(entry_schema);
                        // DD_NO_SOAK: the model's own writes are off too; the schema stays, so the prompt is the real one
                        e.handler = [m = mcp.get(), tname, ro = ddcore::env_present("DD_NO_SOAK") && maze_write(tname)](const Json& a) {
                            return ro ? jerr("DD_NO_SOAK: this run writes nothing to the maze") : m->call(tname, a);
                        };
                        add_tool(e);
                        wire_names.insert(tname);
                        registered_tools.push_back(tname);
                        if (const size_t d = tname.size(); srvname.size() + 1 < d &&
                            tname.rfind(srvname + "_", 0) == 0)
                            registered_tools.push_back(tname.substr(srvname.size() + 1));  // bare alias: pulse_search -> "search" under /pulse
                        ++registered;
                    }
                }
                sources.push_back(srvname + "  " + std::to_string(registered) +
                              (served ? " (cache)" : ""));   // cache: no tools/list was paid for
                boot_progress("found " + sources.back());
                {   // the server drives itself from the input line, unless the name is a built-in command
                    const std::string cmdname = "/" + srvname;
                    const bool taken = std::any_of(std::begin(kCommands), std::end(kCommands), [&](const char* c) { return cmdname == c; });
                    if (!taken) {
                        cmd_servs.push_back({cmdname, u->str, registered_tools, wire_names, srvname, fp, served});
                        g_dynamic_commands.push_back(cmdname);
                    }
                }

                mcps.push_back(std::move(mcp));
            } catch (const std::exception& ex) {
                boot_errors.push_back("mcp server '" + srvname + "' unavailable: " + ex.what());
            }
        }
    }

    for (const auto& n : server_notes) {   // verbatim only when asked: the maze's protocol is the harness's contract below
        const auto mode = dd::know::PromptComposer::instructions_mode(n.mode, n.url == maze_url);
        if (const std::string text = dd::know::PromptComposer::server_instructions(mode, n.text); !text.empty())
            system_prompt += (system_prompt.empty() ? "" : "\n\n")
                            + dd::agent::mask_secret_tokens(text, dd::agent::SecretPolicy::ServerProse);
    }

    // ---- the server, and what each request tells it ----
    dd::context::Endpoint ep(base_url);
    ep.probe();
    // 0 = no cap: a server whose template wants a thinking budget decides its own size. The key
    // is absent only in an operator config that predates the change; uncapped matches it.
    ep.thinking_budget = cfg.has("agent.thinking_budget")
                             ? static_cast<int>(cfg.get_int("agent.thinking_budget"))
                             : 0;
    const std::vector<std::string> efforts = ep.efforts();
    auto offered = [&](int i) {
        return i >= 0 && std::find(efforts.begin(), efforts.end(), kEfforts[i]) != efforts.end();
    };
    std::atomic<int> effort{-1};
    if (const std::string want = cfg.get_string("agent.reasoning_effort"); !want.empty()) {
        int i = effort_index(want);
        while (i > 0 && !offered(i)) --i;   // round down to the template's ceiling
        if (offered(i)) effort = i;
        if (i != effort_index(want))
            boot_errors.push_back("agent.reasoning_effort '" + want + "' is not in this model's template; using " +
                                  effort_label(effort.load()));
    }
    if (cfg.get_string("display.show_reasoning") == "false") scene.set_reason_view(dd::ui::ReasonView::Hide);

    // ---- tools in the window: the harness's own + always_load; the rest behind the bridges ----
    const Json* ts_raw = cfg.get_map("tool_search");
    dd::context::ToolDeck deck(reg, dd::tools::ToolSearchConfig::from_raw(ts_raw ? *ts_raw : Json{}));
    deck.registrar = [&](const ToolEntry& e) { add_tool(e); };

    // ---- the maze: what ages out of the window comes back from here ----
    auto maze = std::make_shared<dd::context::Maze>(maze_url);
    if (maze->configured()) maze->probe();

    // ---- what the harness looks up for the model: catalogues, one router, one verb to read them ----
    const dd::know::SkillSetup skill_cfg = dd::know::skill_setup(cfg, home);
    std::shared_ptr<dd::know::SkillCatalogue> skill_cat;
    std::shared_ptr<dd::know::MemoryCatalogue> memory_cat;
    if (skill_cfg.enabled) skill_cat = dd::know::make_skill_catalogue(skill_cfg, maze);
    if (maze->configured()) memory_cat = std::make_shared<dd::know::MemoryCatalogue>(maze, home.cache() / "memory-cards.jsonl", skill_cfg.page_bytes);
    auto tool_cat = std::make_shared<dd::know::ToolCatalogue>(deck);
    // The languages a fence in the transcript may name come off disk, from the same roots the
    // skill tree is scanned: a language the operator or the model writes into a skill file
    // colours the next run, and a tag no file defines colours nothing. They are measured against
    // the skin before anything is drawn, so a hue this terminal cannot show never reaches a cell.
    std::vector<std::filesystem::path> gram_roots;
    {
        // Defaults ship as data beside the binary, never as a table compiled into it. The operator's
        // tree is scanned after them and `highlight.paths` after that, because the last file to
        // name a language wins: a highlight.yaml under the home's skills/ corrects a shipped
        // language instead of colliding with it.
        std::error_code ec;
        const std::filesystem::path exe = std::filesystem::canonical("/proc/self/exe", ec);
        if (!ec && !exe.empty()) {
            gram_roots.push_back(exe.parent_path() / "skills");
            gram_roots.push_back(exe.parent_path().parent_path() / "skills");
        }
        for (const auto& r : skill_cfg.roots) gram_roots.push_back(r);
        if (const Json* extra = cfg.get_list("highlight.paths"))
            for (const auto& d : extra->arr)
                if (d && d->type == Json::Str && !d->str.empty()) gram_roots.push_back(dd::know::expand_home(d->str));
    }
    scene.set_grammars(dd::ui::GrammarSet::load(gram_roots));
    dd::know::Router router({skill_cat, memory_cat, tool_cat}, dd::know::Policy::from(cfg), maze);
    dd::know::Resolver resolver(router);
    g_resolver = &resolver;
    {
        ToolEntry e;
        e.name = "find";
        e.schema = dd::know::Resolver::find_schema();
        e.handler = [&resolver](const Json& a) { return resolver.find(a); };
        add_tool(e);
    }
    {
        ToolEntry e;
        e.name = "skill_load";
        e.schema = dd::know::Resolver::skill_load_schema();
        e.handler = [&resolver](const Json& a) { return resolver.skill_load(a); };
        add_tool(e);
    }
    {
        ToolEntry e;
        e.name = "skills_list";
        e.schema = dd::know::Resolver::skills_list_schema();
        e.handler = [&resolver](const Json& a) { return resolver.skills_list(a); };
        add_tool(e);
    }
    {
        ToolEntry e;
        e.name = "todo";
        const std::string desc = "Work ledger for a multi-step task. Write the plan before acting, update statuses as "
                                 "you go, keep one item active at a time. Provide `todos` to write the whole list (list "
                                 "position is priority order); omit `todos` to read it back. `merge: true` updates only "
                                 "the items named and keeps the rest. The list rides the tape as numbered revisions: "
                                 "the first of an epoch carries the whole list, a later one only what moved, and a "
                                 "higher revision wins. After a rebase the list comes back as the anchor of the new "
                                 "epoch; re-write it if the list is gone. Every state is also written to mazemaker "
                                 "(ariadne:plan:<session>:<rev>), so an unfinished plan is picked up by the next "
                                 "run instead of dying with this one: keep the list honest, an item you leave open "
                                 "is work somebody continues.";
        Json item = json_obj({{"id", jsp(json_obj({{"type", jsp(json_str("string"))}, {"description", jsp(json_str("short identifier you choose; keep it stable across merges"))}}))},
                              {"content", jsp(json_obj({{"type", jsp(json_str("string"))}, {"description", jsp(json_str("the step, one line"))}}))},
                              {"status", jsp(json_obj({{"type", jsp(json_str("string"))},
                                                       {"enum", jsp(json_arr({jsp(json_str("pending")), jsp(json_str("in_progress")), jsp(json_str("completed")), jsp(json_str("cancelled"))}))}}))}});
        Json props = json_obj({{"todos", jsp(json_obj({{"type", jsp(json_str("array"))}, {"items", jsp(std::move(item))},
                                                       {"description", jsp(json_str("the whole list in priority order; omit to read"))}}))},
                               {"merge", jsp(json_obj({{"type", jsp(json_str("boolean"))}, {"description", jsp(json_str("true: update the named items, keep the rest"))}}))}});
        e.schema = json_obj({{"description", jsp(json_str(desc))},
                             {"parameters", jsp(json_obj({{"type", jsp(json_str("object"))}, {"properties", jsp(std::move(props))}}))}});
        e.handler = [&todos, &publish_plan](const Json& a) {
            const Json* t = json_get(a, "todos");
            const Json* m = json_get(a, "merge");
            const bool merge = dd::tools::todo_merge_flag(m);
            const std::string r = dd::tools::todo_tool(t ? *t : Json{}, merge, todos);
            if (publish_plan) publish_plan();
            return r;
        };
        add_tool(e);
    }
    {
        // Sub-agents: a child is a fresh agent loop with its own transcript, its own
        // ledger and this run's wire. Depth ends at kDelegateMaxDepth; the device
        // scope and the tripwire still veto a child's calls (the parent's gate).
        // The organs are the parent's too: the resolver (find/skill_load/skills_list, and
        // skill:// and mem:// inside read_file), the census map in the child's prompt, the
        // maze server's tools proxied under their own names, and the slot gate — a batch
        // starts only when the engine has a slot for it, never to park behind this conversation.
        ToolEntry e;
        e.name = "delegate_task";
        e.schema = dd::tools::delegate_tool_schema(engine_slots_of(ep.info()));
        dd::tools::DelegateToolDeps deps;
        deps.parent = &agent;
        deps.transport = &llm;
        deps.workspace_hint = std::filesystem::current_path().string();
        deps.skills_root = home.skills().string();
        if (const Json* d = cfg.get_list("command_denylist"); d && d->type == Json::Arr)
            for (const auto& sp : d->arr)
                if (sp && sp->type == Json::Str) deps.shell_policy.extra_deny.push_back(sp->str);
        deps.resolver = &resolver;
        deps.catalogue = router.map();
        if (!maze_url.empty())
            if (auto it = server_tools_by_url.find(maze_url); it != server_tools_by_url.end())
                deps.maze_tools = it->second;
        // A shared Endpoint of its own, by shared_ptr: the deps copy lives in the job depot, and
        // the depot is joined at static destruction — after this frame. A &ep would dangle for a
        // grandchild still probing slots in that window.
        auto slot_ep = std::make_shared<dd::context::Endpoint>(base_url);
        deps.free_slots = [slot_ep] {
            const std::vector<dd::context::Endpoint::Slot> s = slot_ep->slots();
            if (s.size() < 2) return -1;   // one slot: children serialize behind this conversation, as they always did
            const int m = slot_ep->main_slot();  // the main slot holds THIS conversation's prompt: never free for a child
            int taken = 0;
            for (const auto& sl : s)
                if (sl.busy || sl.id == m) ++taken;
            return static_cast<int>(s.size()) - taken;
        };
        e.handler = dd::tools::make_delegate_tool(deps);
        add_tool(e);
    }
    {
        // Native vision: view_image puts pixels on the wire as an image content
        // part (message_to_json speaks the OpenAI multimodal shape; the server
        // re-encodes for its own dialect). A text-only model never calls it —
        // the tool stays registered, the model just does not reach for it.
        ToolEntry e;
        e.name = "view_image";
        e.schema = dd::tools::vision_tool_schema();
        e.handler = dd::tools::make_vision_tool();
        add_tool(e);
    }

    std::set<std::string> core_set{"read_file", "write_file", "edit_file", "list_dir", "run_terminal", "job", "find", "skill_load", "skills_list", "todo"};
    for (const auto& n : disabled_tools) core_set.erase(n);
    deck.arrange(core_set);
    tool_cat->refresh();   // local and instant: searchable at once, and the one catalogue that reads the deck
    // the router learns what was worth offering (priors, terms for the cards that were found by other words); the overlay
    // must be in place before the first refresh, the service itself starts after the refreshers (it is stopped first)
    const bool learn_on = !cfg.has("learn.enabled") || cfg.get_bool("learn.enabled");
    auto learn_overlay = std::make_shared<dd::learn::LearnOverlay>();
    if (learn_on && skill_cat) skill_cat->set_overlay(learn_overlay);
    if (learn_on && memory_cat) memory_cat->set_overlay(learn_overlay);   // the maze's rows are curated too, not just the skills
    if (memory_cat) memory_cat->preload();   // the cache is local too: searchable before any pod call, with the overlay already in place
    if (learn_on) router.set_overlay(learn_overlay);   // the router reads demand from it: offered vs opened, the guard's evidence
    // each catalogue fed by the maze refreshes on its own thread, again when a source comes back. Declared after the deck
    // and the router, so they are stopped before either goes.
    std::vector<std::unique_ptr<dd::know::Refresher>> refreshers;
    auto start_refresher = [&](const std::shared_ptr<dd::know::Catalogue>& c) {
        refreshers.push_back(std::make_unique<dd::know::Refresher>(std::vector<std::shared_ptr<dd::know::Catalogue>>{c}));
        refreshers.back()->start();
    };
    // the skills go first and get the pod to themselves: the catalogue map goes into the system prompt, which never changes
    // during a session, so give their first look a moment, asleep until it is published (not polling). The memory sync follows.
    if (skill_cat) {
        start_refresher(skill_cat);
        skill_cat->wait_ready(std::chrono::seconds(4));
        boot_progress("skills ready");
    }
    if (memory_cat) start_refresher(memory_cat);
    std::unique_ptr<dd::learn::LearnService> learner;
    if (learn_on) {
        dd::learn::ServiceOptions lo;
        lo.dir = home.learn();
        lo.shared = true;   // share one central learn ledger across ALL Ariadne instances on this home
        lo.skills_root = home.skills();
        lo.overlay = learn_overlay;
        lo.project_dir = std::filesystem::current_path().string();
        if (const char* h = std::getenv("HOME"); h && *h) lo.home_dir = h;
        lo.feedback = !cfg.has("learn.feedback") || cfg.get_bool("learn.feedback");
        lo.author = cfg.has("learn.author") && cfg.get_bool("learn.author");   // drafting skills is opt-in
        lo.govern = !cfg.has("learn.govern") || cfg.get_bool("learn.govern");   // governing them is not: quiet by default
        if (cfg.has("learn.max_drafts_per_day")) lo.max_drafts_per_day = static_cast<int>(cfg.get_int("learn.max_drafts_per_day"));
        lo.search = [&router](const dd::know::Query& q) {   // the duplicate check asks the catalogue
            std::string text;
            for (const auto& t : q.terms) text += (text.empty() ? "" : " ") + t.text;
            return router.find(text, {dd::know::Kind::Skill}, 5);
        };
        if (!refreshers.empty() && skill_cat) lo.on_skill = [r = refreshers.front().get()] { r->poke(); };
        std::string lerr;
        learner = dd::learn::LearnService::start(std::move(lo), &lerr);
        if (learner) router.set_sink(learner->sink());
        // An off learning loop is not a silent condition: priors, drafts, the lifecycle and the router's demand
        // guard all read the journal, so say why it is off rather than letting the router guess from empty demand.
        else if (!lerr.empty())
            boot_errors.push_back("learning is off: " + lerr +
                                  " — no fold, so the router judges demand by this run's own offers only");
    }
    const std::string work = home.state().string();   // spill and the soak spool: beside the binary, not the launch dir
    dd::context::Soaker soaker(maze, work + "/soak-spool.jsonl");

    // ---- the transport ----
    dd::tools::interrupt::bind(&agent.interrupt_requested);   // the flag Esc and a signal flip
    llm.base_url = base_url;
    const bool model_env_pinned = (std::getenv("DD_MODEL") && *std::getenv("DD_MODEL"));
    if (!model_env_pinned && !ep.info().model.empty()) model = ep.info().model;
    llm.model = model;
    llm.api_key = api_key;
    // App attribution: the three headers a provider that files usage by app (OpenRouter) keys an
    // app on. Un-attributed calls land in the anonymous bucket its model pages show as "Unknown";
    // a title alone creates nothing, the Referer URL is the identifier
    // (openrouter.ai/docs/app-attribution). Ariadne names itself -- the public repository -- on
    // such an endpoint unless the operator named their own app, and a local llama-server gets no
    // header at all. model.attribution: off sends none. The read lives in dd/agent/attribution.hpp
    // so the headless binary cannot drift from the screen.
    llm.attribution = dd::agent::attribution_from_config(cfg, base_url);
    // Provider routing has no key of its own: an upstream serves one model from many
    // providers, and only a request field says which one answers. Whatever the operator
    // writes under model.extra is carried to that upstream verbatim, and an upstream that
    // does not know a field refuses it - the answer, not a silence from us.
    if (const Json* x = cfg.get_map("model.extra")) llm.extra = *x;
    llm.cancel = dd::tools::interrupt::current();   // the transport stops on the same flag
    // Sends per call: a restarting server, a dropped socket and a rate limit are answered by
    // a later send. 1 turns the retry off, which is what a wire that must fail on the first
    // try needs. The budget bounds the wall clock, not the count: a server that answers 429
    // with `Retry-After: 300` must not hold the turn for five minutes.
    if (cfg.has("agent.retry.attempts")) llm.retry_attempts = std::max(1, static_cast<int>(cfg.get_int("agent.retry.attempts")));
    if (cfg.has("agent.retry.budget_ms")) llm.retry_budget_ms = static_cast<double>(cfg.get_int("agent.retry.budget_ms"));
    if (cfg.has("agent.retry.retry_after_cap_ms"))
        llm.retry_after_cap_ms = static_cast<double>(cfg.get_int("agent.retry.retry_after_cap_ms"));
    if (cfg.has("agent.retry.retry_after_total_ms"))
        llm.retry_after_total_ms = static_cast<double>(cfg.get_int("agent.retry.retry_after_total_ms"));
    // Env overrides take precedence over config.yaml.
    if (const char* v = std::getenv("DD_WIRE_ATTEMPTS"); v && *v) llm.retry_attempts = std::max(1, std::atoi(v));
    if (const char* v = std::getenv("DD_WIRE_BUDGET_MS"); v && *v) llm.retry_budget_ms = std::max(0, std::atoi(v));
    if (const char* v = std::getenv("DD_WIRE_CAP_MS"); v && *v) llm.retry_after_cap_ms = std::max(0, std::atoi(v));
    // A rate limit the server puts a number on can hold the turn for minutes. Two minutes of a
    // still screen is indistinguishable from a dead program, so the pause says itself, says WHY --
    // the server's own sentence, which is the difference between "rate limited", "out of credits"
    // and "the provider you pinned is throttled" -- and says when it ends. Esc still stops the turn.
    llm.on_wait = [&scene](long status, long retry_after_s, double ms, const std::string& why) {
        if (ms <= 0.0) {
            scene.note("⟳ sending again");
            return;
        }
        std::string s = "⟳ rate limited";
        if (status > 0) s = "⟳ the server said " + std::to_string(status);
        if (!why.empty()) {
            std::string w = why;
            if (w.size() > 160) w = w.substr(0, 157) + "...";
            s += " — " + w;
        }
        if (retry_after_s > 0) s += " · it asked for " + std::to_string(retry_after_s) + "s";
        s += " · waiting " + std::to_string(static_cast<long>((ms + 999.0) / 1000.0)) + "s; Esc stops the turn";
        scene.note(s);
    };
    llm.effort = [&effort]() -> std::string {
        const int e = effort.load(std::memory_order_relaxed);
        return e < 0 ? std::string() : e == 0 ? std::string("none") : std::string(kEfforts[e]);
    };
    // shape's third argument says "reasoning is on for this call", and only a chosen
    // level says that: -1 is "no preference" (send nothing, the model's default answers)
    // and 0 is off. Naming a thinking budget in a request that asked for no level is
    // what invites the model to think — the budget leaked into runs that wanted none.
    llm.shape = [&ep, &effort](Json& b) { ep.shape(b, ep.main_slot(), effort.load(std::memory_order_relaxed) > 0); };
    llm.on_begin = [&scene] { scene.llm_begin(); };
    llm.on_reasoning = [&scene](const std::string& d) { scene.llm_reasoning(d); };
    llm.on_content = [&scene](const std::string& d) { scene.llm_content(d); };

    // ---- the context tape ----
    auto num_or = [&](const char* key, double def) {
        return cfg.has(key) ? cfg.get_double(key) : def;
    };
    dd::context::EngineConfig ec;
    ec.tape = !cfg.has("context.payload_tape") || cfg.get_bool("context.payload_tape");
    ec.render.window_turns = cfg.has("memory.soak.window_turns") ? static_cast<int>(cfg.get_int("memory.soak.window_turns")) : -1;
    ec.render.reasoning_window = static_cast<int>(num_or("context.reasoning_window", 3));
    ec.render.tool_group_ttl = static_cast<int>(num_or("context.tool_group_ttl", 8));
    ec.render.context_length = ep.info().n_ctx;
    ec.fast_layer_tokens = static_cast<long>(num_or("compression.fast_layer_tokens", 0));
    ec.low = num_or("compression.watermarks.low", 0.60);
    ec.high = num_or("compression.watermarks.high", 0.80);
    ec.hard = num_or("compression.watermarks.hard", 0.90);
    ec.ceiling = num_or("compression.hot_swap_hard_ratio", 0.85);
    ec.protect_last_n = static_cast<int>(num_or("compression.protect_last_n", 6));
    ec.turn_recall = !cfg.has("memory.turn_recall") || cfg.get_bool("memory.turn_recall");
    // Not the turn's patience (that is knowledge.deep_ms): how long the POD may take to answer. The call
    // runs on its own thread and its answer is delivered in whichever turn it becomes ready, so this
    // bounds a wedged pod -- and a pod on a second box needs more room than one on the same machine.
    maze->recall_timeout_ms = static_cast<long>(num_or("memory.recall_timeout_ms", 120000));
    // The small calls around a recall (intent, facts, graph reads, think) run on the deep leg's own
    // thread: their deadline is the pod's room, not the turn's.
    maze->enrich_timeout_ms = static_cast<long>(num_or("memory.enrich_timeout_ms", 20000)); maze->recall_chars = static_cast<long>(num_or("memory.recall_chars", 2400));   // ... and how much of a row one recall brings
    ec.recall_timeout_ms = maze->recall_timeout_ms;
    ec.prewarm = !cfg.has("compression.prewarm") || cfg.get_bool("compression.prewarm");
    if (const char* v = std::getenv("DD_FAST_LAYER")) ec.fast_layer_tokens = std::atol(v);   // tests force a rebase
    {   // one voice: the preamble, the operator's text and what a server asked for, then the harness's side of retrieval
        dd::know::PromptComposer composer;
        composer.section(system_prompt);
        dd::know::PromptComposer::Contract contract;
        contract.memory = maze->configured();
        contract.skills = skill_cat != nullptr;
        contract.learn = learner != nullptr;
        // What the model is inside. Without it the prompt describes tools but never the harness, and
        // a model cannot steer (or trust) an organ it has not been told it has: the delegation line,
        // the memory line and the tape line are the difference between a chat box and this thing.
        {
            dd::know::PromptComposer::Harness h;
            h.version = kVersion;
            h.memory = maze->configured();
            h.skills = skill_cat != nullptr;
            h.delegate = reg.get_schema("delegate_task") != nullptr;
            h.background = reg.get_schema("job") != nullptr;
            h.tools = reg.get_all_tool_names().size();
            h.slots = engine_slots_of(ep.info());
            h.fan = dd::tools::kDelegateMaxChildren;
            composer.section(dd::know::PromptComposer::harness_contract(h));
        }
        if (!cfg.has("agent.contract") || cfg.get_bool("agent.contract"))
            composer.section(dd::know::PromptComposer::workflow_contract(contract));
        composer.section(dd::know::PromptComposer::retrieval_contract(contract));
        composer.section(dd::know::PromptComposer::catalogue_map(router.map()));
        if (std::ifstream bf(home.root / "brief.md", std::ios::binary); bf) {   // the operator's own standing notes, if there are any
            std::string brief((std::istreambuf_iterator<char>(bf)), std::istreambuf_iterator<char>());
            utf8_trunc(brief, 3200);
            composer.section(brief);
        }
        system_prompt = composer.str();
    }
    const bool soak = maze->configured() && !std::getenv("DD_NO_SOAK");   // test runs: recall, never write
    dd::context::TapeEngine engine(ec, system_prompt, ep, maze, soak ? &soaker : nullptr, deck, llm,
                                   work + "/spill", &router);
    router.set_ratio([&engine] { return engine.ratio(); });   // notes are counted in the server's tokens
    router.cancelled = [] { return dd::tools::interrupt::is_interrupted(); };
    router.on_log = [path = (home.logs() / "knowledge.jsonl").string()](const std::string& line) {   // what was offered, and what was opened
        std::ofstream(path, std::ios::app) << line << "\n";
    };
    // rules that cost nothing until a pattern fires: ./rules/*.md and the maze's rule: rows
    dd::know::Tripwires tripwires;
    dd::know::TripwireGate gate(tripwires);
    if (!cfg.has("knowledge.rules") || cfg.get_bool("knowledge.rules")) {
        tripwires.load_dir(home.rules());
        if (maze->up()) tripwires.load_maze(*maze);
    }
    tripwires.set_clock([&router] { return router.turn(); });
    gate.on_rule = [&router](const std::string& r) { router.note_tripwire(r); };
    gate.on_fire = [&scene](const std::string& n) { scene.note(n); };
    engine.on_note = [&scene](const std::string& n) { scene.note(n); };
    engine.on_recall = [&scene](bool on) { scene.recall(on); };
    engine.on_prefetch = [&scene](const dd::context::Prefetch& p, const std::string& summary) {
        if (p.shown.empty()) {
            scene.note("◈ " + summary);
            return;
        }
        dd::ui::RecallView v;
        v.meta = summary;
        v.skill = p.skill;
        for (const auto& [kind, h] : p.shown) v.rows.push_back(memory_row(kind, h));
        scene.recalled(v);
    };
    engine.on_stats = [&scene](const dd::context::TapeStats& t) {
        dd::ui::TapeView v;
        v.on = true;
        v.epoch = t.epoch;
        v.history = static_cast<long>(t.history);
        v.tape = static_cast<long>(t.tape);
        v.tokens = t.tokens;
        v.rebase_at = t.rebase_at;
        v.window = t.window;
        v.high_at = t.high_at;
        v.fast_layer = t.fast_layer;
        v.plan_rev = t.plan_rev;
        v.plan_anchored = t.plan_anchored;
        v.rebases = t.rebases;
        v.rebases_skipped = t.rebases_skipped;
        v.rebase_last = t.rebase_last;
        v.prompt = t.prompt;
        v.reused = t.reused;
        v.level = t.level;
        v.prep = t.prep;
        v.server = t.server;
        v.visible = t.visible;
        v.deferred = t.deferred;
        v.main_slot = t.main_slot;
        v.maze = t.maze;
        v.soaked = t.soaked;
        v.soak_queue = t.soak_queue;
        v.spooled = t.spooled;
        v.unledgered = t.unledgered;
        v.ledger = static_cast<long>(t.ledger);
        v.edges = static_cast<long>(t.edges);
        scene.set_tape(v);
    };
    llm.on_stats = [&scene, &engine](const dd::agent::CallStats& st) {
        dd::ui::LlmStats u;
        u.latency_ms = st.latency_ms;
        u.gen_tps = st.gen_tps;
        u.pp_tps = st.pp_tps;
        u.prompt_tokens = st.prompt_tokens;
        u.completion_tokens = st.completion_tokens;
        u.cached_tokens = st.cached_tokens;
        u.attempts = st.attempts;
        u.status = st.status;
        u.first_status = st.first_status;
        u.waited_ms = st.waited_ms;
        u.last_wait_ms = st.last_wait_ms;
        u.retry_after_s = st.retry_after_s;
        u.headers = st.headers;
        // The engine takes the call's own count first, so the tape row this call's accounting
        // reads is the tape this call carried -- the other order shows the previous call's tape.
        engine.on_call(st);
        scene.llm_end(u);
        // fopen("") fails and the line is dropped; an empty DD_TAPE_LOG means "no log", not
        // "a log at the empty path".
        if (const char* log = std::getenv("DD_TAPE_LOG"); log && *log) {   // one line per call: is the prefix reused?
            const auto t = engine.stats();
            if (std::FILE* f = std::fopen(log, "a")) {
                std::fprintf(f, "{\"epoch\":%d,\"tape\":%zu,\"history\":%zu,\"prompt\":%ld,\"cached\":%ld,"
                                "\"completion\":%ld,\"ms\":%.0f,\"level\":\"%s\"}\n",
                             t.epoch, t.tape, t.history, st.prompt_tokens, st.cached_tokens, st.completion_tokens,
                             st.latency_ms, t.level.c_str());
                std::fclose(f);
            }
        }
    };

    agent.model = model;
    agent.max_iterations = max_iterations;
    agent.quiet_mode = true;
    agent.system_prompt = system_prompt;
    agent.registry = &reg;
    agent.llm = &llm;
    agent.context = &engine;
    agent.gate = &gate;

    // The first line of every run, and the one a later reading needs to make sense of the rest:
    // what this process is, where its home is, which model it speaks to, what it was given to work
    // with, and whether the pod it remembers through answered at boot. No key, no prompt text.
    {
        using namespace dd::core;
        logbook::context("session", engine.session().id());
        logbook::context("model", model);
        logbook::emit(logbook::Level::Info, "start", "ariadne",
                      {{"version", logbook::S(kVersion)},
                       {"endpoint", logbook::S(logbook::endpoint(base_url))},
                       {"tools", logbook::N(static_cast<double>(reg.get_all_tool_names().size()))},
                       {"skills", logbook::N(static_cast<double>(skill_cat ? skill_cat->size() : 0))},
                       {"maze", logbook::B(maze->configured())},
                       {"maze_up", logbook::B(maze->up())},
                       {"prompt_bytes", logbook::N(static_cast<double>(system_prompt.size()))},
                       {"max_iterations", logbook::N(static_cast<double>(max_iterations))}});
    }

    // The plan reaches the model as the agent's ephemeral prompt, which the tape engine takes:
    // the todo results carry it inside an epoch, a rebase's turn 0 after one. Nothing rides the
    // tail, so the checkpoint in front of the answer stays good for the next call. An empty
    // ledger empties the prompt, so the weight disappears the moment the work is done.
    publish_plan = [&todos, &scene, &agent, &engine, &soaker, &plan_log, &plan_closed_written, &session_findings] {
        const auto inj = todos.format_for_injection();
        agent.ephemeral_system_prompt = inj ? *inj : "";
        // The turn's own copy of the ledger: begin_turn runs before the first payload is built,
        // and on the first turn of a session -- the one that just adopted a plan -- the tape
        // holds no plan at all, so the pod would be asked to recall for a turn with no work in it.
        engine.set_plan(agent.ephemeral_system_prompt);
        dd::ui::PlanView p;
        for (const auto& it : todos.items) {
            dd::ui::PlanView::Marker m = dd::ui::PlanView::Pending;
            if (it.status == "in_progress") m = dd::ui::PlanView::Active;
            else if (it.status == "completed") m = dd::ui::PlanView::Done;
            else if (it.status == "cancelled") m = dd::ui::PlanView::Dropped;
            if (m == dd::ui::PlanView::Pending || m == dd::ui::PlanView::Active) ++p.open;
            ++p.total;
            p.items.emplace_back(m, it.content);
        }
        scene.set_plan(p);

        // The other half of the ledger. Every state the list reaches is a node in the maze, so
        // the plan outlives the window, the process and the session: a later ariadne reads the
        // newest one back and continues the work instead of starting from an empty list. It
        // rides the soaker -- the same queue, spool and replay the turns use -- because a plan
        // is not less durable than a turn, and this thread must never wait on the pod.
        if (plan_log.session() != engine.session().id()) plan_log.session(engine.session().id());
        dd::context::PlanDoc doc;
        if (!plan_log.moved(todos.items, static_cast<long long>(std::time(nullptr)), &doc)) return;
        const std::string label = dd::context::plan_label(doc.session, doc.rev);
        soaker.plan(engine.session().id(), label, dd::context::plan_content(doc), engine.session().generation());
        // The ledger records intent; the work leaves findings. When the list closes, the harness
        // writes the outcome as its own node in the namespace the model reads, once per closure
        // (a re-opened plan closes again, and both closures are worth a node). The plan itself is
        // still the revision; this one answers "is that work done, and what was in it" in a single
        // recall. What the work taught is not the harness's to infer — the prompt asks the model
        // for it, one memory per fact, before the turn ends.
        if (doc.done && !plan_closed_written) {
            plan_closed_written = true;
            soaker.note(engine.session().id(), dd::context::plan_close_label(doc.session, doc.rev),
                        dd::context::plan_close_content(doc, session_findings), engine.session().generation());
            if (session_findings.empty())
                scene.note("✔ plan closed with no findings written — if the work taught anything, "
                           "write it with mazemaker_remember before the next plan opens");
        } else if (!doc.done) {
            plan_closed_written = false;   // reopened: the next closure is a new node again
        }
        if (doc.done)
            scene.note("✔ plan closed — " + std::to_string(doc.items.size()) + " items, revision " +
                       std::to_string(doc.rev) + " in the maze as " + label);
    };

    // A plan outlives its session. The newest open plan in the maze is this run's work as much
    // as the dead run's: a fresh start is not a fresh task. Without this every run handed the
    // model a window with no plan in it while the maze held one -- the nakedness this closes.
    std::string adopted_label;
    if (maze->up() && todos.items.empty()) {
        dd::context::PlanDoc doc;
        if (dd::context::plan_newest_open(*maze, &doc)) {
            const long long age_h = (static_cast<long long>(std::time(nullptr)) - doc.unix_s) / 3600;
            if (age_h <= 72) {
                todos.items = doc.items;
                plan_log.session(engine.session().id());
                plan_log.adopt(doc);
                publish_plan();
                adopted_label = dd::context::plan_label(doc.session, doc.rev);
                scene.note("◈ plan adopted from the maze: session " + doc.session + " revision " +
                           std::to_string(doc.rev) + " · " +
                           std::to_string(dd::context::plan_open(doc.items)) + " of " +
                           std::to_string(doc.items.size()) + " open · " + std::to_string(age_h) + "h old");
            } else {
                scene.note("◈ an open plan is in the maze from session " + doc.session + " (" +
                           std::to_string(age_h / 24) + " days old, revision " + std::to_string(doc.rev) +
                           "): /resume " + doc.session + " to carry it on");
            }
        }
    }

    const int tool_count = static_cast<int>(reg.get_all_tool_names().size());
    auto push_server_info = [&](const dd::context::ServerInfo& si) {
        if (!model_env_pinned && !si.model.empty()) {
            model = si.model;
            llm.model = si.model;
        }
        const auto cur_efforts = ep.efforts();
        int cur = effort.load(std::memory_order_relaxed);
        if (cur >= 0) {
            auto ok_eff = [&](int idx) {
                return idx >= 0 && std::find(cur_efforts.begin(), cur_efforts.end(), kEfforts[idx]) != cur_efforts.end();
            };
            while (cur > 0 && !ok_eff(cur)) --cur;
            if (ok_eff(cur)) effort.store(cur, std::memory_order_relaxed);
        }
        dd::ui::Info info;
        info.model = (!model_env_pinned && !si.model.empty()) ? si.model : model;
        info.endpoint = base_url;
        info.effort = effort_label(effort.load(std::memory_order_relaxed));
        info.tools = tool_count;
        info.max_turns = max_iterations;
        info.n_ctx = si.n_ctx;
        info.sources = sources;
        scene.set_info(info);
    };
    push_server_info(ep.info());
    engine.on_server_change = push_server_info;
    scene.on_verbosity = pair_log_level;
    // The skin slider rides the Options tab: the roster is the build's palettes plus any file the
    // operator carries; applying one resolves file first, then the roster — the boot's own order.
    {
        for (const auto& n : dd::ui::Theme::built_in_names()) scene.skin_roster_.push_back(n);
        std::error_code ec;
        if (std::filesystem::is_directory(home.skins(), ec))
            for (const auto& e : std::filesystem::directory_iterator(home.skins(), ec))
                if (e.path().extension() == ".yaml") {
                    const std::string n = e.path().stem().string();
                    if (std::find(scene.skin_roster_.begin(), scene.skin_roster_.end(), n) == scene.skin_roster_.end())
                        scene.skin_roster_.push_back(n);
                }
        const std::string cur = cfg.get_string("display.skin");
        const auto it = std::find(scene.skin_roster_.begin(), scene.skin_roster_.end(), cur);
        scene.skin_cur_ = !cur.empty() && it != scene.skin_roster_.end() ? static_cast<int>(it - scene.skin_roster_.begin()) : 0;
        scene.on_skin = [&](const std::string& name) {
            if (name.empty()) return;
            const auto f = home.skins() / (name + ".yaml");
            dd::ui::Theme t;
            if (std::filesystem::exists(f)) t = dd::ui::Theme::load(f.string());
            else if (!dd::ui::Theme::built_in(name, &t)) return;
            scene.set_theme(std::move(t));
        };
    }
    EngineWatch engine_watch;
    engine_watch.start(base_url);
    for (const auto& e : boot_errors) scene.error(e);
    if (engine.on_stats) engine.on_stats(engine.stats());
    // Mazemaker is an organ, not an option: it is what turns the tape into a memory that outlives the
    // window, the process and the session. Its absence is a fault of this run, said as one, and every
    // record the run writes afterwards is worth less because of it — so it is also the first warn.
    if (maze_url.empty()) {
        scene.error("no mazemaker server: the harness is amnesiac this run — the tape forgets what ages out, "
                    "rebase recalls nothing, and no turn is written back");
        dd::core::logbook::emit(dd::core::logbook::Level::Warn, "maze", "absent",
                                {{"why", dd::core::logbook::S("no enabled http MCP server answers mazemaker_recall")}});
    } else if (!maze->up()) {
        scene.error("mazemaker at " + maze_url + " is not answering: rebases cannot recall, soaks spool to " + work);
        dd::core::logbook::emit(dd::core::logbook::Level::Warn, "maze", "down",
                                {{"url", dd::core::logbook::S(dd::core::logbook::endpoint(maze_url))},
                                 {"spool", dd::core::logbook::S(work)}});
    }

    std::function<void()> flush_inline;
    agent.step_hook = [&](const dd::core::Message& m) {
        if (m.role == "tool") {
            scene.tool_result(m.tool_call_id, m.content);
        } else if (m.role == "assistant") {
            if (!m.content.empty() && !llm.streamed) scene.say(m.content);
            for (const auto& tc : m.tool_calls) scene.tool_call(tc.id, tc.name, tc.arguments);
        }
        if (flush_inline) flush_inline();
    };

    // ---- --serve: the same assembled agent, its events on the wire instead of the screen ----
    dd::cron::SkillLoader skill_loader;
    if (skill_cat) skill_loader = [cat = skill_cat](const std::string& name) -> std::optional<std::string> {
        auto card = cat->find(name);
        if (!card) return std::nullopt;
        dd::know::Uri u = card->uri;
        u.page = "all";   // the whole skill, not the first page
        auto body = cat->open(u);
        return body ? std::optional<std::string>(body->text) : std::nullopt;
    };
    if (cron_tick) return run_cron_tick(cfg, agent, llm, gate, model, skill_loader);
    if (!gateway_addr.empty())
        return run_gateway(gateway_addr, cfg, dd::gateway::state_dir(home.state()), agent, llm, gate, model,
                           home.root.string(), tool_count, boot_errors, skill_loader);
    if (serving) {
        std::string serve_key = env_or("DD_SERVE_KEY", cfg.get_string("serve.api_key"));
        return run_serve(serve_addr, serve_key, agent, llm, model, home.root.string(), tool_count, boot_errors);
    }

    // ---- `-- msg` or piped stdin: cards printed in order ----
    if (!interactive) {
        int cols = 100, rows = 24;
        if (to_tty) term::size(cols, rows);
        flush_inline = [&] {
            const std::string s = scene.drain_inline(cols, color, truecolor);
            if (!s.empty()) { std::fwrite(s.data(), 1, s.size(), stdout); std::fflush(stdout); }
        };
        {
            const auto& th = scene.theme();
            dd::ui::Canvas c(std::clamp(cols, 40, dd::ui::Scene::kCardMaxW), 2);
            const int n = c.gradient(0, 0, "⟁ ARIADNE", th.border, th.title, th.gold, dd::ui::kBold);
            c.text(n + 1, 0, "· " + model + " · " + std::to_string(tool_count) + " tools", dd::ui::Style{th.muted});
            const std::string s = c.to_ansi(color, truecolor);
            std::fwrite(s.data(), 1, s.size(), stdout);
        }
        install_term_handlers();
        bool failed = false;   // a run that threw makes the exit status non-zero
        auto turn = [&](const std::string& msg) {
            scene.user(msg);
            scene.turn_begin();
            flush_inline();
            dd::tools::interrupt::clear();
            try { engine.check_server(true); agent.run(msg); }
            catch (const std::exception& ex) {
                if (!g_sig.load()) scene.error(std::string("agent: ") + ex.what());
                failed = true;
            }
            scene.turn_end();
            flush_inline();
        };
        if (!msg_words.empty()) {
            std::string user_message;
            for (size_t i = 0; i < msg_words.size(); ++i) user_message += (i ? " " : "") + msg_words[i];
            turn(user_message);
        } else {
            flush_inline();
            std::string line;
            while (!g_sig.load() && std::getline(std::cin, line)) {
                line = trim_ws(line);
                if (line.empty()) continue;
                if (line == "/quit" || line == "/exit" || line == ":q") break;
                turn(line);
            }
        }
        dd::tools::shell_kill_all();
        if (const int sig = g_sig.load()) return dd::core::exit_status_for(sig);
        return failed ? 1 : 0;
    }

    // ---- interactive: keys + frames on main, agent.run on a worker ----
    const char* mouse_env = std::getenv("DD_TUI_MOUSE");
    const bool mouse = !(mouse_env && std::strcmp(mouse_env, "0") == 0);
    boot_clear();   // the boot line is the ordinary screen's; the alt-screen starts with nothing left over
    const int saved_err = term::hide_stderr(home.logs().string());
    if (!term::enter(mouse)) {
        term::show_stderr(saved_err);
        std::cerr << "ariadne: cannot put the terminal in raw mode\n";
        return 1;
    }

    install_term_handlers();   // after raw mode: INT/TERM/HUP end the loop below, not the process mid-frame

    // Feed lines reach the transcript through the scene's event ring like any other note; a
    // stage the loop does not post verbatim raises a one-shot flag the render thread picks up
    // below, where the palette lives.
    std::atomic<bool> banner_pending{false};
    dd::core::set_sink([&](int stage, const std::string& s) {
        if (stage == 2) { banner_pending.store(true, std::memory_order_release); return; }
        size_t at = 0;
        while (true) {
            const size_t nl = s.find('\n', at);
            const std::string line = dd::tools::strip_ansi(s.substr(at, nl == std::string::npos ? nl : nl - at));
            if (!line.empty()) scene.note(line);
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
    });

    std::atomic<bool> running{false};
    std::thread worker;
    // Typed while a turn or a command runs. No lock, no queue: a ring of slots whose
    // ownership moves by compare-exchange. The agent thread claims everything published
    // at a round boundary (steering, folded into the turn that is already running); the
    // idle loop claims one per turn once nothing runs. A claim that loses is not a claim,
    // so both drain and neither reads a prompt the other is holding. Overflow is held
    // here rather than published — the key handler is the ring's only writer, so holding
    // costs no ownership — and a held prompt waits for the turn instead of entering it
    // behind prompts typed after it.
    dd::core::SlotRing<16> typed;
    std::vector<std::string> waiting;   // the key handler's alone: overflow, oldest first
    bool quit = false;
    int cols = 80, rows = 24;
    Editor ed;
    KeyReader keys;

    // A slow command (a recall, a rebase, a server call) runs here so the screen and the keys stay live. One at a time,
    // and no turn starts beside it: the engine belongs to whichever runs.
    std::thread cmd_thread;
    std::atomic<bool> cmd_busy{false};
    std::string cmd_label;   // the UI thread's
    auto run_cmd = [&](const std::string& label, std::function<void()> fn) {
        if (cmd_busy.load()) {
            scene.note("still running: " + cmd_label);
            return;
        }
        if (cmd_thread.joinable()) cmd_thread.join();   // finished: cmd_busy is already false
        cmd_label = label;
        cmd_busy = true;
        scene.note("… " + label);
        cmd_thread = std::thread([&scene, &cmd_busy, label, fn = std::move(fn)] {
            try {
                fn();
            } catch (const std::exception& ex) {
                scene.error(label + ": " + ex.what());
            }
            cmd_busy = false;
        });
    };

    auto interrupt = [&] {
        if (!running.load()) return;
        if (!dd::tools::interrupt::signal()) scene.note("interrupting…");
    };

    // The last question, kept because a turn can end on the wire rather than on an answer: a rate
    // limit past the ceiling, a provider that refused the key, a socket that went away. The
    // operator's words are still the question worth asking, and /retry sends them again.
    std::string last_prompt;
    unsigned long answered = 0;   // completed answers on this screen; what tick() counts

    auto start_turn = [&](const std::string& prompt) {
        if (worker.joinable()) worker.join();
        last_prompt = prompt;
        scene.user(prompt);
        scene.turn_begin();
        scene.scroll_end();
        dd::tools::interrupt::clear();
        publish_plan();   // fresh ledger for this turn; clears a stale one
        running = true;
        worker = std::thread([&, prompt] {
            bool ok = false;
            try {
                engine.check_server(true);
                agent.run(prompt);
                ok = true;
            } catch (const std::exception& ex) {
                if (!dd::tools::interrupt::is_interrupted()) scene.error(ex.what());
            }
            if (dd::tools::interrupt::is_interrupted()) scene.note("⏹ interrupted");
            const bool counts = ok && !dd::tools::interrupt::is_interrupted();
            scene.turn_end();
            if (counts) dd::core::tick(static_cast<uint64_t>(++answered));   // after the turn's rule, never inside the turn
            running = false;
        });
    };

    // Mid-turn steering: the agent thread pulls what was typed since the last round
    // and the loop puts it in the next call. The transcript shows it as input the
    // turn received, at the boundary it entered — not as if it had been typed before
    // the turn began.
    agent.steer_hook = [&] {
        std::vector<std::string> folded;
        // claim_all hands back the payloads it pinned, oldest stamp first: a prompt typed
        // mid-turn enters the turn ahead of one typed after it, however the slots wrapped.
        for (auto&& text : typed.claim_all()) {   // a prompt the idle loop claimed first is not ours to read
            scene.user(text);
            folded.push_back(std::move(text));
        }
        if (!folded.empty())
            scene.note("◈ steered · " + std::to_string(folded.size()) +
                       (folded.size() == 1 ? " prompt entered this turn" : " prompts entered this turn"));
        return folded;
    };

    std::function<void()> learn_pin;   // /learn: null while learning is off
    if (learner) learn_pin = [&learner] { learner->pin(); };
    auto effort_levels = [&] {
        std::string levels;
        for (const auto& e : efforts) levels += (levels.empty() ? "" : " ") + e;
        return levels.empty() ? std::string("no reasoning switch in its template") : levels;
    };

    auto effort_cmd = [&](const std::string& arg) {
        const std::string levels = effort_levels();
        if (arg.empty()) {
            scene.note("effort " + effort_label(effort.load()) + " · this model: " + levels);
            return;
        }
        const int i = effort_index(arg);
        if (i < 0) {
            scene.note("unknown effort '" + arg + "' · off low medium high xhigh max ultra");
        } else if (!offered(i)) {
            scene.note("this model's template has no '" + std::string(kEfforts[i]) + "' (the server would answer 500) · it offers: " +
                       levels);
        } else {
            effort = i;
            scene.set_effort(kEfforts[i]);
            // the template writes the effort into the system block: the next call reads the prompt again
            scene.note(std::string("effort → ") + kEfforts[i] + (running.load() ? " from the next call" : "") +
                       " · the template puts it in the system block, so that call re-reads the whole prompt once");
        }
    };

    // ---- /<server>: every live MCP server drives itself straight from the input line ----
    // A server that answered at boot has "/<name>" in autocomplete and runs through here: no model turn needed.
    // Runs on the command thread (a call can take seconds); anything it throws is reported by run_cmd.
    auto mcp_invoke = [&](const CmdServ& sv, const std::string& tool, const std::string& args) {
        MCPClient* m = nullptr;
        for (const auto& c : mcps)
            if (c->url == sv.url) { m = c.get(); break; }
        if (!m) {
            scene.error("server " + sv.cmd + " went down since boot");
            return;
        }
        // What each tool is for and how to call it, from the live manifest: the server's own words, masked as the
        // prompt masks them. Bare names told the operator nothing about what a tool does.
        const auto docs_of = [&](const Json& tl) {
            std::vector<dd::tools::ToolDoc> out;
            const std::string prefix = sv.cmd.substr(1) + "_";
            if (tl.type == Json::Arr)
                for (const auto& tsp : tl.arr)
                    if (tsp && tsp->type == Json::Obj)
                        if (const Json* nm = json_get(*tsp, "name"); nm && nm->type == Json::Str) {
                            dd::tools::ToolDoc d;
                            d.wire = nm->str;
                            d.name = nm->str.rfind(prefix, 0) == 0 && nm->str.size() > prefix.size() ? nm->str.substr(prefix.size()) : nm->str;
                            d.toolset = sv.srvname;
                            if (const Json* ds = json_get(*tsp, "description"); ds && ds->type == Json::Str)
                                d.description = dd::agent::mask_secret_tokens(ds->str, dd::agent::SecretPolicy::ServerProse);
                            d.params = json_get(*tsp, "inputSchema");
                            out.push_back(std::move(d));
                        }
            return out;
        };
        const std::string targs = trim_ws(args);
        std::string help_for;   // "/pulse research --help", "/pulse help research"
        if (!tool.empty() && (targs == "--help" || targs == "-h" || targs == "help")) help_for = tool;
        else if (tool == "help" || tool == "--help") help_for = targs.empty() ? std::string(" ") : targs;
        if (tool.empty() || help_for == " ") {
            const Json tl = m->list_tools();
            if (tl.type == Json::Arr)   // the freshest manifest there is, keyed by the config that produced it
                dd::tools::write_cache_entry(schema_cache_file, sv.srvname, sv.fp, tl, json_arr());
            const auto docs = docs_of(tl);
            scene.doc(sv.cmd, dd::tools::tools_index_md(sv.cmd + " · " + std::to_string(docs.size()) + " tools", docs, sv.cmd) +
                                  "\n`" + sv.cmd + " <tool> --help` shows every parameter. Words fill the tool's first required "
                                  "field; `--name value` sets any other; a JSON object is passed as typed." +
                                  (sv.from_cache ? " Boot read this server's tools from cache; this list refreshed it." : ""));
            return;
        }
        if (!help_for.empty()) {
            const Json tl = m->list_tools();
            const std::string want = sv.wire.count(help_for) ? help_for : sv.cmd.substr(1) + "_" + help_for;
            for (const auto& d : docs_of(tl))
                if (d.wire == want || d.name == help_for) {
                    scene.doc(sv.cmd + " " + d.name, dd::tools::tool_detail_md(d, sv.cmd));
                    return;
                }
            scene.error(sv.cmd + ": no tool named " + help_for + " · " + sv.cmd + " lists them");
            return;
        }
        const std::string wire = sv.wire.count(tool) ? tool : sv.cmd.substr(1) + "_" + tool;   // a bare alias -> its wire name
        if (ddcore::env_present("DD_NO_SOAK") && maze_write(wire)) {
            scene.error(sv.cmd + " " + tool + ": DD_NO_SOAK: this run writes nothing to the maze");
            return;
        }
        // Words and --flags fill the tool's own properties: its manifest says what they are called and typed.
        Json ja = json_obj();
        if (!args.empty()) {
            Json tl;
            const Json* schema = nullptr;
            if (args.find_first_not_of(" \t") != std::string::npos && args[args.find_first_not_of(" \t")] != '{') {
                tl = m->list_tools();
                if (tl.type == Json::Arr)
                    for (const auto& tsp : tl.arr)
                        if (tsp && tsp->type == Json::Obj)
                            if (const Json* nm = json_get(*tsp, "name"); nm && nm->type == Json::Str && nm->str == wire) {
                                schema = json_get(*tsp, "inputSchema");
                                break;
                            }
            }
            ja = dd::tools::slash_args(args, schema);
        }
        std::string shown = m->call(wire, ja);
        bool failed = false;
        try {   // a failed call comes back as {"error": ...}
            const Json j = json_parse(shown);
            if (j.type == Json::Obj)
                if (const Json* e = json_get(j, "error")) {
                    failed = true;
                    shown = e->type == Json::Str ? e->str : json_dump(*e);
                }
        } catch (...) {
        }
        if (shown.empty()) shown = "(no output)";
        if (shown.size() > 6000) {
            utf8_trunc(shown, 6000);
            shown += " …[truncated]";
        }
        if (failed) scene.error(sv.cmd + " " + tool + ": " + shown);
        else scene.note(shown);
    };
    auto invoke = [&](const CmdServ& sv, const std::string& tool, const std::string& args) {
        run_cmd(sv.cmd, [&, sv, tool, args] { mcp_invoke(sv, tool, args); });
    };

    auto submit = [&](std::string p) {
        p = trim_ws(p);
        if (p.empty()) return;
        if (is_command(p)) {
            const std::string cmd = p.substr(0, p.find(' '));
            const CmdServ* serv = find_cmd_serv(cmd);
            // every live MCP server registered its own command at boot; also take a unique
            // prefix of one, so the typed verb works while autocomplete lags.
            if (!serv && cmd.size() > 1) {
                const CmdServ* hit = nullptr;
                int n = 0;
                for (const auto& sv : cmd_servs)
                    if (sv.cmd.rfind(cmd, 0) == 0) { hit = &sv; ++n; }
                if (n == 1) serv = hit;
            }
            if (cmd == "/quit" || cmd == "/exit") {
                quit = true;
            } else if (cmd == "/tab") {
                const std::string arg = trim_ws(p.substr(cmd.size()));
                const int t = arg.empty() ? (static_cast<int>(scene.tab()) + 1) % dd::ui::kTabCount : tab_from_word(arg);
                if (t < 0) scene.note("unknown tab '" + arg + "' · ariadne c++ agents options (or 1-4, alt-1…4, F1…F4)");
                else scene.set_tab(static_cast<dd::ui::Tab>(t));
            } else if (cmd == "/help") {
                scene.note("enter send · esc / ctrl-c interrupt · ↑↓ history · ctrl-←→ words · pgup/pgdn or wheel scroll (over the tools box: that list) · "
                           "alt-1…4 / F1…F4 / click the border: tabs (ariadne, c++, agents, options) · ctrl-l redraw · tab completes · click ⧉ on a box's corner copies its text · ctrl-v or middle-click pastes (DD_TUI_MOUSE=0 gives the terminal its own mouse back)\n/effort off|low|…  /reasoning <effort>|show|full|hide  /skin <name> (palette, live)  /verbose quiet|normal|full  /context  /rebase  "
                           "/resume  /retry (ask the last question again)  /tools [name] (what each tool is for)  /turns N  /plan  /clear (new session)  /learn  /mcp  /<server> [tool] [--help]  /interrupt  /quit\\n"
                           "/verbose quiet|normal|full (the deck AND the log)  /log off|error|warn|info|debug|full (the file alone; bare: level, path, counts)");
            } else if (cmd == "/learn") {
                if (learn_pin) run_cmd("learn", [&] {
                    learn_pin();
                    scene.note("learn: the recent work becomes a skill when this turn ends");
                });
                else scene.note("learning is off");
            } else if (cmd == "/tools") {
                // What every tool is for, read off the schema the model sees; /tools <name> shows one whole.
                const std::string want = trim_ws(p.substr(cmd.size()));
                std::map<std::string, std::vector<dd::tools::ToolDoc>> groups;   // toolset -> its tools
                for (const auto& n : reg.get_all_tool_names()) {
                    const Json* sch = reg.get_schema(n);
                    dd::tools::ToolDoc d;
                    d.name = d.wire = n;
                    const std::string ts = reg.get_toolset_for_tool(n);
                    d.toolset = ts.empty() ? "built-in" : ts;
                    if (const Json* ds = sch ? json_get(*sch, "description") : nullptr; ds && ds->type == Json::Str) d.description = ds->str;
                    d.params = sch ? json_get(*sch, "parameters") : nullptr;
                    groups[d.toolset].push_back(std::move(d));
                }
                if (!want.empty()) {
                    const dd::tools::ToolDoc* hit = nullptr;
                    for (const auto& [ts, docs] : groups)
                        for (const auto& d : docs)
                            if (d.wire == want || (ts != "built-in" && d.wire == ts + "_" + want)) hit = &d;
                    if (!hit) {
                        scene.note("no tool named " + want + " · /tools lists them");
                    } else {
                        dd::tools::ToolDoc d = *hit;
                        std::string slash;   // an MCP tool also runs from the input line: show its slash form
                        if (d.toolset != "built-in") {
                            for (const auto& sv : cmd_servs)
                                if (sv.srvname == d.toolset) slash = sv.cmd;
                            if (!slash.empty() && d.wire.rfind(slash.substr(1) + "_", 0) == 0)
                                d.name = d.wire.substr(slash.size());
                        }
                        scene.doc("/tools " + want, dd::tools::tool_detail_md(d, slash));
                    }
                } else {
                    std::string md = "**" + std::to_string(tool_count) + " tools.** `/tools <name>` shows one whole; "
                                     "`/<server>` lists a server's tools with how to call them from here.\n\n";
                    const auto section = [&](const std::string& ts) {
                        const auto it = groups.find(ts);
                        if (it == groups.end()) return;
                        std::string title = ts + " · " + std::to_string(it->second.size());
                        if (ts != "built-in")
                            for (const auto& sv : cmd_servs)
                                if (sv.srvname == ts) title += " · " + sv.cmd;
                        md += dd::tools::tools_index_md(title, it->second, "") + "\n";
                    };
                    section("built-in");
                    for (const auto& [ts, docs] : groups)
                        if (ts != "built-in") section(ts);
                    scene.doc("/tools", md);
                }
            } else if (cmd == "/verbose" || cmd == "/log") {
                // One word for the operator, two surfaces for the machine. /verbose is the display
                // AND the file's level, because that is what an operator means by "verbose full";
                // /log moves the file alone, for a quiet deck that still records everything. They
                // speak different vocabularies on purpose: the deck has three words, the file six.
                const std::string arg = trim_ws(p.substr(cmd.size()));
                using dd::ui::Verbosity;
                using dd::core::logbook::Level;
                const bool display = cmd == "/verbose";
                auto log_note = [] {
                    const std::string path = dd::core::logbook::path();
                    return std::string("log ") + dd::core::logbook::word(dd::core::logbook::level()) +
                           (path.empty() ? " (no file)" : " → " + path);
                };
                auto pair_log = [](Verbosity v) { pair_log_level(v); };
                auto deck_note = [](Verbosity v) {
                    return v == Verbosity::Minimal ? std::string("verbose off — cards fold to a glance")
                         : v == Verbosity::Verbose ? std::string("verbose on — full arguments, results, reasoning, accounting")
                                                   : std::string("verbose normal");
                };
                if (arg.empty() && !display) {
                    scene.note(log_note() + " · " + std::to_string(dd::core::logbook::written()) + " records, " +
                               std::to_string(dd::core::logbook::lost()) + " lost");
                } else if (arg.empty()) {
                    const Verbosity v = scene.verbosity() == Verbosity::Verbose ? Verbosity::Normal : Verbosity::Verbose;
                    scene.set_verbosity(v);
                    pair_log(v);
                    scene.note(deck_note(v) + " · " + log_note());
                } else if (display) {
                    if (!dd::ui::is_verbosity_word(arg)) {
                        // Anything outside the table changes nothing and says what was kept. Falling
                        // through to Normal used to report "verbose normal" while quietly dropping a
                        // level the caller never asked to drop: /verbose 1 on a verbose scene silenced
                        // the deck and described the change as if it had been made to normal.
                        scene.note("verbose \"" + arg + "\" names no level — kept " + dd::ui::verbosity_label(scene.verbosity()));
                    } else {
                        const Verbosity v = dd::ui::verbosity_from_word(arg);
                        scene.set_verbosity(v);
                        pair_log(v);
                        scene.note(deck_note(v) + " · " + log_note());
                    }
                } else {
                    bool ok = false;
                    const Level l = dd::core::logbook::from_word(arg, &ok);
                    if (!ok) scene.note("log \"" + arg + "\" names no level — kept " + dd::core::logbook::word(dd::core::logbook::level()));
                    else {
                        dd::core::logbook::set_level(l);
                        scene.note(log_note());
                    }
                }
            } else if (cmd == "/plan") {
                if (!todos.has_items()) {
                    scene.note("no plan yet: the model writes one with the todo tool");
                } else {
                    std::string out;
                    for (const auto& it : todos.items) {
                        const char* g = it.status == "in_progress" ? "▶ " : it.status == "completed" ? "✓ "
                                        : it.status == "cancelled" ? "✗ " : "○ ";
                        out += (out.empty() ? "" : "\n") + std::string(g) + it.content;
                    }
                    if (plan_log.rev() > 0)   // where this list lives outside the window
                        out += "\nmaze: " + dd::context::plan_label(plan_log.session(), plan_log.rev()) +
                               " (append-only; a later run adopts the newest revision)";
                    scene.note(out);
                }
            } else if (cmd == "/effort" || cmd == "/reasoning") {
                const std::string arg = trim_ws(p.substr(cmd.size()));
                using dd::ui::ReasonView;
                if (cmd == "/reasoning") {
                    // Bare or mistyped /reasoning used to fall through to effort_cmd, so asking
                    // about the reasoning pane moved the effort knob and answered with the effort
                    // vocabulary. A view word sets the pane; an effort level still means the level
                    // (that is what the palette offers), and anything else reports this command's
                    // own vocabulary instead of another command's.
                    if (arg.empty()) {
                        const ReasonView v = scene.reason_view();
                        scene.note(std::string("reasoning ") + dd::ui::reason_view_label(v) +
                                   " · /reasoning show full hide tail, or a level: " + effort_levels());
                    } else if (dd::ui::is_reason_view_word(arg)) {
                        const ReasonView v = dd::ui::reason_view_from_word(arg);
                        scene.set_reason_view(v);
                        scene.note(std::string("reasoning ") + dd::ui::reason_view_label(v));
                    } else if (effort_index(arg) >= 0) {
                        effort_cmd(arg);
                    } else {
                        scene.note("unknown reasoning '" + arg + "' · show full hide tail, or a level: " + effort_levels());
                    }
                } else {
                    effort_cmd(arg);
                }
            } else if (cmd == "/skin") {
                // The roster is data this build carries; the skins directory is data the operator
                // carries. Listing both is the whole command: switching is set_theme(), one call.
                const std::string arg = trim_ws(p.substr(cmd.size()));
                if (arg.empty()) {
                    std::string names;
                    for (const auto& n : dd::ui::Theme::built_in_names()) names += (names.empty() ? "" : " ") + n;
                    std::string files;
                    std::error_code ec;
                    if (std::filesystem::is_directory(home.skins(), ec))
                        for (const auto& e : std::filesystem::directory_iterator(home.skins(), ec))
                            if (e.path().extension() == ".yaml") files += (files.empty() ? "" : " ") + e.path().stem().string();
                    scene.note("skins: " + names + (files.empty() ? std::string() : "  |  files: " + files) +
                               "\n/skin <name> switches now · display.skin in the config persists");
                } else {
                    dd::ui::Theme t;
                    if (dd::ui::Theme::built_in(arg, &t)) {
                        scene.set_theme(std::move(t));
                        scene.note("skin: " + arg + " · display.skin in the config persists");
                    } else {
                        scene.note("no skin '" + arg + "' · /skin lists what this build knows");
                    }
                }
            } else if (cmd == "/clear" || cmd == "/new") {
                if (running.load()) {
                    scene.note(cmd + " applies between turns");
                } else if (cmd_busy.load()) {
                    scene.note("still running: " + cmd_label);
                } else {
                    engine.reset();
                    scene.clear();
                    // The plan is the operator's work, not the session's: a new session keeps an
                    // open list (it is in the maze either way) and drops a finished one.
                    const bool carried = dd::context::plan_open(todos.items) > 0;
                    if (!carried) todos.items.clear();
                    plan_log.session(engine.session().id());   // the plan's revisions continue under the new session
                    publish_plan();
                    scene.note("new session " + engine.session().id() + " · the maze still has the last one" +
                               (carried ? ", and its open plan came along" : ""));
                }
            } else if (cmd == "/context") {
                auto report = [&scene, &engine] {
                    const auto t = engine.stats();
                    const int reuse = t.prompt > 0 ? static_cast<int>(100.0 * static_cast<double>(t.reused) / static_cast<double>(t.prompt) + 0.5) : -1;
                    scene.note("session " + t.session + " · epoch " + std::to_string(t.epoch) + " · history " +
                               std::to_string(t.history) + " msgs, tape " + std::to_string(t.tape) + "\nwindow " +
                               std::to_string(t.tokens) + " tokens (" + t.level + ") · rebase at " + std::to_string(t.rebase_at) +
                               " · prewarm at " + std::to_string(t.high_at) + (t.prep.empty() ? "" : " · next epoch " + t.prep) +
                               "\nlast call reused " + (reuse >= 0 ? std::to_string(reuse) + "% of " + std::to_string(t.prompt) : std::string("—")) +
                               " · tools " + std::to_string(t.visible) + " in window, " + std::to_string(t.deferred) +
                               " deferred · server " + t.server + ", main slot " + std::to_string(t.main_slot) +
                               "\nmaze " + (t.maze ? "up" : "down") + " · " + std::to_string(t.soaked) + " soaked, " +
                               std::to_string(t.soak_queue) + " queued, " + std::to_string(t.spooled) + " spooled" + (t.unledgered ? ", " + std::to_string(t.unledgered) + " unledgered" : "") + " · ledger " +
                               std::to_string(t.ledger) + " nodes, " + std::to_string(t.edges) + " edges · " +
                               std::to_string(t.skills) + " skills indexed" + (t.recall.empty() ? "" : "\nlast recall: " + t.recall));
                };
                if (running.load()) report();   // mid-turn: the published numbers, nothing is drained
                else run_cmd("context", [&engine, report] {
                    engine.sync();
                    report();
                });
            } else if (cmd == "/resume") {
                const std::string arg = trim_ws(p.substr(cmd.size()));
                if (running.load()) {
                    scene.note("/resume applies between turns");
                } else {
                    run_cmd("resume", [&, arg] {
                        if (arg.empty()) {
                            std::string list;
                            for (const auto& r : engine.recent_sessions("dd-", 8))
                                list += "\n  " + r.id + " · " + std::to_string(r.turns) + " turns · " + r.last;
                            scene.note(list.empty() ? std::string("no ariadne sessions in the maze yet")
                                                    : "sessions in the maze (/resume <id>, any auto:turn session works):" + list);
                            return;
                        }
                        std::string why, sid = arg;
                        if (arg == "last")   // the newest session that is not this one
                            for (const auto& r : engine.recent_sessions("dd-", 3))
                                if (r.id != engine.session().id()) {
                                    sid = r.id;
                                    break;
                                }
                        if (!engine.resume(sid, &why)) {
                            scene.error("resume " + sid + ": " + why);
                            return;
                        }
                        scene.clear();
                        // The plan comes back with the session: the maze is where a plan outlives
                        // the run that wrote it, and a resumed turn with no list in it is the model
                        // picking up text without the work it was doing.
                        dd::context::PlanDoc doc;
                        todos.items.clear();
                        if (dd::context::plan_of(*maze, sid, &doc)) {
                            todos.items = doc.items;
                            plan_log.session(engine.session().id());
                            plan_log.adopt(doc);
                            scene.note("◈ plan of " + sid + " from the maze: revision " + std::to_string(doc.rev) +
                                       " · " + std::to_string(dd::context::plan_open(doc.items)) + " of " +
                                       std::to_string(doc.items.size()) + " open" + (doc.done ? " (closed)" : ""));
                        }
                        publish_plan();
                    });
                }
            } else if (cmd == "/rebase") {
                if (running.load()) scene.note("/rebase applies between turns");
                else run_cmd("rebase", [&engine] { engine.rebase_now(); });
            } else if (cmd == "/retry") {
                // A turn that died on the wire took the question with it. Nothing about the prompt
                // changes on the second ask, so nothing has to be typed again.
                if (last_prompt.empty()) {
                    scene.note("/retry: nothing has been asked yet");
                } else if (running.load()) {
                    scene.note("/retry: a turn is running — /interrupt first, or wait for it");
                } else {
                    const std::string words = last_prompt.size() > 80 ? last_prompt.substr(0, 80) + "…" : last_prompt;
                    scene.note("↻ asking again: " + words);
                    start_turn(last_prompt);
                }
            } else if (cmd == "/interrupt") {
                interrupt();
            } else if (cmd == "/turns") {
                if (running.load()) {
                    scene.note("/turns applies between turns");
                } else {
                    try { agent.max_iterations = std::max(1, std::stoi(p.substr(6))); } catch (...) {}
                    scene.set_max_turns(agent.max_iterations);
                    scene.note("max turns = " + std::to_string(agent.max_iterations));
                }
            } else if (serv) {
                const std::string rest = trim_ws(p.substr(cmd.size()));
                std::string tool, args;
                if (!rest.empty()) {
                    const size_t sp = rest.find(' ');
                    const std::string head = sp == std::string::npos ? rest : rest.substr(0, sp);
                    args = sp == std::string::npos ? "" : trim_ws(rest.substr(sp + 1));
                    for (const auto& t : serv->tools)
                        if (t == head) { tool = t; break; }
                    if (tool.empty()) {           // unique prefix of exactly one registered tool wins
                        int n = 0;
                        for (const auto& t : serv->tools)
                            if (t.rfind(head, 0) == 0) { tool = t; ++n; }
                        if (n != 1) { tool.clear(); args.clear(); }  // not a verb: treat all of rest as a query
                    }
                }
                if (!tool.empty()) invoke(*serv, tool, args);
                else if (!rest.empty()) {
                    // "/pulse bitcoin" — the server's own default verb, straight through: no model, no search detour
                    std::string def = "search";
                    bool has = false;
                    for (const auto& t : serv->tools)
                        if (t == def || t == serv->cmd.substr(1) + "_search") { has = true; break; }
                    if (!has) {
                        for (const auto& t : serv->tools)
                            if (t.rfind("research", 0) == 0 || t.rfind(serv->cmd.substr(1) + "_research", 0) == 0) { def = t; break; }
                    }
                    bool found = false;
                    for (const auto& t : serv->tools)
                        if (t == def || t == serv->cmd.substr(1) + "_" + def) { found = true; break; }
                    if (!found) { scene.note(serv->cmd + " has no default verb · " + serv->cmd + " lists its tools"); return; }
                    invoke(*serv, def, rest);
                } else invoke(*serv, "", "");
            } else if (cmd == "/mcp") {   // what is registered: every server that answered at boot
                std::string l = "live MCP servers — each drives itself with /<name> [tool] [json]:";
                if (cmd_servs.empty()) l += " none";
                for (const auto& sv : cmd_servs) {
                    l += " " + sv.cmd;
                    for (const auto& m : mcps)
                        if (m->url == sv.url) { l += " (" + m->url + ", " + std::to_string(sv.wire.size()) + " tools" +
                            (sv.from_cache ? ", schema cached" : "") + ")"; break; }
                }
                scene.note(l);
            } else {
                scene.note("unknown command " + cmd + " · /help — /mcp lists the live servers");
            }
            return;
        }
        if (running.load() || cmd_busy.load()) {
            // A turn claims at its next round boundary, so this redirect lands mid-turn; a command
            // has no boundary, so it waits. Once anything is held, everything typed after it is held
            // too: a published prompt would otherwise enter the turn behind an older one it cannot
            // overtake. If the turn ends before a boundary, the idle loop sends what is left as its
            // own turn — never silently.
            const bool folded = running.load() && waiting.empty() && typed.publish(std::move(p));
            if (!folded) waiting.push_back(std::move(p));
            const size_t n = typed.published() + waiting.size();
            scene.note("queued (" + std::to_string(n) + ") — " +
                       (folded ? "enters this turn at its next round boundary, or becomes a turn if the turn ends first"
                               : running.load() ? "all slots hold — it waits for the turn to end"
                                                : "sends when the " + cmd_label + " ends"));
            return;
        }
        start_turn(p);
    };

    // A copy says so on the prompt's title for a moment: a note would scroll the cards under the pointer.
    std::string copy_hint;
    std::chrono::steady_clock::time_point copy_hint_until{};
    auto handle = [&](const Key& k) {
        switch (k.k) {
        case K::Char: case K::Paste: ed.insert(k.text); break;
        case K::Enter:
            if (scene.tab() == dd::ui::Tab::Options && ed.buf.empty()) scene.options_change(+1);
            else submit(dd::ui::to_utf8(ed.take()));
            break;
        case K::TabGo:
            if (!k.text.empty() && k.text[0] >= U'1' && k.text[0] <= U'4') scene.set_tab(static_cast<dd::ui::Tab>(k.text[0] - U'1'));
            break;
        case K::Backspace: ed.backspace(); break;
        case K::Delete: ed.del(); break;
        case K::Left:
            if (scene.tab() == dd::ui::Tab::Options && ed.buf.empty()) scene.options_change(-1);
            else if (ed.cur) --ed.cur;
            break;
        case K::Right:
            if (scene.tab() == dd::ui::Tab::Options && ed.buf.empty()) scene.options_change(+1);
            else if (ed.cur < ed.buf.size()) ++ed.cur;
            break;
        case K::WordLeft: ed.word_left(); break;
        case K::WordRight: ed.word_right(); break;
        case K::Up: if (scene.tab() == dd::ui::Tab::Options) scene.options_move(-1); else ed.recall(-1); break;
        case K::Down: if (scene.tab() == dd::ui::Tab::Options) scene.options_move(+1); else ed.recall(+1); break;
        case K::Home: ed.cur = 0; break;
        case K::End: ed.cur = ed.buf.size(); break;
        case K::PgUp: scene.scroll(std::max(1, rows - 8)); break;
        case K::PgDn: scene.scroll(-std::max(1, rows - 8)); break;
        case K::WheelUp: if (scene.wheel(3)) break; if (scene.over_tools(k.x, k.y)) scene.scroll_tools(-1); else scene.scroll(3); break;
        case K::WheelDown: if (scene.wheel(-3)) break; if (scene.over_tools(k.x, k.y)) scene.scroll_tools(1); else scene.scroll(-3); break;
        case K::Click:
            if (scene.click(k.x, k.y)) break;
            if (const auto text = scene.copy_at(k.x, k.y)) {
                const auto r = dd::clip::copy(*text, [](const std::string& s) { term::put(s); });
                copy_hint = r.bytes == 0 ? "copy is off (DD_CLIP=off)"
                                         : "copied " + std::to_string(r.bytes) + " bytes · ctrl-v or middle-click pastes" +
                                               (r.truncated ? " (the terminal copy is cut at 100 KB)" : "");
                copy_hint_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            }
            break;
        case K::MiddleClick:   // X11's paste: PRIMARY, then CLIPBOARD
        case K::CtrlV:
            if (const std::string t = dd::clip::paste(k.k == K::MiddleClick); !t.empty()) ed.insert(dd::ui::from_utf8(t));
            break;
        case K::Tab: {
            const std::string typed = dd::ui::to_utf8(ed.buf);
            if (is_command(typed) && typed.find(' ') == std::string::npos) {
                const auto m = command_matches(typed);
                if (m.size() == 1) {
                    const bool takes_arg = m[0] == "/turns" || m[0] == "/effort" || m[0] == "/reasoning" || m[0] == "/skin";
                    ed.buf = dd::ui::from_utf8(m[0] + (takes_arg ? " " : ""));
                    ed.cur = ed.buf.size();
                }
            } else if (const auto m = arg_matches(typed, efforts); m.size() == 1) {
                ed.buf = dd::ui::from_utf8(typed.substr(0, typed.find(' ') + 1) + m[0]);
                ed.cur = ed.buf.size();
            }
            break;
        }
        case K::Esc:
            if (running.load()) interrupt();
            else if (cmd_busy.load()) scene.note("a command is running (" + cmd_label + "): it cannot be interrupted");
            else ed.clear();
            break;
        case K::CtrlC:
            if (running.load()) interrupt();
            else if (!ed.buf.empty()) ed.clear();
            else quit = true;
            break;
        case K::CtrlD:
            if (ed.buf.empty() && !running.load()) quit = true;
            else ed.del();
            break;
        case K::CtrlK: ed.buf.erase(ed.cur); break;
        case K::CtrlU: ed.buf.erase(0, ed.cur); ed.cur = 0; break;
        case K::CtrlW: ed.kill_word(); break;
        case K::CtrlL: scene.redraw(); break;
        }
    };

    using Clock = std::chrono::steady_clock;
    constexpr auto kEscWait = std::chrono::milliseconds(25);      // silence after a lone Esc: it was the key
    constexpr auto kPartialWait = std::chrono::milliseconds(250); // a sequence that never finished
    std::optional<Clock::time_point> held_since;                  // when the reader began holding an Esc
    char rbuf[4096];
    while (!quit) {
        if (g_sig.load()) {   // INT/TERM/HUP: leave the way Ctrl-C does
            quit = true;
            break;
        }
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        // 20 fps while the spinner turns, ~8 fps idle (frames with no change write nothing); 25 ms while an Esc is held
        const int wait_ms = keys.esc_pending() ? static_cast<int>(kEscWait.count()) : (running.load() || scene.animating()) ? 50 : 120;
        const int pr = ::poll(&pfd, 1, wait_ms);
        if (pr > 0) {
            const ssize_t n = ::read(STDIN_FILENO, rbuf, sizeof rbuf);
            if (n > 0) {
                for (const Key& k : keys.feed(rbuf, static_cast<size_t>(n))) handle(k);
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN) || (pfd.revents & (POLLHUP | POLLERR))) {
                quit = true;   // EOF or terminal went away
            }
        }
        if (keys.esc_pending() || keys.partial_pending()) {
            const auto now = Clock::now();
            if (!held_since) held_since = now;
            if (keys.esc_pending() && (pr == 0 || now - *held_since >= kEscWait)) {
                for (const Key& k : keys.flush_esc()) handle(k);
                held_since.reset();
            } else if (keys.partial_pending() && now - *held_since >= kPartialWait) {
                keys.drop_partial();
                held_since.reset();
            }
        } else {
            held_since.reset();
        }
        if (!running.load() && worker.joinable()) worker.join();
        if (!cmd_busy.load() && cmd_thread.joinable()) cmd_thread.join();
        std::string q;
        if (!running.load() && !cmd_busy.load() && !quit) {
            // The ring first: whatever it holds was typed before anything held back does.
            typed.claim_one(q);   // the CAS that claims is the ownership: this thread reads it now
            if (q.empty() && !waiting.empty()) {
                q = std::move(waiting.front());
                waiting.erase(waiting.begin());
            }
            if (!q.empty()) {
                const size_t left = typed.published() + waiting.size();
                if (left) scene.note("still queued (" + std::to_string(left) + ") — the rest follow this turn");
            }
        }
        if (!q.empty()) start_turn(q);
        term::size(cols, rows);
        std::string hint;
        if (const std::string typed = dd::ui::to_utf8(ed.buf); is_command(typed) && typed.find(' ') == std::string::npos) {
            for (const auto& m : command_matches(typed)) hint += (hint.empty() ? "" : "  ") + m;
            if (hint.empty()) hint = "no such command";
        } else if (typed.rfind("/effort ", 0) == 0 || typed.rfind("/reasoning ", 0) == 0 || typed.rfind("/verbose ", 0) == 0) {
            for (const auto& m : arg_matches(typed, efforts)) hint += (hint.empty() ? "" : "  ") + m;
            if (hint.empty()) hint = efforts.empty() ? "this model has no reasoning switch" : "not offered by this model";
        }
        if (hint.empty() && std::chrono::steady_clock::now() < copy_hint_until) hint = copy_hint;
        scene.set_input(ed.buf, ed.cur, hint);
        scene.set_agents(agent_lanes());
        const bool engine_tab = scene.tab() == dd::ui::Tab::Agents || scene.tab() == dd::ui::Tab::Cpp;
        engine_watch.want.store(engine_tab);
        if (engine_tab)
            if (const auto snap = engine_watch.cell.read()) scene.set_engine(*snap);
        // once, on the owning render thread, and only when nothing is running (a queued turn goes first)
        if (!running.load() && !cmd_busy.load() && banner_pending.exchange(false) && color) {
            scene.set_theme(dd::ui::Theme::sable());
            scene.art([](int width) {
                std::vector<std::vector<dd::ui::Span>> out;
                for (const auto& row : dd::core::sheet(width)) {
                    out.emplace_back();
                    for (const dd::core::Ink& k : row)
                        out.back().push_back({k.text, {dd::ui::rgb(k.fg), k.bg ? dd::ui::rgb(k.bg) : dd::ui::kNone,
                                                       (k.bold ? dd::ui::kBold : 0u) | (k.italic ? dd::ui::kItalic : 0u)}});
                }
                return out;
            });
        }
        term::put(scene.present(cols, rows, truecolor));
    }

    // Quit: the turn stops at its next step (and a running command's process group with it), a command gets the same
    // two seconds; whatever still holds on is killed, then the process leaves.
    auto busy = [&] { return running.load() || cmd_busy.load(); };
    dd::tools::interrupt::signal();
    for (int i = 0; i < 40 && busy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (busy()) {
        dd::tools::shell_kill_all();
        for (int i = 0; i < 10 && busy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    // Local-first: merge learnings into main ledger on clean exit
    if (learner) {
        std::string merge_err;
        if (!learner->merge_on_exit(&merge_err)) {
            // Merge failed (main busy or error) — log but don't fail
            // PENDING_MERGE marker stays, next instance will retry
            if (!merge_err.empty()) {
                scene.note("learn: merge failed: " + merge_err + " (will retry on next exit)");
            }
        }
    }
    term::leave();
    term::show_stderr(saved_err);
    {   // what was typed and never reached the model: say it, do not drop it quietly
        const size_t left = typed.published() + waiting.size();
        if (left) std::cout << std::to_string(left) + " prompt(s) typed were never sent\n";
    }
    {
        const auto& th = scene.theme();
        dd::ui::Canvas c(std::max(1, dd::ui::text_width(th.goodbye) + 1), 1);
        c.text(0, 0, th.goodbye, dd::ui::Style{th.accent, dd::ui::kNone, dd::ui::kItalic});
        const std::string s = c.to_ansi(color, truecolor);
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
    }
    dd::core::set_sink({});
    const int exit_sig = g_sig.load();
    dd::tools::shell_kill_all();
    // A teardown that could not finish keeps a nonzero code whatever the signal was: exit 0 claims an
    // orderly stop, and a thread still holding a live call is not one.
    if (busy()) std::_Exit(exit_sig ? 128 + exit_sig : 1);   // a call that would not stop still holds a thread
    if (worker.joinable()) worker.join();
    if (cmd_thread.joinable()) cmd_thread.join();
    return exit_sig ? dd::core::exit_status_for(exit_sig) : 0;
}
