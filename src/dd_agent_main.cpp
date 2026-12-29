// src/dd_agent_main.cpp — the running C++ agent binary (build/dd-agent).
//
// Drives the faithfully-ported run loop (dd/agent/agent.cpp) against a real
// OpenAI-compatible chat-completions endpoint (config model.base_url) via
// libcurl. Ships a working filesystem tool set (read_file / write_file /
// list_dir) with real I/O so the agent actually executes a turn.
//
// usage:
//   build/dd-agent                                 # config.yaml beside the binary, msg on stdin
//   build/dd-agent path/to/config.yaml -- "msg"    # explicit config, msg on argv
// env overrides: DD_BASE_URL, DD_MODEL, DD_API_KEY, DD_MAX_TURNS

#include "dd/agent/agent.hpp"
#include "dd/agent/http_llm.hpp"   // the one transport: the same retry policy the TUI runs
#include "dd/agent/attribution.hpp"   // ... and the same app identity on the wire
#include "dd/core/config.hpp"
#include "dd/core/home.hpp"
#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/tools/todo_tool.hpp"
#include "dd/tools/delegate_tool.hpp"
#include "dd/tools/vision_tool.hpp"
#include "dd/context/endpoint.hpp"   // the slot gate: what the engine decodes at once
#include "dd/tools/fs_tools.hpp"
#include "dd/tools/tool_output_limits.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/tool.hpp"

#include <curl/curl.h>
#include <cerrno>
#include <climits>
#include <filesystem>
#include <cstdlib>
namespace ddcore = ::dd::core;
using namespace dd::core;
using dd::tools::ToolEntry;
#include <fstream>
#include <iostream>
#include <algorithm>
#include <sstream>
#include <string>
#include <vector>
#include <memory>

namespace ddcore = ::dd::core;

using JsonSP = ddcore::JsonSP;


static dd::tools::FsLimits g_fs_limits;      // resolved from tool_output at startup
static size_t g_shell_max_output = 8000;      // ditto; the shipped default until the config says otherwise

// ---- working filesystem tool handlers (real I/O) ----
static std::string h_read_file(const Json& args) { return dd::tools::fs_read(args, g_fs_limits); }
static std::string h_write_file(const Json& args) { return dd::tools::fs_write(args); }
static std::string h_list_dir(const Json& args) { return dd::tools::fs_list(args, g_fs_limits); }
static void register_fs_tools(dd::tools::ToolRegistry& reg) {
    { ToolEntry e; e.name = "read_file"; e.schema = dd::tools::read_file_schema(); e.handler = h_read_file; reg.register_tool(e); }
    { ToolEntry e; e.name = "write_file"; e.schema = dd::tools::write_file_schema(); e.handler = h_write_file; reg.register_tool(e); }
    { ToolEntry e; e.name = "list_dir"; e.schema = dd::tools::list_dir_schema(); e.handler = h_list_dir; reg.register_tool(e); }
}

// ---- entry ----
int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);   // before the transport touches curl

    std::string home_flag, config_flag;
    std::vector<std::string> msg_words;
    bool after_dd = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (after_dd) msg_words.push_back(a);
        else if (a == "--") after_dd = true;
        else if (a == "--home" && i + 1 < argc) home_flag = argv[++i];
        else if (a == "--config" && i + 1 < argc) config_flag = argv[++i];
        else config_flag = a;
    }
    // config.yaml beside the binary (see dd_tui --init), not the Python Daedalus's ~/.daedalus
    std::string why;
    const ddcore::Home home = ddcore::resolve_home(home_flag, config_flag, &why);
    if (home.root.empty()) { std::cerr << why << "\n"; return 2; }
    ddcore::set_ariadne_home_override(home.root.string());
    const std::string config_path = config_flag.empty() ? home.config().string() : config_flag;

    ddcore::Config cfg{ddcore::Json{}};
    try { cfg = ddcore::load_config(config_path); }
    catch (const std::exception& ex) { std::cerr << "config: " << ex.what() << "\n"; }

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
    if (const char* v = std::getenv("DD_MAX_TURNS")) {
        try { mt = std::stoll(v); } catch (...) { mt = 0; }   // a bad value falls back to the default
    }
    else { long long t = cfg.get_int("agent.max_turns"); mt = t; }
    int max_iterations = (mt > 0) ? (int)mt : 90;

    if (base_url.empty()) { std::cerr << "no model.base_url in config and DD_BASE_URL unset\n"; return 2; }

    dd::tools::ToolRegistry reg;
    register_fs_tools(reg);

    // The real transport, not a second one: this binary used to carry its own single-shot
    // curl call, so a 429, a dropped socket or a restarting server ended a headless run that
    // the TUI would have survived. One mechanism, both binaries.
    dd::agent::HttpLLM llm;
    llm.base_url = base_url;
    llm.model = model;
    llm.api_key = api_key;
    // App attribution, same policy as the screen: the Referer URL is what a provider that files
    // usage by app keys an app on, so an un-attributed headless run is the one that shows up as
    // "Unknown". Ariadne names itself on such an endpoint; a local llama-server gets nothing.
    llm.attribution = dd::agent::attribution_from_config(cfg, base_url);
    llm.stall_timeout_s = 120;   // the old client's wall clock; now a "no bytes" guard
    if (cfg.has("agent.retry.attempts")) llm.retry_attempts = std::max(1, static_cast<int>(cfg.get_int("agent.retry.attempts")));
    if (cfg.has("agent.retry.budget_ms")) llm.retry_budget_ms = static_cast<double>(cfg.get_int("agent.retry.budget_ms"));
    if (cfg.has("agent.retry.retry_after_cap_ms"))
        llm.retry_after_cap_ms = static_cast<double>(cfg.get_int("agent.retry.retry_after_cap_ms"));
    if (cfg.has("agent.retry.retry_after_total_ms"))
        llm.retry_after_total_ms = static_cast<double>(cfg.get_int("agent.retry.retry_after_total_ms"));
    // Env overrides take precedence over config.yaml.
    auto parse_env_int = [](const char* key, int min_val, int& out) {
        const char* v = std::getenv(key);
        if (!v || !*v) return false;
        char* end = nullptr;
        errno = 0;
        const long long parsed = std::strtoll(v, &end, 10);
        if (errno != 0 || end == v || *end != '\0' || parsed < min_val || parsed > INT_MAX) return false;
        out = static_cast<int>(parsed);
        return true;
    };
    if (int iv = 0; parse_env_int("DD_WIRE_ATTEMPTS", 1, iv)) llm.retry_attempts = iv;
    if (int iv = 0; parse_env_int("DD_WIRE_BUDGET_MS", 0, iv)) llm.retry_budget_ms = static_cast<double>(iv);
    if (int iv = 0; parse_env_int("DD_WIRE_CAP_MS", 0, iv)) llm.retry_after_cap_ms = static_cast<double>(iv);
    llm.on_wait = [](long status, long retry_after_s, double ms, const std::string& why) {
        if (ms <= 0.0) return;
        std::fprintf(stderr, "ariadne-agent: %ld, the server asked for %lds, waiting %.0fs%s%s\n", status, retry_after_s,
                     ms / 1000.0, why.empty() ? "" : " — ", why.c_str());
    };

    dd::agent::Agent agent;
    agent.model = model;
    agent.max_iterations = max_iterations;
    agent.quiet_mode = true;
    agent.registry = &reg;
    agent.llm = &llm;

    // the same ledger the TUI keeps: the plan rides the ephemeral prompt, not the tape
    dd::tools::TodoStore todos;
    {
        auto j = [](Json v) { return std::make_shared<Json>(std::move(v)); };
        ToolEntry e;
        e.name = "todo";
        Json item = json_obj({{"id", j(json_obj({{"type", j(json_str("string"))}}))},
                              {"content", j(json_obj({{"type", j(json_str("string"))}}))},
                              {"status", j(json_obj({{"type", j(json_str("string"))},
                                                     {"enum", j(json_arr({j(json_str("pending")), j(json_str("in_progress")), j(json_str("completed")), j(json_str("cancelled"))}))}}))}});
        Json props = json_obj({{"todos", j(json_obj({{"type", j(json_str("array"))}, {"items", j(std::move(item))}}))},
                               {"merge", j(json_obj({{"type", j(json_str("boolean"))}}))}});
        e.schema = json_obj({{"description", j(json_str("Work ledger for a multi-step task. Write the plan before acting, "
                                                        "update statuses as you go; omit todos to read the list back. "
                                                        "merge=true updates only the items named. The list comes back in "
                                                        "this tool's result and, while anything is open, as the head of the "
                                                        "working context: the first copy of an epoch is the whole list, "
                                                        "later ones only what moved, and a higher revision wins. Re-write "
                                                        "the list if it is gone."))},
                             {"parameters", j(json_obj({{"type", j(json_str("object"))}, {"properties", j(std::move(props))}}))}});
        e.handler = [&todos, &agent](const Json& a) {
            const Json* t = json_get(a, "todos");
            const Json* m = json_get(a, "merge");
            const bool merge = dd::tools::todo_merge_flag(m);
            const std::string r = dd::tools::todo_tool(t ? *t : Json{}, merge, todos);
            const auto inj = todos.format_for_injection();
            agent.ephemeral_system_prompt = inj ? *inj : "";
            return r;
        };
        reg.register_tool(e);
    }

    {
        // Sub-agents: the headless run delegates exactly like the screen does —
        // a child is a fresh agent loop with its own transcript and this run's wire.
        // The slot gate is here too: a batch starts only when the engine has a slot for it.
        ToolEntry e;
        e.name = "delegate_task";
        e.schema = dd::tools::delegate_tool_schema();
        dd::tools::DelegateToolDeps deps;
        deps.parent = &agent;
        deps.transport = &llm;
        deps.workspace_hint = std::filesystem::current_path().string();
        if (const Json* d = cfg.get_list("command_denylist"); d && d->type == Json::Arr)
            for (const auto& sp : d->arr)
                if (sp && sp->type == Json::Str) deps.shell_policy.extra_deny.push_back(sp->str);
        auto slot_ep = std::make_shared<dd::context::Endpoint>(base_url);   // shared: the depot is joined after this frame
        deps.free_slots = [slot_ep] {
            const std::vector<dd::context::Endpoint::Slot> s = slot_ep->slots();
            if (s.size() < 2) return -1;
            const int m = slot_ep->main_slot();
            int taken = 0;
            for (const auto& sl : s)
                if (sl.busy || sl.id == m) ++taken;
            return static_cast<int>(s.size()) - taken;
        };
        e.handler = dd::tools::make_delegate_tool(deps);
        reg.register_tool(e);
    }
    {
        // Native vision, same shape as the screen's registration.
        ToolEntry e;
        e.name = "view_image";
        e.schema = dd::tools::vision_tool_schema();
        e.handler = dd::tools::make_vision_tool();
        reg.register_tool(e);
    }

    std::string user_message;
    if (!msg_words.empty()) {
        for (size_t i = 0; i < msg_words.size(); ++i) { if (i) user_message += " "; user_message += msg_words[i]; }
    } else {
        std::string line;
        while (std::getline(std::cin, line)) { if (!user_message.empty()) user_message += "\n"; user_message += line; }
    }

    if (user_message.empty()) { std::cerr << "empty user message\n"; return 1; }

    // The identity the upstream will file this run under, when there is one: an operator who
    // sees "Unknown" in a provider's app list reads here whether the headers are even going out.
    std::cout << "[base=" << base_url << " model=" << model << " turns=" << max_iterations;
    if (!llm.attribution.referer.empty())
        std::cout << " app=" << llm.attribution.title << "@" << llm.attribution.referer;
    std::cout << "]\n";
    // A transport failure is a fact about the endpoint, not a reason to abort. Left
    // uncaught it reaches std::terminate — the process dies with SIGABRT and the
    // caller (an installer's smoke step, a script, a test) reads 134 and cannot tell
    // "the endpoint refused" from "the binary is broken".
    std::string final;
    try {
        final = agent.run(user_message);
    } catch (const std::exception& ex) {
        std::cerr << "agent: " << ex.what() << "\n";
        return 1;
    }
    std::cout << "=== final (" << agent.api_call_count << " LLM calls) ===\n" << final << "\n";
    return 0;
}
