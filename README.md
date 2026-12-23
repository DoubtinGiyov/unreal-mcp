# unreal-mcp

![Unreal MCP Hero Demo](docs/images/hero.gif)

An MCP server that lets AI agents — Claude, Cursor, or any MCP client — read and edit Unreal Engine
5.6 / 5.8 Blueprints directly, compacting every response so a real project fits in a context window.
It runs against a stock Epic Games Launcher install: no engine source is required to build or run it.

![Architecture](docs/images/architecture.svg)

## The problem this solves

If you've tried pointing an AI assistant at a real Unreal project, you've hit this: Blueprints don't
fit in a context window. A single graph dumped as raw engine data is enormous, so either the model
never sees enough of the project to have real context, or you spend most of your budget re-explaining
what already exists every time you open a new conversation.

This project is built around one idea: **the model should never receive a raw engine dump.** Every hop
between the Unreal Editor and the client compacts the data: tiered reads, diff-based edits, and a
persistent index that's built once and updated incrementally instead of re-scanned on every question.

## How it works

Two pieces:

- **`UnrealMCPBridge`** is a C++ editor plugin that runs inside `UnrealEditor.exe` and exposes a local
  TCP interface over the engine's own Kismet2/EdGraph/AssetRegistry APIs. Built against a stock
  launcher install: no engine source required to build or run it.
- **`mcp-server`** is a Node/TypeScript MCP server that translates MCP tool calls into bridge
  requests, and is responsible for keeping every response cheap: compact field names, capped result
  sizes, and no re-serializing verbose engine data verbatim.

See [ARCHITECTURE.md](ARCHITECTURE.md) for the full design.

## Highlights

- **Reading comes first.** Most MCP projects concentrate on creating Blueprints; this one is built to
  *understand* a large, already-built project. Reads are tiered — project overview, then one graph's
  summary, then one node's detail — and a persistent, incrementally-updated index answers "what uses
  this?" without enumerating everything. Reading one real 807-node graph used to return **126,477
  tokens**; `npm run measure:reads` finds the worst graph itself and fails the build if any read grows
  back past its ceiling.
- **A tool surface that pays for itself.** Tool definitions are charged on *every* request, before
  your message is read. The default `compact` profile stands up a single gateway tool (about 260
  tokens); `search` lists five (about 2.5k) and hands the other 151 back on request with their real,
  fully typed schemas; all 156 tools together cost about 53.8k. `npm run measure:profiles` fails the
  build if a profile grows past its budget — see
  [What this costs today](mcp-server/README.md#what-this-costs-today).
- **Graphs read and write as code.** `unreal_explain_graph` with `format: "dsl"` returns a graph as
  S-expressions — real `if`/`else`, the literal arguments to each call, named continuations for casts
  and latent nodes — and `unreal_build_graph` takes the same text back through its `dsl` parameter.
  Changing a Blueprint becomes "read it, edit two lines, send it back" rather than working out which
  node ids to rewire. A five-node branching graph is 2,045 characters as node-and-pin structure and
  **302 as DSL**:

  ```lisp
  (event BeginPlay
    (cast BP_Door :Object hitActor
      (:then (call PrintString :InString "door"))
      (:CastFailed (call PrintString :InString "not a door"))))
  ```

- **It can watch the game run, not just read the files.** `unreal_watch_runtime` samples variables on
  live actors during Play In Editor, in every world, labelled by net role. Replication bugs are the
  one class of defect a single person cannot reproduce alone — `Authority 99 -> 490` beside
  `Client 0 -> 0` is that bug observed rather than argued, and it is what `npm run trial:runtime` proves
  against a real two-client session.
- **It can finish a C++ change, not just check one.** `unreal_compile_cpp` proves an edit builds;
  `unreal_hot_reload_cpp` patches it into the editor that is already open, which is the Ctrl+Alt+F11 a
  human presses. Without it, every native fix ends with a human closing the editor.
- **One codebase, both engine versions.** 5.6 and 5.8 have full read and write support, where several
  existing projects are pinned to a single engine version.

Across the surface — 156 tools, grouped by the job rather than the API they call — this is how you
understand a project you did not write, find bugs in plain English, build features and prove they
compile, turn and fix C++, author UMG, materials, Data Tables, levels and actors, and observe the game
while it runs. The full reference is in [mcp-server/README.md](mcp-server/README.md), and the numbers
behind these claims are measured against a real 339-Blueprint, 1,195-graph game — see
[docs/PROJECT_AUDIT.md](docs/PROJECT_AUDIT.md).

## Quickstart

Ensure you have **Node.js 18+** and a **UE 5.6 / 5.8** project.

### 1. Install the Unreal plugin

Copy the `UnrealMCPBridge` plugin folder into your Unreal project's `Plugins/` directory:

```bash
# macOS / Linux
mkdir -p "/path/to/YourProject/Plugins" && cp -r UnrealMCPBridge "/path/to/YourProject/Plugins/"

# Windows (PowerShell)
New-Item -ItemType Directory -Force -Path "C:\path\to\YourProject\Plugins"; Copy-Item -Recurse UnrealMCPBridge "C:\path\to\YourProject\Plugins\"
```

*Note: Rebuild/open your Unreal project to compile the plugin, and ensure it is enabled in the editor.*
There are prebuilt plugin releases on the releases page, and they are **older than this server** — the
bridge has gained more than twenty commands since the last one, and the protocol number did not change,
so an old plugin looks healthy and then fails on the first tool that needs a command it does not have.
`--doctor` probes for those commands specifically. Building from this checkout is the reliable path.

You can also install the plugin **engine-wide** so every project gets it: put it under
`<Engine>/Engine/Plugins/Marketplace/UnrealMCPBridge`.

### 2. Build the MCP server

Install the node dependencies and compile the TypeScript codebase:

```bash
cd mcp-server && npm install && npm run build
```

### 3. Check it works before wiring anything up

With the editor open, run:

```bash
node mcp-server/dist/index.js --doctor
```

It reports whether the plugin is reachable, whether its protocol matches the server, whether the
project index is built or still scanning, whether the engine's node catalog is readable, and whether a
PIE session is in the way. Every failed check comes with the remedy, so you are never left guessing
which of them is wrong. Exit code 1 means the editor could not be reached.

### 4. Register the server

**Do not hand-write the config.** Run this from your project directory and it writes the files:

```bash
node mcp-server/dist/index.js --install-config
```

That writes every project-scoped client at once — `.mcp.json` (Claude Code), `.cursor/mcp.json`,
`.vscode/mcp.json`, `.gemini/settings.json`, `.codex/config.toml` — creating directories as needed. If
a file already exists, **only the `unreal` entry is touched**; MCP servers you already had are
preserved, and a file that is not valid JSON is refused rather than overwritten.

```bash
node mcp-server/dist/index.js --install-config --client cursor          # just one client
node mcp-server/dist/index.js --install-config --client claude-desktop  # global, per-user config
node mcp-server/dist/index.js --install-config --dir /path/to/project   # somewhere other than cwd
```

`--print-config` still emits the JSON without writing anything, if you would rather paste it:

```bash
node mcp-server/dist/index.js --print-config                      # Claude Desktop
node mcp-server/dist/index.js --print-config --client cursor      # Cursor
node mcp-server/dist/index.js --print-config --client claude-code # Claude Code
```

It emits the exact JSON for this machine, with absolute paths already resolved, and tells you which
file it goes in. That exists because client setup is its own category of failure and all of it is
self-inflicted: a missing comma breaks the whole file, a relative path silently does not resolve, and
on Windows a bare `node` may not be on the PATH the client uses — every one of those produces the same
symptom, the server never starts, with no explanation.

Then **fully quit and reopen the client.** Closing the window is not enough, and it is the most common
reason a correct config appears not to work. Once registered, open your project in the editor and
verify the connection via `unreal_ping`.

The file locations and root keys follow Epic's own `ModelContextProtocol.GenerateClientConfig` in UE
5.8, so they are the ones every Unreal developer will be told to expect. More configuration options
are in [mcp-server/README.md](mcp-server/README.md).

## Documentation

- [mcp-server/README.md](mcp-server/README.md) — setup, configuration, the full tool reference, and the
  current token costs.
- [ARCHITECTURE.md](ARCHITECTURE.md) — how the bridge and the server are put together.
- [ROADMAP.md](ROADMAP.md) — what is built, and what is next.
- [STYLEGUIDE.md](STYLEGUIDE.md) — how the code is written.
- [docs/LIVE_VERIFICATION.md](docs/LIVE_VERIFICATION.md) — the live sessions against real projects.
- [docs/COMPETITIVE_LANDSCAPE.md](docs/COMPETITIVE_LANDSCAPE.md) — the survey of other Unreal MCP
  projects: licenses, architectures, what each does well.
- [docs/COMPLAINTS_SOLVED.md](docs/COMPLAINTS_SOLVED.md) — the complaints people actually file, each
  with its source, and whether this project solves it or does not.
- [docs/FORK_COMPARISON.md](docs/FORK_COMPARISON.md) — a measured head-to-head against a colleague's
  Unreal MCP fork, on the same live editor and the same model.
- [docs/DESIGN_NOTES.md](docs/DESIGN_NOTES.md) — the decisions behind the surface, kept short.
- [docs/LOCAL_MODEL_BENCHMARK.md](docs/LOCAL_MODEL_BENCHMARK.md) — how small local models do.
- [docs/BLUEPRINT_HANDBOOK.md](docs/BLUEPRINT_HANDBOOK.md) and [docs/RECIPES.md](docs/RECIPES.md) — the
  Blueprint handbook and worked recipes, also served as MCP prompts.

## Status

This is built and verified in public, milestone by milestone. Each milestone's status doc is written
honestly, including what's compiled and tested versus what's still unverified:

- [Milestone 1: read-only Blueprint introspection](docs/M1_STATUS.md): compiles and runs against a real
  UE 5.8 install; MCP protocol verified end-to-end.
- [Milestone 2: create/edit Blueprint graphs](docs/M2_STATUS.md): create Blueprints, add nodes, connect
  pins, add variables, compile with structured error reporting.
- [Milestone 3: persistent project index, search, references](docs/M3_STATUS.md): incrementally-updated
  index (AssetRegistry-backed, disk-cached), `search_project`, `find_references`,
  `get_project_overview`, optional local-model enrichment for search results.
- [Milestone 4: UE 5.6 support](docs/UE56_STATUS.md): live-verified on 5.6, 21 of 21 checks passing. The
  plugin source needs zero changes between the two engine versions.
- [Milestone 5: node/function ground-truth catalog](docs/M5_STATUS.md): `unreal_find_node` and
  `unreal_get_node_signature`, reading the running engine's real Blueprint-callable surface via
  reflection (12,402 functions on 5.6, 15,775 on 5.8, built in ~0.1s). `unreal_add_node` answers a
  wrong function name with `didYouMean` near-misses instead of a dead end.

All five milestones are build-verified, protocol-verified, **and live-verified on both engine
versions**. Both live sessions earned their keep by catching a real bug no amount of compiling or
protocol testing would have surfaced: on 5.8, `add_node` duplicating an already-present override-event
node; on 5.6, the `.uplugin` hard-pinning `EngineVersion` to `5.8.0`, which UnrealBuildTool ignores but
the runtime plugin loader honors — the editor stopped on a modal dialog and the bridge never started.

Still outstanding: `CustomEvent`/`VariableSet` node types have not had a dedicated live check, and the
M5 catalog covers `UFunction`-backed nodes; native `UK2Node` types are placed via the dedicated
`nodeType` values rather than discovered through `unreal_find_node`. The open rows in
[docs/COMPLAINTS_SOLVED.md](docs/COMPLAINTS_SOLVED.md) are left open on purpose.

## What CI covers, and what it does not

**The workflow is committed but has never run.** GitHub refused to start it — *"the job was not
started because your account is locked due to a billing issue"* — so there is no badge here on
purpose: one reading "failing" for a billing reason would say something false about the code. The
workflow is structurally valid and the whole suite is verified to pass locally with no editor running,
which is what it does on a runner; that is a claim about local runs, not a CI result.

CI covers the parts that need no Unreal install, on a clean Linux machine with nothing preinstalled:
build, typecheck, tool/bridge parity, documentation guards, profile token budgets, strict-client
protocol conformance, and the unit tests — on the oldest Node the README promises and on the current
one. It also checks that `--doctor` and `--print-config` behave correctly with **no editor running**,
since that is exactly when someone reaches for them.

It does **not** run live verification or the local-model benchmark: those need a running editor, and one
needs a GPU. Their results live in [docs/LIVE_VERIFICATION.md](docs/LIVE_VERIFICATION.md) and
[docs/LOCAL_MODEL_BENCHMARK.md](docs/LOCAL_MODEL_BENCHMARK.md), and they are run by hand against both
engine versions. The C++ plugin is not compiled in CI either, because Epic does not ship an engine that
can be fetched there; `npm run build:engines` builds it against every configured engine locally and
reports success only if every one of them actually built.

## Contributing

Issues and PRs welcome. This project is young and moving fast, so check the status docs above before
assuming something works end-to-end.

## License

MIT. See [LICENSE](LICENSE).
