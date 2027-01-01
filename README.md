# ARIADNE
### A C++20 agent harness built to outgrow its own assumptions.

<p align="center">
  <img src="ariadne.png" alt="Ariadne" width="88%">
</p>

<p align="center">
  <strong>One native binary. A live inference engine. A context architecture that knows when to forget.</strong><br>
  <em>Not another wrapper around a wrapper. A working systems substrate for agents that must survive contact with reality.</em>
</p>

<p align="center">
  <code>C++20</code> · <code>g++</code> · <code>Make</code> · <code>libcurl</code> · <code>llama.cpp-compatible API</code>
</p>

---

**Start here:** [`docs/OVERVIEW.md`](docs/OVERVIEW.md) — Ariadne from the inside out, one page, core first.

## What is Ariadne?

Ariadne is a native C++20 agent harness built around a deceptively simple idea:

**An agent should be more than a conversation loop surrounded by tools.**

It should be an execution system with explicit state, controlled context, persistent knowledge, predictable tool behavior, and an inference layer that can be replaced without rebuilding everything around it.

Ariadne is a native C++20 port of the Python Daedalus agent, developed into an independent systems architecture.

It combines:

- A real agent execution loop.
- Live OpenAI-compatible inference.
- Runtime-discovered Model Context Protocol (MCP) tools.
- Native filesystem and terminal operations.
- An append-oriented context tape designed for inference-prefix reuse.
- Explicit context epochs and watermark-driven rebasing.
- External long-term memory through MazeMaker.
- Knowledge routing and adaptive skill discovery.
- A concurrent, cell-diff terminal interface.
- Instrumentation across inference, context, tools, and execution.

No Python runtime is required to execute the native agent.

The model remains replaceable. The inference endpoint remains replaceable. The knowledge system remains external. The execution state remains explicit.

Ariadne is not another attempt to build the largest agent framework.

**It is an attempt to build a better execution substrate.**

## The architectural idea

Most agent frameworks start with a conversation and progressively attach more machinery to it.

Ariadne takes a different approach.

The execution loop is the center. Everything else exists to control what enters that loop, how work progresses, and what survives after a turn ends.

```mermaid
flowchart TB
    OP["Operator"] --> UI["TUI / CLI"]
    UI --> AGENT["Native Agent Runtime"]

    AGENT --> KNOW["Knowledge Router"]
    AGENT --> TAPE["Context Engine"]
    AGENT --> TOOLS["Tool Registry"]
    AGENT --> WIRE["Inference Transport"]

    KNOW --> LOCAL["Local Skills & Catalogues"]
    KNOW --> MAZE["MazeMaker Memory"]

    TAPE --> EPOCH["Context Epochs"]
    EPOCH --> PREFIX["Stable Prompt Prefix"]
    EPOCH --> REBASE["Watermark-driven Rebase"]

    TOOLS --> FS["Filesystem"]
    TOOLS --> SHELL["Terminal"]
    TOOLS --> MCP["MCP Servers"]

    WIRE <--> LLM["Inference Endpoint"]

    AGENT --> SOAK["Background Memory Soak"]
    SOAK --> MAZE

    style AGENT fill:#241b38,stroke:#bf9cff,color:#fff
    style TAPE fill:#172b3b,stroke:#6dd6ff,color:#fff
    style MAZE fill:#20352b,stroke:#8be0a2,color:#fff
```

The architecture has four primary responsibilities:

| Component | Responsibility |
|---|---|
| Agent Runtime | Executes tasks, coordinates tools, manages turns |
| Context Engine | Controls prompt construction, reuse, and rebasing |
| Knowledge Router | Finds relevant skills and prior experience |
| Inference Transport | Communicates with replaceable model endpoints |

The TUI, filesystem, MCP integration, learning system, and external memory extend these responsibilities without replacing the central execution model.

---

## 1. The execution engine

At the heart of Ariadne is one execution loop: `Agent::run`.

It handles the complete interaction between the operator, the model, and the available tools.

```mermaid
sequenceDiagram
    actor Human
    participant Agent as Agent Runtime
    participant Knowledge as Knowledge Router
    participant Tape as Context Engine
    participant LLM as Inference
    participant Tools as Tool Registry
    participant Memory as MazeMaker

    Human->>Agent: Submit task
    Agent->>Knowledge: Resolve relevant knowledge
    Knowledge-->>Agent: Skills and memory pointers

    Agent->>Tape: Render current context
    Tape-->>Agent: Stable prefix + new material

    Agent->>LLM: Send inference request
    LLM-->>Agent: Stream response

    alt Tool call requested
        Agent->>Tools: Validate and execute
        Tools-->>Agent: Bounded execution result
        Agent->>Tape: Append tool exchange
        Agent->>LLM: Continue execution
    else Final answer
        Agent-->>Human: Deliver result
    end

    par Background persistence
        Agent->>Memory: Persist completed experience
    end
```

The same `Agent::run` implementation powers both the interactive TUI and the headless agent executable.

There is no second orchestration framework hiding behind the interface.

The model requests a tool. The runtime validates and executes it. The result returns to the model. The execution continues until completion or an explicit stopping condition.

This separation keeps the execution model independent of the presentation layer.

### What the runtime actually does

- Streams reasoning and answer deltas.
- Validates and dispatches tool calls.
- Handles multiple execution cycles within one task.
- Limits tool output before it enters the context.
- Accounts for omitted bytes and lines.
- Applies transport retries only where replay is safe.
- Prevents an already-delivered partial answer from being blindly replayed.
- Persists completed experience asynchronously.

A failed request and a failed execution are not necessarily the same thing.

Ariadne distinguishes failures before a response begins from interruptions after output has already reached the caller.

That distinction matters when an agent is doing real work.

---

## 2. Context engineering: a managed data plane

A large context window is not a memory architecture.

It is temporary working capacity.

Ariadne's Context Engine treats context as a managed execution resource rather than an ever-growing transcript.

Its central mechanism is the **context tape**.

Instead of reconstructing the entire prompt for every request, Ariadne maintains a stable serialized prefix within an execution epoch and appends subsequent material.

```mermaid
flowchart TD
    START["New execution epoch"] --> RENDER["Render context"]
    RENDER --> PREFIX["Stable serialized prefix"]

    PREFIX --> APPEND["Append new messages"]
    APPEND --> KV["Inference KV / Prefix Cache"]

    KV --> CHECK{"Watermark reached?"}

    CHECK -->|No| APPEND
    CHECK -->|Yes| PREPARE["Prepare next epoch"]

    PREPARE --> REBASE["Reconstruct working context"]
    REBASE --> RENDER

    MEMORY["External memory"] --> REBASE
    LEDGER["Current-turn ledger"] --> REBASE
    TOOLS["Bounded tool results"] --> APPEND
```

### Why epochs?

An execution epoch represents a period during which the serialized context prefix remains stable.

Within that epoch:

1. The initial context is rendered.
2. New messages are appended.
3. Existing serialized content is preserved.
4. The inference backend can reuse its cached prefix.

When a configured watermark is reached, Ariadne prepares a new epoch and reconstructs the working context from explicit state.

This avoids treating the entire conversation history as indispensable working material.

### Rebase invariants

- **Render once, append thereafter.** Preserve the previous request as an exact prefix wherever the execution state permits.
- **Rebase from explicit state.** Reconstruct from the current question, rebase anchor, current-turn ledger, retrieved memory, and protected recent context.
- **No mandatory summarization dependency.** The rebase path does not require a generated conversation summary.
- **Protect active work.** Older complete tool groups yield before the newest working group.
- **Account for truncation.** Context and tool-output cuts are observable, not silent.
- **Endpoint capabilities are read, not assumed.** Image parts ride the wire only where the server's `/props` says it decodes them; elsewhere they are dropped with a marker in the message itself, and the tape keeps its image references, so a restart with vision re-arms them without a re-read. Compression watermarks scale against the KV pool the server reports — the engine's real shared cache — not a fixed token guess.
- **Separate memory from machine state.** Live commands describe the current environment; external memory describes previous experience.

### Prefix reuse in practice

The supplied Strata measurements using Qwen3.8-Flash-Next IQ1_M recorded:

| Experiment | Observed result |
|---|---:|
| Prompt reuse across 11 calls / 3 turns | 88% |
| First call after a prewarmed rebase | 99.1% |

These are measurements from a specific configuration, not universal guarantees.

The important architectural property is that prefix reuse is deliberately supported by the execution model rather than left entirely to chance.

---

## 3. Knowledge routing and persistent memory

Ariadne separates three things that agent frameworks frequently conflate:

- What the agent currently knows about its environment.
- What it should retrieve for the current task.
- What it has learned from previous execution.

The Knowledge Router handles the second.

MazeMaker provides the external memory system.

Local catalogues provide fast access to skills and curated knowledge.

```mermaid
flowchart TD
    EVENT["New turn / tool shift / failure / stall"]
    EVENT --> QUERY["Query distillation"]

    QUERY --> LOCAL["Local BM25F retrieval"]
    QUERY --> REMOTE["MazeMaker recall"]

    LOCAL --> POLICY["Evidence and relevance policy"]
    REMOTE --> POLICY

    POLICY --> POINTERS["Relevant knowledge pointers"]
    POINTERS --> OPEN["Explicitly open selected material"]

    OPEN --> EXEC["Agent execution"]
    EXEC --> JOURNAL["Background learning journal"]

    JOURNAL --> PRIORS["Updated retrieval priors"]
    PRIORS --> LOCAL
```

### Local knowledge

The local catalogue combines:

- Built-in skill directories.
- Configured external skill directories.
- MazeMaker skill records.
- Curated memory cards.

Retrieval uses weighted BM25F ranking across names, tags, groups, and descriptive fields.

Rather than dumping an entire skill library into every prompt, Ariadne offers relevant pointers and opens material when needed.

### External memory

MazeMaker is the persistent knowledge layer.

Completed turns and selected reasoning are sent through a background memory-soak process. Relevant memories can subsequently be retrieved and incorporated into future execution.

The work ledger is memory too. Every state the plan reaches is written to the maze as a revision of its own (`ariadne:plan:<session>:<rev>`, chained to the turn that was newest when the list moved), so a plan outlives the window, the process and the session: the next run reads the newest revision back and continues the work instead of starting from an empty list. The plan is also part of the turn's recall query, so the one slow lookup per turn is asked about the work in flight and not only about the sentence that arrived.

This allows the working context to remain bounded without making previous experience disposable.

### Learning from execution

The background learning journal records what was offered and what was actually opened.

It can update retrieval priors and draft skills from recurring failures.

Learned skills remain traceable and probationary. Their lifecycle includes provenance and retirement through tombstones rather than silent deletion.

The result is a separation between immediate execution and longer-term knowledge formation.

**The context window is where work happens. Memory is where experience survives.**

---

## 4. Native concurrency and the rendering pipeline

Ariadne's UI is not a terminal repaint loop.

It is a separate rendering system with explicit ownership and bounded event hand-off.

The architecture separates lifecycle events from streaming bytes.

```mermaid
flowchart LR
    AGENT["Agent Thread"] --> RING["Fixed-slot Event Ring"]
    AGENT --> BUFFER["Producer-owned Stream Buffer"]

    WORKER["Background Workers"] --> RING

    RING --> CLAIM["Render Thread Claims Events"]
    BUFFER --> SNAPSHOT["Published Byte Snapshot"]

    CLAIM --> SCENE["Scene State"]
    SNAPSHOT --> SCENE

    SCENE --> CANVAS["Cell Canvas"]
    CANVAS --> DIFF["Frame Diff"]
    DIFF --> TERMINAL["Changed Terminal Cells"]
```

### Concurrency model

The implementation uses:

- Fixed-slot event rings.
- Atomic ownership publication.
- Producer-owned streaming buffers.
- Published-length snapshots.
- Atomic interruption signaling.
- Explicit overflow and dropped-byte accounting.

The request and rendering paths avoid conventional C++ mutex-based hand-off.

This is not a claim that the entire program is universally lock-free: the gateway uses kernel-level file locks for specific cross-process file operations.

The distinction is deliberate.

Synchronization should exist where shared state requires it, not become an automatic tax on every token.

### Measured event hand-off

A recorded 200-delta streaming experiment showed:

| Implementation | Hand-off allocations |
|---|---:|
| Previous queue path | 214 |
| Fixed-slot publication path | 0 |

The renderer also uses runtime-selected SIMD implementations for cell-diff and text-width operations:

- AVX-512
- AVX2
- Scalar fallback

OpenMP is used for sufficiently large rendering and indexing workloads, while smaller workloads remain serial.

---

## 5. The terminal interface

The TUI is a native terminal application built around a cell canvas, widgets, scene state, and frame differences.

It includes:

- Double-buffered rendering.
- Live reasoning and answer cards.
- Markdown answers: headings, lists, quotes, tables and boxed, highlighted code.
- One-click copy on every box (a code block copies just the code) and clipboard paste.
- Tool execution cards.
- UTF-8 input and line editing.
- Command history and bracketed paste.
- Mouse-wheel support.
- Tabs in the main panel's top border: the conversation, **C++** (the engine's own slots, counters and
  tokens per second, and the harness's tape and rings), **Agents** (every `delegate_task` child at once, tiled,
  one slot each; click a tile to zoom it) and **Options**. Switch with alt-1…4, F1…F4, a click on the border,
  or `/tab`.
- Terminal restoration.
- Runtime syntax highlighting.
- Theme reconciliation using WCAG relative luminance.
- Performance and context instrumentation.

### Operational commands

The interactive interface exposes commands including:

| Command | Purpose |
|---|---|
| `/context` | Inspect context state |
| `/rebase` | Trigger context reconstruction |
| `/resume` | Resume execution |
| `/plan` | Inspect planning state |
| `/learn` | Inspect learning behavior |
| `/reasoning` | Configure reasoning |
| `/effort` | Adjust reasoning effort |
| `/verbose` | Inspect execution instrumentation |

### Observability

Verbose mode exposes information that would otherwise remain invisible inside an agent framework:

- HTTP status and retry count.
- Waiting time.
- Input and output tokens.
- Cached prompt tokens.
- Context epoch.
- Tape message count.
- Ledger revision.
- Rebase history.

The goal is simple: make expensive or unexpected behavior inspectable while the system is running.

---

## 6. Inference: bring your own engine

Ariadne communicates with OpenAI-compatible inference endpoints.

The inference backend is not the agent architecture.

This means the same execution system can operate against different providers and local inference engines without changing its core tool, context, or knowledge architecture.

Supported deployment patterns include:

- Local llama.cpp servers.
- Strata-compatible endpoints.
- OpenAI-compatible remote providers.
- Other compatible inference services.

### The local stack: `ariadne limbo`

`ariadne limbo` owns the machine's own inference servers, a port of the Python Daedalus doctor (`src/limbo/`). `setup` clones and builds the adaptive-KV llama.cpp fork (CUDA when `nvcc` is there, else the CPU) and fetches the models, through the `hf` CLI or, without it, over HTTPS into `<home>/models`. `start [dense|a3b|strata]` brings up the main server, waits for `/health` 200 from its own process, and only then the helper; `stop`, `restart`, `pause`, `resume`, `status`, `logs`, `command` (the exact launch line), `watch` (restart when generation throughput collapses) and `bench` (decode, prefill, TTFT, cache reuse and VRAM over the real HTTP API, written as a report under `<home>/bench/results`) follow. `stack.conf`, `run/` and `logs/stack/` live in the ariadne home; a `stack.conf` the Python doctor left in `~/.daedalus` is imported once. The `limbo` profile serves through limbo-engine, the engine at https://github.com/ITERFORM/Limbo (AGPL-3.0-or-later, or a commercial license from ITERFORM); `setup` builds it from the clone at `LIMBO_DIR` and, for that profile, prints the `git clone` command when the tree is missing. `setup` finds `nvcc` where NVIDIA's packages put it, not only on `PATH` (`$CUDA_HOME`, `$CUDA_PATH`, `PATH`, then `/usr/local/cuda`, `/opt/cuda` and the newest `/usr/local/cuda-X.Y`; `$NVCC` names one), says its release (limbo-engine is C++20 and needs CUDA 12 or newer), builds llama.cpp and limbo-engine with that compiler, and shows what the tree chose to build for: limbo-engine's `make cuda-info` weighs the GPUs `nvidia-smi` reports against the architectures its kernels and that `nvcc` support, and a machine it will not build for (a GPU older than `sm_80`) stops the `limbo` profile with the reason.

`setup --afe` builds the llama.cpp fork and fetches only mazemaker's AFE model, not the stack's own models (tens of GB); mazemaker's Pro upgrade uses it. `tune [main|afe]` sizes `stack.conf` for this card by measuring it, in place of an external llama-specbench sweep. `tune main` starts the server at the configured `MAIN_CTX` and at halves of it (down to 16384) until one loads and fits the card with a reserve (`--reserve MIB`, default 1024), then, with a draft model configured, at the other `MAIN_DRAFT_N_MAX` values at that context, and writes the largest context with the fastest draft; a context of 32768 or less gets no KV staging pool. `tune afe` finds, by binary search, the fewest `AFE_N_CPU_MOE` (MoE expert layers kept on the CPU) that load and fit, and sets `AFE_VRAM_BLOCK_MIB` from what it measured. It is one model load per candidate, refuses while anything is serving (never two models), stops what it started, keeps `stack.conf.bak-<time>`, writes the rows to `<home>/bench/tune-<target>-<time>.json`, and with `--dry-run` writes nothing. `make tune-probe` drives both against a fake server (`tests/fake_llama_server.py`: no GPU, no model); it has not yet been run on a real card.

`ariadne limbo afe` serves mazemaker's extraction model on :8888 and is never a second model on the card: it refuses beside main/aux/vis or on a card already above `AFE_VRAM_BLOCK_MIB`, and `start` refuses while it serves. mazemaker's pod asks for it through a request file; a path unit calls `ariadne limbo afe wake`, which writes the reason for a refusal where the pod reads it, and `afe idle-check` stops it after `AFE_IDLE_SECONDS` unused (`src/limbo/afe.cpp`). On the development desktop the a3b launch line `ariadne limbo command a3b` prints is byte-identical to the Python doctor's.

### Reasoning control

Ariadne distinguishes reasoning effort from an explicit thinking-token budget.

The configured reasoning effort is passed when selected and supported by the endpoint's reported capabilities.

Available levels are discovered rather than blindly assumed.

The supported effort ladder includes:

`off → low → medium → high → xhigh → max → ultra`

An omitted reasoning preference does not automatically impose a token cap.

An explicit thinking budget is handled separately and applies to the harness's own engine-call shape rather than being injected into arbitrary remote `/v1` requests.

### Provider routing

Ariadne also supports passing additional request fields through `model.extra`.

For example, OpenRouter provider selection can be configured without hardcoding provider-specific behavior into the transport.

```yaml
model:
  extra:
    provider:
      only:
        - baidu/fp8
      allow_fallbacks: false
```

This requests the specified provider and refuses silent fallback.

The actual responding provider must still be verified from the response metadata.

Custom fields are merged into the outgoing request, while the harness retains control over its own fundamental request fields.

### App attribution

A provider that files usage by app keys the app on the URL in `HTTP-Referer` (OpenRouter's contract: `openrouter.ai/docs/app-attribution`).

Without that header the call belongs to the anonymous bucket such a provider's model pages show as "Unknown", and no app page exists for the harness at all. `X-OpenRouter-Title` only names the app and `X-OpenRouter-Categories` only files it in the marketplace; neither creates one on its own.

Ariadne names itself on an endpoint that files usage by app, so its traffic is filed under the public repository and shows up as `Ariadne` in the `cli-agent` category:

```yaml
model:
  referer: https://github.com/ITERFORM/ariadne   # the identifier; empty = no attribution header
  app_title: Ariadne                              # display name in the rankings
  app_categories: cli-agent                       # documented names only; others are dropped
  attribution: off                                # false | off | none = send none of them
```

The values above are the defaults, so an unconfigured OpenRouter run is already attributed.

An endpoint that does not file usage by app — a local llama-server, a LAN gateway — receives none of these headers: there is no app to be there, and a referer sent to every host the harness talks to is a disclosure rather than an identity.

The app's own page is `openrouter.ai/apps?url=<referer>`, and it exists only after a successful attributed request.

---

## 7. Tools, MCP, and execution boundaries

An agent capable of taking action needs explicit boundaries.

Ariadne provides native tools and runtime MCP discovery.

| Capability | Implementation |
|---|---|
| Filesystem | Native read, write, and directory listing |
| Terminal | Child-process execution with denylist guard |
| MCP | Runtime server discovery and schema registration |
| HTTP | URL safety checks and bounded response handling |
| Tool output | Bounded before entering context |
| Secrets | Long key-like tokens redacted from returned output |
| Skills | Provenance tracking and protected learned-skill lifecycle |

### Important security distinction

**The terminal tool is guarded, not sandboxed.**

A command denylist does not provide operating-system isolation.

Filesystem restrictions and URL validation are additional protections, not substitutes for a proper security boundary.

When running untrusted workloads, use OS-level isolation, least privilege, and an appropriately restricted execution environment.

### Gateway protection

The gateway also implements device-based authentication, replay protection, and identity checks before processing protected command bodies.

Handshake nonces are tracked to prevent replay.

These mechanisms are distinct from the ordinary agent tool loop.

---

## 8. Performance: measurements over adjectives

Ariadne is developed with a preference for measurable engineering improvements rather than architectural claims based on intuition.

The following results are recorded in the supplied project measurements.

| Experiment | Recorded result |
|---|---:|
| Context prefix reuse | 88% |
| Prewarmed epoch reuse | 99.1% |
| Avoided prompt tokens in large grep-output experiment | 12,944 |
| Net token reduction in two-place file edit | 22,277 |
| UI hand-off allocations across 200 deltas | 0 |
| Previous UI hand-off allocations | 214 |
| Knowledge tokenizer throughput | 33 → 80 MB/s |
| Local skill retrieval | 2–5 µs |
| Curated memory index build | 80 → 20 ms |
| Skill index build | 112 → 40 ms |

The tokenizer measurement was recorded on a Ryzen 7 3800X setup.

The measurements depend on their respective hardware, inference endpoint, model, input, corpus, and configuration.

They should be reproduced before being used as comparative benchmarks.

**Performance is an observed property of a particular execution, not a marketing guarantee.**

---

## 9. Build and run

### Requirements

- Linux development environment.
- GCC / `g++` with C++20 support.
- GNU Make.
- libcurl development headers and library.
- OpenSSL development headers and library (the products link `-lssl -lcrypto`).
- OpenMP support for targets that use indexing or skill components.
- A running OpenAI-compatible inference endpoint.

On Debian and Ubuntu that is `apt install git make g++ libcurl4-openssl-dev libssl-dev`.
The tree builds with `-Werror`; on a compiler it is not developed with, build with
`make WERROR=` (mazemaker's installer does). Measured 2026-12-01 in containers from a
clean `git archive` of `main`, `make all` then `make install-all`: Debian 13 (GCC 14.2)
builds as is in 207 s; Ubuntu 24.04 (GCC 13.3, libcurl 8.5.0) in 195 s with no warnings;
Debian 12 (GCC 12.2, libcurl 7.88.1) builds with `WERROR=` in
249 s, printing three `-Wmaybe-uninitialized` false positives, all inside GCC's own
headers (two in `avx512fintrin.h`, one in `<chrono>`).

### Build

```bash
make

# Individual products
make build/ariadne-agent
make build/ariadne-skills

# Run the test suites
make test

# Audit documented implementation wiring
make doc-audit
```

Build into an isolated output directory:

```bash
make BUILD=build-experiment build/ariadne-agent
```

The Makefile is the build system. Product targets compile their translation units through `g++`, with additional targets defined in `mk/*.mk`.

Warnings are treated as errors.

### Run the headless agent

```bash
# Read input from stdin
build/ariadne-agent

# Use an explicit configuration
build/ariadne-agent path/to/config.yaml -- "Explain this codebase"

# Pipe a task
printf '%s\n' 'List files in /tmp/' | build/ariadne-agent
```

### Run the interactive harness

```bash
# Initialize the Ariadne home
build/ariadne --init

# Start Ariadne
build/ariadne
```

Initialization creates the application-owned configuration and runtime directories.

Ariadne resolves its own home explicitly and refuses to silently reuse the Python Daedalus home.

### Install

```bash
make install

# Install all supported products
make install-all
```

The installer is itself a standalone C++ translation unit. It builds and installs the selected target, initializes its home, and checks that the installed binary runs.

---

## 10. Configuration

Ariadne reads its configuration from `config.yaml` in the selected application home.

A reference configuration is provided at:

`examples/ariadne/config.yaml`

Environment variables can override selected settings.

| Variable | Purpose |
|---|---|
| `DD_BASE_URL` | Override inference endpoint; must end in `/v1` |
| `DD_MODEL` | Override model identifier |
| `DD_API_KEY` | Override API key |
| `DD_WIRE_ATTEMPTS` | Maximum sends per inference call |
| `DD_WIRE_BUDGET_MS` | Maximum wall-clock retry budget (the ladder's own pauses) |
| `DD_WIRE_CAP_MS` | Ceiling on a wait the server itself asked for (`Retry-After`) |
| `DD_WIRE_TOTAL_MS` | Total instructed waiting one call may spend (`Retry-After` pauses summed) |
| `DD_MAX_TURNS` | Override maximum agent turns |
| `DD_TAPE_LOG` | Enable context-tape accounting |
| `DD_FAST_LAYER` | Override fast-layer threshold for rebase testing |
| `DD_NO_SOAK=1` | Disable memory writes while retaining recall |
| `DD_TUI_MOUSE=0` | Leave mouse input to the terminal |

The default retry configuration uses a bounded retry ladder for retryable failures, including rate limiting and temporary upstream errors.

The transport respects `Retry-After` instructions **past** its own retry budget: a wait the server named is
information, not a guess, so it is obeyed up to `agent.retry.retry_after_cap_ms` (default 300 s, `0` for no
ceiling). Past that the call stops with the seconds and the knob in the error, because a provider that
demands more than five minutes is exhausted rather than busy.

A ceiling **per instruction** is still not a bound on the call, and the difference is not academic: nine
sends that each obey "429, Retry-After: 180" is twenty-seven minutes of one turn spent asleep on a provider
that is simply refusing. `agent.retry.retry_after_total_ms` (default 240 s, `0` = never obey an instruction)
is the whole allowance for instructed waiting in one call, so a repeated 180 s limit is honored once and
then ends the call with the amount already spent and the knob that would allow more.

Pauses are announced as they start — with the server's own sentence, because "429" alone cannot tell a rate
limit from an exhausted key or a pin on a throttled provider — and as they end (`HttpLLM::on_wait`), and
`Esc` still stops the turn while one runs.

Already-delivered streaming output is not blindly replayed.

---

## 11. Verification and engineering discipline

Ariadne distinguishes code that exists in the repository from code that actually participates in a shipped execution path.

This distinction matters.

A compiled translation unit, a tested component, and a feature available through a product binary are three different things.

Run:

```bash
make test
make doc-audit
```

The test target executes the registered test binaries and reports failures across the suite.

The documentation audit derives implementation wiring and document anchors from the source tree.

Additional focused checks and measurement experiments are available in:

- `tests/`
- `bench/`
- `docs/`

For context-prefix and prompt-cache experiments, inspect `DD_TAPE_LOG` and the benchmark material.

A successful unit test or local smoke run does not imply production hardening.

---

## 12. Repository structure

```text
.
├── src/
│   ├── agent/       # Agent execution, inference transport
│   ├── context/     # Context engine, tape, epochs, rebase
│   ├── tools/       # Filesystem, terminal, MCP
│   ├── know/        # Knowledge routing and ranking
│   ├── learn/       # Learning journal and skill lifecycle
│   ├── core/        # Configuration, JSON, YAML, atomic primitives
│   ├── net/         # HTTP infrastructure
│   ├── skills/      # Skill scanning and registry
│   ├── cron/        # Scheduling
│   ├── gateway/     # Pairing, devices, gateway services
│   └── ui*.cpp      # Terminal rendering and SIMD kernels
│
├── include/dd/      # C++ headers
├── tests/           # Test suites
├── bench/           # Measurements and benchmark material
├── docs/            # Architecture and behavior documentation
├── examples/        # Reference configurations
├── installer/       # Native installer
├── mk/              # Makefile target fragments
└── build/           # Build outputs
```

The repository contains more ported code than is currently wired into product binaries.

Use `make doc-audit` to distinguish implemented and tested components from the active product surface.

---

## 13. Current boundaries

Ariadne is an evolving systems project. Its limitations should be as visible as its capabilities.

- AVX-512 kernels compile but have not been verified on AVX-512 hardware in the recorded environment.
- The terminal tool is not a sandbox.
- Some ported components are not connected to product binaries; the line below is the whole list, and
  `make doc-audit` proves it against the link lines rather than against this sentence.
- Performance depends on the inference backend, model, hardware, and workload.
- The harness primarily targets OpenAI-compatible inference endpoints.
- `ariadne limbo` starts and stops local inference servers; their engines, builds and weights are not in this repository.

These are engineering boundaries, not footnotes to be hidden.

**Ported but not wired.** `src/agent/` (backend_kind, classification, kv_watermarks, message_sanitization, payload_tape, prompt_cache_boundary, prompt_caching, retry_utils, ssl_guard), `src/core/` (sha1), `src/gateway/` (authz_mixin, channel_directory, hooks, mirror, pairing, platform_registry, sticker_cache), `src/tools/` (audio_container, binary_extensions, browser_camofox_state, budget_config, debug_helpers, delegation_output_schema, env_passthrough, osv_package_parse, schema_sanitizer, threat_patterns, tool_backend_helpers, website_policy) — 29 of 141 `.cpp` files, each with a reason in the plan file under \"Not in this plan\", and each reached by its own suite in `tests/` instead of by a product binary.

---

## 14. Where Ariadne goes next

The objective is not to accumulate features indefinitely.

It is to improve the execution substrate without compromising its invariants.

The development direction follows a continuous loop:

```mermaid
flowchart TD
    BASE["Working native baseline"]
    BASE --> OBS["Observe actual bottlenecks"]
    OBS --> HYP["Form a falsifiable hypothesis"]
    HYP --> CHANGE["Change one architectural variable"]
    CHANGE --> TEST["Run focused verification"]
    TEST --> MEASURE["Measure against baseline"]
    MEASURE --> DECIDE{"Evidence supports it?"}

    DECIDE -->|Yes| INTEGRATE["Integrate and document"]
    DECIDE -->|No| REVISE["Reject or revise"]

    INTEGRATE --> OBS
    REVISE --> OBS
```

The priorities are:

- Expand the native execution surface only when a concrete execution path and test exist.
- Make inference, context, memory, and tool costs observable.
- Preserve replaceable inference backends.
- Keep long-term knowledge outside the volatile prompt window.
- Improve retrieval without indiscriminately increasing prompt size.
- Keep concurrency explicit and measurable.
- Make changes reversible and attributable.
- Ensure documentation never outruns implementation.

The architecture should evolve without requiring the entire system to be rebuilt around each new idea.

---

## 15. Ariadne's desk — Native Computer Use Runtime

While every lab out there is busy larping about Electron "desktop apps" and shipping Android companion apps (we've already had ours 3×-sandboxed since May anyway) just to steer 08/15 agents, we went the other way and gave **Ariadne** her **own native Linux desktop**.

Not a browser wrapper. Not Playwright, Selenium, PyAutoGUI, or `xdotool`. Not a shell-script puppet hijacking the human's cursor.

[**Ariadne's desk**](https://github.com/ITERFORM/ariadne-desktop) (`ariadne-desktop`) is a persistent, isolated graphical computer built **for the agent herself**:

- **Rootless Podman runtime** housing Xvfb + i3 window manager + D-Bus + x11vnc + persistent application home and workspace, completely sealed off from the host's X11/Wayland sockets, SSH private keys, credentials, and home directory.
- **Native C++20 `desktopd` daemon (container PID 1)** driven over a Unix-domain socket via raw native interfaces: **i3 IPC**, **XTEST**, **MIT-SHM** frame capture, and POSIX process supervision.
- **Her own live video stream** — humans just open a read-only viewer window beside her and watch it happen.

**The model decides. Native C++ executes. The runtime verifies.**

*Merry Christmas — dear roleplayers. After our desktop rant, people will understand who is meant.*

---

## Philosophy

> **Do not worship the frontier. Instrument it.**

A transcript is a representation, not a mind.

A context window is working capacity, not persistent memory.

A tool is not sandboxed because its command was inspected.

A retry is not safe merely because a request failed.

A ported file is not a feature until the execution path reaches it.

A benchmark is a question, not a verdict.

Ariadne is built around these distinctions.

The ambition is to make increasingly capable agents operate on increasingly sophisticated infrastructure without surrendering control over the machinery that makes them work.

Not another wrapper around a wrapper.

Not another framework that hides its own execution.

**A native agent system whose behavior can be inspected, measured, and evolved.**

---

<p align="center">
  <strong>ARIADNE</strong>
  <br>
  Native C++20 Agent Harness
  <br><br>
  <em>Build the substrate. Measure the frontier. Keep the system understandable.</em>
</p>

## Security

Please see [SECURITY.md](SECURITY.md) for private vulnerability reporting and safe-testing guidance.

