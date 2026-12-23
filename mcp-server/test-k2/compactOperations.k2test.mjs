import assert from "node:assert/strict";
import { once } from "node:events";
import { createServer } from "node:net";
import { createInterface } from "node:readline";
import { test } from "node:test";
import { fileURLToPath } from "node:url";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";

test("the summary alias formats one bridge reply and preserves named fields on repeats", async () => {
  const path = "/Game/BP_Fixture.BP_Fixture";
  const graphName = "EventGraph";
  const calls = [];
  const server = createServer((socket) => {
    const lines = createInterface({ input: socket });
    lines.on("line", (line) => {
      const { id, cmd, params } = JSON.parse(line);
      calls.push({ cmd, params });
      socket.end(JSON.stringify({ id, ok: true, result: {
        path, graphName, nodes: [{ id: "abcdef12", type: "K2Node_CallFunction", title: "Print String", x: 32, y: 64 }],
      } }) + "\n");
    });
  });
  server.listen(0, "127.0.0.1");
  await once(server, "listening");
  const client = new Client({ name: "compact-summary-test", version: "1" });
  const entry = fileURLToPath(new URL("../dist/index.js", import.meta.url));
  const transport = new StdioClientTransport({
    command: process.execPath, args: [entry],
    env: { ...process.env, UNREAL_MCP_BRIDGE_HOST: "127.0.0.1", UNREAL_MCP_BRIDGE_PORT: String(server.address().port),
      UNREAL_MCP_PROFILE: "compact", UNREAL_MCP_MODE: "standard", UNREAL_MCP_REPEAT_NOTICE: "on" },
  });
  const call = (args) => client.callTool({ name: "k2_call", arguments: args });
  try {
    await client.connect(transport);
    const docs = JSON.parse((await call({ docs: ["summary", "rmnode"] })).content[0].text).operations;
    assert.ok(docs.summary.parameters.required.includes("graphName"));
    assert.ok(!docs.rmnode.parameters.required.includes("graphName"));
    const rejected = await call({ op: "summary", args: { path } });
    assert.equal(rejected.isError, true);
    assert.match(rejected.content[0].text.replaceAll('\\"', '"'), /unreal_read_blueprint_summary requires "graphName"/);
    assert.equal(calls.length, 0);

    const summary = { op: "summary", args: { path, graphName } };
    const compact = { path, graphName, nodes: [["abcdef12", "CallFunction", "Print String"]] };
    assert.equal((await call(summary)).content[0].text, JSON.stringify(compact));
    assert.equal((await call(summary)).content[0].text, JSON.stringify(compact));

    const repeated = await call(summary);
    assert.deepEqual(JSON.parse(repeated.content[0].text), {
      path, graphName, nodes: [{ id: "abcdef12", type: "CallFunction", title: "Print String" }],
    });
    assert.match(repeated.content[1].text, /exact call 3 times/);

    const named = await call({ op: "unreal_read_blueprint_summary", args: { path, graphName, withPositions: true } });
    assert.deepEqual(JSON.parse(named.content[0].text).nodes, [
      { id: "abcdef12", type: "CallFunction", title: "Print String", x: 32, y: 64 },
    ]);
    assert.equal(calls.length, 4);
    assert.ok(calls.every(({ cmd, params }) => cmd === "read_blueprint_graph_summary" && params.graphName === graphName));
  } finally {
    await client.close();
    server.close();
    await once(server, "close");
  }
});
