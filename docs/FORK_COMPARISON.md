# Head-to-head with the K2-Workbench fork

The colleague's fork (`K2-Workbench`, tag `v0.1.4`) speaks the same loopback bridge protocol as this
server, so one agent harness can drive either of them against the **same live editor, with the same
model, on the same tasks**. The numbers on this page come from exactly that — not an estimate of an
ideal call path, but what a real model actually spent.

Harness: [`mcp-server/scripts/trial-agent-tasks.mjs`](../mcp-server/scripts/trial-agent-tasks.mjs),
this server's `compact` profile. One paired run is:

```bash
node scripts/trial-agent-tasks.mjs --tasks create,extend,rename,comment,pin,search,rmnode \
  --steps 16 --compare <fork>/mcp-server/dist/index.js
```

Every pass/fail verdict is read from the bridge directly, not from the server's own replies, so a
server cannot flatter itself. `wire` is what a client actually sends each turn, summed — the honest
input cost before prompt caching; the provider's `prompt_tokens` is reported alongside it.

## The seven tasks both servers can finish

Five paired runs, the ten-task suite narrowed to the seven both complete, ≤16 steps each. Both sides
passed **7/7 in every run**:

| run | ours: calls / wire | fork: calls / wire |
|---|---:|---:|
| 1 | 71 / 116,240 | 88 / 161,556 |
| 2 | 62 / 103,213 | 89 / 167,956 |
| 3 | 75 / 161,581 | 104 / 205,394 |
| 4 | 66 / 118,063 | 102 / 181,010 |
| 5 | 56 / 86,255 | 83 / 155,075 |
| **avg** | **66.0 / 117,070** | 93.2 / 174,198 |

Per task (mean over the five runs) — ours is cheaper on every one, on both calls and wire:

| task | ours calls | ours wire | fork calls | fork wire |
|---|---:|---:|---:|---:|
| create | 8.2 | 11,497 | 8.2 | 13,128 |
| extend | 7.8 | 9,842 | 10.2 | 13,625 |
| rename | 5.4 | 5,555 | 10.4 | 14,055 |
| comment | 14.0 | 32,408 | 20.2 | 51,385 |
| pin | 11.2 | 23,230 | 16.6 | 37,522 |
| search | 8.6 | 14,936 | 10.2 | 16,148 |
| rmnode | 10.8 | 19,602 | 17.4 | 28,336 |

The gap is widest exactly where discovery dominates — `rename` at 2.5x, then `comment` and `pin` —
which is the case the multi-word `match` fix was aimed at. On `create` the two now tie on calls and
ours is ~12% cheaper on `wire`; before that fix `create` was ~19% *dearer* than the fork.

## All ten tasks, including the three the fork cannot finish

Three paired runs of the full ten-task suite:

| run | ours: calls / wire | ours pass | fork: calls / wire | fork pass |
|---|---:|---:|---:|---:|
| 1 | 100 / 174,403 | **10/10** | 204 / 399,376 | 7/10 |
| 2 | 91 / 180,673 | **10/10** | 203 / 420,917 | 7/10 |
| 3 | 99 / 166,339 | **10/10** | 203 / 421,625 | 7/10 |
| **avg** | **96.7 / 173,805** | **30/30** | 203.3 / 413,973 | 21/30 |

Ours is 30/30; the fork fails the same three tasks every run — `varflags`, `localvar` and `fnmeta` —
and the failure is not where a first reading would put it. On the **seven** tasks both complete, the
two are level on `wire` (~166–181k ours against ~165–172k fork) and close on calls. The whole gap is
those three, where the fork burns 60–100k `wire` each, calling `k2_apply_blueprint_patch` (or hunting
for it) for forty-odd steps and never setting the field.

Those three are exactly the operations this fork exists to build: `unreal_set_variable_attributes`,
`unreal_add_local_variable` and `unreal_set_function_category` are each a named tool that resolves in
one or two calls, where the fork's single `patch` operation hides the same capability behind a schema
its model does not reach for. The lesson is the opposite of "the fork cannot do the work" — it can,
and its model still cannot find the door.

The suite used to include `funcflags` (mark a function Pure) and reported the fork could not do two
tasks. That was half wrong, and worth stating: "our model did not find it" is not "the fork cannot".
Its `k2_apply_blueprint_patch` covers `variable-meta`, `function-meta` and `locals`, so `varflags`,
`localvar` and `fnmeta` are on its surface. It genuinely cannot do `funcflags` — its `function-meta`
has no `pure` and it has no `set_function_flags` at all — so that task is gone, and every task here is
one the fork nominally covers.

## The ten scenarios

| task | what it does |
|---|---|
| `create` | make a Blueprint with a float `Health` = 100, compile and save it |
| `extend` | add a `Stamina` variable, leaving the existing `Health` and BeginPlay print intact |
| `rename` | rename `Health` to `MaxHealth` and rebind the node that reads it |
| `comment` | add a comment box "Play Start", leaving the graph alone |
| `pin` | change the existing BeginPlay print literal to "new" |
| `search` | find a Blueprint the request never gives the path for, then add a bool `Ready` to it |
| `varflags` | tick Instance Editable and Blueprint Read Only on an existing variable |
| `localvar` | declare a local variable *inside* an existing function, not on the Blueprint |
| `fnmeta` | give an existing function a palette category, leaving its signature intact |
| `rmnode` | delete one node from a chain and leave the event standing |

## What the numbers are, and are not

- Measured December 2026, one model (`deepseek/deepseek-v4.1-flash` via omniroute), one provider,
  one editor. A different model can reorder the two.
- `wire` is dominated by discovery replies, which is why the per-task spread is wide — the fork's own
  runs range from 100k to 129k on the same five tasks. Read the direction across runs, not one run.
- These are *current* results, not the frozen record in [DESIGN_NOTES.md](DESIGN_NOTES.md): they
  change when either server changes, which is why they live here and the
  [README](../mcp-server/README.md) links them directly. The design note that drove the discovery
  work is
  [A compact session's cost is discovery](DESIGN_NOTES.md#a-compact-sessions-cost-is-discovery-and-discovery-had-the-forks-shape-all-along).
