# unreal-mcp-server

Node/TypeScript MCP (Model Context Protocol) server that exposes Unreal Engine Blueprint
introspection **and edit** tools to an MCP client (Claude Code, Claude Desktop, etc).
It is a thin translator: every tool call opens a short-lived TCP connection to the
`UnrealMCPBridge` C++ editor plugin on `127.0.0.1:8765`, sends one line of JSON, reads one
line of JSON back, and reshapes it into a compact result for the model.

This process does **not** talk to Unreal directly via any engine SDK. It only speaks the
bridge's tiny line-delimited JSON protocol over a loopback TCP socket. The Unreal Editor
(with the `UnrealMCPBridge` plugin enabled) must already be running for any tool except
`unreal_ping` to return useful data; `unreal_ping` itself will simply report the connection
error if the editor/bridge isn't up.

## Contents

This file is the manual: install it, point a client at it, and the tools it exposes. What the server
is, the choices behind it, and the engine strings no model can guess are in
[docs/DESIGN_NOTES.md](../docs/DESIGN_NOTES.md).

**Getting it running**
[Prerequisites](#prerequisites) · [Setup](#setup) · [Configuration](#configuration) ·
[Pointing an MCP client at this server](#pointing-an-mcp-client-at-this-server)

**Using it well**
[Recommended agent workflow](#recommended-agent-workflow) · [What this costs today](#what-this-costs-today) ·
[Compared with the K2-Workbench fork](#compared-with-the-k2-workbench-fork) ·
[Notes / limitations](#notes--limitations)

**Reference**
[Tools exposed](#tools-exposed) — every tool, by milestone and area ·
[Design notes](../docs/DESIGN_NOTES.md) — what the server is and the choices behind it

## Prerequisites

- Node.js >= 18
- The `UnrealMCPBridge` plugin built and enabled in the target `.uproject`, with the
  Unreal Editor open on that project (see `../docs/M1_STATUS.md` for the current build
  status and manual steps).

## Setup

```bash
cd mcp-server
npm install
npm run build        # compiles src/ -> dist/
npm run typecheck    # tsc --noEmit, no build artifacts
```

Run it standalone (mostly useful for manually checking it starts without error, since a
real MCP client normally launches this itself over stdio):

```bash
npm start
```

### Checks that need a running editor

`npm test` runs everything that can run without Unreal open — over 1,100 unit tests plus the guards
that keep this README's own numbers honest. Three checks cannot: they drive the real bridge against a
real project, and are deliberately kept out of `npm test` because a check that cannot run is one that
gets switched off and then ignored.

```bash
npm run measure:reads      # reply sizes: no read may quietly grow into a context window
npm run measure:layout     # the layout figures this repo quotes as evidence, re-measured
npm run measure:pipeline   # build -> place -> box -> review -> tidy, on a throwaway Blueprint
```

Run them with an editor open on a real project after changing anything in `layoutReview`,
`layoutTidy`, `placeNewNodes` or the bridge.

Each exists because something got past the unit tests. `measure:reads` was added after three quoted
reply sizes went stale and were caught by accident. `measure:layout` was added after "306 execution
wires with 0 backwards" — the evidence behind the rightward-flow rule — turned out to have been
measured with a detector that could not see a Branch's `else` output, and sat wrong in five places
for weeks. `measure:pipeline` was added after two faults that lived only in how the pieces meet: a
box named after the first of two events because the naming fix sat in a path small batches never
reach, and a refused resize dropping the wrong moves because the caller re-derived which move
depended on it. None of those was visible to a unit test, and each was found by running the thing
for real.

## Configuration

Environment variables (all optional):

- `UNREAL_MCP_BRIDGE_HOST`: default `127.0.0.1`
- `UNREAL_MCP_BRIDGE_PORT`: default `8765`
- `UNREAL_MCP_LOCAL_LLM_URL`: unset by default (enrichment disabled). An OpenAI-compatible
  base URL, e.g. `http://localhost:11434/v1` for Ollama.
- `UNREAL_MCP_LOCAL_LLM_MODEL`: default `llama3.2`. Only used if the above is set.
- `UNREAL_MCP_LOCAL_LLM_TIMEOUT_MS`: default `4000`. Per-request timeout for enrichment calls.
- `UNREAL_MCP_LOCAL_LLM_MAX_PER_CALL`: default `8`. Caps how many hits get a live
  enrichment call per `unreal_search_project` invocation (the rest are returned without a
  `summary`, not dropped).
- `UNREAL_MCP_PROFILE`: default `compact` in process, `search` in what `--print-config` writes. See
  [Tool profiles](../docs/DESIGN_NOTES.md#tool-profiles).
- `UNREAL_MCP_MODE`: default `standard`. See [Cost modes](../docs/DESIGN_NOTES.md#cost-modes).
- `UNREAL_MCP_INSTRUCTIONS`: set to `off` to send no server instructions.

### Server instructions: saying it once instead of teaching by failure

MCP lets a server hand the client a block of text before the conversation starts, and this one was
leaving that field empty. Everything the model needed therefore had to arrive some other way: a
prompt it had to decide to pull, or a failed call teaching it the hard way. Both are worse than
saying it once for a few hundred tokens.

What goes in is decided by one rule: it is there only if the model **cannot derive it**. That means
the call order, because a tool description teaches a tool and never a sequence; and the exact
strings, because a model that knows Unreal well still cannot know the target pin is spelled `self` —
it will confidently write `Target` and lose a call to it. Everything long-form stays in the
`unreal_handbook` and `unreal_recipes` prompts and is pointed at rather than inlined.

The text is profile-aware. On `search` it opens by explaining that the short tool list is deliberate
and that one `unreal_enable_tools({groups:["core"]})` call brings back the whole authoring path with
real schemas — without which a model could reasonably conclude the server is broken or crippled.

It measures about 770 tokens. Combined with `search` that is roughly 2.0k of standing cost against
the 53.8k a `full` session pays, and the model arrives already knowing how to work rather than
spending its first calls finding out. `UNREAL_MCP_INSTRUCTIONS=off` suppresses it, which is the
right call on `minimal`, where context is the scarce resource the profile exists to protect.

## Pointing an MCP client at this server

**Do not hand-write this.** Run `--print-config` and paste what it prints:

```bash
node dist/index.js --print-config                      # Claude Desktop
node dist/index.js --print-config --client cursor      # Cursor
node dist/index.js --print-config --client claude-code # Claude Code
```

It resolves the absolute path to `dist/index.js` on this machine, uses the interpreter that is
actually running it rather than a bare `node` that may not be on the client's PATH, and sets the
profile and mode. Every one of those is a way client setup silently fails with the same symptom —
the server never starts and there is nothing to read.

Run `npm run build` first, so `dist/index.js` exists.

### Claude Code

Register with `claude mcp add-json unreal '<the JSON it printed>'`, then verify with
`claude mcp list` and check tool availability inside a session with `/mcp`.

### Claude Desktop

Paste the printed JSON into `claude_desktop_config.json` (Settings -> Developer -> Edit Config).
If the file already has an `mcpServers` block, add the `unreal` entry inside it rather than
replacing it. Then **fully quit** Claude Desktop and reopen it — closing the window is not enough.
The `unreal_*` tools should then appear in the tool picker for any chat.

## Recommended agent workflow

The difference between a smooth run and a flailing one is almost never model quality, it is
tool-call order. [../docs/AGENT_WORKFLOW.md](../docs/AGENT_WORKFLOW.md) encodes the order that
works, the sharp edges that each cost a failed call to discover (exec pin naming, cast pin
spacing, struct default formats, the two UMG traps), the multiplayer and performance judgment
learned by building a real replicated feature through these tools, and the rule that compiling is
not the same as done.

**You do not have to wire it up yourself.** The server offers it as an MCP prompt named
`unreal_workflow`, so any client can pull it in with no configuration:

```
prompts/get  ->  unreal_workflow
```

That matters more than it sounds: "paste this document into your system prompt" is a step someone
with no coding experience will not take, and they are exactly the user this guide is for. It is
served in every profile and costs nothing until requested. Pasting it into a system prompt block,
a Claude Code Skill, or a CLAUDE.md section still works if you prefer.

## Notes / limitations

- One TCP request per tool call, on a fresh connection, with no pipelining and no
  persistent session state. This is intentionally simple; revisit if latency becomes an
  issue.
- Node ids are the node's persistent `NodeGuid` (a 32-character hex string), which Unreal
  serializes with the asset. They survive editor restarts, and removing one node does not
  affect any other node's id, so there is no longer any need to re-read a graph after
  `unreal_remove_node` before using ids from an earlier read. Legacy `"n<index>"` ids are
  still accepted for one release for backward compatibility, but are never returned.
- `unreal_add_node`'s `VariableGet`/`VariableSet` only work for variables defined
  directly on the target Blueprint, not variables inherited from a parent Blueprint.
- Every write runs inside a named editor transaction (`MCP: Add Node`, ...), so a human
  working alongside the agent can Ctrl+Z it. For multi-node work, prefer
  `unreal_build_graph`: it places nodes, wires them, and sets pin defaults in one atomic
  call rather than a chain of independent ops.
- No auth/encryption on the bridge socket. It only binds to loopback, which is the
  intended security boundary.
- The project index (`unreal_search_project` / `unreal_get_project_overview`) only
  covers Blueprints under `/Game`, and only the data already introspected elsewhere
  (functions/variables/graphs/node-type counts). It is not a full-text search over
  node contents or comments.
- Local-model enrichment's cache is in-memory and per-process only (cleared when the MCP
  server restarts), not yet persisted to disk. See `docs/M3_STATUS.md` for what a
  follow-up on-disk cache would look like.
- See `../docs/M1_STATUS.md` / `M2_STATUS.md` / `M3_STATUS.md` for exactly what has and
  hasn't been verified against a live editor session at each milestone.



## What this costs today

Every other number in this file is history — what something cost before a change and after it, frozen
at the time. **These are the current ones**, and they are the only numbers here that are checked: the
row for each profile is verified against a live measurement by `npm run measure:profiles`, so this
table cannot quietly go stale the way the standing instructions did.

<!-- costs:begin -->
| profile | standing tokens | what it is |
|---|---:|---|
| `compact` | 259 | one gateway tool; run, find and describe everything through it |
| `search` | 2535 | five tools; hand it a sentence or a preset name |
| `minimal` | 4339 | ten tools, fixed, for a small local model |
| `core` | 13361 | the authoring spine |
| `lazy` | 13668 | `core` plus deferred groups |
| `full` | 53826 | everything, for a model that can afford it |
<!-- costs:end -->

The three flagship journeys — a bug, a feature and a change, each run from the sentence a person
would type — cost **9 calls and about 4,418 tokens of replies** together. `npm run trial:workflows`
prints that, and it is the number worth watching: it is what the work actually costs, rather than
what the surface weighs.

## Compared with the K2-Workbench fork

This server shares a loopback bridge protocol with the colleague's fork (`K2-Workbench`), so the same
agent tasks can be driven through both against the **same live editor and the same model**. On the
seven tasks both can complete, ours is ahead on **both** tool calls and `wire` tokens in every one of
five paired runs — 66.0 calls / 117,070 `wire` against the fork's 93.2 / 174,198 — and it finishes all
ten tasks where the fork finishes seven.

The runs, the per-task breakdown, the ten scenarios and the method are in
[docs/FORK_COMPARISON.md](../docs/FORK_COMPARISON.md), produced by
[`scripts/trial-agent-tasks.mjs`](scripts/trial-agent-tasks.mjs) (`--compare <fork>/dist/index.js`).

## Tools exposed

### Read-only (Milestone 1)

| Tool | Bridge command | Purpose |
|---|---|---|
| `unreal_ping` | `ping` | Liveness check for the editor bridge. |
| `unreal_list_blueprints` | `list_blueprints` | Project-wide (or path-scoped) list of Blueprint assets: name, path, parent class. |
| `unreal_list_blueprint_graphs` | `list_blueprint_graphs` | Graph names + node counts for one Blueprint. |
| `unreal_explain_graph` | *(composite)* | What a graph actually does, in plain text. ~10x cheaper than reading it node by node. |
| `unreal_read_blueprint_summary` | `read_blueprint_graph_summary` | Compact per-node summary of one graph: id, type, title, connected pins only (no position/cosmetic metadata). |
| `unreal_read_node_detail` | `read_blueprint_node_detail` | Full pin/property detail for exactly one node by id. |

These mirror the tiered-read strategy in `../ARCHITECTURE.md`: list graphs -> summarize one
graph -> drill into one node, instead of ever dumping a whole Blueprint's raw engine JSON.

### Write/edit (Milestone 2)

| Tool | Bridge command | Purpose |
|---|---|---|
| `unreal_create_blueprint` | `create_blueprint` | Create a new Blueprint asset at a path with a given parent class; saves to disk by default. |
| `unreal_add_node` | `add_node` | Add an Event/CustomEvent/CallFunction/VariableGet/VariableSet node; returns its new node id immediately. |
| `unreal_connect_pins` | `connect_pins` | Connect an output pin to an input pin (exec or data), via the graph schema. |
| `unreal_set_pin_default_value` | `set_pin_default_value` | Set a literal default on an unconnected input pin. |
| `unreal_remove_node` | `remove_node` | Remove a node by id, breaking its links first. |
| `unreal_add_variable` | `add_variable` | Add a member variable (compact type descriptor: `bool`, `int`, `float`, `vector`, `object:<Class>`, ...). |
| `unreal_set_variable_replication` | `set_variable_replication` | Set an existing variable to `none` / `replicated` / `repnotify`, creating or reusing its `OnRep_` graph. |
| `unreal_set_variable_attributes` | `set_variable_attributes` | Change a variable's access attributes in one call: `private`, `instanceEditable`, `readOnly`, `exposeOnSpawn`, `exposeToCinematics`. Only the ones you pass are touched. |
| `unreal_watch_runtime` | `watch_runtime` | Sample variables on live actors during PIE, in every world, labelled by net role. |
| `unreal_run_console_command` | `run_console_command` | Run a console line - `ce`, `Ke`, cheats, cvars, `stat` - in the running game or the editor. |
| `unreal_compile_blueprint` | `compile_blueprint` | Compile and return structured errors/warnings. **Run this after every batch of edits** (see below). |
| `unreal_save_blueprint` | `save_blueprint` | Save the Blueprint's package to disk. |

**Always call `unreal_compile_blueprint` after a batch of `add_node`/`connect_pins`/
`add_variable` calls, before reporting success to the user.** A graph can look
structurally fine (nodes added, pins connected) and still fail to compile (type
mismatches, unresolved variables, missing required pins). This is the safety net for
every write tool above it, and per `../docs/M2_STATUS.md` it is also the single
least-verified piece of this milestone, so treat its first few real runs with extra
scrutiny.

### Project-wide index (Milestone 3)

| Tool | Bridge command | Purpose |
|---|---|---|
| `unreal_get_project_overview` | `get_project_overview` | Cheap top-level summary: counts + folder/parent-class breakdowns. **Call this first** to orient yourself. |
| `unreal_search_project` | `search_project` | Keyword/substring search across blueprint/function/variable/class names, via a persistent index, not a live rescan. |
| `unreal_find_references` | `find_references` | What references an asset, and what it depends on, via the AssetRegistry dependency graph. The direct answer to "what uses this Blueprint." |
| `unreal_document_asset` | *composite* | Everything connected to one asset in one call: ancestry, interfaces, components, replicated variables, event-graph entry points with where each RUNS, and both directions of reference. |

These exist to solve the actual problem this whole project is for: finding things across
a large project without enumerating everything every time, and without losing track of
what's connected to what. The index backing `unreal_search_project` /
`unreal_get_project_overview` lives in the C++ plugin (`FMCPProjectIndex`), is persisted
to `Saved/UnrealMCPBridge/index.json` in the target project so a fresh editor session
doesn't need a full rescan, and is kept fresh incrementally via AssetRegistry delegates
as you edit. See `../docs/M3_STATUS.md` for details.

`unreal_find_references` doesn't depend on that index at all. It queries the
AssetRegistry's dependency graph directly, so it works even before the index has been
built, and for any asset, not just indexed Blueprints.

### Node/function ground-truth catalog (Milestone 5)

| Tool | Bridge command | Purpose |
|---|---|---|
| `unreal_find_node` | `find_node` | Search the running engine's real Blueprint-callable function catalog by intent or partial name. Returns exact `functionName`/`className` values `unreal_add_node` accepts. |
| `unreal_get_node_signature` | `get_node_signature` | Exact pins for one function: each parameter's name, type, direction, and default, from live reflection. |

These solve a different problem than the tools above. The project index answers "what is in
*this project*." The node catalog answers "what does *this engine version* actually expose, and
what exactly is it called." No general-purpose model reliably knows Unreal's exact node names,
pin names, and signatures, and that is the most common cause of a failed edit.

`FMCPNodeCatalog` builds the catalog by walking `UClass`/`UFunction` reflection in the running
editor, so its answers are correct for whatever engine version is open rather than recalled from
training. Unlike the project index it needs no on-disk cache: the walk loads no assets, so it is
cheap enough to build lazily once per session.

**Call `unreal_find_node` before `unreal_add_node` whenever you are not certain a function name
and its owning class are exactly right.** If you skip it and get the name wrong, `unreal_add_node`
now fails with a `didYouMean` list of near-misses drawn from the catalog rather than a bare
`function_not_found`, so the mistake is recoverable in one step:

```json
{
  "ok": false,
  "error": "function_not_found: PrintSting on KismetSystemLibrary",
  "didYouMean": [
    { "functionName": "PrintString", "className": "/Script/Engine.KismetSystemLibrary" }
  ]
}
```

Neither tool ever returns the whole catalog, which runs to thousands of entries. `find_node` hits
carry a `paramCount` and omit the pin list; full pins come only from `get_node_signature` for one
function at a time. This is the same tiered approach as the M1 reads.

#### Optional: local-model enrichment for search results

By default, `unreal_search_project` hits are bare structural data (kind/path/name/
context): no natural-language summaries, no extra cost, zero setup. If you want hits to
also show a one-line "what does this do" description, point `UNREAL_MCP_LOCAL_LLM_URL`
at any OpenAI-compatible `/chat/completions` endpoint. This works out of the box with a
local [Ollama](https://ollama.com) model, so you can get richer search results **without
spending API tokens on indexing**:

```bash
ollama serve                       # if not already running
ollama pull llama3.2                # or any small/fast model you like

export UNREAL_MCP_LOCAL_LLM_URL="http://localhost:11434/v1"
export UNREAL_MCP_LOCAL_LLM_MODEL="llama3.2"   # optional, this is the default
```

When set, up to a handful of top hits per `unreal_search_project` call get a best-effort
`summary` field generated by that model; the response's `enrichment` field reports
`"local-llm"` or `"none"` so the calling model knows whether this ran. If the endpoint is
unset, unreachable, slow, or errors, search results are returned exactly as they would be
without enrichment. This is designed to never be a hard dependency. See
`src/enrichment.ts` for the implementation.

### Graph authoring and organization

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_build_graph` | `build_graph` | Many nodes, wires, and pin defaults in one atomic call, with node `ref` names you choose. **Prefer this over individual `add_node`/`connect_pins` calls whenever placing more than one node.** |
| `unreal_add_event_handler` | *(composed: `find_node` + `build_graph`)* | "When X happens, do these things" — the execution chain is wired for you, with no pin names, refs, or connections in the input. |
| `unreal_scaffold_blueprint` | *(composed: create + variables + components + handlers + compile + layout + review + save)* | An entire Blueprint in one call, in the right order. |
| `unreal_create_function` | `create_function` | Create a function graph with typed inputs/outputs; returns the entry (and result) node ids to wire immediately. |
| `unreal_organize_graph` | `organize_graph` | Node comments, comment boxes, and node positions, so a generated graph reads like a careful human built it. |
| `unreal_auto_layout_graph` | *(composed: `read_blueprint_graph_summary` + `organize_graph`)* | Lay out a whole graph and wrap each execution chain in a comment box titled after its event. No coordinates required from the caller. |
| `unreal_review_blueprint` | *(composed: `list_blueprint_graphs` + `read_blueprint_graph_summary`)* | The quality gate: dead nodes, unhandled cast failures, leftover debug prints, placeholder names, heavy Tick, unlabelled sections. Returns findings with fixes, a score, and one `nextAction`. |
| `unreal_audit_project` | *(composite)* | Audit every Blueprint **and Data Table** and rank what to fix, by likely cost. The "my game has bugs, where do I look" tool. |
| `unreal_project_health` | `project_health` | Where the whole project needs attention: oversized graphs, oversized Blueprints, cast-heavy Blueprints. Costs no asset reads. |
| `unreal_guard_with_authority` | *(composite)* | Put a node behind a HasAuthority branch, keeping its chain. The fix for a client-side GameMode cast. |
| `unreal_call_parent_function` | *(composite)* | Add `Parent: BeginPlay` and wire it FIRST, keeping the chain. The fix for `parent-event-not-called`. |
| `unreal_cleanup_blueprint` | *(composed: review + `remove_node` + layout)* | Applies the review fixes that cannot change behaviour, and lists what it left for you with reasons. |
| `unreal_doctor` | *(composed: `ping` + `get_project_overview` + `find_node` + `pie_status`)* | One-call diagnosis of the whole setup, with a remedy per failed check. Never throws: an unreachable editor is the answer, not an error. |
| `unreal_session_changes` | *(server-side log; touches the editor not at all)* | Everything this session changed, grouped by asset, in plain language, with deletions and failures called out. |
| `unreal_undo_history` | `undo_history` | The editor's real undo stack, newest first, marking which entries this bridge made. |
| `unreal_refresh_blueprint` | `refresh_blueprint` | The "right-click > Refresh Nodes" repair: every node re-reads its backing signature. The fix for the whole `in use pin no longer exists` family after a C++ change. |
| `unreal_build_graph` also takes `nodeType: "CallParent"` | `build_graph` | Places a `Parent: BeginPlay` node - the fix for `parent-event-not-called`. Adding an event to a child Blueprint replaces the parent's rather than extending it, and nothing warns. |
| `unreal_read_runtime_errors` | *(reads the editor log)* | What actually failed when you pressed Play, grouped and ranked. The only tool here that sees runtime problems: `Accessed None trying to read property X` names the exact Blueprint, graph and node, and comes back as fields. 2,000 error lines from one session is usually a dozen real causes. |
| `unreal_delete_asset` | `delete_asset` | Delete assets by path, **blocked by default** if anything outside the delete set still references them, with the blocking referencers reported. |

### Scene, actors, components, project settings, and runtime

A Blueprint that compiles is not a game. These are the tools that put the Blueprint into a world,
give it a body, configure its class defaults, bind input to it, and actually run it.

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_list_assets` | `list_assets` | AssetRegistry query by class and path, so asset paths are looked up rather than guessed. |
| `unreal_create_level` | `create_level` | Create a Level (World) asset, optionally with a GameMode override. |
| `unreal_open_level` | `open_level` | Load a Level into the editor world. Every actor tool acts on the currently open level. |
| `unreal_spawn_actor` | `spawn_actor` | Place an actor with a transform and label; `StaticMeshActor` + `staticMesh` blocks out geometry in one call. |
| `unreal_list_actors` | `list_actors` | Read the open level: every actor's label, class, location, and the Blueprint behind it, plus a per-class census. |
| `unreal_set_actor_property` | `set_actor_property` | Override a property on one placed instance, without touching the Blueprint it came from. |
| `unreal_delete_actor` | `delete_actor` | Remove one placed actor from the open level. |
| `unreal_save_level` | `save_level` | Save the open Level. Spawned actors live only in memory until this runs. |
| `unreal_add_component` | `add_component` | Add a component to a Blueprint's hierarchy (mesh, collision, camera, spring arm, audio), optionally under a parent component. |
| `unreal_list_variables` | `list_variables` | Read a Blueprint's variables and its parent class, with types, defaults and per-instance editability. A direct read, so it cannot lag. |
| `unreal_list_components` | `list_components` | Read the component hierarchy, including components inherited from a parent class. |
| `unreal_set_component_property` | `set_component_property` | Set one property on a component template. Fails loudly on an asset path that does not resolve, instead of silently setting `None`. |
| `unreal_set_class_default` | `set_class_default` | Set a Class Defaults (CDO) property. This is how replication gets turned on: `bReplicates`, `NetUpdateFrequency`, `bAlwaysRelevant`. |
| `unreal_set_game_settings` | `set_game_settings` | Project `UGameMapsSettings`: default GameMode, editor startup map, packaged-game default map. Persisted to config. |
| `unreal_describe_class` | `describe_class` | A class's real ancestry, and whether it is server-only. Ask before casting in a networked game. |
| `unreal_list_input_mappings` | `list_input_mappings` | Read the **legacy** project-settings bindings. Returns nothing on an Enhanced Input project - use `read_input_context`. |
| `unreal_read_input_context` | `read_input_context` | Read what an Input Mapping Context binds, keys grouped under the action they fire. |
| `unreal_trace_input` | *composite* | "What happens when the player presses Escape?" - key to context to action to every handler and what it does, in one call. |
| `unreal_tidy_layout` | *composite* | Straighten a system rightward and pull its inputs in, within a required scope so nothing else moves. |
| `unreal_review_layout` | *composite* | Layout faults a compile never catches: chains running leftward, stacked nodes, canvas-crossing wires, nodes in no comment box. |
| `unreal_import_asset` | `import_asset` | Turn a file on disk into a project asset - PNG/TGA to Texture2D, FBX to StaticMesh, WAV to SoundWave. The front door. |
| `unreal_build_material_graph` | `build_material_graph` | Author a Material's node graph: expressions, wires, outputs and blend/shading settings in one call. |
| `unreal_read_level_sequence` | `read_level_sequence` | Read what a cutscene animates, and the bindings and tracks that quietly animate nothing. |
| `unreal_read_timeline` | `read_timeline` | Read a Blueprint Timeline: length, loop/autoplay/**replicated**, and every float, vector, colour and event track with its curve shape. |
| `unreal_set_niagara_user_parameter` | `set_niagara_user_parameter` | Set a Niagara system's exposed parameter default (float, int, bool). Refuses other types by name rather than writing something you did not mean. |
| `unreal_add_montage_notify` | `add_montage_notify` | Put an instant notify on a montage at a time, so animation can drive a footstep, a hit window or a sound. Refuses a time outside the montage and a duplicate at the same time. |
| `unreal_remove_montage_notify` | `remove_montage_notify` | Take notifies off a montage by name, or just the one at a given time. Reports how many went and what is left; removing nothing is not reported as success. |
| `unreal_map_input_key` | `map_input_key` | Bind a key to an Input Action, with modifiers. Refuses unknown keys and duplicates. |
| `unreal_unmap_input_key` | `unmap_input_key` | Remove one key binding, and say so honestly when it was not bound. |
| `unreal_get_game_settings` | `get_game_settings` | Read the default GameMode and map, plus the open level's override. |
| `unreal_add_input_mapping` | `add_input_mapping` | Add an action or axis mapping and save it to config, so `InputAction`/`InputAxis` event nodes have something real behind them. |
| `unreal_start_pie` | `start_pie` | Start Play In Editor, including multi-client sessions (`numPlayers`, `listenServer`) to exercise replication. |
| `unreal_pie_status` | `pie_status` | Whether a PIE session is currently running. PIE starts on the next editor tick, so poll this. |
| `unreal_stop_pie` | `stop_pie` | End the PIE session. Always stop PIE before editing further. |

Compiling proves a Blueprint is valid. Running it is the only thing that proves it works, which is
what `start_pie` is for.

**Reading a level matters as much as writing one.** Spawning into a level you have not read is how a
project ends up with two PlayerStarts, a second directional light fighting the first, or a duplicate
of something already there under another name — and on a level someone has spent months dressing,
that is worse than doing nothing. `unreal_list_actors` also reports which actors are Blueprint
instances, which is the fastest way to find the ones with logic worth reading.

One distinction the tools state explicitly because it is the classic level-editing mistake:
`unreal_set_actor_property` changes **one placed instance**; `unreal_set_class_default` changes
**every instance**. The response says which one just happened.

### Structs and enums: the refactor a real project gets

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_save_asset` | `save_asset` | Save any asset to disk - struct, enum, material, Data Table. Source-control aware. |
| `unreal_create_data_table` | `create_data_table` | Create a Data Table backed by a struct. The data-driven route: item 200 is a row, not a rewire. |
| `unreal_add_data_table_row` | `add_data_table_row` | Add one named row and set its values. Field names are checked before anything is written. |
| `unreal_list_data_table_rows` | `list_data_table_rows` | Read rows with their values, paged, because a Data Table is the one asset built to get large. |
| `unreal_rename_component` | `rename_component` | Rename a component and rebind the member variable graphs reach it through. |
| `unreal_remove_component` | `remove_component` | Remove a component, promoting its children rather than deleting them silently. |
| `unreal_remove_function` | `remove_function` | Remove a function graph, refusing while anything still calls it unless forced. |
| `unreal_rename_variable` | `rename_variable` | Rename a variable and rebind every GET and SET node that reads it, in every graph. Editing the descriptor by hand breaks the Blueprint. |
| `unreal_rename_function` | `rename_function` | Renames a function or macro graph, and rebinds any variable whose RepNotify handler it was - a rename that does only the graph half leaves clients silently not reacting. |
| `unreal_rename_event` | `rename_event` | Rename a custom event, and rebind the `CreateDelegate` nodes that bind it by name. Renaming the event alone leaves them pointing at a name that no longer exists, silently. |
| `unreal_set_variable_category` | `set_variable_category` | Set a variable's Category, or a local variable's when `functionName` names its scope. The linter requires every declared variable to carry one. |
| `unreal_set_function_category` | `set_function_category` | Set the Category on a function, macro or event dispatcher. A missing category is a finding on every asset that has one. |
| `unreal_set_function_flags` | `set_function_flags` | Tick a function's Const and/or Pure flags. A UMG property binding must be filled by a pure function, so this is what makes one bindable. |
| `unreal_set_function_access` | `set_function_access` | Set a function to `public`, `protected` or `private` — which is also what the "private function nothing calls" rule reads. |
| `unreal_set_function_metadata` | `set_function_metadata` | Set a function's Tooltip and/or Keywords, the text behind the node menu's search and hover. |
| `unreal_get_function_info` | `get_function_info` | Read every function's Category, Tooltip, Keywords, access and Const/Pure flags — the same facts the linter reads. |
| `unreal_add_local_variable` | `add_local_variable` | Add a local variable to a function graph: visible only to that graph, gone when it returns. |
| `unreal_remove_local_variable` | `remove_local_variable` | Remove a local variable, refusing while nodes in the graph still use it unless forced. |
| `unreal_list_local_variables` | `list_local_variables` | List the local variables of a function graph with their types and defaults. |
| `unreal_rename_local_variable` | `rename_local_variable` | Rename a local variable, rebinding the nodes in its graph that read or write it. |
| `unreal_deduplicate_anim_transitions` | `deduplicate_anim_transitions` | Removes state-machine transitions that duplicate another exactly. Always keeps one, so it cannot strand a state. |
| `unreal_remove_variable` | `remove_variable` | Delete a variable, refusing while graph nodes still use it unless forced — and naming which graphs. |
| `unreal_rename_asset` | `rename_asset` | Rename or move an asset through the editor's asset tools, so every reference to the old path is fixed up. Moving the `.uasset` yourself breaks them silently. |
| `unreal_duplicate_asset` | `duplicate_asset` | Copy an asset — how you start "one more like that one" rather than rebuilding a near-identical asset from scratch. |
| `unreal_find_in_data_tables` | *(composed: `list_assets` + `list_data_table_rows`)* | The only tool that looks **inside** Data Table contents: searches every row name and cell value and returns table, row and field — not the rows. `unreal_search_project` does not index them. |
| `unreal_create_struct` | `create_struct` | Create a user-defined Struct with typed fields, validated before the asset is created. |
| `unreal_add_struct_field` | `add_struct_field` | Append a field to an existing Struct. |
| `unreal_remove_struct_field` | `remove_struct_field` | Take a field off a Struct. Refuses while a Data Table is typed by it unless forced, naming the tables and rows whose column would go. |
| `unreal_rename_struct_field` | `rename_struct_field` | Rename a Struct field, keeping the data; every Data Table typed by the Struct follows. |
| `unreal_remove_enum_entry` | `remove_enum_entry` | Remove an enum entry by display name. Says what happens to values that stored it by number. |
| `unreal_rename_enum_entry` | `rename_enum_entry` | Rename an enum entry's display name; the stored value is unchanged, so nothing using it breaks. |
| `unreal_list_struct_fields` | `list_struct_fields` | Read a Struct's fields: name, type, sub-type, array-ness, default. |
| `unreal_pie_actors` | `pie_actors` | Where matching actors are in every running world, with facing, net role, and whether each is locally controlled. |
| `unreal_teleport_actor` | `teleport_actor` | Move an actor while the game runs, optionally aiming it. Sets the control rotation on a possessed pawn, so aimed abilities actually point where you sent them. |
| `unreal_press_input` | `press_input` | Press an Enhanced Input action in the running game, optionally held. Goes through the same modifiers and triggers a real key press would, so what the game sees is what a player would produce. |
| `unreal_verify_runtime` | *(composite)* | Run the game, sample the values you name, and say whether every world agrees. Names the two failure shapes: values that differ between roles (a replication bug) and values that never changed (nothing wrote them). |
| `unreal_set_variable_type` | `set_variable_type` | Retype an existing member variable, rebinding every Get and Set node through the engine. Compiles afterwards and reports what the retype broke. |
| `unreal_create_asset` | `create_asset` | Create any asset type the editor's New Asset menu can create — InputAction, InputMappingContext, Blackboard, BehaviorTree, SoundCue, CurveFloat, LevelSequence, NiagaraSystem, DataAsset. Refuses the eight types with a dedicated tool, and refuses to overwrite. |
| `unreal_create_enum` | `create_enum` | Create a user-defined Enum with named entries. |
| `unreal_add_enum_entry` | `add_enum_entry` | Add one entry to an **existing** Enum, refusing a duplicate label. |
| `unreal_list_enum_entries` | `list_enum_entries` | Read an Enum's entries. Works on engine enums too, for looking up exact value spellings. |

Six variables called `ItemName`, `ItemIcon`, `ItemCount`, `ItemWeight`, `ItemStackable`,
`ItemRarity` are one `S_ItemData` struct, and every function passing them around gets one pin
instead of six. An integer 0/1/2 standing for "Idle/Chasing/Attacking" is an enum, and the Switch
node then has one clearly-labelled pin per case instead of magic numbers.

Variable types gained two descriptors to make this usable end to end, since a struct you cannot
declare a variable of is decoration: `struct:<Name>` and `enum:<Name>`, accepted anywhere a type
string is (`unreal_add_variable`, `unreal_create_function` inputs and outputs, and struct fields,
so structs can nest). Both resolve by short asset name or full path, and `struct:` also resolves
native engine structs.

The mapping this produced for the project it was built on is written up in
[docs/AVS_SKIN_SYSTEM.md](../docs/AVS_SKIN_SYSTEM.md) - two systems, which one is dead and the
evidence for saying so, and one hypothesis that was tested and found wrong before anything was
changed.

### UMG: Widget Blueprints and the screens built from them

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_create_widget_blueprint` | `create_widget_blueprint` | Create a Widget Blueprint - the asset behind every health bar, menu, HUD and inventory screen. CanvasPanel root by default, the only root that supports free positioning. |
| `unreal_add_widget` | `add_widget` | Add one widget under the root or a named panel: panels, TextBlock, Button, Image, ProgressBar, Border, SizeBox, Spacer, EditableTextBox, CheckBox, Slider, ScrollBox. |
| `unreal_list_widgets` | `list_widgets` | The whole widget hierarchy in depth-first order: name, class, parent, depth, slot class and whether it can hold children. Call it before adding or setting a widget, instead of guessing a name. |
| `unreal_set_widget_property` | `set_widget_property` | Set one property on a widget, or on its layout slot when `onSlot` is true. |
| `unreal_set_widget_property_binding` | *(composite)* | Fill or clear a UMG property binding - the delegate that drives a TextBlock's Text or a ProgressBar's Percent each frame. Pass a function to bind, omit it to clear. |
| `unreal_list_widget_bindings` | `list_widget_bindings` | Every binding a Widget Blueprint has: which property is driven by which function, and the event bindings too. An empty list is the honest answer to "why is this label blank". |
| `unreal_scaffold_widget` | *(composed: create + add widgets + compile + save)* | Build the entire widget in one call. Widgets are added in the order given, so declare a panel before the things inside it. |

### Materials and their instances

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_create_material` | `create_material` | Create a master Material with BaseColor, Metallic and Roughness exposed as **parameters** rather than baked-in constants, so it can be instanced later. |
| `unreal_create_material_instance` | `create_material_instance` | A cheap variation of a parent material that overrides some parameters and shares the rest. Ten coloured variants are ten instances, not ten materials. |
| `unreal_set_material_parameter` | `set_material_parameter` | Override one parameter on a Material Instance. Pass exactly one of scalar, colour or texture, matching the parameter's kind. |
| `unreal_list_material_parameters` | `list_material_parameters` | Every scalar, colour and texture parameter a Material or Instance exposes, with its kind and whether the asset is an instance. |

### Animation, Behavior Trees and Niagara

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_read_anim_blueprint` | `read_anim_blueprint` | An Animation Blueprint's state machines, their states, and the condition that moves between them - the part that decides whether an animation ever plays. |
| `unreal_read_behavior_tree` | `read_behavior_tree` | A Behavior Tree and the blackboard it runs on. The tool for "the enemies are not doing anything"; a Behavior Tree is not a Blueprint, so no other read returns one. |
| `unreal_read_niagara_system` | `read_niagara_system` | A Niagara system's emitters and the user parameters a Blueprint is allowed to set on it. |

### Tracing, planning and orientation

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_map_system` | *(composite)* | Map a concept ("health", "inventory", "door") across the Blueprints it spans: what makes it up, how they reference each other, which are risky, and the order to read them. Call it first on an existing project. |
| `unreal_plan_feature` | *(composite)* | Check a feature request against the project before building it: what already exists, what a change affects, what is new, and the project's own naming and folder conventions. |
| `unreal_trace_variable` | `trace_variable` | Every Get and Set of a variable across the whole project, with the Blueprint and graph each sits in, and where it is declared. Start here when a value is not what it should be. |
| `unreal_trace_function_calls` | `trace_function_calls` | Every call to an **engine** function, and whether it can run. Names can be renamed; the engine function a system must eventually call cannot, which is what makes this find the system that is actually live. |
| `unreal_read_class_defaults` | `read_class_defaults` | What a Blueprint's Class Defaults panel holds, with each property's type and value - the name and current value `unreal_set_class_default` needs first. |
| `unreal_read_asset_properties` | `read_asset_properties` | The settings inside a plain asset - Data Assets, Curves, Sound Classes, Material Parameter Collections. Nothing else here can see inside one. |
| `unreal_set_asset_property` | `set_asset_property` | Change one setting inside a plain asset. The change-request path for configuration that lives in neither a Blueprint nor a Data Table. |
| `unreal_asset_status` | `asset_status` | Whether an asset can actually be written, and if not, why - **before** spending a sequence of edits on it. Check it before editing anything in a project that uses source control. |
| `unreal_find_source` | *(scans the project's C++ on disk)* | Find the project's C++ and which file defines a symbol. Real projects keep base classes and replication in C++, which no Blueprint tool can see. |
| `unreal_guide` | *(serves the bundled docs)* | Read one section of the Unreal guides on demand, rather than loading the whole document. |
| `unreal_list_tools` | *(composite)* | Every tool with a one-line summary and its group, and none of the parameter schemas - how you decide which schemas are worth loading, before `unreal_enable_tools`. |
| `unreal_epic` | *(delegates to Epic's own plugin)* | Reach Epic's first-party UE 5.8 MCP plugin for what this one covers less well: PCG, Gameplay Ability System, StateTree, Sequencer, MetaHuman and more. |
| `unreal_screenshot` | *(composite)* | Capture the active viewport (or a running PIE session) as an image you can actually see. The class of question text cannot settle. |
| `unreal_find_orphans` | *(composite)* | Find actors that lost the partner they depend on: a nav link without its door, a trigger without the thing it triggers. Pairs by position, because the reference is the broken part. |

### C++, the build, and the engine's own tests

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_compile_cpp` | *(runs the build)* | Compile the project's C++ and return the errors. Call it after editing a `.cpp` or `.h`; without it a model edits and guesses. |
| `unreal_hot_reload_cpp` | *(composite)* | Patch the compiled change into the editor that is already open - the Ctrl+Alt+F11 a human presses - so the fix can be tested in the same session it was written in. |
| `unreal_run_tests` | `run_console_command` | Run Unreal's own automation tests and report what failed. Pass `match` for a subset; passing tests are counted, not listed. |
| `unreal_run_batch` | `run_batch` | Run several **bridge** commands inside one editor transaction, so the whole sequence is a single Ctrl+Z. Not a rollback: on failure it stops and leaves earlier steps applied. |

### Data Tables and the rows in them

| Tool | Bridge command | Purpose |
| --- | --- | --- |
| `unreal_set_data_table_row` | `set_data_table_row` | Edit a row that already exists. `unreal_add_data_table_row` refuses when it is there, so this is the repair path. |
| `unreal_remove_data_table_row` | `remove_data_table_row` | Delete one row by name and hand back everything it contained, so the delete can be undone or restored exactly. |
| `unreal_check_data_tables` | *(composite)* | Find Data Table rows whose asset references are empty in some rows and filled in others - a silent, expensive bug no Blueprint audit can see, because a cleared reference is not in a graph. |

## Design notes

What this server is, the choices behind it, and the engine strings no model can guess are in
[docs/DESIGN_NOTES.md](../docs/DESIGN_NOTES.md). It is kept short on purpose; the long-form history of
how each decision was reached lives in git history.
