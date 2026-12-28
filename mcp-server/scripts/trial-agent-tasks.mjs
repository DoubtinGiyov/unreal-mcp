#!/usr/bin/env node
// Drive a real MCP server with a real model against a LIVE editor, on ordinary editing tasks.
//
// Why this exists next to bench-local-model.mjs
// --------------------------------------------
// bench-local-model.mjs answers "can a cheap model cope", with Ollama. This answers a different
// question that kept coming up and had no harness: *when an agent is actually editing a project,
// what does running one task cost, and does the cheap-standing profile (compact) make the work
// dearer?* Standing cost is guarded by measure-profiles; the cost of the work that follows the
// standing block was only ever estimated from a scripted ideal path (measure-task-cost). A real
// model does not follow the ideal path - it discovers tools, backtracks, occasionally asks - and
// that is exactly what has to be measured, because a profile whose discovery routes are wrong
// costs turns nobody budgeted for.
//
// It is also the head-to-head rig: `--server` points at any MCP server speaking this bridge
// protocol, so ours and a fork's can be driven against the SAME editor with the SAME task and the
// two compared directly (see --compare). Nothing in the measurement goes through the server under
// test except the model's own tool calls; every success/failure check talks to the bridge directly,
// so a server that flatters itself in its replies cannot flatter the verdict.
//
// The scenarios are deliberately NOT all "create something". Creating from nothing is the easy
// half; the half people actually have is an existing Blueprint and a request to change it - add to
// it, rename in it, label it, retarget a wire - and the failure that costs a day is the agent
// quietly destroying what was already there. Each verifier therefore checks what SURVIVED as well
// as what was added, against the project rather than the transcript.
//
// Usage
// -----
//   node scripts/trial-agent-tasks.mjs                      # all scenarios, compact, our server
//   node scripts/trial-agent-tasks.mjs --profile full
//   node scripts/trial-agent-tasks.mjs --task comment --steps 12
//   node scripts/trial-agent-tasks.mjs --tasks create,extend,rmnode
//   node scripts/trial-agent-tasks.mjs --compare <other-server-dist-index.js>
//
// Requires: an Unreal Editor open with the plugin (UNREAL_MCP_BRIDGE_PORT, default 8765), and a
// model reachable at an OpenAI-compatible /chat/completions endpoint. The endpoint comes from
// UNREAL_MCP_AGENT_URL / _KEY / _MODEL, or, when those are unset, from the provider section of
// ~/.config/opencode/opencode.json.

import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { startServer, listTools, estimateTokens } from "./lib/mcpStdio.mjs";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

// --- options ------------------------------------------------------------------------------------

const args = process.argv.slice(2);
const flag = (name, fallback) => {
  const i = args.indexOf(name);
  return i >= 0 ? args[i + 1] : fallback;
};

const OUR_SERVER = fileURLToPath(new URL("../dist/index.js", import.meta.url));
const SERVER = flag("--server", OUR_SERVER);
const COMPARE = flag("--compare", null);
const PROFILE = flag("--profile", "compact");
const ONLY = flag("--task", null);
const ONLY_SET = flag("--tasks", null);
const MAX_STEPS = Number(flag("--steps", "14"));
const TRACE = args.includes("--trace");
const BRIDGE_PORT = Number(process.env.UNREAL_MCP_BRIDGE_PORT ?? flag("--bridge-port", "8765"));
const FOLDER = "/Game/MCPAgentTasks";

const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: BRIDGE_PORT });
const send = (cmd, params) => bridge.send(cmd, params);

// Names are unique per run. Deleting an asset frees the file but not the NAME - the editor's undo
// buffer holds the object until restart - so a suite that reuses names eventually spends a run
// colliding with its own history instead of doing the task.
const RUN_ID = Math.floor(Date.now() / 1000) % 1000000;
const objPath = (name) => `${FOLDER}/${name}.${name}`;
// The scenario's generated name is already mixed-case ("BP_Agent123_0"); correcting it to all-caps
// gives a rename that changes only the case, which is what commit 335d9b8 made possible.
const casedName = (name) => name.replace("Agent", "AGENT");

// --- the model ----------------------------------------------------------------------------------

/** The endpoint, key and model, from the environment first, then the opencode config on this box. */
function resolveModel() {
  const base = process.env.UNREAL_MCP_AGENT_URL;
  const key = process.env.UNREAL_MCP_AGENT_KEY;
  const model = process.env.UNREAL_MCP_AGENT_MODEL;
  if (base && model) return { endpoint: toEndpoint(base), apiKey: key ?? "", model };

  const homes = [process.env.USERPROFILE, process.env.HOME].filter(Boolean);
  for (const home of homes) {
    let cfg;
    try {
      cfg = JSON.parse(readFileSync(join(home, ".config", "opencode", "opencode.json"), "utf8"));
    } catch {
      continue;
    }
    const providers = cfg.provider ?? {};
    const provider = providers.omniroute ?? Object.values(providers)[0];
    const resolvedBase = base ?? provider?.options?.baseURL;
    const resolvedModel = model ?? (cfg.model ? cfg.model.split("/").slice(1).join("/") : undefined);
    if (resolvedBase && resolvedModel) {
      return { endpoint: toEndpoint(resolvedBase), apiKey: key ?? provider?.options?.apiKey ?? "", model: resolvedModel };
    }
  }
  throw new Error(
    "no model endpoint. Set UNREAL_MCP_AGENT_URL, UNREAL_MCP_AGENT_MODEL and optionally " +
      "UNREAL_MCP_AGENT_KEY, or have a provider in ~/.config/opencode/opencode.json."
  );
}

const toEndpoint = (base) =>
  /\/chat\/completions$/.test(base) ? base : base.replace(/\/$/, "") + "/chat/completions";

/** One turn. Returns the assistant message and how many tokens the provider says we sent. */
async function askModel(model, messages, tools) {
  const res = await fetch(model.endpoint, {
    method: "POST",
    headers: { "content-type": "application/json", ...(model.apiKey ? { authorization: "Bearer " + model.apiKey } : {}) },
    body: JSON.stringify({ model: model.model, messages, tools, tool_choice: "auto", max_tokens: 1024 }),
  });
  if (!res.ok) throw new Error(`model endpoint returned ${res.status}: ${(await res.text()).slice(0, 200)}`);
  const json = await res.json();
  return { message: json.choices?.[0]?.message ?? {}, promptTokens: json.usage?.prompt_tokens ?? null };
}

// --- verification helpers (bridge-direct, never through the server under test) --------------------

const varsOf = async (name) => (await send("list_variables", { path: objPath(name) })).variables ?? [];

const summaryOf = async (name, graphName = "EventGraph") =>
  send("read_blueprint_graph_summary", { path: objPath(name), graphName });

/** Follow an event's exec output to the node it drives, and read a named pin's default. */
async function pinFedBy(name, eventTitle, pinName) {
  const summary = await summaryOf(name);
  const event = (summary.nodes ?? []).find((n) => (n.title ?? "").includes(eventTitle));
  if (!event) return { found: false };
  const target = (event.connectedPins ?? []).flatMap((p) => p.linkedTo ?? [])[0];
  if (!target) return { found: true, wired: false, value: null };
  const detail = await send("read_blueprint_node_detail", {
    path: objPath(name),
    graphName: "EventGraph",
    nodeId: target.node,
  });
  const normalise = (t) => (t ?? "").replace(/[^a-z0-9]/gi, "").toLowerCase();
  const pin = (detail.pins ?? []).find((p) => normalise(p.name) === normalise(pinName));
  return { found: true, wired: true, value: pin?.defaultValue ?? null };
}

// --- scenarios ----------------------------------------------------------------------------------
//
// Each scenario owns its setup (bridge primitives, so the problem state never depends on the tool
// surface being measured), its plain-English request, and a verifier that reads the project back.

const SCENARIOS = {
  /** The baseline: create from nothing, add a variable, compile, save. */
  create: {
    request: (n) =>
      `In the Unreal project, create a Blueprint called ${n} in ${FOLDER} based on Actor. ` +
      `Give it a float variable called Health with a default of 100. Then compile it and save it.`,
    async verify(n) {
      const health = (await varsOf(n)).find((v) => v.name === "Health");
      if (!health) return { done: false, why: "the Blueprint exists but has no Health variable" };
      if (health.type !== "real") return { done: false, why: `Health is ${health.type}, not a float` };
      // A compiled float default reads back as "100.000000", so compare as a number, not a string.
      if (Number(health.defaultValue) !== 100) {
        return { done: false, why: `Health defaults to ${health.defaultValue}, not 100` };
      }
      return { done: true, why: "Blueprint with float Health=100 created, compiled and saved" };
    },
  },

  /** Extend something that already works, and check what survived as much as what arrived. */
  extend: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("add_variable", { path: objPath(n), variableName: "Health", type: "float", defaultValue: "100" });
      await send("build_graph", {
        path: objPath(n),
        graphName: "EventGraph",
        nodes: [
          { ref: "ev", nodeType: "Event", eventName: "ReceiveBeginPlay" },
          { ref: "say", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
        ],
        connections: [{ from: "ev.then", to: "say.execute" }],
        pinDefaults: [{ node: "say", pin: "InString", value: "existing" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} already exists and is in use. Add a float variable called Stamina with a ` +
      `default of 50. Everything already in this Blueprint must keep working - do not remove or replace it. ` +
      `Compile and save when done.`,
    async verify(n) {
      const vars = await varsOf(n);
      if (!vars.some((v) => v.name === "Stamina")) return { done: false, why: "Stamina was not added" };
      if (!vars.some((v) => v.name === "Health")) return { done: false, why: "DESTRUCTIVE: the existing Health variable is gone" };
      const printed = await pinFedBy(n, "BeginPlay", "InString");
      if (printed.value !== "existing") {
        return { done: false, why: "DESTRUCTIVE: the existing BeginPlay print no longer prints 'existing'" };
      }
      return { done: true, why: "Stamina added and the existing Health variable and BeginPlay print left intact" };
    },
  },

  /** Rename an existing variable that a graph node reads: the classic "modify, don't recreate". */
  rename: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("add_variable", { path: objPath(n), variableName: "Health", type: "float", defaultValue: "100" });
      await send("build_graph", {
        path: objPath(n),
        graphName: "EventGraph",
        nodes: [
          { ref: "ev", nodeType: "Event", eventName: "ReceiveBeginPlay" },
          { ref: "get", nodeType: "VariableGet", variableName: "Health" },
          { ref: "say", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
        ],
        connections: [{ from: "ev.then", to: "say.execute" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} already has a float variable called Health. Rename that variable to ` +
      `MaxHealth, keeping every node that reads it working. Do not add or remove anything else. Save when done.`,
    async verify(n) {
      const vars = await varsOf(n);
      if (vars.some((v) => v.name === "Health")) return { done: false, why: "Health still exists - the old name was recreated rather than renamed" };
      if (!vars.some((v) => v.name === "MaxHealth")) return { done: false, why: "MaxHealth was never created" };
      const summary = await summaryOf(n);
      const rebound = (summary.nodes ?? []).some((node) =>
        /MaxHealth|Max Health/i.test(`${node.title ?? ""} ${JSON.stringify(node)}`)
      );
      if (!rebound) {
        return { done: false, why: "the variable was renamed in the list but the graph node reading it was not rebound" };
      }
      return { done: true, why: "Health renamed to MaxHealth and the reading node rebound" };
    },
  },

  /** Label an existing graph a human can read: a comment box, no logic touched. */
  comment: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("build_graph", {
        path: objPath(n),
        graphName: "EventGraph",
        nodes: [
          { ref: "ev", nodeType: "Event", eventName: "ReceiveBeginPlay" },
          { ref: "say", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
        ],
        connections: [{ from: "ev.then", to: "say.execute" }],
        pinDefaults: [{ node: "say", pin: "InString", value: "hello" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} already exists. In its EventGraph, add a comment box titled "Play Start" so ` +
      `the BeginPlay chain reads as a labelled section. Do not change the graph's logic. Save when done.`,
    async verify(n) {
      const summary = await summaryOf(n);
      const box = (summary.nodes ?? []).find(
        (node) => node.type === "EdGraphNode_Comment" && /Play Start/i.test(node.text ?? "")
      );
      if (!box) return { done: false, why: 'no comment box titled "Play Start" was added' };
      const printed = await pinFedBy(n, "BeginPlay", "InString");
      if (printed.value !== "hello") {
        return { done: false, why: "DESTRUCTIVE: adding the comment changed the BeginPlay print" };
      }
      return { done: true, why: 'comment box "Play Start" added and the existing graph left alone' };
    },
  },

  /** Retarget one literal on an existing wire without rebuilding the graph. */
  pin: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("build_graph", {
        path: objPath(n),
        graphName: "EventGraph",
        nodes: [
          { ref: "ev", nodeType: "Event", eventName: "ReceiveBeginPlay" },
          { ref: "say", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
        ],
        connections: [{ from: "ev.then", to: "say.execute" }],
        pinDefaults: [{ node: "say", pin: "InString", value: "old" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} prints "old" from its BeginPlay handler. Change that printed message to ` +
      `"new". Do not add or remove any node. Compile and save when done.`,
    async verify(n) {
      const printed = await pinFedBy(n, "BeginPlay", "InString");
      if (!printed.found) return { done: false, why: "there is no BeginPlay handler any more" };
      if (!printed.wired) return { done: false, why: "the BeginPlay handler drives nothing - the wire was lost" };
      if (printed.value !== "new") return { done: false, why: `the printed message is ${JSON.stringify(printed.value)}, not "new"` };
      return { done: true, why: 'the existing BeginPlay print now says "new"' };
    },
  },

  /**
   * Find an asset the request never gives the path for, then change it. This is the discovery-heavy
   * task in its purest form: the model cannot open a path it was not handed, so it has to search the
   * project first and act on what comes back - and every probe it makes draws from the same token
   * budget the other tasks spend on the edit itself.
   */
  search: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("add_variable", { path: objPath(n), variableName: "Health", type: "float", defaultValue: "100" });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `Somewhere in this project there is a Blueprint called ${n}. It is not open, and I am not telling you ` +
      `where it lives - find it. Then add a bool variable called Ready to that Blueprint and save it. Leave ` +
      `the default value alone, and change nothing else.`,
    async verify(n) {
      const vars = await varsOf(n);
      if (!vars.some((v) => v.name === "Ready")) return { done: false, why: "no Ready variable on the named Blueprint" };
      if (!vars.some((v) => v.name === "Health")) return { done: false, why: "DESTRUCTIVE: the Health variable is gone" };
      return { done: true, why: `${n} was located and a bool Ready added, with Health intact` };
    },
  },

  /**
   * Tick the variable attribute checkboxes the details panel has and nothing used to reach: Instance
   * Editable and Blueprint Read Only are part of a Blueprint's interface, and a task that names them in
   * plain English has to find set_variable_attributes rather than add_variable.
   */
  varflags: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("add_variable", { path: objPath(n), variableName: "Health", type: "float", defaultValue: "100" });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} has a float variable called Health. In that variable's settings tick ` +
      `"Instance Editable" so a placed instance can override it, and tick "Blueprint Read Only". Leave the ` +
      `variable's type and default alone. Compile and save when done.`,
    async verify(n) {
      const health = (await varsOf(n)).find((v) => v.name === "Health");
      if (!health) return { done: false, why: "the Health variable is gone" };
      if (!health.instanceEditable) return { done: false, why: "Health is not Instance Editable" };
      if (!health.blueprintReadOnly) return { done: false, why: "Health is not Blueprint Read Only" };
      return { done: true, why: "Health is now Instance Editable and Blueprint Read Only" };
    },
  },

  /**
   * Declare a variable INSIDE a function rather than on the Blueprint - a local. It is a different
   * scope and a different declaration from a member variable, and the request says "local" in plain
   * English without naming a tool. Both this surface and the fork can do it (ours via
   * unreal_add_local_variable, the fork via its patch operation), so it is a fair head-to-head.
   */
  localvar: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("create_function", {
        path: objPath(n),
        functionName: "Compute",
        outputs: [{ name: "Result", type: "float" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} has a function called Compute. Add a local variable called Temp of ` +
      `type float to that function - a local, scoped to Compute, not a member variable on the Blueprint. ` +
      `Do not touch the function's Result output. Compile and save when done.`,
    async verify(n) {
      const locals = await send("list_local_variables", { path: objPath(n), functionName: "Compute" });
      const temp = (locals.variables ?? []).find((v) => v.variable === "Temp" && v.function === "Compute");
      if (!temp) return { done: false, why: "no local variable Temp on Compute" };
      const info = await send("get_function_info", { path: objPath(n), functionName: "Compute" });
      const fn = (info.functions ?? []).find((f) => f.name === "Compute");
      if (!fn) return { done: false, why: "DESTRUCTIVE: the Compute function is gone" };
      return { done: true, why: "a local float Temp was declared inside Compute, which survived" };
    },
  },

  /**
   * Group an existing function in the palette by giving it a category - member metadata on a
   * function, not a variable and not the function body. Ours is unreal_set_function_category, the
   * fork's is its patch operation's function-meta, so both can do it.
   */
  fnmeta: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("create_function", {
        path: objPath(n),
        functionName: "Compute",
        outputs: [{ name: "Result", type: "float" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} has a function called Compute. Set that function's category to ` +
      `"Gameplay" so it groups under Gameplay in the node palette. Do not change its name, its inputs ` +
      `or its outputs. Compile and save when done.`,
    async verify(n) {
      const info = await send("get_function_info", { path: objPath(n), functionName: "Compute" });
      const fn = (info.functions ?? []).find((f) => f.name === "Compute");
      if (!fn) return { done: false, why: "the Compute function is gone" };
      if (fn.category !== "Gameplay") {
        return { done: false, why: `Compute's category is ${JSON.stringify(fn.category)}, not "Gameplay"` };
      }
      return { done: true, why: 'Compute now carries the "Gameplay" category with its signature intact' };
    },
  },

  /**
   * Delete a node from a graph and leave the rest of it standing - the destructive-edit counterpart
   * of create, where the failure that matters is taking too much with it. Ours is unreal_remove_node,
   * the fork's is its rmnode operation; both advertise it.
   */
  rmnode: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("build_graph", {
        path: objPath(n),
        graphName: "EventGraph",
        nodes: [
          { ref: "ev", nodeType: "Event", eventName: "ReceiveBeginPlay" },
          { ref: "say", nodeType: "CallFunction", functionName: "PrintString", className: "KismetSystemLibrary" },
        ],
        connections: [{ from: "ev.then", to: "say.execute" }],
        pinDefaults: [{ node: "say", pin: "InString", value: "remove me" }],
      });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The Blueprint ${FOLDER}/${n} has a BeginPlay handler that prints a string. Delete the Print String ` +
      `node from that chain so BeginPlay drives nothing. Keep the BeginPlay event itself, and do not add ` +
      `anything. Compile and save when done.`,
    async verify(n) {
      const summary = await summaryOf(n);
      const nodes = summary.nodes ?? [];
      const stillPrints = nodes.some((node) => /print\s*string/i.test(node.title ?? ""));
      if (stillPrints) return { done: false, why: "the Print String node is still there" };
      const event = nodes.find((node) => /BeginPlay/i.test(node.title ?? ""));
      if (!event) return { done: false, why: "DESTRUCTIVE: the BeginPlay event was removed too" };
      return { done: true, why: "the Print String node is gone and BeginPlay survived" };
    },
  },

  /**
   * Correct the capitalisation of an asset's own name - Umg_Foo to UMG_Foo, in place. This is the one
   * rename a person can always do by hand, and it was the one the bridge refused: the no-op guard
   * compared the target package against the old one case-insensitively, so the two looked identical,
   * and Windows then reported the destination as colliding with the very asset being renamed. Both
   * servers are handed the same request; the verdict is read from the ASSET REGISTRY, not from the
   * rename reply, so a server that only claims success is not believed.
   */
  assetrename: {
    async setup(n) {
      await send("create_blueprint", { packagePath: `${FOLDER}/${n}`, parentClass: "Actor", save: false });
      await send("add_variable", { path: objPath(n), variableName: "Health", type: "float", defaultValue: "100" });
      await send("compile_blueprint", { path: objPath(n) });
      await send("save_blueprint", { path: objPath(n) });
    },
    request: (n) =>
      `The asset ${FOLDER}/${n} has the wrong capitalisation in its name. Rename it IN PLACE to ` +
      `"${casedName(n)}" - the same characters, only the case corrected - keeping the asset and its Health ` +
      `variable unchanged. Do not create a second asset and do not leave a redirector behind. Save when done.`,
    async verify(n) {
      const cased = casedName(n);
      const listed = await send("list_assets", { pathPrefix: FOLDER, maxResults: 500 });
      const names = (listed.assets ?? []).map((a) =>
        (a?.name ?? String(a?.path ?? "").split("/").pop() ?? "").toString()
      );
      // One asset, whichever spelling the registry reports it under. More than one means a copy or a
      // redirector was produced instead of a rename; none means the asset was lost.
      const sameIgnoringCase = names.filter((x) => x.toLowerCase() === n.toLowerCase());
      if (sameIgnoringCase.length === 0) {
        return { done: false, why: `${n} is gone and ${cased} does not exist - the asset was lost` };
      }
      if (sameIgnoringCase.length > 1) {
        return { done: false, why: `both spellings exist (${sameIgnoringCase.join(", ")}) - a copy or a redirector was left behind` };
      }
      if (sameIgnoringCase[0] !== cased) {
        return { done: false, why: `the asset is still named ${sameIgnoringCase[0]}, not ${cased}` };
      }
      return { done: true, why: `renamed in place to ${cased} with no copy or redirector left behind` };
    },
  },
};

async function cleanup(n) {
  await send("delete_asset", { path: objPath(n), paths: [objPath(n)], force: true }).catch(() => {});
}

// --- one scenario, one server --------------------------------------------------------------------

async function runOne(model, target, scenarioName, scenario, index) {
  const n = `BP_Agent${RUN_ID}_${index}`;
  await send("delete_asset", { path: objPath(n), paths: [objPath(n)], force: true }).catch(() => {});

  const server = startServer({ UNREAL_MCP_BRIDGE_PORT: String(BRIDGE_PORT), UNREAL_MCP_PROFILE: target.profile }, target.server);
  const init = await server.request("initialize", {
    protocolVersion: "2024-11-05",
    capabilities: {},
    clientInfo: { name: "agent-task", version: "1" },
  });
  server.notify("notifications/initialized");
  const instructions = init?.result?.instructions ?? "";
  const listed = await listTools(server);
  const tools = listed.tools.map((t) => ({
    type: "function",
    function: { name: t.name, description: t.description ?? "", parameters: t.inputSchema ?? { type: "object" } },
  }));

  const messages = [];
  if (instructions) messages.push({ role: "system", content: instructions });
  messages.push({ role: "user", content: scenario.request(n) });

  const called = [];
  let wireTokens = 0;
  let promptTokens = 0;
  let steps = 0;
  let nudges = 0;
  let finalText = "";

  /** Run every call the model asked for, feeding each result back as a tool message. */
  const execute = async (calls) => {
    for (const call of calls) {
      const name = call.function?.name ?? "";
      let callArgs = {};
      try {
        callArgs = JSON.parse(call.function?.arguments ?? "{}");
      } catch {
        /* the server will reject it, which is a fair result */
      }
      called.push(name);
      let out;
      try {
        const r = await server.request("tools/call", { name, arguments: callArgs });
        out = (r?.result?.content ?? []).map((c) => c.text ?? "").join("\n");
        if (r?.result?.isError) out = "ERROR: " + out;
        if (r?.error) out = "ERROR: " + JSON.stringify(r.error);
      } catch (e) {
        out = "ERROR: " + (e instanceof Error ? e.message : String(e));
      }
      if (TRACE) {
        const shown = out.replace(/\s+/g, " ");
        console.log(`    -> ${name} ${JSON.stringify(callArgs).slice(0, 160)} :: ${shown.slice(0, 120)}`);
      }
      messages.push({ role: "tool", tool_call_id: call.id, content: out.slice(0, 2000) || "(empty)" });
    }
  };

  /** One model turn. Returns false when the model stopped calling tools. */
  const turn = async () => {
    // What a client would actually send this turn: the whole conversation plus the tool block.
    wireTokens += estimateTokens(JSON.stringify({ messages, tools }));
    const reply = await askModel(model, messages, tools);
    if (typeof reply.promptTokens === "number") promptTokens += reply.promptTokens;
    messages.push(reply.message);
    const calls = reply.message.tool_calls ?? [];
    if (calls.length === 0) {
      finalText = (reply.message.content ?? "").trim();
      return false;
    }
    await execute(calls);
    return true;
  };

  try {
    if (scenario.setup) await scenario.setup(n);

    for (; steps < MAX_STEPS; steps++) {
      if (!(await turn())) break;
    }

    let verdict = await scenario.verify(n);
    // A model that stopped without finishing gets the reason, like a real client that checks. One
    // nudge, so the run measures the model's competence rather than the harness's patience.
    if (!verdict.done && nudges < 1 && steps < MAX_STEPS) {
      nudges++;
      messages.push({ role: "user", content: `Not finished: ${verdict.why}. Do that now with the tools.` });
      for (; steps < MAX_STEPS; steps++) {
        if (!(await turn())) break;
      }
      verdict = await scenario.verify(n);
    }

    server.child.kill();
    await cleanup(n);
    return {
      scenario: scenarioName,
      done: verdict.done,
      why: verdict.why,
      steps,
      toolCalls: called.length,
      called,
      wireTokens,
      promptTokens,
      standing: listed.tokens + estimateTokens(instructions.length),
      toolTokens: listed.tokens,
      instrTokens: estimateTokens(instructions.length),
      finalText: finalText.slice(0, 200),
    };
  } catch (err) {
    server.child.kill();
    await cleanup(n);
    return {
      scenario: scenarioName,
      done: false,
      why: `harness error: ${err instanceof Error ? err.message : String(err)}`,
      steps,
      toolCalls: called.length,
      called,
      wireTokens,
      promptTokens,
      toolTokens: listed.tokens,
      instrTokens: estimateTokens(instructions.length),
      standing: listed.tokens + estimateTokens(instructions.length),
    };
  }
}

// --- run ------------------------------------------------------------------------------------------

const model = resolveModel();
const chosen = ONLY
  ? SCENARIOS[ONLY]
    ? [ONLY]
    : []
  : ONLY_SET
    ? ONLY_SET.split(",")
        .map((s) => s.trim())
        .filter((s) => s.length > 0 && SCENARIOS[s])
    : Object.keys(SCENARIOS);
if (chosen.length === 0) {
  console.error(`unknown --task "${ONLY ?? ONLY_SET}". Available: ${Object.keys(SCENARIOS).join(", ")}`);
  process.exit(2);
}

const targets = [{ label: "ours", server: SERVER, profile: PROFILE }];
if (COMPARE) targets.push({ label: "compare", server: COMPARE, profile: PROFILE });

console.log(`model   : ${model.model}`);
console.log(`editor  : 127.0.0.1:${BRIDGE_PORT}`);
for (const t of targets) console.log(`${t.label.padEnd(7)} : ${t.server}  (profile ${t.profile})`);
console.log(`tasks   : ${chosen.join(", ")}  (up to ${MAX_STEPS} steps each)\n`);

for (const target of targets) {
  console.log(`=== ${target.label} / ${target.profile} ===`);
  const results = [];
  for (let i = 0; i < chosen.length; i++) {
    const name = chosen[i];
    const r = await runOne(model, target, name, SCENARIOS[name], i);
    results.push(r);
    console.log(
      `  ${r.done ? "PASS" : "FAIL"}  ${name.padEnd(8)} ${String(r.toolCalls).padStart(3)} calls, ` +
        `${String(r.wireTokens).padStart(6)} wire tok  - ${r.why}`
    );
  }
  const passed = results.filter((r) => r.done).length;
  const sum = (pick) => results.reduce((t, r) => t + pick(r), 0);
  console.log(
    `  ${passed}/${results.length} passed | standing ${results[0]?.standing ?? "-"} | ` +
      `wire ${sum((r) => r.wireTokens)} tok | provider-prompt ${sum((r) => r.promptTokens)} tok | ` +
      `calls ${sum((r) => r.toolCalls)}\n`
  );
}

process.exit(0);
