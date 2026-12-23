import assert from "node:assert/strict";
import { mkdtemp, readFile, readdir, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { fileBackedReply } from "../dist/responseFile.js";

test("large replies are cached as exact, atomic file payloads", async (t) => {
  const root = await mkdtemp(join(tmpdir(), "k2-response-test-"));
  t.after(() => rm(root, { recursive: true, force: true }));
  const text = JSON.stringify({ message: "Тест".repeat(10) });
  const reply = { content: [{ type: "text", text }] };
  const cache = () => Promise.resolve(root);
  assert.equal(await fileBackedReply(reply, "inline", cache, 1), reply);
  assert.equal(await fileBackedReply(reply, undefined, cache, 10_000), reply);
  const [first, second] = await Promise.all([
    fileBackedReply(reply, undefined, cache, 1),
    fileBackedReply(reply, "file", cache),
  ]);
  assert.deepEqual(first, second);
  const { file, bytes, format } = JSON.parse(first.content[0].text);
  assert.equal(bytes, Buffer.byteLength(text));
  assert.equal(format, "json");
  assert.equal(await readFile(file, "utf8"), text);
  const notice = { type: "text", text: "Repeated call." };
  const repeated = await fileBackedReply({ content: [...reply.content, notice] }, "file", cache);
  assert.deepEqual(repeated.content, [...first.content, notice]);
  assert.equal((await readdir(root)).length, 1);
});

test("errors remain inline and a spill failure preserves a successful reply", async () => {
  const directory = async () => { throw new Error("unavailable"); };
  const success = { content: [{ type: "text", text: "saved" }] };
  const error = { ...success, isError: true };
  assert.equal(await fileBackedReply(error, "file", directory), error);
  assert.equal(await fileBackedReply(success, undefined, directory, 0), success);
  const explicit = await fileBackedReply(success, "file", directory);
  assert.deepEqual(explicit.content[0], success.content[0]);
  assert.match(explicit.content[1].text, /Could not write/);
});
