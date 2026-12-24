import { test } from "node:test";
import assert from "node:assert/strict";

import { withEnabledByDefault } from "../scripts/pluginDescriptor.mjs";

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
