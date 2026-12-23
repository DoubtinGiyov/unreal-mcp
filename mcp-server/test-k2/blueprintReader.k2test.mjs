import assert from "node:assert/strict";
import test from "node:test";
import { BlueprintReader, compactBlueprintResponse, projectPinResponse } from "../dist/blueprintReader.js";

test("saved pin projections preserve rows, links and revision while making both dictionaries selectable", () => {
  const header = { graph: "EventGraph", rev: "new", scope: "print" };
  const pins = { nodes: { Print: [[["@1.InString", "string", "Hello"]], []] },
    input_links: { "@1": ["@2"] }, refs: { "@2": ["Other.Out"] } };
  const metadata = { titles: { Print: "Print String" }, types: { "@1": "/Script/CoreUObject.String" } };
  const result = { ...header, ...pins, ...metadata };
  assert.deepEqual(projectPinResponse(result), { ...header, ...pins });
  assert.deepEqual(projectPinResponse(result, "all"), result);
  assert.deepEqual(JSON.parse(JSON.stringify(projectPinResponse(result, "titles"))), { ...header, titles: metadata.titles });
  assert.deepEqual(JSON.parse(JSON.stringify(projectPinResponse(result, "types"))), { ...header, types: metadata.types });
  assert.deepEqual(JSON.parse(JSON.stringify(projectPinResponse(result, "metadata"))), { ...header, ...metadata });

  const delta = { ...header, base: "old", defaults: { "@1": "Changed" }, titles: { Print: null }, types: { "@1": null } };
  assert.deepEqual(projectPinResponse(delta), { ...header, base: "old", defaults: delta.defaults });
  assert.deepEqual(projectPinResponse(delta, "titles"), { ...header, base: "old", titles: delta.titles });
});

test("compact summaries preserve graph data and omit session revision fields", () => {
  const response = {
    source: "live", kind: "delta", graph: "EventGraph", rev: "new", base: "old", editBase: "saved",
    nodes: {
      A: { title: "Print", type: "CallFunction", pins: ["in execute <- B.then"], values: { InString: "" } },
      B: { title: "Update", type: "CustomEvent", ghost: true, runsOn: "server" },
      C: { type: "Knot" },
    },
    removed: ["Z"], omitted: 0,
  };
  assert.deepEqual(JSON.parse(JSON.stringify(compactBlueprintResponse(response))), {
    source: "live", kind: "delta",
    nodes: {
      A: ["Print", "CallFunction", ["in execute <- B.then"], { InString: "" }],
      B: ["Update", "CustomEvent", null, null, true, "server"],
      C: [null, "Knot"],
    },
    removed: ["Z"], omitted: 0,
  });
  assert.deepEqual(compactBlueprintResponse({ source: "disk", kind: "unchanged", rev: "r" }),
    { source: "disk", kind: "unchanged" });
  assert.deepEqual(compactBlueprintResponse({ source: "disk", kind: "snapshot", nodes: {} }),
    { source: "disk", kind: "snapshot", nodes: {} });
});

test("compact summaries share only defaults common to every node in a group", () => {
  const node = (value, optional) => ({
    title: "Print", type: "CallFunction", values: { Duration: "2", Text: value, ...optional },
  });
  const response = compactBlueprintResponse({
    source: "disk", kind: "snapshot",
    nodes: {
      A: node("Hello", { Log: "true" }),
      B: { title: "BeginPlay", type: "Event" },
      C: node("World", { Log: "true" }),
      D: node(""),
    },
  });
  const json = JSON.parse(JSON.stringify(response));
  assert.deepEqual(json.shared, [["Print", "CallFunction", { Duration: "2" }]]);
  assert.deepEqual(json.nodes, {
    A: [0, null, { Text: "Hello", Log: "true" }],
    B: ["BeginPlay", "Event"],
    C: [0, null, { Text: "World", Log: "true" }],
    D: [0, null, { Text: "" }],
  });
  assert.deepEqual(Object.keys(json.nodes), ["A", "B", "C", "D"]);
});

test("live reads track changes, removed nodes and an explicit older revision", async () => {
  const options = { path: "/Game/BP_Fixture" };
  const node = (id, value) => ({ id, name: `Node_${id}`, type: "K2Node_CallFunction", title: "Print", values: { InString: value } });
  let nodes = [node("a0", "original"), node("b0", "also visible")];
  const reader = new BlueprintReader(async (params) => {
    assert.deepEqual(params, { path: options.path, graphName: "EventGraph", source: "auto",
      ...(params.match ? { match: "node_a0" } : {}) });
    return { source: "live", assetKey: "Fixture/Game/BP_Fixture", nodes };
  });
  const first = await reader.read(options);
  assert.equal(first.kind, "snapshot");
  assert.equal((await reader.read(options)).kind, "unchanged");
  nodes = [node("a0", "first change"), nodes[1]];
  assert.deepEqual((await reader.read(options)).nodes, {
    a0: { type: "CallFunction", title: "Print", values: { InString: "first change" } },
  });
  nodes = [node("a0", "second change")];
  const delta = await reader.read({ ...options, revision: first.rev });
  assert.equal(delta.base, first.rev);
  assert.deepEqual(delta.removed, ["b0"]);
  assert.equal(delta.nodes.a0.values.InString, "second change");
  assert.equal((await reader.read({ ...options, match: "Node_a0" })).kind, "snapshot");
  assert.equal((await reader.read({ ...options, revision: "live:deadbeefdeadbeef" })).kind, "snapshot");
  assert.equal((await reader.read({ ...options, snapshot: true })).kind, "snapshot");
});

test("late replies do not move the implicit cursor backwards", async () => {
  const options = { path: "/Game/BP_Fixture" };
  const result = (title) => ({
    source: "live",
    assetKey: "Fixture/Game/BP_Fixture",
    nodes: [{ id: "a0", name: "Node", title }],
  });
  let first = true;
  let release;
  const reader = new BlueprintReader(async () => {
    if (!first) return result("new");
    first = false;
    return await new Promise((resolve) => { release = () => resolve(result("old")); });
  });
  const delayed = reader.read(options);
  const latest = await reader.read(options);
  release();
  await delayed;
  const repeated = await reader.read(options);
  assert.equal(repeated.kind, "unchanged");
  assert.equal(repeated.rev, latest.rev);
});

test("editor failures with a reachable bridge are returned to the caller", async () => {
  const reader = new BlueprintReader(async () => { throw new Error("session token rejected"); });
  await assert.rejects(reader.read({ path: "/Game/BP_Fixture" }), /session token rejected/);
});

test("an explicit disk revision selects disk only when the caller uses auto", async () => {
  const choices = [];
  const reader = new BlueprintReader(async ({ source }) => {
    choices.push(source);
    throw new Error("stop after routing");
  });
  const options = { path: "/Game/BP_Fixture", revision: "deadbeefdeadbeef" };
  await assert.rejects(reader.read(options), /stop after routing/);
  await assert.rejects(reader.read({ ...options, revision: "disk:deadbeefdeadbeef" }), /stop after routing/);
  await assert.rejects(reader.read({ ...options, source: "live" }), /stop after routing/);
  await assert.rejects(reader.read({ ...options, revision: "live:deadbeefdeadbeef" }), /stop after routing/);
  await assert.rejects(reader.read({ path: options.path, detail: "pins" }), /stop after routing/);
  await assert.rejects(reader.read({ path: options.path, source: "live", detail: "pins" }), /saved pin view/);
  assert.deepEqual(choices, ["disk", "disk", "live", "auto", "disk"]);
});

test("pin field selections choose the saved view and reject incompatible summary options", async () => {
  const chosen = [];
  const reader = new BlueprintReader(async (options) => {
    chosen.push(options);
    throw new Error("stop after routing");
  });
  const path = "/Game/BP_Fixture";
  await assert.rejects(reader.read({ path, fields: "titles" }), /stop after routing/);
  await assert.rejects(reader.read({ path, fields: "types", source: "live" }), /saved pin view/);
  await assert.rejects(reader.read({ path, fields: "metadata", detail: "summary" }), /saved pin view/);
  await assert.rejects(reader.read({ path, fields: "nodes", detail: "pins" }), /summary view/);
  assert.deepEqual(chosen, [{ path, graphName: "EventGraph", source: "disk" }]);
});

test("batch pin reads reject incompatible or ambiguous selectors before resolving the file", async () => {
  const reader = new BlueprintReader(async () => { throw new Error("resolved the asset"); });
  const batch = { path: "/Game/BP_Fixture", graphNames: ["EventGraph", "Update"] };
  await assert.rejects(reader.read({ ...batch, graphName: "EventGraph" }), /Choose graphName or graphNames/);
  await assert.rejects(reader.read({ ...batch, graphNames: ["Update", "Update"] }), /distinct Blueprint graph names/);
  await assert.rejects(reader.read({ ...batch, graphNames: ["--report"] }), /distinct Blueprint graph names/);
  await assert.rejects(reader.read({ ...batch, source: "live" }), /requires saved pin reads/);
  await assert.rejects(reader.read({ ...batch, detail: "summary" }), /requires saved pin reads/);
  await assert.rejects(reader.read(batch), /resolved the asset/);
});

test("the first editor read applies the stock summary cap and reports omitted nodes", async () => {
  const nodes = Array.from({ length: 61 }, (_, index) => ({
    id: String(index),
    name: `Node_${index}`,
    title: "Print",
  }));
  const reader = new BlueprintReader(async () => ({ source: "live", assetKey: "Fixture/Game/BP_Fixture", nodes }));
  const options = { path: "/Game/BP_Fixture" };
  const summary = await reader.read(options);
  assert.equal(Object.keys(summary.nodes).length, 60);
  assert.equal(summary.omitted, 1);
  const filtered = await reader.read({ ...options, match: "Node_60" });
  assert.deepEqual(Object.keys(filtered.nodes), ["60"]);
  assert.equal(filtered.omitted, undefined);
});

test("native selection preserves canonical IDs and reports a separate saved edit base", async () => {
  const options = { path: "/Game/BP_Fixture", match: "print string" };
  let editBase = "0123456789abcdef";
  const reader = new BlueprintReader(async (params) => {
    assert.equal(params.match, "print string");
    return {
      source: "live", assetKey: "Fixture/Game/BP_Fixture", canonical: true, editBase,
      nodes: [{ id: "AABBCCDD", name: "K2Node_CallFunction_0", title: "Native result" }],
    };
  });
  const first = await reader.read(options);
  assert.deepEqual(Object.keys(first.nodes), ["AABBCCDD"]);
  assert.equal(first.editBase, editBase);
  assert.notEqual(first.rev, editBase);
  assert.equal((await reader.read(options)).editBase, undefined);
  editBase = "deadbeefdeadbeef";
  const changedBase = await reader.read(options);
  assert.equal(changedBase.kind, "unchanged");
  assert.equal(changedBase.editBase, editBase);
});

test("field selections have separate live cursors and suppress unrelated pin edits", async () => {
  let value = "original";
  const sent = [];
  const reader = new BlueprintReader(async (options) => {
    sent.push(options.fields);
    return { source: "live", assetKey: "Fixture", canonical: true, nodes: [{
      id: "A", name: "Node", title: "Print", values: { InString: value },
      connectedPins: [{ pin: "then", direction: "out", linkedTo: [{ node: "B", pin: "execute" }] }],
    }] };
  });
  const options = { path: "/Game/BP_Fixture" };
  const inventory = await reader.read({ ...options, fields: "nodes" });
  assert.deepEqual(inventory.nodes, { A: { type: undefined, title: "Print" } });
  const links = await reader.read({ ...options, fields: "links" });
  assert.equal(links.kind, "snapshot");
  assert.deepEqual(links.nodes.A.pins, ["out then -> B.execute"]);
  const values = await reader.read({ ...options, fields: "values" });
  assert.equal(values.kind, "snapshot");
  assert.deepEqual(values.nodes.A.values, { InString: "original" });
  value = "updated";
  assert.equal((await reader.read({ ...options, fields: "nodes" })).kind, "unchanged");
  const delta = await reader.read({ ...options, fields: "values" });
  assert.equal(delta.kind, "delta");
  assert.equal(delta.base, values.rev);
  assert.deepEqual(delta.nodes.A.values, { InString: "updated" });
  assert.deepEqual(sent, ["nodes", "links", "values", "nodes", "values"]);
});
