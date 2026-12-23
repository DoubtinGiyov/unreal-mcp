#!/usr/bin/env node
// What does a whole TASK cost, and does dispatch mode make it cheaper or dearer?
//
// Everything else here measures one number at a time: measure-profiles guards the standing cost of
// the tool definitions, measure-reads guards what a single reply costs. Neither answers the question
// a frontier model's bill is actually made of, which is what it costs to finish a piece of work.
//
// The modes trade against each other and nobody had put a number on the trade:
//
//   full     every tool advertised. Large standing cost, paid once and then served from the prompt
//            cache, and each call is a direct call with no wrapper.
//   search   five tools advertised. Tiny standing cost, but every call goes through
//            unreal_call_tool, which costs a wrapper on the way in and can add guidance on the way
//            out - and that is per call, so it grows with the task while the standing saving does
//            not.
//   compact  ONE tool advertised (~270 standing against full's ~53.8k), with run, find and describe
//            all on it. Cheapest to hold, and the only mode that also pays a DISCOVERY cost: a
//            caller must find the tools (`match`) and read their arguments (`schema`) before it can
//            act. That cost is charged here, once, on the first pass - the honest way to answer
//            "does the cheap standing block just move the cost into the work".
//
// So there is a break-even, and where it sits decides which mode to recommend. Guessing at it would
// be exactly the kind of unmeasured claim the rest of this repo exists to avoid.
//
// A note on the standing cost, because it is easy to overstate. The tool list is sent before the
// system prompt and the messages, so with prompt caching it is paid at full price ONCE and read
// cheaply after that. It is NOT re-charged per turn. What re-charges it is a change to the tool
// list, which is why unreal_enable_tools is expensive and unreal_call_tool exists.
//
// Usage: node scripts/measure-task-cost.mjs        (needs an editor open)

import { startAndInitialize, listTools, estimateTokens } from "./lib/mcpStdio.mjs";

const SCRATCH = "/Game/MCPTaskCost/BP_TaskCostProbe";

/** The steps a "find this bug and fix it" task actually takes, in order. */
const TASK = [
  ["create the Blueprint", "unreal_create_blueprint", { packagePath: SCRATCH, parentClass: "Actor" }],
  [
    "build a graph with an orphan node",
    "unreal_build_graph",
    {
      path: SCRATCH,
      graphName: "EventGraph",
      nodes: [
        { ref: "ev", nodeType: "Event", eventName: "ReceiveBeginPlay" },
        { ref: "say", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
        // The defect: a second PrintString wired to nothing, which is what a node left behind by
        // moved wiring looks like. Same shape trial-diagnose plants, so the two agree on the task.
        { ref: "stray", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
      ],
      connections: [{ from: "ev.then", to: "say.execute" }],
      compile: true,
    },
  ],
  ["review the Blueprint", "unreal_review_blueprint", { path: SCRATCH }],
  ["compile it", "unreal_compile_blueprint", { path: SCRATCH }],
  ["explain the graph", "unreal_explain_graph", { path: SCRATCH, graphName: "EventGraph" }],
  ["clean up the Blueprint", "unreal_cleanup_blueprint", { path: SCRATCH, dryRun: false }],
  ["re-review to confirm", "unreal_review_blueprint", { path: SCRATCH }],
  ["delete the trial asset", "unreal_delete_asset", { path: SCRATCH, force: true }],
];

const MODES = ["full", "search", "compact"];
/** `full` advertises everything, so it calls each tool directly; the rest defer and dispatch. */
const isDirect = (mode) => mode === "full";
const dispatch = (tool, args) => ({ name: "unreal_call_tool", arguments: { tool, args } });

async function run(mode) {
  const server = await startAndInitialize({ UNREAL_MCP_PROFILE: mode }, `task-cost-${mode}`);
  const listed = await listTools(server);

  // Start from nothing, every time.
  //
  // The task creates an asset and deletes it at the end, so a run that dies in the middle leaves it
  // behind and the NEXT run fails on "package_already_exists" - which happened twice while this was
  // being written. A benchmark that only works on a clean machine is one nobody runs twice. Not
  // counted: this is setup, and charging it to the mode would flatter whichever ran second.
  await server
    .request(
      "tools/call",
      isDirect(mode)
        ? { name: "unreal_delete_asset", arguments: { path: SCRATCH, force: true } }
        : dispatch("unreal_delete_asset", { path: SCRATCH, force: true })
    )
    .catch(() => undefined);

  // The task is run TWICE, and the two runs are reported separately.
  //
  // Dispatch delivers GROUND_TRUTH - the pin names and node kinds a model cannot derive - alongside
  // the first authoring call of a session, and never again. Measured: build_graph through the
  // dispatcher costs 381 tokens the first time in two content blocks, and 108 the second in one,
  // which is CHEAPER than the 124 the direct call costs. Charging that 273 to every run made
  // dispatch look 521 tokens worse per task when most of the gap is paid once and never repeats.
  //
  // So run one is "a session's first pass" and run two is "every pass after", and the break-even
  // below uses the second, because a session that does the task once is not the case anybody is
  // worried about.
  const runs = [];
  for (let pass = 0; pass < 2; pass++) runs.push(await onePass(pass === 0));
  server.child.kill();
  return {
    mode,
    standing: listed.tokens,
    tools: listed.tools.length,
    first: runs[0],
    repeat: runs[1],
    perStep: runs[1].perStep,
  };

  async function onePass(firstPass) {
    let replyTokens = 0;
    let requestTokens = 0;
    const perStep = [];

    // Discovery, charged ONCE, on the first pass, and only where it applies.
    //
    // On `full` a caller never pays this: the tools are all in the list with their schemas. On
    // `search` it pays for schemas only for the tools it has not enabled. On `compact` there is no
    // list at all, so a caller must find the tools and read their arguments through the gateway
    // before it can act - and this is where the cheap standing block's cost lands. Measured with no
    // bridge: a census is ~0.5k, the schemas for a seven-tool task ~1.8k. Skipped on the second pass,
    // because by then it is in the conversation and served from the cache.
    if (firstPass && mode === "compact") {
      for (const [label, args] of [
        ["discover: find the tools", { match: "find this bug and fix it in a blueprint" }],
        ["discover: read their arguments", { schema: TASK.map(([, tool]) => tool) }],
      ]) {
        requestTokens += estimateTokens(JSON.stringify({ name: "unreal_call_tool", arguments: args }).length);
        const res = await server.request("tools/call", { name: "unreal_call_tool", arguments: args });
        const text = (res?.result?.content ?? []).map((c) => c.text ?? "").join("\n");
        const t = estimateTokens(text.length);
        replyTokens += t;
        perStep.push({ label, tokens: t });
      }
    }

    for (const [label, tool, args] of TASK) {
      // In dispatch mode nothing but the meta-tools is advertised, so every step goes through the
      // dispatcher exactly as a model would have to.
      const outgoing = isDirect(mode) ? { name: tool, arguments: args } : dispatch(tool, args);

      requestTokens += estimateTokens(JSON.stringify(outgoing).length);
      const res = await server.request("tools/call", { name: outgoing.name, arguments: outgoing.arguments });
      const text = (res?.result?.content ?? []).map((c) => c.text ?? "").join("\n");
      // Refuse to report a cost for a call that failed.
      //
      // The first run of this script passed `params` where the dispatcher wants `args`, so every step
      // came back as the same validation error - and search "won" by 308 tokens per task, because an
      // error is short. Eight identical step costs is what gave it away. A benchmark that silently
      // measures failures reports whichever mode fails more cheaply.
      if (res?.result?.isError) {
        console.error(`\n${mode}: "${label}" failed, so there is nothing to measure:`);
        console.error(`  ${text.slice(0, 300)}`);
        process.exit(1);
      }

      const t = estimateTokens(text.length);
      replyTokens += t;
      perStep.push({ label, tokens: t });
    }

    return { replyTokens, requestTokens, perStep };
  }
}

const results = [];
for (const mode of MODES) results.push(await run(mode));

const PAD = 10;
const cols = results.map((r) => r.mode);
console.log(`\n  ${"step".padEnd(34)}${cols.map((c) => c.padStart(PAD)).join("")}`);
console.log(`  ${"-".repeat(34)}${"-".repeat(PAD * cols.length)}`);
const labels = [...new Set(results.flatMap((r) => r.perStep.map((s) => s.label)))];
for (const label of labels) {
  console.log(
    `  ${label.padEnd(34)}${results
      .map((r) => String(r.perStep.find((s) => s.label === label)?.tokens ?? "-").padStart(PAD))
      .join("")}`
  );
}

const row = (label, vals) =>
  console.log(`  ${label.padEnd(34)}${vals.map((v) => String(v).padStart(PAD)).join("")}`);
console.log("");
row("tools advertised", results.map((r) => r.tools));
row("standing (paid once, then cached)", results.map((r) => r.standing));
row("requests sent", results.map((r) => r.first.requestTokens));
row("replies, first pass", results.map((r) => r.first.replyTokens));
row("replies, second pass", results.map((r) => r.repeat.replyTokens));
console.log("");
const cost = (r, pass) => r[pass].requestTokens + r[pass].replyTokens;
row("first run of this task", results.map((r) => r.standing + cost(r, "first")));
row("every run after", results.map((r) => cost(r, "repeat")));

const full = results.find((r) => r.mode === "full");
console.log("");
for (const r of results.filter((x) => x.mode !== "full")) {
  const standingSaved = full.standing - r.standing;
  const perTaskExtra = cost(r, "repeat") - cost(full, "repeat");
  if (perTaskExtra <= 0) {
    console.log(
      `  ${r.mode}: cheaper on BOTH counts - ${standingSaved} tokens of standing cost saved, and ` +
        `${-perTaskExtra} fewer tokens per run of the task.`
    );
  } else {
    const breakEven = standingSaved / perTaskExtra;
    console.log(
      `  ${r.mode}: saves ${standingSaved} standing tokens and costs ${perTaskExtra} more per run of ` +
        `this ${TASK.length}-call task, so it stays ahead for the first ${breakEven.toFixed(1)} runs - ` +
        `about ${Math.round(breakEven * TASK.length)} calls - and is dearer after that.`
    );
  }
}
