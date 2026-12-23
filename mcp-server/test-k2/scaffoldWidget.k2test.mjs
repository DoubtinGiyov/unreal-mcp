import assert from "node:assert/strict";
import test from "node:test";
import { scaffoldWidget } from "../dist/scaffoldWidget.js";

test("widget scaffold uses the editor's widget property parameter", async () => {
  const calls = [];
  const path = "/Game/Test/WBP_Example.WBP_Example";
  const result = await scaffoldWidget({
    async send(command, args) {
      calls.push(command);
      if (command === "set_widget_property") {
        assert.deepEqual(args, { path, widget: "Title", property: "Text", value: "Hello" });
      }
      return { success: true };
    },
  }, {
    packagePath: "/Game/Test/WBP_Example",
    widgets: [{ name: "Title", widgetClass: "TextBlock", properties: { Text: "Hello" } }],
  });
  assert.deepEqual(calls, ["create_widget_blueprint", "add_widget", "set_widget_property", "compile_blueprint", "save_blueprint"]);
  assert.deepEqual(result.propertiesSet, ["Title.Text"]);
  assert.equal(result.complete, true);
});
