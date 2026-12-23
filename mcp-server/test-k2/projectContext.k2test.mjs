import assert from "node:assert/strict";
import { mkdtemp, mkdir, writeFile, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { BridgeUnavailableError } from "../dist/bridgeClient.js";
import { ProjectContext } from "../dist/projectContext.js";

async function fixture(t) {
  const root = await mkdtemp(join(tmpdir(), "k2-project-"));
  t.after(() => rm(root, { recursive: true, force: true }));
  const entries = await Promise.all(["a", "b"].map(async (name) => {
    const dir = join(root, name);
    await mkdir(join(dir, "Content"), { recursive: true });
    const file = join(dir, "Game.uproject");
    const asset = join(dir, "Content", "BP_Test.uasset");
    await writeFile(file, "{}");
    await writeFile(asset, "");
    return { file, asset, ping: () => ({ project: "Game", projectFile: file, workbenchContract: 1 }) };
  }));
  return entries;
}

test("same-named live project cannot override the configured offline project", async (t) => {
  const [a, b] = await fixture(t);
  const context = new ProjectContext(a.file, "Game");
  await assert.rejects(() => context.attach(async () => b.ping()), /bound to/);
  assert.equal(await context.offlineFile("/Game/BP_Test"), a.asset);
  assert.equal((await context.attach(async () => a.ping())).canonical, a.file);
});

test("a disconnected session keeps its canonical project and checks a new editor before dispatch", async (t) => {
  const [a, b] = await fixture(t);
  const context = new ProjectContext("", "Game");
  await context.attach(async () => a.ping());
  await assert.rejects(() => context.send(async () => a.ping(), async () => {
    throw new BridgeUnavailableError("editor closed");
  }), /editor closed/);
  assert.equal(await context.offlineFile("/Game/BP_Test"), a.asset);
  let dispatches = 0;
  await assert.rejects(() => context.send(async () => b.ping(), async () => {
    dispatches++;
  }), /bound to/);
  assert.equal(dispatches, 0);
});

test("only a project guard refusal allows reconnecting and dispatching again", async (t) => {
  const [a] = await fixture(t);
  const context = new ProjectContext(a.file);
  let dispatches = 0;
  const result = await context.send(async () => a.ping(), async (path) => {
    if (++dispatches === 1) throw new Error("k2_project_mismatch: guard rejected");
    return path;
  });
  assert.equal(result, a.file);
  await assert.rejects(() => context.send(async () => a.ping(), async () => {
    dispatches++;
    throw new Error("connection timed out after dispatch");
  }), /timed out/);
  assert.equal(dispatches, 3);
});
