import assert from "node:assert/strict";
import { once } from "node:events";
import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline";
import { test } from "node:test";
import { fileURLToPath } from "node:url";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";

test("the compact profile samples PIE and compares saved runs by ID", async () => {
  const projectDir = await mkdtemp(join(tmpdir(), "k2-profile-test-"));
  const project = join(projectDir, "Test.uproject");
  await writeFile(project, "{}");
  let samples = 0;
  const servers = createServer((socket) => {
    createInterface({ input: socket }).once("line", async (line) => {
      const { id, cmd, params } = JSON.parse(line);
      let result;
      if (cmd === "ping") {
        result = { projectFile: project, workbenchContract: 1 };
      } else if (cmd === "k2_profile_begin") {
        assert.equal(params.expectedProjectFile, project);
        assert.equal(params.action, "sample");
        const dir = join(projectDir, "Saved", "K2Workbench", "Profiles", params.id);
        await mkdir(dir, { recursive: true });
        const frameMs = samples++ === 0 ? 20 : 10;
        await writeFile(join(dir, "run.json"), JSON.stringify({
          kind: "sample", elapsedMs: 250,
          context: { map: "/Game/Test", rhi: "Null", engine: "5.6.1", pieWorlds: 1, durationMs: 250 },
          frames: [[8, 8, 5, null, null], [250, frameMs, 6, null, null]],
        }));
        result = { state: "running" };
      } else if (cmd === "k2_profile_status") {
        result = { state: "complete" };
      } else {
        assert.fail(`Unexpected bridge command ${cmd}`);
      }
      socket.end(JSON.stringify({ id, ok: true, result }) + "\n");
    });
  });
  servers.listen(0, "127.0.0.1");
  await once(servers, "listening");
  const client = new Client({ name: "profile-test", version: "1" });
  try {
    await client.connect(new StdioClientTransport({
      command: process.execPath, args: [fileURLToPath(new URL("../dist/index.js", import.meta.url))], stderr: "pipe",
      env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_EXPECT_PROJECT: project, UNREAL_MCP_READONLY: "0",
        UNREAL_MCP_REPEAT_NOTICE: "off", UNREAL_MCP_BRIDGE_PORT: String(servers.address().port),
        UNREAL_MCP_BRIDGE_HOST: "127.0.0.1", UNREAL_MCP_PROFILE: "compact" },
    }));
    const call = (args) => client.callTool({ name: "k2_call", arguments: { op: "profile", args } });
    const sample = async () => {
      const reply = await call({ action: "sample", durationMs: 250, budgetMs: 16 });
      assert.equal(reply.isError, undefined, reply.content[0].text);
      return JSON.parse(reply.content[0].text);
    };
    const before = await sample();
    const after = await sample();
    assert.equal(before.frames, 2);
    assert.equal(before.metrics.frame.p95, 20);
    assert.equal(before.metrics.gpu, undefined);
    assert.equal(before.overBudget, 1);
    assert.equal(JSON.parse(await readFile(before.file, "utf8")).frames.length, 2);
    const result = await call({ action: "compare", before: before.id, after: after.id });
    assert.equal(result.isError, undefined, result.content[0].text);
    const comparison = JSON.parse(result.content[0].text);
    assert.equal(comparison.delta.frame.p95, -10);
    assert.equal(comparison.overBudget.delta, -1);
    assert.equal(samples, 2);
  } finally {
    await client.close();
    await new Promise((resolve) => servers.close(resolve));
    await rm(projectDir, { recursive: true, force: true });
  }
});

test("trace analysis excludes child time, clips the window and ranks matching timers per thread", async () => {
  const { summarizeTimingEvents } = await import("../dist/profileInsights.js");
  const lines = [
    "ThreadId\tThreadName\tTimerId\tTimerName\tStartTime\tEndTime\tDepth",
    "1\tGameThread\t10\tParent\t0\t0.010\t0",
    "1\tGameThread\t11\tChild\t0.002\t0.005\t1",
    "1\tGameThread\t10\tParent\t0.010\t0.014\t0",
    "2\tGPU1\t10\tParent\t0.001\t0.004\t0",
  ];
  assert.deepEqual(await summarizeTimingEvents(lines, { startSec: 0.001, endSec: 0.012, match: "parent", limit: 1 }), [
    { thread: "GameThread", timers: [{ name: "Parent", count: 2, selfMs: 8, totalMs: 11, maxMs: 9 }] },
    { thread: "GPU1", timers: [{ name: "Parent", count: 1, selfMs: 3, totalMs: 3, maxMs: 3 }] },
  ]);
});
