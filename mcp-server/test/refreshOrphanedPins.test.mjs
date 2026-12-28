import test from "node:test";
import assert from "node:assert/strict";
import { once } from "node:events";
import { createServer } from "node:net";
import { createInterface } from "node:readline";

import { startAndInitialize, listTools } from "../scripts/lib/mcpStdio.mjs";

// The server-side half of the refresh_blueprint orphaned-pin cleanup: a boolean the tool offers,
// forwards to the plugin, and the plugin's count that comes back. Reading the schema alone proves
// only that the parameter is advertised, not that the handler sends it - and a parameter that is
// offered, accepted, and then dropped is worse than one that was never offered, because the caller
// has every reason to believe the cleanup ran. No editor is needed to tell those apart: a fake
// bridge that records what it was sent and answers with a canned result is the whole apparatus, and
// it is the only way to see the exact bytes that leave the process.
//
// The fake speaks the real loopback protocol - one JSON object per line, {id, cmd, params} in,
// {id, ok, result} out - and UNREAL_MCP_BRIDGE_HOST/PORT aim the server under test at it instead of
// at a real editor.

/** A loopback bridge that records every request and replies with `reply(cmd, params)`. */
function fakeBridge(reply) {
  const calls = [];
  const server = createServer((socket) => {
    const lines = createInterface({ input: socket });
    lines.on("line", (line) => {
      const { id, cmd, params } = JSON.parse(line);
      calls.push({ cmd, params });
      socket.end(JSON.stringify({ id, ok: true, result: reply(cmd, params) }) + "\n");
    });
  });
  return { server, calls };
}

const call = async (server, name, args) => {
  const res = await server.request("tools/call", { name, arguments: args });
  return res?.result?.content?.[0]?.text ?? "";
};

test("removeOrphanedPins is offered as optional, forwarded when set, and left off the wire when not", async () => {
  const { server, calls } = fakeBridge(() => ({
    path: "/Game/BP_Foo.BP_Foo",
    compiled: true,
    errorsBefore: 3,
    errorsAfter: 0,
    orphanedPinsRemoved: 2,
  }));
  server.listen(0, "127.0.0.1");
  await once(server, "listening");
  const proc = await startAndInitialize({
    UNREAL_MCP_PROFILE: "full",
    UNREAL_MCP_BRIDGE_HOST: "127.0.0.1",
    UNREAL_MCP_BRIDGE_PORT: String(server.address().port),
  });

  try {
    const { tools } = await listTools(proc);
    const schema = tools.find((t) => t.name === "unreal_refresh_blueprint")?.inputSchema;
    assert.ok(schema, "unreal_refresh_blueprint is missing from the tool list");
    // The flag has to be optional. A plain refresh is the common call, and making cleanup required
    // would both break every existing caller and turn a repair into a destructive default.
    assert.equal(schema.properties.removeOrphanedPins?.type, "boolean", "the cleanup flag is not offered");
    assert.deepEqual(schema.required, ["path"], "removing pins is opt-in; requiring it would break every existing caller");

    // Set: it must reach the plugin, and the plugin's count must come back to the caller.
    const withFlag = JSON.parse(
      await call(proc, "unreal_refresh_blueprint", { path: "/Game/BP_Foo", removeOrphanedPins: true })
    );
    assert.equal(calls.at(-1).cmd, "refresh_blueprint");
    assert.equal(calls.at(-1).params.removeOrphanedPins, true, "the flag was advertised and then never sent");
    assert.equal(withFlag.orphanedPinsRemoved, 2, "the count the plugin reports must survive to the caller");

    // Omitted: the key must not appear at all. Sending it as false would behave the same in the
    // plugin, but the contract is that absent means "just refresh", and a default injected at the
    // server would erase the difference between a caller that asked for cleanup and one that did not.
    await call(proc, "unreal_refresh_blueprint", { path: "/Game/BP_Foo" });
    assert.ok(
      !("removeOrphanedPins" in calls.at(-1).params),
      "an omitted flag must be left off the wire rather than defaulted to false"
    );
  } finally {
    proc.child.kill();
    server.close();
    await once(server, "close");
  }
});
