// The plugin descriptor, and the one flag RunUAT BuildPlugin drops from it.
//
// BuildPlugin writes a packaged .uplugin with "Installed": true and no "EnabledByDefault", while the
// source descriptor (UnrealMCPBridge/UnrealMCPBridge.uplugin) sets it true. Installed as written, the
// plugin therefore lands DISABLED: the editor reads the descriptor, finds no EnabledByDefault, and
// stays silent until someone enables it per project - which writes an entry into that project's
// .uproject. The install that works by hand (copying the source folder) is the one the package
// breaks, and the symptom is an editor that starts normally and answers nothing.
//
// So an install from the package re-adds the flag. An install from the source tree is unaffected:
// its descriptor already carries it.

import { readFileSync, writeFileSync } from "node:fs";

/**
 * Return the descriptor text with "EnabledByDefault": true, or null when there is nothing to change.
 *
 * Null rather than the input for an already-enabled descriptor, and for anything that does not parse,
 * so a caller can tell "rewrote the file" from "left it alone" and not touch an mtime needlessly.
 */
export function withEnabledByDefault(text) {
  let descriptor;
  try {
    descriptor = JSON.parse(text);
  } catch {
    return null;
  }
  if (descriptor === null || typeof descriptor !== "object" || descriptor.EnabledByDefault === true) {
    return null;
  }
  descriptor.EnabledByDefault = true;
  return `${JSON.stringify(descriptor, null, "\t")}\n`;
}

/**
 * Apply withEnabledByDefault to a descriptor file. Returns true when the file was rewritten.
 *
 * A missing or unreadable file is not an error: the caller decides whether to place one first.
 */
export function ensureEnabledByDefault(upluginPath) {
  let text;
  try {
    text = readFileSync(upluginPath, "utf8");
  } catch {
    return false;
  }
  const fixed = withEnabledByDefault(text);
  if (fixed === null) return false;
  writeFileSync(upluginPath, fixed);
  return true;
}
