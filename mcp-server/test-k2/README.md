# K2-Workbench tests, run against THIS server

These are the test files from the colleague's fork (`K2-Workbench`, tag `v0.1.4`) that are **not
byte-identical** to ours, copied here so his assertions can be checked against our implementation.

## What was compared

`K2-Workbench/mcp-server/test` holds **124** `*.test.mjs` files. Compared against our
`test/` by content hash:

| | files | meaning |
|---|---|---|
| identical | 102 | already covered by our own suite — nothing to port |
| differing | 15 | same file, his assertions moved on — copied here |
| his-only   | 7  | new files he added — copied here |
| **ported** | **22** | the two rows above, in this folder |

They are renamed `*.k2test.mjs` on purpose: `node --test` (the default discovery) picks up
`*.test.mjs`, so without the rename our unit run would swallow these and go red for his reasons.
Our suite stays green; this one is opt-in.

```
npm run test:unit   # our 1195, must stay 0 failing
npm run test:k2     # this folder, evaluated against our dist/
```

Both run against `dist/`, so `npm run emit` first (or run `npm test`, which emits).

## Result against our code

**165 subtests, 135 pass, 30 fail.** The 30 fall into three groups:

- **A — his feature, absent here** (not applicable): the `k2_call` gateway (we now ship a `compact`
  profile of our own, but under `unreal_call_tool`, not his `k2_call`), the modules `aiLayout` /
  `blueprintReader` / `projectContext` / `responseFile` / `profileInsights` / `compactOperations`,
  and the `k2_*` composite patches. These are whole subsystems we do not have, not bugs.
- **B — his branding, paths or defaults**: his server entry is named `k2_workbench` (ours is
  `unreal`), his plugin folder is `Plugins/K2Workbench/` (ours `Plugins/UnrealMCPBridge/`), and a few
  of his no-editor skip guards only match his error text. His server defaults to his `compact`
  profile; ours defaults to `full` in-process and emits `search` from `--print-config`.
- **C — real divergence in shared code**: a module both servers ship, where our behaviour differs.
  These are the only ones worth acting on, and are listed below.

## Class C — fixed here after this comparison

| test | our bug |
|---|---|
| `compactRows.k2test.mjs` — "Blueprint Private is independent of the variable category" | `VARIABLE_FLAGS` in `src/compactRows.ts` omitted `"private"`, so a `private:false` variable kept the key. One word. |
| `scaffoldWidget.k2test.mjs` — "widget scaffold uses the editor's widget property parameter" | `src/scaffoldWidget.ts` sent `widgetName`; the bridge param is `widget` (as our own `index.ts` already used). Every widget property was silently dropped. |
| `graph-dsl-compile.k2test.mjs` — "native graph DSL keeps callable ownership and branch defaults and skips ghost stubs" | `src/graphDsl.ts` / `graphDslCompile.ts` did not skip ghost nodes, dropped `functionOwner`/`className` on calls, ignored a branch's default `Condition`, and rendered an empty entry as `; nothing wired` — a `;` comment that swallowed the closing paren and broke our own parser on round-trip. Ported from his copy of the shared module. |

After these, our unit suite is still **1195 pass / 0 fail**.

## Class C — still open

`scaffold.k2test.mjs` (2 subtests): his `scaffoldBlueprint` forwards per-variable member settings
(`blueprintReadOnly`, `instanceEditable`, `uiMin`, `clampMax`, `category`, including explicit
`false`) into `add_variable`, and refuses up front — after a single `ping` — when the editor
predates variable-details support (`/Restart Unreal Editor/`). Ours accepts only
`{ name, type, defaultValue }`.

This is not a bug in ours so much as a feature he added on top of the shared scaffold; it depends
on his `variableDetails.ts`, which we do not have. Our `add_variable` and
`unreal_set_variable_attributes` already carry these attributes at the tool level, so the gap is
the scaffold's pass-through, not the capability itself.
