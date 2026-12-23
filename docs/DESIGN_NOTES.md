# Design decisions

What this server is, the choices behind it, and the engine traps that cost a call if you do not know
them. It is deliberately short: the long-form history of how each decision was reached — one section
per defect, with the measurement that caused it — was removed from the docs to keep them readable,
and lives in git history instead.

## What this server is

A thin translator, not an engine SDK. Each tool call opens a short-lived TCP connection to the
`UnrealMCPBridge` C++ plugin on loopback, sends one line of JSON, reads one line back, and reshapes
it into a compact result for the model. The editor must be running for anything except `unreal_ping`.

## The engine strings you cannot guess

Knowing Unreal well is not enough for these, and each wrong guess costs a failed call:

| thing | the exact form |
|---|---|
| a node's target pin | `self` (the editor labels it "Target") |
| an ordinary node's exec pins | in `execute`, out `then` |
| Branch | `then` / `else` |
| Sequence | `then_0`, `then_1`, ... |
| loop macros (`ForEachLoop`, `WhileLoop`) | `Exec` (capital E) |
| a struct pin default | comma triples: `"0, -90, 0"`, never `(Pitch=0,...)` |
| Rotator member order | Pitch, Yaw, Roll |
| an enum pin default | the entry name, e.g. `SnapToTarget` |
| a static library function's node | needs its `className` (e.g. `KismetSystemLibrary`) |

`unreal_find_node` and `unreal_get_node_signature` read these from live reflection rather than
recall, which is the reliable route when you are unsure.

## The one place a live number lives

Every other number in the docs is history. The current standing costs are exactly one table, in the
[README](../mcp-server/README.md), and `npm run measure:profiles` fails when it stops matching a live
measurement. "Standing cost" means tool definitions **plus** the server `instructions` field, because
a client sends both on every turn.

## Tool profiles

`UNREAL_MCP_PROFILE` selects one of `compact` (the default), `search`, `minimal`, `core`, `lazy` and
`full`.

- `compact` is a single gateway tool, `unreal_call_tool`, about 270 standing tokens, and reaches
  everything; a very small model can run, find and describe on one tool.
- `search` is five tools (about 2.5k) that hand the rest back on request — what `--print-config`
  emits.
- `minimal` is ten fixed tools for a small local model; `core` is the authoring spine; `lazy` adds
  deferred groups; `full` is all 156 tools (about 54k) for a model that wants no indirection.

`unreal_enable_tools({preset: "..."})` names the tools for one job (`diagnose`, `cpp`, `data`, ...)
already chosen, which is cheaper than enabling a whole group.

## Cost modes

`UNREAL_MCP_MODE` is `standard` by default and `max` for everything. `standard` withholds the *list*
of findings from a build reply and reports the score plus the single most important next action,
which is what stops a model claiming success. The stronger answer to "did I actually finish" is
`unreal_verify_feature`: it costs nothing until asked and checks every asset, not just the last one.

## The compact gateway

`compact` exposes one tool and lists no others, so `unreal_call_tool` carries `match` (find a tool),
`schema` (that tool's arguments) and short names (`read`, `build`, `save`, `compile`, `bp`, `fn`,
`var`, `set`, `comment`). A multi-word `match` that does not hit literally is answered by its words,
keeping only the tools that carry **all** of them. `GATEWAY_ONLY` guards confine every one of these
behaviours to `compact`; `search`, `lazy` and `full` advertise their tools directly and must stay
byte-for-byte unchanged.

## Reads are tiered, writes are transactions

- A read goes list graphs -> summarize one graph -> one node's detail, never a raw engine dump.
- Every write runs inside a named editor transaction a human can Ctrl+Z; `unreal_build_graph` places
  nodes, wires them and sets pin defaults in one atomic call.
- Node ids are persistent `NodeGuid`s and survive editor restarts.
- Compiling is not "done": call `unreal_compile_blueprint` after a batch, and `unreal_verify_feature`
  before reporting the work finished.

## Environment traps

- **Two editors open** is a silent wrong-project edit. Run `unreal_doctor` first.
- **A modal dialog** in the editor blocks the bridge: it accepts the connection and never answers, so
  calls hang out to a timeout instead of failing fast.
- **A stale plugin** looks like several unrelated broken features at once; the doctor names the fix.
- The project index (`unreal_search_project`, `unreal_get_project_overview`) covers Blueprints under
  `/Game` only, cached in the target project's `Saved/UnrealMCPBridge/index.json`.
  `unreal_find_references` uses the AssetRegistry directly and needs no index.

## Security

The bridge binds to loopback and nothing else. There is no authentication and no encryption, and the
loopback bind is the entire boundary — do not expose the port.

## Where the rest lives

- [README](../mcp-server/README.md) — the manual and the tool reference.
- [FORK_COMPARISON.md](FORK_COMPARISON.md) — measured head-to-head against the K2-Workbench fork.
- [AGENT_WORKFLOW.md](AGENT_WORKFLOW.md), [RECIPES.md](RECIPES.md),
  [BLUEPRINT_HANDBOOK.md](BLUEPRINT_HANDBOOK.md) — served as MCP prompts.
- [COMPLAINTS_SOLVED.md](COMPLAINTS_SOLVED.md) — the complaint matrix and its statuses.
