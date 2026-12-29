// tests/config_test.cpp — verify the YAML config loader against tests/fixtures/config.yaml (DD_FIXTURES overrides the folder).
#include "dd/core/config.hpp"
#include "dd/core/json.hpp"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
using namespace dd;
using namespace dd::core;
using dd::core::Json;

static int failures = 0;

#define CHECK(cond, what)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            ++failures;                                               \
            std::cerr << "FAIL: " << what << " @ " << __LINE__ << "\n"; \
        }                                                             \
    } while (0)

int main() {
    const char* fx = std::getenv("DD_FIXTURES");   // the test runs from the repo root
    Config c = load_config(std::string(fx && *fx ? fx : "tests/fixtures") + "/config.yaml");

    // version
    CHECK(c.get_int("_config_version") == 16, "_config_version==16");

    // model map + nested scalars
    CHECK(c.get_map("model") != nullptr, "model is a map");
    CHECK(c.get_string("model.name") == "example-model-q4", "model.name");
    CHECK(c.get_string("model.provider") == "custom", "model.provider==custom");
    CHECK(c.get_string("model.base_url") == "http://127.0.0.1:8080/v1", "model.base_url");

    // empty inline collections
    const Json* toolsets = c.get_list("toolsets");
    CHECK(toolsets && toolsets->arr.size() == 0, "toolsets empty list");
    const Json* fb = c.get_list("fallback_providers");
    CHECK(fb && fb->arr.size() == 0, "fallback_providers empty list");
    CHECK(c.get_map("honcho") != nullptr, "honcho empty map");

    // agent scalars
    CHECK(c.get_int("agent.max_turns") == 400, "agent.max_turns==400");
    CHECK(c.get_bool("agent.tool_use_enforcement") == true, "agent.tool_use_enforcement true");

    // nested double
    CHECK(c.get_double("compression.watermarks.high") == 0.88, "compression.watermarks.high==0.88");
    CHECK(c.get_double("compression.threshold") == 0.83, "compression.threshold==0.83");

    // block list of 4
    const Json* always = c.get_list("tool_search.always_load");
    CHECK(always && always->arr.size() == 4, "tool_search.always_load size 4");

    // skills.external_dirs block list of 1
    const Json* ext = c.get_list("skills.external_dirs");
    CHECK(ext && ext->arr.size() == 1, "skills.external_dirs size 1");
    CHECK(ext && ext->arr.size() == 1 && ext->arr[0]->str == "/opt/skills/extra",
          "skills.external_dirs[0]");

    // nested map under mcp_servers
    CHECK(c.get_map("mcp_servers.memory.tools") != nullptr, "mcp_servers.memory.tools map");

    // multi-line double-quoted description with \u escapes + line continuation
    std::string search = c.get_string("mcp_servers.search.description");
    CHECK(search.find("SEARCH") != std::string::npos, "search desc has SEARCH");
    CHECK(search.find("arXiv") != std::string::npos, "search desc has arXiv (after the line continuation)");
    CHECK(search.find("arXiv, reports") != std::string::npos, "line continuation joins without a space");
    CHECK(search.find("\xE2\x80\x94") != std::string::npos, "search desc has em-dash");

    // single-line \u description
    std::string quant = c.get_string("mcp_servers.quant.description");
    CHECK(quant.find("QUANT") != std::string::npos, "quant desc has QUANT");
    CHECK(quant.find("\xE2\x80\x94") != std::string::npos, "quant desc has em-dash");

    // flow collections, per-tool switch, enabled flags
    CHECK(c.get_string("agent.system_prompt").empty() && c.get_map("agent") != nullptr, "empty system prompt");
    const Json* disabled = c.get_list("skills.disabled");
    CHECK(disabled && disabled->arr.size() == 3 && disabled->arr[1]->str == "beta" && disabled->arr[2]->str == "gamma", "flow list with mixed quoting");
    CHECK(c.get_int("providers.custom.options.timeout") == 30, "flow map value");
    CHECK(c.get_bool("mcp_servers.memory.enabled"), "mcp server enabled");
    CHECK(!c.get_bool("mcp_servers.quant.enabled"), "mcp server disabled");
    CHECK(c.get_string("mcp_servers.memory.tools.memory_prune.enabled") == "false", "per-tool switch");
    CHECK(c.get_string("model.api_key").empty(), "empty quoted scalar");
    CHECK(c.get_string("model.name") == "example-model-q4", "trailing comment after a plain scalar");

    // misc scalars
    CHECK(c.get_string("terminal.backend") == "local", "terminal.backend==local");
    CHECK(c.get_string("timezone") == "", "timezone empty");

    // a couple of top-level maps exist
    CHECK(c.get_map("providers") != nullptr, "providers map");
    CHECK(c.get_map("skills") != nullptr, "skills map");
    CHECK(c.has("model"), "has model");
    CHECK(!c.has("model.does_not_exist"), "no bogus key");

    // trailing comments: after quoted values, on a key that opens a block
    {
        Config t(parse_yaml(
            "model:\n"
            "  api_key: \"\"        # none needed\n"
            "  name: 'it''s'      # quoted, with an escaped quote\n"
            "  base_url: http://h:1/v1#frag   # '#' inside a word stays\n"
            "  note: it's fine    # an apostrophe mid-word is text\n"
            "  color: \"#B026FF\"   # '#' inside quotes stays\n"
            "mcp_servers:        # a block follows\n"
            "  mz:\n"
            "    tools:          # per-tool switch\n"
            "      prune: {enabled: false}  # flow map\n"
            "deny: []            # empty list\n"
            "after: 1\n"));
        CHECK(t.get_string("model.api_key") == "", "comment after \"\"");
        CHECK(t.get_string("model.name") == "it's", "comment after ''");
        CHECK(t.get_string("model.base_url") == "http://h:1/v1#frag", "# inside a word");
        CHECK(t.get_string("model.note") == "it's fine", "apostrophe mid-word");
        CHECK(t.get_string("model.color") == "#B026FF", "# inside quotes");
        CHECK(t.get_string("mcp_servers.mz.tools.prune.enabled") == "false", "comment on a block key");
        const Json* deny = t.get_list("deny");
        CHECK(deny && deny->type == Json::Arr && deny->arr.empty(), "comment after []");
        CHECK(t.get_int("after") == 1, "keys after the block survive");
    }

    // Wrapped inline collections: a list or map that does not close on its line continues on the
    // next, deeper-indented lines, and everything written below it survives.
    {
        Config t(parse_yaml(
            "languages:\n"
            "  cpp:\n"
            "    keywords: [if, else, for, while,\n"
            "               return, break]\n"
            "    types: [int, char]\n"
            "    block_comment: {open: \"/*\",\n"
            "                    close: \"*/\"}\n"
            "  rust:\n"
            "    keywords: [fn, let]\n"
            "after: 1\n"));
        const Json* kw = t.get_list("languages.cpp.keywords");
        CHECK(kw && kw->type == Json::Arr && kw->arr.size() == 6, "wrapped list carries all six words");
        if (kw && kw->arr.size() == 6) {
            bool has_ret = false, has_brk = false;
            for (const auto& w : kw->arr)
                if (w && w->type == Json::Str) {
                    if (w->str == "return") has_ret = true;
                    if (w->str == "break") has_brk = true;
                }
            CHECK(has_ret && has_brk, "the wrapped tail's words are in the list");
        }
        const Json* ty = t.get_list("languages.cpp.types");
        CHECK(ty && ty->arr.size() == 2, "the key after a wrapped list survives");
        CHECK(t.get_string("languages.cpp.block_comment.open") == "/*", "wrapped flow map opens");
        CHECK(t.get_string("languages.cpp.block_comment.close") == "*/", "wrapped flow map closes");
        CHECK(t.get_list("languages.rust.keywords") != nullptr, "the language after a wrapped list survives");
        CHECK(t.get_int("after") == 1, "keys after the whole block survive");
    }

    // A `[` that never closes and whose next line is a sibling key at the same indent is no
    // wrap: the value stays a string and the map keeps going. Pinned so the fold cannot widen.
    {
        Config t(parse_yaml(
            "a:\n"
            "  keywords: [if, else\n"
            "  other: kept\n"));
        CHECK(t.get_string("a.other") == "kept", "an unterminated list does not eat its sibling");
    }

    // Multiline quoted scalars: '#' on a continuation line is literal text when the quote
    // closes on that same line. Pinned after the 2026-12-26 audit regression (23b7bf6),
    // where strip_comment() ran per continuation line without quote context, cut the
    // closing quote, and folded the rest of the file into the scalar — mcp_servers and
    // everything after it vanished with no error at all.
    {
        Config t(parse_yaml(
            "agent:\n"
            "  system_prompt: 'First line\n"
            "    This contains # literal text and closes here'\n"
            "  retry:\n"
            "    attempts: 9\n"
            "memory:\n"
            "  turn_recall: true\n"
            "skills:\n"
            "  enabled: true\n"
            "mcp_servers:\n"
            "  mazemaker:\n"
            "    enabled: true\n"
            "    url: http://127.0.0.1:8765/mcp\n"));
        CHECK(t.get_string("agent.system_prompt").find("# literal") != std::string::npos,
              "the # inside the quoted scalar stays");
        CHECK(t.get_int("agent.retry.attempts") == 9, "retry survives a # in a quoted continuation");
        CHECK(t.get_bool("memory.turn_recall"), "memory survives a # in a quoted continuation");
        CHECK(t.get_bool("skills.enabled"), "skills survives a # in a quoted continuation");
        CHECK(t.get_bool("mcp_servers.mazemaker.enabled"), "mcp_servers survives a # in a quoted continuation");
        CHECK(t.get_string("mcp_servers.mazemaker.url") == "http://127.0.0.1:8765/mcp", "the url survives");
    }
    {
        Config t(parse_yaml(
            "agent:\n"
            "  system_prompt: \"First line\n"
            "    This contains # literal text and closes here\"\n"
            "memory:\n"
            "  turn_recall: true\n"));
        CHECK(t.get_bool("memory.turn_recall"), "memory survives a # in a double-quoted continuation");
    }

    // Comment lines inside a wrapped flow collection are not part of the value: a pure '#'
    // line is skipped, and a mid-line '#' after a value is a comment — either way the
    // collection stays intact and the keys below it survive.
    {
        Config t(parse_yaml(
            "languages:\n"
            "  cpp:\n"
            "    keywords: [if, else,\n"
            "      # a comment inside the flow\n"
            "      return, break]  # trailing comment\n"
            "    types: [int]\n"
            "after: 1\n"));
        const Json* kw = t.get_list("languages.cpp.keywords");
        CHECK(kw && kw->type == Json::Arr && kw->arr.size() == 4,
              "comment lines inside a wrapped list do not eat it");
        if (kw && kw->arr.size() == 4) {
            bool has_ret = false, has_brk = false;
            for (const auto& w : kw->arr)
                if (w && w->type == Json::Str) {
                    if (w->str == "return") has_ret = true;
                    if (w->str == "break") has_brk = true;
                }
            CHECK(has_ret && has_brk, "the tail after the comments is in the list");
        }
        CHECK(t.get_list("languages.cpp.types") != nullptr, "the key after the wrapped list survives");
        CHECK(t.get_int("after") == 1, "keys after the whole block survive");
    }

    // A block scalar orphans its content: the parser must say so, not drop the rest silently.
    {
        bool threw = false;
        try {
            parse_yaml(
                "agent:\n"
                "  system_prompt: |\n"
                "    line one\n"
                "    line two\n"
                "memory:\n"
                "  turn_recall: true\n");
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw, "a block scalar throws instead of silently dropping the rest");
    }

    if (failures == 0) {
        std::cout << "all config tests passed\n";
        return 0;
    }
    std::cout << failures << " config test failures\n";
    return 1;
}
