import { test } from "node:test";
import assert from "node:assert/strict";
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

import { ensureEnabledByDefault, installDescriptor, withEnabledByDefault } from "../scripts/pluginDescriptor.mjs";

// RunUAT BuildPlugin drops "EnabledByDefault" from the packaged .uplugin, so a package installed as
// written lands disabled and the editor answers nothing until someone enables the plugin per project.
// The fix has to be provable without running BuildPlugin, so the shape it produces is spelled out
// here in full.

const NL = String.fromCharCode(10);
const TAB = String.fromCharCode(9);

const PACKAGED = [
  "{",
  `${TAB}"FileVersion": 3,`,
  `${TAB}"Installed": true,`,
  `${TAB}"Modules": [`,
  `${TAB}${TAB}{`,
  `${TAB}${TAB}${TAB}"Name": "UnrealMCPBridge"`,
  `${TAB}${TAB}}`,
  `${TAB}]`,
  "}",
  "",
].join(NL);

test("a packaged descriptor, which BuildPlugin wrote without the flag, gets EnabledByDefault", () => {
  const fixed = withEnabledByDefault(PACKAGED);
  assert.ok(fixed, "the descriptor had no EnabledByDefault, so it must be rewritten");

  const parsed = JSON.parse(fixed);
  assert.equal(parsed.EnabledByDefault, true);
  assert.equal(parsed.Installed, true, "the install flag BuildPlugin set must survive the rewrite");
  assert.equal(parsed.Modules[0].Name, "UnrealMCPBridge", "and the rest of the descriptor with it");
});

test("the rewrite keeps the descriptor's tab indentation", () => {
  // The repo's descriptors are tab-indented, and BuildPlugin's are too. A rewrite that reflowed them
  // would make every future descriptor diff unreadable for a one-flag change.
  const fixed = withEnabledByDefault(PACKAGED);
  assert.ok(fixed.includes(`${NL}${TAB}"Installed"`));
});

test("an already-enabled descriptor is left alone, not rewritten", () => {
  // Null, not the input: the caller uses this to decide whether to touch the file at all, and a
  // rewrite that changes nothing still moves an mtime.
  const enabled = JSON.stringify({ Installed: false, EnabledByDefault: true }, null, TAB) + NL;
  assert.equal(withEnabledByDefault(enabled), null);
});

test("something that is not a descriptor is left alone rather than corrupted", () => {
  assert.equal(withEnabledByDefault("not json"), null);
  assert.equal(withEnabledByDefault(""), null);
});

test("a descriptor saved with a UTF-8 BOM is still recognised, not treated as corrupt", () => {
  // JSON.parse rejects a leading U+FEFF, so an editor that saves one - notepad does - would have
  // made the whole descriptor unparseable and the flag would silently not be added, which is the
  // exact silent no-op this module exists to prevent. The BOM is invisible in every editor, so this
  // could not be found by looking; only by feeding the bytes through.
  const bom = String.fromCharCode(0xfeff);
  const fixed = withEnabledByDefault(bom + JSON.stringify({ Installed: true }, null, TAB) + NL);
  assert.ok(fixed, "a BOM must not make a valid descriptor look corrupt");
  assert.equal(JSON.parse(fixed).EnabledByDefault, true);
});

// --- the file half: ensureEnabledByDefault and installDescriptor ---------------------------------
//
// withEnabledByDefault is pure and easy to test; the bug it exists for is that BuildPlugin's output
// LANDED ON DISK without the flag, so the file-touching wrappers are what actually have to be right.
// These run against real temp files rather than a mock, so the read/compare/write path is exercised.

const CRLF = String.fromCharCode(13) + NL;

/** The folder a fresh project would keep its plugin in, plus a packaged descriptor to install. */
function freshProject() {
  const root = mkdtempSync(join(tmpdir(), "mcp-descriptor-"));
  const pluginDir = join(root, "Plugins", "UnrealMCPBridge");
  mkdirSync(pluginDir, { recursive: true });
  return { root, pluginDir };
}

/** The exact shape BuildPlugin writes: tab-indented, CRLF, "Installed": true, no EnabledByDefault. */
const BUILDPLUGIN_OUTPUT = [
  "{",
  `${TAB}"FileVersion": 3,`,
  `${TAB}"VersionName": "0.2",`,
  `${TAB}"EngineVersion": "5.6.0",`,
  `${TAB}"Installed": true,`,
  `${TAB}"Modules": [`,
  `${TAB}${TAB}{`,
  `${TAB}${TAB}${TAB}"Name": "UnrealMCPBridge"`,
  `${TAB}${TAB}}`,
  `${TAB}]`,
  "}",
  "",
].join(CRLF);

test("ensureEnabledByDefault rewrites the packaged descriptor on disk and reports the change", () => {
  const { pluginDir } = freshProject();
  const file = join(pluginDir, "UnrealMCPBridge.uplugin");
  writeFileSync(file, BUILDPLUGIN_OUTPUT);

  assert.equal(ensureEnabledByDefault(file), true, "a descriptor missing the flag must be reported as rewritten");

  const parsed = JSON.parse(readFileSync(file, "utf8"));
  assert.equal(parsed.EnabledByDefault, true);
  assert.equal(parsed.Installed, true, "the install flag BuildPlugin set must survive the write");
  assert.equal(parsed.EngineVersion, "5.6.0", "and the rest of the descriptor with it");
});

test("an already-enabled descriptor on disk is not touched, and the bytes are identical", () => {
  const { pluginDir } = freshProject();
  const file = join(pluginDir, "UnrealMCPBridge.uplugin");
  const enabled = JSON.stringify({ Installed: false, EnabledByDefault: true }, null, TAB) + NL;
  writeFileSync(file, enabled);

  assert.equal(ensureEnabledByDefault(file), false);
  assert.equal(readFileSync(file, "utf8"), enabled, "a no-op must not rewrite the file and move its mtime");
});

test("a missing descriptor is a false, not a thrown error", () => {
  const { pluginDir } = freshProject();
  // A caller may legitimately be looking before it places one; an exception here would abort an
  // install over a file that is about to be created.
  assert.equal(ensureEnabledByDefault(join(pluginDir, "nope.uplugin")), false);
});

test("a descriptor that does not parse is left byte-for-byte as it was", () => {
  const { pluginDir } = freshProject();
  const file = join(pluginDir, "UnrealMCPBridge.uplugin");
  const garbage = "{ this is not json, and rewriting it would lose whatever a human meant\n";
  writeFileSync(file, garbage);

  assert.equal(ensureEnabledByDefault(file), false);
  assert.equal(readFileSync(file, "utf8"), garbage, "an unparseable file must be reported, never half-written");
});

test("installDescriptor copies the packaged descriptor into a fresh project and fixes it", () => {
  const { pluginDir } = freshProject();
  const packaged = join(pluginDir, "from-build.uplugin");
  writeFileSync(packaged, BUILDPLUGIN_OUTPUT);
  const destination = join(pluginDir, "UnrealMCPBridge.uplugin");

  assert.equal(installDescriptor(packaged, destination), true);
  assert.equal(JSON.parse(readFileSync(destination, "utf8")).EnabledByDefault, true);
});

test("installDescriptor keeps a descriptor the project already has, flag and all", () => {
  const { pluginDir } = freshProject();
  const packaged = join(pluginDir, "from-build.uplugin");
  writeFileSync(packaged, BUILDPLUGIN_OUTPUT);
  const destination = join(pluginDir, "UnrealMCPBridge.uplugin");
  // A descriptor someone hand-edited, with a field BuildPlugin would not have written.
  const existing = JSON.stringify({ EnabledByDefault: true, HandEdited: "keep me" }, null, TAB) + NL;
  writeFileSync(destination, existing);

  assert.equal(installDescriptor(packaged, destination), false);
  const kept = readFileSync(destination, "utf8");
  assert.equal(kept, existing, "an existing descriptor must not be reverted to BuildPlugin's copy");
  assert.equal(JSON.parse(kept).HandEdited, "keep me");
});
