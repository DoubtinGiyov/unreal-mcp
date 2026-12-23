import assert from "node:assert/strict";
import { test } from "node:test";
import { solveAiLayout } from "../dist/aiLayout.js";
import { arrangeSelection } from "../dist/editorWorkflows.js";
import { reviewLayoutWires } from "../dist/layoutIntersections.js";
import { proposeLayoutReroutes } from "../dist/layoutReroutes.js";

const id = n => n.toString(16).padStart(32, "0");
const revision = "a".repeat(40);
const node = (n, x, y, pins = []) => ({ id: id(n), title: `Node ${n}`, x, y, width: 120, height: 100, pins });
const pin = (n, name, direction, kind, y) => [id(n), name, direction, kind, direction === "in" ? 0 : 120, y];
const graph = {
  revision,
  positions: [
    node(1, 0, 0, [pin(101, "then", "out", "exec", 35)]),
    node(2, 0, 300, [pin(102, "execute", "in", "exec", 55), pin(103, "Target", "in", "object", 75)]),
    node(3, -300, -300, [pin(104, "Value", "out", "object", 25)]),
    node(4, 800, 900),
    node(5, 800, 500),
  ],
  edges: [[id(1), id(101), id(2), id(102)], [id(3), id(104), id(2), id(103)]],
};

test("rows align exec pins, a branch starts below its anchor, and a feeder stays next to its input", () => {
  const { moves, groups } = solveAiLayout(graph, {
    base: revision,
    rows: [{ nodes: [id(1), id(2)], origin: [400, 200], label: "Main" }, { nodes: [id(4)], below: id(2), label: "Fallback" }],
    near: [{ node: id(3), target: id(2), pin: "Target" }], fixed: [id(5)],
  });
  const positions = new Map(moves.map(move => [move.id, move]));
  const a = positions.get(id(1)), b = positions.get(id(2)), get = positions.get(id(3)), branch = positions.get(id(4));
  assert.equal(a.y + 35, b.y + 55);
  assert(b.x > a.x + 120);
  assert(branch.y > b.y + 100);
  assert(get.x < b.x && b.x - get.x < 240);
  assert(!positions.has(id(5)));
  assert.deepEqual(groups.map(group => group.label), ["Main", "Fallback"]);
});

test("leave fixed and out-of-scope nodes alone and reject overlapping exact positions", () => {
  assert.throws(() => solveAiLayout(graph, { base: revision, at: [[id(1), 800, 500]], fixed: [id(5)] }), /overlaps/);
  assert.throws(() => solveAiLayout(graph, { base: revision, at: [[id(1), 100, 100]], fixed: [id(1)] }), /fixed/);
  assert.throws(() => solveAiLayout(graph, { base: revision, at: [[id(2), 100, 100]] }, [id(1)]), /outside/);
  assert.throws(() => solveAiLayout(graph, { base: revision, near: [{ node: id(3), target: id(2), pin: "execute" }] }), /direct data wire/);
  assert.throws(() => solveAiLayout(graph, { base: revision, rows: [{ nodes: [id(1)] }], at: [[id(1), 100, 100]] }), /more than one/);
});

test("an existing comment retains the nodes that it covers", () => {
  const boxed = { ...graph, positions: [...graph.positions, { ...node(6, -40, -40), width: 240, height: 240, comment: true }] };
  assert.equal(solveAiLayout(boxed, { base: revision, at: [[id(1), 20, 20]] }).moves.length, 1);
  assert.throws(() => solveAiLayout(boxed, { base: revision, at: [[id(1), 400, 100]] }), /crosses an existing comment/);
});

test("AI preview is read-only and apply uses the same plan with a graph revision", async () => {
  const calls = [];
  const bridge = { async send(command, args) {
    calls.push({ command, args });
    if (command === "k2_blueprint_snapshot") return { graphs: [graph] };
    return { moved: args.moves.length, changed: true };
  } };
  const request = { asset: "/Game/BP_Layout", graph: "Example", plan: { base: revision, at: [[id(1), 400, 100]] } };
  const preview = await arrangeSelection(bridge, request);
  assert.deepEqual(calls.map(x => x.command), ["k2_blueprint_snapshot"]);
  assert.deepEqual(preview.moves, [[id(1), 0, 0, 400, 100]]);
  assert.equal(typeof preview.wireCheck.added, "number");
  await assert.rejects(arrangeSelection(bridge, { ...request, plan: { base: revision, at: [[id(1), 500, 100]] }, preview: false, receipt: preview.receipt }), /preview no longer matches/i);
  assert.deepEqual(await arrangeSelection(bridge, { ...request, preview: false, receipt: preview.receipt }), { moved: 1, changed: true });
  assert.equal(calls.at(-1).args.revision, revision);
  assert.equal(calls.at(-1).command, "k2_layout_selection");
  await assert.rejects(arrangeSelection(bridge, { ...request, plan: { ...request.plan, base: "b".repeat(40) } }), /snapshot is stale/i);
});

const small = (n, x, y, pins = []) => ({ id: id(n), title: `Node ${n}`, x, y, width: 40, height: 24, pins });
const inward = n => [id(n), "execute", "in", "exec", 0, 12];
const outward = n => [id(n), "then", "out", "exec", 40, 12];
const wire1 = [id(1), id(101), id(2), id(102)];
const wire2 = [id(3), id(103), id(4), id(104)];
const move = (n, x, y) => ({ id: id(n), x, y });

test("moving an obstacle through a stationary wire is a new hit and moving it away resolves it", () => {
  const scene = { revision, positions: [small(1, 0, 0, [outward(101)]), small(2, 300, 0, [inward(102)]), small(5, 120, 100)], edges: [wire1] };
  const report = reviewLayoutWires(scene, [move(5, 120, 0)], [id(5)]);
  assert.equal(report.throughNodes, 1);
  assert.equal(report.added, 1);
  assert.deepEqual(report.findings[0].wire, wire1);
  assert.equal(report.findings[0].node, id(5));
  assert.equal(report.findings[0].status, "new");
  assert.equal(report.findings[0].at[1], 12);
  const blocked = { ...scene, positions: [...scene.positions.slice(0, 2), small(5, 120, 0)] };
  assert.equal(reviewLayoutWires(blocked, [move(5, 120, 100)]).resolved, 1);
  assert.equal(reviewLayoutWires(blocked, undefined, [id(5)]).findings[0].status, "existing");
});

test("detects a transverse wire crossing and ignores an ordinary shared-pin fan-out", () => {
  const scene = { revision, positions: [
    small(1, 0, 0, [outward(101)]), small(2, 300, 0, [inward(102)]),
    small(3, 0, 120, [outward(103)]), small(4, 300, 120, [inward(104)]),
  ], edges: [wire1, wire2] };
  assert.equal(reviewLayoutWires(scene).wireCrossings, 0);
  const report = reviewLayoutWires(scene, [move(2, 300, 240)]);
  assert.equal(report.wireCrossings, 1);
  assert.equal(report.added, 1);
  assert.equal(report.findings[0].kind, "wire_crossing");
  const fork = { ...scene, edges: [wire1, [id(1), id(101), id(4), id(104)]] };
  assert.equal(reviewLayoutWires(fork).wireCrossings, 0);
});

test("uses the curved wire instead of the straight chord between its pins", () => {
  const scene = { revision, positions: [
    small(1, 0, 0, [outward(101)]), small(2, 340, 200, [inward(102)]), small(5, 80, 14),
  ], edges: [wire1] };
  const report = reviewLayoutWires(scene);
  assert.equal(report.throughNodes, 1);
  assert.equal(report.findings[0].node, id(5));
});

test("comment boxes and reroute nodes do not obstruct wires; detail limit preserves the total", () => {
  const scene = { revision, positions: [
    small(1, 0, 0, [outward(101)]), small(2, 700, 0, [inward(102)]),
    { ...small(5, 90, 0), comment: true }, { ...small(6, 90, 0), type: "K2Node_Knot" },
    ...Array.from({ length: 16 }, (_, n) => small(10 + n, 135 + n * 32, 0)),
  ], edges: [wire1] };
  const report = reviewLayoutWires(scene);
  assert.equal(report.throughNodes, 16);
  assert.equal(report.findings.length, 12);
  assert.equal(report.omitted, 4);
  for (const found of report.findings) assert(![id(5), id(6)].includes(found.node));
});

test("checkWires reads current layout without arrangement or an apply receipt", async () => {
  const calls = [];
  const result = await arrangeSelection({ async send(command, args) {
    calls.push({ command, args });
    return { graphs: [graph] };
  } }, { asset: "/Game/BP_Layout", graph: "Example", checkWires: true });
  assert.deepEqual(calls.map(x => x.command), ["k2_blueprint_snapshot"]);
  assert.equal(calls[0].args.mode, "geometry");
  assert.equal(typeof result.wireCheck.throughNodes, "number");
  assert(!("moves" in result));
});

test("reroute avoids a node without adding intersections and requires a fresh preview", async () => {
  const scene = { revision, positions: [
    small(1, 0, 0, [outward(101)]), small(2, 450, 0, [inward(102)]), small(5, 220, 0),
    small(3, 0, 160, [outward(103)]), small(4, 450, 160, [inward(104)]),
  ], edges: [wire1, wire2] };
  const calls = [];
  const bridge = { async send(command, args) {
    calls.push({ command, args });
    if (command === "k2_blueprint_snapshot") return { graphs: [scene] };
    return { changed: true, reroutesAdded: args.reroutes.length };
  } };
  const args = { asset: "/Game/BP_Layout", reroutes: true };
  const preview = await arrangeSelection(bridge, args);
  assert.deepEqual(calls.map(x => x.command), ["k2_blueprint_snapshot"]);
  assert.deepEqual(preview.before, { throughNodes: 1, wireCrossings: 0 });
  assert.deepEqual(preview.after, { throughNodes: 0, wireCrossings: 0 });
  assert.equal(preview.resolved, 1);
  assert.equal(preview.added, 0);
  assert.deepEqual(preview.reroutes.map(route => route.wire), [wire1]);
  assert.equal(proposeLayoutReroutes(scene, [id(3)]).reroutes.length, 0);
  assert.equal(proposeLayoutReroutes(scene, [id(5)]).resolved, 1);
  scene.revision = "b".repeat(40);
  await assert.rejects(arrangeSelection(bridge, { ...args, preview: false, receipt: preview.receipt }), /preview.*again/i);
  scene.revision = revision;
  assert.deepEqual(await arrangeSelection(bridge, { ...args, preview: false, receipt: preview.receipt }),
    { changed: true, reroutesAdded: 1 });
  assert.deepEqual(calls.at(-1).args.reroutes, preview.reroutes);
});
